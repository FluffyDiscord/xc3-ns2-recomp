// SPDX-License-Identifier: GPL-3.0-or-later
// main+0x1056fc0 walks the grass zones of a map one by one: stream the zone, test its instances and blocks, write their rows. Here the
// drawing thread streams every zone first, worker threads run the tests, and the drawing thread then appends what they found zone by zone.
// The rows are listed for the GPU (xc3_instance_rows.h): those of blocks during the tests, the others until the recording starts. Meanwhile
// workers write the light grid (main+0x10f0a80) and sway the plants (main+0x1061160).
// @invariant workers write only those, with the fades and flags of blocks and the fades of their plants. All other lists, counters, fades and
// allocators change on the drawing thread, in the game's order.
// Structs mirror guest memory (guest pointers are host pointers). Only the fields used here have names.
#include "xc3_parallel_scene.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <deque>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "nxrt/abi.h"
#include "nxrt/diag.h"
#include "nxrt/hooks.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "xc3_instance_rows.h"
#include "xc3_scene.h"

namespace xc3 {
namespace {

using namespace scene;

// ---- guest memory -------------------------------------------------------------------------------------------------------------------

struct TileNode {
    Vec3 center;
    float radius;
    uint32_t instances_offset;
    uint32_t children_offset;
    uint16_t instance_count;
    uint16_t child_count;
    uint16_t type;
    uint16_t unused0;
};
static_assert(sizeof(TileNode) == 32);

struct InstanceTile {
    InstancePoint* points;
    TileNode* nodes;
    uint64_t indices;
    int32_t root_count;
};

struct InstanceSelection {
    InstanceType* types;
    InstanceManager* manager;
    InstanceTile* tile;
};

struct CellInfo {
    std::byte unused0[6];
    uint16_t kind;
    std::byte unused1[16];
};
static_assert(sizeof(CellInfo) == 24);

struct GrassZone {
    uint64_t unused0;
    GrassZone* next;
    std::byte unused1[16];
    uint64_t pool;
    std::byte unused2[16];
    CellInfo* cell_infos;
    std::byte unused3[8];
    uint64_t draw_flags;
    uint16_t unused4;
    uint16_t drawn_cells;
    uint16_t unused5;
    int16_t cell_count;
    int16_t tile_count;
    int16_t unload_level;
    std::byte unused6[8];
    uint32_t statistics[4];
    uint32_t unused7;
    uint64_t resource;
    std::byte unused8[80];
    InstanceManager* manager;
    BlockSet* block_set;
    InstanceSelection* selection;
    uint64_t unused9;
    InstanceTile** tiles;
};
static_assert(offsetof(GrassZone, pool) == 0x20);
static_assert(offsetof(GrassZone, cell_infos) == 0x38);
static_assert(offsetof(GrassZone, draw_flags) == 0x48);
static_assert(offsetof(GrassZone, drawn_cells) == 0x52);
static_assert(offsetof(GrassZone, cell_count) == 0x56);
static_assert(offsetof(GrassZone, statistics) == 0x64);
static_assert(offsetof(GrassZone, resource) == 0x78);
static_assert(offsetof(GrassZone, manager) == 0xd0);
static_assert(offsetof(GrassZone, tiles) == 0xf0);

struct GrassMap {
    std::byte unused0[0x28];
    uint64_t engine;
    uint64_t resource;
    std::byte unused1[0xa80];
    uint64_t draw_flags;
    std::byte unused2[0x378];
    GrassZone* first_zone;
    std::byte unused3[0x92c];
    uint32_t statistics[4];
    std::byte unused4[0x10];
    uint32_t features;
};
static_assert(offsetof(GrassMap, draw_flags) == 0xab8);
static_assert(offsetof(GrassMap, first_zone) == 0xe38);
static_assert(offsetof(GrassMap, statistics) == 0x176c);
static_assert(offsetof(GrassMap, features) == 0x178c);

// ---- tests, run by the workers ------------------------------------------------------------------------------------------------------

struct FrameValues {
    const View* view;
    float tile_distance_scale;
    float instance_distance_scale;
    float lod_offset;
    float fade_step;
};

enum class InstanceAction : uint8_t { kSolid, kFaded, kNearShown, kNearHidden, kNearReplaced };

struct FoundInstance {
    InstancePoint* point;
    float alpha;
    uint16_t type;
    uint8_t size_index;
    InstanceAction action;
};
static_assert(sizeof(FoundInstance) == 16);

// A group of blocks is a linked list
struct BlockList {
    const BlockSet* set;
    int32_t group;

