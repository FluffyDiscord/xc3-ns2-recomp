// SPDX-License-Identifier: GPL-3.0-or-later
// The rows of the grass, plants and small objects of a map (game version 3.0.0), in place of the game's six writers:
//   single instances     main+0x1027b40, main+0x1027480 (a draw for each size, bent by characters), main+0x1028100 (billboards)
//   plants in blocks     main+0x102a260, main+0x1029620 (a draw for each size, bent by characters), main+0x102ac00 (billboards)
// The drawing thread gives every cell its place in the game's buffer. The workers list what belongs there as runs of instances, and the GPU
// writes the rows from them (nxrt/instance_rows.h). Until it can, or when a list is full, the workers write the same rows.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "nxrt/abi.h"
#include "nxrt/instance_rows.h"
#include "xc3_scene.h"

namespace xc3 {

// Filled anew each picture, in two halves that take turns
struct TransientBuffer {
    uint32_t size;
    uint32_t half_size;
    uint32_t used;
    uint32_t unused0;
    uint32_t base;
    uint32_t unused1;
    uint64_t memory;

    uint64_t get_address(uint32_t offset) const { return memory + static_cast<uint32_t>(base + offset); }
};
static_assert(offsetof(TransientBuffer, memory) == 24);

// What the six writers tell apart
struct RowStyle {
    bool is_billboard;
    bool has_slot_table;   // names the slot of each draw in front of the rows; only such cells bend
    bool has_blocks;
    float size;

    uint32_t get_row_size() const { return is_billboard ? 20 : 28; }
    bool has_draw_per_slot() const { return has_slot_table || (is_billboard && size != 0.0f); }
};

// Kinds and spans the runs of several cells refer to
struct RowBatch {
    std::unique_ptr<nxrt::nvn::instance_rows::RowList> list;   // null: the workers write the rows
    std::vector<nxrt::nvn::instance_rows::Kind> kinds;
    std::vector<nxrt::nvn::instance_rows::Span> spans;
    uint64_t target = 0;
};

// Collects runs in the GPU's list, or in its own once that one is full
class RunWriter {
public:
    using Run = nxrt::nvn::instance_rows::Run;

    void open(nxrt::nvn::instance_rows::RowList* list);
    void open(Run* runs, uint32_t count);
    void add(uint32_t first_instance, uint32_t count, uint32_t alpha, uint32_t span, uint32_t first_row);
    void close();

    const std::vector<Run>& get_left_runs() const { return left_runs_; }

private:
    void store_pending();

    nxrt::nvn::instance_rows::RowList* list_ = nullptr;
    Run* next_ = nullptr;
    Run* end_ = nullptr;
    uint32_t first_instance_ = 0, count_ = 0, alpha_ = 0, span_ = 0, first_row_ = 0;
    std::vector<Run> left_runs_;
};

using SlotCounts = std::array<uint32_t, 16>;

// The visible blocks of a part of a cell
class BlockRows {
public:
    void open(const scene::InstanceManager& manager, const scene::BlockGroup& group, const scene::View& view);

    // Workers: moves the fades of the plants on and lists the visible ones
    void add(scene::InstanceBlock& block);
    // Notes what does not change as long as the block lives
    void learn(scene::InstanceBlock& block);
    void close() { runs_.close(); }

    // Drawing thread, once the part is done
    const SlotCounts& get_slot_counts() const { return all_; }
    void upload_new_blocks();
    static void place(const RowStyle& style, scene::DrawCell& cell, TransientBuffer& buffer, std::span<BlockRows* const> parts);

private:
    // The farther a block, the fewer rows for each of its plants. Each step has its own number of them and its own spans.
    static constexpr uint32_t kStepCapacity = 5;

    // What the plants of a cell take in its draws
    struct RowCounts {
        SlotCounts all{}, solid{}, faded{};

        bool fits(const RowStyle& style, const TransientBuffer& buffer) const;
    };

    static RowCounts count_rows(std::span<BlockRows* const> parts, uint32_t copy_limit);
    void set_density(uint32_t density);
    uint32_t get_first_span(uint32_t step, uint32_t draw_slot) const;
    uint32_t find_step(const scene::InstanceBlock& block) const;
    bool is_out_of_fades(const scene::InstanceBlock& block) const;
    void move_fades(scene::InstanceBlock& block);
    void add_rows(uint32_t first_instance, uint32_t count, uint32_t slot, bool is_faded, float alpha);
    void write_left_runs() const;

    RowBatch* batch_ = nullptr;
    uint32_t kind_ = 0, first_span_ = 0;
    uint32_t step_count_ = 1, step_ = 0;
    std::array<uint32_t, kStepCapacity> copies_{};   // in each step, the plant included: falling to 1
    bool has_draw_per_slot_ = false, is_billboard_ = false, skips_fades_ = false;
    scene::Vec3 view_position_{};
    float near_distance_ = 0.0f, fade_step_ = 0.0f;
    SlotCounts all_{};
    std::array<SlotCounts, kStepCapacity> solid_{}, faded_{};   // plants, without their copies
    RunWriter runs_;
    std::vector<scene::InstanceBlock*> new_blocks_;
};

// True as long as the block is the one that was learned: the game rewrites its flags when it makes another one of its memory
bool is_known(const scene::InstanceBlock& block);
// False: a pointer to a block of the last map may point to anything
bool has_old_blocks();

RowStyle get_row_style(const scene::InstanceManager& manager, uint32_t cell_index, bool has_blocks);

// Drawing thread, around all rows of a map
void open_map_rows(Ctx* c, TransientBuffer& buffer, uint64_t pool);
void close_map_rows(TransientBuffer& buffer);
// Once the workers are done: the GPU writes the rows before all that is recorded from now on
void hand_over_rows();
// The single instances of a cell get their places, and a worker lists them
void place_single_rows(const scene::InstanceManager& manager, uint32_t cell_index, const scene::View& view, TransientBuffer& buffer);

// main+0x1027b40 for the callers outside the parallel grass walk: writes the rows at once
void write_single_rows(Ctx* c, scene::DrawCell& cell, const scene::SolidList* solid, const scene::FadedList* faded, float size, scene::Vec3 camera,
                       TransientBuffer& buffer);

}  // namespace xc3
