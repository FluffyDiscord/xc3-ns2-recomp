// SPDX-License-Identifier: GPL-3.0-or-later
// Pipeline prewarm (S10). A graphics pipeline is created the first time a draw needs its combination of shaders and baked state,
// and on the real GPU that costs from a few to a few hundred milliseconds on the render thread. Two things keep it off the frame:
//
//  * Recording. Every key a draw asks for is appended to the key file ([nvn] pipeline_keys, default pipeline_keys.bin), whether it was built,
//    linked or had to wait for its parts: the hashes of its shaders (the cache's code hashes, stable between runs) and the rest of the key
//    (formats, blend, topology ...) as plain bytes. The file is in the order the keys were first used, so the ones boot needs come first.
//  * Precompiling. A recorded key without an entry in the pipeline cache file (first run, new driver) is built from start, in that order, on
//    worker threads and from stand-in shaders of the shader cache (ShaderCache::load_stub: the same SPIR-V and reflection the game's own
//    ShaderInfo gets, and the same shared pipeline layout).
//  * Loading. A key with an entry needs no compile, so it is loaded only once the game has the programs to draw it, also on a worker thread.
//    Most programs are set seconds before the first draw with them. The driver keeps memory for every pipeline it ever made, so the others
//    are left on disk, and one that no draw took is freed when the game gives its program back. The render thread never loads or compiles one: a
//    draw that comes too early is left out for that frame, or waits when its target is drawn only once. A stream-out draw can never be left
//    out: its pipeline is loaded when the game sets its shaders, and stays.
//    A draw finds its pipeline by content (shader hashes and key bytes): it takes the finished one, links one from the
//    parts while the whole one is still being built (the whole one then replaces it), or builds it itself.
//
// A background thread logs what happened, and a summary line every 30 s.
#include <algorithm>
#include <array>

#include "nxrt/diag.h"
#include "nxrt/overlay.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/ftrace.h"
#include "nxrt/gauge.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nvn_gpu_internal.h"
#include "nvn_pipeline.h"

namespace nxrt::nvn::be::gpu {
namespace {

constexpr const char* kTag = "nvn.prewarm";
constexpr char kMagic[8] = {'N', 'X', 'P', 'K', 'E', 'Y', 'S', '2'};
constexpr size_t kStageBytes = sizeof(const ShaderInfo*) * 3;
constexpr size_t kRestBytes = offsetof(GraphicsKey, tess) - kStageBytes;   // the tessellation stages are not recorded (tessellated keys never are)
static_assert(offsetof(GraphicsKey, stage) == 0, "the shader pointers come first in GraphicsKey");
static_assert(offsetof(GraphicsKey, color_format) == kStageBytes, "the plain key bytes follow the shader pointers");
constexpr size_t kMaxRecords = 400000;

struct Rec {
    uint64_t h[3];                          // code hashes of vertex, fragment, geometry (0 = stage absent)
    uint64_t uint_samplers;                 // fragment refl.bindings bitmask rewritten to usampler (nvn_replay.cpp)
    uint8_t rest[kRestBytes];               // the key after the shader pointers, byte for byte
};

// One recorded key being built ahead. Guarded by g_mu.
struct Job {
    Rec rec;
    const ShaderInfo* compute = nullptr;    // a compute pipeline instead of a recorded key
    uint64_t digest = 0;
    int state = 0;                          // 0 queued, 1 building, 2 done, 3 taken over by a draw (the worker skips it)
    bool cached = false;                    // the cache file has it: loaded when the game has the programs to draw it
    bool in_queue = false, promoted = false;
    void* builder = nullptr;                // the thread that builds it, while state is 1
    bool boosted = false;                   // a draw needs it now: first in line, and its thread runs at full speed
    VkPipeline pipe = VK_NULL_HANDLE;
    std::shared_ptr<PipeUpgrade> up;        // a draw linked the key from parts meanwhile: the whole pipeline goes here and replaces that one
};

std::mutex g_mu;
std::condition_variable g_cv;
bool g_inited = false, g_enabled = true, g_stop = false;
std::unordered_set<uint64_t> g_set_shaders;                  // g_mu: code hashes of the shaders the game has set
using ProgramShaders = std::array<uint64_t, 3>;              // code hashes as in Rec::h
std::map<ProgramShaders, int> g_programs;                    // g_mu: how many programs of the game have exactly these shaders
std::unordered_map<uint64_t, int> g_lone_shaders;            // g_mu: how many programs without a vertex or a fragment stage have this shader: the game combines them
bool g_lost_programs = false;                                // g_mu: the game gave programs back since the last release of unused pipelines
int g_building = 0;                                          // g_mu: whole pipelines under way
std::atomic<uint32_t> g_release_every{128};                  // pipelines between two releases of the stand-in shaders: every build waits for one
std::vector<std::shared_ptr<Job>> g_built_ahead;             // g_mu: pipelines of the cache file that wait for a draw
bool g_stand_ins_held = false;                               // g_mu: a build loaded stand-in shaders since the last release_stand_ins()
std::shared_mutex g_stand_ins_mu;                            // shared by builds that read them, exclusive for release_stand_ins()
std::string g_path;
std::vector<Rec> g_recs;
std::vector<std::shared_ptr<Job>> g_rec_jobs;                // by index in g_recs (null: recorded this session, built at its draw)
// Programs of one stage each (Pokopia binds a vertex program and a fragment program separately): a record is found by any of its stages.
std::unordered_multimap<uint64_t, size_t> g_by_any;          // any stage's hash -> index in g_recs
std::unordered_set<uint64_t> g_digests;                      // recorded keys
std::deque<std::shared_ptr<Job>> g_urgent;                   // jobs to load from the cache file and jobs a draw waits for: one worker does only these
std::deque<std::shared_ptr<Job>> g_queue;                    // a job can sit in it twice (moved ahead): the second visit skips it
std::unordered_map<uint64_t, std::vector<std::shared_ptr<Job>>> g_jobs;   // by digest; a job leaves when a draw takes it or takes it over
std::vector<std::thread> g_workers;
std::thread g_reporter;
PrewarmStats g_stats;

uint64_t parse_hash(const std::string& hex) {
    uint64_t v = 0;
    for (char ch : hex) {
        uint64_t d;
        if (ch >= '0' && ch <= '9') d = static_cast<uint64_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = static_cast<uint64_t>(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') d = static_cast<uint64_t>(ch - 'A' + 10);
        else return 0;
        v = (v << 4) | d;
    }
    return v;
}

std::string hex16(uint64_t h) {
    char b[20];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h));
    return b;
}

uint64_t digest_of(const Rec& r) {
    uint64_t d = 1469598103934665603ull;
    auto mix = [&d](uint8_t b) { d = (d ^ b) * 1099511628211ull; };
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 8; ++k) mix(static_cast<uint8_t>(r.h[i] >> (8 * k)));
    for (int k = 0; k < 8; ++k) mix(static_cast<uint8_t>(r.uint_samplers >> (8 * k)));
    for (size_t i = 0; i < kRestBytes; ++i) mix(r.rest[i]);
    return d;
}