    bool operator==(const BlockList&) const = default;
};

struct BlockListPart {
    InstanceBlock* first;
    uint32_t count;
};

struct alignas(64) SelectionTask {
    const InstanceType* types;
    const InstanceTile* tile;   // null: the task tests blocks
    const TileNode* root;
    uint32_t child;             // the branch of the root this task tests
    BlockList list;
    InstanceBlock* first_block;
    const InstanceBlock* end_block;   // where the next task starts, or null
    uint32_t cell;
    std::vector<FoundInstance> instances;
    std::vector<BlockListPart> parts;
    BlockRows rows;
    std::atomic<bool> is_done;
};

class TileScan {
public:
    TileScan(const FrameValues& frame, SelectionTask& task) : frame_(frame), view_(*frame.view), task_(task), tile_(*task.tile), test_(view_) {}

    void run() {
        const TileNode& root = *task_.root;
        const float far_distance = task_.types[root.type].far_distance * frame_.tile_distance_scale;
        if (!is_in_reach(root, far_distance)) return;
        if (root.instance_count != 0) return scan_instances(root);
        visit_child(root, task_.child, far_distance);
    }

private:
    bool is_in_reach(const TileNode& node, float far_distance) const {
        const Vec3 offset = {node.center.x - view_.position.x, node.center.y - view_.position.y, node.center.z - view_.position.z};
        const float reach = node.radius + far_distance;
        return reach * reach >= dot(offset, offset);
    }

    void visit_child(const TileNode& parent, uint32_t index, float far_distance) {
        const uint16_t* children = guest<const uint16_t>(tile_.indices + parent.children_offset);
        const TileNode& node = tile_.nodes[children[index]];
        if (is_outside(view_, node.center, node.radius)) return;
        if (!is_in_reach(node, far_distance)) return;
        if (node.instance_count != 0) return scan_instances(node);
        for (uint32_t i = 0; i < node.child_count; ++i) visit_child(node, i, far_distance);
    }

    void scan_instances(const TileNode& node) {
        const InstanceType& type = task_.types[node.type];
        const InstanceRange range(type.radius, type.far_distance * frame_.instance_distance_scale, frame_.lod_offset);
        const uint32_t* indices = guest<const uint32_t>(tile_.indices + node.instances_offset);
        test_.visit_visible(tile_.points, indices, node.instance_count, range,
                            [&](InstancePoint* point, float distance_sq) { add(point, node.type, range, distance_sq); });
    }

    void add(InstancePoint* point, uint16_t type, const InstanceRange& range, float distance_sq) {
        const InstanceAction action = choose_action(range, distance_sq);
        const float alpha = action == InstanceAction::kFaded ? range.get_far_alpha(distance_sq) : 0.0f;
        task_.instances.push_back({point, alpha, type, point->get_size_index(), action});
    }

    static InstanceAction choose_action(const InstanceRange& range, float distance_sq) {
        const bool is_near = range.near_end_sq > distance_sq;
        if (!is_near) return range.fade_start_sq < distance_sq ? InstanceAction::kFaded : InstanceAction::kSolid;
        const bool is_shown = range.near_shown_sq < distance_sq;
        if (is_shown) return InstanceAction::kNearShown;
        const bool is_replaced = range.near_replaced_sq >= distance_sq;
        return is_replaced ? InstanceAction::kNearReplaced : InstanceAction::kNearHidden;
    }

    const FrameValues& frame_;
    const View& view_;
    SelectionTask& task_;
    const InstanceTile& tile_;
    InstanceTest test_;
};

class BlockScan {
public:
    BlockScan(const FrameValues& frame, SelectionTask& task) : view_(*frame.view), task_(task) {
        fade_step_ = fp_mul32(frame.fade_step, 1.0f / 15.0f);
        skips_fades_ = view_.skips_fades != 0;
    }

