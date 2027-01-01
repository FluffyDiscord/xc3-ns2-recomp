// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_framewarp.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "extras/framegen.h"
#include "extras/framegen_dlss.h"
#include "extras/taau.h"
#include "nvn_hudless.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/log.h"
#include "nxrt/lowlat.h"
#include "nxrt/platform.h"

namespace nxrt::nvn::be::gpu {
namespace {

constexpr const char* kTag = "presenter";
constexpr int kSlots = 3;   // the newest, the one on screen, the one being filled
constexpr uint32_t kMarginShare = 8;   // the margin at each edge is this part of the picture
constexpr uint64_t kRepeatNs = 50000000ull;   // a picture without a successor is shown again this often

struct Slot {
    TrackedImage finished, depth, ui_mask;    // as the screen shows them; ui_mask: alpha 1 where the UI is
    TrackedImage generated;                   // DLSS Frame Generation: the picture between the frame before and finished
    TrackedImage hudless, wide_depth;         // with a mirrored margin: a turned picture reaches beyond the screen's edges
    bool depth_inverted = false;
    int depth_mode = 0;    // scene_depth_mode(): 2 and 3 are NVN's -1..1 clip depth
    uint64_t sim = 0;      // the Reflex simulation id of its frame (0: none)
    bool with_ui = false, has_camera = false, has_generated = false;
    uint64_t interval_ns = 0;   // average time between game pictures when it was filled
    extras::WarpCamera camera;
    VkRect2D picture = {};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    uint64_t filled = 0;   // fill timeline value of its last fill
    uint64_t read = 0;     // read timeline value of the last present that read it
    uint64_t frame = 0;    // the game frame it holds (counted from 1; 0: none, or it is being filled)
};

enum class Show { Generated, Game, Again };   // Again: a picture without a successor

struct DepthSource {
    VkImage image = VK_NULL_HANDLE;
    VkExtent2D size = {};
    bool inverted = false;
    int mode = 0;
};

struct State {
    // render thread
    Slot slots[kSlots];
    TrackedImage drawn_hudless;   // on its way into a slot
    DepthSource depth;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkSemaphore fill_timeline = VK_NULL_HANDLE, read_timeline = VK_NULL_HANDLE;
    uint64_t fill_value = 0, frames = 0;
    uint64_t last_fill_ns = 0, interval_ns = 0;
    int filling = -1;
    bool filled_ok = false;
    // @invariant the fill's Frame has no descriptor slot for Frame::alloc_set: the mask pass keeps its own ring
    VkDescriptorPool mask_pool = VK_NULL_HANDLE;
    VkDescriptorSet mask_sets[PresentPass::kSetRing] = {};
    uint32_t next_mask_set = 0;
    bool set_up = false, setup_failed = false;

    // shared, under mu
    std::mutex mu;
    std::condition_variable cv;
    int newest = -1, shown = -1;
    bool stop = false;
    std::thread presenter;

    // presenter thread
    PresentPass pass, ui_pass, scene_pass;
    VkFormat pass_format = VK_FORMAT_UNDEFINED;
    gfx::Image output, composed;   // the turned scene with its margin; the UI on top of it
    uint64_t read_value = 0, shown_frame = 0, shown_ns = 0;
    // @invariant turned once, when a picture is first shown: turned further at each repeat, near things and then the whole image shake
    extras::WarpCameras shown_cameras;
    uint64_t warps = 0, repeats = 0, generated = 0, presents = 0, reported_ns = 0;   // since reported_ns
    uint64_t overlay_ns = 0;
    uint32_t overlay_game = 0, overlay_generated = 0;   // since overlay_ns

    // published by the presenter
    std::atomic<uint32_t> width{0}, height{0};
    std::atomic<int> format{VK_FORMAT_UNDEFINED};

