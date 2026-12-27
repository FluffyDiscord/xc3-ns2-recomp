// SPDX-License-Identifier: GPL-3.0-or-later
// NVNdevice, NVNqueue, NVNsync, NVNevent and NVNwindow (S4d). These are heavy objects: Initialize creates the host
// object (nvn_core.h) and binds it to the guest object (GuestHeader); Finalize unbinds it. Every function checks that the
// guest object is ours (host_of) and answers 0 / null / NATIVE_ERROR when it is not. Anything that touches the GPU goes
// through nvn_gpu.h only.
//
// Not registered here, on purpose:
//   nvnDeviceGetProcAddress        already implemented by nvn_loader.cpp (device_get_proc_address).
//   nvnEventWait                   not in nvn_table.inc.
//   nvnEventSetDebugLabel          not in nvn_table.inc.
//
// Signatures without an entry in sigs.txt (the table has '?'), assumed here and not checked by NVN_REG:
//   ptrdiff_t nvnEventGetMemoryOffset(const NVNevent*)          (mirrors nvnEventBuilderGetMemoryOffset in api_builders.cpp)
//   int nvnWindowGetNumTextures(const NVNwindow*)
//   int nvnWindowGetNumActiveTextures(const NVNwindow*)
//   void nvnWindowSetNumActiveTextures(NVNwindow*, int)
//   void nvnSetExternalDebuggerEnabledNVX(NVNboolean)            (no-op)
// NVN2 entry points with no NVN1 signature, answered as the NVN2 driver does (sdk addresses of its functions):
//   const NVNmemoryPool* nvnEventGetMemoryPool(const NVNevent*)                                    (0x5E0DA0)
//   int nvnSyncCreateGLSync(const NVNsync*, uint64_t* gl_sync)                                     (0x5EDDE0)
//   NVNboolean nvnSyncInitializeFromFencedGLSync(NVNsync*, NVNdevice*, int gl_sync, int* status)   (0x5EDD00)
// The GL sync pair is GL interop: no GL context exists behind this back end, so both give the driver's answer for a missing GL.
//
// Layouts and enum values are those of the NVN header (third_party/nvn/nvn.h). Event signal mode WRITE is the header's
// NVN_EVENT_SIGNAL_MODE_WRITE. Constants used by the device info table: nvn_device_info.inc.
#include <atomic>
#include <chrono>
#include <cstring>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/extras.h"
#include "nxrt/game.h"
#include "nxrt/movie_vdec.h"
#include "nvn_abi.h"
#include "nvn_cmd.h"
#include "nvn_gpu.h"
#include "nvn_gpu_internal.h"
#include "nvn_replay_ahead.h"
#include "nvn_impl.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/nvn_backend.h"