    void run() {
        uint32_t index = 0;
        for (InstanceBlock* block = task_.first_block; block != task_.end_block; block = block->next, ++index) {
            const bool starts_part = index % kPartLength == 0;
            if (starts_part) start_part(*block);
            ++task_.parts.back().count;
            test(*block);
        }
        task_.rows.close();
    }

private:
    static constexpr uint32_t kPartLength = 2048;

    void start_part(InstanceBlock& block) {
        if (!is_known(block)) task_.rows.learn(block);
        task_.parts.push_back({&block, 0});
    }

    void test(InstanceBlock& block) {
        const bool is_hidden = (block.flags & 0x100) != 0;
        if (block.count == 0 || is_hidden) return;
        const bool is_fading = (block.flags & 0x80) != 0;
        if (is_fading) {
            const BlockFade fade = advance_fade({block.fade, block.flags}, fade_step_, skips_fades_);
            block.fade = fade.value;
            block.flags = fade.flags;
        }
        const bool is_visible = !is_outside(view_, block.center, get_block_radius(block.flags));
        if (is_visible) task_.rows.add(block);
    }

    const View& view_;
    SelectionTask& task_;
    float fade_step_;
    bool skips_fades_;
};

FrameValues g_frame;
std::deque<SelectionTask>& get_tasks() {
    static std::deque<SelectionTask>& tasks = *new std::deque<SelectionTask>;   // never destroyed: the workers outlive static storage
    return tasks;
}

void run_task(uint32_t index) {
    SelectionTask& task = get_tasks()[index];
    if (task.tile != nullptr) {
        TileScan(g_frame, task).run();
    } else {
        BlockScan(g_frame, task).run();
    }
    task.is_done.store(true, std::memory_order_release);
}

// ---- workers ------------------------------------------------------------------------------------------------------------------------

// A batch is one 64-bit ticket: its number, the next task and the task count. A task is claimed by moving the ticket on, so a worker that
// wakes late finds nothing to claim and never touches a finished batch.
class WorkerPool {
public:
    using RunTask = void (*)(uint32_t index);

    void open(RunTask run, uint32_t task_count) {
        finish();
        float_mode_ = _mm_getcsr();
        run_ = run;
        unfinished_.store(task_count, std::memory_order_relaxed);
        ++batch_;
        ticket_.store((batch_ << (2 * kIndexBits)) | (uint64_t{task_count} << kIndexBits), std::memory_order_release);
        if (task_count != 0) wake();
    }

    // One more task for the open batch.
    void add_task() {
        unfinished_.fetch_add(1, std::memory_order_relaxed);
        ticket_.fetch_add(uint64_t{1} << kIndexBits, std::memory_order_release);
        wake();
    }

    // False: no task is left, or only ones from `end_task` on.
    bool run_next(uint64_t end_task = kIndexMask) {
        uint64_t ticket = ticket_.load(std::memory_order_acquire);
        while ((ticket & kIndexMask) < std::min((ticket >> kIndexBits) & kIndexMask, end_task)) {
            if (!ticket_.compare_exchange_weak(ticket, ticket + 1, std::memory_order_acq_rel, std::memory_order_acquire)) continue;
            run_(static_cast<uint32_t>(ticket & kIndexMask));
            unfinished_.fetch_sub(1, std::memory_order_release);
            return true;
        }
        return false;
    }

    void finish() {
        while (unfinished_.load(std::memory_order_acquire) != 0) {
            if (!run_next()) _mm_pause();
        }
    }

private:
    static constexpr uint32_t kIndexBits = 20;
    static constexpr uint64_t kIndexMask = (uint64_t{1} << kIndexBits) - 1;

    void start() {
        has_threads_ = true;
        for (int i = 0; i < 4; ++i) std::thread([this] { work(); }).detach();
    }

    void wake() {
        if (!has_threads_) start();
        wake_count_.fetch_add(1);
        wake_count_.notify_all();
    }

    void work() {
        nxrt::log_set_thread_name("xc3-scene");
        nxrt::diag_register_thread("xc3-scene", nullptr);
        nxrt::kernel::leave_render_core();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);   // a worker that loses its processor holds up the picture
        for (;;) {
            const uint32_t seen_wake = wake_count_.load();
            _mm_setcsr(float_mode_);
            while (run_next()) {
            }
            wake_count_.wait(seen_wake);
        }
    }