    std::mutex swapchain_mu;
};

State& state() {
    static State s;
    return s;
}

VkSemaphore make_timeline() {
    VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    si.pNext = &ti;
    VkSemaphore sem = VK_NULL_HANDLE;
    const VkResult r = vkCreateSemaphore(device().device(), &si, nullptr, &sem);
    return r == VK_SUCCESS ? sem : VK_NULL_HANDLE;
}

void wait_timeline(VkSemaphore sem, uint64_t value) {
    if (!sem || !value || device().device_lost()) return;
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &sem;
    wi.pValues = &value;
    const VkResult r = vkWaitSemaphores(device().device(), &wi, 2000000000ull);
    device().note_device_lost(r, "frame warp wait_timeline");
}

bool timeline_reached(VkSemaphore sem, uint64_t value) {
    uint64_t reached = 0;
    const VkResult r = vkGetSemaphoreCounterValue(device().device(), sem, &reached);
    return r != VK_SUCCESS || reached >= value;
}

void signal_timeline(VkSemaphore sem, uint64_t value) {
    VkSemaphoreSignalInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    si.semaphore = sem;
    si.value = value;
    const VkResult r = vkSignalSemaphore(device().device(), &si);
    device().note_device_lost(r, "frame warp signal_timeline");
}

VkDescriptorSet next_mask_set(State& s, extras::Taau* taau) {
    const VkDescriptorSetLayout layout = taau->mask_set_layout();
    if (!layout) return VK_NULL_HANDLE;
    if (!s.mask_pool) {
        const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * PresentPass::kSetRing},
                                               {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, PresentPass::kSetRing}};
        VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = PresentPass::kSetRing;
        pi.poolSizeCount = 2;
        pi.pPoolSizes = sizes;
        const VkResult pool_made = vkCreateDescriptorPool(device().device(), &pi, nullptr, &s.mask_pool);
        if (pool_made != VK_SUCCESS) return VK_NULL_HANDLE;
        VkDescriptorSetLayout layouts[PresentPass::kSetRing];
        std::fill(std::begin(layouts), std::end(layouts), layout);
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = s.mask_pool;
        ai.descriptorSetCount = PresentPass::kSetRing;
        ai.pSetLayouts = layouts;
        const VkResult sets_made = vkAllocateDescriptorSets(device().device(), &ai, s.mask_sets);
        if (sets_made != VK_SUCCESS) return VK_NULL_HANDLE;
    }
    return s.mask_sets[s.next_mask_set++ % PresentPass::kSetRing];
}

extras::NgxImage ngx_image(const gfx::Image& i) {
    extras::NgxImage w;
    w.image = i.image;
    w.view = i.view;
    w.format = i.format;
    w.width = i.extent.width;
    w.height = i.extent.height;
    return w;
}

VkRect2D picture_rect(const FwPresent& at, VkExtent2D backbuffer) {
    const bool cropped = at.crop[2] > 0 && at.crop[3] > 0;
    const double source_w = cropped ? at.crop[2] : at.source.width, source_h = cropped ? at.crop[3] : at.source.height;
    const bool unknown = source_w <= 0 || source_h <= 0;
    if (!at.keep_aspect || unknown) return {{0, 0}, backbuffer};
    const double fit = std::min(backbuffer.width / source_w, backbuffer.height / source_h);
    const uint32_t w = std::min(backbuffer.width, static_cast<uint32_t>(std::lround(source_w * fit)));
    const uint32_t h = std::min(backbuffer.height, static_cast<uint32_t>(std::lround(source_h * fit)));
    return {{static_cast<int32_t>((backbuffer.width - w) / 2), static_cast<int32_t>((backbuffer.height - h) / 2)}, {w, h}};
}

constexpr VkFormat kWarpedFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

bool ensure_image(State& s, gfx::Image& image, VkExtent2D e, VkImageUsageFlags usage, const char* name) {
    const bool same = image.image && image.extent.width == e.width && image.extent.height == e.height;
    if (same) return true;
    if (image.image) {
        wait_timeline(s.read_timeline, s.read_value);
        device().destroy_image(image);
        image = gfx::Image();
    }
    gfx::ImageDesc d;
    d.format = kWarpedFormat;
    d.width = e.width;
    d.height = e.height;
    d.usage = usage;
    d.name = name;
    std::string why;
    const VkResult made = device().create_image(d, &image, &why);
    if (made == VK_SUCCESS) return true;
    NXLOG_E(kTag, "%s %ux%u: not made (%s)", name, e.width, e.height, why.c_str());
    image = gfx::Image();
    return false;
}

bool ensure_pass(State& s, VkFormat format) {
    if (s.pass.initialised() && s.pass_format == format) return true;
    if (s.pass.initialised()) {
        wait_timeline(s.read_timeline, s.read_value);
        s.pass.shutdown();
    }
    s.pass_format = format;
    return s.pass.init(device(), format);
}

void image_barrier(VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}

VkExtent2D margin_of(VkExtent2D picture) {
    return {picture.width / kMarginShare, picture.height / kMarginShare};
}

VkExtent2D with_margin(VkExtent2D picture) {
    const VkExtent2D margin = margin_of(picture);
    return {picture.width + 2 * margin.width, picture.height + 2 * margin.height};
}

