// SPDX-License-Identifier: GPL-3.0-or-later
#include "extras/framewarp.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>

#include "extras/framegen.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/log.h"

#include "../../../third_party/nvidia_streamline/ngx/nvsdk_ngx_vk.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "framewarp";
constexpr NVSDK_NGX_Feature kLatewarp = NVSDK_NGX_Feature_Reserved15;

using PfnCreate = NVSDK_NGX_Result(NVSDK_CONV*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PfnEvaluate = NVSDK_NGX_Result(NVSDK_CONV*)(VkCommandBuffer, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
using PfnAllocate = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PfnRelease = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);

struct State {
    std::mutex mu;
    bool tried = false, usable = false;
    std::atomic<bool> off{false};   // NVIDIA's runtime missing or refused: Frame Warp stays off for the session
    PfnCreate create = nullptr;
    PfnEvaluate evaluate = nullptr;
    PfnAllocate allocate = nullptr;
    PfnRelease release = nullptr;
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
    uint32_t width = 0, height = 0;
    unsigned int frame_id = 0;
    uint64_t evaluations = 0;
    NVSDK_NGX_Resource_VK hudless{}, depth{}, output{}, backbuffer{}, ui{};
    WarpCameras cameras{};
};

State& st() {
    static State s;
    return s;
}

std::string folder_of_module(const wchar_t* module) {
    HMODULE h = GetModuleHandleW(module);
    if (!h) return {};
    char path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(h, path, MAX_PATH);
    std::string p(path, n);
    const size_t slash = p.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : p.substr(0, slash + 1);
}

// The NGX core Streamline loaded for DLSS; its NGX is already initialised on this device with the Streamline folder as feature path.
// False with s.off still clear: the NGX core is not loaded yet (DLSS starts with the first upscaled frame), asked again later.
bool load(State& s) {
    if (s.tried) return s.usable;
    const std::string sl_dir = folder_of_module(L"sl.interposer.dll");
    if (sl_dir.empty()) {
        NXLOG_W(kTag, "Frame Warp off: DLSS (Streamline) is not running; choose [dlss] upscaler = dlss");
        s.tried = true;
        s.off = true;
        return false;
    }
    if (GetFileAttributesA((sl_dir + "nvngx_latewarp.dll").c_str()) == INVALID_FILE_ATTRIBUTES) {
        NXLOG_W(kTag, "Frame Warp off: put NVIDIA's nvngx_latewarp.dll in %s", sl_dir.c_str());
        s.tried = true;
        s.off = true;
        return false;
    }
    HMODULE core = GetModuleHandleW(L"_nvngx.dll");
    if (!core) core = GetModuleHandleW(L"nvngx.dll");
    if (!core) return false;
    s.tried = true;
    s.off = true;
    s.create = reinterpret_cast<PfnCreate>(GetProcAddress(core, "NVSDK_NGX_VULKAN_CreateFeature1"));
    s.evaluate = reinterpret_cast<PfnEvaluate>(GetProcAddress(core, "NVSDK_NGX_VULKAN_EvaluateFeature"));
    s.allocate = reinterpret_cast<PfnAllocate>(GetProcAddress(core, "NVSDK_NGX_VULKAN_AllocateParameters"));
    s.release = reinterpret_cast<PfnRelease>(GetProcAddress(core, "NVSDK_NGX_VULKAN_ReleaseFeature"));
    if (!s.create || !s.evaluate || !s.allocate || !s.release) {
        NXLOG_W(kTag, "Frame Warp off: the NGX core lacks the Vulkan feature calls");
        return false;
    }
    const NVSDK_NGX_Result r = s.allocate(&s.params);
    if (NVSDK_NGX_FAILED(r) || !s.params) {
        NXLOG_W(kTag, "Frame Warp off: NGX parameters not allocated (0x%08x)", static_cast<unsigned>(r));
        return false;
    }
    s.usable = true;
    s.off = false;
    NXLOG_I(kTag, "Frame Warp: NVIDIA's runtime found in %s, NGX core ready", sl_dir.c_str());
    return true;
}

NVSDK_NGX_Resource_VK* resource(NVSDK_NGX_Resource_VK& r, const WarpImage& i, bool read_write) {
    if (!i.image) return nullptr;
    r = NVSDK_NGX_Resource_VK{};
    r.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    r.ReadWrite = read_write;
    r.Resource.ImageViewInfo.ImageView = i.view;
    r.Resource.ImageViewInfo.Image = i.image;
    r.Resource.ImageViewInfo.SubresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r.Resource.ImageViewInfo.Format = i.format;
    r.Resource.ImageViewInfo.Width = i.width;
    r.Resource.ImageViewInfo.Height = i.height;
    return &r;
}

void subrect(NVSDK_NGX_Parameter* p, const char* key, VkRect2D r) {
    const uint32_t x = static_cast<uint32_t>(r.offset.x), y = static_cast<uint32_t>(r.offset.y), w = r.extent.width, h = r.extent.height;
    char name[96];
    std::snprintf(name, sizeof name, "%s.Subrect.Base.X", key);
    p->Set(name, x);
    std::snprintf(name, sizeof name, "%s.Subrect.Base.Y", key);
    p->Set(name, y);
    std::snprintf(name, sizeof name, "%s.Subrect.Width", key);
    p->Set(name, w);
    std::snprintf(name, sizeof name, "%s.Subrect.Height", key);
    p->Set(name, h);
}

}  // namespace

