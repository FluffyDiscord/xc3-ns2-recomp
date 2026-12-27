// SPDX-License-Identifier: GPL-3.0-or-later
// Selection of the visible grass, plants and small objects of a map on several threads (game version 3.0.0).
#pragma once

#include <cstdint>

namespace xc3 {

// Registers the parallel selection on its entry hooks. Call it before arm_native_scene; without the call the game's own loop runs.
// False: another hook already answers main+0x1025820, nothing was registered.
bool arm_parallel_scene(uint64_t main_base);

}  // namespace xc3
