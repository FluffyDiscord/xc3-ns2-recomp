// SPDX-License-Identifier: GPL-3.0-or-later
// Native versions of functions the drawing thread spends much of its time in. They write the same bytes and call the same game functions in
// the same order as the lifted ones they replace; the textures of a material are bound the same, but joined:
//   main+0x1027b40  one 28-byte half-float row per selected instance
//   main+0x1029620  the same for plants that fade one by one and bend away from the characters
//   main+0x102a260  the same for plants that only fade
//   main+0x1025820  selects blocks of instances (grass) and fades them in and out
//   main+0x10262c0  selects single instances by distance and view
//   main+0x10e58c0  walks the tree of a map's parts
//   main+0x10e5b60  picks the LOD of one map part, with its box and occluder tests
//   main+0x103ed00  the scale and world box of one model, from its bones or from its own box
//   main+0x10e3c40  marks the materials and textures a map's visible meshes use, and what still waits for a texture
//   main+0xf9fff0   the six planes of a turned box
//   main+0x1104200  binds the textures of a material
//   main+0xfb7fe0   binds a constant buffer where the current program reads it
//   main+0xfb67a0   copies constants
//   main+0x10f21fc  the last part of main+0x10f0c60: joins the light lists of all cells of the view into one
//   main+0xfb75e0, 0xfb7680, 0xfb7700, 0xfb6100   find a sampler, block, block member or option of a program by its name
// One hook lets the lifted function run: main+0x103ddb0 (moves a model's vertices) first has the model's bones and matrices filled.
// Structs mirror guest memory (guest pointers are host pointers). Only the fields these functions use have names.
#include "xc3_native_scene.h"

#include <immintrin.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <numbers>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/nvn_backend.h"
#include "xc3_parallel_scene.h"
#include "xc3_scene.h"

namespace xc3 {
namespace {

using namespace scene;

bool g_has_max_lod = false;

Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, float factor) { return {a.x * factor, a.y * factor, a.z * factor}; }

float call_sinf(Ctx* c, float angle, uint32_t return_offset) {
    set_float_argument(c, angle);
    call_guest(c, g_main_base + 0x1492ae0, return_offset);
    return c->v[0].f[0];
}

float call_cosf(Ctx* c, float angle, uint32_t return_offset) {
    set_float_argument(c, angle);
    call_guest(c, g_main_base + 0x1492af0, return_offset);
    return c->v[0].f[0];
}

// ---- main+0x1027b40: instance rows --------------------------------------------------------------------------------------------------

struct TransientBuffer {
    uint64_t unused0;
    uint32_t used;
    uint32_t unused1;
    uint32_t base;
    uint32_t unused2;
    uint64_t memory;
};
static_assert(offsetof(TransientBuffer, memory) == 24);

// cos, sin, 1 and -sin of every angle byte, from the game's own sinf and cosf.
struct TurnTable {
    alignas(16) float turns[256][4];

    explicit TurnTable(Ctx* c) {
        const GuestFrame frame(c, 176, 80);
        for (uint32_t angle = 0; angle < 256; ++angle) {
            const float radians = static_cast<float>(angle) * (std::numbers::pi_v<float> / 128.0f);
            const float sine = call_sinf(c, radians, 0x1027e94);
            const float cosine = call_cosf(c, radians, 0x1027ea4);
            turns[angle][0] = cosine;
            turns[angle][1] = sine;
            turns[angle][2] = 1.0f;
            turns[angle][3] = -sine;
        }
    }
};

const TurnTable& get_turn_table(Ctx* c) {
    static const TurnTable table(c);
    return table;
}

struct InstanceRow {
    uint16_t halves[12];
    uint8_t color[4];
};
static_assert(sizeof(InstanceRow) == 28);

// The game's half float (main+0xfbf6e0): the exponent is clamped to the normal range and the fraction is cut, so zero becomes 2^-14.
uint16_t pack_half(float value) {
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const uint32_t exponent = std::clamp((bits >> 23) & 0xffu, 113u, 142u) - 112u;
    return static_cast<uint16_t>(((bits >> 16) & 0x8000u) | (exponent << 10) | ((bits >> 13) & 0x3ffu));
}

[[gnu::target("sse4.1")]] __m128i pack_halves(__m128 low, __m128 high) {
    const __m128i a = _mm_castps_si128(low);
    const __m128i b = _mm_castps_si128(high);
    const __m128i sign_exponent = _mm_packus_epi32(_mm_srli_epi32(a, 23), _mm_srli_epi32(b, 23));
    const __m128i fraction = _mm_packus_epi32(_mm_srli_epi32(_mm_slli_epi32(a, 9), 22), _mm_srli_epi32(_mm_slli_epi32(b, 9), 22));
    const __m128i exponent = _mm_and_si128(sign_exponent, _mm_set1_epi16(0xff));
    const __m128i clamped = _mm_max_epi16(_mm_min_epi16(exponent, _mm_set1_epi16(142)), _mm_set1_epi16(113));
    const __m128i field = _mm_slli_epi16(_mm_sub_epi16(clamped, _mm_set1_epi16(112)), 10);
    const __m128i sign = _mm_slli_epi16(_mm_and_si128(sign_exponent, _mm_set1_epi16(0x100)), 7);
    return _mm_or_si128(_mm_or_si128(sign, field), fraction);
}

class RowWriter {
public:
    [[gnu::target("sse4.1")]] RowWriter(const TurnTable& table, Vec3 camera, float size)
        : table_(table),
          camera_(camera),
          size_(size),
          size_step_(fp_mul32(fp_add32(size, size), 1.0f / 32.0f)),
          // @invariant below this bound rounding 1 + index * step to double first never changes the float the game's fused multiply-add gives
          has_plain_sizes_(std::fabs(size_step_) < 0x1p40f),
          origin_(_mm_setr_ps(std::floor(camera.x), std::floor(camera.y), std::floor(camera.z), 0.0f)) {}

    void write(const InstancePoint& point, InstanceRow& row) const { write(point, {point.get_angle(), point.get_size_index(), 0.0f}, row); }

    struct Pose {
        uint8_t angle;
        uint8_t size_index;
        float lift;
    };

    [[gnu::target("sse4.1")]] void write(const InstancePoint& point, Pose pose, InstanceRow& row) const {
        const float size = static_cast<float>(1.0 + static_cast<double>(pose.size_index) * static_cast<double>(size_step_)) - size_;
        const __m128 basis = _mm_mul_ps(_mm_load_ps(table_.turns[pose.angle]), _mm_set1_ps(size));
        const __m128 position_mask = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
        const __m128 position = _mm_and_ps(_mm_loadu_ps(&point.position.x), position_mask);
        const __m128 lifted = _mm_add_ps(position, _mm_setr_ps(-0.0f, pose.lift, -0.0f, 0.0f));
        const __m128 offset = _mm_sub_ps(lifted, origin_);
        const bool has_nan = _mm_movemask_ps(_mm_cmpunord_ps(offset, offset)) != 0;
        if (has_nan || !has_plain_sizes_) return write_exact(point, pose, row);

        // halves: cos, sin, size, -sin, x, y, z, 0
        const __m128i halves = pack_halves(basis, offset);
        const __m128i first = _mm_shuffle_epi8(halves, _mm_setr_epi8(0, 1, 14, 15, 2, 3, 8, 9, 14, 15, 4, 5, 14, 15, 10, 11));
        const __m128i last = _mm_shuffle_epi8(halves, _mm_setr_epi8(6, 7, 14, 15, 0, 1, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&row.halves[0]), first);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(&row.halves[8]), last);
        std::memcpy(row.color, point.color, sizeof row.color);
    }

private:
    // One operation at a time with the game's NaN rules.
    [[gnu::noinline]] void write_exact(const InstancePoint& point, Pose pose, InstanceRow& row) const {
        const float* turn = table_.turns[pose.angle];
        const float size = fp_sub32(fp_fma32(static_cast<float>(pose.size_index), size_step_, 1.0f), size_);
        const float cosine = fp_mul32(turn[0], size);
        const float sine = fp_mul32(turn[1], size);
        const float x = fp_sub32(point.position.x, fp_frint32(camera_.x, 2));
        const float y = fp_sub32(fp_add32(point.position.y, pose.lift), fp_frint32(camera_.y, 2));
        const float z = fp_sub32(point.position.z, fp_frint32(camera_.z, 2));
        const float cells[12] = {cosine, 0.0f, sine, x, 0.0f, size, 0.0f, y, fp_neg32(sine), 0.0f, cosine, z};
        std::transform(std::begin(cells), std::end(cells), row.halves, pack_half);
        std::memcpy(row.color, point.color, sizeof row.color);
    }

    const TurnTable& table_;
    Vec3 camera_;
    float size_;
    float size_step_;
    bool has_plain_sizes_;
    __m128 origin_;
};

uint32_t sum_counts(const uint16_t* counts) {
    uint32_t sum = 0;
    for (uint32_t slot = 0; slot < 32; ++slot) sum += counts[slot];
    return sum;
}

uint16_t saturate_count(uint32_t count) { return static_cast<uint16_t>(std::min(count, 0xffffu)); }
uint32_t align_to_32(uint32_t size) { return size + (-size & 31u); }

void write_solid_rows(const RowWriter& writer, const SolidList* list, InstanceRow* row) {
    for (; list != nullptr; list = list->next) {
        for (int32_t i = 0; i < list->count; ++i) writer.write(*list->points[i], *row++);
    }
}

void write_faded_rows(const RowWriter& writer, const FadedList* list, InstanceRow* row) {
    for (; list != nullptr; list = list->next) {
        for (int32_t i = 0; i < list->count; ++i, ++row) {
            writer.write(*list->points[i], *row);
            row->color[3] = list->alphas[i];
        }
    }
}

bool has_points(const FadedList* list) {
    for (; list != nullptr; list = list->next) {
        if (list->count > 0) return true;
    }
    return false;
}

int write_instance_rows(Ctx* c, uint64_t, void*) {
    DrawCell& cell = *guest<DrawCell>(c->x[1]);
    if (cell.instance_count == 0) return 1;

    TransientBuffer& buffer = *guest<TransientBuffer>(c->x[2]);
    const SolidList* solid = guest<const SolidList>(c->x[3]);
    const FadedList* faded = guest<const FadedList>(c->x[4]);
    const float size = c->v[0].f[0];
    const TurnTable& table = get_turn_table(c);

    const uint32_t offset = align_to_32(buffer.used);
    buffer.used = offset;
    InstanceRow* const rows = guest<InstanceRow>(buffer.memory + static_cast<uint32_t>(buffer.base + offset));
    cell.slots_offset = 0;
    cell.slots_size = 0;
    cell.draw_count = 1;
    *cell.solid_offset = offset;

    const uint32_t solid_count = sum_counts(cell.solid_counts);
    const uint32_t faded_count = sum_counts(cell.faded_counts);
    const uint32_t row_size = sizeof(InstanceRow);
    const uint32_t solid_size = align_to_32(solid_count * row_size);
    cell.solid_counts[0] = saturate_count(solid_count);
    cell.faded_counts[0] = saturate_count(faded_count);
    *cell.faded_offset = solid_size + offset;
    buffer.used += solid_size + faded_count * row_size;

    const uint64_t camera = load<uint64_t>(get_engine() + 2824);
    const RowWriter writer(table, load<const View*>(camera + 16)->position, size);
    const bool has_faded = has_points(faded);
    if (has_faded) cell.flags |= 8;

    InstanceRow* const faded_rows = guest<InstanceRow>(to_guest(rows) + solid_size);
    if (t_postpones_rows) {
        postpone([writer, solid, rows] { write_solid_rows(writer, solid, rows); });
        if (has_faded) postpone([writer, faded, faded_rows] { write_faded_rows(writer, faded, faded_rows); });
        return 1;
    }
    write_solid_rows(writer, solid, rows);
    write_faded_rows(writer, faded, faded_rows);
    return 1;
}

// ---- main+0x1029620 and main+0x102a260: rows of plants that fade one by one ------------------------------------------------------------

