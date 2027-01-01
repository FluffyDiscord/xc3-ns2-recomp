// SPDX-License-Identifier: GPL-3.0-or-later
// Glowing materials on HDR output. XC3 writes a material's glow (item outlines, lamps, the lines on characters) into the scene first, often more
// than ten times white: a display that clips at white shows it white, in HDR it would sit at the display's peak. Right before the lighting draws
// into the scene, only the glow is in it, and it is limited there to below twice white. Smoke, motion blur and bloom then work with that.
#pragma once
#include "nvn_gpu_internal.h"

namespace nxrt::nvn::be::gpu {

void glow_note_material_target(Texture* t);       // replay, a G-buffer draw: t is the target its glow goes to
bool glow_is_ready(Texture* t);                   // replay, before a draw into colour target t: true = call glow_limit now, with no pass open
void glow_limit(Frame& f, Texture* scene);
void glow_keep_white(Frame& f, Texture* white);   // at the tone map, with no pass open: its 1x1 white level, for the next frame

}  // namespace nxrt::nvn::be::gpu
