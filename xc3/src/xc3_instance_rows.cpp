// SPDX-License-Identifier: GPL-3.0-or-later
#include "xc3_instance_rows.h"

#include <immintrin.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numbers>
#include <utility>

#include "nxrt/config.h"
#include "xc3_parallel_scene.h"

namespace xc3 {
namespace {

using namespace scene;
namespace gpu = nxrt::nvn::instance_rows;

// ---- the turns of an instance ---------------------------------------------------------------------------------------------------------

float call_math(Ctx* c, uint32_t function_offset, float angle, uint32_t return_offset) {
    set_float_argument(c, angle);
    call_guest(c, g_main_base + function_offset, return_offset);
    return c->v[0].f[0];
}

// cos, sin, 1 and -sin of every angle byte, from the game's own sinf and cosf.
struct TurnTable {
    alignas(16) float turns[256][4];

    explicit TurnTable(Ctx* c) {
        const GuestFrame frame(c, 176, 80);
        for (uint32_t angle = 0; angle < 256; ++angle) {
            const float radians = static_cast<float>(angle) * (std::numbers::pi_v<float> / 128.0f);
            const float sine = call_math(c, 0x1492ae0, radians, 0x1027e94);
            const float cosine = call_math(c, 0x1492af0, radians, 0x1027ea4);
            turns[angle][0] = cosine;
            turns[angle][1] = sine;
            turns[angle][2] = 1.0f;
            turns[angle][3] = -sine;
        }
    }
};

const TurnTable& get_turn_table(Ctx* c = nullptr) {
    static const TurnTable table(c);
    return table;
}

// ---- the density of the grass -----------------------------------------------------------------------------------------------------------

struct GrassCopies {
    uint32_t density = 1;   // at most the capacity
    float ends[gpu::kCopyCapacity] = {};
} g_grass_copies;

void add_copies(gpu::Kind& kind, const BlockGroup& group, Vec3 camera) {
    std::memcpy(kind.viewer, &camera, sizeof kind.viewer);
    std::memcpy(kind.copy_ends, g_grass_copies.ends, sizeof kind.copy_ends);
    kind.copy_reach = group.get_grass_spacing() * 0.6f;
    kind.copy_share = 1.0f / static_cast<float>(g_grass_copies.density - 1);
}

// ---- kinds ------------------------------------------------------------------------------------------------------------------------------

// What pushes plants down: the characters, at most six.
void read_pushers(uint64_t pool, gpu::Kind& kind) {
    kind.pusher_count = static_cast<uint32_t>(std::min<uint64_t>(load<uint64_t>(pool + 0xb200), std::size(kind.pushers)));
    for (uint32_t i = 0; i < kind.pusher_count; ++i) std::memcpy(kind.pushers[i], guest<const float>(pool + 0xb1a0 + i * 16), sizeof(Vec3));
}

uint32_t get_kind_flags(const RowStyle& style) {
    const uint32_t source = style.has_blocks ? 0 : gpu::kIsListed;
    if (style.is_billboard) return source | gpu::kBillboard | (style.has_blocks ? gpu::kHasNormal : 0);
    return source | (style.has_blocks ? gpu::kPoseFromAddress : 0);
}

gpu::Kind make_kind(const RowStyle& style, Vec3 camera) {
    gpu::Kind kind = {};
    kind.flags = get_kind_flags(style);
    kind.origin[0] = fp_frint32(camera.x, 2);
    kind.origin[1] = fp_frint32(camera.y, 2);
    kind.origin[2] = fp_frint32(camera.z, 2);
    const float step = fp_mul32(fp_add32(style.size, style.size), 1.0f / 32.0f);
    for (uint32_t index = 0; index < std::size(kind.sizes); ++index)
        kind.sizes[index] = fp_sub32(fp_fma32(static_cast<float>(index), step, 1.0f), style.size);
    return kind;
}

// ---- rows written by the processor: the same as in gen_instance_rows_shader.py ------------------------------------------------------------

struct MatrixRow {
    uint16_t halves[12];
    uint8_t color[4];
};
static_assert(sizeof(MatrixRow) == 28);

struct BillboardRow {
    Vec3 position;
    uint8_t color[4];
    int8_t normal[4];
};
static_assert(sizeof(BillboardRow) == 20);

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
    explicit RowWriter(const gpu::Kind& kind)
        : table_(get_turn_table()), kind_(kind), origin_(_mm_setr_ps(kind.origin[0], kind.origin[1], kind.origin[2], 0.0f)) {}

    void write(const InstancePoint& point, std::byte* row) const {
        if (is_billboard()) return write_billboard(point, *reinterpret_cast<BillboardRow*>(row));
        write_matrix(point, {point.get_angle(), kind_.sizes[point.get_size_index()], get_lift(point.position)}, *reinterpret_cast<MatrixRow*>(row));
    }

