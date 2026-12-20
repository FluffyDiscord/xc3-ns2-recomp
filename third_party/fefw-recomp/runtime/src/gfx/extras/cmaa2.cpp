// SPDX-License-Identifier: GPL-3.0-or-later
// CMAA2 spatial anti-aliasing (cmaa2.h). Resources and dispatch ported from jmars125's xc3-recomp PR #151, runtime/vk_tup.c (MIT, see
// THIRD_PARTY_NOTICES.md).
#include "extras/cmaa2.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <mutex>
#include <string>

#include "nxrt/log.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "cmaa2";

#include "extras/cmaa2_shaders.inc"

struct EdgesPush {
    int32_t w, h;
    uint32_t max_shapes;
    float edge_thresh;
};

struct ProcessPush {
    int32_t w, h;
    uint32_t max_heads, max_blends;
};

constexpr VkDeviceSize kCtrlBytes = 64;                  // the shaders use the first 36
constexpr VkDeviceSize kProcessArgsOffset = 0, kApplyArgsOffset = 16;
constexpr VkDeviceSize kNodeBytes = 16;

std::mutex g_mu;
Cmaa2* g_inst = nullptr;
VkDevice g_inst_dev = VK_NULL_HANDLE;
bool g_failed = false;

// Pass 2 and 3 run 64 threads per listed item and count a group per 64 items stored: a capacity of whole groups keeps every thread in range.
uint32_t whole_groups(uint64_t items) { return static_cast<uint32_t>((items + 63) / 64 * 64); }

void compute_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                     VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = src_stage;
    mb.srcAccessMask = src_access;
    mb.dstStageMask = dst_stage;
    mb.dstAccessMask = dst_access;
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(cb, &di);
}

}  // namespace

Cmaa2* Cmaa2::get(gfx::Device& dev) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_inst && g_inst_dev == dev.device()) return g_inst;
    if (g_failed && g_inst_dev == dev.device()) return nullptr;
    if (g_inst) {   // another device (tests): the old one is gone with its device
        delete g_inst;
        g_inst = nullptr;
    }
    g_inst_dev = dev.device();
    g_failed = false;
    auto* c = new Cmaa2(dev);
    if (!c->init()) {
        c->destroy();
        delete c;
        g_failed = true;
        NXLOG_E(kTag, "the anti-aliasing pipelines could not be made: CMAA2 is off");
        return nullptr;
    }
    g_inst = c;
    return c;
}

void Cmaa2::shutdown() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_inst) {
        g_inst->destroy();
        delete g_inst;
    }
    g_inst = nullptr;
    g_inst_dev = VK_NULL_HANDLE;
    g_failed = false;
}

bool Cmaa2::init() {
    VkDevice d = dev_->device();
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (vkCreateSampler(d, &sci, nullptr, &nearest_) != VK_SUCCESS) return false;

    constexpr VkDescriptorType S = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, I = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                               B = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    const VkDescriptorType edges_types[] = {S, I, I, I, B, B};
    const VkDescriptorType process_types[] = {S, S, I, B, B, B, B};
    const VkDescriptorType apply_types[] = {I, I, B, B, B};
    struct PassDesc {
        const VkDescriptorType* types;
        uint32_t count, push;
        const uint32_t* code;
        size_t code_size;
    };
    const PassDesc passes[kPasses] = {{edges_types, 6, sizeof(EdgesPush), kCmaa2EdgesComp, sizeof(kCmaa2EdgesComp)},
                                      {process_types, 7, sizeof(ProcessPush), kCmaa2ProcessComp, sizeof(kCmaa2ProcessComp)},
                                      {apply_types, 5, 0, kCmaa2ApplyComp, sizeof(kCmaa2ApplyComp)}};
    for (uint32_t p = 0; p < kPasses; ++p) {
        const PassDesc& pd = passes[p];
        VkDescriptorSetLayoutBinding b[7] = {};
        for (uint32_t i = 0; i < pd.count; ++i) {
            b[i].binding = i;
            b[i].descriptorType = pd.types[i];
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = pd.count;
        li.pBindings = b;
        if (vkCreateDescriptorSetLayout(d, &li, nullptr, &set_layouts_[p]) != VK_SUCCESS) return false;

        const VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, pd.push};
        VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &set_layouts_[p];
        pli.pushConstantRangeCount = pd.push ? 1 : 0;
        pli.pPushConstantRanges = &pcr;
        if (vkCreatePipelineLayout(d, &pli, nullptr, &layouts_[p]) != VK_SUCCESS) return false;

        VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = pd.code_size;
        mi.pCode = pd.code;
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(d, &mi, nullptr, &mod) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
        ci.layout = layouts_[p];
        const VkResult r = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, nullptr, &pipes_[p]);
        vkDestroyShaderModule(d, mod, nullptr);
        if (r != VK_SUCCESS) return false;
    }
    return true;
}

