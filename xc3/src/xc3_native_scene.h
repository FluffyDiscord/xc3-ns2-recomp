// SPDX-License-Identifier: GPL-3.0-or-later
// Native versions of the game's hottest scene functions (game version 3.0.0): instance matrices, instance selection and map part LOD.
#pragma once

#include <cstdint>

namespace xc3 {

// Registers the native versions on their entry hooks. Only for the 3.0.0 `main`; without the call the lifted functions run.
void arm_native_scene(uint64_t main_base);

}  // namespace xc3
