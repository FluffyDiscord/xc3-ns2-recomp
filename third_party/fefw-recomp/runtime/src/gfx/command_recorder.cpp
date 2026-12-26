// SPDX-License-Identifier: GPL-3.0-or-later
#include "command_recorder.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <thread>

#include <immintrin.h>

#include "nxrt/diag.h"
#include "nxrt/ftrace.h"
#include "nxrt/log.h"

namespace nxrt::gfx::recorder {
namespace {

using detail::Entry;

constexpr const char* kTag = "gfx.record";
constexpr size_t kRingBytes = 2u << 20;   // the writer cycles through all of it: this much of the L3 cache is taken from the game
constexpr size_t kAlignment = 16;
constexpr uint64_t kPublishEvery = 128;   // entries

std::unique_ptr<std::byte[]> g_ring;
std::thread g_thread;
std::atomic<bool> g_running{false};
std::atomic<bool> g_stop{false};
std::atomic<std::thread::id> g_writer{};
bool g_installed = false;
std::atomic<VkCommandBuffer> g_open[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};   // the submission's command buffer and its prologue

// writer
uint64_t g_head = 0;          // stream positions never wrap: the ring offset is position % kRingBytes
uint64_t g_known_tail = 0;
uint64_t g_written = 0;       // entries
Entry* g_last = nullptr;

// shared, a cache line each
alignas(64) std::atomic<uint64_t> g_published{0};
alignas(64) std::atomic<uint64_t> g_done{0};
alignas(64) std::atomic<uint64_t> g_tail{0};
alignas(64) Entry g_first = {};   // stands before the first entry

void publish() {
    if (g_published.load(std::memory_order_relaxed) == g_written) return;
    g_published.store(g_written, std::memory_order_release);
    g_published.notify_one();
}

uint64_t wait_for_entries(uint64_t done) {
    for (int spin = 0; spin < 256; ++spin) {
        const uint64_t published = g_published.load(std::memory_order_acquire);
        if (published != done) return published;
        _mm_pause();
    }
    g_published.wait(done, std::memory_order_acquire);
    return g_published.load(std::memory_order_acquire);
}

void thread_main() {
    log_set_thread_name("nvn-record");
    diag_register_thread("nvn-record", nullptr);
    uint64_t done = 0;
    // @invariant the last entry that ran stays in the ring: the writer still sets its `next`
    Entry* last = &g_first;
    while (!g_stop.load(std::memory_order_acquire)) {
        const uint64_t published = wait_for_entries(done);
        NXFT("record");
        while (done != published) {
            Entry* entry = last->next;
            entry->run(entry);
            g_tail.store(last->end, std::memory_order_release);
            last = entry;
            ++done;
        }
        g_done.store(done, std::memory_order_release);
        g_done.notify_all();
    }
}

bool is_streamed(VkCommandBuffer cb) {
    return cb == g_open[0].load(std::memory_order_relaxed) || cb == g_open[1].load(std::memory_order_relaxed);
}

// The driver's function behind one of volk's pointers.
template <auto* Pointer>
inline std::remove_pointer_t<decltype(Pointer)> driver = nullptr;

template <auto* Pointer>
void redirect(std::remove_pointer_t<decltype(Pointer)> writer) {
    driver<Pointer> = *Pointer;
    if (*Pointer) *Pointer = writer;
}

// ---- commands whose arguments are all values ---------------------------------------------------------------------------------------------
template <auto* Pointer, class Function = std::remove_pointer_t<decltype(Pointer)>>
struct ByValue;

template <auto* Pointer, class... Args>
struct ByValue<Pointer, void(VKAPI_PTR*)(VkCommandBuffer, Args...)> {
    static void VKAPI_CALL write(VkCommandBuffer cb, Args... args) {
        if (!is_streamed(cb)) return driver<Pointer>(cb, args...);
        post([=] { driver<Pointer>(cb, args...); });
    }
};

template <auto*... Pointers>
void redirect_by_value() {
    (redirect<Pointers>(ByValue<Pointers>::write), ...);
}

// ---- commands with arrays ----------------------------------------------------------------------------------------------------------------
template <auto* Pointer, class... Args>
void call_direct(VkCommandBuffer cb, Args... args) {
    const DirectScope scope;
    driver<Pointer>(cb, args...);
}

template <class T>
bool has_chain(const T* values, uint32_t count) {
    return std::any_of(values, values + count, [](const T& value) { return value.pNext != nullptr; });
}

void VKAPI_CALL write_bind_descriptor_sets(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first, uint32_t count,
                                           const VkDescriptorSet* sets, uint32_t offset_count, const uint32_t* offsets) {
    if (!is_streamed(cb)) return driver<&vkCmdBindDescriptorSets>(cb, point, layout, first, count, sets, offset_count, offsets);
    sets = keep(sets, count);
    offsets = keep(offsets, offset_count);
    post([=] { driver<&vkCmdBindDescriptorSets>(cb, point, layout, first, count, sets, offset_count, offsets); });
}

void VKAPI_CALL write_push_constants(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size,
                                     const void* values) {
    if (!is_streamed(cb)) return driver<&vkCmdPushConstants>(cb, layout, stages, offset, size, values);
    const std::byte* kept = keep(static_cast<const std::byte*>(values), size);
    post([=] { driver<&vkCmdPushConstants>(cb, layout, stages, offset, size, kept); });
}

void VKAPI_CALL write_push_descriptor_set(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t set, uint32_t count,
                                          const VkWriteDescriptorSet* writes) {
    if (!is_streamed(cb)) return driver<&vkCmdPushDescriptorSetKHR>(cb, point, layout, set, count, writes);
    if (has_chain(writes, count)) return call_direct<&vkCmdPushDescriptorSetKHR>(cb, point, layout, set, count, writes);
    auto* kept = const_cast<VkWriteDescriptorSet*>(keep(writes, count));
    for (uint32_t i = 0; i < count; ++i) {
        VkWriteDescriptorSet& write = kept[i];
        switch (write.descriptorType) {
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: write.pBufferInfo = keep(write.pBufferInfo, write.descriptorCount); break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: write.pTexelBufferView = keep(write.pTexelBufferView, write.descriptorCount); break;
            default: write.pImageInfo = keep(write.pImageInfo, write.descriptorCount); break;
        }
    }
    post([=] { driver<&vkCmdPushDescriptorSetKHR>(cb, point, layout, set, count, kept); });
}

void VKAPI_CALL write_set_viewport(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkViewport* viewports) {
    if (!is_streamed(cb)) return driver<&vkCmdSetViewport>(cb, first, count, viewports);
    viewports = keep(viewports, count);
    post([=] { driver<&vkCmdSetViewport>(cb, first, count, viewports); });
}

void VKAPI_CALL write_set_scissor(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkRect2D* scissors) {
    if (!is_streamed(cb)) return driver<&vkCmdSetScissor>(cb, first, count, scissors);
    scissors = keep(scissors, count);
    post([=] { driver<&vkCmdSetScissor>(cb, first, count, scissors); });
}

void VKAPI_CALL write_set_viewport_with_count(VkCommandBuffer cb, uint32_t count, const VkViewport* viewports) {
    if (!is_streamed(cb)) return driver<&vkCmdSetViewportWithCount>(cb, count, viewports);
    viewports = keep(viewports, count);
    post([=] { driver<&vkCmdSetViewportWithCount>(cb, count, viewports); });
}

void VKAPI_CALL write_set_scissor_with_count(VkCommandBuffer cb, uint32_t count, const VkRect2D* scissors) {
    if (!is_streamed(cb)) return driver<&vkCmdSetScissorWithCount>(cb, count, scissors);
    scissors = keep(scissors, count);
    post([=] { driver<&vkCmdSetScissorWithCount>(cb, count, scissors); });
}

void VKAPI_CALL write_set_blend_constants(VkCommandBuffer cb, const float constants[4]) {
    if (!is_streamed(cb)) return driver<&vkCmdSetBlendConstants>(cb, constants);
    const float* kept = keep(constants, 4);
    post([=] { driver<&vkCmdSetBlendConstants>(cb, kept); });
}

void VKAPI_CALL write_set_depth_bias2(VkCommandBuffer cb, const VkDepthBiasInfoEXT* info) {
    if (!is_streamed(cb)) return driver<&vkCmdSetDepthBias2EXT>(cb, info);
    VkDepthBiasInfoEXT kept = *info;
    const auto* representation = static_cast<const VkDepthBiasRepresentationInfoEXT*>(info->pNext);
    const bool is_known = !representation || (representation->sType == VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT && !representation->pNext);
    if (!is_known) return call_direct<&vkCmdSetDepthBias2EXT>(cb, info);
    kept.pNext = keep(representation, 1);
    post([=] { driver<&vkCmdSetDepthBias2EXT>(cb, &kept); });
}

void VKAPI_CALL write_bind_vertex_buffers(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets) {
    if (!is_streamed(cb)) return driver<&vkCmdBindVertexBuffers>(cb, first, count, buffers, offsets);
    buffers = keep(buffers, count);
    offsets = keep(offsets, count);
    post([=] { driver<&vkCmdBindVertexBuffers>(cb, first, count, buffers, offsets); });
}

void VKAPI_CALL write_bind_vertex_buffers2(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets,
                                           const VkDeviceSize* sizes, const VkDeviceSize* strides) {
    if (!is_streamed(cb)) return driver<&vkCmdBindVertexBuffers2>(cb, first, count, buffers, offsets, sizes, strides);
    buffers = keep(buffers, count);
    offsets = keep(offsets, count);
    sizes = keep(sizes, count);
    strides = keep(strides, count);
    post([=] { driver<&vkCmdBindVertexBuffers2>(cb, first, count, buffers, offsets, sizes, strides); });
}

void VKAPI_CALL write_begin_transform_feedback(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets) {
    if (!is_streamed(cb)) return driver<&vkCmdBeginTransformFeedbackEXT>(cb, first, count, buffers, offsets);
    buffers = keep(buffers, count);
    offsets = keep(offsets, count);
    post([=] { driver<&vkCmdBeginTransformFeedbackEXT>(cb, first, count, buffers, offsets); });
}

void VKAPI_CALL write_end_transform_feedback(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets) {
    if (!is_streamed(cb)) return driver<&vkCmdEndTransformFeedbackEXT>(cb, first, count, buffers, offsets);
    buffers = keep(buffers, count);
    offsets = keep(offsets, count);
    post([=] { driver<&vkCmdEndTransformFeedbackEXT>(cb, first, count, buffers, offsets); });
}

void VKAPI_CALL write_bind_transform_feedback_buffers(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkBuffer* buffers,
                                                      const VkDeviceSize* offsets, const VkDeviceSize* sizes) {
    if (!is_streamed(cb)) return driver<&vkCmdBindTransformFeedbackBuffersEXT>(cb, first, count, buffers, offsets, sizes);
    buffers = keep(buffers, count);
    offsets = keep(offsets, count);
    sizes = keep(sizes, count);
    post([=] { driver<&vkCmdBindTransformFeedbackBuffersEXT>(cb, first, count, buffers, offsets, sizes); });
}

template <class T>
bool is_too_large(uint32_t count) {
    return sizeof(T) * count > detail::kLargestKept;
}

void VKAPI_CALL write_copy_buffer(VkCommandBuffer cb, VkBuffer from, VkBuffer to, uint32_t count, const VkBufferCopy* regions) {
    if (!is_streamed(cb)) return driver<&vkCmdCopyBuffer>(cb, from, to, count, regions);
    if (is_too_large<VkBufferCopy>(count)) return call_direct<&vkCmdCopyBuffer>(cb, from, to, count, regions);
    regions = keep(regions, count);
    post([=] { driver<&vkCmdCopyBuffer>(cb, from, to, count, regions); });
}

void VKAPI_CALL write_copy_buffer_to_image(VkCommandBuffer cb, VkBuffer from, VkImage to, VkImageLayout layout, uint32_t count,
                                           const VkBufferImageCopy* regions) {
    if (!is_streamed(cb)) return driver<&vkCmdCopyBufferToImage>(cb, from, to, layout, count, regions);
    if (is_too_large<VkBufferImageCopy>(count)) return call_direct<&vkCmdCopyBufferToImage>(cb, from, to, layout, count, regions);
    regions = keep(regions, count);
    post([=] { driver<&vkCmdCopyBufferToImage>(cb, from, to, layout, count, regions); });
}

void VKAPI_CALL write_copy_image_to_buffer(VkCommandBuffer cb, VkImage from, VkImageLayout layout, VkBuffer to, uint32_t count,
                                           const VkBufferImageCopy* regions) {
    if (!is_streamed(cb)) return driver<&vkCmdCopyImageToBuffer>(cb, from, layout, to, count, regions);
    if (is_too_large<VkBufferImageCopy>(count)) return call_direct<&vkCmdCopyImageToBuffer>(cb, from, layout, to, count, regions);
    regions = keep(regions, count);
    post([=] { driver<&vkCmdCopyImageToBuffer>(cb, from, layout, to, count, regions); });
}

void VKAPI_CALL write_copy_buffer_to_image2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2* info) {
    if (!is_streamed(cb)) return driver<&vkCmdCopyBufferToImage2>(cb, info);
    const bool is_plain = !info->pNext && !has_chain(info->pRegions, info->regionCount) && !is_too_large<VkBufferImageCopy2>(info->regionCount);
    if (!is_plain) return call_direct<&vkCmdCopyBufferToImage2>(cb, info);
    VkCopyBufferToImageInfo2 kept = *info;
    kept.pRegions = keep(info->pRegions, info->regionCount);
    post([=] { driver<&vkCmdCopyBufferToImage2>(cb, &kept); });
}

void VKAPI_CALL write_copy_image_to_buffer2(VkCommandBuffer cb, const VkCopyImageToBufferInfo2* info) {
    if (!is_streamed(cb)) return driver<&vkCmdCopyImageToBuffer2>(cb, info);
    const bool is_plain = !info->pNext && !has_chain(info->pRegions, info->regionCount) && !is_too_large<VkBufferImageCopy2>(info->regionCount);
    if (!is_plain) return call_direct<&vkCmdCopyImageToBuffer2>(cb, info);
    VkCopyImageToBufferInfo2 kept = *info;
    kept.pRegions = keep(info->pRegions, info->regionCount);
    post([=] { driver<&vkCmdCopyImageToBuffer2>(cb, &kept); });
}

template <auto* Pointer, class Region>
void VKAPI_CALL write_image_to_image(VkCommandBuffer cb, VkImage from, VkImageLayout from_layout, VkImage to, VkImageLayout to_layout, uint32_t count,
                                     const Region* regions) {
    if (!is_streamed(cb)) return driver<Pointer>(cb, from, from_layout, to, to_layout, count, regions);
    if (is_too_large<Region>(count)) return call_direct<Pointer>(cb, from, from_layout, to, to_layout, count, regions);
    regions = keep(regions, count);
    post([=] { driver<Pointer>(cb, from, from_layout, to, to_layout, count, regions); });
}

void VKAPI_CALL write_blit_image(VkCommandBuffer cb, VkImage from, VkImageLayout from_layout, VkImage to, VkImageLayout to_layout, uint32_t count,
                                 const VkImageBlit* regions, VkFilter filter) {
    if (!is_streamed(cb)) return driver<&vkCmdBlitImage>(cb, from, from_layout, to, to_layout, count, regions, filter);
    if (is_too_large<VkImageBlit>(count)) return call_direct<&vkCmdBlitImage>(cb, from, from_layout, to, to_layout, count, regions, filter);
    regions = keep(regions, count);
    post([=] { driver<&vkCmdBlitImage>(cb, from, from_layout, to, to_layout, count, regions, filter); });
}

void VKAPI_CALL write_update_buffer(VkCommandBuffer cb, VkBuffer to, VkDeviceSize offset, VkDeviceSize size, const void* values) {
    if (!is_streamed(cb)) return driver<&vkCmdUpdateBuffer>(cb, to, offset, size, values);
    const std::byte* kept = keep(static_cast<const std::byte*>(values), size);
    post([=] { driver<&vkCmdUpdateBuffer>(cb, to, offset, size, kept); });
}

void VKAPI_CALL write_clear_attachments(VkCommandBuffer cb, uint32_t count, const VkClearAttachment* attachments, uint32_t rect_count,
                                        const VkClearRect* rects) {
    if (!is_streamed(cb)) return driver<&vkCmdClearAttachments>(cb, count, attachments, rect_count, rects);
    if (is_too_large<VkClearRect>(rect_count)) return call_direct<&vkCmdClearAttachments>(cb, count, attachments, rect_count, rects);
    attachments = keep(attachments, count);
    rects = keep(rects, rect_count);
    post([=] { driver<&vkCmdClearAttachments>(cb, count, attachments, rect_count, rects); });
}

template <auto* Pointer, class Value>
void VKAPI_CALL write_clear_image(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const Value* value, uint32_t count,
                                  const VkImageSubresourceRange* ranges) {
    if (!is_streamed(cb)) return driver<Pointer>(cb, image, layout, value, count, ranges);
    value = keep(value, 1);
    ranges = keep(ranges, count);
    post([=] { driver<Pointer>(cb, image, layout, value, count, ranges); });
}

void VKAPI_CALL write_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo* info) {
    if (!is_streamed(cb)) return driver<&vkCmdBeginRendering>(cb, info);
    const bool has_any_chain = info->pNext || has_chain(info->pColorAttachments, info->colorAttachmentCount) ||
                               (info->pDepthAttachment && info->pDepthAttachment->pNext) || (info->pStencilAttachment && info->pStencilAttachment->pNext);
    if (has_any_chain) return call_direct<&vkCmdBeginRendering>(cb, info);
    VkRenderingInfo kept = *info;
    kept.pColorAttachments = keep(info->pColorAttachments, info->colorAttachmentCount);
    kept.pDepthAttachment = keep(info->pDepthAttachment, 1);
    kept.pStencilAttachment = keep(info->pStencilAttachment, 1);
    post([=] { driver<&vkCmdBeginRendering>(cb, &kept); });
}

