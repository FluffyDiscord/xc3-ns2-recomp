// SPDX-License-Identifier: GPL-3.0-or-later
// Native versions of the game's hottest scene functions (game version 3.0.0): instance matrices, instance selection and map part LOD.
#pragma once

#include <cstdint>

#include "nxrt/abi.h"

namespace xc3 {

namespace scene {
struct InstanceManager;
struct View;
}  // namespace scene

// Registers the native versions on their entry hooks. Only for the 3.0.0 `main`; without the call the lifted functions run.
void arm_native_scene(uint64_t main_base);

// Writes the rows of a cell of plants that fade one by one, in place of main+0x1029620 and main+0x102a260. False: the cell holds no such plants.
bool write_fading_plant_rows(Ctx* c, scene::InstanceManager& manager, uint32_t cell_index, const scene::View& view, uint64_t buffer);

}  // namespace xc3
