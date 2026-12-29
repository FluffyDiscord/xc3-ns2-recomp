// SPDX-License-Identifier: GPL-3.0-or-later
// Frame generation ([dlss] frame_gen): the frame's inputs on their way from the upscaler's evaluation to the generator, and what the
// overlay shows about it. DLSS (framegen_dlss.h) generates when the game picture is finished and the presenter thread shows both pictures
// (nvn_framewarp.cpp); FSR 3 (framegen_ffx.h) works in its own swapchain.
#pragma once
#include <volk.h>

#include <cstdint>

#include "extras/ngx_core.h"
#include "nxrt/framewarp.h"

namespace nxrt::extras {

// [dlss] frame_gen (read once): 0 off; 1 (or dlss) DLSS; 3 (or fsr3) FSR 3 (framegen_ffx.h); 4 (or framewarp) Frame Warp (framewarp.h)
int framegen_mode();
bool framegen_dlss();        // mode 1: Streamline is needed
bool framegen_running();     // the chosen backend works (NVIDIA's runtime loaded, or the FSR 3 swapchain made)

struct FramegenTelemetry {
    bool requested = false;   // [dlss] frame_gen != 0
    bool available = false;   // active FG backend is initialized and usable
    bool active = false;      // actively interpolating frames right now
    int mode = 0;             // 0 off, 1 DLSS, 3 FSR 3
    double game_fps = 0.0;    // measured game presents/s (~0.5 s window)
    double shown_fps = 0.0;   // measured swapchain presents/s (~0.5 s window)
};
FramegenTelemetry framegen_telemetry();

// The Streamline frame token for DLSS SR's constants. Null without Streamline.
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
// thread, before framegen_present_begin or framegen_dlss_generate; used only when the frame's depth and motion were given.
void framegen_hudless(VkImage image, VkImageView view, VkFormat format, VkExtent2D size);

// DLSS, render thread, once per game picture: records the picture between the last game picture and this one into output (all GENERAL,
// the backbuffer's size and format). False: there is none to show (no inputs, the first picture, a cut, or NVIDIA's runtime refused).
bool framegen_dlss_generate(VkCommandBuffer cb, const NgxImage& picture, const NgxImage& output, bool hdr);
void framegen_dlss_shown(double game_fps, double shown_fps, bool generated);   // presenter thread: for the overlay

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