std::mutex& ngx_mutex() {
    static std::mutex mu;
    return mu;
}

bool framewarp_evaluate(VkDevice device, VkCommandBuffer cb, const WarpInputs& in) {
    State& s = st();
    std::lock_guard<std::mutex> ngx(ngx_mutex());
    std::lock_guard<std::mutex> lk(s.mu);
    if (!load(s)) return false;
    if (!in.hudless.image || !in.depth.image || !in.output.image) return false;
    NVSDK_NGX_Parameter* p = s.params;
    if (!s.feature || s.width != in.output.width || s.height != in.output.height) {
        if (s.feature) s.release(s.feature);
        s.feature = nullptr;
        p->Set("Latewarp.Output.Width", in.output.width);
        p->Set("Latewarp.Output.Height", in.output.height);
        const NVSDK_NGX_Result r = s.create(device, cb, kLatewarp, p, &s.feature);
        if (NVSDK_NGX_FAILED(r) || !s.feature) {
            NXLOG_W(kTag, "Frame Warp off: NVIDIA's runtime refused the feature at %ux%u (0x%08x)", in.output.width, in.output.height,
                    static_cast<unsigned>(r));
            s.feature = nullptr;
            s.usable = false;
            s.off = true;
            return false;
        }
        s.width = in.output.width;
        s.height = in.output.height;
        NXLOG_I(kTag, "Frame Warp: feature created at %ux%u", s.width, s.height);
    }
    const bool with_hud = in.backbuffer.image && in.ui_color_alpha.image;
    p->Set("Latewarp.HudlessColor", static_cast<void*>(resource(s.hudless, in.hudless, false)));
    p->Set("Depth", static_cast<void*>(resource(s.depth, in.depth, false)));
    p->Set("MotionVectors", static_cast<void*>(nullptr));
    p->Set("Latewarp.NoWarpMask", static_cast<void*>(nullptr));
    p->Set("Output", static_cast<void*>(resource(s.output, in.output, true)));
    p->Set("Latewarp.Backbuffer", static_cast<void*>(with_hud ? resource(s.backbuffer, in.backbuffer, false) : nullptr));
    p->Set("Latewarp.UIColorAlpha", static_cast<void*>(with_hud ? resource(s.ui, in.ui_color_alpha, false) : nullptr));
    const uint32_t depth_w = in.depth_size.width ? in.depth_size.width : in.depth.width;
    const uint32_t depth_h = in.depth_size.height ? in.depth_size.height : in.depth.height;
    const bool picture_given = in.picture.extent.width && in.picture.extent.height;
    const VkRect2D picture = picture_given ? in.picture : VkRect2D{{0, 0}, {in.output.width, in.output.height}};
    const VkRect2D none = {};
    subrect(p, "Latewarp.Output", picture);
    subrect(p, "Latewarp.HudlessColor", picture);
    subrect(p, "Latewarp.Depth", VkRect2D{{0, 0}, {depth_w, depth_h}});
    subrect(p, "Latewarp.Backbuffer", with_hud ? picture : none);
    subrect(p, "Latewarp.UIColorAlpha", with_hud ? picture : none);
    subrect(p, "Latewarp.NoWarpMask", none);
    subrect(p, "Latewarp.MV", none);
    s.cameras = in.cameras;   // the runtime copies them during the evaluate call
    p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(s.cameras.target_world_to_view));
    p->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(s.cameras.target_view_to_clip));
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(s.cameras.rendered_world_to_view));
    p->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(s.cameras.rendered_view_to_clip));
    p->Set("Latewarp.MatrixBuffer", static_cast<void*>(nullptr));
    p->Set("Latewarp.DepthInverted", in.depth_inverted ? 1u : 0u);
    p->Set("Latewarp.EvalFlags", 0u);
    p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    // @invariant also for a picture warped again between game frames: marked as a repeat, the warp overshot and snapped back
    p->Set("Latewarp.IsRenderedFrame", 1u);
    p->Set("Latewarp.FrameID", ++s.frame_id);
    const NVSDK_NGX_Result r = s.evaluate(cb, s.feature, p, nullptr);
    if (NVSDK_NGX_FAILED(r)) {
        NXLOG_W(kTag, "Frame Warp: evaluate failed (0x%08x), off", static_cast<unsigned>(r));
        s.usable = false;
        s.off = true;
        return false;
    }
    if (++s.evaluations == 1) NXLOG_I(kTag, "Frame Warp: first evaluation recorded (%ux%u, depth %ux%u)", s.width, s.height, depth_w, depth_h);
    return true;
}

