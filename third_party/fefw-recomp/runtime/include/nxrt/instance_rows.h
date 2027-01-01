// SPDX-License-Identifier: GPL-3.0-or-later
// Instance rows written by the GPU. A game module keeps its instances in a buffer on the GPU and lists, for each picture, which of them are
// drawn and where their rows belong. One compute dispatch in front of the picture's commands writes all rows into the GPU's copy of the
// game's buffer, so the CPU never writes, finds or copies them. Needs [nvn] mirror_capture.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace nxrt::gfx {
struct Buffer;
}

namespace nxrt::nvn::instance_rows {

// Stays on the GPU until it is uploaded again
struct Instance {
    float position[3];
    uint32_t color;
    float normal[3];
    uint32_t unused;
};
static_assert(sizeof(Instance) == 32);

// An instance that comes with the list
struct Point {
    float position[3];
    uint32_t color;
};
static_assert(sizeof(Point) == 16);

enum KindFlag : uint32_t {
    kBillboard = 1,         // 20-byte rows: position, color and normal. Otherwise 28-byte rows: a turned and scaled matrix of half floats
    kHasNormal = 2,
    kPoseFromAddress = 4,   // the turn and the size come from the instance's address, not from the last byte of its color
    kIsListed = 8,          // its instances are points of the list
};

constexpr uint32_t kCopyCapacity = 12;

// What the instances of one cell share
struct Kind {
    float origin[3];
    uint32_t flags;
    uint32_t first_address;   // the address of instance 0 if the instances were in one piece, its low 32 bits
    uint32_t pusher_count;
    uint32_t unused;
    float copy_share;         // what each copy takes of the circle around its instance
    float sizes[16];
    float pushers[6][4];      // what pushes the instances down
    // Copies of matrix rows (Span::copies): copy 0 is the instance, the others stand around it on the slope its normal shows
    float viewer[3];
    float copy_reach;                 // the radius of that circle
    float copy_ends[kCopyCapacity];   // the distance from the viewer at which a copy has shrunk to nothing, falling
};
static_assert(sizeof(Kind) == 256);

// Rows at equal distances, in 4-byte words from the target's start
struct Span {
    uint32_t start;
    uint32_t step;        // wraps around: a span can go down
    uint32_t kind;
    uint32_t has_alpha;   // 1: the alpha of the run replaces the last byte of the color
    uint32_t copies;      // the rows of each instance, one after another
};
static_assert(sizeof(Span) == 20);

// Up to eight instances that follow one another, as do their rows in a span
struct Run {
    uint32_t instances;   // bits 0 to 20: the first, 21 to 23: how many more, the last byte: the alpha
    uint32_t rows;        // bits 0 to 20: the place of the first among the instances of the span, from 21 on: the span
};
constexpr uint32_t kIndexBits = 21, kIndexMask = (1u << kIndexBits) - 1;
constexpr uint32_t kRunLength = 8;
constexpr Run kNoRun = {0, ~0u};

constexpr Run make_run(uint32_t first_instance, uint32_t count, uint32_t alpha, uint32_t span, uint32_t first_row) {
    return {first_instance | (count - 1) << kIndexBits | alpha << 24, first_row | span << kIndexBits};
}

// The rows of one picture, in memory the GPU reads. Any thread may fill what it took.
class RowList {
public:
    static constexpr uint32_t kKindCapacity = 256, kSpanCapacity = 2047, kRunCapacity = 1u << 18, kPointCapacity = 1u << 16;

    explicit RowList(std::unique_ptr<gfx::Buffer> buffer);
    ~RowList();
    RowList(const RowList&) = delete;
    RowList& operator=(const RowList&) = delete;

    void set_turns(const float (&turns)[256][4]);   // cos, sin, 1, -sin
    void set_kinds(const std::vector<Kind>& kinds);
    void set_spans(const std::vector<Span>& spans);
    void set_target(uint64_t address, uint64_t size);

    // All of it has to be written, kNoRun included. Null: the list is full.
    Run* take_runs(uint32_t count);
    // The index of the first one. kIndexMask: the list is full.
    uint32_t take_points(uint32_t count);
    Point* get_point(uint32_t index);

    // Changes instances on the GPU before the rows are written
    void upload(uint32_t first_instance, const void* instances, uint32_t count);

private:
    friend struct Recorder;
    struct Upload {
        uint32_t first_instance;
        uint32_t count;
    };

    std::unique_ptr<gfx::Buffer> buffer_;
    std::byte* memory_;
    std::vector<Upload> uploads_;
    std::vector<Instance> uploaded_instances_;
    uint64_t target_address_ = 0, target_size_ = 0;
    std::atomic<uint32_t> run_count_{0}, point_count_{0};
    bool is_recorded_ = false;
};

// The game's recording thread. Zero until the GPU can write rows into [address, address + size): the CPU writes those of this picture.
// Any other value names the instances on the GPU. When it changes, nothing of what was uploaded before is there any more.
uint32_t get_instance_buffer(uint64_t address, uint64_t size);

std::unique_ptr<RowList> make_list();                       // null: out of memory
void write_before_commands(std::unique_ptr<RowList> list);   // in front of what the game records from now on

}  // namespace nxrt::nvn::instance_rows
