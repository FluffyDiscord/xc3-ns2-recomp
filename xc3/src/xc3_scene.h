// SPDX-License-Identifier: GPL-3.0-or-later
// What the native scene functions (xc3_native_scene.cpp) and the parallel grass walk (xc3_parallel_scene.cpp) share: guest structs, calls into
// the game and the visibility tests.
// Structs mirror guest memory (guest pointers are host pointers). Only the fields used have names.
#pragma once

#include <emmintrin.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "nxrt/abi.h"

namespace xc3::scene {

inline uint64_t g_main_base = 0;

template <typename T>
T* guest(uint64_t address) {
    return reinterpret_cast<T*>(address);
}

template <typename T>
T load(uint64_t address) {
    return *guest<const T>(address);
}

template <typename T>
uint64_t to_guest(const T* pointer) {
    return reinterpret_cast<uint64_t>(pointer);
}

inline uint64_t get_engine() { return load<uint64_t>(g_main_base + 0x1b408c0); }

// ---- guest memory -------------------------------------------------------------------------------------------------------------------

struct Vec3 {
    float x, y, z;
};

inline float dot(Vec3 a, Vec3 b) { return (a.x * b.x + a.y * b.y) + a.z * b.z; }

struct FrustumPlane {
    Vec3 normal;
    uint32_t unused0;
    float distance;
    uint32_t unused1[3];
};
static_assert(sizeof(FrustumPlane) == 32);

struct View {
    std::byte unused0[1312];
    Vec3 position;
    std::byte unused1[244];
    FrustumPlane planes[5];
    std::byte unused2[640];
    Vec3 lod_position;
    std::byte unused3[636];
    uint8_t is_instant;   // no fading this frame
    uint8_t streams_all_groups;
    std::byte unused4[6];
    uint32_t skips_fades;
};
static_assert(offsetof(View, planes) == 1568);
static_assert(offsetof(View, lod_position) == 2368);
static_assert(offsetof(View, is_instant) == 3016);
static_assert(offsetof(View, streams_all_groups) == 3017);
static_assert(offsetof(View, skips_fades) == 3024);

struct InstancePoint {
    Vec3 position;
    uint8_t color[4];

    uint8_t get_angle() const { return color[3]; }
    uint8_t get_size_index() const { return color[3] & 0xf; }   // also the slot of the draw counts
};
static_assert(sizeof(InstancePoint) == 16);

struct InstanceType {
    uint16_t unused0;
    uint16_t size_percent;
    uint32_t unused1;
    float radius;
    float far_distance;
    uint32_t unused2[2];
};
static_assert(sizeof(InstanceType) == 24);

struct MemberFunction {
    uint64_t address;
    int64_t adjustment;   // twice the offset of `this`; odd: `address` is an offset into the vtable
};

struct SolidList {
    int32_t count;
    InstancePoint** points;
    SolidList* next;
    MemberFunction append;
};
static_assert(offsetof(SolidList, append) == 24);

struct FadedList {
    int32_t count;
    InstancePoint** points;
    uint8_t* alphas;
    FadedList* next;
    MemberFunction append;
};
static_assert(offsetof(FadedList, append) == 32);

struct DrawCell {
    uint16_t* solid_counts;
    uint32_t* solid_offset;
    uint16_t* faded_counts;
    uint32_t* faded_offset;
    uint16_t instance_count;
    uint16_t flags;
    uint16_t type;
    uint16_t draw_count;
    uint32_t slots_offset;   // the slot of each draw, in the buffer of the rows
    uint16_t slots_size;
    uint16_t slot_size;
    SolidList* solid;
    FadedList* faded;
};
static_assert(sizeof(DrawCell) == 64);

struct InstanceBlock {
    uint16_t count;
    uint16_t flags;
    Vec3 center;
    float radius;
    std::byte unused0[12];
    float fade;
    float reach;   // ours, the game leaves it zero: no plant is farther from the center
    InstanceBlock* next;
    std::byte unused1[40];
    std::byte instances[1][32];
};
static_assert(offsetof(InstanceBlock, fade) == 32);
static_assert(offsetof(InstanceBlock, next) == 40);
static_assert(offsetof(InstanceBlock, instances) == 88);

struct Plant {
    InstancePoint point;
    Vec3 normal;
    float fade;
};
static_assert(sizeof(Plant) == sizeof(InstanceBlock::instances[0]));

inline Plant* get_plants(InstanceBlock& block) { return reinterpret_cast<Plant*>(block.instances); }

struct InstanceManager {
    std::byte unused0[16];
    SolidList** solid;   // the first part of the lists of each cell; the cell has the last one
    FadedList** faded;
    DrawCell* cells;
    std::byte unused1[24];
    uint64_t fader;
    uint64_t pool;
    InstanceType* types;
};
static_assert(offsetof(InstanceManager, solid) == 16);
static_assert(offsetof(InstanceManager, fader) == 64);
static_assert(offsetof(InstanceManager, types) == 80);

struct BlockGroup {
    uint8_t plants_a_side;   // of a tile
    uint8_t method;          // 3: a jittered grid
    uint8_t unused0[2];
    uint8_t cell;
    uint8_t tile_class;      // of the grid, 0: 5 m
    uint8_t unused1[6];