constexpr uint32_t kSlotCount = 32;
constexpr uint16_t kFadesPlants = 1;
constexpr uint16_t kBendsPlants = 4;

// What pushes plants down: the characters, at most six.
class PlantPushers {
public:
    explicit PlantPushers(uint64_t pool) : count_(std::min<uint64_t>(load<uint64_t>(pool + 0xb200), std::size(positions_))) {
        for (uint64_t i = 0; i < count_; ++i) positions_[i] = load<Vec3>(pool + 0xb1a0 + i * 16);
    }

    float get_lift(Vec3 plant) const {
        for (uint64_t i = 0; i < count_; ++i) {
            const Vec3 offset = positions_[i] - plant;
            const float distance_squared = dot(offset, offset);
            if (distance_squared <= 0.16000001f) return -0.8f;
            if (distance_squared <= 1.0f) return ((std::sqrt(distance_squared) - 0.4f) / -0.6f + 1.0f) * -0.8f;
        }
        return 0.0f;
    }

private:
    Vec3 positions_[6];
    uint64_t count_;
};

// The rows of one cell. Plants that bend have a draw for each slot, the others one for all. The rows of a draw: first the solid ones, then the
// faded ones.
class FadingPlantRows {
public:
    FadingPlantRows(Ctx* c, InstanceManager& manager, uint32_t cell_index, const View& view, uint64_t buffer)
        : cell_(manager.cells[cell_index]),
          solid_(manager.solid_blocks[cell_index]),
          faded_(manager.faded_blocks[cell_index]),
          bends_((cell_.flags & kBendsPlants) != 0),
          pushers_(manager.pool),
          view_position_(view.position),
          skips_fades_(view.skips_fades != 0),
          writer_(get_turn_table(c), view.position, static_cast<float>(manager.types[cell_index].size_percent) * 0.01f) {
        const uint64_t engine = get_engine();
        const bool fades_near = (load<uint8_t>(engine + 0x1cd44) & 1) != 0;
        const float near_distance = fades_near ? fp_fma32(manager.types[cell_.type].radius, 2.5f, load<float>(engine + 0x1cd48)) : 0.0f;
        near_distance_squared_ = near_distance * near_distance;
        fade_step_ = load<float>(engine + 0x4ab4) * 0.1f;
        TransientBuffer& rows_buffer = *guest<TransientBuffer>(buffer);
        rows_buffer.used = align_to_32(rows_buffer.used);
        if (bends_) reserve_slots(rows_buffer);
        else reserve_one_draw(rows_buffer);
    }

    void write() {
        for (const SolidBlockList* list = solid_; list != nullptr; list = list->next) {
            for (int32_t i = 0; i < list->count; ++i) write_solid(*list->blocks[i]);
        }
        for (const FadedBlockList* list = faded_; list != nullptr; list = list->next) {
            for (int32_t i = 0; i < list->count; ++i) fade(*list->blocks[i]);
        }
        place_faded_rows();
        for (const FadedBlockList* list = faded_; list != nullptr; list = list->next) {
            for (int32_t i = 0; i < list->count; ++i) write_faded(*list->blocks[i]);
        }
    }

private:
    void reserve_one_draw(TransientBuffer& buffer) {
        rows_ = buffer.memory + static_cast<uint32_t>(buffer.base + buffer.used);
        rows_offset_ = buffer.used;
        cell_.draw_count = 1;
        cell_.slots_offset = 0;
        cell_.slots_size = 0;
        const uint32_t size = reserve_draw(0, 0, sum_counts(cell_.solid_counts), sum_counts(cell_.faded_counts));
        buffer.used = rows_offset_ + size + 64;
    }

    void reserve_slots(TransientBuffer& buffer) {
        const uint32_t slots_offset = buffer.used;
        const uint32_t slots_size = kSlotCount * sizeof(uint32_t);
        uint32_t* const slots = guest<uint32_t>(buffer.memory + static_cast<uint32_t>(buffer.base + slots_offset));
        rows_ = to_guest(slots + kSlotCount);
        rows_offset_ = slots_offset + slots_size;
        cell_.draw_count = 0;
        cell_.slots_offset = slots_offset;
        cell_.slots_size = static_cast<uint16_t>(slots_size);
        cell_.slot_size = sizeof(uint32_t);

        uint32_t size = 0;
        for (uint32_t slot = 0; slot < kSlotCount; ++slot) {
            const uint32_t solid_count = cell_.solid_counts[slot];
            const uint32_t faded_count = cell_.faded_counts[slot];
            if (solid_count + faded_count == 0) continue;
            const uint32_t draw = cell_.draw_count++;
            draw_of_slot_[slot] = static_cast<uint8_t>(draw);
            slots[draw] = slot * 2;
            size = align_to_32(reserve_draw(draw, size, solid_count, faded_count)) + 64;
        }
        buffer.used = rows_offset_ + size;
    }

    uint32_t reserve_draw(uint32_t draw, uint32_t start, uint32_t solid_count, uint32_t faded_count) {
        const uint32_t end = start + (solid_count + faded_count) * static_cast<uint32_t>(sizeof(InstanceRow));
        next_rows_[draw] = get_row(start);
        cell_.solid_offset[draw] = rows_offset_ + start;
        cell_.solid_counts[draw] = saturate_count(solid_count);
        cell_.faded_counts[draw] = saturate_count(faded_count);
        cell_.faded_offset[draw] = rows_offset_ + end;
        return end;
    }

    InstanceRow* get_row(uint32_t offset) const { return guest<InstanceRow>(rows_ + offset); }

    // The turn, the size and the slot of a plant come from its address. Returns the draw the row went to.
    uint8_t write_row(const FadingPlant& plant, InstanceRow*& row) {
        const uint64_t address = to_guest(&plant);
        const uint8_t angle = static_cast<uint8_t>(address + (address >> 1) + (address >> 2));
        const uint8_t slot = static_cast<uint8_t>(((address >> 8) + (address >> 16) + (address >> 24)) & 0xf);
        const uint8_t draw = draw_of_slot_[slot];
        const float lift = bends_ ? pushers_.get_lift(plant.point.position) : 0.0f;
        row = next_rows_[draw]++;
        writer_.write(plant.point, {angle, slot, lift}, *row);
        return draw;
    }

    static FadingPlant* get_plants(InstanceBlock& block) { return reinterpret_cast<FadingPlant*>(block.instances); }

    void write_solid(InstanceBlock& block) {
        const FadingPlant* plants = get_plants(block);
        InstanceRow* row = nullptr;
        for (uint32_t i = 0; i < block.count; ++i) write_row(plants[i], row);
    }

    // Moves the fades of a block on. A plant that is fully there joins the solid rows.
    void fade(InstanceBlock& block) {
        FadingPlant* plants = get_plants(block);
        const float radius_squared = block.radius * block.radius;
        const bool is_block_solid = block.fade >= 1.0f;
        for (uint32_t i = 0; i < block.count; ++i) {
            FadingPlant& plant = plants[i];
            const Vec3 offset = plant.point.position - view_position_;
            const float distance_squared = dot(offset, offset);
            const bool is_shown = near_distance_squared_ < distance_squared && distance_squared < radius_squared;
            if (skips_fades_) plant.fade = is_shown ? 1.0f : 0.0f;
            else plant.fade = is_shown ? std::min(fade_step_ + plant.fade, 1.0f) : std::max(plant.fade - fade_step_, 0.0f);

            const bool is_solid = is_block_solid && plant.fade >= 1.0f;
            if (!is_solid) continue;
            InstanceRow* row = nullptr;
            const uint8_t draw = write_row(plant, row);
            ++cell_.solid_counts[draw];
            --cell_.faded_counts[draw];
        }
    }

    void place_faded_rows() {
        for (uint32_t draw = 0; draw < cell_.draw_count; ++draw) {
            const uint32_t solid_end = static_cast<uint32_t>(to_guest(next_rows_[draw]) - rows_);
            const uint32_t faded_start = align_to_32(solid_end);
            next_rows_[draw] = get_row(faded_start);
            cell_.faded_offset[draw] = rows_offset_ + faded_start;
            cell_.faded_counts[draw] = 0;
        }
    }

    void write_faded(InstanceBlock& block) {
        const FadingPlant* plants = get_plants(block);
        const bool is_block_solid = block.fade >= 1.0f;
        for (uint32_t i = 0; i < block.count; ++i) {
            const FadingPlant& plant = plants[i];
            const bool is_solid = is_block_solid && plant.fade >= 1.0f;
            if (plant.fade == 0.0f || is_solid) continue;
            InstanceRow* row = nullptr;
            const uint8_t draw = write_row(plant, row);
            row->color[3] = static_cast<uint8_t>(static_cast<int32_t>(plant.fade * 255.0f * block.fade));
            ++cell_.faded_counts[draw];
            cell_.flags |= 8;
        }
    }

    DrawCell& cell_;
    const SolidBlockList* solid_;
    const FadedBlockList* faded_;
    bool bends_;
    PlantPushers pushers_;
    Vec3 view_position_;
    bool skips_fades_;
    RowWriter writer_;
    float near_distance_squared_ = 0.0f;
    float fade_step_ = 0.0f;
    uint64_t rows_ = 0;
    uint32_t rows_offset_ = 0;
    uint8_t draw_of_slot_[kSlotCount] = {};
    InstanceRow* next_rows_[kSlotCount] = {};
};

// ---- main+0x1025820: instance blocks ------------------------------------------------------------------------------------------------

int select_instance_blocks(Ctx* c, uint64_t, void*) {
    const BlockSet& set = *guest<const BlockSet>(c->x[0]);
    const View& view = *guest<const View>(c->x[1]);
    InstanceManager* manager = guest<InstanceManager>(c->x[2]);
    const GuestFrame frame(c, 128, 32);

    const float fade_step = fp_mul32(load<float>(get_engine() + 0x4ab4), 1.0f / 15.0f);
    const int32_t group_count = *set.group_count;
    for (int32_t group = 0; group < group_count; ++group) {
        InstanceBlock* block = set.blocks[group];
        if (block == nullptr) continue;
        const uint32_t cell_index = set.groups[group].cell;
        for (; block != nullptr; block = block->next) {
            const bool is_hidden = (block->flags & 0x100) != 0;
            if (block->count == 0 || is_hidden) continue;
            const bool is_fading = (block->flags & 0x80) != 0;
            if (is_fading) {
                const BlockFade fade = advance_fade({block->fade, block->flags}, fade_step, view.skips_fades != 0);
                block->fade = fade.value;
                block->flags = fade.flags;
            }
            const float radius = get_block_radius(block->flags);
            if (is_outside(view, block->center, radius)) continue;

            DrawCell& cell = manager->cells[cell_index];
            cell.instance_count = saturate_count(static_cast<uint32_t>(cell.instance_count) + block->count);
            count_block_instances(cell.faded_counts, *block);
            set_float_argument(c, radius);
            append_instance(c, manager, cell.faded->append, cell.faded, block, cell_index, 0x10258e4);
        }
    }
    return 1;
}

// ---- main+0x10262c0: single instances -----------------------------------------------------------------------------------------------

struct InstanceSet {
    InstanceType* types;
    InstanceManager* manager;
    InstancePoint** points;
};

// The grass distance setting: its hook sits on this site and scales s10.
float scale_far_distance(Ctx* c, float far_distance) {
    const V128 saved = c->v[10];
    c->v[10].f[0] = far_distance;
    nx_site_inline(c, g_main_base + 0x1026314);
    const float scaled = c->v[10].f[0];
    c->v[10] = saved;
    return scaled;
}

InstanceRange read_instance_range(Ctx* c, const InstanceType& type) {
    const float far_distance = scale_far_distance(c, type.far_distance);
    const float lod_offset = load<float>(get_engine() + 0x1cd48);
    return InstanceRange(type.radius, far_distance, lod_offset);
}