namespace nxrt::nvn {
namespace be::gpu { bool mirror_capture_on(); }
namespace {

constexpr const char* kTag = "nvn";

// Live counts (nxrt/gauge.h): an object counts from its Initialize to its Finalize (or to an Initialize over it). A window also holds up to 4
// swapchain textures, counted in window_textures.
nxrt::GaugeCounter g_syncs("nvn.syncs");
nxrt::GaugeCounter g_windows("nvn.windows");
nxrt::GaugeCounter g_window_textures("nvn.window_textures");
void window_gone(const be::Window* w) {
    g_windows.sub(1);
    g_window_textures.sub(static_cast<int64_t>(w->textures.size()));
}

// Unknown command handles seen by nvnQueueSubmitCommands; a warning is logged for the first and then every 100th.
std::atomic<uint64_t> g_unknown_handles{0};

void note_unknown_handle(NVNcommandHandle handle, int count) {
    const uint64_t n = g_unknown_handles.fetch_add(1);
    if (n % 100 == 0)
        NXLOG_W(kTag, "nvnQueueSubmitCommands: unknown handle 0x%llx (count %d) skipped; %llu unknown so far",
                static_cast<unsigned long long>(handle), count, static_cast<unsigned long long>(n + 1));
}

// ---- device -------------------------------------------------------------------------------------------------------------
int device_info_value(int info) {
    switch (info) {
#define NVN_DEVICE_INFO_VALUE(name, value) case name: return value;
#include "nvn_device_info.inc"
#undef NVN_DEVICE_INFO_VALUE
        default: return 0;
    }
}

NVNboolean nvnDeviceInitialize(NVNdevice* device, const NVNdeviceBuilder* builder) {
    if (!device) return 0;
    const DeviceBuilderInfo info = builder ? decode(builder) : DeviceBuilderInfo{};
    auto* dev = new be::Device();
    dev->flags = info.flags;
    be::bind_guest(device, dev);
    return 1;
}

void nvnDeviceFinalize(NVNdevice* device) {
    if (!be::host_of<be::Device>(device)) return;
    be::unbind_guest(device);
}

void nvnDeviceSetDebugLabel(NVNdevice*, const char*) {}

// NVN 55 debugging calls the game asks for by name and never makes (signatures assumed from their names): accepted, nothing to do.
void nvnDeviceSetAutomaticCheckpointsEnable(NVNdevice*, NVNboolean) {}
void nvnDeviceSetAutomaticCheckpointsMask(NVNdevice*, uint32_t) {}
void nvnDeviceSetAutomaticCheckpointsSamplingInterval(NVNdevice*, uint32_t) {}
void nvnDeviceSetAutomaticCheckpointsByDebugGroup(NVNdevice*, NVNboolean) {}
void nvnDeviceSetCheckpointCallStacksEnable(NVNdevice*, NVNboolean) {}
void nvnDeviceSetCheckpointMaxCallStacksDepth(NVNdevice*, int) {}

// NVN2-only queries 0x62..0xA9 (no names known): the constants of the 231.40 driver (NintendoSDK 22.2, Fortune's Weave's sdk, the
// nvnDeviceGetInteger switch at sdk 0x655220). 0 where that driver reads a device field. 0x85 = 32: texture ids the DLSS network
// reserves. The 231.30 driver's values were never read, so older drivers keep answering 0 here.
constexpr int kNvn2InfoFrom0x62[] = {
    0,       256,     16,     65535,  65535,      256,    1,  16,   16,  16,     1,    1,   1,       256, 0,    16,   // 0x62
    8,       16,      32,     31,     0x20000000, 0x1000000, 0x1000000, 0x40000000, 32, 1, 64, 0, 1,   0x7FFFFFFF, 32, 32,   // 0x72
    4194303, 512,     256,    32,     16383,      0,      8,  0,    0,   4,      256,  16,  0,       1,   31,   0,    // 0x82
    64,      1,       58368,  0,      0,          256,    262144, 0, 0,  0,      201,  14,  201,     20,  163840, 8, // 0x92
    4,       256,     256,    4,      65536,      201,    5,  1,                                                    // 0xA2
};
static_assert(sizeof kNvn2InfoFrom0x62 / sizeof(int) == 0xAA - 0x62);

void nvnDeviceGetInteger(const NVNdevice* device, NVNdeviceInfo info, int* out) {
    if (!out) return;
    (void)device;   // the values do not depend on the device (the game asks before and after nvnDeviceInitialize)
    if (game::info().platform == game::Platform::Switch2) {
        // NVN2 (Switch 2 SDK 20.5, docs/nvn2_abi.md section 1): the values that differ from NVN1; the rest keep NVN1's numbering. The
        // driver is the game's own (game::Info nvn_api_minor): 231.40 loads shader binaries up to 201.20, 231.30 up to 201.17.
        const int minor = game::info().nvn_api_minor;
        switch (static_cast<int>(info)) {
            case 0x00: *out = 231; return;          // API_MAJOR_VERSION
            case 0x01: *out = minor; return;        // API_MINOR_VERSION
            case 0x06: *out = 32; return;           // VERTEX_BUFFER_BINDINGS
            case 0x0E: *out = 32; return;           // VERTEX_ATTRIBUTES
            case 0x1A: *out = 0x4000; return;       // SHADER_SCRATCH_MEMORY_GRANULARITY
            case 0x1C: case 0x1F: *out = 1024; return;
            case 0x20: *out = 0x7FFFFFFF; return;   // MAX_COMPUTE_DISPATCH_WORK_GROUPS_X
            case 0x2C: *out = 16; return;           // MAX_TEXTURE_LEVELS
            case 0x2E: case 0x2F: *out = 201; return;   // GLSLC max/min supported GPU code major
            case 0x30: *out = minor >= 40 ? 20 : 17; return;   // GLSLC max supported GPU code minor
            case 0x31: *out = 0; return;            // GLSLC min supported GPU code minor
            case 0x4E: *out = 2048; return;         // SHADER_CODE_MEMORY_POOL_PADDING_SIZE
            case 0x5A: *out = 0; return;            // SUPPORTS_DEBUG_LAYER
            default: break;
        }
        const int i = static_cast<int>(info);
        if (i >= 0x62 && i <= 0xA9) {
            *out = minor >= 40 ? kNvn2InfoFrom0x62[i - 0x62] : 0;
            return;
        }
    }
    *out = device_info_value(static_cast<int>(info));
}

uint64_t nvnDeviceGetCurrentTimestampInNanoseconds(const NVNdevice* device) {
    return be::host_of<be::Device>(device) ? be::gpu::timestamp_ns() : 0;
}

void nvnDeviceSetIntermediateShaderCache(NVNdevice*, int) {}

NVNtextureHandle nvnDeviceGetTextureHandle(const NVNdevice* device, int texture_id, int sampler_id) {
    if (!be::host_of<be::Device>(device)) return 0;
    return be::make_texture_handle(static_cast<uint32_t>(texture_id), static_cast<uint32_t>(sampler_id));
}

NVNtextureHandle nvnDeviceGetTexelFetchHandle(const NVNdevice* device, int texture_id) {
    if (!be::host_of<be::Device>(device)) return 0;
    return be::make_texture_handle(static_cast<uint32_t>(texture_id), 0);
}

NVNimageHandle nvnDeviceGetImageHandle(const NVNdevice* device, int texture_id) {
    if (!be::host_of<be::Device>(device)) return 0;
    return static_cast<uint64_t>(static_cast<uint32_t>(texture_id));
}

void nvnDeviceInstallDebugCallback(NVNdevice*, PFNNVNDEBUGCALLBACKPROC, void*, NVNboolean) {}

NVNdebugDomainId nvnDeviceGenerateDebugDomainId(const NVNdevice* device, const char*) {
    be::Device* dev = be::host_of<be::Device>(device);
    return dev ? static_cast<NVNdebugDomainId>(dev->debug_domain.fetch_add(1)) : 0;
}

void nvnDeviceSetWindowOriginMode(NVNdevice* device, NVNwindowOriginMode mode) {
    if (be::Device* dev = be::host_of<be::Device>(device)) {
        dev->window_origin = static_cast<int>(mode);
        be::gpu::set_window_modes(dev->window_origin, dev->depth_mode);
    }
}

void nvnDeviceSetDepthMode(NVNdevice* device, NVNdepthMode mode) {
    if (be::Device* dev = be::host_of<be::Device>(device)) {
        dev->depth_mode = static_cast<int>(mode);
        be::gpu::set_window_modes(dev->window_origin, dev->depth_mode);
    }
}

NVNboolean nvnDeviceRegisterFastClearColor(NVNdevice* device, const float*, NVNformat) {
    return be::host_of<be::Device>(device) ? 1 : 0;
}

NVNboolean nvnDeviceRegisterFastClearColori(NVNdevice* device, const int*, NVNformat) {
    return be::host_of<be::Device>(device) ? 1 : 0;
}

NVNboolean nvnDeviceRegisterFastClearColorui(NVNdevice* device, const uint32_t*, NVNformat) {
    return be::host_of<be::Device>(device) ? 1 : 0;
}

NVNboolean nvnDeviceRegisterFastClearDepth(NVNdevice* device, float) {
    return be::host_of<be::Device>(device) ? 1 : 0;
}

NVNwindowOriginMode nvnDeviceGetWindowOriginMode(const NVNdevice* device) {
    const be::Device* dev = be::host_of<be::Device>(device);
    return static_cast<NVNwindowOriginMode>(dev ? dev->window_origin : NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT);
}

NVNdepthMode nvnDeviceGetDepthMode(const NVNdevice* device) {
    const be::Device* dev = be::host_of<be::Device>(device);
    return static_cast<NVNdepthMode>(dev ? dev->depth_mode : NVN_DEPTH_MODE_NEAR_IS_MINUS_W);
}

uint64_t nvnDeviceGetTimestampInNanoseconds(const NVNdevice* device, const NVNcounterData* counter) {
    if (!be::host_of<be::Device>(device) || !counter) return 0;
    return counter->timestamp;
}

void nvnDeviceApplyDeferredFinalizes(NVNdevice*, int) {}

// The handle table is global, so the device is not needed (and is not checked: a handle must not outlive the game's
// finalize because the device pointer it passed did not resolve).
void nvnDeviceFinalizeCommandHandle(NVNdevice*, NVNcommandHandle handle) {
    if (handle) be::handle_release(handle);
}

void nvnDeviceWalkDebugDatabase(const NVNdevice*, NVNdebugObjectType, PFNNVNWALKDEBUGDATABASECALLBACKPROC, void*) {}

NVNseparateTextureHandle nvnDeviceGetSeparateTextureHandle(const NVNdevice* device, int texture_id) {
    NVNseparateTextureHandle h{};
    if (be::host_of<be::Device>(device)) h.value = static_cast<uint64_t>(static_cast<uint32_t>(texture_id));
    return h;
}

NVNseparateSamplerHandle nvnDeviceGetSeparateSamplerHandle(const NVNdevice* device, int sampler_id) {
    NVNseparateSamplerHandle h{};
    if (be::host_of<be::Device>(device)) h.value = static_cast<uint64_t>(static_cast<uint32_t>(sampler_id));
    return h;
}

NVNboolean nvnDeviceIsExternalDebuggerAttached(const NVNdevice*) { return 0; }

// ---- queue --------------------------------------------------------------------------------------------------------------
NVNboolean nvnQueueInitialize(NVNqueue* queue, const NVNqueueBuilder* builder) {
    if (!queue) return 0;
    const QueueBuilderInfo info = builder ? decode(builder) : QueueBuilderInfo{};
    auto* q = new be::Queue();
    q->device = be::host_of<be::Device>(info.device);
    q->flags = info.flags;
    q->command_memory = info.command_memory;
    q->compute_memory = info.compute_memory;
    q->control_memory = info.control_memory;
    be::bind_guest(queue, q);
    return 1;
}

void nvnQueueFinalize(NVNqueue* queue) {
    if (!be::host_of<be::Queue>(queue)) return;
    be::gpu::finish();
    be::unbind_guest(queue);
}

// Lightweight 10-second breakdown of the presenting guest thread's NVN wall time (~100 ns/frame overhead).
struct GuestNvnProf {
    using clk = std::chrono::steady_clock;
    clk::time_point win_start{};
    clk::time_point last_present{};
    uint64_t frames = 0, submits = 0, syncs = 0, rec_lists = 0, rec_cmds = 0;
    int64_t frame_ns = 0, submit_ns = 0, present_ns = 0, acquire_ns = 0, sync_ns = 0, rec_ns = 0;
};
thread_local GuestNvnProf t_gprof;

}  // namespace

void gprof_note_recording(int64_t elapsed_ns, uint32_t cmds) {
    t_gprof.rec_ns += elapsed_ns;
    ++t_gprof.rec_lists;
    t_gprof.rec_cmds += cmds;
}

namespace {

void nvnQueueSetDebugLabel(NVNqueue*, const char*) {}

void nvnQueueSubmitCommands(NVNqueue* queue, int count, const NVNcommandHandle* handles) {
    if (!be::host_of<be::Queue>(queue)) return;
    const auto t0 = GuestNvnProf::clk::now();
    std::vector<be::Ref<be::CmdList>> lists;
    if (handles && count > 0) {
        lists.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            be::Ref<be::CmdList> list = be::handle_lookup(handles[i]);
            if (list) lists.push_back(std::move(list));
            else note_unknown_handle(handles[i], count);
        }
    }
    be::note_submitted_lists(lists);
    be::host_of<be::Queue>(queue)->last_serial.store(be::gpu::submit(lists));
    t_gprof.submit_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(GuestNvnProf::clk::now() - t0).count();
    ++t_gprof.submits;
}

void nvnQueueFlush(NVNqueue* queue) {
    if (!be::host_of<be::Queue>(queue)) return;
    be::gpu::flush();
}

void nvnQueueFinish(NVNqueue* queue) {
    if (!be::host_of<be::Queue>(queue)) return;
    be::gpu::finish();
}

// NVN2 sync scope, as the console's driver (nxnative-penis6 df973df30f, fb9f2a2029): an acquire sync waits for the work before the texture's
// own last present, not for everything submitted, and a queue's fence covers that queue's submissions. Waiting for all of it made Mario Kart
// World's main thread wait out each frame's GPU work before starting the next. NVN1 keeps the older answer.
bool nvn2_sync_scope() {
    // [nvn] sync_scope (default on for Switch 2): off arms queue fences and window-acquire syncs with the newest serial of every queue
    // (the Switch 1 behaviour) instead of the queue's own last submission / the slot's last present. Correct but slower for XC3 NS2.
    static const bool on = game::info().platform == game::Platform::Switch2 && nxrt::config_get_bool("nvn", "sync_scope", true);
    return on;
}

// Shared by nvnWindowAcquireTexture and nvnQueueAcquireTexture (the queue variant passes no sync object).
NVNwindowAcquireTextureResult acquire_texture(be::Window* w, NVNsync* sync, int* index) {
    if (!w) return NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_NATIVE_ERROR;
    const auto t0 = GuestNvnProf::clk::now();
    int slot = 0;
    uint64_t slot_serial = 0;
    {
        std::lock_guard<std::mutex> lk(w->lock);
        const int total = static_cast<int>(w->textures.size());
        const int n = (w->active > 0 && w->active < total) ? w->active : total;
        if (n <= 0) return NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_NATIVE_ERROR;
        slot = w->next_acquire % n;
        w->next_acquire = slot + 1;
        if (slot < 4) slot_serial = w->present_serial[slot].load();
    }
    // Wait until the GPU has finished the previous frame that used this swapchain slot before returning
    // it to the game (matching the Switch/Switch 2 display compositor releasing the buffer). Games with
    // double-buffered per-frame constant/vertex rings (such as XC3) begin overwriting the slot's ring
    // immediately after nvnWindowAcquireTexture returns and only wait on the acquire sync right before
    // submitting; returning early lets the CPU overwrite live GPU UBOs/VBs in flight.
    // Release w->lock first because present_on_render_thread() acquires w->lock while completing the slot.
    // [nvn] acquire_wait = auto | on | off. auto skips the wait while mirror_capture is on (submissions own their bytes; the wait only cost fps).
    static const bool wait_on = [] {
        const std::string v = nxrt::config_get_str("nvn", "acquire_wait", "auto");
        const bool on = v == "auto" ? !be::gpu::mirror_capture_on() : nxrt::config_get_bool("nvn", "acquire_wait", true);
        NXLOG_I(kTag, "acquire_wait: %s ([nvn] acquire_wait = %s)", on ? "on (an acquire waits for the slot's last frame)" : "off (mirror_capture holds the bytes)",
                v.c_str());
        return on;
    }();
    if (slot_serial && wait_on) be::gpu::wait_serial(slot_serial, UINT64_MAX);
    if (index) *index = slot;
    if (be::Sync* s = be::host_of<be::Sync>(sync)) {
        const uint64_t ser = nvn2_sync_scope() ? slot_serial : be::gpu::last_serial();
        s->serial.store(ser);
        s->armed.store(true);
    }
    t_gprof.acquire_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(GuestNvnProf::clk::now() - t0).count();
    return NVN_WINDOW_ACQUIRE_TEXTURE_RESULT_SUCCESS;
}

void nvnQueuePresentTexture(NVNqueue* queue, NVNwindow* window, int index) {
    if (!be::host_of<be::Queue>(queue)) return;
    be::Window* w = be::host_of<be::Window>(window);
    if (!w) return;
    if (index < 0 || index >= static_cast<int>(w->textures.size())) {
        NXLOG_W(kTag, "nvnQueuePresentTexture: index %d is not one of the %zu window textures; not presented", index, w->textures.size());
        return;
    }
    const auto t0 = GuestNvnProf::clk::now();
    if (index < 4) w->present_serial[index].store(be::gpu::last_serial());
    // A movie's pictures are handed over here, on the presenting guest thread, so the player's events are signalled from guest code
    // as the console does (media::movie_tick_guest).
    media::movie_tick_guest(abi::current_ctx());
    note_guest_present();
    be::gpu::present(w, index);
    const auto t1 = GuestNvnProf::clk::now();
    t_gprof.present_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
    if (t_gprof.last_present != GuestNvnProf::clk::time_point{}) {
        t_gprof.frame_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t_gprof.last_present).count();
        ++t_gprof.frames;
    } else {
        t_gprof.win_start = t1;
    }
    t_gprof.last_present = t1;
    if (t_gprof.frames >= 10 && t1 - t_gprof.win_start >= std::chrono::seconds(10)) {
        const double inv = 1.0 / (static_cast<double>(t_gprof.frames) * 1e6);
        const double fms = t_gprof.frame_ns * inv;
        const double sms = t_gprof.submit_ns * inv;
        const double pms = t_gprof.present_ns * inv;
        const double ams = t_gprof.acquire_ns * inv;
        const double yms = t_gprof.sync_ns * inv;
        const double rms = t_gprof.rec_ns * inv;
        const double oms = fms - sms - pms - ams - yms;
        NXLOG_I("nvn.gprof", "%llu frames (mean %.2f ms = %.1f fps): submit %.2f (%.1f/f), present %.2f, acquire %.2f, sync %.2f (%.1f/f), rec %.2f (%.1f lists, %.0f cmds/f), guest_other %.2f ms/frame",
                static_cast<unsigned long long>(t_gprof.frames), fms, fms > 0.0 ? 1000.0 / fms : 0.0,
                sms, static_cast<double>(t_gprof.submits) / static_cast<double>(t_gprof.frames),
                pms, ams, yms, static_cast<double>(t_gprof.syncs) / static_cast<double>(t_gprof.frames),
                rms, static_cast<double>(t_gprof.rec_lists) / static_cast<double>(t_gprof.frames),
                static_cast<double>(t_gprof.rec_cmds) / static_cast<double>(t_gprof.frames), oms);
        t_gprof.win_start = t1;
        t_gprof.frames = t_gprof.submits = t_gprof.syncs = t_gprof.rec_lists = t_gprof.rec_cmds = 0;
        t_gprof.frame_ns = t_gprof.submit_ns = t_gprof.present_ns = t_gprof.acquire_ns = t_gprof.sync_ns = t_gprof.rec_ns = 0;
    }
}