    // The turn and the size of a plant come from its address.
    void write(const Plant& plant, std::byte* row) const {
        if (is_billboard()) {
            BillboardRow& billboard = *reinterpret_cast<BillboardRow*>(row);
            write_billboard(plant.point, billboard);
            const float* normal = &plant.normal.x;
            for (int axis = 0; axis < 3; ++axis) billboard.normal[axis] = static_cast<int8_t>(static_cast<int32_t>(normal[axis] * 127.0f));
            billboard.normal[3] = 0;
            return;
        }
        const uint32_t address = static_cast<uint32_t>(to_guest(&plant));
        const uint8_t angle = static_cast<uint8_t>(address + (address >> 1) + (address >> 2));
        write_matrix(plant.point, {angle, kind_.sizes[get_slot(address)], get_lift(plant.point.position)}, *reinterpret_cast<MatrixRow*>(row));
    }

    // Copies follow a golden-angle spiral from their plant outwards. All that differs between them comes from the plant's address, so it stays.
    void write_copy(const Plant& plant, uint32_t copy, std::byte* row) const {
        constexpr uint32_t kGoldenTurn = 158;
        constexpr float kShrinkPart = 0.15f, kFlattest = 0.2f;
        const uint32_t seed = mix_bits(static_cast<uint32_t>(to_guest(&plant)) / sizeof(Plant));
        const uint32_t hash = mix_bits(seed + copy * 0x9e3779b9u);
        const float place = static_cast<float>(copy) - static_cast<float>(hash & 0xff) / 256.0f;
        const float reach = kind_.copy_reach * std::sqrt(place * kind_.copy_share);
        const float* turn = table_.turns[(seed + copy * kGoldenTurn) & 0xff];
        const float x = turn[0] * reach, z = turn[1] * reach;
        const Vec3 own = plant.point.position;
        const float slope = plant.normal.x * x + plant.normal.z * z;   // the game's x and z point the other way

        InstancePoint point = plant.point;
        point.position = {own.x + x, own.y + slope / std::max(plant.normal.y, kFlattest), own.z + z};
        const Vec3 away = {own.x - kind_.viewer[0], own.y - kind_.viewer[1], own.z - kind_.viewer[2]};
        const float end = kind_.copy_ends[copy];
        const float scale = std::clamp((end - std::sqrt(dot(away, away))) / (end * kShrinkPart), 0.0f, 1.0f);
        const Pose pose = {static_cast<uint8_t>(hash >> 8), kind_.sizes[(hash >> 16) & 15] * scale, get_lift(point.position)};
        write_matrix(point, pose, *reinterpret_cast<MatrixRow*>(row));
    }

    void set_alpha(std::byte* row, uint32_t alpha) const {
        uint8_t* color = is_billboard() ? reinterpret_cast<BillboardRow*>(row)->color : reinterpret_cast<MatrixRow*>(row)->color;
        color[3] = static_cast<uint8_t>(alpha);
    }

private:
    struct Pose {
        uint8_t angle;
        float size;
        float lift;
    };

    static uint32_t mix_bits(uint32_t value) {
        value = (value ^ (value >> 16)) * 0x7feb352du;
        value = (value ^ (value >> 15)) * 0x846ca68bu;
        return value ^ (value >> 16);
    }

    bool is_billboard() const { return (kind_.flags & gpu::kBillboard) != 0; }

    float get_lift(Vec3 plant) const {
        for (uint32_t i = 0; i < kind_.pusher_count; ++i) {
            const float* pusher = kind_.pushers[i];
            const Vec3 offset = {pusher[0] - plant.x, pusher[1] - plant.y, pusher[2] - plant.z};
            const float distance_squared = dot(offset, offset);
            if (distance_squared <= 0.16000001f) return -0.8f;
            if (distance_squared <= 1.0f) return ((std::sqrt(distance_squared) - 0.4f) / -0.6f + 1.0f) * -0.8f;
        }
        return 0.0f;
    }

    void write_billboard(const InstancePoint& point, BillboardRow& row) const {
        row.position = {point.position.x, point.position.y + get_lift(point.position), point.position.z};
        std::memcpy(row.color, point.color, sizeof row.color);
    }

    [[gnu::target("sse4.1")]] void write_matrix(const InstancePoint& point, Pose pose, MatrixRow& row) const {
        const __m128 basis = _mm_mul_ps(_mm_load_ps(table_.turns[pose.angle]), _mm_set1_ps(pose.size));
        const __m128 position_mask = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
        const __m128 position = _mm_and_ps(_mm_loadu_ps(&point.position.x), position_mask);
        const __m128 lifted = _mm_add_ps(position, _mm_setr_ps(-0.0f, pose.lift, -0.0f, 0.0f));
        const __m128 offset = _mm_sub_ps(lifted, origin_);

        // halves: cos, sin, size, -sin, x, y, z, 0
        const __m128i halves = pack_halves(basis, offset);
        const __m128i first = _mm_shuffle_epi8(halves, _mm_setr_epi8(0, 1, 14, 15, 2, 3, 8, 9, 14, 15, 4, 5, 14, 15, 10, 11));
        const __m128i last = _mm_shuffle_epi8(halves, _mm_setr_epi8(6, 7, 14, 15, 0, 1, 12, 13, -1, -1, -1, -1, -1, -1, -1, -1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&row.halves[0]), first);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(&row.halves[8]), last);
        std::memcpy(row.color, point.color, sizeof row.color);
    }

    const TurnTable& table_;
    const gpu::Kind& kind_;
    __m128 origin_;
};

std::byte* get_row(const RowBatch& batch, const gpu::Span& span, uint32_t index) {
    return guest<std::byte>(batch.target + uint64_t{span.start + index * span.step} * 4);
}

