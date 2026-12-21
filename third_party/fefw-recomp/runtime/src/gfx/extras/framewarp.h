// SPDX-License-Identifier: GPL-3.0-or-later
// NVIDIA Reflex 2 Frame Warp ([dlss] frame_gen = framewarp): the newest rendered picture turned to the newest camera. NVIDIA's runtime
// (nvngx_latewarp.dll, NGX feature 15, supplied by the player next to the Streamline DLLs) is reached through the NGX core Streamline
// already loaded and initialised for DLSS on this Vulkan device (_nvngx.dll), as JeanueOW/reflex2warp does on D3D12.
#pragma once
#include <volk.h>

#include <cstdint>
#include <mutex>

#include "nxrt/framewarp.h"

namespace nxrt::extras {

struct WarpImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;
};

// The cameras of one warp: row-major 4x4, row-vector convention (clip = position * world_to_view * view_to_clip), as NGX wants.
struct WarpCameras {
    float target_world_to_view[16], target_view_to_clip[16];
    float rendered_world_to_view[16], rendered_view_to_clip[16];
};

struct WarpInputs {
    WarpImage hudless, depth, output;        // output: storage image at the output size, every image in VK_IMAGE_LAYOUT_GENERAL
    WarpImage backbuffer, ui_color_alpha;    // optional pair: the HUD stays where it is
    VkRect2D picture = {};                   // the 3D picture's rectangle in output, hudless, backbuffer and mask (letterbox bars left out)
    VkExtent2D depth_size = {};              // the depth's used region (the render size), from its top-left corner
    bool depth_inverted = false;
    WarpCameras cameras;
};

// Records one warp into cb (outside any render pass). False: nothing recorded (no runtime, no DLSS device, or NGX refused; logged once).
// Runs under ngx_mutex(), which DLSS's evaluation takes too: the presenter thread and the render thread never call NGX at once.
bool framewarp_evaluate(VkDevice device, VkCommandBuffer cb, const WarpInputs& in);
std::mutex& ngx_mutex();
bool framewarp_available();   // requested, and NVIDIA's runtime has not been found missing or refused
bool framewarp_ready();       // available and NVIDIA's runtime is loaded (render thread; false until DLSS has started)
void framewarp_shutdown();    // releases the NGX feature (render thread, GPU idle)

// One frame's camera as framewarp_note_camera got it, with the time it was noted (FrameLimiter::now_ns).
struct WarpCamera {
    float view[16] = {}, projection[16] = {}, eye[3] = {};
    FrameWarpOrbit orbit;
    uint64_t noted_ns = 0;
    bool valid = false;
};

// The game's present call (game thread): the camera noted last, which is this frame's; the present carries it to the render thread.
// Not valid when no camera was noted since the last present (menus, loading, films).
WarpCamera framewarp_frame_camera();

// The cameras of a warp shown now: rendered = c, target = c turned about its pivot by the stick input since c was noted, as the
// game turns it (c.orbit). depth_minus_one: NVN clip depth is -1..1.
WarpCameras framewarp_cameras_now(const WarpCamera& c, bool depth_minus_one);

}  // namespace nxrt::extras
