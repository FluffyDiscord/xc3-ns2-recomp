// SPDX-License-Identifier: GPL-3.0-or-later
// main+0x10179e0 draws the objects that blend into what is below them. Their shaders read the pixel they draw to, so the game draws the
// instances of a mesh one at a time, each after a texture barrier. Here they go out as one draw behind one barrier: the replay orders
// their pixels, or draws them one at a time like the game (nvn_ordered_pixels.h).
// Structs mirror guest memory (guest pointers are host pointers). Only the fields used have names.
#include "xc3_blended_objects.h"

#include <cstddef>

#include "nxrt/abi.h"
#include "nxrt/hooks.h"
#include "xc3_scene.h"

namespace xc3 {
namespace {

using namespace scene;

struct MeshDraw {
    uint64_t mesh;
    uint32_t row_offset;
    uint32_t unused0;
    int32_t stream;
    uint32_t unused1;
    uint32_t instance_count;
};
static_assert(offsetof(MeshDraw, instance_count) == 24);

struct Mesh {
    uint32_t flags;
    uint32_t unused[1];
    uint16_t vertices;
    uint16_t indices;
};
static_assert(offsetof(Mesh, indices) == 10);

constexpr uint32_t kConstantsPerInstance = 0x8000000 | 0x200000;
constexpr uint32_t kDrawBarrier = 0x14;

struct LoopSite {
    uint32_t loop, end;
    uint32_t barrier_return, rows_return, draw_return;
};
constexpr LoopSite kPlainLoop = {0x1017c9c, 0x101801c, 0x1017d10, 0x1017cdc, 0x1017cf0};
constexpr LoopSite kOrderedLoop = {0x1017f2c, 0x101800c, 0x1017f74, 0x1017f90, 0x1017f54};

void leave_function(Ctx* c) {
    const uint64_t* saved = guest<const uint64_t>(c->x[31]);
    c->x[29] = saved[2];
    c->x[30] = saved[3];
    c->x[27] = saved[4];
    c->x[26] = saved[6];
    c->x[25] = saved[7];
    c->x[24] = saved[8];
    c->x[23] = saved[9];
    c->x[22] = saved[10];
    c->x[21] = saved[11];
    c->x[20] = saved[12];
    c->x[19] = saved[13];
    c->x[31] += 0x70;
}

// Runs at the start of the game's loop: x19 model, x20 mesh draw, x21 buffer of the instance rows, x25 mesh.
int draw_instances(Ctx* c, uint64_t, void* user) {
    const LoopSite& site = *static_cast<const LoopSite*>(user);
    const uint64_t model = c->x[19];
    const MeshDraw& draw = *guest<const MeshDraw>(c->x[20]);
    const Mesh& mesh = *guest<const Mesh>(draw.mesh);
    const bool has_own_constants = (mesh.flags & kConstantsPerInstance) != 0;
    if (has_own_constants || draw.instance_count < 2) return 0;

    c->x[0] = kDrawBarrier;
    call_guest(c, g_main_base + 0xfbe020, site.barrier_return);
    c->x[0] = c->x[21];
    c->x[1] = static_cast<uint32_t>(draw.stream);
    c->x[2] = draw.row_offset;
    c->x[3] = c->x[4] = 1;
    call_guest(c, g_main_base + 0xfbd8f0, site.rows_return);
    c->x[0] = load<uint64_t>(load<uint64_t>(model + 0x30) + 0x100);
    c->x[1] = mesh.indices;
    c->x[2] = draw.instance_count;
    call_guest(c, g_main_base + 0x10d0de0, site.draw_return);

    const bool clears_draw_order = &site == &kOrderedLoop;
    if (clears_draw_order) {
        *guest<uint16_t>(model + 0xaae) = 0;
        *guest<uint64_t>(model + 0xab8) &= ~uint64_t{0x800000};
    }
    leave_function(c);
    return 1;
}

}  // namespace

void arm_blended_objects(uint64_t main_base) {
    g_main_base = main_base;
    for (const LoopSite* site : {&kPlainLoop, &kOrderedLoop}) nxrt::hook_add_mid(main_base + site->loop, draw_instances, const_cast<LoopSite*>(site));
}

}  // namespace xc3