// ---- the rows of the map at hand --------------------------------------------------------------------------------------------------------

// Bits of the block flags the game leaves alone: whether all plants of the block are fully there, the store the block is known in, and, in the
// first block only, that the memory of the blocks was not set up anew since the last map
constexpr uint16_t kIsFull = 0x8000, kStoreMask = 0x7000, kStoreUnit = 0x1000, kLastStore = 7, kIsOldMemory = 0x0800;
constexpr uint32_t kPlantOffset = offsetof(InstanceBlock, instances) % sizeof(Plant);
constexpr uint64_t kPageSize = 4096;

struct MapRows {
    std::vector<std::unique_ptr<RowBatch>> batches;   // until the GPU has them
    bool is_on_gpu = false;
    uint32_t instance_buffer = 0;   // what the known blocks were uploaded to, 0: nothing
    uint64_t first_plant = 0;       // all blocks lie in one piece of memory
    uint16_t store = 0;             // blocks known in another store are unknown
    bool has_old_blocks = false;
    uint64_t target = 0;
};

MapRows& get_map_rows() {
    static MapRows& rows = *new MapRows;   // never destroyed: the workers outlive static storage
    return rows;
}

uint32_t get_plant_index(const InstanceBlock& block) {
    return static_cast<uint32_t>((to_guest(block.instances) - get_map_rows().first_plant) / sizeof(Plant));
}

RowBatch& get_batch(uint32_t span_count) {
    MapRows& rows = get_map_rows();
    if (!rows.batches.empty()) {
        RowBatch& batch = *rows.batches.back();
        const bool has_kind = batch.kinds.size() < gpu::RowList::kKindCapacity;
        const bool has_spans = batch.spans.size() + span_count <= gpu::RowList::kSpanCapacity;
        if (has_kind && has_spans) return batch;
    }
    auto batch = std::make_unique<RowBatch>();
    batch->kinds.reserve(gpu::RowList::kKindCapacity);   // workers read them while more are added
    batch->spans.reserve(gpu::RowList::kSpanCapacity);
    batch->target = rows.target;
    if (rows.is_on_gpu) batch->list = gpu::make_list();
    const bool loses_uploads = rows.is_on_gpu && !batch->list;
    if (loses_uploads) rows.instance_buffer = 0;
    rows.batches.push_back(std::move(batch));
    return *rows.batches.back();
}

uint32_t add_kind(RowBatch& batch, const gpu::Kind& kind) {
    batch.kinds.push_back(kind);
    return static_cast<uint32_t>(batch.kinds.size() - 1);
}

uint32_t add_spans(RowBatch& batch, uint32_t count) {
    const uint32_t first = static_cast<uint32_t>(batch.spans.size());
    batch.spans.resize(first + count);
    return first;
}

// A cell has two spans for each slot with a draw of its own: solid rows, then faded ones
uint32_t get_span_count(bool has_draw_per_slot) { return has_draw_per_slot ? 2 * static_cast<uint32_t>(SlotCounts{}.size()) : 2; }

void separate_rows(TransientBuffer& buffer) {
    const uint64_t address = buffer.get_address(buffer.used);
    buffer.used += static_cast<uint32_t>(-address & (kPageSize - 1));
}

// ---- the draws of a cell ------------------------------------------------------------------------------------------------------------------

uint16_t saturate_count(uint32_t count) { return static_cast<uint16_t>(std::min(count, 0xffffu)); }
uint32_t align_to_32(uint32_t size) { return size + (-size & 31u); }

uint32_t sum(const SlotCounts& counts) {
    uint32_t total = 0;
    for (const uint32_t count : counts) total += count;
    return total;
}

// Lays the draws of a cell out as the game's writers do and fills its DrawCell. Offsets count from the start of the buffer's half.
class CellLayout {
public:
    CellLayout(const RowStyle& style, DrawCell& cell, TransientBuffer& buffer, const SlotCounts& solid, const SlotCounts& faded) : style_(style), cell_(cell) {
        buffer.used = align_to_32(buffer.used);
        header_ = guest<std::byte>(buffer.get_address(buffer.used));
        const uint32_t header_size = get_header_size();
        const bool has_header = header_size != 0;
        cell.slots_offset = has_header ? buffer.used : 0;
        cell.slots_size = static_cast<uint16_t>(header_size);
        if (has_header) cell.slot_size = static_cast<uint16_t>((style.has_slot_table ? 4 : 0) + (style.is_billboard ? 8 : 0));
        cell.draw_count = 0;
        first_row_ = end_ = buffer.used + header_size;

        if (!style.has_draw_per_slot()) {
            add_draw(0, sum(solid), sum(faded));
        } else {
            for (uint32_t slot = 0; slot < solid.size(); ++slot) {
                const bool is_used = solid[slot] + faded[slot] != 0;
                if (is_used) add_draw(slot, solid[slot], faded[slot]);
            }
        }
        const bool aligns_end = style.is_billboard && style.has_blocks;
        buffer.used = aligns_end ? align_to_32(end_) : end_;
    }

    bool has_draw(uint32_t slot) const { return draws_[slot].is_used; }
    uint32_t get_first_row() const { return first_row_; }
    uint32_t get_solid_row(uint32_t slot) const { return draws_[slot].solid_row; }
    uint32_t get_faded_row(uint32_t slot) const { return draws_[slot].faded_row; }