void Cmaa2::free_scratch() {
    if (edges_) dev_->destroy_image(edges_);
    if (heads_) dev_->destroy_image(heads_);
    for (gfx::Buffer* b : {&ctrl_, &shapes_, &head_coords_, &nodes_})
        if (*b) dev_->destroy_buffer(*b);
    edges_ = heads_ = gfx::Image();
    ctrl_ = shapes_ = head_coords_ = nodes_ = gfx::Buffer();
    width_ = height_ = max_shapes_ = max_heads_ = max_blends_ = 0;
}

bool Cmaa2::ensure_scratch(uint32_t width, uint32_t height, Retire retire) {
    if (edges_ && width <= width_ && height <= height_) return true;
    if (edges_) {
        width = std::max(width, width_);
        height = std::max(height, height_);
        gfx::Device* dev = dev_;
        retire([dev, images = std::array{edges_, heads_}, buffers = std::array{ctrl_, shapes_, head_coords_, nodes_}]() mutable {
            for (gfx::Image& i : images)
                if (i) dev->destroy_image(i);
            for (gfx::Buffer& b : buffers)
                if (b) dev->destroy_buffer(b);
        });
        edges_ = heads_ = gfx::Image();
        ctrl_ = shapes_ = head_coords_ = nodes_ = gfx::Buffer();
    }
    const uint64_t pixels = static_cast<uint64_t>(width) * height;
    const uint32_t max_shapes = whole_groups(pixels / 2 + 256), max_heads = whole_groups(pixels / 2 + 256), max_blends = whole_groups(pixels + 256);

    gfx::ImageDesc id;
    id.width = width;
    id.height = height;
    id.format = VK_FORMAT_R8_UINT;
    id.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    id.name = "cmaa2 edges";
    std::string why;
    bool ok = dev_->create_image(id, &edges_, &why) == VK_SUCCESS;
    if (ok) {
        id.format = VK_FORMAT_R32_UINT;
        id.usage = VK_IMAGE_USAGE_STORAGE_BIT;
        id.name = "cmaa2 heads";
        ok = dev_->create_image(id, &heads_, &why) == VK_SUCCESS;
    }
    const VkBufferUsageFlags storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    ok = ok &&
         dev_->create_buffer(kCtrlBytes, storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::GpuOnly, &ctrl_,
                             "cmaa2 ctrl") == VK_SUCCESS &&
         dev_->create_buffer(VkDeviceSize{max_shapes} * 4, storage, gfx::MemoryUse::GpuOnly, &shapes_, "cmaa2 shapes") == VK_SUCCESS &&
         dev_->create_buffer(VkDeviceSize{max_heads} * 4, storage, gfx::MemoryUse::GpuOnly, &head_coords_, "cmaa2 head coords") == VK_SUCCESS &&
         dev_->create_buffer(VkDeviceSize{max_blends} * kNodeBytes, storage, gfx::MemoryUse::GpuOnly, &nodes_, "cmaa2 nodes") == VK_SUCCESS;
    if (!ok) {
        NXLOG_E(kTag, "scratch of %ux%u could not be made%s%s", width, height, why.empty() ? "" : ": ", why.c_str());
        free_scratch();
        return false;
    }
    width_ = width;
    height_ = height;
    max_shapes_ = max_shapes;
    max_heads_ = max_heads;
    max_blends_ = max_blends;
    return true;
}

void Cmaa2::destroy() {
    VkDevice d = dev_->device();
    free_scratch();
    for (uint32_t p = 0; p < kPasses; ++p) {
        if (pipes_[p]) vkDestroyPipeline(d, pipes_[p], nullptr);
        if (layouts_[p]) vkDestroyPipelineLayout(d, layouts_[p], nullptr);
        if (set_layouts_[p]) vkDestroyDescriptorSetLayout(d, set_layouts_[p], nullptr);
        pipes_[p] = VK_NULL_HANDLE;
        layouts_[p] = VK_NULL_HANDLE;
        set_layouts_[p] = VK_NULL_HANDLE;
    }
    if (nearest_) vkDestroySampler(d, nearest_, nullptr);
    nearest_ = VK_NULL_HANDLE;
}