NVNqueueAcquireTextureResult nvnQueueAcquireTexture(NVNqueue* queue, NVNwindow* window, int* index) {
    if (!be::host_of<be::Queue>(queue)) return NVN_QUEUE_ACQUIRE_TEXTURE_RESULT_NATIVE_ERROR;
    return static_cast<NVNqueueAcquireTextureResult>(acquire_texture(be::host_of<be::Window>(window), nullptr, index));
}

NVNqueueGetErrorResult nvnQueueGetError(NVNqueue*, NVNqueueErrorInfo*) {
    return NVN_QUEUE_GET_ERROR_RESULT_GPU_NO_ERROR;
}

size_t nvnQueueGetTotalCommandMemoryUsed(NVNqueue*) { return 0; }
size_t nvnQueueGetTotalControlMemoryUsed(NVNqueue*) { return 0; }
size_t nvnQueueGetTotalComputeMemoryUsed(NVNqueue*) { return 0; }
void nvnQueueResetMemoryUsageCounts(NVNqueue*) {}

void nvnQueueFenceSync(NVNqueue* queue, NVNsync* sync, NVNsyncCondition, int) {
    if (!be::host_of<be::Queue>(queue)) return;
    be::Sync* s = be::host_of<be::Sync>(sync);
    if (!s) return;
    // a serial of 0 reads as already signaled (see nvnSyncWait)
    s->serial.store(nvn2_sync_scope() ? be::host_of<be::Queue>(queue)->last_serial.load() : be::gpu::last_serial());
    s->armed.store(true);
}