// A stream-out key runs no fragment stage: the replay leaves the fragment shader out of it (nvn_replay.cpp, g_draw_xfb). Records made
// before that (the shipped seed, older key files) carry the fragment shader that happened to be bound: dropped here, so each becomes the
// key the draw now asks for, and the copies that differed only in it are one record.
bool is_stream_out(const Rec& r) { return r.rest[offsetof(GraphicsKey, xfb) - kStageBytes] != 0; }

void normalise_xfb(Rec& r) {
    if (!is_stream_out(r)) return;
    r.h[1] = 0;
    r.uint_samplers = 0;
    r.rest[offsetof(GraphicsKey, sdr_tone_map) - kStageBytes] = 0;
}

// The record of the key a draw asks for: records that differ only in unused blend settings become the same one.
Rec find_asked(Rec r) {
    GraphicsKey key;
    uint8_t* const rest = reinterpret_cast<uint8_t*>(&key) + kStageBytes;
    std::memcpy(rest, r.rest, kRestBytes);
    clear_unused_blends(key);
    std::memcpy(r.rest, rest, kRestBytes);
    return r;
}

uint64_t file_key_of(const Rec& r) { return pipeline_file_key('W', {digest_of(r)}); }

uint64_t get_code_id(const ShaderInfo* shader) {
    if (!shader) return 0;
    return shader->rewritten_id ? shader->rewritten_id : parse_hash(shader->hash);
}

bool is_rewritten(const ShaderInfo* shader) { return shader && shader->rewritten_id != 0; }

void fill_rec(const GraphicsKey& key, Rec* r) {
    std::memset(r, 0, sizeof *r);
    for (int i = 0; i < 3; ++i) r->h[i] = get_code_id(key.stage[i]);
    r->uint_samplers = key.uint_samplers;
    std::memcpy(r->rest, reinterpret_cast<const uint8_t*>(&key) + kStageBytes, kRestBytes);
}

// The record of a key; false when it cannot be recorded (tessellation, an instance divisor, no shader hash, or a shader the next run can't
// load by its hash).
bool rec_of(const GraphicsKey& key, Rec* r) {
    if (key.tess[0] || key.tess[1]) return false;
    const bool has_rewritten_shader = std::any_of(std::begin(key.stage), std::end(key.stage), is_rewritten);
    if (has_rewritten_shader) return false;
    const bool has_divisor = std::any_of(std::begin(key.binding_divisor), std::end(key.binding_divisor), [](uint32_t divisor) { return divisor != 0; });
    if (has_divisor) return false;
    fill_rec(key, r);
    return r->h[0] != 0;
}

// The key of a record with stand-in shaders from the shader cache, and its layout (the shared one of the same descriptors, so the same
// VkPipelineLayout the game's program gets). Any thread; takes no lock of this file.
bool stub_key(const Rec& r, GraphicsKey& k, const ProgLayout*& pl) {
    if (!shader_cache().is_open()) return false;
    std::memset(&k, 0, sizeof k);
    for (int i = 0; i < 3; ++i) {
        if (!r.h[i]) continue;
        k.stage[i] = shader_cache().load_stub(hex16(r.h[i]));
        if (!k.stage[i]) return false;
    }
    std::memcpy(reinterpret_cast<uint8_t*>(&k) + kStageBytes, r.rest, kRestBytes);
    k.uint_samplers = r.uint_samplers;
    const ShaderInfo* st6[6] = {k.stage[0], k.stage[1], k.stage[2], nullptr, nullptr, nullptr};
    pl = prog_layout(st6);
    return pl != nullptr;
}