    alignas(64) std::atomic<uint64_t> ticket_{0};
    alignas(64) std::atomic<uint32_t> wake_count_{0};
    std::atomic<uint32_t> float_mode_{_mm_getcsr()};
    alignas(64) std::atomic<uint32_t> unfinished_{0};
    RunTask run_ = nullptr;
    uint64_t batch_ = 0;
    bool has_threads_ = false;
};

WorkerPool& get_workers() {
    static WorkerPool& workers = *new WorkerPool;   // never destroyed, as the tasks
    return workers;
}

std::vector<std::function<void()>>& get_postponed_work() {
    static std::vector<std::function<void()>>& work = *new std::vector<std::function<void()>>;
    return work;
}

uint32_t g_selection_count = 0;

void run_batch_task(uint32_t index) {
    if (index < g_selection_count) return run_task(index);
    get_postponed_work()[index - g_selection_count]();
}

// All the workers do until the recording is one batch: first the tests of a map, then what is postponed meanwhile.
void open_batch(uint32_t selection_count) {
    get_workers().finish();
    get_postponed_work().clear();
    get_postponed_work().reserve(64);
    g_selection_count = selection_count;
    get_workers().open(run_batch_task, selection_count);
}

thread_local bool t_runs_postponed_function = false;

// A function of the game for a worker, with registers and a stack of its own.
std::function<void()> make_function_task(const Ctx& caller, uint32_t function_offset, uint32_t return_offset) {
    return [caller, function_offset, return_offset] {
        alignas(16) uint8_t stack[16 * 1024];
        Ctx context = caller;
        context.x[31] = to_guest(stack + sizeof stack);
        t_runs_postponed_function = true;
        call_guest(&context, g_main_base + function_offset, return_offset);
        t_runs_postponed_function = false;
    };
}

// ---- main+0x1061160: sways the plants and writes their matrices ---------------------------------------------------------------------------

struct PlantStart {
    bool is_early = false;
    float last_wind = 0.0f;
} g_plant_start;

float read_wind(uint64_t plants) { return load<float>(plants + 0xb174); }

// @invariant the plants clear this flag, so nobody sets it after they start.
void request_plants(uint64_t plants) {
    if (!g_plant_start.is_early) *guest<uint32_t>(plants + 0xb180) |= 2;
}

// The plants read the engine's current view. The game sets it back to the first one before it starts them.
bool draws_first_view_only() {
    const uint64_t views = get_engine() + 0x7f0;
    for (uint32_t i = 0; i < 8; ++i) {
        const uint32_t flags = load<uint32_t>(views + i * 0x58 + 0x50);
        const bool is_drawn = (flags & 0x11) == 1;
        const bool is_first = i == 0;
        if (is_drawn != is_first) return false;
    }
    return true;
}

// The plants need the wind of the last map and the request of its grass. A map with the wind of the last frame is taken for the last one, so
// its grass starts them. Otherwise they start where the game does it.
void start_plants_early(const Ctx& caller, uint64_t plants) {
    const bool has_last_wind = read_wind(plants) == g_plant_start.last_wind;
    if (g_plant_start.is_early || !has_last_wind) return;
    if (!draws_first_view_only()) return;
    request_plants(plants);
    Ctx context = caller;
    context.x[0] = plants;
    postpone(make_function_task(context, 0x1061160, 0xfee1ac));
    g_plant_start.is_early = true;
}

int postpone_plants(Ctx* c, uint64_t, void*) {
    if (t_runs_postponed_function) return 0;
    if (!g_plant_start.is_early) postpone(make_function_task(*c, 0x1061160, 0xfee1ac));
    g_plant_start = {false, read_wind(c->x[0])};
    return 1;
}

// ---- appending what the workers found, on the drawing thread ---------------------------------------------------------------------------

class InstanceAppender {
public:
    InstanceAppender(Ctx* c, const View& view, const InstanceType* types, InstanceManager* manager) : c_(c), view_(view), types_(types), manager_(manager) {}