// One GPU queue, in order: a later command already waits for an earlier one, so there is nothing to do.
NVNboolean nvnQueueWaitSync(NVNqueue* queue, const NVNsync* sync) {
    return be::host_of<be::Queue>(queue) && be::host_of<be::Sync>(sync) ? 1 : 0;
}

// ---- sync ---------------------------------------------------------------------------------------------------------------
NVNboolean nvnSyncInitialize(NVNsync* sync, NVNdevice*) {
    if (!sync) return 0;
    const bool was_live = be::host_of<be::Sync>(sync) != nullptr;   // initialised over a live sync: replaced, not added
    be::bind_guest(sync, new be::Sync());
    if (!was_live) g_syncs.add(1);
    return 1;
}

// GL interop (NVN2). The driver answers 4 (leaving *gl_sync alone) when it cannot export the sync, and false with *status = 4 when its
// GL interop interface is missing; here there is never a GL context.
constexpr int kGlSyncFailed = 4;
int nvnSyncCreateGLSync(const NVNsync*, uint64_t*) { return kGlSyncFailed; }
NVNboolean nvnSyncInitializeFromFencedGLSync(NVNsync*, NVNdevice*, int, int* status) {
    if (status) *status = kGlSyncFailed;
    return 0;
}

void nvnSyncFinalize(NVNsync* sync) {
    if (!be::host_of<be::Sync>(sync)) return;
    g_syncs.sub(1);
    be::unbind_guest(sync);
}

