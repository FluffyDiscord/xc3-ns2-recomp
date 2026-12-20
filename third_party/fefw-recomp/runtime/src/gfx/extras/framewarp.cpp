// SPDX-License-Identifier: GPL-3.0-or-later
#include "extras/framewarp.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>
#include <mutex>
#include <string>

#include "extras/framegen.h"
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
bool load(State& s) {
    if (s.tried) return s.usable;
    s.tried = true;
    const std::string sl_dir = folder_of_module(L"sl.interposer.dll");
    if (sl_dir.empty()) {
        NXLOG_W(kTag, "Frame Warp off: DLSS (Streamline) is not running; choose [dlss] upscaler = dlss");
        return false;
    }
    if (GetFileAttributesA((sl_dir + "nvngx_latewarp.dll").c_str()) == INVALID_FILE_ATTRIBUTES) {
        NXLOG_W(kTag, "Frame Warp off: put NVIDIA's nvngx_latewarp.dll in %s", sl_dir.c_str());
        return false;
    }
    HMODULE core = GetModuleHandleW(L"_nvngx.dll");
    if (!core) core = GetModuleHandleW(L"nvngx.dll");
    if (!core) {
        NXLOG_W(kTag, "Frame Warp off: NVIDIA's NGX core is not loaded (DLSS did not start)");
        return false;
    }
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

void subrect(NVSDK_NGX_Parameter* p, const char* key, uint32_t w, uint32_t h) {
    char name[96];
    std::snprintf(name, sizeof name, "%s.Subrect.Base.X", key);
    p->Set(name, 0u);
    std::snprintf(name, sizeof name, "%s.Subrect.Base.Y", key);
    p->Set(name, 0u);
    std::snprintf(name, sizeof name, "%s.Subrect.Width", key);
    p->Set(name, w);
    std::snprintf(name, sizeof name, "%s.Subrect.Height", key);
    p->Set(name, h);
}

}  // namespace

bool framewarp_evaluate(VkDevice device, VkCommandBuffer cb, const WarpInputs& in) {
    State& s = st();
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
    subrect(p, "Latewarp.Output", in.output.width, in.output.height);
    subrect(p, "Latewarp.HudlessColor", in.hudless.width, in.hudless.height);
    subrect(p, "Latewarp.Depth", depth_w, depth_h);
    subrect(p, "Latewarp.Backbuffer", with_hud ? in.backbuffer.width : 0, with_hud ? in.backbuffer.height : 0);
    subrect(p, "Latewarp.UIColorAlpha", with_hud ? in.ui_color_alpha.width : 0, with_hud ? in.ui_color_alpha.height : 0);
    subrect(p, "Latewarp.NoWarpMask", 0, 0);
    subrect(p, "Latewarp.MV", 0, 0);
    s.cameras = in.cameras;   // the runtime copies them during the evaluate call
    p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(s.cameras.target_world_to_view));
    p->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(s.cameras.target_view_to_clip));
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(s.cameras.rendered_world_to_view));
    p->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(s.cameras.rendered_view_to_clip));
    p->Set("Latewarp.MatrixBuffer", static_cast<void*>(nullptr));
    p->Set("Latewarp.DepthInverted", in.depth_inverted ? 1u : 0u);
    p->Set("Latewarp.EvalFlags", 0u);
    p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    p->Set("Latewarp.IsRenderedFrame", in.rendered_frame ? 1u : 0u);
    p->Set("Latewarp.FrameID", ++s.frame_id);
    const NVSDK_NGX_Result r = s.evaluate(cb, s.feature, p, nullptr);
    if (NVSDK_NGX_FAILED(r)) {
        NXLOG_W(kTag, "Frame Warp: evaluate failed (0x%08x), off", static_cast<unsigned>(r));
        s.usable = false;
        return false;
    }
    if (++s.evaluations == 1) NXLOG_I(kTag, "Frame Warp: first evaluation recorded (%ux%u, depth %ux%u)", s.width, s.height, depth_w, depth_h);
    return true;
}

}  // namespace nxrt::extras
