// SPDX-License-Identifier: GPL-3.0-or-later
// Instance rows written by a compute shader (nxrt/instance_rows.h). The lists of a picture travel with the first capture of game memory taken
// after the game handed them over, and run right behind its copies.
#include "nvn_instance_rows.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <mutex>
#include <utility>

#include "nxrt/log.h"

namespace nxrt::nvn::instance_rows {
namespace {

using namespace be::gpu;

constexpr const char* kTag = "nvn.rows";

#include "instance_rows_shader.inc"

// The list's buffer, as the shader declares it
constexpr uint32_t kKindsOffset = 256 * 4 * sizeof(float);
constexpr uint32_t kSpansOffset = kKindsOffset + RowList::kKindCapacity * sizeof(Kind);
constexpr uint32_t kRunsOffset = kSpansOffset + 2048 * sizeof(Span);
constexpr uint32_t kPointsOffset = kRunsOffset + RowList::kRunCapacity * sizeof(Run);
constexpr uint32_t kListBytes = kPointsOffset + RowList::kPointCapacity * sizeof(Point);
constexpr uint32_t kGroupSize = 64;
constexpr VkDeviceSize kFirstInstanceBytes = 8ull << 20;

struct Range {
    uint64_t address = 0, size = 0;

    bool contains(const Range& other) const {
        return size != 0 && other.address >= address && other.address + other.size <= address + size;
    }
};

std::mutex g_lock;
std::vector<std::unique_ptr<gfx::Buffer>> g_free_buffers;   // g_lock, like all down to g_instance_buffer
std::vector<std::unique_ptr<RowList>> g_waiting;
Range g_wanted, g_writable;
uint32_t g_instance_buffer = 1;

void forget_instances() {
    std::lock_guard<std::mutex> lock(g_lock);
    g_writable = {};
    ++g_instance_buffer;
}

// Render thread
struct Pipeline {
    bool is_tried = false;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    gfx::Buffer instances;
} g_pipeline;

VkResult make_instances(VkDeviceSize size, gfx::Buffer* out) {
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    return device().create_buffer(size, usage, gfx::MemoryUse::GpuOnly, out, "nvn instances");
}

bool make_pipeline() {
    Pipeline& p = g_pipeline;
    VkDescriptorSetLayoutBinding bindings[4] = {};
    for (uint32_t i = 0; i < 4; ++i) bindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo set_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.bindingCount = 4;
    set_info.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(vkdev(), &set_info, nullptr, &p.set_layout) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &p.set_layout;
    if (vkCreatePipelineLayout(vkdev(), &layout_info, nullptr, &p.layout) != VK_SUCCESS) return false;

    VkShaderModuleCreateInfo module_info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module_info.codeSize = sizeof kInstanceRowsComp;
    module_info.pCode = kInstanceRowsComp;
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(vkdev(), &module_info, nullptr, &module) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo info = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
    info.layout = p.layout;
    const VkResult made = vkCreateComputePipelines(vkdev(), VK_NULL_HANDLE, 1, &info, nullptr, &p.pipeline);
    vkDestroyShaderModule(vkdev(), module, nullptr);
    return made == VK_SUCCESS;
}

bool has_pipeline() {
    Pipeline& p = g_pipeline;
    if (!p.is_tried) {
        p.is_tried = true;
        const bool is_made = make_pipeline() && make_instances(kFirstInstanceBytes, &p.instances) == VK_SUCCESS;
        NXLOG_I(kTag, "%s", is_made ? "the GPU writes the instance rows" : "the GPU cannot write the instance rows: the CPU goes on with it");
    }
    return p.instances.buffer != VK_NULL_HANDLE;
}

// Answers get_instance_buffer() for the next picture
void check_wanted_range() {
    std::unique_lock<std::mutex> lock(g_lock);
    const Range wanted = std::exchange(g_wanted, {});
    lock.unlock();
    if (wanted.size == 0) return;
    const bool is_writable = mirror_has_one_chunk(wanted.address, wanted.size) && has_pipeline();
    if (!is_writable) return;
    lock.lock();
    g_writable = wanted;
}

}  // namespace

RowList::RowList(std::unique_ptr<gfx::Buffer> buffer) : buffer_(std::move(buffer)), memory_(static_cast<std::byte*>(buffer_->mapped)) {}

RowList::~RowList() {
    const bool has_lost_instances = !is_recorded_ && !uploads_.empty();
    if (has_lost_instances) forget_instances();
    std::lock_guard<std::mutex> lock(g_lock);
    g_free_buffers.push_back(std::move(buffer_));
}

void RowList::set_turns(const float (&turns)[256][4]) { std::memcpy(memory_, turns, sizeof turns); }
void RowList::set_kinds(const std::vector<Kind>& kinds) { std::memcpy(memory_ + kKindsOffset, kinds.data(), kinds.size() * sizeof(Kind)); }
void RowList::set_spans(const std::vector<Span>& spans) { std::memcpy(memory_ + kSpansOffset, spans.data(), spans.size() * sizeof(Span)); }

void RowList::set_target(uint64_t address, uint64_t size) {
    target_address_ = address;
    target_size_ = size;
}

Run* RowList::take_runs(uint32_t count) {
    const uint32_t first = run_count_.fetch_add(count, std::memory_order_relaxed);
    const bool has_room = first + count <= kRunCapacity;
    if (!has_room) {
        run_count_.fetch_sub(count, std::memory_order_relaxed);
        return nullptr;
    }
    return reinterpret_cast<Run*>(memory_ + kRunsOffset) + first;
}

uint32_t RowList::take_points(uint32_t count) {
    const uint32_t first = point_count_.fetch_add(count, std::memory_order_relaxed);
    const bool has_room = first + count <= kPointCapacity;
    if (has_room) return first;
    point_count_.fetch_sub(count, std::memory_order_relaxed);
    return kIndexMask;
}

Point* RowList::get_point(uint32_t index) { return reinterpret_cast<Point*>(memory_ + kPointsOffset) + index; }

void RowList::upload(uint32_t first_instance, const void* instances, uint32_t count) {
    const Instance* const first = static_cast<const Instance*>(instances);
    uploads_.push_back({first_instance, count});
    uploaded_instances_.insert(uploaded_instances_.end(), first, first + count);
}

// Render thread
struct Recorder {
    Frame& f;
    RowList& list;