void nvnSyncSetDebugLabel(NVNsync*, const char*) {}

NVNsyncWaitResult nvnSyncWait(const NVNsync* sync, uint64_t timeout_ns) {
    const be::Sync* s = be::host_of<be::Sync>(sync);
    if (!s || !s->armed.load(std::memory_order_acquire)) return NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED;
    const uint64_t serial = s->serial.load(std::memory_order_acquire);
    if (serial == 0 || be::gpu::serial_done(serial)) return NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED;
    const auto t0 = GuestNvnProf::clk::now();
    const bool ok = be::gpu::wait_serial(serial, timeout_ns);
    t_gprof.sync_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(GuestNvnProf::clk::now() - t0).count();
    ++t_gprof.syncs;
    return ok ? NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED : NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED;
}

// ---- event --------------------------------------------------------------------------------------------------------------
// The 32-bit value of an event: a 4-byte aligned word inside the storage of its pool; null when there is none.
uint32_t* event_word(const be::Event* e) {
    if (!e || !e->pool || !e->pool->base || e->offset < 0 || e->offset % 4 != 0) return nullptr;
    if (static_cast<uint64_t>(e->offset) + 4 > e->pool->size) return nullptr;
    return reinterpret_cast<uint32_t*>(e->pool->base + e->offset);
}