void VKAPI_CALL write_pipeline_barrier2(VkCommandBuffer cb, const VkDependencyInfo* info) {
    if (!is_streamed(cb)) return driver<&vkCmdPipelineBarrier2>(cb, info);
    const bool has_any_chain = info->pNext || has_chain(info->pMemoryBarriers, info->memoryBarrierCount) ||
                               has_chain(info->pBufferMemoryBarriers, info->bufferMemoryBarrierCount) ||
                               has_chain(info->pImageMemoryBarriers, info->imageMemoryBarrierCount);
    if (has_any_chain) return call_direct<&vkCmdPipelineBarrier2>(cb, info);
    VkDependencyInfo kept = *info;
    kept.pMemoryBarriers = keep(info->pMemoryBarriers, info->memoryBarrierCount);
    kept.pBufferMemoryBarriers = keep(info->pBufferMemoryBarriers, info->bufferMemoryBarrierCount);
    kept.pImageMemoryBarriers = keep(info->pImageMemoryBarriers, info->imageMemoryBarrierCount);
    post([=] { driver<&vkCmdPipelineBarrier2>(cb, &kept); });
}

void VKAPI_CALL write_pipeline_barrier(VkCommandBuffer cb, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags,
                                       uint32_t memory_count, const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers,
                                       uint32_t image_count, const VkImageMemoryBarrier* images) {
    if (!is_streamed(cb)) return driver<&vkCmdPipelineBarrier>(cb, from, to, flags, memory_count, memory, buffer_count, buffers, image_count, images);
    const bool has_any_chain = has_chain(memory, memory_count) || has_chain(buffers, buffer_count) || has_chain(images, image_count);
    if (has_any_chain)
        return call_direct<&vkCmdPipelineBarrier>(cb, from, to, flags, memory_count, memory, buffer_count, buffers, image_count, images);
    memory = keep(memory, memory_count);
    buffers = keep(buffers, buffer_count);
    images = keep(images, image_count);
    post([=] { driver<&vkCmdPipelineBarrier>(cb, from, to, flags, memory_count, memory, buffer_count, buffers, image_count, images); });
}

