// SPDX-License-Identifier: GPL-3.0-or-later
#include "extras/framegen_dlss.h"

#include <atomic>
#include <limits>

#include "extras/framegen.h"
#include "nxrt/log.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "framegen";
constexpr const char* kName = "DLSS Frame Generation";

struct State {
    NgxCore core;
    bool ready = false;
    std::atomic<bool> off{false};   // NVIDIA's runtime missing or refused: off for the session
    NVSDK_NGX_Handle* feature = nullptr;
    uint32_t width = 0, height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    unsigned long long frame_id = 0;
    NVSDK_NGX_Resource_VK picture{}, hudless{}, depth{}, motion{}, output{};
    float identity[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
};

State& st() {
    static State s;
    return s;
}

bool create(State& s, gfx::Device& device, VkCommandBuffer cb, const NgxImage& picture) {
    const bool same = s.feature && s.width == picture.width && s.height == picture.height && s.format == picture.format;
    if (same) return true;
    if (s.feature) {
        device.wait_idle();
        s.core.release(s.feature);
        s.feature = nullptr;
    }
    NVSDK_NGX_Parameter* p = s.core.params;
    p->Set("CreationNodeMask", 1u);
    p->Set("VisibilityNodeMask", 1u);
    p->Set("Width", picture.width);
    p->Set("Height", picture.height);
    p->Set("DLSSG.BackbufferFormat", static_cast<unsigned int>(picture.format));
    p->Set("DLSSG.DynamicResolution", 0u);
    p->Set("DLSSG.InternalWidth", 0u);
    p->Set("DLSSG.InternalHeight", 0u);
    const NVSDK_NGX_Result r = s.core.create(device.device(), cb, NVSDK_NGX_Feature_FrameGeneration, p, &s.feature);
    if (NVSDK_NGX_FAILED(r) || !s.feature) {
        NXLOG_W(kTag, "%s off: NVIDIA's runtime refused it at %ux%u, format %d (0x%08x); it needs an RTX 40 or newer GPU", kName, picture.width,
                picture.height, static_cast<int>(picture.format), static_cast<unsigned>(r));
        s.feature = nullptr;
        s.off = true;
        return false;
    }
    s.width = picture.width;
    s.height = picture.height;
    s.format = picture.format;
    NXLOG_I(kTag, "%s: feature created at %ux%u", kName, s.width, s.height);
    return true;
}

void set_camera(NVSDK_NGX_Parameter* p, State& s, float aspect) {
    // The motion vectors include the camera's motion, so NVIDIA's runtime needs no camera of its own.
    for (const char* matrix : {"DLSSG.CameraViewToClip", "DLSSG.ClipToCameraView", "DLSSG.ClipToLensClip", "DLSSG.ClipToPrevClip", "DLSSG.PrevClipToClip"})
        p->Set(matrix, static_cast<void*>(s.identity));
    for (const char* zero : {"DLSSG.CameraPinholeOffsetX", "DLSSG.CameraPinholeOffsetY", "DLSSG.CameraPosX", "DLSSG.CameraPosY", "DLSSG.CameraPosZ",
                             "DLSSG.CameraUpX", "DLSSG.CameraUpZ", "DLSSG.CameraRightY", "DLSSG.CameraRightZ", "DLSSG.CameraFwdX", "DLSSG.CameraFwdY"})
        p->Set(zero, 0.0f);
    for (const char* one : {"DLSSG.CameraUpY", "DLSSG.CameraRightX", "DLSSG.CameraFwdZ", "DLSSG.CameraFOV"}) p->Set(one, 1.0f);
    p->Set("DLSSG.CameraNear", 0.1f);
    p->Set("DLSSG.CameraFar", 1000.0f);
    p->Set("DLSSG.CameraAspectRatio", aspect);
    p->Set("DLSSG.CameraMotionIncluded", 1u);
}

}  // namespace

bool dlss_fg_available() { return framegen_dlss() && !st().off.load(); }