class InstanceSelection {
public:
    InstanceSelection(Ctx* c, const InstanceSet& set, const View& view, uint32_t type)
        : c_(c), set_(set), view_(view), cell_index_(type), range_(read_instance_range(c, set.types[static_cast<int32_t>(type)])) {}

    void select(const uint32_t* indices, uint32_t count) {
        InstanceTest(view_).visit_visible(*set_.points, indices, count, range_,
                                          [this](InstancePoint* point, float distance_sq) { show(point, distance_sq); });
    }

private:
    void show(InstancePoint* point, float distance_sq) {
        set_float_argument(c_, range_.radius);
        const bool is_near = range_.near_end_sq > distance_sq;
        if (is_near) return show_near(point, distance_sq);
        const bool is_fading_far = range_.fade_start_sq < distance_sq;
        if (!is_fading_far) return add_solid(point);
        add_faded(point, range_.get_far_alpha(distance_sq));
    }

    // Close instances fade in and out one by one; the game keeps the fade of each in the manager's fader.
    void show_near(InstancePoint* point, float distance_sq) {
        const bool is_shown = range_.near_shown_sq < distance_sq;
        if (view_.skips_fades != 0) {
            finish_fade(point, is_shown);
            if (is_shown) add_solid(point);
            return;
        }
        const float alpha = advance_near_fade(point, is_shown);
        if (is_shown) {
            const bool is_opaque = alpha >= 1.0f;
            return is_opaque ? add_solid(point) : add_faded(point, alpha);
        }
        const bool is_replaced = range_.near_replaced_sq >= distance_sq;
        if (is_replaced || alpha == 0.0f) return;
        add_faded(point, alpha);
    }

    float advance_near_fade(InstancePoint* point, bool is_shown) {
        set_fader_arguments(point, is_shown);
        call_guest(c_, g_main_base + 0x10d1a40, is_shown ? 0x10264f0 : 0x1026560);
        return c_->v[0].f[0];
    }

    void finish_fade(InstancePoint* point, bool is_shown) {
        set_fader_arguments(point, is_shown);
        call_guest(c_, g_main_base + 0x10d1b20, is_shown ? 0x1026448 : 0x10264e8);
    }

    void set_fader_arguments(InstancePoint* point, bool is_shown) {
        c_->x[0] = set_.manager->fader;
        c_->x[1] = reinterpret_cast<uint64_t>(point);
        c_->x[2] = is_shown ? 1 : 0;
    }

    void add_solid(InstancePoint* point) {
        DrawCell& cell = count_instance();
        ++cell.solid_counts[point->get_size_index()];
        append_instance(c_, set_.manager, cell.solid->append, cell.solid, point, cell_index_, 0x10263b8);
    }

    void add_faded(InstancePoint* point, float alpha) {
        DrawCell& cell = count_instance();
        ++cell.faded_counts[point->get_size_index()];
        set_float_argument(c_, alpha);
        append_instance(c_, set_.manager, cell.faded->append, cell.faded, point, cell_index_, 0x10264d4);
    }

    DrawCell& count_instance() {
        DrawCell& cell = set_.manager->cells[static_cast<int32_t>(cell_index_)];
        ++cell.instance_count;
        return cell;
    }

    Ctx* c_;
    const InstanceSet& set_;
    const View& view_;
    uint32_t cell_index_;
    InstanceRange range_;
};

int select_instances(Ctx* c, uint64_t, void*) {
    const InstanceSet& set = *guest<const InstanceSet>(c->x[0]);
    const uint32_t type = static_cast<uint32_t>(c->x[1]);
    const uint32_t* indices = guest<const uint32_t>(c->x[2]);
    const int32_t count = static_cast<int32_t>(c->x[3]);
    const View& view = *guest<const View>(c->x[4]);
    if (count < 1) return 1;
    const GuestFrame frame(c, 160, 80);
    InstanceSelection(c, set, view, type).select(indices, static_cast<uint32_t>(count));
    return 1;
}

// ---- occluders (main+0xfc7700 and main+0xfc77a0) ------------------------------------------------------------------------------------

struct OccluderQuad {
    Vec3 center;
    uint32_t unused0;
    Vec3 normal;
    float plane_distance;
    Vec3 side;
    float half_width;
    Vec3 up;
    float half_height;
};
static_assert(sizeof(OccluderQuad) == 64);

struct OccluderFace {
    Vec3 eye_offset;
    uint32_t unused0;
    float eye_distance;
    uint16_t quad;
    uint16_t is_eye_in_front;
    uint32_t unused1[2];
};
static_assert(sizeof(OccluderFace) == 32);

struct Occluder {
    uint64_t unused0;
    Occluder* next;
    OccluderQuad* quads;
    uint64_t unused1;
    Vec3 eye;
    uint32_t unused2;
    OccluderFace* faces;
    int32_t face_count;
};
static_assert(offsetof(Occluder, face_count) == 56);

struct OccluderSet {
    std::byte unused0[64];
    Occluder* first;
};

bool is_within(float value, float half_size) { return half_size >= value && value >= -half_size; }

bool hides_sphere(Ctx* c, const Occluder& occluder, Vec3 center, float radius) {
    if (occluder.face_count == 0) return false;
    constexpr float kSmall = 1e-6f;
    const Vec3 ray = center - occluder.eye;
    const float ray_length = std::sqrt(dot(ray, ray));
    const bool has_no_direction = ray_length < kSmall;
    const Vec3 direction = has_no_direction ? load<Vec3>(g_main_base + 0x14d9740) : ray * (1.0f / ray_length);

    for (int32_t i = 0; i < occluder.face_count; ++i) {
        const OccluderFace& face = occluder.faces[i];
        const OccluderQuad& quad = occluder.quads[face.quad];
        const float plane_side = quad.plane_distance + dot(center, quad.normal);
        const uint16_t skipped_eye_side = plane_side < 0.0f ? 0 : 1;
        if (face.is_eye_in_front == skipped_eye_side) continue;
        const float approach = dot(ray, quad.normal);
        if (std::fabs(approach) < kSmall) continue;
        const float crossing = face.eye_distance / approach;
        if (crossing < 0.0f || crossing > 1.0f) continue;

        const Vec3 hit = ray * crossing + face.eye_offset;
        const float across = dot(hit, quad.side);
        if (!is_within(across, quad.half_width)) continue;
        if (std::fabs(plane_side) <= radius) continue;
        const float along = dot(hit, quad.up);
        if (!is_within(along, quad.half_height)) continue;

        const Vec3 eye_to_hit = (hit + quad.center) - occluder.eye;
        const float hit_length = std::sqrt(dot(eye_to_hit, eye_to_hit));
        const float slope = std::fabs(call_sinf(c, dot(direction, quad.normal), 0xfc79fc));
        const bool has_slope = slope >= 1e-4f;
        if (!has_slope) continue;
        const float ratio = hit_length / ray_length;
        const float at_most_one = ratio > 1.0f ? 1.0f : ratio;
        const float share = at_most_one < 0.001f ? 0.001f : at_most_one;
        const float margin = (share * (1.0f / slope)) * radius;
        if (margin > quad.half_width || margin > quad.half_height) continue;
        if (is_within(along, quad.half_height - margin) && is_within(across, quad.half_width - margin)) return true;
    }
    return false;
}

bool is_occluded(Ctx* c, const OccluderSet* occluders, Vec3 center, float radius) {
    const uint64_t engine = get_engine();
    const bool is_switched_off = load<uint8_t>(engine + 0x1cc7a) == 1 && (load<uint8_t>(engine + 0x4b51) & 1) == 0;
    if (is_switched_off) return false;
    const bool is_ignored = (load<uint8_t>(engine + 0x1cc78) & 1) != 0;
    if (is_ignored) return false;
    for (const Occluder* occluder = occluders->first; occluder != nullptr; occluder = occluder->next) {
        if (hides_sphere(c, *occluder, center, radius)) return true;
    }
    return false;
}

// ---- main+0x10e5b60: the LOD of one map part ----------------------------------------------------------------------------------------

struct LodRecord {
    uint32_t unused0;
    float radius;
    uint32_t mesh;   // bit 31: a nested group of parts instead of a mesh
};
static_assert(sizeof(LodRecord) == 12);

struct LodGroup {
    uint32_t first;
    uint32_t count;
};

struct MapPart {
    std::byte unused0[48];
    Vec3 lod_center;
    std::byte unused1[16];
    float radius;
    Vec3 center;
    uint32_t group;
    uint16_t node;
    uint16_t fade;     // 1 and up: a fade of the game, 0: none
    uint16_t unused2;
    uint16_t hidden;   // 1 and up: a bit in PartSwitches, 0: always shown
    std::byte unused3[8];
};
static_assert(sizeof(MapPart) == 112);
static_assert(offsetof(MapPart, radius) == 76);
static_assert(offsetof(MapPart, hidden) == 102);

enum PartFlag : uint16_t { kCrossFading = 0x100, kDrawn = 0x200, kHasPreviousLod = 0x400 };

struct PartState {
    uint64_t unused0;
    uint64_t part;
    PartState* next;
    uint16_t instance;
    uint16_t unused1;
    uint16_t mesh;
    uint16_t flags;
    uint8_t unused2;
    uint8_t alpha;
    int8_t lod;
};
static_assert(sizeof(PartState) == 40);
static_assert(offsetof(PartState, lod) == 34);

struct PartStatePool {
    PartState* states;
    int32_t used;
    int32_t capacity;
};

struct Mesh {
    uint32_t piece_offset;
    int32_t piece_count;
    uint32_t flags;
    uint32_t unused0[14];
};
static_assert(sizeof(Mesh) == 0x44);

struct MeshPiece {
    uint16_t unused0[7];
    uint16_t material;
    uint32_t unused1[8];
};
static_assert(sizeof(MeshPiece) == 48);

struct Material {
    uint32_t unused0[8];
    uint32_t texture_offset;
    int32_t texture_count;
    uint32_t unused1[19];
};
static_assert(sizeof(Material) == 0x74);

struct MaterialTexture {
    uint16_t texture, volume_sampler, flat_sampler, unused;
};

struct MeshTable {
    std::byte unused0[16];
    uint64_t material_textures;
    uint64_t pieces;
    uint64_t unused1;
    Material* materials;
    uint32_t material_count;   // the near versions of the materials follow
    std::byte unused2[236];
    uint64_t* bound_textures;
    std::byte unused3[256];
    Mesh* meshes;
    uint32_t near_mesh_base;
};
static_assert(offsetof(MeshTable, material_count) == 48);
static_assert(offsetof(MeshTable, bound_textures) == 288);
static_assert(offsetof(MeshTable, meshes) == 552);

struct NestedIndex {
    std::byte unused0[32];
    uint32_t texture_offset;
    int32_t texture_count;
    uint32_t unused1;
    uint32_t loaded_base;
};

struct SceneSettings {
    std::byte unused0[62];
    uint8_t flags;
};

struct PartNode {
    Vec3 center;
    float radius;
    float limit_sq;
    uint32_t children_offset;
    uint32_t parts_offset;
    uint16_t child_count;
    uint16_t part_count;
};
static_assert(sizeof(PartNode) == 32);

struct PartSwitches {
    std::byte unused0[24];
    uint32_t* hidden;
};

struct PartTree {
    std::byte* indices;
    MapPart* parts;
    uint32_t* node_of_part;
    PartNode* nodes;
    std::byte unused0[32];
    PartSwitches* switches;
    PartState* states;
};
static_assert(offsetof(PartTree, switches) == 64);

struct PartInstances {
    uint64_t has_fades;
    std::byte unused0[16];
    uint64_t* objects;
};