// The parts of a record, for the pipeline-library threads; nothing when its whole pipeline is built or a draw took it over.
void queue_parts(const std::shared_ptr<Job>& j) {
    gpl_prebuild([j](GraphicsKey& k, const ProgLayout*& pl) {
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (j->state > 1) return false;
        }
        return stub_key(find_asked(j->rec), k, pl);
    });
}

// The words and modules of the stand-in shaders. A key built later reads its words again.
void release_stand_ins_locked() {
    const std::unordered_set<const ShaderInfo*> released = shader_cache().release_stub_spirv();
    module_cache_drop(released);
    NXLOG_D(kTag, "prewarm: released the code of %zu stand-in shaders", released.size());
}

bool release_stand_ins() {
    const std::unique_lock<std::shared_mutex> lk(g_stand_ins_mu, std::try_to_lock);     // never holds up a build
    if (!lk.owns_lock()) return false;
    release_stand_ins_locked();
    return true;
}

// The driver keeps memory for every live module: compiling the whole key file must not collect them until its end.
void release_stand_ins_after_batch() {
    static std::atomic<uint32_t> compiled{0};
    const uint32_t count = compiled.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count % g_release_every.load(std::memory_order_relaxed) != 0) return;
    const std::unique_lock<std::shared_mutex> lk(g_stand_ins_mu);
    release_stand_ins_locked();
}

bool uses_only(const Rec& r, const std::unordered_set<uint64_t>& shaders) {
    return std::all_of(std::begin(r.h), std::end(r.h), [&](uint64_t hash) { return hash == 0 || shaders.contains(hash); });
}

ProgramShaders find_program_shaders(const ShaderInfo* const stages[6]) {
    ProgramShaders shaders = {};
    for (size_t i = 0; i < shaders.size(); ++i)
        if (stages[i]) shaders[i] = parse_hash(stages[i]->hash);
    return shaders;
}

// The game has the programs to draw this key now. A stream-out key counts always: its draw can't be left out.
bool can_be_drawn_locked(const Rec& r) {
    if (is_stream_out(r) || g_programs.contains(std::to_array(r.h))) return true;
    return std::all_of(std::begin(r.h), std::end(r.h), [](uint64_t hash) { return hash == 0 || g_lone_shaders.contains(hash); });
}

void add_program_locked(const ProgramShaders& program) {
    ++g_programs[program];
    const bool is_whole = program[0] != 0 && program[1] != 0;
    if (is_whole) return;
    for (const uint64_t hash : program)
        if (hash) ++g_lone_shaders[hash];
}

void remove_program_locked(const ProgramShaders& program) {
    const auto found = g_programs.find(program);
    if (found == g_programs.end()) return;
    if (--found->second == 0) g_programs.erase(found);
    g_lost_programs = true;
    const bool is_whole = program[0] != 0 && program[1] != 0;
    if (is_whole) return;
    for (const uint64_t hash : program) {
        const auto lone = g_lone_shaders.find(hash);
        if (lone != g_lone_shaders.end() && --lone->second == 0) g_lone_shaders.erase(lone);
    }
}

void lend_speed_locked(const std::shared_ptr<Job>& j) {
    if (j->boosted) return;
    j->boosted = true;
    if (j->builder) {
        boost_compile_thread(j->builder);
        return;
    }
    if (!j->in_queue) ++g_stats.queued;
    j->in_queue = true;
    g_urgent.push_front(j);
    g_cv.notify_all();
}

// An entry of the cache file that is outdated (the shader is translated differently now, say): the key is compiled like one without an entry.
void queue_outdated(const std::shared_ptr<Job>& j) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        j->cached = false;
        j->state = 0;
        j->builder = nullptr;
        --g_building;
        (j->boosted ? g_urgent : g_queue).push_front(j);
    }
    g_cv.notify_all();
    queue_parts(j);
}

void erase_job_locked(const std::shared_ptr<Job>& j) {
    auto it = g_jobs.find(j->digest);
    if (it == g_jobs.end()) return;
    auto& vec = it->second;
    vec.erase(std::remove(vec.begin(), vec.end(), j), vec.end());
    if (vec.empty()) g_jobs.erase(it);
}

void load_file() {
    std::ifstream f(g_path, std::ios::binary);
    if (!f) return;
    char magic[8];
    uint32_t size = 0, pad = 0;
    f.read(magic, 8);
    f.read(reinterpret_cast<char*>(&size), 4);
    f.read(reinterpret_cast<char*>(&pad), 4);
    if (!f || std::memcmp(magic, kMagic, 8) != 0 || size != kRestBytes) {
        NXLOG_W(kTag, "%s is not a key file of this build (the record layout changed): ignored, a new one is started", g_path.c_str());
        f.close();
        std::error_code ec;
        std::filesystem::remove(g_path, ec);                 // so the next record writes a fresh header
        return;
    }
    Rec r;
    std::unordered_map<uint64_t, size_t> indexes;            // in g_recs, by the digest a draw looks for
    while (g_recs.size() < kMaxRecords && f.read(reinterpret_cast<char*>(&r), sizeof r)) {
        normalise_xfb(r);
        const auto [known, is_new] = indexes.try_emplace(digest_of(find_asked(r)), g_recs.size());
        if (!is_new) {
            Rec& kept = g_recs[known->second];
            if (!pipeline_is_cached(file_key_of(kept))) kept = r;   // the cache file may have only one of them
            continue;
        }
        g_digests.insert(known->first);
        for (uint64_t h : r.h)
            if (h) g_by_any.emplace(h, g_recs.size());
        g_recs.push_back(r);
    }
    g_stats.loaded = g_recs.size();
}