void VKAPI_CALL write_begin_label(VkCommandBuffer cb, const VkDebugUtilsLabelEXT* label) {
    if (!is_streamed(cb)) return driver<&vkCmdBeginDebugUtilsLabelEXT>(cb, label);
    VkDebugUtilsLabelEXT kept = *label;
    kept.pLabelName = keep(label->pLabelName, std::strlen(label->pLabelName) + 1);
    post([=] { driver<&vkCmdBeginDebugUtilsLabelEXT>(cb, &kept); });
}

}  // namespace

namespace detail {

void* reserve(size_t bytes) {
    uint64_t at = (g_head + kAlignment - 1) & ~uint64_t{kAlignment - 1};
    const bool crosses_end = at % kRingBytes + bytes > kRingBytes;
    if (crosses_end) at = (at / kRingBytes + 1) * kRingBytes;
    g_head = at + bytes;
    if (g_head - g_known_tail > kRingBytes) {
        NXFT_MIN("record.full", 20000);
        publish();
        for (g_known_tail = g_tail.load(std::memory_order_acquire); g_head - g_known_tail > kRingBytes; g_known_tail = g_tail.load(std::memory_order_acquire))
            std::this_thread::yield();
    }
    return g_ring.get() + at % kRingBytes;
}

void append(Entry* entry) {
    entry->next = nullptr;
    entry->end = g_head;
    g_last->next = entry;
    g_last = entry;
    ++g_written;
    if (g_written % kPublishEvery == 0) publish();
}

}  // namespace detail

