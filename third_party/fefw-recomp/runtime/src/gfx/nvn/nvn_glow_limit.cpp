// SPDX-License-Identifier: GPL-3.0-or-later
// Glowing materials on HDR output (nvn_glow_limit.h).
#include "nvn_glow_limit.h"

#include "nvn_hudless.h"
#include "nxrt/log.h"
#include "vk_gauges.h"

namespace nxrt::nvn::be::gpu {
namespace {

constexpr const char* kTag = "glow";

#include "extras/extras_shaders.inc"

struct State {
    Texture* target = nullptr;   // the scene texture the materials of this frame write their glow to
    bool done = false;
    uint64_t frame = 0;
    TrackedImage copy, white;
    bool has_white = false;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool failed = false;
};

State& st() {
    static State s;
    return s;
}

VkShaderModule make_module(const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = bytes;
    info.pCode = code;
    VkShaderModule module = VK_NULL_HANDLE;
    vkCreateShaderModule(vkdev(), &info, nullptr, &module);
    return module;
}

bool make_layouts(State& s) {
    VkDescriptorSetLayoutBinding bindings[2] = {};
    for (uint32_t i = 0; i < 2; ++i) bindings[i] = {i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo set_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    set_info.bindingCount = 2;
    set_info.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(vkdev(), &set_info, nullptr, &s.set_layout) != VK_SUCCESS) return false;
    vk_gauge_descriptor_set_layouts().add(1);

    VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &s.set_layout;
    if (vkCreatePipelineLayout(vkdev(), &layout_info, nullptr, &s.layout) != VK_SUCCESS) return false;
    vk_gauge_pipeline_layouts().add(1);
    return true;
}

// A full-screen triangle that multiplies the scene by the shader's colour
VkPipeline make_pipeline(const State& s) {
    const VkShaderModule vertex = make_module(kOutVert, sizeof kOutVert), fragment = make_module(kGlowLimitFrag, sizeof kGlowLimitFrag);
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment;
    stages[0].pName = stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vertices = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo samples = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState multiply = {};
    multiply.blendEnable = VK_TRUE;
    multiply.srcColorBlendFactor = multiply.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    multiply.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR;
    multiply.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    multiply.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    VkPipelineColorBlendStateCreateInfo blend = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &multiply;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    VkPipelineRenderingCreateInfo rendering = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &s.format;
    VkGraphicsPipelineCreateInfo info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertices;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = s.layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (vertex && fragment && vkCreateGraphicsPipelines(vkdev(), VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) == VK_SUCCESS) vk_gauge_pipelines().add(1);
    if (vertex) vkDestroyShaderModule(vkdev(), vertex, nullptr);
    if (fragment) vkDestroyShaderModule(vkdev(), fragment, nullptr);
    return pipeline;
}

bool ensure_pipeline(State& s, VkFormat format) {
    if (s.pipeline && s.format == format) return true;
    if (s.pipeline || !device().features().push_descriptor) return false;   // the scene keeps its format
    s.format = format;
    if (make_layouts(s)) s.pipeline = make_pipeline(s);
    return s.pipeline != VK_NULL_HANDLE;
}

// from: in the transfer source layout, to: in the transfer destination layout; leaves `to` readable by shaders
void copy_image(Frame& f, Texture* from, TrackedImage& to, VkExtent3D size) {
    VkImageCopy region = {};
    region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {size.width, size.height, 1};
    vkCmdCopyImage(f.cb, tex_image(from), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    to.to(f.cb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void start_frame_if_new(State& s) {
    const uint64_t frame = counters().presents.load(std::memory_order_relaxed);
    if (s.frame == frame) return;
    s.frame = frame;
    s.target = nullptr;
    s.done = false;
}

}  // namespace

void glow_note_material_target(Texture* t) {
    State& s = st();
    start_frame_if_new(s);
    if (s.target != t && !s.done && t && tex_vk_format(t) == VK_FORMAT_B10G11R11_UFLOAT_PACK32) s.target = t;
}

bool glow_is_ready(Texture* t) {
    const State& s = st();
    return t && s.target == t && !s.done && s.has_white && !s.failed;
}

void glow_keep_white(Frame& f, Texture* white) {
    State& s = st();
    const bool is_ready = !s.failed && tex_copy_source_ok(white) &&
                          s.white.ensure({1, 1}, tex_vk_format(white), VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, "glow white level");
    if (!is_ready) return;
    tex_transition(white, f, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    s.white.to(f.cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    copy_image(f, white, s.white, {1, 1, 1});
    s.has_white = true;
}

void glow_limit(Frame& f, Texture* scene) {
    State& s = st();
    s.done = true;
    const VkExtent3D size = tex_image_extent(scene, 0);
    const VkFormat format = tex_vk_format(scene);
    s.failed = !tex_copy_source_ok(scene) || !ensure_pipeline(s, format) ||
               !s.copy.ensure({size.width, size.height}, format, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, "glow copy");
    if (s.failed) {
        NXLOG_W(kTag, "the pass was not made: glowing materials stay as bright as the game's scene has them");
        return;
    }
    tex_transition(scene, f, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    s.copy.to(f.cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    copy_image(f, scene, s.copy, size);
    tex_transition(scene, f, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    const VkImageView target = tex_attachment_view(scene, 0, 0, 1, format);
    if (!target) return;

    VkRenderingAttachmentInfo attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageView = target;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo rendering = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, {size.width, size.height}};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    vkCmdBeginRendering(f.cb, &rendering);
    vkCmdBindPipeline(f.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipeline);
    const VkDescriptorImageInfo images[2] = {{VK_NULL_HANDLE, s.copy.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {VK_NULL_HANDLE, s.white.img.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet writes[2] = {};
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[i].pImageInfo = &images[i];
    }
    vkCmdPushDescriptorSetKHR(f.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 0, 2, writes);
    const VkViewport viewport = {0.0f, 0.0f, static_cast<float>(size.width), static_cast<float>(size.height), 0.0f, 1.0f};
    vkCmdSetViewport(f.cb, 0, 1, &viewport);
    vkCmdSetScissor(f.cb, 0, 1, &rendering.renderArea);
    vkCmdDraw(f.cb, 3, 1, 0, 0);
    vkCmdEndRendering(f.cb);
}

}  // namespace nxrt::nvn::be::gpu
