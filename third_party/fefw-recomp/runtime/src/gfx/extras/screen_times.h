// SPDX-License-Identifier: GPL-3.0-or-later
// VK_EXT_present_timing: asks the driver when each presented frame reached the screen and hands the times to nxrt::screen_clock().
#pragma once
#include <array>
#include <cstdint>

#include "nxrt/gfx.h"

namespace nxrt::extras {

class ScreenTimes {
public:
    void prepare_swapchain(const gfx::Device& dev, VkSwapchainCreateInfoKHR* ci);
    void swapchain_created(VkSwapchainKHR swapchain);

    // Around vkQueuePresentKHR, under the queue's lock. frame: the simulation id the picture shows, 0 for none. present_id: the one Reflex
    // gave the present, 0 for none.
    void add_to_present(uint64_t frame, uint64_t present_id, VkPresentInfoKHR* pi);
    void collect();

private:
    void read_refresh();

    static constexpr uint32_t kQueueSize = 16;

    VkDevice device_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    bool is_asked_ = false;   // for the swapchain being created
    uint64_t domain_ = 0, refresh_version_ = 0;
    bool has_refresh_ = false;
    uint64_t present_id_ = 0;
    uint32_t waiting_ = 0;
    std::array<uint64_t, 64> frames_{};   // by present id
    VkPresentId2KHR id_ = {VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR};
    VkPresentTimingInfoEXT timing_ = {VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT};
    VkPresentTimingsInfoEXT timings_ = {VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT};
};

}  // namespace nxrt::extras