// The projection (row-vector convention) of the picture with its margin.
void widen(float view_to_clip[16], VkExtent2D picture) {
    const VkExtent2D wide = with_margin(picture);
    for (int row = 0; row < 4; ++row) {
        view_to_clip[row * 4] *= static_cast<float>(picture.width) / static_cast<float>(wide.width);
        view_to_clip[row * 4 + 1] *= static_cast<float>(picture.height) / static_cast<float>(wide.height);
    }
}

// Copies the picture's rectangle of source into wide (both in GENERAL) with its edges mirrored into the margin.
void copy_with_margin(VkCommandBuffer cb, VkImage source, VkRect2D picture, VkImage wide) {
    struct Span { int32_t from, from_end, to, to_end; };
    const auto spans = [](int32_t start, int32_t size, int32_t margin) {
        return std::array<Span, 3>{Span{start + margin, start, 0, margin},
                                   Span{start, start + size, margin, margin + size},
                                   Span{start + size, start + size - margin, margin + size, 2 * margin + size}};
    };
    const VkExtent2D margin = margin_of(picture.extent);
    const auto columns = spans(picture.offset.x, static_cast<int32_t>(picture.extent.width), static_cast<int32_t>(margin.width));
    const auto rows = spans(picture.offset.y, static_cast<int32_t>(picture.extent.height), static_cast<int32_t>(margin.height));
    VkImageBlit regions[9] = {};
    int count = 0;
    for (const Span& row : rows)
        for (const Span& column : columns) {
            VkImageBlit& region = regions[count++];
            region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffsets[0] = {column.from, row.from, 0};
            region.srcOffsets[1] = {column.from_end, row.from_end, 1};
            region.dstOffsets[0] = {column.to, row.to, 0};
            region.dstOffsets[1] = {column.to_end, row.to_end, 1};
        }
    vkCmdBlitImage(cb, source, VK_IMAGE_LAYOUT_GENERAL, wide, VK_IMAGE_LAYOUT_GENERAL, 9, regions, VK_FILTER_NEAREST);
}