NVNboolean nvnEventInitialize(NVNevent* event, const NVNeventBuilder* builder) {
    if (!event) return 0;
    const EventBuilderInfo info = builder ? decode(builder) : EventBuilderInfo{};
    auto* e = new be::Event();
    e->pool = be::host_of<be::MemoryPool>(info.pool);
    e->guest_pool = info.pool;
    e->offset = info.offset;
    be::bind_guest(event, e);
    return 1;
}

const NVNmemoryPool* nvnEventGetMemoryPool(const NVNevent* event) {
    const be::Event* e = be::host_of<be::Event>(event);
    return e ? e->guest_pool : nullptr;
}

void nvnEventFinalize(NVNevent* event) {
    if (!be::host_of<be::Event>(event)) return;
    be::unbind_guest(event);
}

uint32_t nvnEventGetValue(const NVNevent* event) {
    uint32_t* w = event_word(be::host_of<be::Event>(event));
    if (!w) return 0;
    return std::atomic_ref<uint32_t>(*w).load(std::memory_order_acquire);
}

void nvnEventSignal(NVNevent* event, NVNeventSignalMode mode, uint32_t value) {
    uint32_t* w = event_word(be::host_of<be::Event>(event));
    if (!w) return;
    std::atomic_ref<uint32_t> a(*w);
    if (mode == NVN_EVENT_SIGNAL_MODE_ADD) a.fetch_add(value, std::memory_order_release);
    else a.store(value, std::memory_order_release);
}

ptrdiff_t nvnEventGetMemoryOffset(const NVNevent* event) {
    const be::Event* e = be::host_of<be::Event>(event);
    return e ? static_cast<ptrdiff_t>(e->offset) : 0;
}

// ---- window -------------------------------------------------------------------------------------------------------------
NVNboolean nvnWindowInitialize(NVNwindow* window, const NVNwindowBuilder* builder) {
    if (!window) return 0;
    const WindowBuilderInfo info = builder ? decode(builder) : WindowBuilderInfo{};
    if (be::Window* old = be::host_of<be::Window>(window)) window_gone(old);   // initialised over a live window: the old one is replaced
    auto* w = new be::Window();
    for (int i = 0; i < info.texture_count && i < 4; ++i) {
        if (!info.textures[i]) continue;
        be::Texture* t = be::host_of<be::Texture>(info.textures[i]);
        if (t) w->textures.push_back(be::Ref<be::Texture>::share(t));
    }
    w->present_interval = info.present_interval;
    w->native_window = info.native_window;
    w->hdr = info.hdr;
    if (w->hdr.color_space >= 0 || w->hdr.has_display || w->hdr.has_content)   // the game asks for an HDR window: tell the HDR output
        extras::hdr_note_window_hdr(w->hdr.color_space, w->hdr.has_display ? w->hdr.display : nullptr, w->hdr.has_content ? w->hdr.content : nullptr);
    be::bind_guest(window, w);
    g_windows.add(1);
    g_window_textures.add(static_cast<int64_t>(w->textures.size()));
    return 1;
}