void append_record(const Rec& r) {
    bool fresh = false;
    {
        std::ifstream t(g_path, std::ios::binary | std::ios::ate);
        fresh = !t || t.tellg() < 16;
    }
    std::ofstream f(g_path, std::ios::binary | std::ios::app);
    if (!f) return;
    if (fresh) {
        const uint32_t size = static_cast<uint32_t>(kRestBytes), pad = 0;
        f.write(kMagic, 8);
        f.write(reinterpret_cast<const char*>(&size), 4);
        f.write(reinterpret_cast<const char*>(&pad), 4);
    }
    f.write(reinterpret_cast<const char*>(&r), sizeof r);
}

// The recorded pipelines still to compile, for the overlay's progress bar; loads from the cache file do not count.
void publish_backlog_locked() { nxrt::gfx::set_shader_backlog(nxrt::gfx::ShaderWork::Pipelines, static_cast<int>(g_queue.size())); }

void build_compute(Job& j) {
    const ShaderInfo* stages[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, j.compute};
    const ProgLayout* layout = prog_layout(stages);
    if (layout) compute_pipeline(j.compute, *layout);
    std::lock_guard<std::mutex> lk(g_mu);
    j.state = 2;
    --g_building;
}

// Background: for the whole session. OnlyUrgent: the same, without the queue. UntilEmpty: before the game runs, at full speed until the queue is empty.
enum class Work { Background, OnlyUrgent, UntilEmpty };

void worker_main(Work work) {
    const bool only_urgent = work == Work::OnlyUrgent, until_empty = work == Work::UntilEmpty;
    log_set_thread_name("nvn-prewarm");
    set_compile_thread_priority(!until_empty);
    if (!until_empty) kernel::leave_render_core();
    for (;;) {
        std::shared_ptr<Job> j;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            if (until_empty && g_urgent.empty() && g_queue.empty()) return;
            g_cv.wait(lk, [only_urgent] { return g_stop || !g_urgent.empty() || (!only_urgent && !g_queue.empty()); });
            if (g_stop) return;
            auto& queue = g_urgent.empty() ? g_queue : g_urgent;
            j = std::move(queue.front());
            queue.pop_front();
            if (j->state != 0) continue;       // built already (it was moved ahead) or a draw took it over
            j->state = 1;
            ++g_building;
            if (!j->cached) publish_backlog_locked();
            j->builder = compile_thread_handle();
            if (j->boosted) boost_compile_thread(j->builder);
            if (!j->compute) g_stand_ins_held = true;
        }
        if (j->compute) {
            build_compute(*j);
            continue;
        }
        VkPipeline p = VK_NULL_HANDLE;
        bool boosted = false;
        {
            NXFT("prewarm.build");
            const std::shared_lock<std::shared_mutex> stand_ins = use_stand_in_shaders();
            GraphicsKey k;
            const ProgLayout* pl = nullptr;
            if (stub_key(j->rec, k, pl)) p = build_graphics_pipeline(k, *pl, j->cached);
        }
        if (!p && j->cached) {
            queue_outdated(j);
            set_compile_thread_priority();
            continue;
        }
        const bool is_in_file = p && pipeline_is_cached(file_key_of(j->rec));
        VkPipeline unused = VK_NULL_HANDLE;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            --g_building;
            if (!j->cached) publish_backlog_locked();
            boosted = j->boosted;
            if (p) ++g_stats.built; else ++g_stats.failed;
            const bool is_wanted = j->boosted || j->up || can_be_drawn_locked(j->rec);
            const bool waits_in_file = is_in_file && !is_wanted;
            j->state = waits_in_file ? 0 : 2;
            if (waits_in_file) {
                unused = p;
                j->cached = true;
                j->in_queue = j->promoted = false;
                j->builder = nullptr;
            } else if (j->up) {                       // a draw linked it meanwhile: this one replaces the linked one (gpl_take_upgrade)
                j->up->pipe = p;
                j->up->state.store(1, std::memory_order_release);
                j->up.reset();
            } else {
                j->pipe = p;
                j->cached = is_in_file;
                if (is_in_file && !is_stream_out(j->rec)) g_built_ahead.push_back(j);
            }
        }
        if (unused) vkDestroyPipeline(vkdev(), unused, nullptr);
        if (unused) release_stand_ins_after_batch();
        if (boosted) set_compile_thread_priority();
        g_cv.notify_all();
    }
}