void install(bool enabled) {
    g_installed = enabled;
    if (!enabled) return;
    redirect_by_value<&vkCmdBindPipeline, &vkCmdBindIndexBuffer, &vkCmdDraw, &vkCmdDrawIndexed, &vkCmdDrawIndirect, &vkCmdDrawIndexedIndirect,
                      &vkCmdDrawIndirectCount, &vkCmdDrawIndexedIndirectCount, &vkCmdDrawIndirectByteCountEXT, &vkCmdDispatch, &vkCmdDispatchIndirect,
                      &vkCmdEndRendering, &vkCmdFillBuffer, &vkCmdBeginQuery, &vkCmdEndQuery, &vkCmdBeginQueryIndexedEXT, &vkCmdEndQueryIndexedEXT,
                      &vkCmdResetQueryPool, &vkCmdCopyQueryPoolResults, &vkCmdWriteTimestamp, &vkCmdWriteTimestamp2, &vkCmdSetCheckpointNV,
                      &vkCmdEndDebugUtilsLabelEXT, &vkCmdSetCullMode, &vkCmdSetFrontFace, &vkCmdSetPrimitiveTopology, &vkCmdSetPrimitiveRestartEnable,
                      &vkCmdSetRasterizerDiscardEnable, &vkCmdSetLineWidth, &vkCmdSetDepthTestEnable, &vkCmdSetDepthWriteEnable, &vkCmdSetDepthCompareOp,
                      &vkCmdSetDepthBoundsTestEnable, &vkCmdSetDepthBounds, &vkCmdSetDepthBiasEnable, &vkCmdSetDepthBias, &vkCmdSetStencilTestEnable,
                      &vkCmdSetStencilOp, &vkCmdSetStencilCompareMask, &vkCmdSetStencilWriteMask, &vkCmdSetStencilReference>();
    redirect<&vkCmdBindDescriptorSets>(write_bind_descriptor_sets);
    redirect<&vkCmdPushConstants>(write_push_constants);
    redirect<&vkCmdPushDescriptorSetKHR>(write_push_descriptor_set);
    redirect<&vkCmdSetViewport>(write_set_viewport);
    redirect<&vkCmdSetScissor>(write_set_scissor);
    redirect<&vkCmdSetViewportWithCount>(write_set_viewport_with_count);
    redirect<&vkCmdSetScissorWithCount>(write_set_scissor_with_count);
    redirect<&vkCmdSetBlendConstants>(write_set_blend_constants);
    redirect<&vkCmdSetDepthBias2EXT>(write_set_depth_bias2);
    redirect<&vkCmdBindVertexBuffers>(write_bind_vertex_buffers);
    redirect<&vkCmdBindVertexBuffers2>(write_bind_vertex_buffers2);
    redirect<&vkCmdBeginTransformFeedbackEXT>(write_begin_transform_feedback);
    redirect<&vkCmdEndTransformFeedbackEXT>(write_end_transform_feedback);
    redirect<&vkCmdBindTransformFeedbackBuffersEXT>(write_bind_transform_feedback_buffers);
    redirect<&vkCmdCopyBuffer>(write_copy_buffer);
    redirect<&vkCmdCopyBufferToImage>(write_copy_buffer_to_image);
    redirect<&vkCmdCopyImageToBuffer>(write_copy_image_to_buffer);
    redirect<&vkCmdCopyBufferToImage2>(write_copy_buffer_to_image2);
    redirect<&vkCmdCopyImageToBuffer2>(write_copy_image_to_buffer2);
    redirect<&vkCmdCopyImage>(write_image_to_image<&vkCmdCopyImage, VkImageCopy>);
    redirect<&vkCmdResolveImage>(write_image_to_image<&vkCmdResolveImage, VkImageResolve>);
    redirect<&vkCmdBlitImage>(write_blit_image);
    redirect<&vkCmdUpdateBuffer>(write_update_buffer);
    redirect<&vkCmdClearAttachments>(write_clear_attachments);
    redirect<&vkCmdClearColorImage>(write_clear_image<&vkCmdClearColorImage, VkClearColorValue>);
    redirect<&vkCmdClearDepthStencilImage>(write_clear_image<&vkCmdClearDepthStencilImage, VkClearDepthStencilValue>);
    redirect<&vkCmdBeginRendering>(write_begin_rendering);
    redirect<&vkCmdPipelineBarrier>(write_pipeline_barrier);
    redirect<&vkCmdPipelineBarrier2>(write_pipeline_barrier2);
    redirect<&vkCmdBeginDebugUtilsLabelEXT>(write_begin_label);
    vkCmdPushDescriptorSetWithTemplateKHR = nullptr;   // the size of its data is not known here: callers push their writes instead
}