    // Plants in blocks: the fades decide late how many rows of a draw are solid and how many faded. Faded billboards go down from the end.
    void settle(uint32_t slot, uint32_t solid, uint32_t faded) {
        Draw& draw = draws_[slot];
        const uint32_t row_size = style_.get_row_size();
        const uint32_t end = draw.faded_row;
        const uint32_t faded_offset = style_.is_billboard ? end - faded * row_size : align_to_32(draw.solid_row + solid * row_size);
        draw.faded_row = style_.is_billboard ? end - row_size : faded_offset;
        cell_.solid_counts[draw.index] = saturate_count(solid);
        cell_.faded_counts[draw.index] = saturate_count(faded);
        cell_.faded_offset[draw.index] = faded_offset;
    }

private:
    struct Draw {
        bool is_used = false;
        uint32_t index = 0;
        uint32_t solid_row = 0, faded_row = 0;
    };

    uint32_t get_header_size() const {
        if (style_.is_billboard) return style_.has_slot_table ? 0x180 : 0x100;
        return style_.has_slot_table ? 0x80 : 0;
    }

    void add_draw(uint32_t slot, uint32_t solid, uint32_t faded) {
        write_header(slot);
        const uint32_t row_size = style_.get_row_size();
        const uint32_t index = cell_.draw_count++;
        Draw& draw = draws_[slot];
        draw = {true, index, end_, 0};
        end_ += solid * row_size;
        if (style_.has_blocks) end_ += faded * row_size;
        else if (!style_.is_billboard) end_ = align_to_32(end_);
        draw.faded_row = end_;
        cell_.solid_offset[index] = draw.solid_row;
        cell_.solid_counts[index] = saturate_count(solid);
        cell_.faded_offset[index] = draw.faded_row;
        cell_.faded_counts[index] = saturate_count(faded);
        if (!style_.has_blocks) end_ += faded * row_size;
        if (style_.is_billboard) return;
        if (style_.has_slot_table) end_ = align_to_32(end_);
        if (style_.has_blocks) end_ += 64;
    }

    void write_header(uint32_t slot) {
        if (style_.is_billboard) {
            const float step = (style_.size + style_.size) * 0.03125f;
            const float scaled = step * static_cast<float>(slot) - style_.size;
            const bool is_one_draw = !style_.has_draw_per_slot();
            const bool is_odd = (slot & 1) != 0;
            add_to_header(is_one_draw || is_odd ? 1.0f : -1.0f);
            add_to_header(is_one_draw ? 1.0f : scaled + 1.0f);
        }
        if (style_.has_slot_table) add_to_header(slot * 2);
    }

    template <typename T>
    void add_to_header(T value) {
        std::memcpy(header_, &value, sizeof value);
        header_ += sizeof value;
    }

    const RowStyle& style_;
    DrawCell& cell_;
    std::byte* header_;
    uint32_t first_row_ = 0, end_ = 0;
    std::array<Draw, SlotCounts{}.size()> draws_{};
};

// Where a row lies in the target, in 4-byte words
uint32_t get_word(const TransientBuffer& buffer, uint64_t target, uint32_t offset) {
    return static_cast<uint32_t>((buffer.get_address(offset) - target) / 4);
}

// ---- single instances -------------------------------------------------------------------------------------------------------------------

struct SingleRows {
    RowBatch* batch;
    uint32_t kind, first_span;
    bool has_slot_table;
    const SolidList* solid;
    const FadedList* faded;

    void list_or_write() const {
        gpu::RowList* const list = batch->list.get();
        if (list == nullptr) return write();
        const uint32_t count = count_points();
        const uint32_t first_point = list->take_points(count);
        const bool has_points = first_point != gpu::kIndexMask;
        gpu::Run* const runs = has_points ? list->take_runs(count) : nullptr;
        if (runs == nullptr) return write();

        RunWriter writer;
        writer.open(runs, count);
        uint32_t next_point = first_point;
        visit([&](const InstancePoint& point, uint32_t alpha, uint32_t span, uint32_t row) {
            std::memcpy(list->get_point(next_point), &point, sizeof point);
            writer.add(next_point++, 1, alpha, span, row);
        });
        writer.close();
    }

    void write() const {
        const RowWriter writer(batch->kinds[kind]);
        visit([&](const InstancePoint& point, uint32_t alpha, uint32_t span_index, uint32_t row_index) {
            const gpu::Span& span = batch->spans[span_index];
            std::byte* const row = get_row(*batch, span, row_index);
            writer.write(point, row);
            if (span.has_alpha != 0) writer.set_alpha(row, alpha);
        });
    }

private:
    uint32_t count_points() const {
        uint32_t count = 0;
        for (const SolidList* list = solid; list != nullptr; list = list->next) count += static_cast<uint32_t>(list->count);
        for (const FadedList* list = faded; list != nullptr; list = list->next) count += static_cast<uint32_t>(list->count);
        return count;
    }