    void append(const FoundInstance& found) {
        switch (found.action) {
            case InstanceAction::kSolid: return add_solid(found);
            case InstanceAction::kFaded: return add_faded(found, found.alpha);
            default: return append_near(found);
        }
    }

private:
    // Close instances fade one by one; the game keeps the fade of each in the manager's fader.
    void append_near(const FoundInstance& found) {
        const bool is_shown = found.action == InstanceAction::kNearShown;
        set_float_argument(c_, types_[found.type].radius);
        c_->x[0] = manager_->fader;
        c_->x[1] = to_guest(found.point);
        c_->x[2] = is_shown ? 1 : 0;
        if (view_.skips_fades != 0) {
            call_guest(c_, g_main_base + 0x10d1b20, is_shown ? 0x1026448 : 0x10264e8);
            if (is_shown) add_solid(found);
            return;
        }
        call_guest(c_, g_main_base + 0x10d1a40, is_shown ? 0x10264f0 : 0x1026560);
        const float alpha = c_->v[0].f[0];
        if (is_shown && alpha >= 1.0f) return add_solid(found);
        const bool is_gone = !is_shown && (found.action == InstanceAction::kNearReplaced || alpha == 0.0f);
        if (!is_gone) add_faded(found, alpha);
    }

    void add_solid(const FoundInstance& found) {
        DrawCell& cell = count_instance(found);
        ++cell.solid_counts[found.size_index];
        if (append_to_chunk(*cell.solid, found.point)) return;
        append_instance(c_, manager_, cell.solid->append, cell.solid, found.point, found.type, 0x10263b8);
    }

    // main+0x102b9e0 and main+0x102ba90: store the instance; the 64th one leaves the list to the function that starts the next chunk.
    static bool append_to_chunk(SolidList& list, InstancePoint* point) {
        const uint64_t append_offset = list.append.address - g_main_base;
        const bool is_plain = append_offset == 0x102b9e0;
        const bool is_plain_block = append_offset == 0x102ba90;
        if (!is_plain && !is_plain_block) return false;
        list.points[list.count] = point;
        ++list.count;
        const bool is_full = list.count > 63;
        if (is_full) list.append = {g_main_base + (is_plain ? 0x102ba10 : 0x102bac0), 0};
        return true;
    }

    void add_faded(const FoundInstance& found, float alpha) {
        DrawCell& cell = count_instance(found);
        ++cell.faded_counts[found.size_index];
        set_float_argument(c_, alpha);
        append_instance(c_, manager_, cell.faded->append, cell.faded, found.point, found.type, 0x10264d4);
    }

    DrawCell& count_instance(const FoundInstance& found) {
        DrawCell& cell = manager_->cells[found.type];
        ++cell.instance_count;
        return cell;
    }

    Ctx* c_;
    const View& view_;
    const InstanceType* types_;
    InstanceManager* manager_;
};

// The counts of the cell before any plant fades. Its list stays empty: only the writers of the rows read it.
void add_block_counts(DrawCell& cell, const SlotCounts& counts) {
    uint32_t instance_count = cell.instance_count;
    for (uint32_t slot = 0; slot < counts.size(); ++slot) {
        instance_count += counts[slot];
        cell.faded_counts[slot] = static_cast<uint16_t>(cell.faded_counts[slot] + counts[slot]);
    }
    cell.instance_count = static_cast<uint16_t>(std::min(instance_count, 0xffffu));
}

// ---- main+0x1056fc0: the grass zones of a map -----------------------------------------------------------------------------------------

// Where the tasks for a long list of blocks can start: blocks the last map came by there, in the order of the list
struct BlockListStart {
    BlockList list;
    InstanceBlock* block;
};

std::vector<BlockListStart>& get_list_starts() {
    static std::vector<BlockListStart>& starts = *new std::vector<BlockListStart>;
    return starts;
}

struct BlockRequest {
    const BlockSet* set;
    const View* view;
    InstanceManager* manager;
};

thread_local BlockRequest* t_block_request = nullptr;

// main+0x101ed40 streams the blocks of a zone and ends in main+0x1025820, which selects them. While a map streams, the selection is only noted.
int note_block_selection(Ctx* c, uint64_t, void*) {
    if (t_block_request == nullptr) return 0;
    *t_block_request = {guest<const BlockSet>(c->x[0]), guest<const View>(c->x[1]), guest<InstanceManager>(c->x[2])};
    return 1;
}

struct PreparedZone {
    GrassZone* zone;
    BlockRequest blocks;
    uint32_t first_block_task;
    uint32_t first_tile_task;
    uint32_t end_task;
    bool is_loaded;
};

class MapSelection {
public:
    MapSelection(Ctx* c, GrassMap& map) : c_(c), map_(map), tasks_(get_tasks()), workers_(get_workers()) {
        const uint64_t scene = load<uint64_t>(map.engine + 0x88);
        view_ = guest<const View>(load<uint64_t>(load<uint64_t>(map.engine + 0xb08) + 0x10));
        instance_buffer_ = guest<TransientBuffer>(load<uint64_t>(load<uint64_t>(scene + 0x10) + 0x10));
        grass_pool_ = load<uint64_t>(scene + 0x30);
    }