bool dlss_fg_ready() {
    if (!dlss_fg_available()) return false;
    State& s = st();
    if (s.ready) return true;
    std::lock_guard<std::mutex> ngx(ngx_mutex());
    const NgxLoad loaded = ngx_load("nvngx_dlssg.dll", kName, &s.core);
    s.ready = loaded == NgxLoad::Ready;
    if (loaded == NgxLoad::Unusable) s.off = true;
    return s.ready;
}

bool dlss_fg_evaluate(gfx::Device& device, VkCommandBuffer cb, const DlssFgInputs& in) {
    if (!dlss_fg_ready()) return false;
    State& s = st();
    std::lock_guard<std::mutex> ngx(ngx_mutex());
    if (!create(s, device, cb, in.picture)) return false;
    NVSDK_NGX_Parameter* p = s.core.params;
    p->Set("DLSSG.Backbuffer", static_cast<void*>(ngx_resource(s.picture, in.picture, false)));
    p->Set("DLSSG.HUDLess", static_cast<void*>(ngx_resource(s.hudless, in.hudless, false)));
    p->Set("DLSSG.Depth", static_cast<void*>(ngx_resource(s.depth, in.depth, false)));
    p->Set("DLSSG.MVecs", static_cast<void*>(ngx_resource(s.motion, in.motion, false)));
    p->Set("DLSSG.OutputInterpolated", static_cast<void*>(ngx_resource(s.output, in.output, true)));
    for (const char* unused : {"DLSSG.UI", "DLSSG.UIAlpha", "DLSSG.BidirectionalDistortionField", "DLSSG.OutputReal", "DLSSG.OutputDisableInterpolation"})
        p->Set(unused, static_cast<void*>(nullptr));
    set_camera(p, s, static_cast<float>(in.picture.width) / static_cast<float>(in.picture.height));
    p->Set("DLSSG.MultiFrameCount", 1u);
    p->Set("DLSSG.MultiFrameIndex", 1u);
    p->Set("DLSSG.BackbufferFrameID", ++s.frame_id);
    p->Set("DLSSG.JitterOffsetX", in.jitter_px[0]);
    p->Set("DLSSG.JitterOffsetY", in.jitter_px[1]);
    p->Set("DLSSG.MvecScaleX", in.motion_to_px[0]);
    p->Set("DLSSG.MvecScaleY", in.motion_to_px[1]);
    p->Set("DLSSG.MvecInvalidValue", std::numeric_limits<float>::max());
    p->Set("DLSSG.MinRelativeLinearDepthObjectSeparation", 40.0f);
    p->Set("DLSSG.ColorBuffersHDR", in.hdr ? 1u : 0u);
    p->Set("DLSSG.DepthInverted", in.depth_inverted ? 1u : 0u);
    p->Set("DLSSG.Reset", in.reset ? 1u : 0u);
    for (const char* clear : {"DLSSG.AutomodeOverrideReset", "DLSSG.NotRenderingGameFrames", "DLSSG.OrthoProjection", "DLSSG.MvecDilated",
                              "DLSSG.MvecJittered", "DLSSG.MenuDetectionEnabled", "DLSSG.EvalFlags"})
        p->Set(clear, 0u);
    const NVSDK_NGX_Result r = s.core.evaluate(cb, s.feature, p, nullptr);
    if (NVSDK_NGX_FAILED(r)) {
        NXLOG_W(kTag, "%s off: evaluate failed (0x%08x)", kName, static_cast<unsigned>(r));
        s.off = true;
        return false;
    }
    if (s.frame_id == 1)
        NXLOG_I(kTag, "%s: first picture generated (%ux%u, depth and motion %ux%u, %s)", kName, s.width, s.height, in.depth.width, in.depth.height,
                in.hudless.image ? "with the scene before the UI" : "UI not known apart");
    return true;
}

void dlss_fg_release() {
    State& s = st();
    std::lock_guard<std::mutex> ngx(ngx_mutex());
    if (s.feature) s.core.release(s.feature);
    s.feature = nullptr;
}

}  // namespace nxrt::extras
