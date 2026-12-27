// SPDX-License-Identifier: GPL-3.0-or-later
// Objects that blend into the ground, drawn with fewer waits (game version 3.0.0).
#pragma once

#include <cstdint>

namespace xc3 {

// Registers the native instance loop on its hooks. Only for the 3.0.0 `main`; without the call the game's own loop runs.
void arm_blended_objects(uint64_t main_base);

}  // namespace xc3