struct MapScene {
    std::byte unused0[24];
    SceneSettings* settings;
    NestedIndex* nested_index;
    uint64_t unused1;
    LodGroup* groups;
    LodRecord* records;
    uint64_t unused2;
    MeshTable* mesh_table;
    std::byte unused3[36];
    uint32_t drawn_count;
    std::byte unused4[16];
    uint32_t fade_step;
    std::byte unused5[20];
    uint32_t* used_materials;
    uint32_t* waiting_materials;
    uint32_t* used_meshes;
    uint32_t* waiting_meshes;
    uint32_t* used_textures;
    uint64_t unused6;
    uint32_t* loaded_meshes;
    uint64_t unused7;
    uint32_t* streamed_textures;
    std::byte unused8[24];
    uint64_t* texture_packs;
    uint64_t unused9;
    PartTree** trees;
    PartTree* tree;
    MapScene* nested_scene;
    PartStatePool* previous_lods;
    std::byte unused10[32];
    PartState** first_drawn[3];
    PartState** last_drawn[3];
    uint16_t* drawn_per_mesh;
    std::byte unused11[24];
    View* view;
};
static_assert(offsetof(MapScene, drawn_count) == 116);
static_assert(offsetof(MapScene, fade_step) == 136);
static_assert(offsetof(MapScene, used_materials) == 160);
static_assert(offsetof(MapScene, loaded_meshes) == 208);
static_assert(offsetof(MapScene, texture_packs) == 256);
static_assert(offsetof(MapScene, tree) == 280);
static_assert(offsetof(MapScene, first_drawn) == 336);
static_assert(offsetof(MapScene, view) == 416);

struct LodQuery {
    Vec3 position;
    uint32_t unused0;
    uint32_t fixed_alpha;
    uint8_t is_fixed_alpha_opaque;
    float radius;
    float blend_distance_sq;
    float large_blend_distance_sq;
    PartInstances* instances;
    OccluderSet* occluders;
};
static_assert(offsetof(LodQuery, radius) == 24);
static_assert(offsetof(LodQuery, occluders) == 48);

enum DrawList : uint32_t { kFixedList, kBlendedList, kOpaqueList };

bool has_bit(const uint32_t* words, uint32_t bit) { return ((words[bit >> 5] >> (bit & 31)) & 1) != 0; }
void set_bit(uint32_t* words, uint32_t bit) { words[bit >> 5] |= 1u << (bit & 31); }
bool is_nested(uint32_t mesh) { return (mesh >> 31) != 0; }

// The draw distance setting: the same factor for a part and for the box of a node (main+0x10e58f4).
float read_draw_distance_scale(Ctx* c) { return read_distance_scale(c, 0x10e5bd4, 0); }

bool update_node(Ctx* c, MapScene& scene, const PartNode& node, LodQuery& query, float distance_scale);

class LodUpdate {
public:
    LodUpdate(Ctx* c, MapScene& scene, const MapPart& part, PartState& state, const LodQuery& query, float distance_scale)
        : c_(c), scene_(scene), part_(part), state_(state), query_(query), group_(scene.groups[part.group]), distance_scale_(distance_scale) {
        records_ = scene.records + (group_.first & 0xfffffffu);
        const Vec3 to_part = query.position - part.lod_center;
        distance_sq_ = dot(to_part, to_part) * distance_scale;
    }

    bool run() {
        const float limit_sq = compute_limit();
        const int32_t count = static_cast<int32_t>(group_.count);
        bool has_missing_lod = false;
        for (int32_t lod = 0; lod < count; ++lod) {
            const float radius = compute_radius(lod, count);
            const bool is_in_range = limit_sq <= radius * radius;
            if (!is_in_range) continue;
            const uint32_t mesh = records_[lod].mesh;
            if (!is_loaded(mesh)) {
                has_missing_lod = true;
                continue;
            }
            is_nested(mesh) ? show_nested(lod, radius) : show_mesh(lod, radius, lod == count - 1);
            return true;
        }
        if (has_missing_lod) return true;
        state_.alpha = 0;
        state_.lod = -1;
        clear_flags(kCrossFading | kDrawn);
        return false;
    }

private:
    float compute_limit() const {
        const int32_t scale_index = *load<const int32_t*>(g_main_base + 0x1ae9cc8);
        const float scale = guest<const float>(get_engine() + 0x1cd34)[scale_index];
        const bool is_enlarged = scale > 1.0f;
        if (!is_enlarged) return distance_sq_;
        const float last_radius = records_[group_.count - 1u].radius;
        const float last_sq = last_radius * last_radius;
        const bool is_in_last_range = distance_sq_ <= last_sq;
        if (!is_in_last_range) return distance_sq_;
        const float scaled = (distance_sq_ * scale) * scale;
        return scaled < last_sq ? scaled : last_sq;
    }

    // The max LOD setting (widen_record_radius in xc3_boot.cpp): ordinary meshes keep the range of the last record.
    float compute_radius(int32_t lod, int32_t count) const {
        const LodRecord& record = records_[lod];
        if (!g_has_max_lod) return record.radius;
        const LodRecord& last = records_[count - 1];
        const bool has_nested = is_nested(record.mesh | last.mesh);
        const bool is_ordinary = !has_nested && record.radius > 0.0f;
        return is_ordinary && last.radius > record.radius ? last.radius : record.radius;
    }

    uint32_t get_loaded_bit(uint32_t mesh) const {
        return is_nested(mesh) ? scene_.nested_index->loaded_base + (mesh & 0x7fffffffu) : mesh;
    }
    bool is_loaded(uint32_t mesh) const { return has_bit(scene_.loaded_meshes, get_loaded_bit(mesh)); }
    bool is_out_of_view() const { return is_outside(*scene_.view, part_.center, part_.radius); }
    void clear_flags(uint32_t flags) { state_.flags = static_cast<uint16_t>(state_.flags & ~flags); }

    uint8_t fade_in() {
        const int32_t alpha = static_cast<int32_t>(scene_.fade_step + state_.alpha);
        state_.alpha = static_cast<uint8_t>(std::min(alpha, 255));
        return state_.alpha;
    }

    // Starts a cross-fade when a drawn part changes its LOD; a part that fades already keeps its old LOD until the fade ends.
    void start_cross_fade(int32_t lod) {
        const bool is_unchanged = state_.lod == lod;
        if ((state_.flags & kCrossFading) || is_unchanged) return;
        state_.flags |= kCrossFading;
        state_.alpha = 0;
    }

    void draw(DrawList list, uint32_t mesh, PartState& state) {
        PartState** slot = &scene_.first_drawn[list][mesh];
        PartState*& last = scene_.last_drawn[list][mesh];
        if (*slot != nullptr) slot = &last->next;
        *slot = &state;
        state.next = nullptr;
        last = &state;
        ++scene_.drawn_per_mesh[mesh];
        ++scene_.drawn_count;
    }

    // The game leaves the occluders of a previous LOD and the large blend distance unset; here they are those of the outer query.
    bool update_nested_parts(uint32_t alpha, bool is_opaque, float radius) {
        LodQuery nested = query_;
        nested.fixed_alpha = alpha;
        nested.is_fixed_alpha_opaque = is_opaque ? 1 : 0;
        nested.radius = radius;

        MapScene* scene = &scene_;
        const bool has_nested_scene = (scene_.settings->flags & 2) != 0;
        if (has_nested_scene) {
            scene = scene_.nested_scene;
            scene->tree = scene->trees[0];
        }
        const PartTree& tree = *scene->tree;
        return update_node(c_, *scene, tree.nodes[tree.node_of_part[part_.node]], nested, distance_scale_);
    }

    void show_nested(int32_t lod, float radius) {
        if (is_out_of_view()) return;
        const bool is_drawn = (state_.flags & kDrawn) != 0;
        const bool can_fade = is_drawn && (scene_.view->is_instant & 1) == 0;
        if (can_fade) {
            start_cross_fade(lod);
        } else {
            state_.lod = static_cast<int8_t>(lod);
        }

        uint8_t alpha = 0xff;
        if (state_.flags & kCrossFading) {
            if (scene_.view->is_instant == 1) {
                state_.alpha = 0xff;
            } else {
                alpha = fade_in();
            }
        }
        const bool is_fading = alpha != 0xff;
        update_nested_parts(is_fading ? alpha : 0, true, radius);

        if (is_fading) {
            const uint32_t previous = (scene_.records + group_.first)[state_.lod].mesh;
            const bool is_ready = !is_nested(previous) && has_bit(scene_.loaded_meshes, previous);
            if (is_ready) {
                set_bit(scene_.used_meshes, previous);
                state_.mesh = static_cast<uint16_t>(previous);
                clear_flags(kHasPreviousLod);
                draw(kFixedList, previous, state_);
                state_.flags |= kDrawn;
                return;
            }
        }
        state_.lod = static_cast<int8_t>(lod);
        state_.alpha = 0xff;
        clear_flags(kCrossFading);
        state_.flags |= kDrawn;
    }

    bool is_mesh_visible(int32_t lod, uint32_t mesh_flags) const {
        const bool is_always_visible = lod == 0 && (mesh_flags & 0x104) != 0;
        if (is_always_visible) return true;
        const Vec3 to_part = scene_.view->lod_position - part_.center;
        const bool is_camera_outside = dot(to_part, to_part) > part_.radius * part_.radius;
        return !is_camera_outside || !is_out_of_view();
    }

    // The last LOD fades out over the outer 12% of its range, at most over 60 units.
    bool is_inside_last_range(float radius) const {
        const float edge = fp_fma32(radius, std::bit_cast<float>(0xbf6089a0u), radius);
        const float start = radius - (edge > 60.0f ? 60.0f : edge);
        return distance_sq_ <= start * start;
    }

    void mark_used(int32_t lod, uint32_t mesh) {
        set_bit(scene_.used_meshes, mesh);
        if (lod == 0) set_bit(scene_.used_meshes, mesh + scene_.mesh_table->near_mesh_base);
    }

    void show_mesh(int32_t lod, float radius, bool is_last) {
        const uint32_t mesh = records_[lod].mesh;
        const uint32_t mesh_flags = scene_.mesh_table->meshes[mesh].flags;
        const bool is_visible = is_mesh_visible(lod, mesh_flags);
        const float blend_distance_sq = (mesh_flags & 0x200) ? query_.large_blend_distance_sq : query_.blend_distance_sq;
        mark_used(lod, mesh);

        const bool fades_at_edge = query_.fixed_alpha == 0 && is_last;
        if (!is_visible || is_occluded(c_, query_.occluders, part_.center, part_.radius)) {
            const bool is_faded_out = fades_at_edge && !is_inside_last_range(radius);
            state_.alpha = is_faded_out ? 0 : 0xff;
            state_.lod = static_cast<int8_t>(lod);
            clear_flags(kCrossFading | kDrawn);
            return;
        }

        bool is_opaque = true;
        if (fades_at_edge) {
            const EdgeFade fade = fade_at_edge(radius);
            if (fade == EdgeFade::kGone) return;
            is_opaque = fade == EdgeFade::kOpaque;
        }
        const bool is_blended = settle_lod(lod, mesh, is_opaque);
        draw(choose_list(is_blended, blend_distance_sq), mesh, state_);
        state_.flags |= kDrawn;
    }

    enum class EdgeFade { kOpaque, kBlended, kGone };

    EdgeFade fade_at_edge(float radius) {
        const bool is_inside = is_inside_last_range(radius);
        if (scene_.view->is_instant != 0) {
            state_.alpha = is_inside ? 0xff : 0;
            clear_flags(kCrossFading | kDrawn);
            return is_inside ? EdgeFade::kOpaque : EdgeFade::kBlended;
        }
        if (is_inside) return fade_in() == 0xff ? EdgeFade::kOpaque : EdgeFade::kBlended;
        const int32_t alpha = static_cast<int32_t>(state_.alpha - scene_.fade_step);
        state_.alpha = static_cast<uint8_t>(std::max(alpha, 0));
        if (alpha >= 0) return EdgeFade::kBlended;
        clear_flags(kCrossFading | kDrawn);
        return EdgeFade::kGone;
    }