    void run() {
        static std::vector<PreparedZone>& zones = *new std::vector<PreparedZone>;
        workers_.finish();
        hand_over_rows();
        zones.clear();
        for (GrassZone* zone = map_.first_zone; zone != nullptr; zone = zone->next) {
            map_.resource = zone->resource;
            if (zone->resource != 0) zones.push_back(prepare(*zone));
        }
        const uint64_t last_resource = map_.resource;

        open_map_rows(c_, *instance_buffer_, grass_pool_);
        for (PreparedZone& prepared : zones) add_tasks(prepared);
        g_frame = read_frame_values();
        open_batch(task_count_);
        for (const PreparedZone& prepared : zones) draw(prepared);
        close_map_rows(*instance_buffer_);
        note_list_starts();
        map_.resource = last_resource;
    }

private:
    FrameValues read_frame_values() const {
        const uint64_t engine = get_engine();
        return {view_, read_distance_scale(c_, 0x1025dec, 0), read_distance_scale(c_, 0x1026314, 10), load<float>(engine + 0x1cd48), load<float>(engine + 0x4ab4)};
    }

    void call_zone(uint32_t target_offset, GrassZone& zone, uint32_t return_offset) {
        c_->x[0] = to_guest(&zone);
        c_->x[1] = to_guest(&map_) + 0x18c0;
        c_->x[2] = to_guest(&map_);
        call_guest(c_, g_main_base + target_offset, return_offset);
    }

    PreparedZone prepare(GrassZone& zone) {
        zone.draw_flags = 0;
        zone.drawn_cells = 0;
        std::fill(std::begin(zone.statistics), std::end(zone.statistics), 0u);
        PreparedZone prepared = {&zone, {}, 0, 0, 0, false};
        const int32_t unload_level = *load<const int32_t*>(g_main_base + 0x1aea308);
        prepared.is_loaded = zone.unload_level < unload_level;
        if (!prepared.is_loaded) return prepared;

        call_zone(0x10ea600, zone, 0x10ea4c8);
        call_zone(0x10eb1e0, zone, 0x10ea4d8);
        call_zone(0x10eb460, zone, 0x10ea4e8);
        stream_blocks(zone, prepared.blocks);
        return prepared;
    }

    void add_tasks(PreparedZone& prepared) {
        prepared.first_block_task = prepared.first_tile_task = prepared.end_task = task_count_;
        if (!prepared.is_loaded) return;
        if (prepared.blocks.set != nullptr) add_block_tasks(prepared.blocks);   // first: the longest tasks, and the last ones needed
        prepared.first_tile_task = task_count_;
        const GrassZone& zone = *prepared.zone;
        for (int32_t i = 0; i < zone.tile_count; ++i) add_tile_tasks(zone, *zone.tiles[i]);
        prepared.end_task = task_count_;
    }

    void stream_blocks(GrassZone& zone, BlockRequest& blocks) {
        c_->x[0] = to_guest(zone.block_set);
        c_->x[1] = view_->streams_all_groups;
        c_->x[2] = 1;
        c_->x[3] = to_guest(view_);
        c_->x[4] = to_guest(zone.manager);
        c_->x[5] = zone.pool;
        t_block_request = &blocks;
        call_guest(c_, g_main_base + 0x101ed40, 0x10ea540);
        t_block_request = nullptr;
    }

