// SPDX-License-Identifier: GPL-3.0-or-later
// The presenter thread of Frame Warp and DLSS Frame Generation: the render thread fills one of three slots per game frame, this thread owns
// the swapchain. Frame Warp shows each slot once, warped to the newest camera input; DLSS Frame Generation shows the slot's generated
// picture and, half a game frame later, the game's own.
#pragma once

#include <functional>
#include <mutex>

#include "extras/framewarp.h"
#include "nvn_gpu_internal.h"
#include "nvn_present_pass.h"

namespace nxrt::nvn::be::gpu {

// depth: R32F in GENERAL, render size, the game's orientation; it must hold the frame's depth until that frame's present
void fw_note_depth(VkImage depth, VkExtent2D size, bool depth_inverted);

struct FwPresent {
    const extras::WarpCamera* camera = nullptr;
    VkExtent2D source = {};
    int32_t crop[4] = {};
    bool keep_aspect = true;
};

// Render thread, per game present: when true, fill a slot (begin, end, submit) instead of presenting.
bool fw_presenter_owns();
bool fw_fill_begin(Frame& f, gfx::FrameInfo* fi);
void fw_fill_end(Texture* presented, Frame& f, const gfx::FrameInfo& fi, VkImageView src, const FwPresent& at,
                 const std::function<void(VkImageView, VkImageView)>& draw);
void fw_fill_submit(gfx::Renderer::SubmitPrefix* pre);

// @invariant held around every use of the Renderer's swapchain (begin_frame to end_frame, the pre-frame hook)
std::mutex& fw_swapchain_mutex();

void fw_shutdown();   // render thread

}  // namespace nxrt::nvn::be::gpu
