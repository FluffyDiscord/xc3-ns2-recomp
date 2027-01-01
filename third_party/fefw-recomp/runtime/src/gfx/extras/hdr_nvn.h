// SPDX-License-Identifier: GPL-3.0-or-later
// What the NVN back end asks of the HDR scene pipeline (S14). Two questions, both answered from the HdrState the renderer published:
//   hdr_promote_target   should this render target be kept as float16 instead of 8-bit sRGB?
//   hdr_tonemap_variant  the HDR variant of a fragment shader (the tone-map shader), or empty when the shader is not one
#pragma once
#include <volk.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace nxrt::extras {

// The format to use instead of `chosen` for a texture: VK_FORMAT_R16G16B16A16_SFLOAT for the colour render targets of the post chain (8-bit sRGB,
// created compressible or for display, single 2D level) while the HDR scene is active; VK_FORMAT_UNDEFINED otherwise.
VkFormat hdr_promote_target(VkFormat chosen, int nvn_texture_flags, bool is_2d, uint32_t levels, uint32_t layers, uint32_t samples, bool nvn_format_is_srgb);

// SPIR-V of the variant of the fragment shader `words` (hash for the log), or false when it is not the tone-map shader: the HDR variant while the
// HDR scene is active and the picture is not shown as SDR, else the SDR deband variant of XC3's tone map ([display] deband, read when the
// module is made).
bool hdr_tonemap_variant(const std::vector<uint32_t>& words, const std::string& hash, std::vector<uint32_t>& out, bool shown_as_sdr = false);
// True when hdr_tonemap_variant can make a variant at all (the HDR scene is active, or the SDR deband is on).
bool tonemap_variant_wanted();
// [display] deband as it was when the first shader module was made.
bool sdr_deband_on();

// True when `words` is the game's tone-map fragment shader (the structural match of hdr_tonemap_patch.h); cached by hash. Independent of the HDR scene.
bool hdr_is_tonemap(const std::string& hash, const std::function<std::vector<uint32_t>()>& read_words);   // read_words: only for a hash asked the first time

// True once a clipping LUT tone map (XC3) was given its HDR variant ([hdr] keep_highlights): the game's 8-bit post targets after it (the upscaler's
// output, the window) are then made float16 so the highlights above 1 reach the output pass.
bool hdr_highlights_kept();
// True when the fragment shader with this hash was given an HDR variant (hdr_tonemap_variant).
bool hdr_tonemap_patched(const std::string& hash);

// Scene upscaler (S14): the game renders the 3D scene below the output size ([upscale] scene_scale, the game's dynamic-resolution path) and its tone-map
// pass reads that small HDR target and writes the full-size window texture. With FSR 1 or NIS on, the replay runs that upscaler on the HDR target first and the
// tone-map draw reads the result instead of the small target (the game's bilinear filter is bypassed).
bool scene_upscale_wanted();                          // the upscale mode is FSR 1 or NIS
class SpatialUpscaler;
// The upscaler of the current mode for in -> out (created on first use; gfx_device is the gfx::Device of the NVN back end). NIS covers 1x to 2x per side;
// beyond that, or when NIS failed to start, FSR 1 is used.
SpatialUpscaler* scene_upscaler(void* gfx_device, VkExtent2D in, VkExtent2D out);
float scene_upscale_prescale();                       // pre-exposure scene colour is about 10x smaller than the display-referred range

}  // namespace nxrt::extras