// The summary line every 30 s: what was deferred, built at the draw and built in the background since the last one (session totals in brackets).
void log_summary_locked() {
    struct Snap { uint64_t deferred = 0, linked = 0, whole_draw = 0, whole_bg = 0, parts_bg = 0, upgrades = 0; };
    static Snap last;
    const GplStats g = gpl_stats();
    Snap now;
    now.deferred = g.draws_deferred;
    now.linked = g.linked;
    now.whole_draw = pipelines_built_at_draw();
    now.whole_bg = g_stats.built;
    now.parts_bg = g.parts_ahead;
    now.upgrades = g.upgrades_done;
    size_t waiting = 0;
    for (const auto& j : g_rec_jobs)
        if (j && j->state <= 1) ++waiting;
    auto d = [](uint64_t a, uint64_t b) { return static_cast<unsigned long long>(a - b); };
    auto u = [](uint64_t a) { return static_cast<unsigned long long>(a); };
    NXLOG_I("nvn.pipe", "pipelines, last 30 s (session): draws deferred %llu (%llu), linked at the draw %llu (%llu), built whole at the draw %llu (%llu); "
                        "background builds %llu (%llu): whole %llu, parts %llu, upgrades %llu; keys known %zu (%llu from the file, %llu new), %zu still to build",
            d(now.deferred, last.deferred), u(now.deferred), d(now.linked, last.linked), u(now.linked), d(now.whole_draw, last.whole_draw), u(now.whole_draw),
            d(now.whole_bg + now.parts_bg + now.upgrades, last.whole_bg + last.parts_bg + last.upgrades), u(now.whole_bg + now.parts_bg + now.upgrades),
            d(now.whole_bg, last.whole_bg), d(now.parts_bg, last.parts_bg), d(now.upgrades, last.upgrades), g_recs.size(), u(g_stats.loaded), u(g_stats.recorded),
            waiting);
    last = now;
}

// Pipelines loaded ahead that no draw took, once the game has given their programs back. They are loaded again when it sets them again.
void release_unused_locked(std::vector<VkPipeline>* unused) {
    if (!std::exchange(g_lost_programs, false)) return;
    std::erase_if(g_built_ahead, [&](const std::shared_ptr<Job>& j) {
        const bool is_taken = j->state != 2 || !j->pipe;
        if (is_taken) return true;
        if (can_be_drawn_locked(j->rec)) return false;
        unused->push_back(std::exchange(j->pipe, VK_NULL_HANDLE));
        j->state = 0;
        j->in_queue = j->promoted = j->boosted = false;
        j->builder = nullptr;
        ++g_stats.released;
        return true;
    });
}

void reporter_main() {
    log_set_thread_name("nvn-prewarm-log");
    std::unique_lock<std::mutex> lk(g_mu);
    uint64_t logged = 0;
    auto next_summary = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!g_stop) {
        g_cv.wait_for(lk, std::chrono::seconds(2), [] { return g_stop; });
        if (g_stop) break;
        std::vector<VkPipeline> unused;
        release_unused_locked(&unused);
        lk.unlock();
        for (VkPipeline pipe : unused) vkDestroyPipeline(vkdev(), pipe, nullptr);
        lk.lock();
        const auto now_tp = std::chrono::steady_clock::now();
        const uint64_t sig = g_stats.recorded + g_stats.queued * 3 + g_stats.built * 5 + g_stats.taken * 7 + g_stats.waited * 11 + g_stats.claimed * 13 +
                             g_stats.linked_meanwhile * 17 + g_stats.promoted * 19;
        if (sig != logged) {                       // the process may end without a shutdown: say what the prewarm did while it runs
            logged = sig;
            NXLOG_I(kTag, "prewarm so far: %llu recorded, %llu loaded, %llu queued (%llu moved ahead), %llu built ahead (%llu failed), %llu taken by draws (%llu waited %.1f ms), "
                          "%llu linked from parts while building, %llu built by the draw itself, %llu draws left out for a frame while loading, %llu released unused",
                    static_cast<unsigned long long>(g_stats.recorded), static_cast<unsigned long long>(g_stats.loaded), static_cast<unsigned long long>(g_stats.queued),
                    static_cast<unsigned long long>(g_stats.promoted), static_cast<unsigned long long>(g_stats.built), static_cast<unsigned long long>(g_stats.failed),
                    static_cast<unsigned long long>(g_stats.taken), static_cast<unsigned long long>(g_stats.waited), g_stats.wait_ms,
                    static_cast<unsigned long long>(g_stats.linked_meanwhile), static_cast<unsigned long long>(g_stats.claimed),
                    static_cast<unsigned long long>(g_stats.skipped), static_cast<unsigned long long>(g_stats.released));
        }
        gpl_progress_log();
        if (now_tp >= next_summary) {
            next_summary += std::chrono::seconds(30);
            log_summary_locked();
            shader_cache().release_untaken();
        }
        const bool drained = g_urgent.empty() && g_queue.empty() && g_building == 0;
        if (drained && g_stand_ins_held) {
            g_stand_ins_held = false;
            lk.unlock();
            const bool released = release_stand_ins();
            lk.lock();
            g_stand_ins_held = g_stand_ins_held || !released;
        }
    }
}

}  // namespace

std::shared_lock<std::shared_mutex> use_stand_in_shaders() { return std::shared_lock<std::shared_mutex>(g_stand_ins_mu); }