bool is_running() { return g_running.load(std::memory_order_relaxed); }

void start() {
    if (!g_installed || is_running()) return;
    if (!g_ring) g_ring = std::make_unique_for_overwrite<std::byte[]>(kRingBytes);
    g_head = g_known_tail = g_written = 0;
    g_first = {};
    g_last = &g_first;
    g_published.store(0);
    g_done.store(0);
    g_tail.store(0);
    g_stop.store(false);
    g_running.store(true);
    g_thread = std::thread(thread_main);
    NXLOG_I(kTag, "commands are recorded and submitted on a thread of their own");
}

void stop() {
    if (!is_running()) return;
    // @invariant the writer thread has ended: this thread writes the last entry
    post([] { g_stop.store(true, std::memory_order_release); });
    publish();
    g_thread.join();
    g_running.store(false);
    forget_open();
}

void begin(VkCommandBuffer cb) {
    static constexpr VkCommandBufferBeginInfo kInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                                                       nullptr};
    post([=] {
        const VkResult result = vkBeginCommandBuffer(cb, &kInfo);
        if (result != VK_SUCCESS) NXLOG_E(kTag, "vkBeginCommandBuffer failed (%d)", static_cast<int>(result));
    });
    if (!is_running()) return;
    g_writer.store(std::this_thread::get_id(), std::memory_order_relaxed);
    auto& slot = g_open[0].load(std::memory_order_relaxed) ? g_open[1] : g_open[0];
    slot.store(cb, std::memory_order_relaxed);
}

