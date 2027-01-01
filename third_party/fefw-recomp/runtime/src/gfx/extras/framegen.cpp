// SPDX-License-Identifier: GPL-3.0-or-later
// Frame generation (framegen.h, notes/framegen.md): DLSS (framegen_dlss.cpp) or FSR 3 (framegen_ffx.cpp).
#include "extras/framegen.h"
#include "extras/framegen_dlss.h"
#include "extras/framegen_ffx.h"
#include "extras/framewarp.h"
#include "extras/temporal.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"

#include "../../../third_party/nvidia_streamline/include/sl.h"
#include "../../../third_party/nvidia_streamline/include/sl_consts.h"
#include "../../../third_party/nvidia_streamline/include/sl_pcl.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "framegen";

int fg_setting() {
    static const int v = [] {
        std::string m = config_get_str("dlss", "frame_gen", "0");
        for (char& c : m) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (m == "1" || m == "dlss" || m == "dlssg" || m == "on") return 1;
        if (m == "3" || m == "fsr3" || m == "fsr") return 3;
        if (m == "framewarp" || m == "warp") return 4;   // NVIDIA Frame Warp instead of frame generation (framewarp.cpp)
        if (m != "0" && m != "off" && !m.empty()) NXLOG_W(kTag, "[dlss] frame_gen = %s is not known: off", m.c_str());
        return 0;
    }();
    return v;
}
bool dlss_fg() { return fg_setting() == 1; }

struct Fns {
    PFun_slGetNewFrameToken* token = nullptr;
    PFun_slGetFeatureFunction* feature_fn = nullptr;
    PFun_slPCLSetMarker* marker = nullptr;
};

struct Pair {
    gfx::Image depth, motion;
    bool init = false;
};

struct State {
    bool tried = false, base = false;   // base: the core functions (frame tokens)
    bool markers = false;               // PCL loaded
    Fns f;
    gfx::Device* dev = nullptr;
    uint32_t index = 1;
    bool open = false;
    bool inputs = false;                // this frame's depth and motion were copied
    int streak = 0;
    bool on = false;
    // One slot per frame that can be in flight, plus the one being recorded: with two slots a frame whose depth and motion the GPU
    // had not finished reading could have them overwritten by the next one. [gfx] frames_in_flight is 1..3, so the count is 3 by
    // default and 4 when it is 3 (the extra pair of images is only allocated if that slot is actually used).
    static constexpr uint32_t kMaxSlots = 4;
    Pair pair[kMaxSlots];
    uint32_t cur = 0;
    std::vector<std::pair<uint32_t, gfx::Image>> retired;
    uint64_t t0 = 0;
    uint32_t n_game = 0, n_on = 0, n_extra_inputs = 0;
    DlssFgInputs dlss;                  // DLSS: this frame's inputs, used when its picture is finished
    FfxFgFrame ffx;                     // FSR 3: this frame's inputs, used at the present
    VkImage ffx_hudless = VK_NULL_HANDLE;
    uint64_t last_present_ns = 0, ffx_count0 = 0;
    uint64_t hud_t0 = 0, hud_ffx0 = 0;
    uint32_t hud_n_game = 0;
};
State& st() {
    static State s;
    return s;
}
struct TelemetryAtomic {
    std::atomic<bool> available{false};
    std::atomic<bool> active{false};
    std::atomic<double> game_fps{0.0};
    std::atomic<double> shown_fps{0.0};
};
TelemetryAtomic& tel() {
    static TelemetryAtomic t;
    return t;
}
void publish_hud_state(bool available, bool active) {
    TelemetryAtomic& t = tel();
    t.available.store(available, std::memory_order_relaxed);
    t.active.store(active, std::memory_order_relaxed);
}
void reset_fg_windows(State& s) {
    s.t0 = 0;
    s.ffx_count0 = 0;
    s.n_game = s.n_on = s.n_extra_inputs = 0;
    s.hud_t0 = 0;
    s.hud_ffx0 = 0;
    s.hud_n_game = 0;
}

