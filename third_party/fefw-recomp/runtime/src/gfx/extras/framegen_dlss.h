// SPDX-License-Identifier: GPL-3.0-or-later
// DLSS Frame Generation ([dlss] frame_gen = dlss): NVIDIA's nvngx_dlssg.dll makes the picture between two game pictures, called through NGX
// as its programming guide describes. The runtime shows both itself (nvn_framewarp.cpp's presenter thread): Streamline's own presenting
// flips without vsync on Vulkan, whatever the swapchain and the driver's settings say.
#pragma once
#include "extras/ngx_core.h"
#include "nxrt/gfx.h"

namespace nxrt::extras {

struct DlssFgInputs {
    // GENERAL layout, one orientation. picture, hudless (optional) and output: the backbuffer's size and format, encoded for the display.
    NgxImage picture, hudless, depth, motion, output;
    float jitter_px[2] = {};
    float motion_to_px[2] = {1.0f, 1.0f};   // motion (previous minus current) times this is in pixels of the motion image
    bool depth_inverted = false, hdr = false;
    bool reset = false;                     // the picture before this one does not lead to it
};

bool dlss_fg_available();   // [dlss] frame_gen = dlss, and NVIDIA's runtime has not been found missing or refused
bool dlss_fg_ready();       // available and loaded (render thread; false until DLSS has started)
// Records the generation of the picture between the last evaluated picture and in.picture into cb. False: nothing recorded. Render thread.
bool dlss_fg_evaluate(gfx::Device& device, VkCommandBuffer cb, const DlssFgInputs& in);
void dlss_fg_release();     // releases the feature (GPU idle)

}  // namespace nxrt::extras