void nvnWindowFinalize(NVNwindow* window) {
    const be::Window* w = be::host_of<be::Window>(window);
    if (!w) return;
    window_gone(w);
    be::unbind_guest(window);
}

void nvnWindowSetDebugLabel(NVNwindow*, const char*) {}

NVNwindowAcquireTextureResult nvnWindowAcquireTexture(NVNwindow* window, NVNsync* sync, int* index) {
    return acquire_texture(be::host_of<be::Window>(window), sync, index);
}

void* nvnWindowGetNativeWindow(const NVNwindow* window) {
    const be::Window* w = be::host_of<be::Window>(window);
    return w ? w->native_window : nullptr;
}

int nvnWindowGetPresentInterval(const NVNwindow* window) {
    const be::Window* w = be::host_of<be::Window>(window);
    return w ? w->present_interval : 0;
}

void nvnWindowSetPresentInterval(NVNwindow* window, int interval) {
    be::Window* w = be::host_of<be::Window>(window);
    if (!w) return;
    std::lock_guard<std::mutex> lk(w->lock);
    w->present_interval = interval;
}

void nvnWindowSetCrop(NVNwindow* window, int x, int y, int width, int height) {
    be::Window* w = be::host_of<be::Window>(window);
    if (!w) return;
    std::lock_guard<std::mutex> lk(w->lock);
    w->crop[0] = x;
    w->crop[1] = y;
    w->crop[2] = width;
    w->crop[3] = height;
}

void nvnWindowGetCrop(const NVNwindow* window, NVNrectangle* out) {
    const be::Window* w = be::host_of<be::Window>(window);
    if (!w || !out) return;
    out->x = w->crop[0];
    out->y = w->crop[1];
    out->width = w->crop[2];
    out->height = w->crop[3];
}

int nvnWindowGetNumTextures(const NVNwindow* window) {
    const be::Window* w = be::host_of<be::Window>(window);
    return w ? static_cast<int>(w->textures.size()) : 0;
}

// The count set by nvnWindowSetNumActiveTextures; when none was set (0), every texture is active.
int nvnWindowGetNumActiveTextures(const NVNwindow* window) {
    const be::Window* w = be::host_of<be::Window>(window);
    if (!w) return 0;
    return w->active > 0 ? w->active : static_cast<int>(w->textures.size());
}

void nvnWindowSetNumActiveTextures(NVNwindow* window, int count) {
    be::Window* w = be::host_of<be::Window>(window);
    if (!w) return;
    std::lock_guard<std::mutex> lk(w->lock);
    w->active = count;
}

// NVN2 HDR metadata of a live window (the sdk driver forwards it to the display; here it goes to the HDR output, src/gfx/extras).
void nvnWindowSetHdrDisplayMetadata(NVNwindow* window, float rx, float ry, float gx, float gy, float bx, float by, float wx, float wy, float max_lum,
                                    float min_lum) {
    be::Window* w = be::host_of<be::Window>(window);
    if (!w) return;
    const float v[10] = {rx, ry, gx, gy, bx, by, wx, wy, max_lum, min_lum};
    {
        std::lock_guard<std::mutex> lk(w->lock);
        std::memcpy(w->hdr.display, v, sizeof v);
        w->hdr.has_display = true;
    }
    extras::hdr_note_window_hdr(-1, v, nullptr);
}

void nvnWindowGetHdrDisplayMetadata(const NVNwindow* window, float* rx, float* ry, float* gx, float* gy, float* bx, float* by, float* wx, float* wy,
                                    float* max_lum, float* min_lum) {
    const be::Window* w = be::host_of<be::Window>(window);
    float* out[10] = {rx, ry, gx, gy, bx, by, wx, wy, max_lum, min_lum};
    for (int i = 0; i < 10; ++i)
        if (out[i]) *out[i] = w ? w->hdr.display[i] : 0.0f;
}

void nvnWindowSetHdrContentMetadata(NVNwindow* window, float max_cll, float max_fall) {
    be::Window* w = be::host_of<be::Window>(window);
    if (!w) return;
    {
        std::lock_guard<std::mutex> lk(w->lock);
        w->hdr.content[0] = max_cll;
        w->hdr.content[1] = max_fall;
        w->hdr.has_content = true;
    }
    const float c[2] = {max_cll, max_fall};
    extras::hdr_note_window_hdr(-1, nullptr, c);
}

void nvnWindowGetHdrContentMetadata(const NVNwindow* window, float* max_cll, float* max_fall) {
    const be::Window* w = be::host_of<be::Window>(window);
    if (max_cll) *max_cll = w ? w->hdr.content[0] : 0.0f;
    if (max_fall) *max_fall = w ? w->hdr.content[1] : 0.0f;
}

// ---- loader hooks (no-ops) ----------------------------------------------------------------------------------------------
void nvnLoadCProcs(NVNdevice*, void*) {}
void nvnSetExternalDebuggerEnabledNVX(NVNboolean) {}

}  // namespace