    bool record() {
        const uint32_t run_count = list.run_count_.load();
        memory_barrier(f.cb);
        const bool has_instances = grow_instances() && copy_uploads();
        if (!has_instances) return false;
        list.is_recorded_ = true;
        if (run_count == 0) return true;

        const BufRef target = mirror_capture_bind(list.target_address_, list.target_size_, false);
        const VkDescriptorSet set = f.alloc_set(g_pipeline.set_layout);
        if (!target.snapped || !set) return false;
        memory_barrier(f.cb);
        const VkDescriptorBufferInfo buffers[4] = {{list.buffer_->buffer, 0, kPointsOffset},
                                                   {g_pipeline.instances.buffer, 0, VK_WHOLE_SIZE},
                                                   {target.buffer, target.offset, list.target_size_},
                                                   {list.buffer_->buffer, kPointsOffset, VK_WHOLE_SIZE}};
        VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.descriptorCount = 4;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = buffers;
        vkUpdateDescriptorSets(vkdev(), 1, &write, 0, nullptr);
        const uint32_t group_count = (run_count + kGroupSize - 1) / kGroupSize;
        Run* const runs = reinterpret_cast<Run*>(list.memory_ + kRunsOffset);
        std::fill(runs + run_count, runs + group_count * kGroupSize, kNoRun);   // the buffer still holds those of an older picture
        vkCmdBindPipeline(f.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipeline.pipeline);
        vkCmdBindDescriptorSets(f.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipeline.layout, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(f.cb, group_count, 1, 1);
        memory_barrier(f.cb);
        return true;
    }

    bool grow_instances() {
        VkDeviceSize end = 0;
        for (const RowList::Upload& upload : list.uploads_)
            end = std::max<VkDeviceSize>(end, (VkDeviceSize{upload.first_instance} + upload.count) * sizeof(Instance));
        gfx::Buffer& instances = g_pipeline.instances;
        if (end <= instances.size) return true;

        gfx::Buffer larger;
        if (make_instances(std::bit_ceil(end), &larger) != VK_SUCCESS) return false;
        const VkBufferCopy all = {0, 0, instances.size};
        vkCmdCopyBuffer(f.cb, instances.buffer, larger.buffer, 1, &all);
        memory_barrier(f.cb);
        defer_destroy([old = instances]() mutable { device().destroy_buffer(old); });
        instances = larger;
        return true;
    }

    bool copy_uploads() {
        if (list.uploads_.empty()) return true;
        const VkDeviceSize size = list.uploaded_instances_.size() * sizeof(Instance);
        const UploadAlloc staging = f.staging(size);
        if (!staging) return false;
        std::memcpy(staging.ptr, list.uploaded_instances_.data(), size);

        std::vector<VkBufferCopy> copies;
        copies.reserve(list.uploads_.size());
        VkDeviceSize offset = staging.offset;
        for (const RowList::Upload& upload : list.uploads_) {
            const VkDeviceSize upload_size = VkDeviceSize{upload.count} * sizeof(Instance);
            copies.push_back({offset, VkDeviceSize{upload.first_instance} * sizeof(Instance), upload_size});
            offset += upload_size;
        }
        vkCmdCopyBuffer(f.cb, staging.buffer, g_pipeline.instances.buffer, static_cast<uint32_t>(copies.size()), copies.data());
        memory_barrier(f.cb);
        return true;
    }
};

uint32_t get_instance_buffer(uint64_t address, uint64_t size) {
    const Range range = {address, size};
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_writable.contains(range)) return g_instance_buffer;
    g_wanted = range;
    return 0;
}

std::unique_ptr<RowList> make_list() {
    std::unique_lock<std::mutex> lock(g_lock);
    if (!g_free_buffers.empty()) {
        std::unique_ptr<gfx::Buffer> buffer = std::move(g_free_buffers.back());
        g_free_buffers.pop_back();
        return std::make_unique<RowList>(std::move(buffer));
    }
    lock.unlock();
    auto buffer = std::make_unique<gfx::Buffer>();
    const VkResult made = device().create_buffer(kListBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, buffer.get(), "nvn row list");
    return made == VK_SUCCESS ? std::make_unique<RowList>(std::move(buffer)) : nullptr;
}

void write_before_commands(std::unique_ptr<RowList> list) {
    std::lock_guard<std::mutex> lock(g_lock);
    g_waiting.push_back(std::move(list));
}

}  // namespace nxrt::nvn::instance_rows