    template <typename Visit>
    void visit(Visit visit_row) const {
        SlotCounts solid_rows = {}, faded_rows = {};
        for (const SolidList* list = solid; list != nullptr; list = list->next) {
            for (int32_t i = 0; i < list->count; ++i) {
                const uint32_t slot = has_slot_table ? list->points[i]->get_size_index() : 0;
                visit_row(*list->points[i], 0, first_span + slot * 2, solid_rows[slot]++);
            }
        }
        for (const FadedList* list = faded; list != nullptr; list = list->next) {
            for (int32_t i = 0; i < list->count; ++i) {
                const uint32_t slot = has_slot_table ? list->points[i]->get_size_index() : 0;
                visit_row(*list->points[i], list->alphas[i], first_span + slot * 2 + 1, faded_rows[slot]++);
            }
        }
    }
};

SlotCounts read_counts(const uint16_t* counts) {
    SlotCounts slots;
    std::copy_n(counts, slots.size(), slots.begin());
    return slots;
}

SingleRows make_single_rows(RowBatch& batch, const RowStyle& style, const gpu::Kind& kind, DrawCell& cell, const SolidList* solid, const FadedList* faded,
                            TransientBuffer& buffer) {
    const SlotCounts solid_counts = read_counts(cell.solid_counts), faded_counts = read_counts(cell.faded_counts);
    const uint32_t faded_count = sum(faded_counts);
    const CellLayout layout(style, cell, buffer, solid_counts, faded_counts);
    if (faded_count != 0) cell.flags |= 8;

    const uint32_t kind_index = add_kind(batch, kind);
    const uint32_t first_span = add_spans(batch, get_span_count(style.has_slot_table));
    const uint32_t step = style.get_row_size() / 4;
    const auto set_spans = [&](uint32_t slot, uint32_t solid_row, uint32_t faded_row) {
        batch.spans[first_span + slot * 2] = {get_word(buffer, batch.target, solid_row), step, kind_index, 0, 1};
        batch.spans[first_span + slot * 2 + 1] = {get_word(buffer, batch.target, faded_row), step, kind_index, 1, 1};
    };
    const bool is_in_one_piece = !style.has_slot_table;
    if (is_in_one_piece) {
        // @invariant billboards without a slot table: the game writes them one after another even when they have a draw for each slot
        const uint32_t solid_end = layout.get_first_row() + sum(solid_counts) * style.get_row_size();
        set_spans(0, layout.get_first_row(), style.is_billboard ? solid_end : layout.get_faded_row(0));
    } else {
        for (uint32_t slot = 0; slot < solid_counts.size(); ++slot) {
            if (layout.has_draw(slot)) set_spans(slot, layout.get_solid_row(slot), layout.get_faded_row(slot));
        }
    }
    return {&batch, kind_index, first_span, style.has_slot_table, solid, faded};
}

}  // namespace

// ---- runs -----------------------------------------------------------------------------------------------------------------------------------

void RunWriter::open(gpu::RowList* list) {
    list_ = list;
    next_ = end_ = nullptr;
    count_ = 0;
    left_runs_.clear();
}

void RunWriter::open(Run* runs, uint32_t count) {
    open(nullptr);
    next_ = runs;
    end_ = runs + count;
}

void RunWriter::add(uint32_t first_instance, uint32_t count, uint32_t alpha, uint32_t span, uint32_t first_row) {
    const bool follows = first_instance == first_instance_ + count_ && first_row == first_row_ + count_;
    const bool is_same = span == span_ && alpha == alpha_;
    const bool has_room = count_ + count <= gpu::kRunLength;
    if (count_ != 0 && follows && is_same && has_room) {
        count_ += count;
        return;
    }
    if (count_ != 0) store_pending();
    first_instance_ = first_instance;
    count_ = count;
    alpha_ = alpha;
    span_ = span;
    first_row_ = first_row;
}

void RunWriter::store_pending() {
    constexpr uint32_t kTakenRuns = 512;
    const gpu::Run run = gpu::make_run(first_instance_, count_, alpha_, span_, first_row_);
    if (next_ == end_ && list_ != nullptr) {
        next_ = list_->take_runs(kTakenRuns);
        end_ = next_ != nullptr ? next_ + kTakenRuns : nullptr;
        if (next_ == nullptr) list_ = nullptr;
    }
    if (next_ == end_) left_runs_.push_back(run);
    else *next_++ = run;
}

void RunWriter::close() {
    if (count_ != 0) store_pending();
    count_ = 0;
    std::fill(next_, end_, gpu::kNoRun);
    next_ = end_ = nullptr;
}

// ---- plants in blocks ----------------------------------------------------------------------------------------------------------------------

bool is_known(const InstanceBlock& block) { return (block.flags & kStoreMask) == get_map_rows().store; }
bool has_old_blocks() { return get_map_rows().has_old_blocks; }

RowStyle get_row_style(const InstanceManager& manager, uint32_t cell_index, bool has_blocks) {
    const uint16_t flags = manager.cells[cell_index].flags;
    const float size = static_cast<float>(manager.types[cell_index].size_percent) * 0.01f;
    return {(flags & 1) == 0, (flags & 4) != 0, has_blocks, size};
}