    // Moves the part to its new LOD or continues the cross-fade to it. Returns true when the part needs blending.
    bool settle_lod(int32_t lod, uint32_t mesh, bool is_opaque) {
        const bool is_drawn = (state_.flags & kDrawn) != 0;
        const bool can_fade = is_drawn && query_.fixed_alpha == 0 && (scene_.view->is_instant & 1) == 0;
        if (can_fade) {
            start_cross_fade(lod);
        } else {
            clear_flags(kCrossFading);
        }

        const bool is_cross_fading = (state_.flags & kCrossFading) != 0;
        if (is_cross_fading) {
            const bool is_done = fade_in() == 0xff;
            if (!is_done) return cross_fade(lod, mesh);
        } else if (is_opaque) {
            state_.alpha = 0xff;
        }
        state_.lod = static_cast<int8_t>(lod);
        state_.mesh = static_cast<uint16_t>(mesh);
        clear_flags(kCrossFading | kHasPreviousLod);
        return !is_opaque;
    }

    bool cross_fade(int32_t lod, uint32_t mesh) {
        state_.mesh = static_cast<uint16_t>(mesh);
        const bool has_no_previous = state_.lod == -1;
        if (has_no_previous) {
            clear_flags(kHasPreviousLod);
            return true;
        }
        state_.flags |= kHasPreviousLod;
        if (show_previous_lod(records_[state_.lod])) return true;
        state_.lod = static_cast<int8_t>(lod);
        state_.alpha = 0xff;
        clear_flags(kCrossFading | kHasPreviousLod);
        return false;
    }

    bool show_previous_lod(const LodRecord& previous) {
        if (!is_loaded(previous.mesh)) return false;
        if (is_nested(previous.mesh)) return update_nested_parts(state_.alpha, false, previous.radius);

        PartStatePool& pool = *scene_.previous_lods;
        if (pool.capacity <= pool.used) return false;
        const int32_t index = pool.used++;
        if (pool.states == nullptr) return false;
        PartState& copy = pool.states[index];
        set_bit(scene_.used_meshes, previous.mesh);
        copy.instance = state_.instance;
        copy.part = state_.part;
        copy.alpha = state_.alpha;
        copy.lod = state_.lod;
        copy.mesh = static_cast<uint16_t>(previous.mesh);
        copy.flags = kDrawn;
        draw(kFixedList, previous.mesh, copy);
        return true;
    }

    DrawList choose_list(bool is_blended, float blend_distance_sq) {
        if (query_.fixed_alpha != 0) {
            state_.alpha = static_cast<uint8_t>(query_.fixed_alpha);
            return query_.is_fixed_alpha_opaque != 0 ? kOpaqueList : kFixedList;
        }
        const bool is_solid_distance = blend_distance_sq >= distance_sq_;
        return is_blended || !is_solid_distance ? kBlendedList : kOpaqueList;
    }

    Ctx* c_;
    MapScene& scene_;
    const MapPart& part_;
    PartState& state_;
    const LodQuery& query_;
    const LodGroup& group_;
    const LodRecord* records_;
    float distance_scale_;
    float distance_sq_;
};

int update_part_lod(Ctx* c, uint64_t, void*) {
    MapScene& scene = *guest<MapScene>(c->x[0]);
    const MapPart& part = *guest<const MapPart>(c->x[1]);
    PartState& state = *guest<PartState>(c->x[2]);
    const LodQuery& query = *guest<const LodQuery>(c->x[3]);
    const float distance_scale = read_draw_distance_scale(c);
    const GuestFrame frame(c, 16, 0);
    const bool is_shown = LodUpdate(c, scene, part, state, query, distance_scale).run();
    c->x[0] = is_shown ? 1 : 0;
    return 1;
}

// ---- main+0x10e58c0: the parts of a map in a tree of boxes --------------------------------------------------------------------------------

// The share of a part its fade shows: 1 without a running fade.
float read_part_fade(Ctx* c, const MapPart& part, const PartState& state, const LodQuery& query) {
    call_guest(c, g_main_base + 0xfe93b0, 0x10e65d8);
    float share = 0.0f;
    c->x[1] = to_guest(&share);
    c->x[2] = part.fade;
    call_guest(c, g_main_base + 0xff1170, 0x10e65e4);
    const bool is_final = (c->x[0] & 1) != 0;
    if (is_final) return share;
    if (share <= 0.0f) return 0.0f;
    if (query.instances->has_fades == 0) return 1.0f;
    const uint64_t instance = query.instances->objects[state.instance];
    set_float_argument(c, 0.0f);
    c->x[0] = instance;
    call_guest(c, load<uint64_t>(load<uint64_t>(instance) + 24), 0x10e6614);
    return c->v[0].f[0];
}

bool update_node_parts(Ctx* c, MapScene& scene, const PartNode& node, LodQuery& query, float distance_scale) {
    const uint32_t* indices = reinterpret_cast<const uint32_t*>(scene.tree->indices + node.parts_offset);
    bool is_any_shown = false;
    for (uint32_t i = 0; i < node.part_count; ++i) {
        const PartTree& tree = *scene.tree;
        const MapPart& part = tree.parts[indices[i]];
        const bool is_hidden = part.hidden != 0 && has_bit(tree.switches->hidden, part.hidden - 1u);
        if (is_hidden) continue;
        PartState& state = tree.states[indices[i]];
        if (part.fade == 0) {
            is_any_shown |= LodUpdate(c, scene, part, state, query, distance_scale).run();
            continue;
        }

        const float share = read_part_fade(c, part, state, query);
        const bool is_visible = share > 0.0f;
        if (!is_visible) continue;
        const uint32_t outer_alpha = query.fixed_alpha;
        query.fixed_alpha = share < 1.0f ? static_cast<uint32_t>(static_cast<int32_t>(share * 255.0f)) : 0;
        is_any_shown |= LodUpdate(c, scene, part, state, query, distance_scale).run();
        query.fixed_alpha = outer_alpha;
    }
    return is_any_shown;
}

bool update_node(Ctx* c, MapScene& scene, const PartNode& node, LodQuery& query, float distance_scale) {
    const Vec3 to_node = query.position - node.center;
    const bool is_too_far = dot(to_node, to_node) * distance_scale > node.limit_sq;
    if (is_too_far || is_outside(*scene.view, node.center, node.radius)) return false;

    bool is_any_shown = false;
    const uint16_t* children = reinterpret_cast<const uint16_t*>(scene.tree->indices + node.children_offset);
    for (uint32_t i = 0; i < node.child_count; ++i) {
        is_any_shown |= update_node(c, scene, scene.tree->nodes[children[i]], query, distance_scale);
    }
    is_any_shown |= update_node_parts(c, scene, node, query, distance_scale);
    return is_any_shown;
}

int update_part_tree(Ctx* c, uint64_t, void*) {
    MapScene& scene = *guest<MapScene>(c->x[0]);
    const PartNode& node = *guest<const PartNode>(c->x[1]);
    LodQuery& query = *guest<LodQuery>(c->x[2]);
    const float distance_scale = read_draw_distance_scale(c);
    const GuestFrame frame(c, 16, 0);
    c->x[0] = update_node(c, scene, node, query, distance_scale) ? 1 : 0;
    return 1;
}

// ---- model bounds -----------------------------------------------------------------------------------------------------------------

struct Matrix {
    float rows[4][4];
};

struct BoneBound {
    uint32_t unused0;
    float radius;
    uint16_t flags;   // bit 1: the centre is moved by an offset
    uint16_t unused1;
    uint16_t offset_index;
    uint16_t unused2[5];
};
static_assert(sizeof(BoneBound) == 24);

struct WorldBox {
    __m128 high, low;
};

constexpr float kUnitDiagonal = std::bit_cast<float>(0x3f13cd3fu);   // 1 / sqrt(3)

// The Arm rules for zeros: +0 is the larger one. A NaN never gets here (has_nan).
__m128 take_max(__m128 a, __m128 b) { return _mm_and_ps(_mm_max_ps(a, b), _mm_max_ps(b, a)); }
__m128 take_min(__m128 a, __m128 b) { return _mm_or_ps(_mm_min_ps(a, b), _mm_min_ps(b, a)); }
bool has_nan(__m128 a, __m128 b) { return (_mm_movemask_ps(_mm_cmpunord_ps(a, b)) & 7) != 0; }

float get_scale(const Matrix& matrix) {
    const __m128 sum = _mm_add_ps(_mm_add_ps(_mm_loadu_ps(matrix.rows[0]), _mm_loadu_ps(matrix.rows[1])), _mm_loadu_ps(matrix.rows[2]));
    alignas(16) float squares[4];
    _mm_store_ps(squares, _mm_mul_ps(sum, sum));   // not in one expression with the sum: the compiler would fuse them
    return std::sqrt((squares[0] + squares[1]) + squares[2]);
}

[[gnu::target("fma")]] __m128 transform(const Matrix& matrix, const float* point) {
    const __m128 y = _mm_mul_ps(_mm_set1_ps(point[1]), _mm_loadu_ps(matrix.rows[1]));
    const __m128 xy = _mm_fmadd_ps(_mm_set1_ps(point[0]), _mm_loadu_ps(matrix.rows[0]), y);
    const __m128 xyz = _mm_fmadd_ps(_mm_set1_ps(point[2]), _mm_loadu_ps(matrix.rows[2]), xy);
    return _mm_add_ps(_mm_loadu_ps(matrix.rows[3]), xyz);
}

int32_t get_bone_count(uint64_t model) {
    const int32_t bone_count = load<int16_t>(model + 0xc40);
    const uint64_t limit = load<uint64_t>(model + 0xc60);
    if (limit == 0) return bone_count;
    const int32_t limited_count = std::max<int32_t>(load<uint16_t>(limit + 0x16), 1);
    const bool is_limited = load<uint16_t>(limit + 0x16) < bone_count;
    return is_limited ? limited_count : bone_count;
}

// The camera is outside the box of a model that may be far away: the box is good enough then.
bool is_outside_camera(uint64_t model, WorldBox box) {
    const uint64_t camera = load<uint64_t>(load<uint64_t>(load<uint64_t>(model + 0x28) + 0xb08) + 0x10);
    const __m128 position = _mm_loadu_ps(guest<const float>(camera + 0x520));
    const __m128 is_below = _mm_cmplt_ps(_mm_add_ps(box.high, _mm_set1_ps(2.0f)), position);
    const __m128 is_above = _mm_cmpgt_ps(_mm_add_ps(box.low, _mm_set1_ps(-2.0f)), position);
    return (_mm_movemask_ps(_mm_or_ps(is_below, is_above)) & 7) != 0;
}

void store_bounds(Ctx* c, float scale, WorldBox box) {
    *guest<float>(c->x[1]) = scale;
    alignas(16) float corner[4];
    _mm_store_ps(corner, box.high);
    std::memcpy(guest<float>(c->x[2]), corner, 12);
    _mm_store_ps(corner, box.low);
    std::memcpy(guest<float>(c->x[3]), corner, 12);
}