    SelectionTask& add_task() {
        if (task_count_ == tasks_.size()) tasks_.emplace_back();
        SelectionTask& task = tasks_[task_count_++];
        task.tile = nullptr;
        task.first_block = nullptr;
        task.instances.clear();
        task.parts.clear();
        task.is_done.store(false, std::memory_order_relaxed);
        return task;
    }

    void add_tile_tasks(const GrassZone& zone, const InstanceTile& tile) {
        for (int32_t i = 0; i < tile.root_count; ++i) {
            const TileNode& root = tile.nodes[i];
            const uint32_t branch_count = root.instance_count != 0 ? 1 : root.child_count;
            for (uint32_t branch = 0; branch < branch_count; ++branch) {
                SelectionTask& task = add_task();
                task.types = zone.selection->types;
                task.tile = &tile;
                task.root = &root;
                task.child = branch;
            }
        }
    }

    void add_block_tasks(const BlockRequest& blocks) {
        const int32_t group_count = *blocks.set->group_count;
        for (int32_t group = 0; group < group_count; ++group) {
            InstanceBlock* const first = blocks.set->blocks[group];
            if (first == nullptr) continue;
            const BlockList list = {blocks.set, group};
            SelectionTask* task = &add_block_task(blocks, list, first);
            for (const BlockListStart& start : get_list_starts()) {
                const bool is_usable = has_old_blocks() && start.list == list && is_known(*start.block) && start.block != first;
                if (!is_usable) continue;
                task->end_block = start.block;
                task = &add_block_task(blocks, list, start.block);
            }
        }
    }

    SelectionTask& add_block_task(const BlockRequest& blocks, const BlockList& list, InstanceBlock* first) {
        SelectionTask& task = add_task();
        task.list = list;
        task.first_block = first;
        task.end_block = nullptr;
        const BlockGroup& group = list.set->groups[list.group];
        task.cell = group.cell;
        task.rows.open(*blocks.manager, group, *view_);
        return task;
    }

    void note_list_starts() const {
        constexpr uint32_t kTaskLength = 8192;
        std::vector<BlockListStart>& starts = get_list_starts();
        starts.clear();
        BlockList list = {};
        uint32_t length = 0;
        for (uint32_t i = 0; i < task_count_; ++i) {
            const SelectionTask& task = tasks_[i];
            if (task.first_block == nullptr) continue;
            if (task.list != list) length = 0;
            list = task.list;
            for (const BlockListPart& part : task.parts) {
                const bool is_long = length >= kTaskLength;
                if (is_long) starts.push_back({list, part.first});
                length = (is_long ? 0 : length) + part.count;
            }
        }
    }

    void draw(const PreparedZone& prepared) {
        GrassZone& zone = *prepared.zone;
        map_.resource = zone.resource;
        if (prepared.is_loaded) {
            c_->x[0] = to_guest(zone.manager);
            call_guest(c_, g_main_base + 0x101eb80, 0x10ea4e0);   // empties the zone's lists
            append_selection(prepared);
            place_rows(prepared);
        }
        if (zone.draw_flags != 0) {
            map_.draw_flags |= zone.draw_flags;
            map_.features |= 9;
            request_plants(grass_pool_);
            c_->x[0] = to_guest(&map_);
            call_guest(c_, g_main_base + 0x101ea20, 0x10570b8);
        }
        for (uint32_t i = 0; i < 4; ++i) map_.statistics[i] += zone.statistics[i];
    }

    void append_selection(const PreparedZone& prepared) {
        GrassZone& zone = *prepared.zone;
        for (int32_t i = 0; i < zone.tile_count; ++i) {
            if (zone.tiles[i]->root_count == 0) continue;
            zone.selection->manager = zone.manager;
            zone.selection->tile = zone.tiles[i];
        }
        const InstanceType* types = zone.selection->types;
        InstanceAppender tiles(c_, *view_, types, zone.manager);
        for (uint32_t i = prepared.first_tile_task; i < prepared.end_task; ++i) {
            const SelectionTask& task = tasks_[i];
            wait_for(task);
            for (const FoundInstance& found : task.instances) tiles.append(found);
        }
        if (has_instances(zone)) start_plants_early(*c_, grass_pool_);   // while the drawing thread waits for the blocks
        for (uint32_t i = prepared.first_block_task; i < prepared.first_tile_task; ++i) {
            SelectionTask& task = tasks_[i];
            wait_for(task);
            add_block_counts(prepared.blocks.manager->cells[task.cell], task.rows.get_slot_counts());
            task.rows.upload_new_blocks();
        }
    }