void prewarm_init() {
    // Read [nvn] gpl before anything is queued. It used to be consulted lazily by the first draw, which is after the prewarm has
    // already queued every recorded key: on a machine that dies during the first-frame pipeline batch, the "pipeline libraries off"
    // line never appeared and the switch looked ignored (#154). One call here, and the choice is in the log at boot.
    gpl_active();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_inited) return;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_inited) return;
        g_inited = true;
        g_stop = false;
        g_enabled = config_get_bool("nvn", "prewarm", true);
        g_path = config_get_str("nvn", "pipeline_keys", "pipeline_keys.bin");
        if (!g_enabled || g_path.empty()) {
            g_enabled = false;
            return;
        }
        load_file();
        // [nvn] prewarm_boot = false: a key waits until the game sets one of its shaders (the old behaviour)
        const bool boot = config_get_bool("nvn", "prewarm_boot", true);
        g_rec_jobs.resize(g_recs.size());
        for (size_t i = 0; i < g_recs.size(); ++i) {
            auto j = std::make_shared<Job>();
            j->rec = g_recs[i];
            j->digest = digest_of(find_asked(j->rec));
            g_rec_jobs[i] = j;
            g_jobs[j->digest].push_back(j);
            j->cached = pipeline_is_cached(file_key_of(j->rec));
            if (boot && !j->cached) {
                j->in_queue = true;
                g_queue.push_back(j);
            }
        }
        g_stats.queued = g_queue.size();
        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        const int64_t want = config_get_int("nvn", "prewarm_threads", std::clamp<int64_t>(hw / 4, 2, 4));
        const int64_t workers = std::max<int64_t>(1, want);
        for (int64_t i = 0; i < workers; ++i) g_workers.emplace_back(worker_main, i == 0 && workers > 1 ? Work::OnlyUrgent : Work::Background);
        g_reporter = std::thread(reporter_main);
        NXLOG_I(kTag, "prewarm: %zu recorded pipelines from %s, %zu worker threads; %zu are not in the cache file and are compiled now", g_recs.size(), g_path.c_str(),
                g_workers.size(), g_queue.size());
    }
}

uint64_t prewarm_records_in_file() {
    std::ifstream file(config_get_str("nvn", "pipeline_keys", "pipeline_keys.bin"), std::ios::binary);
    file.seekg(16);
    std::unordered_set<uint64_t> digests;                    // as load_file(): the file has some keys more than once
    Rec r;
    while (digests.size() < kMaxRecords && file.read(reinterpret_cast<char*>(&r), sizeof r)) {
        normalise_xfb(r);
        digests.insert(digest_of(find_asked(r)));
    }
    return digests.size();
}

nxrt::nvn::PipelinePrepareResult prewarm_finish(const std::function<bool(uint64_t done, uint64_t total)>& progress) {
    nxrt::nvn::PipelinePrepareResult result;
    if (!pipeline_cache_is_written()) return result;
    prewarm_init();
    const auto started = std::chrono::steady_clock::now();
    uint64_t built_before = 0, failed_before = 0;
    std::vector<std::thread> helpers;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        result.total = g_queue.size() + static_cast<size_t>(g_building);
        if (!g_enabled || result.total == 0) return result;
        built_before = g_stats.built;
        failed_before = g_stats.failed;
        const int hw = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
        result.threads = static_cast<int>(std::min<uint64_t>(static_cast<uint64_t>(std::max(1, hw - 2)), result.total));
        g_release_every.store(std::max(128u, 32u * static_cast<uint32_t>(result.threads)), std::memory_order_relaxed);
        for (int i = 0; i < result.threads; ++i) helpers.emplace_back(worker_main, Work::UntilEmpty);
    }
    for (;;) {
        uint64_t left = 0;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            const auto all_done = [] { return g_queue.empty() && g_building == 0; };
            if (g_cv.wait_for(lk, std::chrono::milliseconds(8), all_done)) break;
            left = g_queue.size() + static_cast<size_t>(g_building);
        }
        const bool go_on = !progress || progress(result.total - std::min(left, result.total), result.total);
        if (go_on) continue;
        result.cancelled = true;
        std::lock_guard<std::mutex> lk(g_mu);
        g_queue.clear();                        // what is under way is finished and kept
        publish_backlog_locked();
        break;
    }
    for (std::thread& helper : helpers) helper.join();
    g_release_every.store(128, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(g_mu);
    result.built = g_stats.built - built_before;
    result.failed = g_stats.failed - failed_before;
    result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    return result;
}

uint64_t graphics_file_key(const GraphicsKey& key) {
    Rec rec;
    fill_rec(key, &rec);
    uint64_t digest = digest_of(rec);
    for (const ShaderInfo* stage : key.tess)
        if (stage) digest = (digest ^ parse_hash(stage->hash)) * 1099511628211ull;
    for (uint64_t binding = 0; binding < std::size(key.binding_divisor); ++binding) {
        const uint64_t divisor = key.binding_divisor[binding];
        if (divisor) digest = (digest ^ (divisor << 32 | binding)) * 1099511628211ull;
    }
    return pipeline_file_key('W', {digest});
}

uint64_t compute_file_key(const ShaderInfo* shader) { return pipeline_file_key('C', {parse_hash(shader->hash)}); }

void prewarm_record(const GraphicsKey& key) {
    Rec r;
    if (!rec_of(key, &r)) return;                               // the record has no room for tessellation stages
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_enabled) return;
    if (g_recs.size() >= kMaxRecords || !g_digests.insert(digest_of(r)).second) return;
    g_recs.push_back(r);
    g_rec_jobs.push_back(nullptr);                              // built or linked at its draw this session
    ++g_stats.recorded;
    append_record(r);
}

