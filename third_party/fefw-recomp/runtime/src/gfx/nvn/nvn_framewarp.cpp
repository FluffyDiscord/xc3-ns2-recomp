// SPDX-License-Identifier: GPL-3.0-or-later
#include "nvn_framewarp.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "extras/taau.h"
#include "nvn_hudless.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/log.h"
#include "nxrt/lowlat.h"
#include "nxrt/platform.h"

namespace nxrt::nvn::be::gpu {
namespace {

constexpr const char* kTag = "framewarp";
constexpr int kSlots = 3;   // the newest, the one on screen, the one being filled
constexpr uint64_t kRepeatWithoutWarpNs = 50000000ull;

struct Slot {
    TrackedImage finished, hudless, mask, depth;
    VkExtent2D depth_size = {};
    bool depth_inverted = false;
    int depth_mode = 0;    // scene_depth_mode(): 2 and 3 are NVN's -1..1 clip depth
    uint64_t sim = 0;      // the Reflex simulation id of its frame (0: none)
    bool with_hud = false, has_camera = false;
    extras::WarpCamera camera;
    VkRect2D picture = {};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    uint64_t filled = 0;   // fill timeline value of its last fill
    uint64_t read = 0;     // read timeline value of the last present that read it
    uint64_t frame = 0;    // the game frame it holds (counted from 1)
};

struct DepthSource {
    VkImage image = VK_NULL_HANDLE;
    VkExtent2D size = {};
    bool inverted = false;
    int mode = 0;
};

struct State {
    // render thread
    Slot slots[kSlots];
    DepthSource depth;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkSemaphore fill_timeline = VK_NULL_HANDLE, read_timeline = VK_NULL_HANDLE;
    uint64_t fill_value = 0, frames = 0;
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
    PresentPass pass;
    VkFormat pass_format = VK_FORMAT_UNDEFINED;
    gfx::Image output;
    uint64_t read_value = 0, shown_frame = 0, shown_ns = 0;
    bool warping = false;
    bool paced_by_acquire = false;   // FIFO: acquiring the next image waits for the display's refresh
    uint64_t warps = 0, repeats = 0, presents = 0, reported_ns = 0;   // since reported_ns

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

extras::WarpImage warp_image(const gfx::Image& i) {
    extras::WarpImage w;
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

uint64_t refresh_period_ns() {
    static uint64_t read_ns = 0;
    static double hz = 60.0;
    const uint64_t now = FrameLimiter::now_ns();
    if (now - read_ns > 1000000000ull) {
        read_ns = now;
        const double r = nxrt::platform::display_refresh_hz();
        hz = r >= 30.0 ? r : 60.0;
    }
    return static_cast<uint64_t>(1e9 / hz);
}

bool ensure_output(State& s, VkExtent2D e) {
    const bool same = s.output.image && s.output.extent.width == e.width && s.output.extent.height == e.height;
    if (same) return true;
    if (s.output.image) {
        wait_timeline(s.read_timeline, s.read_value);
        device().destroy_image(s.output);
        s.output = gfx::Image();
    }
    gfx::ImageDesc d;
    d.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    d.width = e.width;
    d.height = e.height;
    d.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    d.name = "frame warp output";
    std::string why;
    const VkResult made = device().create_image(d, &s.output, &why);
    if (made == VK_SUCCESS) return true;
    NXLOG_E(kTag, "frame warp output %ux%u: not made (%s)", e.width, e.height, why.c_str());
    s.output = gfx::Image();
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

void show_finished(State& s, const Slot& sl, const gfx::FrameInfo& fi) {
    const VkImage finished = sl.finished.img.image;
    image_barrier(fi.cmd, finished, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const int32_t whole[4] = {0, 0, 0, 0};
    const VkExtent2D size = {sl.finished.img.extent.width, sl.finished.img.extent.height};
    s.pass.set_flip_y(false);
    s.pass.record(fi.cmd, fi.view, fi.extent, sl.finished.img.view, size, whole, false);
    image_barrier(fi.cmd, finished, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
}

bool show_warped(State& s, const Slot& sl, const gfx::FrameInfo& fi) {
    const bool same_size = sl.finished.img.extent.width == fi.extent.width && sl.finished.img.extent.height == fi.extent.height;
    if (!same_size) return false;
    const bool have_output = ensure_output(s, fi.extent);
    if (!have_output) return false;
    memory_barrier(fi.cmd);
    image_barrier(fi.cmd, s.output.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    extras::WarpInputs in;
    in.hudless = warp_image(sl.with_hud ? sl.hudless.img : sl.finished.img);
    if (sl.with_hud) {
        in.backbuffer = warp_image(sl.finished.img);
        in.ui_color_alpha = warp_image(sl.mask.img);
    }
    in.picture = sl.picture;
    in.depth = warp_image(sl.depth.img);
    in.depth_size = sl.depth_size;
    in.depth_inverted = sl.depth_inverted;
    in.output = warp_image(s.output);
    in.cameras = extras::framewarp_cameras_now(sl.camera, sl.depth_mode >= 2);
    const bool evaluated = extras::framewarp_evaluate(device().device(), fi.cmd, in);
    if (!evaluated) return false;
    memory_barrier(fi.cmd);
    image_barrier(fi.cmd, s.output.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    // @invariant NGX writes only the picture's rectangle: copied back in place with keep_aspect, so the bars are cleared black
    const VkRect2D& p = sl.picture;
    const int32_t picture[4] = {p.offset.x, p.offset.y, static_cast<int32_t>(p.extent.width), static_cast<int32_t>(p.extent.height)};
    s.pass.set_flip_y(false);
    s.pass.record(fi.cmd, fi.view, fi.extent, s.output.view, fi.extent, picture, true);
    return true;
}

void present_slot(State& s, int index, bool fresh) {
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
    const gfx::PresentMode mode = rend->present_mode();
    s.paced_by_acquire = mode == gfx::PresentMode::Fifo || mode == gfx::PresentMode::FifoRelaxed;
    const bool pass_ready = ensure_pass(s, fi.format);
    const bool warped = pass_ready && sl.has_camera && show_warped(s, sl, fi);
    if (pass_ready && !warped) show_finished(s, sl, fi);
    if (sl.has_camera) rend->set_scene_depth(sl.depth.img.view, VK_IMAGE_LAYOUT_GENERAL, false, sl.depth_mode);
    // @invariant a picture shown again has no simulated frame: it must not take the next game frame's Reflex id
    if (extras::LowLatency* ll = extras::lowlat()) {
        if (fresh) ll->mark_next_present_shows(sl.sim);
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
    s.warping = warped;
    s.warps += warped ? 1 : 0;
    s.repeats += fresh ? 0 : 1;
    s.presents += 1;
    const uint64_t now = FrameLimiter::now_ns();
    const bool report_due = now - s.reported_ns > 5000000000ull;
    if (!report_due) return;
    NXLOG_I(kTag, "Frame Warp: %llu pictures shown in 5 s, %llu warped, %llu between game frames",
            static_cast<unsigned long long>(s.presents), static_cast<unsigned long long>(s.warps),
            static_cast<unsigned long long>(s.repeats));
    s.presents = s.warps = s.repeats = 0;
    s.reported_ns = now;
}

void presenter_loop() {
    State& s = state();
    for (;;) {
        int index = -1;
        bool fresh = false;
        // @invariant only FIFO's acquire waits for the refresh: mailbox and immediate need the timer or present unbounded
        const uint64_t refresh = s.paced_by_acquire ? 0 : refresh_period_ns();
        {
            std::unique_lock<std::mutex> lk(s.mu);
            for (;;) {
                if (s.stop) return;
                if (s.newest < 0) {
                    s.cv.wait(lk);
                    continue;
                }
                const Slot& newest = s.slots[s.newest];
                const bool new_picture = newest.frame != s.shown_frame;
                // @invariant a picture is shown once the GPU has filled it: presenting it earlier holds the present past its refresh
                const bool new_picture_ready = new_picture && timeline_reached(s.fill_timeline, newest.filled);
                if (new_picture_ready) {
                    index = s.newest;
                    fresh = true;
                    break;
                }
                const int again = new_picture ? s.shown : s.newest;
                const bool warp_again = again >= 0 && s.warping && s.slots[again].has_camera;
                const uint64_t due = s.shown_ns + (warp_again ? refresh : kRepeatWithoutWarpNs);
                const uint64_t now = FrameLimiter::now_ns();
                if (again >= 0 && now >= due) {
                    index = again;
                    break;
                }
                const uint64_t until_due = due > now ? due - now : 0;
                const uint64_t poll = new_picture ? (std::min)(until_due, 500000ull) : until_due;
                s.cv.wait_for(lk, std::chrono::nanoseconds(poll ? poll : 500000ull));
            }
            s.shown = index;
        }
        present_slot(s, index, fresh);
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
        NXLOG_E(kTag, "Frame Warp: the presenter's semaphores or command buffers were not made: the picture is shown unwarped");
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
    NXLOG_I(kTag, "Frame Warp: the presenter thread shows the pictures (the render thread only fills them)");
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
    const bool wanted = extras::framewarp_ready() && !device().device_lost();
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
    int index = -1;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        for (int i = 0; i < kSlots && index < 0; ++i)
            if (i != s.newest && i != s.shown) index = i;
    }
    if (index < 0) return false;
    Slot& sl = s.slots[index];
    uint64_t last_read = 0;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        last_read = sl.read;
    }
    wait_timeline(s.fill_timeline, sl.filled);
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
    const VkImageUsageFlags picture_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const bool made = sl.finished.ensure(fi.extent, fi.format, picture_usage, "frame warp finished");
    if (!made) return;
    memory_barrier(f.cb);
    sl.finished.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    sl.finished.to(f.cb, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    draw(src, sl.finished.img.view);
    sl.finished.to(f.cb, VK_IMAGE_LAYOUT_GENERAL);
    s.filled_ok = true;
    const DepthSource depth = s.depth;
    s.depth = DepthSource();
    const bool camera = at.camera && at.camera->valid;
    sl.has_camera = false;
    if (!camera || !depth.image) return;
    const VkImageUsageFlags depth_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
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
    sl.depth_size = depth.size;
    sl.depth_inverted = depth.inverted;
    sl.depth_mode = depth.mode;
    sl.camera = *at.camera;
    sl.picture = picture_rect(at, fi.extent);
    sl.has_camera = true;
    const VkImageView copy = hudless_view(presented, f, false);
    extras::Taau* taau = extras::Taau::get(device());
    const VkDescriptorSet set = copy && taau ? next_mask_set(s, taau) : VK_NULL_HANDLE;
    sl.with_hud = false;
    if (!set) return;
    const bool hudless_made = sl.hudless.ensure(fi.extent, fi.format, picture_usage, "frame warp hudless");
    const VkImageUsageFlags mask_usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const bool mask_made = hudless_made && sl.mask.ensure(fi.extent, VK_FORMAT_R8G8B8A8_UNORM, mask_usage, "frame warp hud mask");
    if (!mask_made) return;
    sl.with_hud = true;
    sl.hudless.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    sl.hudless.to(f.cb, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    draw(copy, sl.hudless.img.view);
    sl.hudless.to(f.cb, VK_IMAGE_LAYOUT_GENERAL);
    sl.mask.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    sl.mask.to(f.cb, VK_IMAGE_LAYOUT_GENERAL);
    memory_barrier(f.cb);
    taau->record_ui_mask(f.cb, set, sl.finished.img.view, sl.hudless.img.view, sl.mask.img.view, fi.extent);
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
    sl.frame = ++s.frames;
    {
        std::lock_guard<std::mutex> lk(s.mu);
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
        for (TrackedImage* t : {&sl.finished, &sl.hudless, &sl.mask, &sl.depth})
            if (t->img.image) device().destroy_image(t->img);
    if (s.output.image) device().destroy_image(s.output);
    s.pass.shutdown();
    if (s.pool) vkDestroyCommandPool(dev, s.pool, nullptr);
    if (s.mask_pool) vkDestroyDescriptorPool(dev, s.mask_pool, nullptr);
    if (s.fill_timeline) vkDestroySemaphore(dev, s.fill_timeline, nullptr);
    if (s.read_timeline) vkDestroySemaphore(dev, s.read_timeline, nullptr);
    extras::framewarp_shutdown();
    for (Slot& sl : s.slots) sl = Slot();
    s.output = gfx::Image();
    s.pool = VK_NULL_HANDLE;
    s.mask_pool = VK_NULL_HANDLE;
    s.fill_timeline = s.read_timeline = VK_NULL_HANDLE;
    s.newest = s.shown = s.filling = -1;
    s.fill_value = s.read_value = s.frames = 0;
    s.shown_frame = s.shown_ns = 0;
    s.set_up = s.setup_failed = false;
}

}  // namespace nxrt::nvn::be::gpu