template <class T>
bool feature_fn(State& s, sl::Feature feat, const char* name, T*& out) {
    void* p = nullptr;
    if (s.f.feature_fn(feat, name, p) != sl::Result::eOk || !p) {
        NXLOG_W(kTag, "Streamline has no %s", name);
        return false;
    }
    out = reinterpret_cast<T*>(p);
    return true;
}

bool base_init() {
    State& s = st();
    if (s.tried) return s.base;
    s.tried = true;
    s.f.token = reinterpret_cast<PFun_slGetNewFrameToken*>(streamline_proc("slGetNewFrameToken"));
    s.f.feature_fn = reinterpret_cast<PFun_slGetFeatureFunction*>(streamline_proc("slGetFeatureFunction"));
    s.base = s.f.token && s.f.feature_fn;
    if (!s.base) return s.base;
    // The PCL markers tell Streamline that a present happened. They are NOT a frame-generation feature: without them
    // slEvaluateFeature refuses with "presentCommon() was not observed" and the upscaler silently falls back to TAAU,
    // which is why DLSS never turned on with frame generation off (issue #121).
    s.markers = feature_fn(s, sl::kFeaturePCL, "slPCLSetMarker", s.f.marker);
    if (!s.markers) NXLOG_W(kTag, "slPCLSetMarker not available: DLSS will refuse with 'presentCommon was not observed'");
    return s.base;
}

// The frame token for this frame: the same call temporal_dlss.cpp makes, so the markers and the evaluation describe the same frame.
bool current_token(State& s, sl::FrameToken*& t) {
    t = nullptr;
    const sl::Result r = s.f.token(t, nullptr);
    return r == sl::Result::eOk && t != nullptr;
}

void marker(State& s, sl::PCLMarker m) {
    sl::FrameToken* t = nullptr;
    if (current_token(s, t)) s.f.marker(m, *t);
}

void open_frame(State& s) {
    if (s.open) return;
    s.open = true;
    if (!s.markers) return;
    sl::FrameToken* t = nullptr;
    if (!current_token(s, t)) return;
    s.f.marker(sl::PCLMarker::eSimulationStart, *t);
    s.f.marker(sl::PCLMarker::eSimulationEnd, *t);
    s.f.marker(sl::PCLMarker::eRenderSubmitStart, *t);
}

NgxImage ngx_image(const gfx::Image& i) { return {i.image, i.view, i.format, i.extent.width, i.extent.height}; }

bool ensure(State& s, gfx::Image& img, VkExtent2D e, VkFormat fmt, const char* name) {
    if (img.image && img.extent.width == e.width && img.extent.height == e.height) return true;
    if (img.image) s.retired.emplace_back(s.index, img);
    img = gfx::Image();
    gfx::ImageDesc d;
    d.format = fmt;
    d.width = e.width;
    d.height = e.height;
    d.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    d.name = name;
    std::string why;
    if (s.dev->create_image(d, &img, &why) != VK_SUCCESS) {
        NXLOG_E(kTag, "%s %ux%u: not made (%s)", name, e.width, e.height, why.c_str());
        img = gfx::Image();
        return false;
    }
    return true;
}

void barrier(VkCommandBuffer cb, const VkImageMemoryBarrier2* imgs, uint32_t n) {
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    di.imageMemoryBarrierCount = n;
    di.pImageMemoryBarriers = imgs;
    vkCmdPipelineBarrier2(cb, &di);
}

// 3 slots, or 4 when [gfx] frames_in_flight asks for the deepest queue (a slot per in-flight frame plus the one being recorded).
uint32_t ring_slots() {
    static const uint32_t n = std::clamp<int64_t>(nxrt::config_get_int("gfx", "frames_in_flight", 2), 1, 3) >= 3 ? 4u : 3u;
    return n;
}

