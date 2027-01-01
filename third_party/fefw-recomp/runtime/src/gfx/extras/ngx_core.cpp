// SPDX-License-Identifier: GPL-3.0-or-later
#include "extras/ngx_core.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "nxrt/log.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "ngx";

std::string folder_of_module(const wchar_t* module) {
    HMODULE h = GetModuleHandleW(module);
    if (!h) return {};
    char path[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(h, path, MAX_PATH);
    std::string p(path, n);
    const size_t slash = p.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : p.substr(0, slash + 1);
}

}  // namespace

std::mutex& ngx_mutex() {
    static std::mutex mu;
    return mu;
}

NgxLoad ngx_load(const char* library, const char* feature_name, NgxCore* core) {
    const std::string folder = folder_of_module(L"sl.interposer.dll");
    if (folder.empty()) {
        NXLOG_W(kTag, "%s off: DLSS (Streamline) is not running; choose [dlss] upscaler = dlss", feature_name);
        return NgxLoad::Unusable;
    }
    const DWORD found = GetFileAttributesA((folder + library).c_str());
    if (found == INVALID_FILE_ATTRIBUTES) {
        NXLOG_W(kTag, "%s off: put NVIDIA's %s in %s", feature_name, library, folder.c_str());
        return NgxLoad::Unusable;
    }
    HMODULE module = GetModuleHandleW(L"_nvngx.dll");
    if (!module) module = GetModuleHandleW(L"nvngx.dll");
    if (!module) return NgxLoad::NotYet;
    using Allocate = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
    const auto allocate = reinterpret_cast<Allocate>(GetProcAddress(module, "NVSDK_NGX_VULKAN_AllocateParameters"));
    core->create = reinterpret_cast<decltype(core->create)>(GetProcAddress(module, "NVSDK_NGX_VULKAN_CreateFeature1"));
    core->evaluate = reinterpret_cast<decltype(core->evaluate)>(GetProcAddress(module, "NVSDK_NGX_VULKAN_EvaluateFeature"));
    core->release = reinterpret_cast<decltype(core->release)>(GetProcAddress(module, "NVSDK_NGX_VULKAN_ReleaseFeature"));
    if (!allocate || !core->create || !core->evaluate || !core->release) {
        NXLOG_W(kTag, "%s off: the NGX core lacks the Vulkan feature calls", feature_name);
        return NgxLoad::Unusable;
    }
    const NVSDK_NGX_Result r = allocate(&core->params);
    if (NVSDK_NGX_FAILED(r) || !core->params) {
        NXLOG_W(kTag, "%s off: NGX parameters not allocated (0x%08x)", feature_name, static_cast<unsigned>(r));
        return NgxLoad::Unusable;
    }
    NXLOG_I(kTag, "%s: NVIDIA's %s found in %s, NGX core ready", feature_name, library, folder.c_str());
    return NgxLoad::Ready;
}

NVSDK_NGX_Resource_VK* ngx_resource(NVSDK_NGX_Resource_VK& r, const NgxImage& i, bool read_write) {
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

}  // namespace nxrt::extras