    static bool has_instances(const GrassZone& zone) {
        const DrawCell* cells = zone.manager->cells;
        return std::any_of(cells, cells + zone.cell_count, [](const DrawCell& cell) { return cell.instance_count != 0; });
    }

    void wait_for(const SelectionTask& task) {
        while (!task.is_done.load(std::memory_order_acquire)) {
            if (!workers_.run_next(g_selection_count)) _mm_pause();
        }
    }

    // main+0x101f470 and main+0x101f4e0
    void place_rows(const PreparedZone& prepared) {
        GrassZone& zone = *prepared.zone;
        for (int32_t i = 0; i < zone.cell_count; ++i) {
            DrawCell& cell = zone.manager->cells[i];
            if (cell.instance_count == 0) continue;
            zone.draw_flags |= 1;
            ++zone.drawn_cells;
            const uint32_t cell_index = static_cast<uint32_t>(i);
            const bool has_blocks = (zone.cell_infos[i].kind | 2) == 3;
            if (!has_blocks) {
                place_single_rows(*zone.manager, cell_index, *view_, *instance_buffer_);
                continue;
            }
            std::vector<BlockRows*> parts;
            for (uint32_t task = prepared.first_block_task; task < prepared.first_tile_task; ++task) {
                if (tasks_[task].cell == cell_index) parts.push_back(&tasks_[task].rows);
            }
            BlockRows::place(get_row_style(*zone.manager, cell_index, true), cell, *instance_buffer_, parts);
        }
    }

    Ctx* c_;
    GrassMap& map_;
    std::deque<SelectionTask>& tasks_;
    WorkerPool& workers_;
    const View* view_;
    TransientBuffer* instance_buffer_;
    uint64_t grass_pool_;
    uint32_t task_count_ = 0;
};

int select_map_grass(Ctx* c, uint64_t, void*) {
    GrassMap& map = *guest<GrassMap>(c->x[0]);
    if (map.first_zone == nullptr) return 1;
    const GuestFrame frame(c, 144, 0);
    MapSelection(c, map).run();
    return 1;
}

// ---- main+0x10f0a80: the lights of each cell of the view --------------------------------------------------------------------------------

bool g_has_postponed_light_grid = false;

// The scene has two grids that share nothing. The first holds nearly all the work, so the second runs where it is.
int postpone_light_grid(Ctx* c, uint64_t, void*) {
    if (t_runs_postponed_function || g_has_postponed_light_grid) return 0;
    postpone(make_function_task(*c, 0x10f0a80, 0x11053c4));
    g_has_postponed_light_grid = true;
    return 1;
}

int finish_before_recording(Ctx*, uint64_t, void*) {
    open_batch(0);
    hand_over_rows();
    g_has_postponed_light_grid = false;
    return 0;
}

}  // namespace

// @invariant the list never moves while workers read it: what finds it full runs at once.
void postpone(std::function<void()> work) {
    std::vector<std::function<void()>>& postponed = get_postponed_work();
    const bool is_full = postponed.size() == postponed.capacity();
    if (is_full) return work();
    postponed.push_back(std::move(work));
    get_workers().add_task();
}

bool arm_parallel_scene(uint64_t main_base) {
    const uint64_t block_selection = main_base + 0x1025820;
    const bool is_taken = nxrt::hook_count_at(block_selection, nxrt::HookKind::Entry) != 0;
    if (is_taken) return false;
    g_main_base = main_base;
    open_batch(0);
    nxrt::hook_add_entry(block_selection, note_block_selection);
    nxrt::hook_add_entry(main_base + 0x1056fc0, select_map_grass);
    nxrt::hook_add_entry(main_base + 0x10f0a80, postpone_light_grid);
    nxrt::hook_add_entry(main_base + 0x1061160, postpone_plants);
    nxrt::hook_add_entry(main_base + 0xfc2f10, finish_before_recording);
    return true;
}

}  // namespace xc3