void register_api_device() {
    // device
    NVN_REG(nvnDeviceInitialize);
    NVN_REG(nvnDeviceFinalize);
    NVN_REG(nvnDeviceSetDebugLabel);
    NVN_REG(nvnDeviceSetAutomaticCheckpointsEnable);
    NVN_REG(nvnDeviceSetAutomaticCheckpointsMask);
    NVN_REG(nvnDeviceSetAutomaticCheckpointsSamplingInterval);
    NVN_REG(nvnDeviceSetAutomaticCheckpointsByDebugGroup);
    NVN_REG(nvnDeviceSetCheckpointCallStacksEnable);
    NVN_REG(nvnDeviceSetCheckpointMaxCallStacksDepth);
    NVN_REG(nvnDeviceGetInteger);
    NVN_REG(nvnDeviceGetCurrentTimestampInNanoseconds);
    NVN_REG(nvnDeviceSetIntermediateShaderCache);
    NVN_REG(nvnDeviceGetTextureHandle);
    NVN_REG(nvnDeviceGetTexelFetchHandle);
    NVN_REG(nvnDeviceGetImageHandle);
    NVN_REG(nvnDeviceInstallDebugCallback);
    NVN_REG(nvnDeviceGenerateDebugDomainId);
    NVN_REG(nvnDeviceSetWindowOriginMode);
    NVN_REG(nvnDeviceSetDepthMode);
    NVN_REG(nvnDeviceRegisterFastClearColor);
    NVN_REG(nvnDeviceRegisterFastClearColori);
    NVN_REG(nvnDeviceRegisterFastClearColorui);
    NVN_REG(nvnDeviceRegisterFastClearDepth);
    NVN_REG(nvnDeviceGetWindowOriginMode);
    NVN_REG(nvnDeviceGetDepthMode);
    NVN_REG(nvnDeviceGetTimestampInNanoseconds);
    NVN_REG(nvnDeviceApplyDeferredFinalizes);
    NVN_REG(nvnDeviceFinalizeCommandHandle);
    NVN_REG(nvnDeviceWalkDebugDatabase);
    NVN_REG(nvnDeviceGetSeparateTextureHandle);
    NVN_REG(nvnDeviceGetSeparateSamplerHandle);
    NVN_REG(nvnDeviceIsExternalDebuggerAttached);
    // queue
    NVN_REG(nvnQueueInitialize);
    NVN_REG(nvnQueueFinalize);
    NVN_REG(nvnQueueSetDebugLabel);
    NVN_REG(nvnQueueSubmitCommands);
    NVN_REG(nvnQueueFlush);
    NVN_REG(nvnQueueFinish);
    NVN_REG(nvnQueuePresentTexture);
    NVN_REG(nvnQueueAcquireTexture);
    NVN_REG(nvnQueueGetError);
    NVN_REG(nvnQueueGetTotalCommandMemoryUsed);
    NVN_REG(nvnQueueGetTotalControlMemoryUsed);
    NVN_REG(nvnQueueGetTotalComputeMemoryUsed);
    NVN_REG(nvnQueueResetMemoryUsageCounts);
    NVN_REG(nvnQueueFenceSync);
    NVN_REG(nvnQueueWaitSync);
    // sync
    NVN_REG(nvnSyncInitialize);
    NVN_REG(nvnSyncFinalize);
    NVN_REG(nvnSyncCreateGLSync);
    NVN_REG(nvnSyncInitializeFromFencedGLSync);
    NVN_REG(nvnSyncSetDebugLabel);
    NVN_REG(nvnSyncWait);
    // event
    NVN_REG(nvnEventInitialize);
    NVN_REG(nvnEventFinalize);
    NVN_REG(nvnEventGetValue);
    NVN_REG(nvnEventSignal);
    NVN_REG(nvnEventGetMemoryOffset);
    NVN_REG(nvnEventGetMemoryPool);
    // window
    NVN_REG(nvnWindowInitialize);
    NVN_REG(nvnWindowFinalize);
    NVN_REG(nvnWindowSetDebugLabel);
    NVN_REG(nvnWindowAcquireTexture);
    NVN_REG(nvnWindowGetNativeWindow);
    NVN_REG(nvnWindowGetPresentInterval);
    NVN_REG(nvnWindowSetPresentInterval);
    NVN_REG(nvnWindowSetCrop);
    NVN_REG(nvnWindowGetCrop);
    NVN_REG(nvnWindowGetNumTextures);
    NVN_REG(nvnWindowGetNumActiveTextures);
    NVN_REG(nvnWindowSetNumActiveTextures);
    NVN_REG(nvnWindowSetHdrDisplayMetadata);
    NVN_REG(nvnWindowGetHdrDisplayMetadata);
    NVN_REG(nvnWindowSetHdrContentMetadata);
    NVN_REG(nvnWindowGetHdrContentMetadata);
    // loader hooks
    NVN_REG(nvnLoadCProcs);
    NVN_REG(nvnSetExternalDebuggerEnabledNVX);
}

}  // namespace nxrt::nvn