void show_whole(State& s, const gfx::Image& picture, const gfx::FrameInfo& fi) {
    image_barrier(fi.cmd, picture.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const int32_t whole[4] = {0, 0, 0, 0};
    const VkExtent2D size = {picture.extent.width, picture.extent.height};
    s.pass.set_flip_y(false);
    s.pass.record(fi.cmd, fi.view, fi.extent, picture.view, size, whole, false);
    image_barrier(fi.cmd, picture.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
}

// The turned scene where the mask is clear, the finished picture where the UI is.
bool compose_ui(State& s, const Slot& sl, const gfx::FrameInfo& fi, const std::function<void(PresentPass&, VkImageView)>& draw_scene) {
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const bool image_ready = ensure_image(s, s.composed, fi.extent, usage, "frame warp composed");
    if (!image_ready) return false;
    const bool ui_pass_ready = s.ui_pass.initialised() || s.ui_pass.init(device(), kWarpedFormat, PresentWhere::AlphaSet);
    const bool scene_pass_ready = s.scene_pass.initialised() || s.scene_pass.init(device(), kWarpedFormat, PresentWhere::AlphaClear);
    if (!ui_pass_ready || !scene_pass_ready) return false;
    image_barrier(fi.cmd, s.composed.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit whole = {};
    whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    whole.srcOffsets[1] = whole.dstOffsets[1] = {static_cast<int32_t>(fi.extent.width), static_cast<int32_t>(fi.extent.height), 1};
    vkCmdBlitImage(fi.cmd, sl.ui_mask.img.image, VK_IMAGE_LAYOUT_GENERAL, s.composed.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole,
                   VK_FILTER_NEAREST);
    image_barrier(fi.cmd, s.composed.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    draw_scene(s.scene_pass, s.composed.view);
    image_barrier(fi.cmd, s.composed.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    const VkImage finished = sl.finished.img.image;
    const int32_t uncropped[4] = {0, 0, 0, 0};
    image_barrier(fi.cmd, finished, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s.ui_pass.record(fi.cmd, s.composed.view, fi.extent, sl.finished.img.view, fi.extent, uncropped, false);
    image_barrier(fi.cmd, finished, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    image_barrier(fi.cmd, s.composed.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s.pass.set_flip_y(false);
    s.pass.record(fi.cmd, fi.view, fi.extent, s.composed.view, fi.extent, uncropped, false);
    return true;
}

bool show_warped(State& s, const Slot& sl, const gfx::FrameInfo& fi) {
    const bool same_size = sl.finished.img.extent.width == fi.extent.width && sl.finished.img.extent.height == fi.extent.height;
    if (!same_size) return false;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const bool have_output = ensure_image(s, s.output, with_margin(sl.picture.extent), usage, "frame warp output");
    if (!have_output) return false;
    memory_barrier(fi.cmd);
    image_barrier(fi.cmd, s.output.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    extras::WarpInputs in;
    in.hudless = ngx_image(sl.hudless.img);
    in.depth = ngx_image(sl.wide_depth.img);
    in.depth_inverted = sl.depth_inverted;
    in.output = ngx_image(s.output);
    in.cameras = s.shown_cameras;
    widen(in.cameras.rendered_view_to_clip, sl.picture.extent);
    widen(in.cameras.target_view_to_clip, sl.picture.extent);
    const bool evaluated = extras::framewarp_evaluate(device().device(), fi.cmd, in);
    if (!evaluated) return false;
    memory_barrier(fi.cmd);
    image_barrier(fi.cmd, s.output.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const auto draw_scene = [&](PresentPass& pass, VkImageView target) {
        const VkExtent2D margin = margin_of(sl.picture.extent);
        const int32_t picture[4] = {static_cast<int32_t>(margin.width), static_cast<int32_t>(margin.height),
                                    static_cast<int32_t>(sl.picture.extent.width), static_cast<int32_t>(sl.picture.extent.height)};
        pass.record(fi.cmd, target, fi.extent, s.output.view, with_margin(sl.picture.extent), picture, true);
    };
    const bool composed = sl.with_ui && compose_ui(s, sl, fi, draw_scene);
    if (!composed) draw_scene(s.pass, fi.view);
    return true;
}

void report(State& s, Show show, bool warped) {
    s.warps += warped ? 1 : 0;
    s.repeats += show == Show::Again ? 1 : 0;
    s.generated += show == Show::Generated ? 1 : 0;
    s.overlay_generated += show == Show::Generated ? 1 : 0;
    s.overlay_game += show == Show::Game ? 1 : 0;
    s.presents += 1;
    const uint64_t now = FrameLimiter::now_ns();
    const bool generates = extras::framegen_dlss();
    const double overlay_s = static_cast<double>(now - s.overlay_ns) * 1e-9;
    if (generates && overlay_s >= 0.5) {
        extras::framegen_dlss_shown(s.overlay_game / overlay_s, (s.overlay_game + s.overlay_generated) / overlay_s, s.overlay_generated > 0);
        s.overlay_game = s.overlay_generated = 0;
        s.overlay_ns = now;
    }
    const double seconds = static_cast<double>(now - s.reported_ns) * 1e-9;
    if (seconds <= 5.0) return;
    if (generates)
        NXLOG_I(kTag, "DLSS Frame Generation: %.1f pictures shown per second, %.1f of them generated, %llu shown again", s.presents / seconds,
                s.generated / seconds, static_cast<unsigned long long>(s.repeats));
    else
        NXLOG_I(kTag, "Frame Warp: %llu pictures shown in 5 s, %llu warped, %llu between game frames", static_cast<unsigned long long>(s.presents),
                static_cast<unsigned long long>(s.warps), static_cast<unsigned long long>(s.repeats));
    s.presents = s.warps = s.repeats = s.generated = 0;
    s.reported_ns = now;
}

void present_slot(State& s, int index, Show show) {
    Slot& sl = s.slots[index];
    gfx::Renderer* rend = renderer();
    // @invariant set before trying: a slot that cannot be shown (minimised) waits for the next repeat instead of spinning
    s.shown_frame = sl.frame;
    s.shown_ns = FrameLimiter::now_ns();
    if (!rend || device().device_lost()) return;
    std::lock_guard<std::mutex> swapchain(s.swapchain_mu);
    if (FrameLimiter* lim = limiter()) lim->run_pre_frame_hook();
    gfx::FrameInfo fi;
    const bool began = rend->begin_frame(&fi);
    if (!began) return;
    s.width = fi.extent.width;
    s.height = fi.extent.height;
    s.format = static_cast<int>(fi.format);
    if (show == Show::Game && sl.has_camera) s.shown_cameras = extras::framewarp_cameras_now(sl.camera, sl.depth_mode >= 2);
    const bool pass_ready = ensure_pass(s, fi.format);
    const bool warped = pass_ready && sl.has_camera && show_warped(s, sl, fi);
    if (pass_ready && !warped) show_whole(s, show == Show::Generated ? sl.generated.img : sl.finished.img, fi);
    if (sl.has_camera) rend->set_scene_depth(sl.depth.img.view, VK_IMAGE_LAYOUT_GENERAL, false, sl.depth_mode);
    // @invariant a picture shown again or generated has no simulated frame: it must not take the next game frame's Reflex id
    if (extras::LowLatency* ll = extras::lowlat()) {
        if (show == Show::Game) ll->mark_next_present_shows(sl.sim);
        else ll->mark_next_present_extra();
    }
    gfx::Renderer::SubmitPrefix pre;
    pre.wait = s.fill_timeline;
    pre.wait_value = sl.filled;
    pre.extra_signal = s.read_timeline;
    pre.extra_signal_value = ++s.read_value;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        sl.read = s.read_value;
    }
    rend->end_frame(&pre);
    // @invariant the slot's next fill waits on this value on the GPU: it must be signalled even when the submit failed
    if (!pre.submitted && !device().device_lost()) signal_timeline(s.read_timeline, s.read_value);
    report(s, show, warped);
}

// Between a generated picture and its game picture: until half a game frame after the generated one was shown.
void wait_half_a_frame(State& s, uint64_t interval_ns) {
    const float refresh_hz = platform::display_refresh_hz();
    const uint64_t refresh_ns = refresh_hz > 0.0f ? static_cast<uint64_t>(1e9 / refresh_hz) : 0;
    // @invariant half a refresh early: vsync shows a picture at the next refresh, so one given on time lands a refresh late half the time
    const uint64_t early_ns = refresh_ns / 2;
    const uint64_t half_ns = interval_ns / 2;
    if (half_ns <= early_ns) return;
    const uint64_t due = s.shown_ns + half_ns - early_ns;
    std::unique_lock<std::mutex> lk(s.mu);
    for (uint64_t now = FrameLimiter::now_ns(); now < due && !s.stop; now = FrameLimiter::now_ns())
        s.cv.wait_for(lk, std::chrono::nanoseconds(due - now));
}

// The newest picture that the GPU has finished and the screen has not shown, or -1. Under mu.
int find_finished_picture(const State& s) {
    int found = -1;
    uint64_t newest_frame = s.shown_frame;
    for (int i = 0; i < kSlots; ++i) {
        const Slot& slot = s.slots[i];
        const bool is_newer = slot.frame > newest_frame;
        if (!is_newer || !timeline_reached(s.fill_timeline, slot.filled)) continue;
        found = i;
        newest_frame = slot.frame;
    }
    return found;
}

void presenter_loop() {
    State& s = state();
    for (;;) {
        int index = -1;
        bool fresh = false;
        {
            std::unique_lock<std::mutex> lk(s.mu);
            for (;;) {
                if (s.stop) return;
                if (s.newest < 0) {
                    s.cv.wait(lk);
                    continue;
                }
                // @invariant a picture is shown once the GPU has filled it: presenting it earlier holds the present past its refresh
                const int finished = find_finished_picture(s);
                if (finished >= 0) {
                    index = finished;
                    fresh = true;
                    break;
                }
                const uint64_t due = s.shown_ns + kRepeatNs;
                const uint64_t now = FrameLimiter::now_ns();
                if (s.shown >= 0 && now >= due) {
                    index = s.shown;
                    break;
                }
                const bool is_picture_coming = s.slots[s.newest].frame != s.shown_frame;
                const uint64_t until_due = due > now ? due - now : 0;
                const uint64_t poll = is_picture_coming ? (std::min)(until_due, 500000ull) : until_due;
                s.cv.wait_for(lk, std::chrono::nanoseconds(poll ? poll : 500000ull));
            }
            s.shown = index;
        }
        const bool generated_first = fresh && s.slots[index].has_generated;
        if (generated_first) {
            present_slot(s, index, Show::Generated);
            wait_half_a_frame(s, s.slots[index].interval_ns);
        }
        present_slot(s, index, fresh ? Show::Game : Show::Again);
    }
}

bool set_up(State& s) {
    if (s.set_up) return true;
    if (s.setup_failed) return false;
    s.setup_failed = true;
    gfx::Renderer* rend = renderer();
    if (!rend || rend->headless()) return false;
    s.fill_timeline = make_timeline();
    s.read_timeline = make_timeline();
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = device().queue_family();
    const VkResult pool_made = vkCreateCommandPool(device().device(), &pi, nullptr, &s.pool);
    VkCommandBuffer cbs[kSlots] = {};
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = s.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = kSlots;
    const VkResult buffers_made = pool_made == VK_SUCCESS ? vkAllocateCommandBuffers(device().device(), &ai, cbs) : pool_made;
    const bool timelines_made = s.fill_timeline && s.read_timeline;
    if (!timelines_made || buffers_made != VK_SUCCESS) {
        NXLOG_E(kTag, "the presenter's semaphores or command buffers were not made: the render thread shows the pictures");
        return false;
    }
    for (int i = 0; i < kSlots; ++i) s.slots[i].cb = cbs[i];
    s.width = rend->extent().width;
    s.height = rend->extent().height;
    s.format = static_cast<int>(rend->format());
    rend->present_on_own_queue(true);
    s.stop = false;
    s.presenter = std::thread(presenter_loop);
    s.set_up = true;
    s.setup_failed = false;
    NXLOG_I(kTag, "the presenter thread shows the pictures (the render thread only fills them)");
    return true;
}

void stop_presenter(State& s) {
    {
        std::lock_guard<std::mutex> lk(s.mu);
        s.stop = true;
    }
    s.cv.notify_all();
    if (s.presenter.joinable()) s.presenter.join();
}

// DLSS Frame Generation: the picture between the frame before and this one.
void generate_between(Slot& sl, VkCommandBuffer cb, const gfx::FrameInfo& fi) {
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const bool made = sl.generated.ensure(fi.extent, fi.format, usage, "frame generation picture");
    if (made) {
        sl.generated.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        sl.generated.to(cb, VK_IMAGE_LAYOUT_GENERAL);
    }
    memory_barrier(cb);
    const bool hdr = extras::hdr_state().output != extras::OutputKind::Sdr8;
    sl.has_generated = extras::framegen_dlss_generate(cb, ngx_image(sl.finished.img), ngx_image(sl.generated.img), hdr);
    memory_barrier(cb);
}

}  // namespace

void fw_note_depth(VkImage depth, VkExtent2D size, bool depth_inverted) {
    DepthSource& d = state().depth;
    d.image = depth;
    d.size = size;
    d.inverted = depth_inverted;
    d.mode = scene_depth_mode();
}

bool fw_presenter_owns() {
    State& s = state();
    const bool wanted = (extras::framewarp_ready() || extras::dlss_fg_ready()) && !device().device_lost();
    if (!wanted && s.set_up) {
        stop_presenter(s);
        if (gfx::Renderer* rend = renderer()) rend->present_on_own_queue(false);
        std::lock_guard<std::mutex> lk(s.mu);
        s.newest = s.shown = -1;
        s.set_up = false;
        s.setup_failed = true;
    }
    if (!wanted) return false;
    return set_up(s);
}

bool fw_fill_begin(Frame& f, gfx::FrameInfo* fi) {
    State& s = state();
    // @invariant one unfinished picture at most: with a slow GPU, every picture would be filled again before the presenter could show it
    wait_timeline(s.fill_timeline, s.fill_value);
    int index = -1;
    uint64_t last_read = 0;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        for (int i = 0; i < kSlots && index < 0; ++i)
            if (i != s.newest && i != s.shown) index = i;
        if (index < 0) return false;
        s.slots[index].frame = 0;
        last_read = s.slots[index].read;
    }
    Slot& sl = s.slots[index];
    // @invariant ensure() below may remake the images; its deferred destroy does not track the presenter's reads
    wait_timeline(s.read_timeline, last_read);
    vkResetCommandBuffer(sl.cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    const VkResult begun = vkBeginCommandBuffer(sl.cb, &bi);
    if (begun != VK_SUCCESS) return false;
    s.filling = index;
    s.filled_ok = false;
    *fi = gfx::FrameInfo();
    fi->cmd = sl.cb;
    fi->extent = VkExtent2D{s.width.load(), s.height.load()};
    fi->format = static_cast<VkFormat>(s.format.load());
    f.cb = sl.cb;
    return true;
}

void fw_fill_end(Texture* presented, Frame& f, const gfx::FrameInfo& fi, VkImageView src, const FwPresent& at,
                 const std::function<void(VkImageView, VkImageView)>& draw) {
    State& s = state();
    Slot& sl = s.slots[s.filling];
    const VkImageUsageFlags picture_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageUsageFlags wide_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    const auto draw_into = [&](TrackedImage& target, VkImageView source) {
        target.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        target.to(f.cb, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        draw(source, target.img.view);
        target.to(f.cb, VK_IMAGE_LAYOUT_GENERAL);
    };
    const auto widen_into = [&](TrackedImage& wide, VkImage source, VkRect2D picture, VkFormat format, const char* name) {
        const bool made = wide.ensure(with_margin(picture.extent), format, wide_usage, name);
        if (!made) return false;
        wide.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        wide.to(f.cb, VK_IMAGE_LAYOUT_GENERAL);
        memory_barrier(f.cb);
        copy_with_margin(f.cb, source, picture, wide.img.image);
        memory_barrier(f.cb);
        return true;
    };
    const bool made = sl.finished.ensure(fi.extent, fi.format, picture_usage, "frame warp finished");
    if (!made) return;
    memory_barrier(f.cb);
    draw_into(sl.finished, src);
    s.filled_ok = true;
    sl.has_generated = false;
    if (extras::framegen_dlss()) {
        sl.has_camera = false;
        generate_between(sl, f.cb, fi);
        return;
    }
    const DepthSource depth = s.depth;
    s.depth = DepthSource();
    const bool camera = at.camera && at.camera->valid;
    sl.has_camera = false;
    if (!camera || !depth.image) return;
    const VkImageUsageFlags depth_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const bool depth_made = sl.depth.ensure(depth.size, VK_FORMAT_R32_SFLOAT, depth_usage, "frame warp depth");
    if (!depth_made) return;
    sl.depth.to(f.cb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    // @invariant the present turns the lower-left origin picture upside down: the depth must be turned the same way
    const bool flip = window_origin_mode() == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT;
    const int32_t w = static_cast<int32_t>(depth.size.width), h = static_cast<int32_t>(depth.size.height);
    VkImageBlit b = {};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstSubresource = b.srcSubresource;
    b.srcOffsets[1] = {w, h, 1};
    b.dstOffsets[0] = {0, flip ? h : 0, 0};
    b.dstOffsets[1] = {w, flip ? 0 : h, 1};
    vkCmdBlitImage(f.cb, depth.image, VK_IMAGE_LAYOUT_GENERAL, sl.depth.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                   VK_FILTER_NEAREST);
    sl.depth.to(f.cb, VK_IMAGE_LAYOUT_GENERAL);
    const bool wide_depth_made = widen_into(sl.wide_depth, sl.depth.img.image, {{0, 0}, depth.size}, VK_FORMAT_R32_SFLOAT, "frame warp wide depth");
    if (!wide_depth_made) return;
    sl.depth_inverted = depth.inverted;
    sl.depth_mode = depth.mode;
    sl.camera = *at.camera;
    sl.picture = picture_rect(at, fi.extent);
    sl.with_ui = false;
    const VkImageView copy = hudless_view(presented, f, false);
    extras::Taau* taau = extras::Taau::get(device());
    const VkDescriptorSet set = copy && taau ? next_mask_set(s, taau) : VK_NULL_HANDLE;
    const VkImageUsageFlags mask_usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const bool hudless_made = set && s.drawn_hudless.ensure(fi.extent, fi.format, picture_usage, "frame warp drawn hudless");
    const bool mask_made = hudless_made && sl.ui_mask.ensure(fi.extent, VK_FORMAT_R8G8B8A8_UNORM, mask_usage, "frame warp ui mask");
    if (!mask_made) {
        sl.has_camera = widen_into(sl.hudless, sl.finished.img.image, sl.picture, fi.format, "frame warp hudless");
        return;
    }
    draw_into(s.drawn_hudless, copy);
    sl.ui_mask.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    sl.ui_mask.to(f.cb, VK_IMAGE_LAYOUT_GENERAL);
    memory_barrier(f.cb);
    taau->record_ui_mask(f.cb, set, sl.finished.img.view, s.drawn_hudless.img.view, sl.ui_mask.img.view, fi.extent);
    sl.has_camera = widen_into(sl.hudless, s.drawn_hudless.img.image, sl.picture, fi.format, "frame warp hudless");
    sl.with_ui = sl.has_camera;
}

void fw_fill_submit(gfx::Renderer::SubmitPrefix* pre) {
    State& s = state();
    Slot& sl = s.slots[s.filling];
    const int index = s.filling;
    s.filling = -1;
    extras::LowLatency* ll = extras::lowlat();
    // @invariant taken on every game present, shown or not: a sim left in flight stalls the game's next simulation
    sl.sim = ll ? ll->take_presented_sim() : 0;
    vkEndCommandBuffer(sl.cb);
    VkSemaphoreSubmitInfo waits[3] = {};
    uint32_t wait_count = 0;
    auto add_wait = [&](VkSemaphore sem, uint64_t value) {
        if (!sem) return;
        waits[wait_count] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        waits[wait_count].semaphore = sem;
        waits[wait_count].value = value;
        waits[wait_count].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        ++wait_count;
    };
    add_wait(pre->wait, pre->wait_value);
    add_wait(pre->extra_wait, pre->extra_wait_value);
    add_wait(s.read_timeline, sl.read);
    VkSemaphoreSubmitInfo signals[3] = {};
    uint32_t signal_count = 0;
    auto add_signal = [&](VkSemaphore sem, uint64_t value) {
        if (!sem) return;
        signals[signal_count] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        signals[signal_count].semaphore = sem;
        signals[signal_count].value = value;
        signals[signal_count].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        ++signal_count;
    };
    const uint64_t fill_value = ++s.fill_value;
    add_signal(pre->timeline, pre->value);
    add_signal(pre->extra_signal, pre->extra_signal_value);
    add_signal(s.fill_timeline, fill_value);
    std::vector<VkCommandBufferSubmitInfo> cbs(pre->count + 1, VkCommandBufferSubmitInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO});
    for (uint32_t i = 0; i < pre->count; ++i) cbs[i].commandBuffer = pre->cmds[i];
    cbs.back().commandBuffer = sl.cb;
    VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = wait_count;
    si.pWaitSemaphoreInfos = waits;
    si.commandBufferInfoCount = static_cast<uint32_t>(cbs.size());
    si.pCommandBufferInfos = cbs.data();
    si.signalSemaphoreInfoCount = signal_count;
    si.pSignalSemaphoreInfos = signals;
    VkResult r = VK_ERROR_DEVICE_LOST;
    if (!device().device_lost()) {
        std::lock_guard<std::mutex> lk(device().queue_mutex());
        r = vkQueueSubmit2(device().queue(), 1, &si, VK_NULL_HANDLE);
    }
    pre->submitted = r == VK_SUCCESS;
    device().note_device_lost(r, "frame warp fill (vkQueueSubmit2)");
    if (!pre->submitted) {
        if (!device().device_lost()) signal_timeline(s.fill_timeline, fill_value);
        return;
    }
    sl.filled = fill_value;
    if (!s.filled_ok) return;
    const uint64_t now = FrameLimiter::now_ns();
    const uint64_t since_last = (std::min)(now - s.last_fill_ns, kRepeatNs);
    s.last_fill_ns = now;
    s.interval_ns = s.interval_ns ? (s.interval_ns * 7 + since_last) / 8 : since_last;
    sl.interval_ns = s.interval_ns;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        sl.frame = ++s.frames;
        s.newest = index;
    }
    s.cv.notify_all();
}

std::mutex& fw_swapchain_mutex() {
    return state().swapchain_mu;
}

void fw_shutdown() {
    State& s = state();
    stop_presenter(s);
    if (gfx::Renderer* rend = renderer()) rend->present_on_own_queue(false);
    const VkDevice dev = device().device();
    wait_timeline(s.read_timeline, s.read_value);
    wait_timeline(s.fill_timeline, s.fill_value);
    for (Slot& sl : s.slots)
        for (TrackedImage* t : {&sl.finished, &sl.generated, &sl.hudless, &sl.ui_mask, &sl.depth, &sl.wide_depth})
            if (t->img.image) device().destroy_image(t->img);
    if (s.drawn_hudless.img.image) device().destroy_image(s.drawn_hudless.img);
    s.drawn_hudless = TrackedImage();
    for (gfx::Image* image : {&s.output, &s.composed}) {
        if (image->image) device().destroy_image(*image);
        *image = gfx::Image();
    }
    for (PresentPass* pass : {&s.pass, &s.ui_pass, &s.scene_pass}) pass->shutdown();
    if (s.pool) vkDestroyCommandPool(dev, s.pool, nullptr);
    if (s.mask_pool) vkDestroyDescriptorPool(dev, s.mask_pool, nullptr);
    if (s.fill_timeline) vkDestroySemaphore(dev, s.fill_timeline, nullptr);
    if (s.read_timeline) vkDestroySemaphore(dev, s.read_timeline, nullptr);
    extras::framewarp_shutdown();
    extras::dlss_fg_release();
    for (Slot& sl : s.slots) sl = Slot();
    s.pool = VK_NULL_HANDLE;
    s.mask_pool = VK_NULL_HANDLE;
    s.fill_timeline = s.read_timeline = VK_NULL_HANDLE;
    s.newest = s.shown = s.filling = -1;
    s.fill_value = s.read_value = s.frames = 0;
    s.shown_frame = s.shown_ns = 0;
    s.set_up = s.setup_failed = false;
}

}  // namespace nxrt::nvn::be::gpu