size_t prewarm_program(const ShaderInfo* const stages[6]) {
    if (!stages || stages[3] || stages[4]) return 0;            // tessellated programs are not recorded
    prewarm_init();
    std::vector<std::shared_ptr<Job>> ahead;
    size_t recorded = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_enabled || g_stop) return 0;
        // The game may draw with these shaders soon: every recorded key it can use now goes first in line. A key in the cache file waits until the
        // game has the programs to draw it. A command buffer uses a program in the frame that draws with it, which is too late for a load.
        const ProgramShaders program = find_program_shaders(stages);
        if (program == ProgramShaders{}) return 0;
        add_program_locked(program);
        for (const uint64_t hash : program)
            if (hash) g_set_shaders.insert(hash);
        for (int i = 0; i < 3; ++i) {
            if (!stages[i]) continue;
            auto range = g_by_any.equal_range(program[i]);
            for (auto it = range.first; it != range.second; ++it) {
                const std::shared_ptr<Job>& j = g_rec_jobs[it->second];
                if (!j || !uses_only(j->rec, g_set_shaders)) continue;
                ++recorded;
                if (j->state != 0 || j->promoted) continue;
                const bool waits_for_program = j->cached && !can_be_drawn_locked(j->rec);
                if (waits_for_program) continue;
                j->promoted = true;
                if (!j->in_queue) {
                    j->in_queue = true;
                    ++g_stats.queued;
                }
                ++g_stats.promoted;
                if (j->cached) {
                    g_urgent.push_back(j);
                    continue;
                }
                g_queue.push_front(j);
                ahead.push_back(j);
            }
        }
    }
    g_cv.notify_all();
    if (ahead.empty()) return recorded;
    for (const auto& j : ahead) queue_parts(j);                 // outside g_mu: the pipeline-library side takes its own lock
    return recorded;
}

void prewarm_program_bound(const ShaderInfo* const stages[6]) {
    if (stages && stages[5]) prewarm_compute(stages[5]);
}

void prewarm_program_gone(const ShaderInfo* const stages[6]) {
    if (stages[3] || stages[4]) return;                         // as in prewarm_program()
    std::lock_guard<std::mutex> lk(g_mu);
    remove_program_locked(find_program_shaders(stages));
}

void prewarm_compute(const ShaderInfo* shader) {
    auto j = std::make_shared<Job>();
    j->compute = shader;
    j->cached = pipeline_is_cached(compute_file_key(shader));
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_enabled || g_stop || g_workers.empty()) return;
        (j->cached ? g_urgent : g_queue).push_front(j);
    }
    g_cv.notify_all();
}

PrewarmResult prewarm_take(const GraphicsKey& key, VkPipeline* out, const std::function<bool()>& can_link, const std::function<bool()>& may_skip,
                           std::shared_ptr<PipeUpgrade>* later) {
    Rec want;
    if (!rec_of(key, &want)) return PrewarmResult::None;
    const uint64_t digest = digest_of(want);
    std::unique_lock<std::mutex> lk(g_mu);
    if (!g_enabled) return PrewarmResult::None;
    std::shared_ptr<Job> j;
    {
        auto it = g_jobs.find(digest);
        if (it == g_jobs.end()) return PrewarmResult::None;
        for (const auto& e : it->second) {
            const Rec asked = find_asked(e->rec);
            if (std::memcmp(&asked, &want, sizeof want) == 0) { j = e; break; }
        }
    }
    if (!j) return PrewarmResult::None;
    bool asked = false;
    for (;;) {
        if (j->state == 2) {
            erase_job_locked(j);
            if (!j->pipe) return PrewarmResult::None;            // the build failed: the draw tries itself
            *out = j->pipe;
            j->pipe = VK_NULL_HANDLE;
            ++g_stats.taken;
            return PrewarmResult::Ready;
        }
        if (j->state == 3 || g_stop) return PrewarmResult::None;
        if (!asked && !j->cached && can_link && later) {                       // queued or building: can the draw link it from its parts now?
            asked = true;
            lk.unlock();
            const bool link = can_link();                        // takes the module and pipeline-library locks
            lk.lock();
            if (j->state == 2 || j->state == 3) continue;
            if (link) {
                j->up = std::make_shared<PipeUpgrade>();
                *later = j->up;
                erase_job_locked(j);
                ++g_stats.linked_meanwhile;
                return PrewarmResult::None;
            }
        }
        if (may_skip()) {
            lend_speed_locked(j);
            ++g_stats.skipped;
            return PrewarmResult::Loading;
        }
        if (j->state == 0 && !j->cached) {                       // still queued: make it here instead of behind the others
            j->state = 3;
            erase_job_locked(j);
            ++g_stats.claimed;
            return PrewarmResult::None;
        }
        lend_speed_locked(j);
        const auto t0 = std::chrono::steady_clock::now();
        {
            NXFT("prewarm.wait");
            g_cv.wait(lk, [&] { return j->state == 2 || g_stop; });
        }
        g_stats.wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++g_stats.waited;
    }
}

// [nvn] spv_hot: the words a shader was built with changed under the running game, so the pipelines of the key file (and the parts built
// ahead from stand-in shaders) were made from words that no longer exist. None of them is taken this run: the draws build what they need
// from the files as they are now.
void prewarm_hot_disable() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_enabled = false;
}

