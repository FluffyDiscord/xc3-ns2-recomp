// SPDX-License-Identifier: GPL-3.0-or-later
// The picture shown before the game starts while shaders are prepared: a sword whose light blade is the progress bar. Everything is drawn in
// code from shapes and gradients; there is no image file.
#pragma once
#include <cstdint>

#include "imgui.h"

namespace nxrt::gfx {

struct ShaderScreenView {
    uint64_t done = 0, total = 0;
    double seconds_left = -1.0;      // below 0: not known yet
    double time = 0.0;               // seconds since the screen came up: clouds, wind, blinking
    double end = 0.0;                // after the last shader: the flash, then the picture closes around the face, and is gone at 2.8
};

void draw_shader_screen(ImDrawList* list, ImFont* font, ImVec2 size, const ShaderScreenView& view);

}  // namespace nxrt::gfx
