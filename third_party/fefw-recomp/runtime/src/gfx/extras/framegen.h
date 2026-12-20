// SPDX-License-Identifier: GPL-3.0-or-later
// DLSS Frame Generation through Streamline ([dlss] frame_gen = 1, notes/framegen.md): the game renders and paces as before; Streamline's
// swapchain hooks add one generated frame per presented frame. Reflex and PCL markers (which DLSS-G requires) come from the render thread:
// the whole frame (DLSS evaluation, present) is built there, so one frame index serves the constants, the tags and the markers.
#pragma once
#include <volk.h>

#include <cstdint>

namespace nxrt::extras {

// [dlss] frame_gen (read once): 0 off; 1 (or dlss) DLSS-G, Streamline then also loads DLSS-G, Reflex and PCL; 2 DLSS-G loaded but kept
// off (A/B test aid); 3 (or fsr3) FSR 3 frame generation (framegen_ffx.h)
int framegen_mode();
bool framegen_requested();   // a frame generation mode (1, 2, 3); not Frame Warp (4, framewarp.h)
bool framegen_dlss();        // mode 1 or 2: Streamline is needed
bool framegen_running();     // the chosen backend works (DLSS-G supported, or the FSR 3 swapchain made)

struct FramegenTelemetry {
    bool requested = false;   // [dlss] frame_gen != 0
    bool available = false;   // active FG backend is initialized and usable
    bool active = false;      // actively interpolating frames right now
    int mode = 0;             // 0 off, 1 DLSS-G, 2 DLSS-G standby, 3 FSR 3 FG
    double game_fps = 0.0;    // measured game presents/s (~0.5 s window)
    double shown_fps = 0.0;   // measured swapchain presents/s (~0.5 s window)
};
FramegenTelemetry framegen_telemetry();

// The Streamline frame token for DLSS SR's constants (viewport 0). Without frame_gen: a new token per call, as before. With it: the frame
// the render thread is building (its index advances at each present; a second evaluation before the present takes the next index, since
// Streamline refuses two sets of constants in one frame). Null without Streamline.
void* sl_frame_token();

// The frame's depth (r32f) and motion vectors (rg16f, render UV units, previous minus current) of the rendered region, GENERAL layout, in
// the game's orientation (flip_y: the window is presented upside down, so these are flipped for the backbuffer). Render thread, from the
// DLSS evaluation; they are copied, so the caller may reuse its images.
struct FramegenInputs {
    VkImage depth = VK_NULL_HANDLE, motion = VK_NULL_HANDLE;
    VkExtent2D size = {};
    float jitter_px[2] = {};
    bool reset = false, depth_inverted = true, flip_y = false;
};
void framegen_inputs(void* gfx_device, VkCommandBuffer cb, const FramegenInputs& in);

// The scene without the UI at the backbuffer's size and format (GENERAL layout), drawn as the present draws (nvn_framegen.cpp). Render
// thread, before framegen_present_begin; tagged only when the frame's depth and motion were.
void framegen_hudless(VkCommandBuffer cb, VkImage image, VkImageView view, VkFormat format, VkExtent2D size);

// The present (render thread): before Renderer::end_frame and after it. The picture is the crop (x, y, w, h; empty: all) of a `src` large
// image, letterboxed into the backbuffer with keep_aspect, as the present passes draw it. again: the game's last frame shown once more (no
// new inputs: generation pauses).
// cb: the present's command buffer (still recording).
void framegen_present_begin(VkCommandBuffer cb, VkExtent2D backbuffer, VkExtent2D src, const int32_t crop[4], bool keep_aspect, bool again);
void framegen_present_end();
void framegen_swapchain_reset();   // renderer is idle, before replacing/destroying a swapchain
void framegen_shutdown(void* gfx_device);

// sl.interposer.dll's export `name` (temporal_dlss.cpp); null when Streamline was not started.
void* streamline_proc(const char* name);

}  // namespace nxrt::extras