    // The others are flowers, single tufts and flat decoration
    bool is_grass() const { return method == 3 && tile_class == 0; }
    float get_grass_spacing() const { return 5.0f / static_cast<float>(plants_a_side); }
};
static_assert(sizeof(BlockGroup) == 12);

struct BlockSet {
    int32_t* group_count;
    BlockGroup* groups;
    std::byte unused0[328];
    InstanceBlock** blocks;
};
static_assert(offsetof(BlockSet, blocks) == 344);

// ---- calls into the game --------------------------------------------------------------------------------------------------------------

// The stack frame of the replaced function, with its frame record: game functions called from here and stack traces see the usual stack.
class GuestFrame {
public:
    GuestFrame(Ctx* c, uint64_t size, uint64_t record_offset) : c_(c), stack_(c->x[31]), frame_(c->x[29]), link_(c->x[30]) {
        c->x[31] = stack_ - size;
        c->x[29] = c->x[31] + record_offset;
        uint64_t* record = guest<uint64_t>(c->x[29]);
        record[0] = frame_;
        record[1] = link_;
    }
    ~GuestFrame() {
        c_->x[31] = stack_;
        c_->x[29] = frame_;
        c_->x[30] = link_;
    }
    GuestFrame(const GuestFrame&) = delete;
    GuestFrame& operator=(const GuestFrame&) = delete;

private:
    Ctx* c_;
    uint64_t stack_, frame_, link_;
};

inline void set_float_argument(Ctx* c, float value) {
    c->v[0] = {};
    c->v[0].f[0] = value;
}

inline void call_guest(Ctx* c, uint64_t target, uint32_t return_offset) {
    c->x[30] = g_main_base + return_offset;
    call_indirect(c, target);
}

// A distance setting: its hook sits on this site and multiplies one register.
inline float read_distance_scale(Ctx* c, uint32_t site_offset, int scaled_register) {
    const V128 saved = c->v[scaled_register];
    c->v[scaled_register].f[0] = 1.0f;
    nx_site_inline(c, g_main_base + site_offset);
    const float scale = c->v[scaled_register].f[0];
    c->v[scaled_register] = saved;
    return scale;
}

inline void append_instance(Ctx* c, InstanceManager* manager, const MemberFunction& append, void* list, void* item, uint32_t cell,
                            uint32_t return_offset) {
    const uint64_t self = to_guest(manager) + static_cast<uint64_t>(append.adjustment >> 1);
    const bool is_virtual = (append.adjustment & 1) != 0;
    const uint64_t target = is_virtual ? load<uint64_t>(load<uint64_t>(self) + append.address) : append.address;
    c->x[0] = self;
    c->x[1] = reinterpret_cast<uint64_t>(list);
    c->x[2] = reinterpret_cast<uint64_t>(item);
    c->x[3] = cell;
    call_guest(c, target, return_offset);
}

// ---- visibility -----------------------------------------------------------------------------------------------------------------------

inline bool is_outside(const View& view, Vec3 center, float radius) {
    for (const FrustumPlane& plane : view.planes) {
        if (plane.distance + dot(center, plane.normal) > radius) return true;
    }
    return false;
}

// The distances at which instances of one type fade, change and end
struct InstanceRange {
    float radius, near_replaced_sq, near_shown_sq, near_end_sq, fade_length, fade_start, fade_start_sq, far_sq;

    InstanceRange(float type_radius, float far_distance, float lod_offset) {
        const auto square = [](float value) { return value * value; };
        radius = type_radius;
        near_replaced_sq = square(std::fma(radius, 1.7f, lod_offset));
        near_shown_sq = square(std::fma(radius, 2.5f, lod_offset));
        near_end_sq = square(std::fma(radius, 3.3f, lod_offset));
        fade_length = far_distance * 0.05f;
        fade_start = far_distance - fade_length;
        fade_start_sq = square(fade_start);
        far_sq = square(far_distance);
    }

    float get_far_alpha(float distance_sq) const { return 1.0f - (std::sqrt(distance_sq) - fade_start) / fade_length; }
};

// Tests four instances at a time against the view
class InstanceTest {
public:
    explicit InstanceTest(const View& view) : position_(view.position) {
        for (uint32_t i = 0; i < 5; ++i) {
            const FrustumPlane& plane = view.planes[i];
            planes_[i] = {_mm_set1_ps(plane.normal.x), _mm_set1_ps(plane.normal.y), _mm_set1_ps(plane.normal.z), _mm_set1_ps(plane.distance)};
        }
    }