namespace nxrt::nvn::be::gpu {

using namespace instance_rows;

RowLists take_row_lists() {
    std::lock_guard<std::mutex> lock(g_lock);
    return std::exchange(g_waiting, {});
}

void record_row_lists(Frame& f, RowLists lists) {
    check_wanted_range();
    for (std::unique_ptr<RowList>& list : lists) {
        const bool is_recorded = Recorder{f, *list}.record();
        if (!is_recorded) {
            NXLOG_W(kTag, "the rows of a picture could not be written");
            forget_instances();
        }
        defer_destroy([kept = std::shared_ptr<RowList>(std::move(list))] {});
    }
}

void instance_rows_shutdown() {
    take_row_lists();
    std::unique_lock<std::mutex> lock(g_lock);
    for (const std::unique_ptr<gfx::Buffer>& buffer : g_free_buffers) device().destroy_buffer(*buffer);
    g_free_buffers.clear();
    g_wanted = {};
    lock.unlock();
    forget_instances();

    Pipeline& p = g_pipeline;
    if (p.instances.buffer) device().destroy_buffer(p.instances);
    vkDestroyPipeline(vkdev(), p.pipeline, nullptr);
    vkDestroyPipelineLayout(vkdev(), p.layout, nullptr);
    vkDestroyDescriptorSetLayout(vkdev(), p.set_layout, nullptr);
    p = {};
}

}  // namespace nxrt::nvn::be::gpu