void set_grass_density(uint32_t density, float grass_distance) {
    const float nearest_end = std::min(25.0f * grass_distance, 30.0f);
    const float farthest_end = std::min(50.0f * grass_distance, 100.0f);
    g_grass_copies.density = density;
    for (uint32_t copy = 1; copy < density; ++copy) {
        const float left = static_cast<float>(density - copy) / static_cast<float>(density - 1);
        g_grass_copies.ends[copy] = nearest_end + (farthest_end - nearest_end) * left * std::sqrt(left);
    }
}

void BlockRows::open(const InstanceManager& manager, const BlockGroup& group, const View& view) {
    const uint32_t cell_index = group.cell;
    const RowStyle style = get_row_style(manager, cell_index, true);
    gpu::Kind kind = make_kind(style, view.position);
    kind.first_address = static_cast<uint32_t>(get_map_rows().first_plant);
    const bool bends = style.has_slot_table && !style.is_billboard;
    if (bends) read_pushers(manager.pool, kind);

    const bool has_matrices = !style.is_billboard;   // billboards have no size of their own to shrink
    const bool has_copies = group.is_grass() && has_matrices && g_grass_copies.density > 1;
    if (has_copies) add_copies(kind, group, view.position);
    set_density(has_copies ? g_grass_copies.density : 1);

    has_draw_per_slot_ = style.has_draw_per_slot();
    is_billboard_ = style.is_billboard;
    const uint32_t span_count = get_span_count(has_draw_per_slot_) * step_count_;
    batch_ = &get_batch(span_count);
    kind_ = add_kind(*batch_, kind);
    first_span_ = add_spans(*batch_, span_count);

    const uint64_t engine = get_engine();
    const bool fades_near = is_billboard_ || (load<uint8_t>(engine + 0x1cd44) & 1) != 0;
    const float type_radius = manager.types[manager.cells[cell_index].type].radius;
    near_distance_ = fades_near ? fp_fma32(type_radius, 2.5f, load<float>(engine + 0x1cd48)) : 0.0f;
    fade_step_ = load<float>(engine + 0x4ab4) * 0.1f;
    view_position_ = view.position;
    skips_fades_ = view.skips_fades != 0;
    all_ = {};
    solid_ = faded_ = {};
    runs_.open(batch_->list.get());
    new_blocks_.clear();
}

void BlockRows::learn(InstanceBlock& block) {
    float reach_squared = 0.0f;
    bool is_full = true;
    for (const Plant& plant : std::span(get_plants(block), block.count)) {
        const Vec3 position = plant.point.position;
        const Vec3 offset = {position.x - block.center.x, position.y - block.center.y, position.z - block.center.z};
        reach_squared = std::max(reach_squared, dot(offset, offset));
        is_full &= plant.fade >= 1.0f;
    }
    constexpr float kRoundingMargin = 0.05f;
    block.reach = std::sqrt(reach_squared) + kRoundingMargin;
    const uint32_t flags = block.flags & ~(kStoreMask | kIsFull);
    block.flags = static_cast<uint16_t>(flags | get_map_rows().store | (is_full ? kIsFull : 0));
    new_blocks_.push_back(&block);
}

void BlockRows::set_density(uint32_t density) {
    step_count_ = std::min(density, kStepCapacity);
    copies_[0] = density;
    const uint32_t last_step = step_count_ - 1;
    for (uint32_t step = 1; step <= last_step; ++step) copies_[step] = 1 + (density - 1) * (last_step - step) / last_step;
}

uint32_t BlockRows::get_first_span(uint32_t step, uint32_t draw_slot) const {
    return first_span_ + step * get_span_count(has_draw_per_slot_) + draw_slot * 2;
}

// The last step whose missing copies have all shrunk to nothing, even at the plant of the block nearest to the camera
uint32_t BlockRows::find_step(const InstanceBlock& block) const {
    if (step_count_ == 1) return 0;
    const Vec3 offset = {block.center.x - view_position_.x, block.center.y - view_position_.y, block.center.z - view_position_.z};
    const float nearest = std::sqrt(dot(offset, offset)) - block.reach;
    const float (&copy_ends)[gpu::kCopyCapacity] = batch_->kinds[kind_].copy_ends;
    uint32_t step = 0;
    while (step + 1 < step_count_ && copy_ends[copies_[step + 1]] <= nearest) ++step;
    return step;
}

void BlockRows::add(InstanceBlock& block) {
    if (!is_known(block)) learn(block);
    step_ = find_step(block);
    const bool is_full = (block.flags & kIsFull) != 0;
    const bool is_settled = is_full && is_out_of_fades(block);
    const bool is_faded = block.fade < 1.0f;
    const uint32_t first_plant = get_plant_index(block);
    visit_slots(block, [&](uint32_t first, uint32_t count, uint32_t slot) {
        all_[slot] += count;
        if (is_settled) add_rows(first_plant + first, count, slot, is_faded, 255.0f * block.fade);
    });
    if (!is_settled) move_fades(block);
}

// No plant of the block is near enough or far enough to fade
bool BlockRows::is_out_of_fades(const InstanceBlock& block) const {
    const Vec3 offset = {block.center.x - view_position_.x, block.center.y - view_position_.y, block.center.z - view_position_.z};
    const float distance_squared = dot(offset, offset);
    const float near_end = std::fabs(near_distance_) + block.reach;
    const float far_start = block.radius - block.reach;
    const bool is_beyond_near = distance_squared > near_end * near_end;
    const bool is_before_far = far_start > 0.0f && distance_squared < far_start * far_start;
    return is_beyond_near && is_before_far;
}