    template <typename Show>
    void visit_visible(InstancePoint* base, const uint32_t* indices, uint32_t count, const InstanceRange& range, Show show) const {
        for (uint32_t first = 0; first < count; first += 4) {
            const uint32_t lane_count = std::min(4u, count - first);
            InstancePoint* points[4];
            for (uint32_t lane = 0; lane < 4; ++lane) points[lane] = base + indices[first + std::min(lane, lane_count - 1)];

            alignas(16) float distances_sq[4];
            uint32_t visible = find_visible(points, range, distances_sq) & ((1u << lane_count) - 1u);
            for (; visible != 0; visible &= visible - 1) {
                const int lane = std::countr_zero(visible);
                show(points[lane], distances_sq[lane]);
            }
        }
    }

private:
    struct PlaneLanes {
        __m128 x, y, z, distance;
    };

    uint32_t find_visible(InstancePoint* const (&points)[4], const InstanceRange& range, float (&distances_sq)[4]) const {
        __m128 x = _mm_loadu_ps(&points[0]->position.x);
        __m128 y = _mm_loadu_ps(&points[1]->position.x);
        __m128 z = _mm_loadu_ps(&points[2]->position.x);
        __m128 packed = _mm_loadu_ps(&points[3]->position.x);
        _MM_TRANSPOSE4_PS(x, y, z, packed);
        const __m128 dx = _mm_sub_ps(x, _mm_set1_ps(position_.x));
        const __m128 dy = _mm_sub_ps(y, _mm_set1_ps(position_.y));
        const __m128 dz = _mm_sub_ps(z, _mm_set1_ps(position_.z));
        const __m128 distance_sq = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_mul_ps(dz, dz));
        _mm_store_ps(distances_sq, distance_sq);
        const int in_range = _mm_movemask_ps(_mm_cmple_ps(distance_sq, _mm_set1_ps(range.far_sq)));
        if (in_range == 0) return 0;

        const __m128 radius = _mm_set1_ps(range.radius);
        __m128 outside = _mm_setzero_ps();
        for (const PlaneLanes& plane : planes_) {
            const __m128 along = _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, plane.x), _mm_mul_ps(y, plane.y)), _mm_mul_ps(z, plane.z));
            outside = _mm_or_ps(outside, _mm_cmpgt_ps(_mm_add_ps(plane.distance, along), radius));
        }
        return static_cast<uint32_t>(in_range & ~_mm_movemask_ps(outside));
    }

    Vec3 position_;
    PlaneLanes planes_[5];
};

// ---- instance blocks ------------------------------------------------------------------------------------------------------------------

struct BlockFade {
    float value;
    uint16_t flags;
};

inline BlockFade advance_fade(BlockFade fade, float step, bool skips_fades) {
    const bool is_fading_out = (fade.flags & 0xc) == 4;
    if (is_fading_out) {
        const float value = fp_sub32(fade.value, step);
        const bool is_done = skips_fades || value <= 0.0f;
        return {is_done ? 0.0f : value, fade.flags};
    }
    const float value = fp_add32(step, fade.value);
    const bool is_done = skips_fades || value >= 1.0f;
    if (!is_done) return {value, fade.flags};
    return {1.0f, static_cast<uint16_t>(fade.flags & 0xff7f)};
}

inline float get_block_radius(uint16_t flags) {
    constexpr float kSmallest = std::bit_cast<float>(0x40e24630u);
    if (flags & 0x40) return kSmallest * 8.0f;
    if (flags & 0x20) return kSmallest * 4.0f;
    if (flags & 0x200) return kSmallest * 2.0f;
    return kSmallest;
}

inline uint32_t get_slot(uint32_t address) { return ((address >> 8) + (address >> 16) + (address >> 24)) & 0xfu; }

// The slot of an instance is a hash of its address without the low 8 bits, so all instances of one 256-byte page share it.
template <typename Visit>
void visit_slots(const InstanceBlock& block, Visit visit) {
    const uint32_t stride = sizeof block.instances[0];
    uint32_t address = static_cast<uint32_t>(to_guest(block.instances));
    for (uint32_t first = 0; first < block.count;) {
        const uint32_t in_page = std::min(block.count - first, (256u - (address & 0xffu) + stride - 1u) / stride);
        visit(first, in_page, get_slot(address));
        address += in_page * stride;
        first += in_page;
    }
}

inline void count_block_instances(uint16_t* counts, const InstanceBlock& block) {
    visit_slots(block, [counts](uint32_t, uint32_t count, uint32_t slot) { counts[slot] = static_cast<uint16_t>(counts[slot] + count); });
}

}  // namespace xc3::scene