void prewarm_shutdown() {
    std::vector<std::thread> workers;
    std::thread reporter;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_inited) return;
        g_stop = true;
        workers.swap(g_workers);
        reporter = std::move(g_reporter);
        g_queue.clear();
        g_urgent.clear();
        publish_backlog_locked();
    }
    g_cv.notify_all();
    for (auto& t : workers) t.join();
    if (reporter.joinable()) reporter.join();
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& [h, vec] : g_jobs)
        for (auto& j : vec)
            if (j->state == 2 && j->pipe) vkDestroyPipeline(vkdev(), j->pipe, nullptr);     // built and never used
    g_jobs.clear();
    g_built_ahead.clear();
    g_programs.clear();
    g_lone_shaders.clear();
    NXLOG_I(kTag, "prewarm: %llu recorded, %llu loaded, %llu queued, %llu built ahead (%llu failed), %llu taken (%llu waited %.1f ms), %llu linked from parts while building, "
                  "%llu taken over by a draw",
            static_cast<unsigned long long>(g_stats.recorded), static_cast<unsigned long long>(g_stats.loaded), static_cast<unsigned long long>(g_stats.queued),
            static_cast<unsigned long long>(g_stats.built), static_cast<unsigned long long>(g_stats.failed), static_cast<unsigned long long>(g_stats.taken),
            static_cast<unsigned long long>(g_stats.waited), g_stats.wait_ms, static_cast<unsigned long long>(g_stats.linked_meanwhile),
            static_cast<unsigned long long>(g_stats.claimed));
    g_inited = false;
    g_stats = PrewarmStats{};
    g_recs.clear();
    g_rec_jobs.clear();
    g_by_any.clear();
    g_digests.clear();
}

PrewarmStats prewarm_stats() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_stats;
}

// A device loss or a freeze report should say whether the prewarm was still building. #32 lost the device 40 s into a
// boss fight, right while the workers had 6242 pipeline parts to build, and nothing in the report could show that - it
// only showed the driver stack. This line goes into both dumps through diag_add_report().
static std::string prewarm_report() {
    const PrewarmStats s = prewarm_stats();
    const uint64_t done = s.built + s.claimed;
    const uint64_t outstanding = s.queued > done ? s.queued - done : 0;
    char buf[320];
    std::snprintf(buf, sizeof buf,
                  "pipeline prewarm: %llu queued, %llu built ahead (%llu failed), %llu taken by draws, %llu built by the draw,"
                  " %llu still outstanding%s\n",
                  static_cast<unsigned long long>(s.queued), static_cast<unsigned long long>(s.built),
                  static_cast<unsigned long long>(s.failed), static_cast<unsigned long long>(s.taken),
                  static_cast<unsigned long long>(s.claimed), static_cast<unsigned long long>(outstanding),
                  outstanding ? " (the workers were still building when this was written)" : "");
    return buf;
}
const bool prewarm_report_registered = (diag_add_report(prewarm_report), true);

// The game set a program's shaders: its recorded pipelines go first in line. Programs with both a vertex and a fragment shader also get
// their shader parts queued by the pipeline-library side when the key file has nothing for them.
void prewarm_program_shaders(const ShaderInfo* const stages[6]) {
    const size_t recorded = prewarm_program(stages);
    gpl_program(stages, recorded != 0);
    // one that is not in the file yet waits until a command buffer uses it: the game sets shaders that take the driver half a minute, unused
    const bool is_cached_compute = stages && stages[5] && pipeline_is_cached(compute_file_key(stages[5]));
    if (is_cached_compute) prewarm_compute(stages[5]);
}

// Gauges (nxrt/gauge.h). The callbacks take g_mu; they are removed before the containers they read are destroyed.
namespace {
struct PrewarmGauges {
    PrewarmGauges() {
        nxrt::gauge_register("nvn.prewarm.records", [] {
            std::lock_guard<std::mutex> lk(g_mu);
            return static_cast<int64_t>(g_recs.size());
        });
        nxrt::gauge_register("nvn.prewarm.records.bytes", [] {
            std::lock_guard<std::mutex> lk(g_mu);
            return static_cast<int64_t>(g_recs.size() * sizeof(Rec));
        });
        nxrt::gauge_register("nvn.prewarm.digests", [] {
            std::lock_guard<std::mutex> lk(g_mu);
            return static_cast<int64_t>(g_digests.size());
        });
        nxrt::gauge_register("nvn.prewarm.queue", [] {
            std::lock_guard<std::mutex> lk(g_mu);
            return static_cast<int64_t>(g_queue.size());
        });
        nxrt::gauge_register("nvn.prewarm.jobs", [] {
            std::lock_guard<std::mutex> lk(g_mu);
            return static_cast<int64_t>(g_jobs.size());
        });
    }
    ~PrewarmGauges() {
        for (const char* n : {"nvn.prewarm.records", "nvn.prewarm.records.bytes", "nvn.prewarm.digests", "nvn.prewarm.queue", "nvn.prewarm.jobs"})
            nxrt::gauge_unregister(n);
    }
};
PrewarmGauges g_prewarm_gauges;
}  // namespace

}  // namespace nxrt::nvn::be::gpu
