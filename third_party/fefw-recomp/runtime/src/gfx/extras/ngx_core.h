// SPDX-License-Identifier: GPL-3.0-or-later
// NVIDIA's NGX core as Streamline loaded and initialised it for DLSS, for the features the runtime evaluates itself: Frame Warp
// (framewarp.cpp) and DLSS Frame Generation (framegen_dlss.cpp).
#pragma once
#include <volk.h>

#include <mutex>
#include <string>

#include "../../../third_party/nvidia_streamline/ngx/nvsdk_ngx_vk.h"

namespace nxrt::extras {

struct NgxCore {
    NVSDK_NGX_Result(NVSDK_CONV* create)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**) = nullptr;
    NVSDK_NGX_Result(NVSDK_CONV* evaluate)(VkCommandBuffer, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback) = nullptr;
    NVSDK_NGX_Result(NVSDK_CONV* release)(NVSDK_NGX_Handle*) = nullptr;
    NVSDK_NGX_Parameter* params = nullptr;   // the caller's own set
};

struct NgxImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;
};

enum class NgxLoad { NotYet, Unusable, Ready };   // NotYet: the core comes with DLSS's first use, ask again later

// The core for the feature in `library` (a DLL in Streamline's folder); an unusable one is logged once with `feature_name`.
NgxLoad ngx_load(const char* library, const char* feature_name, NgxCore* core);

// Points r at the image (GENERAL layout); null without an image.
NVSDK_NGX_Resource_VK* ngx_resource(NVSDK_NGX_Resource_VK& r, const NgxImage& i, bool read_write);

// @invariant held around every NGX call: NGX is not safe to call from two threads at once
std::mutex& ngx_mutex();

}  // namespace nxrt::extras
