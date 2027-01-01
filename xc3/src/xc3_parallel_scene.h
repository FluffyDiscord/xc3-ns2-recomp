// SPDX-License-Identifier: GPL-3.0-or-later
// Selection of the visible grass, plants and small objects of a map on several threads (game version 3.0.0).
#pragma once

#include <cstdint>
#include <functional>

namespace xc3 {

// Drawing thread only: runs `work` on a worker, which is done with it before the recording of the scene starts.
void postpone(std::function<void()> work);

// Registers the parallel selection on its entry hooks. Call it before arm_native_scene; without the call the game's own loop runs.
// False: another hook already answers main+0x1025820, nothing was registered.
bool arm_parallel_scene(uint64_t main_base);

// Once, before the first map, both as in the settings: the parallel selection draws each plant of the grass `density` times (1: as the game
// does, at most 10), the copies close around it and only near the camera.
void set_grass_density(uint32_t density, float grass_distance);

}  // namespace xc3