// x0 model, x1 scale, x2 and x3 upper and lower corner, x4 the model's matrix, x5 the bones' matrices or null.
// A NaN anywhere: nothing is written and the lifted function runs, with the game's NaN rules.
[[gnu::target("fma")]] int update_model_bounds(Ctx* c, uint64_t, void*) {
    const uint64_t model = c->x[0];
    const Matrix& matrix = *guest<const Matrix>(c->x[4]);
    const Matrix* bone = guest<const Matrix>(c->x[5]);
    const uint64_t resource = load<uint64_t>(model + 0x30);
    const uint64_t shape = load<uint64_t>(resource + 0x20);
    const float scale = get_scale(matrix) * kUnitDiagonal;
    if (std::isnan(scale)) return 0;

    WorldBox box{_mm_set1_ps(-1e6f), _mm_set1_ps(1e6f)};
    if (!bone) {
        const float* own_box = guest<const float>(shape + 4);
        for (int corner = 0; corner < 8; ++corner) {
            const float point[3] = {own_box[corner & 1 ? 3 : 0], own_box[corner & 2 ? 4 : 1], own_box[corner & 4 ? 5 : 2]};
            const __m128 world = transform(matrix, point);
            if (has_nan(world, world)) return 0;
            box = {take_max(box.high, world), take_min(box.low, world)};
        }
        store_bounds(c, scale, box);
        return 1;
    }

    const bool may_be_far = (load<uint8_t>(model + 0xac7) & 0x10) != 0;
    if (may_be_far && (load<uint8_t>(load<uint64_t>(model + 0x28) + 0x4b51) & 1) == 0) {
        const __m128 reach = _mm_set1_ps(scale * load<float>(load<uint64_t>(resource + 0x228) + 0x24));
        const __m128 place = _mm_loadu_ps(matrix.rows[3]);
        const WorldBox far_box{_mm_add_ps(place, reach), _mm_sub_ps(place, reach)};
        if (has_nan(far_box.high, far_box.low)) return 0;
        if (is_outside_camera(model, far_box)) {
            store_bounds(c, scale, far_box);
            return 1;
        }
    }

    const uint64_t table = shape + load<uint32_t>(shape + 0x28);
    const BoneBound* bound = guest<const BoneBound>(table + load<uint32_t>(table + 8));
    const uint64_t offsets = table + load<uint32_t>(table + 0x14);
    const int32_t bone_count = get_bone_count(model);
    const float bone_scale = scale * kUnitDiagonal;
    for (int32_t i = 0; i < bone_count; ++i, ++bound, ++bone) {
        if (bound->radius <= 0.0f) continue;
        alignas(16) float center[4];
        const bool has_offset = (bound->flags & 2) != 0;
        const __m128 place = has_offset ? transform(*bone, guest<const float>(offsets + uint64_t{bound->offset_index} * 32)) : _mm_loadu_ps(bone->rows[3]);
        _mm_store_ps(center, place);
        const __m128 world = transform(matrix, center);
        const __m128 radius = _mm_set1_ps(bone_scale * get_scale(*bone) * bound->radius);
        const __m128 high = _mm_add_ps(world, radius);
        const __m128 low = _mm_sub_ps(world, radius);
        if (has_nan(high, low)) return 0;
        box = {take_max(box.high, high), take_min(box.low, low)};
    }
    store_bounds(c, scale, box);
    return 1;
}

// ---- main+0x10e3c40: materials and textures in use -----------------------------------------------------------------------------------

struct MapTexture {
    uint16_t slot;
    uint16_t pack;
    uint16_t id;
    uint16_t flags;
};
static_assert(sizeof(MapTexture) == 8);

enum TextureFlag : uint16_t { kHasPlaceholder = 1, kStreamed = 2 };

struct StreamedTexture {
    std::byte unused0[24];
    std::byte descriptor[146];
    uint8_t idle_frames;
    uint8_t state;
    uint32_t unused1;
};
static_assert(sizeof(StreamedTexture) == 176);
static_assert(offsetof(StreamedTexture, idle_frames) == 170);

struct TextureDemand {
    uint32_t unused0[3];
    uint32_t wanted;
    uint32_t unused1;
};
static_assert(sizeof(TextureDemand) == 20);

struct TextureRequest {
    uint16_t number;   // texture id + 1
    uint16_t kind;
};

struct RequestQueue {
    std::byte unused0[2160];
    TextureRequest requests[520];
    uint16_t count;
};
static_assert(offsetof(RequestQueue, count) == 4240);

template <typename Visit>
void visit_set_bits(const uint32_t* words, int32_t count, Visit visit) {
    for (int32_t first = 0; first < count; first += 32) {
        uint32_t word = words[first >> 5];
        if (count - first < 32) word &= (1u << (count - first)) - 1;
        for (; word != 0; word &= word - 1) visit(static_cast<uint32_t>(first + std::countr_zero(word)));
    }
}

bool has_any_bit(const uint32_t* words, int32_t count) {
    bool has_any = false;
    visit_set_bits(words, count, [&](uint32_t) { has_any = true; });
    return has_any;
}

class TextureUse {
public:
    TextureUse(const MapScene& scene, const uint16_t* streamed_index) : scene_(scene), meshes_(*scene.mesh_table), streamed_index_(streamed_index) {}

    void mark_materials(bool has_near_meshes) const {
        const int32_t mesh_count = static_cast<int32_t>(meshes_.near_mesh_base);
        visit_set_bits(scene_.used_meshes, mesh_count, [&](uint32_t index) {
            const bool is_near = has_near_meshes && has_bit(scene_.used_meshes, meshes_.near_mesh_base + index);
            const Mesh& mesh = meshes_.meshes[index];
            const MeshPiece* pieces = get_pieces(mesh);
            for (int32_t i = 0; i < mesh.piece_count; ++i) {
                set_bit(scene_.used_materials, pieces[i].material);
                if (is_near) set_bit(scene_.used_materials, meshes_.material_count + pieces[i].material);
            }
        });
    }

    void mark_textures() const {
        const int32_t material_count = static_cast<int32_t>(meshes_.material_count);
        visit_set_bits(scene_.used_materials, material_count, [&](uint32_t index) {
            const bool is_near = has_bit(scene_.used_materials, meshes_.material_count + index);
            if (!is_near) return;
            const Material& material = meshes_.materials[index];
            const MaterialTexture* textures = get_textures(material);
            for (int32_t i = 0; i < material.texture_count; ++i) set_bit(scene_.used_textures, textures[i].texture);
        });
    }

    // Binds what has arrived, puts the placeholder back for what has left and asks for used textures. False: no streamed texture is missing.
    bool update_textures(uint64_t streamed_textures, RequestQueue& queue, const TextureDemand* demands, uint64_t default_texture) const {
        const int32_t texture_count = scene_.nested_index->texture_count;
        bool may_be_missing = texture_count <= 0;   // an empty list says nothing about the textures the materials name
        for (int32_t i = 0; i < texture_count; ++i) {
            const MapTexture& texture = get_map_textures()[i];
            if ((texture.flags & kStreamed) == 0) continue;
            const uint32_t index = static_cast<uint32_t>(i);
            const bool is_bound = has_bit(scene_.streamed_textures, index);
            const uint32_t number = streamed_index_[texture.id];
            if (number == 0) {
                may_be_missing = true;
                if (!is_bound) continue;
                scene_.streamed_textures[index >> 5] &= ~(1u << (index & 31));
                meshes_.bound_textures[index] = get_placeholder(texture, default_texture);
                continue;
            }
            const uint64_t address = streamed_textures + uint64_t{number - 1} * sizeof(StreamedTexture);
            if (!is_bound) {
                set_bit(scene_.streamed_textures, index);
                meshes_.bound_textures[index] = address + offsetof(StreamedTexture, descriptor);
            }
            const bool is_wanted = demands[texture.id].wanted != 0 && has_bit(scene_.used_textures, index);
            if (is_wanted) keep_loaded(*guest<StreamedTexture>(address), queue, texture.id);
        }
        return may_be_missing;
    }

    void mark_waiting_materials() const {
        const int32_t material_count = static_cast<int32_t>(meshes_.material_count);
        for (int32_t index = 0; index < material_count; ++index) {
            const Material& material = meshes_.materials[index];
            const MaterialTexture* textures = get_textures(material);
            const bool is_waiting = std::any_of(textures, textures + std::max(material.texture_count, 0), [&](const MaterialTexture& entry) {
                const MapTexture& texture = get_map_textures()[entry.texture];
                return (texture.flags & kStreamed) != 0 && streamed_index_[texture.id] == 0;
            });
            if (is_waiting) set_bit(scene_.waiting_materials, static_cast<uint32_t>(index));
        }
    }

    void mark_waiting_meshes() const {
        const int32_t mesh_count = static_cast<int32_t>(meshes_.near_mesh_base);
        for (int32_t index = 0; index < mesh_count; ++index) {
            const Mesh& mesh = meshes_.meshes[index];
            const MeshPiece* pieces = get_pieces(mesh);
            const bool is_waiting = std::any_of(pieces, pieces + std::max(mesh.piece_count, 0),
                                                [&](const MeshPiece& piece) { return has_bit(scene_.waiting_materials, piece.material); });
            if (is_waiting) set_bit(scene_.waiting_meshes, static_cast<uint32_t>(index));
        }
    }

private:
    const MeshPiece* get_pieces(const Mesh& mesh) const { return guest<const MeshPiece>(meshes_.pieces + mesh.piece_offset); }
    const MaterialTexture* get_textures(const Material& material) const {
        return guest<const MaterialTexture>(meshes_.material_textures + material.texture_offset);
    }
    const MapTexture* get_map_textures() const {
        return guest<const MapTexture>(reinterpret_cast<uint64_t>(scene_.nested_index) + scene_.nested_index->texture_offset);
    }

    uint64_t get_placeholder(const MapTexture& texture, uint64_t default_texture) const {
        if ((texture.flags & kHasPlaceholder) == 0) return default_texture;
        return load<uint64_t>(scene_.texture_packs[texture.pack] + 0x20) + uint64_t{texture.slot} * 0x78;
    }

    static void keep_loaded(StreamedTexture& texture, RequestQueue& queue, uint16_t id) {
        constexpr uint16_t kLoadFull = 8;
        if (texture.state == 1) {
            texture.idle_frames = 0;
            return;
        }
        if (queue.count >= 10) return;
        const uint32_t number = uint32_t{id} + 1;
        const bool is_requested = std::any_of(queue.requests, queue.requests + queue.count,
                                              [&](TextureRequest request) { return request.kind == kLoadFull && request.number == number; });
        if (is_requested) return;
        queue.requests[queue.count++] = {static_cast<uint16_t>(number), kLoadFull};
    }

    const MapScene& scene_;
    const MeshTable& meshes_;
    const uint16_t* streamed_index_;
};

// x0 map scene, x3 the streamed texture of each texture id (0: none), x4 streamed textures, x5 requests, x6 demands, x7 near meshes count too
int update_texture_use(Ctx* c, uint64_t, void*) {
    const MapScene& scene = *guest<const MapScene>(c->x[0]);
    const TextureUse use(scene, guest<const uint16_t>(c->x[3]));
    use.mark_materials((c->x[7] & 1) != 0);
    use.mark_textures();
    const uint64_t defaults = load<uint64_t>(load<uint64_t>(get_engine() + 120) + 6352);
    const bool may_be_missing = use.update_textures(c->x[4], *guest<RequestQueue>(c->x[5]), guest<const TextureDemand>(c->x[6]), load<uint64_t>(defaults + 120));
    if (may_be_missing) use.mark_waiting_materials();
    const bool is_any_waiting = has_any_bit(scene.waiting_materials, static_cast<int32_t>(scene.mesh_table->material_count));
    if (is_any_waiting) use.mark_waiting_meshes();
    return 1;
}

// ---- main+0xf9fff0: the planes of a turned box --------------------------------------------------------------------------------------

struct TurnedBox {
    Matrix matrix;
    float half_size[4];
};
static_assert(sizeof(TurnedBox) == 80);

struct BoxPlane {
    float normal[4];
    float distance;
    uint32_t unused0[3];
};
static_assert(sizeof(BoxPlane) == 32);

// FRSQRTE as the Arm manual defines it: 8 bits, from the top bits of the fraction and the lowest bit of the exponent.
constexpr std::array<uint8_t, 512> kInverseRootEstimates = [] {
    std::array<uint8_t, 512> estimates{};
    for (uint32_t scaled = 128; scaled < 512; ++scaled) {
        const uint32_t middle = scaled < 256 ? scaled * 2 + 1 : ((scaled >> 1) * 2 + 1) * 2;
        uint32_t root = 512;
        while (uint64_t{middle} * (root + 1) * (root + 1) < (1u << 28)) ++root;
        estimates[scaled] = static_cast<uint8_t>((root + 1) / 2);
    }
    return estimates;
}();

float estimate_inverse_root(float value) {
    const uint32_t bits = std::bit_cast<uint32_t>(value);
    const uint32_t exponent = bits >> 23;
    const uint32_t fraction = bits & 0x7fffffu;
    const uint32_t scaled = (exponent & 1) != 0 ? 0x80u | fraction >> 16 : 0x100u | fraction >> 15;
    return std::bit_cast<float>((380 - exponent) / 2 << 23 | uint32_t{kInverseRootEstimates[scaled]} << 15);
}