void end(VkCommandBuffer cb) {
    post([=] {
        const VkResult result = vkEndCommandBuffer(cb);
        if (result != VK_SUCCESS) NXLOG_E(kTag, "vkEndCommandBuffer failed (%d)", static_cast<int>(result));
    });
    for (auto& open : g_open)
        if (open.load(std::memory_order_relaxed) == cb) open.store(VK_NULL_HANDLE, std::memory_order_relaxed);
}

void flush() {
    if (is_running()) publish();
}

void forget_open() {
    for (auto& open : g_open) open.store(VK_NULL_HANDLE, std::memory_order_relaxed);
}

void drain() {
    if (!is_running()) return;
    const std::thread::id self = std::this_thread::get_id();
    if (self == g_thread.get_id()) return;
    if (self == g_writer.load(std::memory_order_relaxed)) publish();
    const uint64_t wanted = g_published.load(std::memory_order_acquire);
    uint64_t done = g_done.load(std::memory_order_acquire);
    if (done >= wanted) return;
    NXFT("record.drain");
    for (; done < wanted; done = g_done.load(std::memory_order_acquire)) g_done.wait(done, std::memory_order_acquire);
}

DirectScope::DirectScope() : open_{g_open[0].load(std::memory_order_relaxed), g_open[1].load(std::memory_order_relaxed)} {
    drain();
    forget_open();
}

DirectScope::~DirectScope() {
    for (int i = 0; i < 2; ++i) g_open[i].store(open_[i], std::memory_order_relaxed);
}

}  // namespace nxrt::gfx::recorder