bool Cmaa2::record(VkCommandBuffer cb, const VkDescriptorSet sets[kPasses], VkImageView src, VkImageView dst, uint32_t width, uint32_t height,
                   Retire retire) {
    if (!width || !height || !ensure_scratch(width, height, retire)) return false;
    constexpr VkPipelineStageFlags2 CS = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, IND = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                                    XF = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    constexpr VkAccessFlags2 SHADER_RW = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
    constexpr VkImageLayout G = VK_IMAGE_LAYOUT_GENERAL;

    // the previous run's reads of the scratch (earlier in the queue) come before this run overwrites it; the images start over undefined
    VkImageMemoryBarrier2 ib[2] = {};
    const VkImage scratch_images[2] = {edges_.image, heads_.image};
    for (uint32_t i = 0; i < 2; ++i) {
        ib[i] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        ib[i].srcStageMask = CS;
        ib[i].srcAccessMask = SHADER_RW;
        ib[i].dstStageMask = CS;
        ib[i].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        ib[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        ib[i].newLayout = G;
        ib[i].srcQueueFamilyIndex = ib[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib[i].image = scratch_images[i];
        ib[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = CS | IND;
    mb.srcAccessMask = SHADER_RW | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    mb.dstStageMask = XF;
    mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    di.imageMemoryBarrierCount = 2;
    di.pImageMemoryBarriers = ib;
    vkCmdPipelineBarrier2(cb, &di);
    vkCmdFillBuffer(cb, ctrl_.buffer, 0, VK_WHOLE_SIZE, 0);
    compute_barrier(cb, XF, VK_ACCESS_2_TRANSFER_WRITE_BIT, CS, SHADER_RW);

    const VkDescriptorBufferInfo ctrl = {ctrl_.buffer, 0, VK_WHOLE_SIZE}, shapes = {shapes_.buffer, 0, VK_WHOLE_SIZE},
                                 head_coords = {head_coords_.buffer, 0, VK_WHOLE_SIZE}, nodes = {nodes_.buffer, 0, VK_WHOLE_SIZE};
    const VkDescriptorImageInfo src_ii = {nearest_, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, dst_ii = {VK_NULL_HANDLE, dst, G},
                                edges_storage = {VK_NULL_HANDLE, edges_.view, G}, edges_sampled = {nearest_, edges_.view, G},
                                heads_ii = {VK_NULL_HANDLE, heads_.view, G};
    // one binding per entry, in binding order: an image or a buffer
    struct Binding {
        const VkDescriptorImageInfo* image;
        const VkDescriptorBufferInfo* buffer;
    };
    auto write_set = [&](VkDescriptorSet set, std::initializer_list<Binding> bindings) {
        VkWriteDescriptorSet w[7];
        uint32_t n = 0;
        for (const Binding& b : bindings) {
            w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w[n].dstSet = set;
            w[n].dstBinding = n;
            w[n].descriptorCount = 1;
            if (b.buffer) {
                w[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                w[n].pBufferInfo = b.buffer;
            } else {
                w[n].descriptorType = b.image->sampler ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                w[n].pImageInfo = b.image;
            }
            ++n;
        }
        vkUpdateDescriptorSets(dev_->device(), n, w, 0, nullptr);
    };
    write_set(sets[0], {{&src_ii, nullptr}, {&dst_ii, nullptr}, {&edges_storage, nullptr}, {&heads_ii, nullptr}, {nullptr, &ctrl}, {nullptr, &shapes}});
    write_set(sets[1], {{&src_ii, nullptr},
                        {&edges_sampled, nullptr},
                        {&heads_ii, nullptr},
                        {nullptr, &ctrl},
                        {nullptr, &shapes},
                        {nullptr, &head_coords},
                        {nullptr, &nodes}});
    write_set(sets[2], {{&dst_ii, nullptr}, {&heads_ii, nullptr}, {nullptr, &ctrl}, {nullptr, &head_coords}, {nullptr, &nodes}});

    const VkAccessFlags2 next_pass_access = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | SHADER_RW;

    const EdgesPush ep = {static_cast<int32_t>(width), static_cast<int32_t>(height), max_shapes_, 0.07f};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes_[0]);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layouts_[0], 0, 1, &sets[0], 0, nullptr);
    vkCmdPushConstants(cb, layouts_[0], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ep, &ep);
    vkCmdDispatch(cb, (width + 15) / 16, (height + 15) / 16, 1);
    compute_barrier(cb, CS, VK_ACCESS_2_SHADER_WRITE_BIT, IND | CS, next_pass_access);

    const ProcessPush pp = {static_cast<int32_t>(width), static_cast<int32_t>(height), max_heads_, max_blends_};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes_[1]);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layouts_[1], 0, 1, &sets[1], 0, nullptr);
    vkCmdPushConstants(cb, layouts_[1], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pp, &pp);
    vkCmdDispatchIndirect(cb, ctrl_.buffer, kProcessArgsOffset);
    compute_barrier(cb, CS, VK_ACCESS_2_SHADER_WRITE_BIT, IND | CS, next_pass_access);

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes_[2]);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layouts_[2], 0, 1, &sets[2], 0, nullptr);
    vkCmdDispatchIndirect(cb, ctrl_.buffer, kApplyArgsOffset);
    return true;
}

}  // namespace nxrt::extras