[[gnu::target("fma")]] float refine_inverse_root(float estimate, float value) {
    const float product = estimate * value;
    const float half = estimate * -0.5f;
    return estimate * std::fma(half, product, 1.5f);
}

// x0 box, x1 planes. A length that is zero or not finite, or a NaN: nothing is written and the lifted function runs.
[[gnu::target("fma")]] int build_box_planes(Ctx* c, uint64_t, void*) {
#pragma clang fp contract(off)
    const TurnedBox& box = *guest<const TurnedBox>(c->x[0]);
    BoxPlane* planes = guest<BoxPlane>(c->x[1]);
    const __m128 rows[4] = {_mm_loadu_ps(box.matrix.rows[0]), _mm_loadu_ps(box.matrix.rows[1]), _mm_loadu_ps(box.matrix.rows[2]), _mm_loadu_ps(box.matrix.rows[3])};
    const __m128 sizes[3] = {_mm_set1_ps(box.half_size[0]), _mm_set1_ps(box.half_size[1]), _mm_set1_ps(box.half_size[2])};
    const __m128 sign = _mm_set1_ps(-0.0f);
    const __m128 half = _mm_mul_ps(sizes[1], rows[1]);
    const __m128 reach = _mm_fmadd_ps(sizes[2], rows[2], _mm_fmadd_ps(sizes[0], rows[0], half));
    const __m128 back_reach = _mm_fnmadd_ps(sizes[2], rows[2], _mm_fnmadd_ps(sizes[0], rows[0], _mm_xor_ps(half, sign)));
    alignas(16) float corners[2][4];
    _mm_store_ps(corners[0], _mm_add_ps(rows[3], reach));
    _mm_store_ps(corners[1], _mm_add_ps(rows[3], back_reach));

    alignas(16) float normals[6][4];
    float distances[6];
    for (int axis = 0; axis < 3; ++axis) {
        const float* row = box.matrix.rows[axis];
        const float square_x = row[0] * row[0], square_y = row[1] * row[1], square_z = row[2] * row[2];
        const float length_sq = (square_x + square_y) + square_z;
        const bool has_length = length_sq >= std::numeric_limits<float>::min() && length_sq <= std::numeric_limits<float>::max();
        if (!has_length) return 0;
        const float estimate = estimate_inverse_root(length_sq);
        const float inverse_length = refine_inverse_root(refine_inverse_root(estimate, length_sq), length_sq);
        const bool is_too_long = estimate <= 1e-6f;
        for (int side = 0; side < 2; ++side) {
            const int index = axis * 2 + side;
            const __m128 direction = side == 0 ? rows[axis] : _mm_xor_ps(rows[axis], sign);
            const __m128 with_old_w = _mm_blend_ps(direction, _mm_loadu_ps(planes[index].normal), 8);
            const __m128 normal = is_too_long ? _mm_setzero_ps() : _mm_mul_ps(with_old_w, _mm_set1_ps(inverse_length));
            _mm_store_ps(normals[index], normal);
            const float* corner = corners[side];
            const float along_x = corner[0] * normals[index][0], along_y = corner[1] * normals[index][1], along_z = corner[2] * normals[index][2];
            distances[index] = -((along_x + along_y) + along_z);
            const bool is_number = _mm_movemask_ps(_mm_cmpunord_ps(normal, with_old_w)) == 0 && !std::isnan(distances[index]);
            if (!is_number) return 0;
        }
    }
    for (int index = 0; index < 6; ++index) {
        std::memcpy(planes[index].normal, normals[index], sizeof normals[index]);
        planes[index].distance = distances[index];
    }
    return 1;
}

// ---- textures of a material: main+0x1104200 -------------------------------------------------------------------------------------------
// The game looks up each texture and sampler and binds them one by one, through four functions. Here a stage's textures go out together.

struct ShaderVariant {
    std::byte unused0[32];
    int32_t* texture_locations;
    std::byte unused1[20];
    uint8_t texture_count;
};
static_assert(offsetof(ShaderVariant, texture_count) == 60);

// All lists and names are offsets from its start
struct ProgramReflection {
    std::byte unused0[8];
    int32_t option_count;
    uint32_t options;           // ProgramOption
    std::byte unused1[16];
    int16_t block_count;
    uint16_t block_location_count;
    uint32_t blocks;            // ProgramBlock
    uint32_t block_locations;   // one byte for each location: its place in that list
    std::byte unused2[12];
    int16_t sampler_count;
    uint16_t location_count;
    uint32_t samplers;          // ProgramSampler
    uint32_t locations;         // one byte for each location: its place in that list
    std::byte unused3[24];
    uint32_t block_members;     // ProgramBlockMember
};
static_assert(offsetof(ProgramReflection, blocks) == 0x24 && offsetof(ProgramReflection, locations) == 0x40);
static_assert(offsetof(ProgramReflection, block_members) == 0x5c);

struct ProgramSampler {
    uint32_t name;
    uint32_t bindings;    // offset of the ProgramBinding list
    uint8_t location;
    uint8_t binding_count;
    uint16_t unused0;
};
static_assert(sizeof(ProgramSampler) == 12);

struct ProgramBlock {
    uint32_t name;
    uint16_t member_count;
    uint16_t first_member;
    uint32_t bindings;    // offset of the ProgramBinding list
    uint8_t location;
    uint8_t binding_count;
    uint16_t unused0;
};
static_assert(sizeof(ProgramBlock) == 16);

struct ProgramBlockMember {
    uint32_t name;
    uint32_t place;
};

struct ProgramBinding {
    uint8_t stage, slot;
};

class StageTextures {
public:
    void set(uint32_t slot, nxrt::nvn::TextureWithSampler texture) {
        used_ |= uint64_t{1} << slot;
        textures_[slot] = texture;
    }

    void bind(void* command_buffer, uint32_t stage) const {
        for (uint64_t left = used_; left != 0;) {
            const uint32_t first = std::countr_zero(left);
            const uint32_t count = std::countr_one(left >> first);
            nxrt::nvn::bind_textures(command_buffer, stage, first, count, textures_ + first);
            left &= left + (uint64_t{1} << first);
        }
    }

private:
    uint64_t used_ = 0;
    nxrt::nvn::TextureWithSampler textures_[64];
};

int bind_material_textures(Ctx* c, uint64_t, void*) {
    const ShaderVariant& variant = *guest<const ShaderVariant>(c->x[0]);
    const MaterialTexture* entries = guest<const MaterialTexture>(c->x[1]);
    const uint64_t* textures = guest<const uint64_t>(c->x[2]);
    const uint64_t samplers = load<uint64_t>(c->x[3] + 0x30);
    const uint64_t graphics = load<uint64_t>(load<uint64_t>(g_main_base + 0x1acac98));
    const uint64_t program = load<uint64_t>(load<uint64_t>(graphics + 0x46d0));
    const int32_t first_texture_id = load<int32_t>(load<uint64_t>(g_main_base + 0x1ae9528));
    const int32_t first_sampler_id = load<int32_t>(g_main_base + 0x1b4007c);
    const uint32_t* nvn_stages = guest<const uint32_t>(g_main_base + 0x14eaf0c);
    const ProgramReflection& reflection = *guest<const ProgramReflection>(program);
    const uint8_t* locations = guest<const uint8_t>(program + reflection.locations);
    const ProgramSampler* program_samplers = guest<const ProgramSampler>(program + reflection.samplers);
    StageTextures stages[6];
    for (uint32_t i = 0; i < variant.texture_count; ++i) {
        const uint32_t location = static_cast<uint32_t>(variant.texture_locations[i]);
        if (location >= reflection.location_count) continue;
        if (locations[location] == 0xff) continue;

        const MaterialTexture& entry = entries[i];
        const uint64_t texture = textures[entry.texture];
        const bool is_flat = load<uint8_t>(texture + 0xc) < 2;
        const uint64_t sampler = samplers + (is_flat ? entry.flat_sampler : entry.volume_sampler) * uint64_t{0x20};
        const int32_t texture_id = first_texture_id + load<int32_t>(texture + 0x34);
        const int32_t sampler_id = first_sampler_id + load<int32_t>(load<uint64_t>(sampler + 0x18) + 0x6c);
        const ProgramSampler& program_sampler = program_samplers[locations[location]];
        const ProgramBinding* bindings = guest<const ProgramBinding>(program + program_sampler.bindings);
        for (uint32_t k = 0; k < program_sampler.binding_count; ++k) {
            const uint32_t stage = nvn_stages[bindings[k].stage];
            const bool is_known = stage < 6 && bindings[k].slot < 64;
            if (!is_known) return 0;
            stages[stage].set(bindings[k].slot, {texture_id, sampler_id});
        }
    }
    void* command_buffer = guest<void>(load<uint64_t>(graphics + 0x4620));
    for (uint32_t stage = 0; stage < 6; ++stage) stages[stage].bind(command_buffer, stage);
    return 1;
}

// ---- constants of a material ----------------------------------------------------------------------------------------------------------

struct ConstantBuffer {
    std::byte unused0[16];
    int32_t size;
    uint32_t unused1;
    uint64_t addresses[3];   // one for each frame in flight
};
static_assert(offsetof(ConstantBuffer, addresses) == 24);

int bind_constant_buffer(Ctx* c, uint64_t, void*) {
    const ConstantBuffer& buffer = *guest<const ConstantBuffer>(c->x[0]);
    const uint32_t location = static_cast<uint32_t>(c->x[1]);
    const uint64_t graphics = load<uint64_t>(load<uint64_t>(g_main_base + 0x1acac98));
    const uint64_t program = load<uint64_t>(load<uint64_t>(graphics + 0x46d0));
    const ProgramReflection& reflection = *guest<const ProgramReflection>(program);
    if (location >= reflection.block_location_count) return 1;
    const uint8_t place = guest<const uint8_t>(program + reflection.block_locations)[location];
    if (place == 0xff) return 1;

    const ProgramBlock& block = guest<const ProgramBlock>(program + reflection.blocks)[place];
    const ProgramBinding* bindings = guest<const ProgramBinding>(program + block.bindings);
    const uint32_t* nvn_stages = guest<const uint32_t>(g_main_base + 0x14eaf0c);
    const uint64_t command_buffer = load<uint64_t>(graphics + 0x4620);
    const uint64_t bind_uniform_buffer = load<uint64_t>(load<uint64_t>(g_main_base + 0x1ae9848));
    const uint64_t address = buffer.addresses[load<int32_t>(load<uint64_t>(g_main_base + 0x1ae9478))];
    const uint64_t size = static_cast<uint64_t>(int64_t{buffer.size});
    GuestFrame frame(c, 0x50, 0);
    for (uint32_t i = 0; i < block.binding_count; ++i) {
        c->x[0] = command_buffer;
        c->x[1] = nvn_stages[bindings[i].stage];
        c->x[2] = bindings[i].slot;
        c->x[3] = address;
        c->x[4] = size;
        call_guest(c, bind_uniform_buffer, 0xfb80a0);
    }
    return 1;
}

int copy_words(Ctx* c, uint64_t, void*) {
    const int32_t count = static_cast<int32_t>(c->x[2]);
    if (count > 0) std::memcpy(guest<void>(c->x[0]), guest<const void>(c->x[1]), size_t{4} * static_cast<uint32_t>(count));
    return 1;
}

// ---- shader names: the game compares them one by one through an import ------------------------------------------------------------------

template <typename T>
const T* find_named(uint64_t program, uint64_t list, int count, uint64_t name) {
    const T* entries = guest<const T>(list);
    for (int i = 0; i < count; ++i) {
        const int order = std::strcmp(guest<const char>(program + entries[i].name), guest<const char>(name));
        if (order == 0) return entries + i;
    }
    return nullptr;
}

constexpr uint64_t kNotFound = 0xffffffff;

int find_sampler(Ctx* c, uint64_t, void*) {
    const uint64_t program = load<uint64_t>(c->x[0]);
    const ProgramReflection& reflection = *guest<const ProgramReflection>(program);
    const ProgramSampler* sampler = find_named<ProgramSampler>(program, program + reflection.samplers, reflection.sampler_count, c->x[1]);
    c->x[0] = sampler ? sampler->location : kNotFound;
    return 1;
}