void BlockRows::move_fades(InstanceBlock& block) {
    Plant* plants = get_plants(block);
    const uint32_t first_plant = get_plant_index(block);
    const float near_squared = near_distance_ * near_distance_;
    const float radius_squared = block.radius * block.radius;
    bool is_full = true;
    for (uint32_t i = 0; i < block.count; ++i) {
        Plant& plant = plants[i];
        const Vec3 position = plant.point.position;
        const Vec3 offset = {position.x - view_position_.x, position.y - view_position_.y, position.z - view_position_.z};
        const float distance_squared = dot(offset, offset);
        const bool is_shown = near_squared < distance_squared && distance_squared < radius_squared;
        if (skips_fades_) plant.fade = is_shown ? 1.0f : 0.0f;
        else plant.fade = is_shown ? std::min(fade_step_ + plant.fade, 1.0f) : std::max(plant.fade - fade_step_, 0.0f);

        is_full &= plant.fade >= 1.0f;
        if (plant.fade == 0.0f) continue;
        const bool is_solid = block.fade >= 1.0f && plant.fade >= 1.0f;
        const float alpha = is_billboard_ ? plant.fade * block.fade * 255.0f : plant.fade * 255.0f * block.fade;
        add_rows(first_plant + i, 1, get_slot(static_cast<uint32_t>(to_guest(&plant))), !is_solid, alpha);
    }
    const uint32_t flags = block.flags & ~kIsFull;
    block.flags = static_cast<uint16_t>(flags | (is_full ? kIsFull : 0));
}

void BlockRows::add_rows(uint32_t first_instance, uint32_t count, uint32_t slot, bool is_faded, float alpha) {
    const uint32_t draw_slot = has_draw_per_slot_ ? slot : 0;
    uint32_t& plant_count = is_faded ? faded_[step_][draw_slot] : solid_[step_][draw_slot];
    const uint8_t alpha_byte = is_faded ? static_cast<uint8_t>(static_cast<int32_t>(alpha)) : 0;
    runs_.add(first_instance, count, alpha_byte, get_first_span(step_, draw_slot) + (is_faded ? 1 : 0), plant_count);
    plant_count += count;
}

void BlockRows::upload_new_blocks() {
    if (batch_->list == nullptr) return;
    for (const InstanceBlock* block : new_blocks_) {
        if (block->count != 0) batch_->list->upload(get_plant_index(*block), block->instances, block->count);
    }
}

BlockRows::RowCounts BlockRows::count_rows(std::span<BlockRows* const> parts, uint32_t copy_limit) {
    RowCounts counts;
    for (const BlockRows* part : parts) {
        for (uint32_t slot = 0; slot < part->all_.size(); ++slot) counts.all[slot] += part->all_[slot];
        for (uint32_t step = 0; step < part->step_count_; ++step) {
            const uint32_t copies = std::min(part->copies_[step], copy_limit);
            for (uint32_t slot = 0; slot < part->all_.size(); ++slot) {
                const uint32_t solid = part->solid_[step][slot], faded = part->faded_[step][slot];
                counts.solid[slot] += solid * copies;
                counts.faded[slot] += faded * copies;
                counts.all[slot] += (solid + faded) * (copies - 1);
            }
        }
    }
    return counts;
}

// The game counts the rows of a draw in 16 bits and never checks the end of its buffer.
bool BlockRows::RowCounts::fits(const RowStyle& style, const TransientBuffer& buffer) const {
    constexpr uint32_t kHeadersAndGaps = 4096;
    constexpr uint32_t kLaterPlants = 8u << 20;   // for the cells still to come: at the longest distances a picture has 6.5 MB of plants
    const auto fits_draw = [](uint32_t count) { return count <= 0xffffu; };
    const bool fits_draws = std::all_of(solid.begin(), solid.end(), fits_draw) && std::all_of(faded.begin(), faded.end(), fits_draw);
    const uint32_t end = buffer.used + kHeadersAndGaps + sum(all) * style.get_row_size();
    return fits_draws && end + kLaterPlants <= buffer.half_size;
}

void BlockRows::place(const RowStyle& style, DrawCell& cell, TransientBuffer& buffer, std::span<BlockRows* const> parts) {
    uint32_t copy_limit = 1;
    for (const BlockRows* part : parts) copy_limit = std::max(copy_limit, part->copies_[0]);
    RowCounts counts = count_rows(parts, copy_limit);
    while (copy_limit > 1 && !counts.fits(style, buffer)) counts = count_rows(parts, --copy_limit);

    CellLayout layout(style, cell, buffer, {}, counts.all);
    const uint32_t row_words = style.get_row_size() / 4;
    const uint32_t faded_words = style.is_billboard ? -row_words : row_words;
    const uint64_t target = get_map_rows().target;
    for (uint32_t slot = 0; slot < counts.all.size(); ++slot) {
        if (!layout.has_draw(slot)) continue;
        layout.settle(slot, counts.solid[slot], counts.faded[slot]);
        uint32_t next_solid = get_word(buffer, target, layout.get_solid_row(slot));
        uint32_t next_faded = get_word(buffer, target, layout.get_faded_row(slot));
        for (const BlockRows* part : parts) {
            for (uint32_t step = 0; step < part->step_count_; ++step) {
                const uint32_t copies = std::min(part->copies_[step], copy_limit);
                gpu::Span* spans = &part->batch_->spans[part->get_first_span(step, slot)];
                spans[0] = {next_solid, row_words, part->kind_, 0, copies};
                spans[1] = {next_faded, faded_words, part->kind_, 1, copies};
                next_solid += part->solid_[step][slot] * copies * row_words;
                next_faded += part->faded_[step][slot] * copies * faded_words;
            }
        }
    }
    if (sum(counts.faded) != 0) cell.flags |= 8;
    for (const BlockRows* part : parts) {
        if (!part->runs_.get_left_runs().empty()) postpone([part] { part->write_left_runs(); });
    }
}

