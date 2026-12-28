// SPDX-License-Identifier: GPL-3.0-or-later
// main+0x1056fc0 walks the grass zones of a map one by one: stream the zone, test its instances and blocks, write their rows. Here the
// drawing thread streams every zone first, worker threads run the tests, and the drawing thread then appends what they found zone by zone.
// Until the recording starts, workers beside the drawing thread write the rows of the grass and the light grid (main+0x10f0a80) and sway the
// plants (main+0x1061160).
// @invariant workers write only those three. Lists, counters, fades and allocators change on the drawing thread, in the game's order.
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

struct FoundBlock {
    InstanceBlock* block;
    float fade;
    float radius;
    uint16_t count;
    uint16_t flags;
    bool is_fading;
    bool is_visible;
};

struct alignas(64) SelectionTask {
    const InstanceType* types;
    const InstanceTile* tile;   // null: the task tests the blocks of one group
    int32_t first_root;
    int32_t end_root;
    const InstanceBlock* first_block;
    uint32_t cell;
    uint16_t block_counts[16];
    std::vector<FoundInstance> instances;
    std::vector<FoundBlock> blocks;
    std::atomic<bool> is_done;
};

class TileScan {
public:
    TileScan(const FrameValues& frame, SelectionTask& task) : frame_(frame), view_(*frame.view), task_(task), tile_(*task.tile), test_(view_) {}