int find_block(Ctx* c, uint64_t, void*) {
    const uint64_t program = load<uint64_t>(c->x[0]);
    const ProgramReflection& reflection = *guest<const ProgramReflection>(program);
    const ProgramBlock* block = find_named<ProgramBlock>(program, program + reflection.blocks, reflection.block_count, c->x[1]);
    c->x[0] = block ? block->location : kNotFound;
    return 1;
}

int find_block_member(Ctx* c, uint64_t, void*) {
    const uint64_t program = load<uint64_t>(c->x[0]);
    const uint32_t location = static_cast<uint32_t>(c->x[1]);
    const ProgramReflection& reflection = *guest<const ProgramReflection>(program);
    // the game lets the first location past the end through and reads the byte behind the list
    if (location > reflection.block_location_count) {
        c->x[0] = 0;
        return 1;
    }
    const uint8_t place = guest<const uint8_t>(program + reflection.block_locations)[location];
    if (place == 0xff) {
        c->x[0] = kNotFound;
        return 1;
    }
    const ProgramBlock& block = guest<const ProgramBlock>(program + reflection.blocks)[place];
    const uint64_t members = program + reflection.block_members + block.first_member * sizeof(ProgramBlockMember);
    const ProgramBlockMember* member = find_named<ProgramBlockMember>(program, members, block.member_count, c->x[2]);
    c->x[0] = member ? member->place : kNotFound;
    return 1;
}

struct ProgramOption {
    uint32_t unused0[2];
    uint32_t name;
};

int find_option(Ctx* c, uint64_t, void*) {
    const uint64_t program = load<uint64_t>(c->x[0]);
    const ProgramReflection& reflection = *guest<const ProgramReflection>(program);
    const uint64_t options = program + reflection.options;
    const ProgramOption* option = find_named<ProgramOption>(program, options, reflection.option_count, c->x[1]);
    c->x[0] = option ? static_cast<uint32_t>(option - guest<const ProgramOption>(options)) : kNotFound;
    return 1;
}

// ---- main+0x10f21fc: the light lists of the cells -------------------------------------------------------------------------------------

struct LightNode {
    const LightNode* next;
    uint8_t light;
};

struct LightCell {
    uint32_t first;
    uint16_t point_count;
    uint16_t spot_count;
};

struct LightGridSize {
    uint32_t width, height, depth;
};

struct LightGridFrame {
    std::byte unused0[0x158];
    uint32_t index_count;
    std::byte unused1[44];
    uint8_t* indices;
};
static_assert(offsetof(LightGridFrame, indices) == 0x188);
static_assert(sizeof(LightGridFrame) == 0x190);

struct LightGrid {
    std::byte unused0[8];
    int32_t frame;
    std::byte unused1[20];
    LightGridFrame frames[8];
    std::byte unused2[32];
    const LightNode** point_lists;
    const LightNode** spot_lists;
};
static_assert(offsetof(LightGrid, frames) == 0x20);
static_assert(offsetof(LightGrid, point_lists) == 0xcc0);

// Cells with the same lights as the one before them in z, x or y share its part of the list.
class LightCellWriter {
public:
    LightCellWriter(LightGrid& grid, const LightGridSize& size, LightCell* cells)
        : grid_(grid), size_(size), cells_(cells), frame_(grid.frames[grid.frame]) {}

    void run() {
        for (uint32_t x = 0; x < size_.width; ++x) {
            for (uint32_t y = 0; y < size_.height; ++y) {
                for (uint32_t z = 0; z < size_.depth; ++z) {
                    LightCell& cell = cells_[index_];
                    const bool has_lights = add_lights(cell);
                    if (has_lights) share_with_neighbor(cell, x, y, z);
                    ++index_;
                }
            }
        }
        frame_.index_count = count_;
    }

private:
    bool add_lights(LightCell& cell) {
        cell_start_ = count_;
        cell.first = count_;
        cell.point_count = add_list(grid_.point_lists[index_]);
        cell.spot_count = add_list(grid_.spot_lists[index_]);
        return count_ != cell_start_;
    }

    uint16_t add_list(const LightNode* node) {
        const uint32_t start = count_;
        for (; node != nullptr; node = node->next) frame_.indices[count_++] = node->light;
        return static_cast<uint16_t>(count_ - start);
    }

    void share_with_neighbor(LightCell& cell, uint32_t x, uint32_t y, uint32_t z) {
        const uint32_t layer = size_.height * size_.depth;
        bool is_shared = z != 0 && share(cell, 1);
        if (!is_shared) is_shared = x != 0 && share(cell, layer);
        if (!is_shared) is_shared = y != 0 && share(cell, size_.depth);
        if (is_shared) count_ = cell_start_;
    }

    bool share(LightCell& cell, uint32_t distance) {
        const LightCell& other = *(&cell - distance);
        const bool has_same_counts = other.point_count == cell.point_count && other.spot_count == cell.spot_count;
        if (!has_same_counts) return false;
        const uint8_t* lights = frame_.indices + cell.first;
        const bool has_same_lights = std::equal(lights, lights + cell.point_count + cell.spot_count, frame_.indices + other.first);
        if (has_same_lights) cell.first = other.first;
        return has_same_lights;
    }

    LightGrid& grid_;
    const LightGridSize& size_;
    LightCell* cells_;
    LightGridFrame& frame_;
    uint32_t index_ = 0;
    uint32_t count_ = 0;
    uint32_t cell_start_ = 0;
};

// The end of main+0x10f0c60: its frame holds the caller's registers.
void leave_light_grid(Ctx* c) {
    c->x[31] += 0x200;
    const uint64_t* saved = guest<const uint64_t>(c->x[31]);
    for (int i = 0; i < 8; ++i) {
        c->v[15 - i] = {};
        c->v[15 - i].d[0] = saved[i];
    }
    c->x[29] = saved[8];
    c->x[30] = saved[9];
    for (int i = 0; i < 10; ++i) c->x[28 - i] = saved[10 + i];
    c->x[31] += 0xa0;
}

int write_light_cells(Ctx* c, uint64_t, void*) {
    LightCellWriter(*guest<LightGrid>(c->x[19]), *guest<const LightGridSize>(c->x[24]), guest<LightCell>(c->x[21])).run();
    leave_light_grid(c);
    return 1;
}

// ---- main+0x103ddb0: moves a model's vertices with its bones ---------------------------------------------------------------------------

// For a model out of view, the game records this first and fills the bones and matrices later, for the shadow views: enough for a GPU that
// starts at the submit. `[nvn] send_ahead` starts it earlier, so the game's own function, once a frame per model, fills them here.
int fill_model_before_skinning(Ctx* c, uint64_t, void*) {
    const uint64_t model = c->x[0];
    const bool is_skinned = (load<uint64_t>(model + 0xab8) >> 42 & 1) != 0;
    if (is_skinned) return 0;
    const bool has_bones = load<uint16_t>(model + 0xc40) != 0;
    if (!has_bones) return 0;

    {
        GuestFrame frame(c, 0x10, 0);
        call_guest(c, g_main_base + 0x1035dc0, 0x103ddb4);
    }
    c->x[0] = model;
    return 0;
}

// ---- main+0xfddce0: the first draw of an effect at half size ---------------------------------------------------------------------------

void store_transposed(float* to, const Matrix& matrix) {
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row) *to++ = matrix.rows[row][column];
}

Matrix multiply(const Matrix& left, const Matrix& right) {
    Matrix product;
    for (int row = 0; row < 4; ++row) {
        const float* factors = left.rows[row];
        for (int column = 0; column < 4; ++column) {
            float sum = right.rows[0][column] * factors[0];
            for (int i = 1; i < 4; ++i) sum = std::fma(right.rows[i][column], factors[i], sum);
            product.rows[row][column] = sum;
        }
    }
    return product;
}

// The game draws the effect with these constants and fills them later in the frame, in main+0xfdcbb0: too late for a GPU that has started.
int fill_effect_before_draw(Ctx* c, uint64_t, void*) {
    const uint64_t effect = c->x[0];
    const uint64_t state = load<uint64_t>(load<uint64_t>(g_main_base + 0x1b40698) + 0x48);
    const bool has_effects = load<uint8_t>(state + 0x61) == 1;
    const bool is_off = (load<uint8_t>(state + 0x62) & 1) != 0;
    const bool is_loaded = load<uint64_t>(effect + 0x20) != 0;
    const bool is_outdated = load<uint8_t>(effect + 0xd0) == 1;
    if (!has_effects || is_off || !is_loaded || !is_outdated) return 0;

    const uint64_t view = load<uint64_t>(state + 0x38);
    const uint64_t target = load<uint64_t>(state + 0x40);
    const Matrix& to_view = *guest<const Matrix>(view + 0x50);
    const Matrix& projection = *guest<const Matrix>(view + 0xd0);
    const float near_plane = load<float>(view + 0x3d0), far_plane = load<float>(view + 0x3d4);
    const float width = static_cast<float>(load<uint32_t>(target + 0x14a4)), height = static_cast<float>(load<uint32_t>(target + 0x14a8));
    const int32_t frame_copy = load<int32_t>(g_main_base + 0x1b40060);
    float* constants = guest<float>(load<uint64_t>(effect + 0x88 + frame_copy * 8));
    store_transposed(constants, to_view);
    store_transposed(constants + 16, multiply(to_view, projection));
    const float rest[8] = {far_plane - near_plane, far_plane * near_plane, far_plane, 0.0f, width, height, 1.0f / width, 1.0f / height};
    std::copy(std::begin(rest), std::end(rest), constants + 32);
    return 0;
}

}  // namespace

bool write_fading_plant_rows(Ctx* c, InstanceManager& manager, uint32_t cell_index, const View& view, uint64_t buffer) {
    const DrawCell& cell = manager.cells[cell_index];
    const bool fades_plants = (cell.flags & kFadesPlants) != 0;
    if (!fades_plants) return false;
    if (cell.instance_count == 0) return true;
    FadingPlantRows rows(c, manager, cell_index, view, buffer);
    if (t_postpones_rows) postpone([rows]() mutable { rows.write(); });
    else rows.write();
    return true;
}

void arm_native_scene(uint64_t main_base) {
    g_main_base = main_base;
    g_has_max_lod = nxrt::config_get_bool("xc3", "max_lod", false);
    nxrt::hook_add_entry(main_base + 0x1027b40, write_instance_rows);
    nxrt::hook_add_entry(main_base + 0x1025820, select_instance_blocks);
    nxrt::hook_add_entry(main_base + 0x10262c0, select_instances);
    nxrt::hook_add_entry(main_base + 0x10e58c0, update_part_tree);
    nxrt::hook_add_entry(main_base + 0x10e5b60, update_part_lod);
    nxrt::hook_add_entry(main_base + 0x103ed00, update_model_bounds);
    nxrt::hook_add_entry(main_base + 0x10e3c40, update_texture_use);
    nxrt::hook_add_entry(main_base + 0xf9fff0, build_box_planes);
    nxrt::hook_add_entry(main_base + 0x1104200, bind_material_textures);
    nxrt::hook_add_entry(main_base + 0x103ddb0, fill_model_before_skinning);
    nxrt::hook_add_entry(main_base + 0xfddce0, fill_effect_before_draw);
    nxrt::hook_add_mid(main_base + 0x10f21fc, write_light_cells);
    nxrt::hook_add_entry(main_base + 0xfb7fe0, bind_constant_buffer);
    nxrt::hook_add_entry(main_base + 0xfb67a0, copy_words);
    nxrt::hook_add_entry(main_base + 0xfb75e0, find_sampler);
    nxrt::hook_add_entry(main_base + 0xfb7680, find_block);
    nxrt::hook_add_entry(main_base + 0xfb7700, find_block_member);
    nxrt::hook_add_entry(main_base + 0xfb6100, find_option);
}

}  // namespace xc3