bool framewarp_available() {
    return framewarp_requested() && !st().off.load();
}

bool framewarp_ready() {
    if (!framewarp_available()) return false;
    State& s = st();
    // @invariant tried is only set on this thread, before the presenter's first evaluate
    if (s.tried) return true;
    std::lock_guard<std::mutex> ngx(ngx_mutex());
    std::lock_guard<std::mutex> lk(s.mu);
    return load(s);
}

void framewarp_shutdown() {
    State& s = st();
    std::lock_guard<std::mutex> ngx(ngx_mutex());
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.feature && s.release) s.release(s.feature);
    s.feature = nullptr;
    s.width = s.height = 0;
}

namespace {

// The stick as the game's camera curve weighs it: sign(v) * (1 - cos(|v| * pi / 2)).
float stick_curve(float v) {
    const float m = std::min(std::fabs(v), 1.0f);
    const float c = 1.0f - std::cos(m * 1.5707964f);
    return v < 0.0f ? -c : c;
}

struct StickSample {
    uint64_t ns = 0;
    float x = 0.0f, y = 0.0f;   // stick_curve of each axis
};

struct CameraState {
    std::mutex mu;
    WarpCamera latest;
    std::deque<StickSample> stick;          // the last ~1.5 s of polls
    float sign_x = 0.0f, sign_y = 0.0f;     // the game's stick = sign * the controller's; 0 = not seen yet
    float raw_x = 0.0f, raw_y = 0.0f;       // the controller's last poll
};

// From one turn where both values are clear (a third of the way out or more).
void match_axis(float game, float controller, float* sign, const char* axis) {
    const bool clear = std::fabs(game) > 0.3f && std::fabs(controller) > 0.3f;
    if (!clear) return;
    const float seen = game * controller > 0.0f ? 1.0f : -1.0f;
    if (seen != *sign) NXLOG_I(kTag, "Frame Warp: the game reads stick %s as %+.0f x the controller", axis, static_cast<double>(seen));
    *sign = seen;
}

CameraState& cams() {
    static CameraState s;
    return s;
}

// The stick's curve values integrated over [from, to] (seconds x curve), held constant between polls.
void stick_integral(const std::deque<StickSample>& samples, uint64_t from, uint64_t to, float* ix, float* iy) {
    *ix = *iy = 0.0f;
    if (to <= from) return;
    for (size_t i = 0; i < samples.size(); ++i) {
        const uint64_t start = std::max(samples[i].ns, from);
        const uint64_t end = std::min(i + 1 < samples.size() ? samples[i + 1].ns : to, to);
        if (end <= start) continue;
        const float seconds = static_cast<float>(end - start) * 1e-9f;
        *ix += samples[i].x * seconds;
        *iy += samples[i].y * seconds;
    }
}

constexpr float kLargestTurn = 0.6f;      // radians: a warp never turns more (full stick over ~110 ms from input to screen is 0.46)

// Column-vector 4x4 helpers (row-major storage, m[row * 4 + col]).
void multiply(const float a[16], const float b[16], float out[16]) {
    float r[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    std::memcpy(out, r, sizeof r);
}

void transposed(const float m[16], float out[16]) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) out[j * 4 + i] = m[i * 4 + j];
}

// Rotation by `angle` about the unit axis (Rodrigues), as a 4x4 about the origin.
void rotation(const float axis[3], float angle, float out[16]) {
    const float c = std::cos(angle), s = std::sin(angle), t = 1.0f - c;
    const float x = axis[0], y = axis[1], z = axis[2];
    const float m[16] = {t * x * x + c,     t * x * y - s * z, t * x * z + s * y, 0,
                         t * x * y + s * z, t * y * y + c,     t * y * z - s * x, 0,
                         t * x * z - s * y, t * y * z + s * x, t * z * z + c,     0,
                         0,                 0,                 0,                 1};
    std::memcpy(out, m, sizeof m);
}

void translation(const float v[3], float sign, float out[16]) {
    const float m[16] = {1, 0, 0, sign * v[0], 0, 1, 0, sign * v[1], 0, 0, 1, sign * v[2], 0, 0, 0, 1};
    std::memcpy(out, m, sizeof m);
}

}  // namespace

