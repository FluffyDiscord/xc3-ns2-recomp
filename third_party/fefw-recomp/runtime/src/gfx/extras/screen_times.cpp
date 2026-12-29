// SPDX-License-Identifier: GPL-3.0-or-later
#include "extras/screen_times.h"

#include <algorithm>
#include <vector>

#include "extras/framegen.h"
#include "nxrt/log.h"
#include "nxrt/screen_clock.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "gfx";
constexpr VkPresentStageFlagsEXT kShown = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT;

bool can_report_shown_time(const gfx::Device& dev) {
    VkSurfaceCapabilitiesPresentId2KHR id = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR};
    VkPresentTimingSurfaceCapabilitiesEXT timing = {VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT, &id};
    VkSurfaceCapabilities2KHR caps = {VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, &timing};
    VkPhysicalDeviceSurfaceInfo2KHR info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR};
    info.surface = dev.surface();
    const VkResult result = vkGetPhysicalDeviceSurfaceCapabilities2KHR(dev.physical(), &info, &caps);
    const bool has_shown_time = (timing.presentStageQueries & kShown) != 0;
    return result == VK_SUCCESS && id.presentId2Supported && timing.presentTimingSupported && has_shown_time;
}

}  // namespace

void ScreenTimes::prepare_swapchain(const gfx::Device& dev, VkSwapchainCreateInfoKHR* ci) {
    device_ = dev.device();
    // the other modes drop frames: a frame there has no refresh of its own
    const bool shows_every_frame = ci->presentMode == VK_PRESENT_MODE_FIFO_KHR || ci->presentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    // generated frames have no simulation of their own, and their swapchains present from elsewhere
    const bool can_ask = dev.features().present_timing && shows_every_frame && framegen_mode() == 0;
    is_asked_ = can_ask && can_report_shown_time(dev);
    timing_.presentStageQueries = kShown;
    if (is_asked_) ci->flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT | VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
}

void ScreenTimes::swapchain_created(VkSwapchainKHR swapchain) {
    swapchain_ = VK_NULL_HANDLE;
    waiting_ = 0;
    has_refresh_ = false;
    screen_clock().set_refresh(0.0);
    if (!is_asked_) return;
    if (vkSetSwapchainPresentTimingQueueSizeEXT(device_, swapchain, kQueueSize) != VK_SUCCESS) return;
    VkSwapchainTimeDomainPropertiesEXT domains = {VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT};
    if (vkGetSwapchainTimeDomainPropertiesEXT(device_, swapchain, &domains, nullptr) != VK_SUCCESS || !domains.timeDomainCount) return;
    std::vector<VkTimeDomainKHR> kinds(domains.timeDomainCount);
    std::vector<uint64_t> ids(domains.timeDomainCount);
    domains.pTimeDomains = kinds.data();
    domains.pTimeDomainIds = ids.data();
    if (vkGetSwapchainTimeDomainPropertiesEXT(device_, swapchain, &domains, nullptr) != VK_SUCCESS) return;
    const auto counter = std::find(kinds.begin(), kinds.end(), VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR);
    const size_t chosen = counter == kinds.end() ? 0 : static_cast<size_t>(counter - kinds.begin());
    domain_ = ids[chosen];
    swapchain_ = swapchain;
    NXLOG_I(kTag, "screen times: on (time domain %d of %u)", static_cast<int>(kinds[chosen]), domains.timeDomainCount);
}

void ScreenTimes::read_refresh() {
    VkSwapchainTimingPropertiesEXT refresh = {VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT};
    if (vkGetSwapchainTimingPropertiesEXT(device_, swapchain_, &refresh, &refresh_version_) != VK_SUCCESS) return;
    const bool is_first = !has_refresh_;
    has_refresh_ = true;
    // refreshInterval tells a fixed refresh from VRR, but NVIDIA's driver says "fixed" for both: the clock finds out by itself
    screen_clock().set_refresh(static_cast<double>(refresh.refreshDuration));
    if (is_first) NXLOG_I(kTag, "screen times: a refresh takes %.4f ms", static_cast<double>(refresh.refreshDuration) * 1e-6);
}

void ScreenTimes::add_to_present(uint64_t frame, uint64_t present_id, VkPresentInfoKHR* pi) {
    // @invariant a present without a free place in the driver's queue fails
    const uint64_t id = present_id ? present_id : present_id_ + 1;
    const bool can_ask = swapchain_ && waiting_ < kQueueSize && id > present_id_;
    if (!can_ask) return;
    ++waiting_;
    present_id_ = id;
    frames_[present_id_ % frames_.size()] = frame;
    timing_.timeDomainId = domain_;
    timings_.pNext = pi->pNext;
    timings_.swapchainCount = 1;
    timings_.pTimingInfos = &timing_;
    id_.pNext = &timings_;
    id_.swapchainCount = 1;
    id_.pPresentIds = &present_id_;
    pi->pNext = &id_;
}

void ScreenTimes::collect() {
    if (!swapchain_) return;
    if (!has_refresh_) read_refresh();
    std::array<VkPresentStageTimeEXT, kQueueSize> shown{};
    std::array<VkPastPresentationTimingEXT, kQueueSize> reports{};
    for (size_t i = 0; i < reports.size(); ++i) {
        reports[i].sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT;
        reports[i].presentStageCount = 1;
        reports[i].pPresentStages = &shown[i];
    }
    VkPastPresentationTimingInfoEXT info = {VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT};
    info.swapchain = swapchain_;
    VkPastPresentationTimingPropertiesEXT past = {VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT};
    past.presentationTimingCount = kQueueSize;
    past.pPresentationTimings = reports.data();
    const VkResult result = vkGetPastPresentationTimingEXT(device_, &info, &past);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) return;
    if (has_refresh_ && past.timingPropertiesCounter != refresh_version_) read_refresh();
    for (uint32_t i = 0; i < past.presentationTimingCount; ++i) {
        if (!reports[i].reportComplete) continue;
        waiting_ -= (std::min)(waiting_, 1u);
        const uint64_t frame = frames_[reports[i].presentId % frames_.size()];
        const bool was_shown = reports[i].presentStageCount != 0 && shown[i].time != 0;
        if (was_shown && frame) screen_clock().note_shown(frame, shown[i].time);
    }
}

}  // namespace nxrt::extras