// The frame's depth and motion into the next pair of our images, flipped to the backbuffer's orientation when asked. Null: not made.
Pair* copy_inputs(State& s, VkCommandBuffer cb, const FramegenInputs& in) {
    Pair& p = s.pair[s.cur];
    s.cur = (s.cur + 1u) % ring_slots();
    const bool fresh = !p.depth.image || p.depth.extent.width != in.size.width || p.depth.extent.height != in.size.height;
    if (!ensure(s, p.depth, in.size, VK_FORMAT_R32_SFLOAT, "framegen depth") || !ensure(s, p.motion, in.size, VK_FORMAT_R16G16_SFLOAT, "framegen motion")) return nullptr;
    if (fresh) p.init = false;
    VkImageMemoryBarrier2 ib[2] = {};
    for (int i = 0; i < 2; ++i) {
        ib[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        ib[i].srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        ib[i].srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        ib[i].dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        ib[i].dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        ib[i].oldLayout = p.init ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
        ib[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ib[i].srcQueueFamilyIndex = ib[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib[i].image = i ? p.motion.image : p.depth.image;
        ib[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    barrier(cb, ib, 2);
    p.init = true;
    const int32_t w = static_cast<int32_t>(in.size.width), h = static_cast<int32_t>(in.size.height);
    VkImageBlit b = {};
    b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[1] = {w, h, 1};
    b.dstOffsets[0] = {0, in.flip_y ? h : 0, 0};
    b.dstOffsets[1] = {w, in.flip_y ? 0 : h, 1};
    vkCmdBlitImage(cb, in.depth, VK_IMAGE_LAYOUT_GENERAL, p.depth.image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    vkCmdBlitImage(cb, in.motion, VK_IMAGE_LAYOUT_GENERAL, p.motion.image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    barrier(cb, nullptr, 0);
    return &p;
}

// The frame is over: its inputs are used up, images retired eight frames ago are free.
void end_frame(State& s) {
    for (size_t i = 0; i < s.retired.size();) {
        if (s.index - s.retired[i].first > 8) {
            s.dev->destroy_image(s.retired[i].second);
            s.retired.erase(s.retired.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
    ++s.index;
    s.open = false;
    s.inputs = false;
    s.dlss = DlssFgInputs();
    s.ffx = FfxFgFrame();
    s.ffx_hudless = VK_NULL_HANDLE;
}

}  // namespace

int framegen_mode() { return fg_setting(); }
bool framegen_requested() { return fg_setting() != 0 && fg_setting() != 4; }
bool framewarp_requested() { return fg_setting() == 4; }
bool framegen_dlss() { return dlss_fg(); }
bool framegen_running() { return fg_setting() == 3 ? ffx_fg_present_count() > 0 : dlss_fg_ready(); }
FramegenTelemetry framegen_telemetry() {
    const TelemetryAtomic& a = tel();
    FramegenTelemetry r;
    r.mode = fg_setting();
    r.requested = framegen_requested();
    r.available = a.available.load(std::memory_order_relaxed);
    r.active = a.active.load(std::memory_order_relaxed);
    r.game_fps = a.game_fps.load(std::memory_order_relaxed);
    r.shown_fps = a.shown_fps.load(std::memory_order_relaxed);
    return r;
}

void* sl_frame_token() {
    if (!temporal_dlss_started() || !base_init()) return nullptr;
    sl::FrameToken* t = nullptr;
    return current_token(st(), t) ? t : nullptr;
}

void framegen_inputs(void* gfx_device, VkCommandBuffer cb, const FramegenInputs& in) {
    State& s = st();
    if (fg_setting() == 3) {
        if (!ffx_fg_wanted() || !in.depth || !in.motion || !in.size.width || !in.size.height) return;
        s.dev = static_cast<gfx::Device*>(gfx_device);
        if (s.inputs) {
            ++s.n_extra_inputs;
            return;
        }
        if (Pair* p = copy_inputs(s, cb, in)) {
            s.ffx = FfxFgFrame();
            s.ffx.depth = p->depth.image;
            s.ffx.motion = p->motion.image;
            s.ffx.render = in.size;
            const float fy = in.flip_y ? -1.0f : 1.0f;
            s.ffx.jitter[0] = in.jitter_px[0];
            s.ffx.jitter[1] = in.jitter_px[1] * fy;
            s.ffx.mv_scale[0] = static_cast<float>(in.size.width);
            s.ffx.mv_scale[1] = static_cast<float>(in.size.height) * fy;
            s.ffx.reset = in.reset;
            s.ffx.depth_inverted = in.depth_inverted;
            s.ffx.inputs = true;
            s.inputs = true;
        }
        return;
    }
    if (!dlss_fg_ready() || !in.depth || !in.motion || !in.size.width || !in.size.height) return;
    s.dev = static_cast<gfx::Device*>(gfx_device);
    if (s.inputs) {
        ++s.n_extra_inputs;
        return;
    }
    Pair* p = copy_inputs(s, cb, in);
    if (!p) return;
    const float fy = in.flip_y ? -1.0f : 1.0f;
    s.dlss.depth = ngx_image(p->depth);
    s.dlss.motion = ngx_image(p->motion);
    s.dlss.jitter_px[0] = in.jitter_px[0];
    s.dlss.jitter_px[1] = in.jitter_px[1] * fy;
    s.dlss.motion_to_px[0] = static_cast<float>(in.size.width);
    s.dlss.motion_to_px[1] = static_cast<float>(in.size.height) * fy;
    s.dlss.depth_inverted = in.depth_inverted;
    s.dlss.reset = in.reset;
    s.inputs = true;
}

void framegen_hudless(VkImage image, VkImageView view, VkFormat format, VkExtent2D size) {
    State& s = st();
    if (!s.inputs) return;
    if (fg_setting() == 3) s.ffx_hudless = image;
    else s.dlss.hudless = NgxImage{image, view, format, size.width, size.height};
}

bool framegen_dlss_generate(VkCommandBuffer cb, const NgxImage& picture, const NgxImage& output, bool hdr) {
    State& s = st();
    const bool have_inputs = s.inputs;
    DlssFgInputs in = s.dlss;
    end_frame(s);
    if (!have_inputs) {
        s.streak = 0;
        return false;
    }
    const bool follows = s.streak > 0 && !in.reset;
    in.picture = picture;
    in.output = output;
    in.hdr = hdr;
    in.reset = !follows;
    const bool made = dlss_fg_evaluate(*s.dev, cb, in);
    s.streak = made ? s.streak + 1 : 0;
    return made && follows;   // after a reset NVIDIA's output is a copy of the picture
}

void framegen_dlss_shown(double game_fps, double shown_fps, bool generated) {
    publish_hud_state(true, generated);
    tel().game_fps.store(game_fps, std::memory_order_relaxed);
    tel().shown_fps.store(shown_fps, std::memory_order_relaxed);
}

namespace {
void picture_rect(VkExtent2D backbuffer, VkExtent2D src, const int32_t crop[4], bool keep_aspect, int32_t rect[4]) {
    double cw = src.width, ch = src.height;
    if (crop && crop[2] > 0 && crop[3] > 0) {
        cw = std::min<double>(crop[2], src.width);
        ch = std::min<double>(crop[3], src.height);
    }
    const double dw = backbuffer.width, dh = backbuffer.height;
    double pw = dw, ph = dh;
    if (keep_aspect && cw > 0 && ch > 0) {
        if (cw / ch > dw / dh) ph = dw * ch / cw;
        else pw = dh * cw / ch;
    }
    rect[0] = static_cast<int32_t>(std::lround((dw - pw) * 0.5));
    rect[1] = static_cast<int32_t>(std::lround((dh - ph) * 0.5));
    rect[2] = static_cast<int32_t>(std::lround(pw));
    rect[3] = static_cast<int32_t>(std::lround(ph));
}

void ffx_present_begin(State& s, VkCommandBuffer cb, VkExtent2D backbuffer, const int32_t rect[4], bool again) {
    const uint64_t now = FrameLimiter::now_ns();
    FfxFgFrame f = s.ffx;
    f.frame_ms = s.last_present_ns ? static_cast<float>(std::clamp(static_cast<double>(now - s.last_present_ns) * 1e-6, 1.0, 100.0)) : 16.7f;
    s.last_present_ns = now;
    const bool want = s.inputs && !again;
    s.streak = want ? s.streak + 1 : 0;
    f.enable = want && s.streak >= 2;
    f.inputs = s.inputs;
    f.hudless = s.ffx_hudless;
    f.bb = backbuffer;
    std::copy(rect, rect + 4, f.rect);
    if (!ffx_fg_frame(cb, f)) {
        publish_hud_state(false, false);
        return;
    }
    if (f.enable != s.on) NXLOG_I(kTag, "FSR 3 frame generation %s at frame %u", f.enable ? "on" : "off", s.index);
    s.on = f.enable;
    publish_hud_state(true, s.on);
}
}  // namespace

void framegen_present_begin(VkCommandBuffer cb, VkExtent2D backbuffer, VkExtent2D src, const int32_t crop[4], bool keep_aspect, bool again) {
    if (fg_setting() == 3) {
        if (!ffx_fg_wanted()) return;
        int32_t rect[4];
        picture_rect(backbuffer, src, crop, keep_aspect, rect);
        ffx_present_begin(st(), cb, backbuffer, rect, again);
        return;
    }
    if (!temporal_dlss_started() || !base_init()) return;
    State& s = st();
    open_frame(s);   // the PCL markers below are what Streamline needs to accept the DLSS evaluation
    if (s.markers) {
        marker(s, sl::PCLMarker::eRenderSubmitEnd);
        marker(s, sl::PCLMarker::ePresentStart);
    }
}

void framegen_present_end() {
    State& s = st();
    if (fg_setting() == 3) {
        if (!ffx_fg_wanted()) return;
        const uint64_t now = FrameLimiter::now_ns();
        const uint64_t c = ffx_fg_present_count();
        publish_hud_state(c > 0 || s.on, s.on);
        if (!s.t0 || c < s.ffx_count0) {
            // Baseline starts here (or resets cleanly if swapchain recreation restarted ffx_fg_present_count() from 0).
            s.t0 = now;
            s.ffx_count0 = c;
            s.n_game = s.n_on = s.n_extra_inputs = 0;
        } else {
            ++s.n_game;
            s.n_on += s.on ? 1 : 0;
            if (now - s.t0 >= 2000000000ull) {
                const double sec = static_cast<double>(now - s.t0) * 1e-9;
                NXLOG_I(kTag, "FSR 3: %.1f game fps, %.1f shown fps (swapchain presents), generation on %u of %u frames%s", s.n_game / sec,
                        static_cast<double>(c - s.ffx_count0) / sec, s.n_on, s.n_game,
                        s.n_extra_inputs ? ", some frames had more than one DLSS evaluation" : "");
                s.t0 = now;
                s.ffx_count0 = c;
                s.n_game = s.n_on = s.n_extra_inputs = 0;
            }
        }
        if (!s.hud_t0 || c < s.hud_ffx0) {
            s.hud_t0 = now;
            s.hud_ffx0 = c;
            s.hud_n_game = 0;
        } else {
            ++s.hud_n_game;
            if (now - s.hud_t0 >= 500000000ull) {
                const double sec = static_cast<double>(now - s.hud_t0) * 1e-9;
                TelemetryAtomic& t = tel();
                t.game_fps.store(s.hud_n_game / sec, std::memory_order_relaxed);
                t.shown_fps.store(static_cast<double>(c - s.hud_ffx0) / sec, std::memory_order_relaxed);
                s.hud_t0 = now;
                s.hud_ffx0 = c;
                s.hud_n_game = 0;
            }
        }
    } else {
        if (!temporal_dlss_started() || !base_init()) return;
    }
    if (s.markers) marker(s, sl::PCLMarker::ePresentEnd);
    end_frame(s);
    open_frame(s);
}

void framegen_swapchain_reset() {
    State& s = st();
    s.streak = 0;
    s.inputs = false;
    s.on = false;
    reset_fg_windows(s);
    publish_hud_state(tel().available.load(std::memory_order_relaxed), false);
}

void framegen_shutdown(void* gfx_device) {
    State& s = st();
    if (s.dev != gfx_device) return;
    framegen_swapchain_reset();
    for (auto& p : s.pair) {
        s.dev->destroy_image(p.depth);
        s.dev->destroy_image(p.motion);
    }
    for (auto& p : s.retired) s.dev->destroy_image(p.second);
    s = State();
    publish_hud_state(false, false);
    tel().game_fps.store(0.0, std::memory_order_relaxed);
    tel().shown_fps.store(0.0, std::memory_order_relaxed);
}

}  // namespace nxrt::extras