void BlockRows::write_left_runs() const {
    const RowWriter writer(batch_->kinds[kind_]);
    for (const gpu::Run run : runs_.get_left_runs()) {
        const gpu::Span& span = batch_->spans[run.rows >> gpu::kIndexBits];
        const Plant* plants = guest<const Plant>(get_map_rows().first_plant) + (run.instances & gpu::kIndexMask);
        const uint32_t count = ((run.instances >> gpu::kIndexBits) & (gpu::kRunLength - 1)) + 1;
        for (uint32_t i = 0; i < count * span.copies; ++i) {
            std::byte* const row = get_row(*batch_, span, (run.rows & gpu::kIndexMask) * span.copies + i);
            const Plant& plant = plants[i / span.copies];
            const uint32_t copy = i % span.copies;
            if (copy == 0) writer.write(plant, row);
            else writer.write_copy(plant, copy, row);
            if (span.has_alpha != 0) writer.set_alpha(row, run.instances >> 24);
        }
    }
}

// ---- a map -----------------------------------------------------------------------------------------------------------------------------------

static uint64_t open_block_memory(uint64_t pool) {
    InstanceBlock& first_block = *guest<InstanceBlock>(load<uint64_t>(pool + 0x138));
    get_map_rows().has_old_blocks = (first_block.flags & kIsOldMemory) != 0;
    first_block.flags |= kIsOldMemory;
    return to_guest(&first_block) + kPlantOffset;
}

void open_map_rows(Ctx* c, TransientBuffer& buffer, uint64_t pool) {
    static const bool is_wanted = nxrt::config_get_bool("xc3", "gpu_instance_rows", true);
    get_turn_table(c);
    MapRows& rows = get_map_rows();
    const uint64_t first_plant = pool != 0 ? open_block_memory(pool) : 0;   // some scenes have no plants in blocks
    const uint32_t instance_buffer = is_wanted ? gpu::get_instance_buffer(buffer.memory, buffer.size) : 0;
    const bool is_same_store = instance_buffer == rows.instance_buffer && first_plant == rows.first_plant && rows.store != 0;
    if (!is_same_store) rows.store = static_cast<uint16_t>((rows.store / kStoreUnit % kLastStore + 1) * kStoreUnit);
    rows.instance_buffer = instance_buffer;
    rows.first_plant = first_plant;
    rows.is_on_gpu = instance_buffer != 0;
    if (rows.is_on_gpu) separate_rows(buffer);
    rows.target = buffer.get_address(rows.is_on_gpu ? buffer.used : 0);
}

// @invariant rows of the GPU share no page with what the game writes later: that page would be copied over them
void close_map_rows(TransientBuffer& buffer) {
    MapRows& rows = get_map_rows();
    if (!rows.is_on_gpu) return;
    separate_rows(buffer);
    for (const std::unique_ptr<RowBatch>& batch : rows.batches) {
        if (batch->list) batch->list->set_target(rows.target, buffer.get_address(buffer.used) - rows.target);
    }
}

void hand_over_rows() {
    MapRows& rows = get_map_rows();
    for (const std::unique_ptr<RowBatch>& batch : rows.batches) {
        if (!batch->list) continue;
        batch->list->set_turns(get_turn_table().turns);
        batch->list->set_kinds(batch->kinds);
        batch->list->set_spans(batch->spans);
        gpu::write_before_commands(std::move(batch->list));
    }
    rows.batches.clear();
}

void place_single_rows(const InstanceManager& manager, uint32_t cell_index, const View& view, TransientBuffer& buffer) {
    DrawCell& cell = manager.cells[cell_index];
    const RowStyle style = get_row_style(manager, cell_index, false);
    gpu::Kind kind = make_kind(style, view.position);
    if (style.has_slot_table) read_pushers(manager.pool, kind);
    RowBatch& batch = get_batch(get_span_count(style.has_slot_table));
    const SingleRows rows = make_single_rows(batch, style, kind, cell, manager.solid[cell_index], manager.faded[cell_index], buffer);
    postpone([rows] { rows.list_or_write(); });
}

void write_single_rows(Ctx* c, DrawCell& cell, const SolidList* solid, const FadedList* faded, float size, Vec3 camera, TransientBuffer& buffer) {
    get_turn_table(c);
    const RowStyle style = {false, false, false, size};
    RowBatch batch;
    batch.target = buffer.get_address(0);
    make_single_rows(batch, style, make_kind(style, camera), cell, solid, faded, buffer).write();
}

}  // namespace xc3