    void run() {
        for (int32_t root = task_.first_root; root < task_.end_root; ++root) {
            const TileNode& node = tile_.nodes[root];
            visit(node, task_.types[node.type].far_distance * frame_.tile_distance_scale);
        }
    }

private:
    void visit(const TileNode& node, float far_distance) {
        const Vec3 offset = {node.center.x - view_.position.x, node.center.y - view_.position.y, node.center.z - view_.position.z};
        const float reach = node.radius + far_distance;
        const bool is_in_reach = reach * reach >= dot(offset, offset);
        if (!is_in_reach) return;
        if (node.instance_count != 0) return scan_instances(node);

        const uint16_t* children = guest<const uint16_t>(tile_.indices + node.children_offset);
        for (uint32_t i = 0; i < node.child_count; ++i) {
            const TileNode& child = tile_.nodes[children[i]];
            if (!is_outside(view_, child.center, child.radius)) visit(child, far_distance);
        }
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
        for (const InstanceBlock* block = task_.first_block; block != nullptr; block = block->next) {
            const bool is_hidden = (block->flags & 0x100) != 0;
            if (block->count == 0 || is_hidden) continue;
            const bool is_fading = (block->flags & 0x80) != 0;
            BlockFade fade = {block->fade, block->flags};
            if (is_fading) fade = advance_fade(fade, fade_step_, skips_fades_);
            const float radius = get_block_radius(block->flags);
            const bool is_visible = !is_outside(view_, block->center, radius);
            if (is_visible) count_block_instances(task_.block_counts, *block);
            const bool is_needed = is_visible || is_fading;
            if (is_needed) task_.blocks.push_back({const_cast<InstanceBlock*>(block), fade.value, radius, block->count, fade.flags, is_fading, is_visible});
        }
    }

private:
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
        if (task_count == 0) return;
        if (!has_threads_) start();
        float_mode_ = _mm_getcsr();
        run_ = run;
        unfinished_.store(task_count, std::memory_order_relaxed);
        ++batch_;
        ticket_.store((batch_ << (2 * kIndexBits)) | (uint64_t{task_count} << kIndexBits), std::memory_order_release);
        wake();
    }

    // One more task for the open batch.
    void add_task() {
        unfinished_.fetch_add(1, std::memory_order_relaxed);
        ticket_.fetch_add(uint64_t{1} << kIndexBits, std::memory_order_release);
        wake();
    }

    bool run_next() {
        uint64_t ticket = ticket_.load(std::memory_order_acquire);
        while ((ticket & kIndexMask) < ((ticket >> kIndexBits) & kIndexMask)) {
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

PostponedWork& get_postponed_work() {
    static PostponedWork& work = *new PostponedWork;
    return work;
}

void run_postponed_work(uint32_t index) { get_postponed_work()[index](); }

void open_postponed_work() {
    PostponedWork& work = get_postponed_work();
    work.reserve(work.size() + 4);   // room for the functions postponed later
    get_workers().open(run_postponed_work, static_cast<uint32_t>(work.size()));
}

PostponedWork& finish_postponed_work() {
    get_workers().finish();
    PostponedWork& work = get_postponed_work();
    work.clear();
    return work;
}

// @invariant the list never moves while workers read it: a full one is finished first.
void postpone(std::function<void()> task) {
    PostponedWork& work = get_postponed_work();
    const bool is_full = work.size() == work.capacity();
    if (is_full) finish_postponed_work();
    work.push_back(std::move(task));
    const bool is_first = work.size() == 1;
    if (is_first) {
        open_postponed_work();
    } else {
        get_workers().add_task();
    }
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

// The plants need the wind of the last map and a flag its grass sets. A map with the wind of the last frame is taken for the last one, so
// its grass starts them. Otherwise they start where the game does it.
void add_plants_early(PostponedWork& work, const Ctx& caller, uint64_t plants) {
    const bool has_visible_plants = (load<uint32_t>(plants + 0xb180) & 2) != 0;
    const bool has_last_wind = read_wind(plants) == g_plant_start.last_wind;
    if (g_plant_start.is_early || !has_visible_plants || !has_last_wind) return;
    Ctx context = caller;
    context.x[0] = plants;
    work.push_back(make_function_task(context, 0x1061160, 0xfee1ac));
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

    void append(const FoundBlock& found, uint32_t cell_index) {
        if (found.is_fading) {
            found.block->fade = found.fade;
            found.block->flags = found.flags;
        }
        if (!found.is_visible) return;
        DrawCell& cell = manager_->cells[cell_index];
        cell.instance_count = static_cast<uint16_t>(std::min(static_cast<uint32_t>(cell.instance_count) + found.count, 0xffffu));
        set_float_argument(c_, found.radius);
        append_instance(c_, manager_, cell.faded->append, cell.faded, found.block, cell_index, 0x10258e4);
    }

    void add_block_counts(const uint16_t (&counts)[16], uint32_t cell_index) {
        uint16_t* cell_counts = manager_->cells[cell_index].faded_counts;
        for (uint32_t slot = 0; slot < 16; ++slot) cell_counts[slot] = static_cast<uint16_t>(cell_counts[slot] + counts[slot]);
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

// ---- main+0x1056fc0: the grass zones of a map -----------------------------------------------------------------------------------------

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
    uint32_t end_task;
    bool is_loaded;
};

class MapSelection {
public:
    MapSelection(Ctx* c, GrassMap& map) : c_(c), map_(map), tasks_(get_tasks()), workers_(get_workers()) {
        const uint64_t scene = load<uint64_t>(map.engine + 0x88);
        view_ = guest<const View>(load<uint64_t>(load<uint64_t>(map.engine + 0xb08) + 0x10));
        instance_buffer_ = load<uint64_t>(load<uint64_t>(scene + 0x10) + 0x10);
        grass_pool_ = load<uint64_t>(scene + 0x30);
    }

    void run() {
        static std::vector<PreparedZone>& zones = *new std::vector<PreparedZone>;
        PostponedWork& rows = finish_postponed_work();
        zones.clear();
        for (GrassZone* zone = map_.first_zone; zone != nullptr; zone = zone->next) {
            map_.resource = zone->resource;
            if (zone->resource != 0) zones.push_back(prepare(*zone));
        }
        const uint64_t last_resource = map_.resource;

        g_frame = read_frame_values();
        workers_.open(run_task, task_count_);
        t_postponed_rows = &rows;
        for (const PreparedZone& prepared : zones) draw(prepared);
        t_postponed_rows = nullptr;
        add_plants_early(rows, *c_, grass_pool_);
        open_postponed_work();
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
        PreparedZone prepared = {&zone, {}, task_count_, false};
        const int32_t unload_level = *load<const int32_t*>(g_main_base + 0x1aea308);
        prepared.is_loaded = zone.unload_level < unload_level;
        if (!prepared.is_loaded) return prepared;

        call_zone(0x10ea600, zone, 0x10ea4c8);
        call_zone(0x10eb1e0, zone, 0x10ea4d8);
        call_zone(0x10eb460, zone, 0x10ea4e8);
        stream_blocks(zone, prepared.blocks);
        for (int32_t i = 0; i < zone.tile_count; ++i) add_tile_tasks(zone, *zone.tiles[i]);
        if (prepared.blocks.set != nullptr) add_block_tasks(*prepared.blocks.set);
        prepared.end_task = task_count_;
        return prepared;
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
        task.blocks.clear();
        task.is_done.store(false, std::memory_order_relaxed);
        return task;
    }

    void add_tile_tasks(const GrassZone& zone, const InstanceTile& tile) {
        constexpr int32_t kRootsPerTask = 16;
        for (int32_t first = 0; first < tile.root_count; first += kRootsPerTask) {
            SelectionTask& task = add_task();
            task.types = zone.selection->types;
            task.tile = &tile;
            task.first_root = first;
            task.end_root = std::min(first + kRootsPerTask, tile.root_count);
        }
    }

    void add_block_tasks(const BlockSet& set) {
        const int32_t group_count = *set.group_count;
        for (int32_t group = 0; group < group_count; ++group) {
            if (set.blocks[group] == nullptr) continue;
            SelectionTask& task = add_task();
            task.first_block = set.blocks[group];
            task.cell = set.groups[group].cell;
            std::fill(std::begin(task.block_counts), std::end(task.block_counts), uint16_t{0});
        }
    }

    void draw(const PreparedZone& prepared) {
        GrassZone& zone = *prepared.zone;
        map_.resource = zone.resource;
        if (prepared.is_loaded) {
            c_->x[0] = to_guest(zone.manager);
            call_guest(c_, g_main_base + 0x101eb80, 0x10ea4e0);   // empties the zone's lists
            append_selection(prepared);
            write_rows(zone);
        }
        if (zone.draw_flags != 0) {
            map_.draw_flags |= zone.draw_flags;
            map_.features |= 9;
            *guest<uint32_t>(grass_pool_ + 0xb180) |= 2;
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
        InstanceAppender blocks(c_, *view_, types, prepared.blocks.manager);
        for (; next_task_ < prepared.end_task; ++next_task_) {
            const SelectionTask& task = tasks_[next_task_];
            wait_for(task);
            for (const FoundInstance& found : task.instances) tiles.append(found);
            const bool has_blocks = task.tile == nullptr;
            if (!has_blocks) continue;
            for (const FoundBlock& found : task.blocks) blocks.append(found, task.cell);
            blocks.add_block_counts(task.block_counts, task.cell);
        }
    }

    void wait_for(const SelectionTask& task) {
        while (!task.is_done.load(std::memory_order_acquire)) {
            if (!workers_.run_next()) _mm_pause();
        }
    }

    void write_rows(GrassZone& zone) {
        for (int32_t i = 0; i < zone.cell_count; ++i) {
            if (zone.manager->cells[i].instance_count == 0) continue;
            zone.draw_flags |= 1;
            ++zone.drawn_cells;
            const bool is_bent = (zone.cell_infos[i].kind | 2) == 3;
            c_->x[0] = to_guest(zone.manager);
            c_->x[1] = static_cast<uint32_t>(i);
            c_->x[2] = is_bent ? to_guest(view_) : instance_buffer_;
            c_->x[3] = instance_buffer_;
            call_guest(c_, g_main_base + (is_bent ? 0x101f470 : 0x101f4e0), is_bent ? 0x10ea5d0 : 0x10ea570);
        }
    }

    Ctx* c_;
    GrassMap& map_;
    std::deque<SelectionTask>& tasks_;
    WorkerPool& workers_;
    const View* view_;
    uint64_t instance_buffer_;
    uint64_t grass_pool_;
    uint32_t task_count_ = 0;
    uint32_t next_task_ = 0;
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
    finish_postponed_work();
    g_has_postponed_light_grid = false;
    return 0;
}

}  // namespace

bool arm_parallel_scene(uint64_t main_base) {
    const uint64_t block_selection = main_base + 0x1025820;
    const bool is_taken = nxrt::hook_count_at(block_selection, nxrt::HookKind::Entry) != 0;
    if (is_taken) return false;
    g_main_base = main_base;
    nxrt::hook_add_entry(block_selection, note_block_selection);
    nxrt::hook_add_entry(main_base + 0x1056fc0, select_map_grass);
    nxrt::hook_add_entry(main_base + 0x10f0a80, postpone_light_grid);
    nxrt::hook_add_entry(main_base + 0x1061160, postpone_plants);
    nxrt::hook_add_entry(main_base + 0xfc2f10, finish_before_recording);
    return true;
}

}  // namespace xc3
