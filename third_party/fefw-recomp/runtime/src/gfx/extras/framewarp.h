// SPDX-License-Identifier: GPL-3.0-or-later
// NVIDIA Reflex 2 Frame Warp ([dlss] frame_gen = framewarp): the newest rendered picture turned to the newest camera. NVIDIA's runtime
// (nvngx_latewarp.dll, NGX feature 15, supplied by the player next to the Streamline DLLs) is reached through the NGX core Streamline
// already loaded and initialised for DLSS on this Vulkan device (_nvngx.dll), as JeanueOW/reflex2warp does on D3D12.
#pragma once
#include <volk.h>

#include <cstdint>

namespace nxrt::extras {

bool framewarp_requested();   // [dlss] frame_gen = framewarp (DLSS Frame Generation is then off)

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
    VkExtent2D depth_size = {};              // the depth's used region (the render size), from its top-left corner
    bool depth_inverted = false;
    bool rendered_frame = true;              // the first warp of a newly rendered picture
    WarpCameras cameras;
};

// Records one warp into cb (outside any render pass). False: nothing recorded (no runtime, no DLSS device, or NGX refused; logged once).
bool framewarp_evaluate(VkDevice device, VkCommandBuffer cb, const WarpInputs& in);

}  // namespace nxrt::extras