void framewarp_note_camera(const float view[16], const float projection[16], const float eye[3], const FrameWarpOrbit& orbit) {
    if (!framewarp_requested()) return;
    CameraState& s = cams();
    std::lock_guard<std::mutex> lk(s.mu);
    std::memcpy(s.latest.view, view, sizeof s.latest.view);
    std::memcpy(s.latest.projection, projection, sizeof s.latest.projection);
    std::memcpy(s.latest.eye, eye, sizeof s.latest.eye);
    s.latest.orbit = orbit;
    s.latest.noted_ns = FrameLimiter::now_ns();
    s.latest.valid = true;
}

void framewarp_note_stick(float x, float y) {
    if (!framewarp_requested()) return;
    CameraState& s = cams();
    const uint64_t now = FrameLimiter::now_ns();
    std::lock_guard<std::mutex> lk(s.mu);
    s.raw_x = x;
    s.raw_y = y;
    s.stick.push_back({now, stick_curve(x), stick_curve(y)});
    while (!s.stick.empty() && now - s.stick.front().ns > 1500000000ull) s.stick.pop_front();
}

void framewarp_note_game_stick(float x, float y) {
    if (!framewarp_requested()) return;
    CameraState& s = cams();
    std::lock_guard<std::mutex> lk(s.mu);
    match_axis(x, s.raw_x, &s.sign_x, "x");
    match_axis(y, s.raw_y, &s.sign_y, "y");
}

WarpCamera framewarp_frame_camera() {
    if (!framewarp_requested()) return {};
    CameraState& s = cams();
    std::lock_guard<std::mutex> lk(s.mu);
    const WarpCamera frame = s.latest;
    s.latest.valid = false;
    return frame;
}

WarpCameras framewarp_cameras_now(const WarpCamera& c, bool depth_minus_one) {
    float turn_yaw = 0.0f, turn_elevation = 0.0f;
    const FrameWarpOrbit& o = c.orbit;
    if (o.turning) {
        CameraState& s = cams();
        std::lock_guard<std::mutex> lk(s.mu);
        float ix = 0.0f, iy = 0.0f;
        const uint64_t since = o.sampled_ns ? o.sampled_ns : c.noted_ns;
        const uint64_t now = FrameLimiter::now_ns();
        stick_integral(s.stick, since, now, &ix, &iy);
        ix *= s.sign_x;
        iy *= s.sign_y;
        const float game_yaw = o.yaw_per_second * (o.invert_x ? -ix : ix);
        const float pitch_wanted = o.pitch + o.pitch_per_second * (o.invert_y ? -iy : iy);
        const float game_pitch = std::clamp(pitch_wanted, o.pitch_min, o.pitch_max) - o.pitch;
        turn_yaw = std::clamp(game_yaw, -kLargestTurn, kLargestTurn);
        turn_elevation = std::clamp(game_pitch, -kLargestTurn, kLargestTurn);
    }
    // The camera turned about the pivot: yaw about the world's up axis, elevation about the horizontal axis across the turned
    // eye direction. Its world-to-view matrix is the rendered one times the inverse turn: V' = V * T(p) * R^-1 * T(-p).
    const float up[3] = {0.0f, 1.0f, 0.0f};
    float yaw_turn[16], elevation_turn[16];
    rotation(up, -turn_yaw, yaw_turn);
    const float dx = c.eye[0] - o.pivot[0], dz = c.eye[2] - o.pivot[2];
    const float cy = std::cos(turn_yaw), sy = std::sin(turn_yaw);
    const float turned_x = dx * cy + dz * sy, turned_z = dz * cy - dx * sy;
    const float across_len = std::sqrt(turned_x * turned_x + turned_z * turned_z);
    const float across[3] = {across_len > 1e-4f ? -turned_z / across_len : 1.0f, 0.0f, across_len > 1e-4f ? turned_x / across_len : 0.0f};
    rotation(across, -turn_elevation, elevation_turn);
    float to_pivot[16], from_pivot[16], undo[16];
    translation(o.pivot, 1.0f, to_pivot);
    translation(o.pivot, -1.0f, from_pivot);
    multiply(to_pivot, yaw_turn, undo);
    multiply(undo, elevation_turn, undo);
    multiply(undo, from_pivot, undo);
    float target_view[16];
    multiply(c.view, undo, target_view);
    // With NVN's -1..1 clip depth the depth buffer holds z * 0.5 + 0.5; NGX reads the buffer as clip z / w directly.
    float projection[16];
    std::memcpy(projection, c.projection, sizeof projection);
    if (depth_minus_one)
        for (int col = 0; col < 4; ++col) projection[8 + col] = 0.5f * (c.projection[8 + col] + c.projection[12 + col]);
    WarpCameras r;
    transposed(c.view, r.rendered_world_to_view);
    transposed(target_view, r.target_world_to_view);
    transposed(projection, r.rendered_view_to_clip);
    transposed(projection, r.target_view_to_clip);
    return r;
}

}  // namespace nxrt::extras
