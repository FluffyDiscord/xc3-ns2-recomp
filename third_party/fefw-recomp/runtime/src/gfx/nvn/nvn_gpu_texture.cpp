// SPDX-License-Identifier: GPL-3.0-or-later
// Texture images of the NVN back end (render thread only). Each be::Texture gets one VkImage on first use (tex_gpu). The image is
// created without a view: every view (sampled, attachment, present alias) is made here and cached on the TexGpu. Formats: the NVN
// format when the GPU has it, its vk_fallback when the GPU refuses it, ASTC as BC7 when the GPU has no ASTC.
// Uploads: prepare_texture (nvn_texdata.cpp) gives the bytes, they go through a staging buffer into one buffer-to-image copy per
// level. Layouts are tracked per image (all levels and layers share one layout). Samplers are cached by their NVN state.
// Readback (download_texture) copies a render target back and tiles it into the game's storage.
#include <mutex>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/render_quality.h"
#include "nxrt/ftrace.h"
#include "nxrt/gfx_tuning.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/write_watch.h"
#include "vk_gauges.h"
#include "nvn_enums.h"
#include "nvn_format.h"
#include "nvn_gpu_internal.h"
#include "extras/hdr_nvn.h"
#include "nvn_texdata.h"
#include "nvn_texprep.h"
#include "nvn_texup.h"
#include "nvn_texture_layout.h"
#include "tegra_tiling.h"
#include "astc2bc7.h"

namespace nxrt::nvn::be {

// The Vulkan side of a texture: Texture::gpu points to it (created by gpu::tex_gpu, freed by gpu::tex_destroy).
static std::mutex g_live_mu;
static std::set<struct TexGpu*> g_live_set;

struct TexGpu {
    bool promoted = false;                              // HDR scene pipeline: an 8-bit sRGB render target kept as RGBA16F (src/gfx/extras/hdr_nvn.h)
    bool float_tried = false;                           // tex_promote_float could not make the float16 image
    gfx::Image img;                                     // the image; created without a view (views are cached below)
    const FormatInfo* fmt = nullptr;
    VkFormat format = VK_FORMAT_UNDEFINED;              // the image format: the NVN one, its fallback, or BC7 for ASTC
    VkImageType type = VK_IMAGE_TYPE_2D;
    VkExtent3D base = {1, 1, 1};                        // level 0 extent (depth for 3D images)
    uint32_t levels = 1, layers = 1;
    VkImageUsageFlags usage = 0;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;   // tracked layout (the same for every level and layer)
    bool failed = false;                                // no image: the texture is not usable on the GPU (logged once)
    bool transcoded = false;                            // ASTC stored as BC7
    bool mutable_fmt = false;                           // sRGB and UNORM views of the image are allowed
    bool cube = false;                                  // created with CUBE_COMPATIBLE
    bool depth = false;                                 // depth and/or stencil aspect
    bool uploaded = false;                              // the image holds the storage's content (or the black fallback)
    bool gpu_written = false;                           // rendered by the GPU since the CPU last wrote the storage
    float scale = 1.0f;                                 // resolution scale: base is the NVN size times this ([gfx] render_scale, render targets only)
    bool scale_blocked = false;                         // was scaled, brought back to 1 (bound as a storage image, or paired with an unscaled target)
    std::map<std::array<uint32_t, 12>, VkImageView> views;
    std::map<VkFormat, bool> sampled_formats;
    VkFormat last_sampled_fmt = VK_FORMAT_MAX_ENUM;     // sampled_formats' last answer (render thread, [nvn] lean_draws)
    bool last_sampled_ok = false;                       // ... and what it said, so a repeated format costs no map lookup
    std::array<uint32_t, 12> last_key = {};             // view_for's last answer (render thread): most lookups repeat it (rt agent)
    VkImageView last_view = VK_NULL_HANDLE;
    gpu::ViewRequest last_req = {};                     // tex_sampled_view's last request (render thread MRU fast path)
    VkImageView last_req_view = VK_NULL_HANDLE;
    bool last_req_valid = false;
    int refs = 1;                                      // texture objects over the same storage share one image (render thread)
    int owners = 1;                                    // the live (not yet released) texture objects among them (tex_release)
    std::vector<Ref<Texture>> borrowers;               // released texture objects drawn through this image, let go with the last owner
    struct SparseState* sparse = nullptr;               // a sparse-residency image (a big texture of a virtual pool), else null
    // CPU-streamed textures (tex_ensure_current): uploads for CPU writes that came at most kStreamGap presents apart, in a row
    uint32_t cpu_streak = 0, cpu_upload_at = 0;
    bool streamed = false;                              // rewritten by the CPU frame after frame: not write-watched, read again once per present
    uint32_t streamed_at = 0;                           // present count of the last read in that mode
    bool untiled = false;                               // the last upload went through gpu_untile (cheap enough to repeat every frame)
    // What happened to the image's content (trace_dump_prepared writes it into the texdump .txt: "never uploaded" vs "uploaded zeros" vs
    // "the GPU wrote it" vs "a copy that did not land" are told apart there; XC3 port, 2026-11-10).
    uint32_t h_uploads = 0, h_zero_fills = 0, h_gpu_writes = 0, h_fail_clears = 0;
    uint32_t h_ensure = 0, h_skip_uploaded = 0, h_skip_gpu = 0, h_overflow = 0;
    uint32_t h_last_layers = 0, h_last_regions = 0;
    uint64_t h_last_bytes = 0, h_last_nonzero = 0;
};

// A virtual-pool texture too big to back fully (Mario Kart World's terrain virtual texture caches: 8192x8192 arrays of 68 layers, 1.4 to
// 5.8 GB, of which a few hundred MB of tiles are mapped) is a Vulkan sparse-residency image. Host sparse blocks get device memory when a
// mapped guest tile lands on them; the mip tail and the levels whose guest tiles are not whole GOB-block runs are bound at creation.
struct SparseState {
    VkDeviceSize page = 0x10000;                        // bytes of one sparse block (the image's memory alignment)
    uint32_t mem_type = 0;
    VkExtent3D gran = {1, 1, 1};                        // texels of one sparse block
    uint32_t tail_first = 0;                            // first level of the mip tail
    VkDeviceSize tail_size = 0, tail_offset = 0, tail_stride = 0;
    bool single_tail = false;
    std::vector<VkDeviceMemory> chunks;                 // device memory the blocks are suballocated from
    VkDeviceSize chunk_used = 0, chunk_size = 0;
    std::set<uint64_t> bound;                           // (layer, level, block y, block x) of the bound blocks
    TexLayout L;                                        // the guest layout
    std::vector<VkSparseImageMemoryBind> binds;         // waiting for the next flush
    std::vector<VkSparseMemoryBind> opaque;
    uint64_t bytes = 0;                                 // device memory bound
    uint64_t tiles_uploaded = 0;
};

Texture::~Texture() {
    if (gpu) gpu::destroy_texture_gpu(gpu);
    gpu = nullptr;
}

namespace gpu {
namespace {

constexpr const char* kTag = "nvn.tex";
std::atomic<uint64_t> g_live_images{0};
nxrt::GaugeCounter g_gauge_textures_live("nvn.textures_live");               // TexGpu objects alive (g_live_set)
nxrt::GaugeCounter g_gauge_texture_snapshots("nvn.texture_snapshots");       // debug snapshots kept (g_snaps; the list never shrinks)

// Logs a message only the first time its key is seen (render thread only).
bool first_time(const std::string& key) {
    static std::set<std::string> seen;
    return seen.insert(key).second;
}

uint64_t div_up(uint64_t a, uint64_t b) { return (a + b - 1) / b; }

// ---- formats -------------------------------------------------------------------------------------------------------------
bool is_block_format(VkFormat f) {
    return (f >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && f <= VK_FORMAT_BC7_SRGB_BLOCK) ||
           (f >= VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK && f <= VK_FORMAT_EAC_R11G11_SNORM_BLOCK) ||
           (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK);
}

bool is_srgb(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        case VK_FORMAT_BC2_SRGB_BLOCK:
        case VK_FORMAT_BC3_SRGB_BLOCK:
        case VK_FORMAT_BC7_SRGB_BLOCK:
            return true;
        default:
            break;
    }
    if (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK)
        return ((static_cast<int>(f) - static_cast<int>(VK_FORMAT_ASTC_4x4_UNORM_BLOCK)) & 1) != 0;
    return false;
}

// The sRGB / UNORM partner of a format (the two may view the same image when it is mutable), UNDEFINED when there is none.
VkFormat srgb_partner(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK: return VK_FORMAT_BC1_RGB_SRGB_BLOCK;
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK: return VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case VK_FORMAT_BC2_UNORM_BLOCK: return VK_FORMAT_BC2_SRGB_BLOCK;
        case VK_FORMAT_BC2_SRGB_BLOCK: return VK_FORMAT_BC2_UNORM_BLOCK;
        case VK_FORMAT_BC3_UNORM_BLOCK: return VK_FORMAT_BC3_SRGB_BLOCK;
        case VK_FORMAT_BC3_SRGB_BLOCK: return VK_FORMAT_BC3_UNORM_BLOCK;
        case VK_FORMAT_BC7_UNORM_BLOCK: return VK_FORMAT_BC7_SRGB_BLOCK;
        case VK_FORMAT_BC7_SRGB_BLOCK: return VK_FORMAT_BC7_UNORM_BLOCK;
        default: break;
    }
    if (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
        const int base = static_cast<int>(VK_FORMAT_ASTC_4x4_UNORM_BLOCK);
        return static_cast<VkFormat>(((static_cast<int>(f) - base) ^ 1) + base);   // the ASTC UNORM/SRGB pairs are consecutive
    }
    return VK_FORMAT_UNDEFINED;
}

// The float member of a 32/64/128-bit integer format's class and back: Maxwell moves the raw bits, whatever the shader's declared
// type (the translated shaders declare every sampled value and colour output as float).
VkFormat float_alias(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: return VK_FORMAT_R32_SFLOAT;
        case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: return VK_FORMAT_R32G32_SFLOAT;
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        default: return VK_FORMAT_UNDEFINED;
    }
}
VkFormat uint_alias(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_SINT: return VK_FORMAT_R32_UINT;
        case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32_SINT: return VK_FORMAT_R32G32_UINT;
        case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_UINT;
        default: return VK_FORMAT_UNDEFINED;
    }
}
VkFormat sint_alias(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_UINT: return VK_FORMAT_R32_SINT;
        case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32_UINT: return VK_FORMAT_R32G32_SINT;
        case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: return VK_FORMAT_R32G32B32A32_SINT;
        default: return VK_FORMAT_UNDEFINED;
    }
}
// Same-width UNORM partner for integer colour formats under [nvn] view_reinterpret: Vulkan guarantees all formats with the same block
// size and component layout belong to one compatibility class when VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT is set.
VkFormat unorm_alias(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: return VK_FORMAT_R8G8_UNORM;
        case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: return VK_FORMAT_R16_UNORM;
        case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_UNORM;
        case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_UNORM;
        default: return VK_FORMAT_UNDEFINED;
    }
}
bool view_reinterpret_on() {
    static const bool on = nxrt::config_get_bool("nvn", "view_reinterpret", false);
    return on;
}
bool bit_alias_class(VkFormat f) {
    return float_alias(f) != VK_FORMAT_UNDEFINED || uint_alias(f) != VK_FORMAT_UNDEFINED ||
           (view_reinterpret_on() && unorm_alias(f) != VK_FORMAT_UNDEFINED);
}

// The integer formats a float-declared shader is allowed to sample under [nvn] int_tex_as_float: the 8 and 16-bit masks the
// game uses (32-bit ones already have a float alias above).
bool can_bind_integer_view(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_UINT:
        case VK_FORMAT_R16G16B16A16_SINT: return true;
        default: return false;
    }
}

// Same image family: the format itself, its sRGB / UNORM partner, or a raw-bit alias of the same size, on a mutable image.
bool format_view_ok(const TexGpu& g, VkFormat fmt) {
    if (fmt == g.format) return true;
    if (!g.mutable_fmt) return false;
    if (srgb_partner(g.format) == fmt) return true;
    if (view_reinterpret_on() && unorm_alias(g.format) == fmt) return true;
    return bit_alias_class(g.format) && (fmt == float_alias(g.format) || fmt == uint_alias(g.format) || fmt == sint_alias(g.format));
}

// A promoted image answers the 8-bit RGBA formats the game asks for (its sRGB and UNORM views) with its own format: the values are linear floats.
VkFormat promoted_view_format(const TexGpu& g, VkFormat f) {
    // An image made in its format's fallback (D24S8 as D32_SFLOAT_S8_UINT on GPUs without D24S8, e.g. AMD) answers views of the
    // NVN format with its own: before, every shader sampling such a depth buffer got the dummy view.
    if (g.fmt && f == g.fmt->vk && g.format == g.fmt->vk_fallback && f != g.format) return g.format;
    if (g.promoted && (f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_R8G8B8A8_UNORM)) return g.format;
    // An ASTC view (a texture view naming its ASTC format, sRGB or not) of an image stored transcoded (BC7, or the disk cache's RGBA8/BC5)
    // reads the image's own format, as its sRGB or UNORM partner like the view asks. Mario Kart World's character and course materials
    // name their format in the view; before, they sampled the black dummy.
    if (g.transcoded && f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
        const bool want_srgb = ((f - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) & 1) != 0;
        const VkFormat partner = srgb_partner(g.format);
        if (partner == VK_FORMAT_UNDEFINED) return g.format;
        const bool img_srgb = is_srgb(g.format);
        return want_srgb == img_srgb ? g.format : partner;
    }
    return f;
}

// The format a colour attachment of this image is rendered through: integer 32-bit formats as their float alias, because the
// translated fragment shaders write float outputs and the console stores the register bits unconverted. keep_format drops that
// promotion: the draw asks for a logic op (Vulkan only defines those on integer attachments) and its shader writes integers.
VkFormat attachment_format_of(const TexGpu& g, VkFormat requested, bool keep_format = false) {
    const VkFormat f = requested == VK_FORMAT_UNDEFINED ? g.format : requested;
    if (!keep_format && g.mutable_fmt && bit_alias_class(f)) {
        const VkFormat a = float_alias(f);
        if (a != VK_FORMAT_UNDEFINED && format_view_ok(g, a)) return a;
    }
    return f;
}

VkImageAspectFlags aspect_bits(const FormatInfo* f) {
    switch (f->aspect) {
        case kAspectDepth: return VK_IMAGE_ASPECT_DEPTH_BIT;
        case kAspectStencil: return VK_IMAGE_ASPECT_STENCIL_BIT;
        case kAspectDepthStencil: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

// ---- shapes --------------------------------------------------------------------------------------------------------------
struct Shape {
    VkImageType type = VK_IMAGE_TYPE_2D;
    VkExtent3D base = {1, 1, 1};
    uint32_t levels = 1, layers = 1;
    bool cube = false;
    uint32_t samples = 1;                      // multisampled render target / resolve source
};

Shape shape_of(const Texture& t) {
    const TextureBuilderInfo& b = t.b;
    Shape s;
    const bool is1d = b.target == NVN_TEXTURE_TARGET_1D || b.target == NVN_TEXTURE_TARGET_1D_ARRAY;
    const bool is3d = b.target == NVN_TEXTURE_TARGET_3D;
    s.type = is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    s.base.width = static_cast<uint32_t>(std::max(1, b.width));
    s.base.height = is1d ? 1u : static_cast<uint32_t>(std::max(1, b.height));
    s.base.depth = is3d ? static_cast<uint32_t>(std::max(1, b.depth)) : 1u;
    s.levels = std::max<uint32_t>(1, t.levels);
    s.layers = std::max<uint32_t>(1, t.layers);
    // a square 2D array of 6n layers may be sampled as cubes (Fortune's Weave's environment compute shaders do): cube-compatible too
    s.cube = target_is_cube(b.target) ||
             (b.target == NVN_TEXTURE_TARGET_2D_ARRAY && s.layers >= 6 && s.layers % 6 == 0 && s.base.width == s.base.height && b.samples <= 1);
    if (target_is_multisample(b.target) || b.samples > 1) {
        s.samples = static_cast<uint32_t>(vk_sample_count(b.samples));
        s.levels = 1;
    }
    return s;
}

VkExtent3D level_extent(const VkExtent3D& base, uint32_t level) {
    auto shr = [level](uint32_t v) { return level >= 32 ? 1u : std::max<uint32_t>(1, v >> level); };
    return {shr(base.width), shr(base.height), shr(base.depth)};
}

gfx::ImageDesc make_desc(const Shape& s, VkFormat fmt, VkImageUsageFlags usage, VkImageCreateFlags flags) {
    gfx::ImageDesc d;
    d.type = s.type;
    d.format = fmt;
    d.width = s.base.width;
    d.height = s.base.height;
    d.depth = s.base.depth;
    d.mip_levels = s.levels;
    d.array_layers = s.layers;
    d.usage = usage;
    d.flags = flags;
    d.samples = static_cast<VkSampleCountFlagBits>(s.samples);
    d.create_view = false;
    d.name = "nvn texture";
    return d;
}

VkImageCreateFlags base_flags(const Shape& s, VkFormat fmt) {
    VkImageCreateFlags f = 0;
    if (s.cube) f |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (s.type == VK_IMAGE_TYPE_3D) f |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;   // 2D views of the slices
    if (srgb_partner(fmt) != VK_FORMAT_UNDEFINED || bit_alias_class(fmt)) f |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    // A combined depth-stencil image is read per aspect: a stencil-only view is VK_FORMAT_S8_UINT, which is not the
    // image's own format, so the image has to be created mutable or every such view is invalid
    // (VUID-VkImageViewCreateInfo-image-12397 / -01761).
    //
    // 2026-11-17: this was added, blamed for a cloud-sea shimmer, and reverted. The shimmer was the upscaler (fsr3
    // instead of TAAU, see docs/internal/handover/46-*), not this. Put back.
    if (fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT)
        f |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    return f;
}

// ---- sparse residency images --------------------------------------------------------------------------------------------------
constexpr uint64_t kGuestTile = 0x10000;   // NVN sparse tile: 64 KiB of storage

// A level whose 64 KiB pieces of storage are each a whole run of GOB blocks of one block row, so that a piece is a rectangle of texels.
bool sparse_level_chunked(const SparseState& sp, uint32_t level) {
    const TexLayout& L = sp.L;
    if (level >= L.layout.levels.size() || level >= sp.tail_first) return false;
    const tegra::LevelLayout& lv = L.layout.levels[level];
    const uint64_t bpb = L.desc.bytes_per_block, row = static_cast<uint64_t>(lv.blocks_x) * bpb;
    const uint64_t block_bytes = 512ull * lv.gob_blocks_y;
    if (row % 64 || kGuestTile % block_bytes || lv.gob_blocks_z != 1) return false;
    const uint64_t per = kGuestTile / block_bytes, gob_cols = row / 64;
    return gob_cols % per == 0 && lv.blocks_y % (8ull * lv.gob_blocks_y) == 0 && lv.tiled_offset % kGuestTile == 0 && lv.tiled_size % kGuestTile == 0 &&
           L.layout.tiled_layer_stride % kGuestTile == 0;
}

bool sparse_alloc(SparseState& sp, VkDeviceSize bytes, VkDeviceMemory* mem, VkDeviceSize* off) {
    bytes = (bytes + sp.page - 1) / sp.page * sp.page;
    if (sp.chunks.empty() || sp.chunk_used + bytes > sp.chunk_size) {
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = std::max<VkDeviceSize>(sp.chunk_size, bytes);
        ai.memoryTypeIndex = sp.mem_type;
        VkDeviceMemory m = VK_NULL_HANDLE;
        if (vkAllocateMemory(vkdev(), &ai, nullptr, &m) != VK_SUCCESS) return false;
        sp.chunks.push_back(m);
        sp.chunk_used = 0;
    }
    *mem = sp.chunks.back();
    *off = sp.chunk_used;
    sp.chunk_used += bytes;
    sp.bytes += bytes;
    return true;
}

// Binds the block (bx, by) of (layer, level) when it is not bound yet.
bool sparse_bind_block(TexGpu& g, uint32_t layer, uint32_t level, uint32_t bx, uint32_t by) {
    SparseState& sp = *g.sparse;
    const uint64_t key = (static_cast<uint64_t>(layer) << 48) | (static_cast<uint64_t>(level) << 40) | (static_cast<uint64_t>(by) << 20) | bx;
    if (sp.bound.count(key)) return true;
    VkDeviceMemory m;
    VkDeviceSize off;
    if (!sparse_alloc(sp, sp.page, &m, &off)) return false;
    const uint32_t lw = std::max(1u, g.base.width >> level), lh = std::max(1u, g.base.height >> level);
    VkSparseImageMemoryBind b = {};
    b.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer};
    b.offset = {static_cast<int32_t>(bx * sp.gran.width), static_cast<int32_t>(by * sp.gran.height), 0};
    b.extent = {std::min(sp.gran.width, lw - bx * sp.gran.width), std::min(sp.gran.height, lh - by * sp.gran.height), 1};
    b.memory = m;
    b.memoryOffset = off;
    sp.binds.push_back(b);
    sp.bound.insert(key);
    return true;
}

// Binds the texel rectangle of (layer, level).
bool sparse_bind_rect(TexGpu& g, uint32_t layer, uint32_t level, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h) {
    const SparseState& sp = *g.sparse;
    for (uint32_t by = y0 / sp.gran.height; by <= (y0 + h - 1) / sp.gran.height; ++by)
        for (uint32_t bx = x0 / sp.gran.width; bx <= (x0 + w - 1) / sp.gran.width; ++bx)
            if (!sparse_bind_block(g, layer, level, bx, by)) return false;
    return true;
}

// Hands the waiting binds to the queue and waits for them (binds are rare: new blocks only).
bool sparse_flush_binds(TexGpu& g) {
    SparseState& sp = *g.sparse;
    if (sp.binds.empty() && sp.opaque.empty()) return true;
    VkSparseImageMemoryBindInfo ib = {g.img.image, static_cast<uint32_t>(sp.binds.size()), sp.binds.data()};
    VkSparseImageOpaqueMemoryBindInfo ob = {g.img.image, static_cast<uint32_t>(sp.opaque.size()), sp.opaque.data()};
    VkBindSparseInfo bi = {VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
    if (!sp.binds.empty()) { bi.imageBindCount = 1; bi.pImageBinds = &ib; }
    if (!sp.opaque.empty()) { bi.imageOpaqueBindCount = 1; bi.pImageOpaqueBinds = &ob; }
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    if (vkCreateFence(vkdev(), &fi, nullptr, &fence) != VK_SUCCESS) return false;
    if (on_render_thread()) submit_recorded();     // binds come after the submissions recorded before them, as without a batch
    VkResult r;
    {
        std::lock_guard<std::mutex> lk(device().queue_mutex());
        r = vkQueueBindSparse(device().queue(), 1, &bi, fence);
    }
    if (r == VK_SUCCESS) r = vkWaitForFences(vkdev(), 1, &fence, VK_TRUE, UINT64_MAX);
    vkDestroyFence(vkdev(), fence, nullptr);
    sp.binds.clear();
    sp.opaque.clear();
    if (r != VK_SUCCESS) NXLOG_E(kTag, "vkQueueBindSparse failed (%d)", static_cast<int>(r));
    return r == VK_SUCCESS;
}

bool create_sparse_texture(Texture* t, TexGpu* g, const Shape& s, std::string* why) {
    const gfx::DeviceFeatures& ft = device().features();
    const bool to_bc7 = g->fmt->astc && !ft.astc_ldr;
    const VkFormat fmt = to_bc7 ? (g->fmt->srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK) : g->fmt->vk;
    if (fmt == VK_FORMAT_UNDEFINED) { *why = "no Vulkan format"; return false; }
    auto sp = std::make_unique<SparseState>();
    sp->L = compute_texture_layout(t->b);
    if (!sp->L.valid || !sp->L.block_linear || sp->L.layout.levels.size() < s.levels) { *why = "no block-linear layout"; return false; }

    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = base_flags(s, fmt) | VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent = {s.base.width, s.base.height, 1};
    ci.mipLevels = s.levels;
    ci.arrayLayers = s.layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage img = VK_NULL_HANDLE;
    VkResult r = vkCreateImage(vkdev(), &ci, nullptr, &img);
    if (r != VK_SUCCESS) { *why = "vkCreateImage " + std::to_string(r); return false; }

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(vkdev(), img, &mr);
    uint32_t n = 0;
    vkGetImageSparseMemoryRequirements(vkdev(), img, &n, nullptr);
    std::vector<VkSparseImageMemoryRequirements> sr(n);
    vkGetImageSparseMemoryRequirements(vkdev(), img, &n, sr.data());
    const VkSparseImageMemoryRequirements* req = nullptr;
    for (const auto& q : sr)
        if (q.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) req = &q;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(device().physical(), &mp);
    int type = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type < 0; ++i)
        if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = static_cast<int>(i);
    if (!req || type < 0 || (req->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_NONSTANDARD_BLOCK_SIZE_BIT)) {
        vkDestroyImage(vkdev(), img, nullptr);
        *why = !req ? "no colour sparse requirements" : type < 0 ? "no device-local memory type" : "non-standard sparse block size";
        return false;
    }
    sp->page = mr.alignment;
    sp->mem_type = static_cast<uint32_t>(type);
    sp->chunk_size = std::max<VkDeviceSize>(64ull << 20, sp->page);
    sp->gran = req->formatProperties.imageGranularity;
    sp->tail_first = std::min(req->imageMipTailFirstLod, s.levels);
    sp->tail_size = req->imageMipTailSize;
    sp->tail_offset = req->imageMipTailOffset;
    sp->tail_stride = req->imageMipTailStride;
    sp->single_tail = (req->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) != 0;

    g->img.image = img;
    g->img.format = fmt;
    g->img.extent = ci.extent;
    g->img.mip_levels = s.levels;
    g->img.array_layers = s.layers;
    g->format = fmt;
    g->transcoded = to_bc7;
    g->mutable_fmt = srgb_partner(fmt) != VK_FORMAT_UNDEFINED || bit_alias_class(fmt);
    g->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    g->usage = ci.usage;
    g->sparse = sp.release();
    SparseState& st = *g->sparse;

    // always resident: the mip tail and the levels that are not cut into whole-rectangle guest tiles
    bool ok = true;
    if (st.tail_first < s.levels && st.tail_size) {
        const uint32_t tails = st.single_tail ? 1 : s.layers;
        for (uint32_t l = 0; l < tails && ok; ++l) {
            VkDeviceMemory m;
            VkDeviceSize off;
            ok = sparse_alloc(st, st.tail_size, &m, &off);
            if (ok) st.opaque.push_back({st.tail_offset + l * st.tail_stride, st.tail_size, m, off, 0});
        }
    }
    for (uint32_t lvl = 0; lvl < st.tail_first && ok; ++lvl) {
        if (sparse_level_chunked(st, lvl)) continue;
        const uint32_t lw = std::max(1u, s.base.width >> lvl), lh = std::max(1u, s.base.height >> lvl);
        for (uint32_t l = 0; l < s.layers && ok; ++l) ok = sparse_bind_rect(*g, l, lvl, 0, 0, lw, lh);
    }
    if (ok) ok = sparse_flush_binds(*g);
    std::string chunked;
    for (uint32_t lvl = 0; lvl < st.tail_first; ++lvl) chunked += sparse_level_chunked(st, lvl) ? "T" : "w";
    {
        std::string lay;
        char buf[96];
        for (uint32_t lvl = 0; lvl < s.levels && lvl < st.L.layout.levels.size(); ++lvl) {
            const tegra::LevelLayout& lv = st.L.layout.levels[lvl];
            snprintf(buf, sizeof buf, " L%u@%llx+%llx gob%u %ux%u", lvl, static_cast<unsigned long long>(lv.tiled_offset), static_cast<unsigned long long>(lv.tiled_size),
                     lv.gob_blocks_y, lv.blocks_x, lv.blocks_y);
            lay += buf;
        }
        NXLOG_I(kTag, "texture %u: guest layout: layer stride %llx, storage %llx,%s", t->id, static_cast<unsigned long long>(st.L.layout.tiled_layer_stride),
                static_cast<unsigned long long>(t->storage_size), lay.c_str());
    }
    NXLOG_I(kTag, "texture %u: %s %ux%u x%u layers, %u levels as a sparse-residency image (block %ux%u, %llu KB; tail from level %u, %llu KB%s; "
            "levels %s: T by guest tile, w whole); %llu MB bound at creation%s", t->id, g->fmt->name, s.base.width, s.base.height, s.layers, s.levels,
            st.gran.width, st.gran.height, static_cast<unsigned long long>(st.page >> 10), st.tail_first, static_cast<unsigned long long>(st.tail_size >> 10),
            st.single_tail ? " single" : " per layer", chunked.c_str(), static_cast<unsigned long long>(st.bytes >> 20), ok ? "" : " (FAILED)");
    if (!ok) { *why = "binding the always-resident levels failed"; return false; }
    g_live_images.fetch_add(1);
    counters().textures_created.fetch_add(1);
    return true;
}


// ---- creation -------------------------------------------------------------------------------------------------------------
// Makes the image of t (or the failed marker when no format works). Stores the result in t->gpu, which is never null afterwards.
TexGpu* create_texture_gpu(Texture* t, float want_scale) {
    auto* g = new TexGpu();
    { std::lock_guard<std::mutex> lk(g_live_mu); g_live_set.insert(g); }
    g_gauge_textures_live.add(1);
    t->gpu = g;
    const Shape s = shape_of(*t);
    g->fmt = t->fmt;
    g->type = s.type;
    g->base = s.base;
    g->levels = s.levels;
    g->layers = s.layers;
    g->cube = s.cube;
    auto fail = [&](const std::string& why) -> TexGpu* {
        NXLOG_E(kTag, "texture %u: no image (%s): the texture is not usable on the GPU", t->id, why.c_str());
        g->failed = true;
        counters().textures_failed.fetch_add(1);
        return g;
    };
    if (!g->fmt) return fail("no format");
    // A texture of a virtual (sparse) pool would be a fully backed image here: Mario Kart World's virtual texture caches are 8192x8192 arrays
    // of 68 layers (5.8 GB each as BC7) of which the console maps a few hundred MB of tiles. Until sparse residency images exist, such a
    // texture over [nvn] sparse_image_max_mb gets no image (it samples as missing) instead of exhausting the host's memory.
    if (t->vpool) {
        static const uint64_t max_mb = static_cast<uint64_t>(std::max<int64_t>(0, config_get_int("nvn", "sparse_image_max_mb", 1024)));
        if (max_mb && (t->storage_size >> 20) > max_mb && s.type == VK_IMAGE_TYPE_2D && !s.cube && s.samples == 1 &&
            device().features().sparse_binding && device().features().sparse_residency_image2d && config_get_bool("nvn", "sparse_residency", true)) {
            std::string why;
            if (create_sparse_texture(t, g, s, &why)) return g;
            return fail("sparse residency image: " + why);
        }
        if (max_mb && (t->storage_size >> 20) > max_mb)
            return fail("sparse texture of " + std::to_string(t->storage_size >> 20) + " MB (" + std::to_string(s.base.width) + "x" + std::to_string(s.base.height) +
                        ", " + std::to_string(s.layers) + " layers, " + std::to_string(s.levels) + " levels, NVN format " + std::to_string(t->b.format) +
                        ") is over [nvn] sparse_image_max_mb; needs sparse residency");
    }

    const gfx::DeviceFeatures& ft = device().features();
    const bool to_bc7 = g->fmt->astc && !ft.astc_ldr;
    if (to_bc7 && !ft.bc) return fail("ASTC is stored as BC7 and the GPU has no BC compression");
    const VkFormat bc7_format = g->fmt->srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
    // A disk cache entry that is not BC7 (RGBA8 for a texture BC7 cannot reproduce, BC5 for a two-channel normal map) makes the image in the
    // entry's format; prepare_texture is then told the image's format and delivers the entry's data (docs/S4f.md).
    VkFormat entry = VK_FORMAT_UNDEFINED;
    if (to_bc7 && !texprep::peek_entry_format(t, entry)) entry = cache_entry_format(*t);   // the background job already found the cache entry
    VkFormat want = to_bc7 ? (entry != VK_FORMAT_UNDEFINED ? entry : bc7_format) : g->fmt->vk;
    VkFormat alt = to_bc7 ? (entry != VK_FORMAT_UNDEFINED ? bc7_format : VK_FORMAT_UNDEFINED) : g->fmt->vk_fallback;
    // [nvn] depth_format_d32 = 1|0 (NXRT_NVN_DEPTH_FORMAT_D32, default 0): create the game's D24/D16 depth textures as
    // D32_SFLOAT(_S8_UINT) instead. The cloud sea's rim and shimmer follow a LINEAR sample of a packed D24 depth, and AMD is the
    // vendor where that reads wrong (NVIDIA does not show it, HANDOVER 90); a 32-bit float depth filters exactly. A/B only.
    {
        static const bool depth_d32 = nxrt::config_get_bool("nvn", "depth_format_d32", false);
        if (!to_bc7 && depth_d32 && alt != VK_FORMAT_UNDEFINED && (g->fmt->aspect & (kAspectDepth | kAspectDepthStencil))) {
            const VkFormat t2 = want;
            want = alt;
            alt = t2;
        }
    }

    std::string why = std::string("no Vulkan format for NVN format ") + g->fmt->name;
    VkFormat chosen = VK_FORMAT_UNDEFINED;
    for (VkFormat c : {want, alt}) {
        if (c == VK_FORMAT_UNDEFINED) continue;
        std::string r;
        if (device().image_supported(make_desc(s, c, VK_IMAGE_USAGE_SAMPLED_BIT, base_flags(s, c)), &r)) {
            chosen = c;
            break;
        }
        why = r;
    }
    if (chosen == VK_FORMAT_UNDEFINED) return fail(why);

    if (const VkFormat hf = extras::hdr_promote_target(chosen, t->b.flags, s.type == VK_IMAGE_TYPE_2D, s.levels, s.layers, s.samples, g->fmt->srgb)) {
        if (device().image_supported(make_desc(s, hf, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, base_flags(s, hf)))) {
            NXLOG_I(kTag, "texture %u: %s %ux%u (flags 0x%x) kept as float16 for the HDR scene", t->id, g->fmt->name, s.base.width, s.base.height, static_cast<unsigned>(t->b.flags));
            chosen = hf;
            g->promoted = true;
        }
    }

    g->format = chosen;
    g->transcoded = to_bc7;
    if (to_bc7 && (chosen == VK_FORMAT_R8G8B8A8_UNORM || chosen == VK_FORMAT_R8G8B8A8_SRGB) && astc_quality() == AstcQuality::Uncompressed) note_uncompressed_image(*t);
    g->mutable_fmt = srgb_partner(chosen) != VK_FORMAT_UNDEFINED || bit_alias_class(chosen);
    g->aspect = aspect_bits(g->fmt);
    g->depth = (g->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;

    // Required usage is sampling. Each optional usage is kept only when the GPU accepts the image with it.
    VkImageCreateFlags flags = base_flags(s, chosen);
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    const auto add = [&](VkImageUsageFlags bit) {
        if (device().image_supported(make_desc(s, chosen, usage | bit, flags))) usage |= bit;
    };
    add(VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    add(VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    if (!g->depth && !is_block_format(chosen)) {
        add(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        if (device().features().attachment_feedback_loop_layout)
            add(VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT);
    }
    if (g->depth) add(VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    // The console reads and writes any colour texture through an image handle; the builder's IMAGE flag is a hint the game does not always
    // set (the froxel volume of the fog is written by a vertex shader without it). Every uncompressed colour image therefore keeps the
    // storage usage when the GPU accepts the combination.
    if (!g->depth && !is_block_format(chosen)) {
        add(VK_IMAGE_USAGE_STORAGE_BIT);
        // sRGB formats have no storage support. The console's image stores write the raw bits (no sRGB encode), which is what a UNORM view
        // of the same image does: storage usage is then allowed through EXTENDED_USAGE when the UNORM partner can be stored to.
        const VkFormat unorm = is_srgb(chosen) ? srgb_partner(chosen) : VK_FORMAT_UNDEFINED;
        if (!(usage & VK_IMAGE_USAGE_STORAGE_BIT) && unorm != VK_FORMAT_UNDEFINED && (flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
            device().image_supported(make_desc(s, unorm, usage | VK_IMAGE_USAGE_STORAGE_BIT, flags))) {
            flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
            usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
        if ((t->b.flags & NVN_TEXTURE_FLAGS_IMAGE) && !(usage & VK_IMAGE_USAGE_STORAGE_BIT))
            NXLOG_W(kTag, "texture %u (%s, image flag set): the GPU refuses storage usage with the other usages (flags 0x%x, usage 0x%x)", t->id, t->fmt ? t->fmt->name : "?",
                    static_cast<unsigned>(flags), static_cast<unsigned>(usage));
    }
    g->usage = usage;
    // [nvn] log_textures = 1: every image the game creates, with the size and the flags it asked for. The resolution work
    // needs the classification (output-sized post/UI vs scene vs half-size effect) from data, not from a guess.
    if (nxrt::config_get_bool("nvn", "log_textures", false))
        NXLOG_I(kTag, "tex-create %u: %s %ux%u flags 0x%x target %d levels %u layers %u samples %u", t->id, g->fmt->name, s.base.width, s.base.height,
                static_cast<unsigned>(t->b.flags), static_cast<int>(t->b.target), s.levels, s.layers, s.samples);

    // Resolution scale: the image is the NVN size times the scale. Other modules keep the NVN size (tex_extent) and ask tex_scale /
    // tex_image_extent where the image size matters (render area, viewports, copies, the support buffer's render_scale).
    Shape is = s;
    if (want_scale != 1.0f && !g->transcoded && !is_block_format(chosen)) {
        const uint32_t lim = device().properties().limits.maxImageDimension2D;
        const uint32_t w = static_cast<uint32_t>(std::lround(s.base.width * want_scale)), h = static_cast<uint32_t>(std::lround(s.base.height * want_scale));
        if (w >= 1 && h >= 1 && w <= lim && h <= lim) {
            is.base.width = w;
            is.base.height = h;
            g->scale = want_scale;
            g->base = is.base;
            static int logged = 0;
            if (logged++ < 60)
                NXLOG_I(kTag, "texture %u: %s %ux%u (flags 0x%x, %u levels, %u layers, %u samples) rendered at %ux%u (scale %.3f)", t->id, g->fmt->name, s.base.width,
                        s.base.height, static_cast<unsigned>(t->b.flags), s.levels, s.layers, s.samples, w, h, want_scale);
        }
    }
    std::string why2;
    if (device().create_image(make_desc(is, chosen, usage, flags), &g->img, &why2) != VK_SUCCESS)
        return fail("create_image: " + why2);
    g_live_images.fetch_add(1);
    counters().textures_created.fetch_add(1);
    return g;
}

// The texture's image, created on first use. Null when the texture has no usable image (the failure is counted and logged once).
TexGpu* tex_or_null(Texture* t, float want_scale = 1.0f) {
    if (!t || !active()) return nullptr;
    if (t->gpu) return t->gpu->failed ? nullptr : t->gpu;
    if (Ref<Texture> alias = texture_registry_find_alias(t)) {
        TexGpu* ag = alias->gpu;
        if (ag && !ag->failed) {
            // the same bytes under another texture object: one image (the object rendered to and the one that is sampled are not the same
            // object); what the image holds is as current for this object as for the one it was made for
            t->gpu = ag;
            ++ag->refs;
            if (t->released) {   // a finalized texture still in a pool: borrow, so the last owner's release gives this reference back too
                std::vector<Ref<Texture>>& borrowers = ag->borrowers;
                borrowers.erase(std::remove_if(borrowers.begin(), borrowers.end(),
                                               [](const Ref<Texture>& b) { return b->refs.load(std::memory_order_relaxed) == 1; }),
                                borrowers.end());   // borrowers nothing else holds any more
                borrowers.push_back(Ref<Texture>::share(t));
            } else {
                ++ag->owners;
            }
            if (ag->uploaded || ag->gpu_written) t->cpu_dirty.store(false);
            static int logged = 0;
            if (logged++ < 20) NXLOG_I(kTag, "texture %u shares the image of texture %u (the same storage)", t->id, alias->id);
            return ag;
        }
    }
    if (t->released) {   // finalized, and no live texture shares its storage: an image of its own would have no owner to release it
        static int logged = 0;
        if (logged++ < 5) NXLOG_I(kTag, "texture %u: finalized and still in a pool, drawn as missing", t->id);
        return nullptr;
    }
    NXFT_MIN("tex.create", 30000);
    TexGpu* g = create_texture_gpu(t, want_scale);
    return g->failed ? nullptr : g;
}

// The resolution scale: the game's play settings ([display] render_scale, turned into a factor by the game module and handed over in
// gfx::tuning) or, for tests, [gfx] render_scale (a number, NXRT_GFX_RENDER_SCALE), which wins. Fixed once known: images keep their size.
// Stays 1 (not fixed) until one of them is there.
// [upscale] render_quality, when set, decides both scales from [am] resolution's height.
struct QualityScales {
    bool set = false;
    float scene = 1.0f, out = 1.0f;
    const char* key = "";
    int out_h = 0;
    int base_out_w = 1920, base_out_h = 1080;
    int base_scene_w = 1280, base_scene_h = 720;
};
// The game module holds the game's 3D scene at a fixed share of the output base (XC3 native: 1.0, its scale apply pinned): every target of
// that set, down to the quarter-size effect masks, then takes the output scale over that share, so the upscaler's input is the
// output size exactly.
static void hold_scene_at_output(QualityScales& r) {
    const float share = nxrt::gfx::tuning().engine_scene_share.load(std::memory_order_relaxed);
    if (!(share > 0.0f)) return;
    r.base_scene_w = static_cast<int>(std::lround(r.base_out_w * share));
    r.base_scene_h = static_cast<int>(std::lround(r.base_out_h * share));
    r.scene = r.out / share;
    NXLOG_I(kTag, "render quality %s: the game holds its 3D scene at %dx%d (%.2f of the output base %dx%d), scene scale %.4f", r.key,
            r.base_scene_w, r.base_scene_h, static_cast<double>(share), r.base_out_w, r.base_out_h, static_cast<double>(r.scene));
}

const QualityScales& quality_scales() {
    static const QualityScales q = [] {
        QualityScales r;
        if (nxrt::gfx::tuning().game_handles_render_quality.load(std::memory_order_relaxed)) {
            NXLOG_I(kTag, "[upscale] render_quality handled in-engine by game module (NVN attachment scale 1.000)");
            return r;
        }
        const std::string key = nxrt::config_get_str("upscale", "render_quality", "");
        const nxrt::RenderQualityMode* m = nxrt::render_quality_mode(key.c_str());
        if (!m) return r;
        r.set = true;
        r.key = m->key;
        const int uw_w = nxrt::gfx::tuning().uw_base_w.load(std::memory_order_relaxed);
        const int uw_h = nxrt::gfx::tuning().uw_base_h.load(std::memory_order_relaxed);
        if (uw_w >= 640 && uw_h >= 360) {
            auto r4 = [](double v) -> int {
                int u = static_cast<int>(v + 2.0) & ~3;
                return u < 4 ? 4 : u;
            };
            r.out_h = uw_h;
            r.base_out_w = r4(uw_w * 0.5);
            r.base_out_h = r4(uw_h * 0.5);
            r.base_scene_w = r4(uw_w / 3.0);
            r.base_scene_h = r4(uw_h / 3.0);
            if (m->share > 0.0) {
                const double sh = static_cast<double>(r.out_h) * m->share / static_cast<double>(r.base_scene_h);
                const double sw = static_cast<double>(uw_w) * m->share / static_cast<double>(r.base_scene_w);
                r.scene = static_cast<float>(std::max(sh, sw));   // a line below the share, and DLSS refuses the picture
                r.out = static_cast<float>(static_cast<double>(r.out_h) / static_cast<double>(r.base_out_h));
            }
            if (nxrt::gfx::tuning().engine_scene_scaled.load(std::memory_order_relaxed)) {
                NXLOG_I(kTag, "render quality %s: the game builds its 3D targets at scene scale %.3f itself, NVN keeps them at 1.000", r.key, static_cast<double>(r.scene));
                r.scene = 1.0f;
            }
            hold_scene_at_output(r);
            NXLOG_I(kTag, "render quality %s at ultrawide %dx%d (dlss base %dx%d, scene base %dx%d): scene scale %.3f, output scale %.3f ([upscale] render_quality)",
                    r.key, uw_w, uw_h, r.base_out_w, r.base_out_h, r.base_scene_w, r.base_scene_h,
                    static_cast<double>(r.scene), static_cast<double>(r.out));
            return r;
        }
        const std::string am = nxrt::config_get_str("am", "resolution", "");
        const size_t x = am.find_first_of("xX");
        const int h = x == std::string::npos ? 0 : std::atoi(am.c_str() + x + 1);
        r.out_h = h >= 720 && h <= 4320 ? h : 1080;
        double scene = 1.0, out = 1.0;
        if (nxrt::render_quality_scales(*m, r.out_h, &scene, &out)) {
            r.scene = static_cast<float>(scene);
            r.out = static_cast<float>(out);
            // The game module scaled the game's own 3D ladder by the scene scale: the targets come out at that size already.
            if (nxrt::gfx::tuning().engine_scene_scaled.load(std::memory_order_relaxed)) {
                NXLOG_I(kTag, "render quality %s: the game builds its 3D targets at scene scale %.3f itself, NVN keeps them at 1.000", r.key, scene);
                r.scene = 1.0f;
            }
            hold_scene_at_output(r);
        }
        NXLOG_I(kTag, "render quality %s at a %dp output: scene scale %.3f, output scale %.3f ([upscale] render_quality)", r.key, r.out_h,
                static_cast<double>(r.scene), static_cast<double>(r.out));
        return r;
    }();
    return q;
}

float g_render_scale = 0.0f;
float render_scale_now() {
    if (g_render_scale > 0.0f) return g_render_scale;
    static const std::string v = nxrt::config_get_str("gfx", "render_scale", "");   // once: every draw asks (support_for_draw), and a lookup is a getenv
    float sc = 1.0f;
    if (quality_scales().set) {
        sc = quality_scales().scene;
    } else if (!v.empty()) {
        sc = static_cast<float>(std::atof(v.c_str()));
    } else {
        sc = nxrt::gfx::tuning().render_scale.load();
        if (!(sc > 0.0f)) return 1.0f;
    }
    if (!(sc > 0.0f)) sc = 1.0f;
    sc = std::clamp(sc, 0.25f, 4.0f);
    sc = std::round(sc * 1080.0f) / 1080.0f;   // a whole number of lines at 1080 (1.333 -> 4/3: 1440, not 1439)
    if (std::fabs(sc - 1.0f) < 0.01f) sc = 1.0f;
    g_render_scale = sc;
    NXLOG_I(kTag, "render scale %.3f (%s)", sc, quality_scales().set ? "[upscale] render_quality" : v.empty() ? "play settings" : "[gfx] render_scale");
    return sc;
}

// [gfx] output_scale (default: render_scale): scale of targets at least output_min_width wide (the output side); narrower ones keep
// render_scale, so the upscaler's input and output sizes can differ. Fixed once read.
float output_scale_now() {
    static const float out = [] {
        if (quality_scales().set) {   // [upscale] render_quality decides it (the console mode: 1)
            const float q = quality_scales().out;
            return std::fabs(q - 1.0f) < 0.01f ? 1.0f : std::round(q * 1080.0f) / 1080.0f;
        }
        const std::string v = nxrt::config_get_str("gfx", "output_scale", "");
        if (v.empty()) return 0.0f;   // follows render_scale
        float s = static_cast<float>(std::atof(v.c_str()));
        if (!(s > 0.0f)) return 0.0f;
        s = std::clamp(s, 0.25f, 4.0f);
        s = std::round(s * 1080.0f) / 1080.0f;
        if (std::fabs(s - 1.0f) < 0.01f) s = 1.0f;
        NXLOG_I(kTag, "output scale %.3f ([gfx] output_scale, targets from %lld wide)", s,
                static_cast<long long>(nxrt::config_get_int("gfx", "output_min_width", 1920)));
        return s;
    }();
    return out > 0.0f ? out : render_scale_now();
}

// The scale a texture gets when its image is made for a render target (after Ryujinx's TextureScaling rules): 2D colour or depth targets
// of at least 32x32, not block-compressed, not pitch-linear, and not square powers of two (shadow
// maps, LUTs). Everything else, and every texture first used another way, keeps the NVN size.
}  // namespace

// The size of the top rung a dynamic-resolution rung belongs to: the game makes its rungs 0.95, 0.875 and 0.8 of the top one, rounded to
// 4 pixels (1216x684, 1120x632, 1024x576 under 1280x720; the per-level factors of arm_engine_scale in xc3_boot.cpp), plus half-size
// companions, which belong to the top rung's half. {0, 0} for any other size. 960x540 is both the lowest rung and the 1080p
// half-resolution path, so it is left to the rules below. Same rungs as XC1 DE's.
struct RungTop {
    int w = 0;
    int h = 0;
};
static RungTop ladder_rung_top(int w, int h, int top_w, int top_h) {
    for (const float factor : {0.95f, 0.875f, 0.8f}) {
        for (const int divisor : {1, 2}) {
            const float rung_w = static_cast<float>(top_w) * factor / static_cast<float>(divisor);
            const float rung_h = static_cast<float>(top_h) * factor / static_cast<float>(divisor);
            const bool width_matches = std::fabs(static_cast<float>(w) - rung_w) <= 4.0f;
            const bool height_matches = std::fabs(static_cast<float>(h) - rung_h) <= 4.0f;
            if (width_matches && height_matches) return {top_w / divisor, top_h / divisor};
        }
    }
    return {};
}

float compute_attachment_scale(int w, int h, int target, int flags, bool compressed, int block_w, int block_h,
                               float scene, float out, int out_min, int min_w, bool quality_set, int quality_out_h,
                               bool lock_ladder, int base_out_h, int base_scene_w, int base_scene_h) {
    const RungTop rung_top = lock_ladder ? ladder_rung_top(w, h, base_scene_w, base_scene_h) : RungTop{};
    if (scene == 1.0f && out == 1.0f && !quality_set && !rung_top.w) return 1.0f;
    float sc = w >= out_min ? out : scene;
    // A lower rung is drawn at the size of the top one, so DLSS / FSR see the same input whatever the game's dynamic resolution does.
    // Neither side may pass the top rung's: 1120x632 is not 16:9, and scaled by its width alone it is 7 lines taller than a
    // 2160p output (3840x2167), which is in no DLSS mode's input range, so every change to or from that rung re-created the feature.
    if (rung_top.w)
        sc = scene * std::min(static_cast<float>(rung_top.w) / static_cast<float>(w), static_cast<float>(rung_top.h) / static_cast<float>(h));
    // Output-side derivative targets (e.g. XC3's 1536x864 = 0.8 * 1080p) must not inherit `scene` (which assumes 720p base),
    // otherwise 4K native scales 1536x864 -> 4608x2592 and 1440p native scales it -> 3072x1728.
    if (w > base_scene_w && w < out_min && h > base_scene_h) sc = std::min(sc, out);
    // Half-res of the output-side tier (960x540 on 16:9, 860x360 on 3440x1440) belongs to the post/output chain; cap it at `out`.
    if (quality_set && w == out_min / 2 && h == base_out_h / 2) sc = std::min(sc, out);
    // Output-side targets taller than base_out_h (XC3's window/UI set: 3840x2160 on 16:9, 3440x1440 on 21:9) stay at output height.
    if (w >= out_min && h > base_out_h) {
        const float hf = static_cast<float>(h);
        if (quality_set && quality_out_h > 0) {
            sc = static_cast<float>(quality_out_h) / hf;
            // The game's UI is drawn into this set. Downscaled by a fraction (1440p: 2/3) while the 1080p set above it is
            // scaled up, the menu, the party plates and the highlight came out at that fraction of their size in the corner
            // (issue #3); at 1080p (1/2 against 1) and at 2160p (1 against 2) it is right, and so is this set left whole
            // at 1440p. It is the only size between, so the price is the 4K set at its own size there.
            if (sc < 1.0f && out > 1.0f) sc = 1.0f;
        }
        else if (sc > 1.0f)
            sc = std::max(1.0f, std::min(sc, std::round(out * static_cast<float>(base_out_h)) / hf));
        if (std::fabs(sc - 1.0f) < 0.01f) sc = 1.0f;
    }
    if (sc == 1.0f) return 1.0f;
    if (compressed || block_w != 1 || block_h != 1) return 1.0f;
    if (target != NVN_TEXTURE_TARGET_2D && target != NVN_TEXTURE_TARGET_2D_ARRAY && target != NVN_TEXTURE_TARGET_2D_MULTISAMPLE &&
        target != NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY && target != NVN_TEXTURE_TARGET_RECTANGLE)
        return 1.0f;
    // not the IMAGE flag: the game sets it on every render target; storage use brings a scaled image back instead (tex_rescale)
    if (flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_VIDEO_DECODE)) return 1.0f;
    if (w < 32 || h < 32) return 1.0f;
    // [gfx] render_scale_min_width (default 0): textures narrower than this keep their size. XC3 NS2 draws its 3D scene into a
    // 1280x720 set (G-buffer, depth, 640x360 effect masks) one of which is a storage image, so the whole set falls back to 1x and
    // the effects that mix it with scaled masks read every other pixel (a dot grid over the shadows). 1920 keeps that set together
    // at 1x and scales the 1920x1080 post chain and the 3840x2160 targets: the upscaler then writes the 4K output directly.
    // 330 keeps the 320x180 ambient occlusion masks at 1x: no stair-step lines on rock, but the lighting and shadows changed as you moved and shadowed areas went black in some runs
    // (RX 9070 XT, Ribbi plain). Only that pair matters; the smaller textures change nothing.
    if (w < min_w) return 1.0f;
    // Power-of-two render targets (square shadow/probe maps and rectangular LUTs such as XC3's 512x256 toon ramps
    // t158/t159) are never screen-aspect scene targets. Scaling 512x256 by a non-integer render_scale (e.g. 1.333x ->
    // 683x341) leaves the rightmost column (x=682, u=1.0) unwritten [0,0,0], turning NdotL==1.0 character highlights
    // into pitch-black ovals/slits (issue #115).
    if ((w & (w - 1)) == 0 && (h & (h - 1)) == 0) return 1.0f;
    return sc;
}

namespace {

float attachment_scale(const Texture& t) {
    static const bool readable_rt = nxrt::config_get_bool("nvn", "cpu_readable_rt", true);
    if (readable_rt && texture_is_cpu_readable_rt(t)) return 1.0f;   // the game reads its texels: they stay the NVN size
    if (t.supersample > 1.0f) return t.supersample;
    if (t.engine_3d) return 1.0f;   // [xc3] engine_scale: the game made it at its size already (not a 1920-wide output-side target)
    // the game module's shadow resolution ([xc3] shadow_resolution): its cascade, tile and character shadow maps are square single-level DEPTH16
    const TextureBuilderInfo& tb = t.b;
    const int shadow_scale = gfx::tuning().shadow_map_scale.load(std::memory_order_relaxed);
    const bool shadow_map = tb.format == NVN_FORMAT_DEPTH16 && tb.target == NVN_TEXTURE_TARGET_2D && tb.samples <= 1 && tb.levels == 1 &&
                            tb.depth <= 1 && tb.width == tb.height && tb.width >= 512;
    if (shadow_scale > 1 && shadow_map) return static_cast<float>(shadow_scale);
    const float scene = render_scale_now(), out = output_scale_now();
    static const int cfg_out_min = static_cast<int>(nxrt::config_get_int("gfx", "output_min_width", 1920));
    static const bool has_cfg_out_min = nxrt::config_has("gfx", "output_min_width");
    static const int min_w = static_cast<int>(nxrt::config_get_int("gfx", "render_scale_min_width", 0));
    const QualityScales& qs = quality_scales();
    const int out_min = (!has_cfg_out_min && qs.set) ? qs.base_out_w : cfg_out_min;
    const TextureBuilderInfo& b = t.b;
    // Effects (volumetrics, blurs, shadow masks) make their half-size targets outside the code engine_3d recognises. At native 4K they are
    // 1920x1080, the size of the stock output set, which the output scale would double: four times the pixels for the same picture.
    const bool is_half_of_engine_scene = gfx::tuning().engine_half_is_output_size.load(std::memory_order_relaxed) &&
                                         b.width == qs.base_out_w && b.height == qs.base_out_h;
    if (is_half_of_engine_scene) return 1.0f;
    const bool compressed = !t.fmt || t.fmt->compressed;
    const int blk_w = t.fmt ? t.fmt->block_w : 1;
    const int blk_h = t.fmt ? t.fmt->block_h : 1;
    return compute_attachment_scale(b.width, b.height, b.target, b.flags, compressed, blk_w, blk_h,
                                    scene, out, out_min, min_w, qs.set, qs.out_h, ladder_lock_active(),
                                    qs.base_out_h, qs.base_scene_w, qs.base_scene_h);
}

// ---- barriers and copies ----------------------------------------------------------------------------------------------------
void move_layout(Frame& f, TexGpu& g, VkImageLayout to) {
    if (g.layout == to) return;
    // A 3D image created with 2D_ARRAY_COMPATIBLE: without maintenance9 the layer range of a barrier means all depth slices.
    const uint32_t layer_count = g.type == VK_IMAGE_TYPE_3D ? VK_REMAINING_ARRAY_LAYERS : g.layers;
    image_barrier(f.cb, g.img.image, g.layout, to, g.aspect, 0, g.levels, 0, layer_count);
    g.layout = to;
}

// Copies buffer regions (already offset to the staging buffer) into every level of the image, then leaves it readable by shaders.
void copy_regions_to_image(Frame& f, TexGpu& g, VkBuffer buf, const std::vector<VkBufferImageCopy>& regions) {
    move_layout(f, g, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(f.cb, buf, g.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(regions.size()), regions.data());
    move_layout(f, g, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}


// ---- sparse residency: uploads --------------------------------------------------------------------------------------------------
// The dirty ranges of a sparse texture's storage are uploaded tile by tile: a 64 KiB guest tile of a tiled level is a rectangle of texels
// (a run of GOB blocks of one block row); its host blocks are bound, it is untiled (and transcoded to BC7 for ASTC) and copied in. Levels
// that are not tiled that way (small levels and the host mip tail) are uploaded whole per layer. At most [nvn] sparse_tiles_per_frame
// tiles go per call; the rest stays dirty for the next frame.
void sparse_update(Texture* t, TexGpu& g, Frame& f) {
    SparseState& sp = *g.sparse;
    const TexLayout& L = sp.L;
    const uint64_t stride = L.layout.tiled_layer_stride;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    {
        std::lock_guard<std::mutex> lk(t->sparse_mu);
        if (t->sparse_all) {
            t->sparse_all = false;
            t->sparse_dirty.clear();
            ranges.emplace_back(0, t->storage_size);
        } else {
            ranges.swap(t->sparse_dirty);
        }
    }
    if (ranges.empty()) return;
    if (g.gpu_written) return;   // the GPU fills it (copies into the cache): the pool bytes are not the content, its tiles are bound by the copies
    std::sort(ranges.begin(), ranges.end());

    // the tiles and whole (layer, level) pieces the ranges touch
    std::set<uint64_t> tiles;                           // storage offsets of guest tiles
    std::set<std::pair<uint32_t, uint32_t>> whole;      // (layer, level)
    for (const auto& r : ranges) {
        uint64_t a = r.first, b = std::min(r.second, t->storage_size);
        while (a < b) {
            const uint32_t layer = static_cast<uint32_t>(a / stride);
            if (layer >= g.layers) break;
            const uint64_t in = a - static_cast<uint64_t>(layer) * stride;
            uint32_t level = 0;
            while (level + 1 < g.levels && in >= L.layout.levels[level + 1].tiled_offset) ++level;
            const tegra::LevelLayout& lv = L.layout.levels[level];
            const uint64_t lvl_end = static_cast<uint64_t>(layer) * stride + lv.tiled_offset + lv.tiled_size;
            if (a >= lvl_end) {   // padding after the level: the next level, or the next layer
                a = level + 1 < g.levels ? static_cast<uint64_t>(layer) * stride + L.layout.levels[level + 1].tiled_offset : static_cast<uint64_t>(layer + 1) * stride;
                continue;
            }
            if (sparse_level_chunked(sp, level)) {
                const uint64_t tile = a / kGuestTile * kGuestTile;
                tiles.insert(tile);
                a = tile + kGuestTile;
            } else {
                whole.insert({layer, level});
                a = lvl_end;
            }
        }
    }

    static const int64_t max_tiles = std::max<int64_t>(1, config_get_int("nvn", "sparse_tiles_per_frame", 256));
    std::vector<std::pair<uint64_t, uint64_t>> later;
    a2b_options opt{};
    opt.quality = static_cast<int>(config_get_int("nvn", "sparse_bc7_quality", 1));
    opt.threads = 0;
    a2b_input in{};
    in.format = g.fmt->srgb ? A2B_ASTC_SRGB : A2B_ASTC_UNORM;
    in.block_w = L.desc.block_w;
    in.block_h = L.desc.block_h;
    const uint32_t bw = L.desc.block_w, bh = L.desc.block_h, bpb = L.desc.bytes_per_block;

    struct Up { UploadAlloc st; VkBufferImageCopy r; };
    std::vector<Up> ups;
    std::vector<uint8_t> raw(kGuestTile), lin, out;
    uint64_t staged = 0;
    static const uint64_t max_staged = static_cast<uint64_t>(std::max<int64_t>(1, config_get_int("nvn", "sparse_upload_mb", 48))) << 20;
    // Untiles (and transcodes) a block-linear piece of w x h texels (whole blocks) with block height gby; the result goes to a staging allocation.
    auto convert = [&](const uint8_t* tiled, uint32_t w, uint32_t h, uint32_t gby, uint32_t level, uint32_t layer, uint32_t x0, uint32_t y0,
                       uint32_t cw, uint32_t ch) -> bool {
        tegra::TextureDesc d = L.desc;
        d.width = w;
        d.height = h;
        d.depth = 1;
        d.levels = 1;
        d.layers = 1;
        d.gob_blocks_y = gby;
        d.gob_blocks_z = 1;
        d.linear_stride_align = 1;
        const tegra::Layout dl = tegra::compute_layout(d);
        if (!dl.valid || dl.levels.empty()) return false;
        lin.assign(static_cast<size_t>(dl.linear_size), 0);
        tegra::untile_level(d, dl.levels[0], tiled, lin.data());
        const uint8_t* data = lin.data();
        uint64_t bytes = lin.size();
        if (g.transcoded) {
            in.width = w;
            in.height = h;
            out.resize(static_cast<size_t>(a2b_output_size(&in)));
            a2b_format of;
            if (a2b_transcode(&in, lin.data(), lin.size(), &opt, &of, out.data(), out.size(), nullptr) != A2B_OK) return false;
            data = out.data();
            bytes = out.size();
        }
        staged += bytes;
        UploadAlloc st = f.staging(bytes);
        if (!st) return false;
        std::memcpy(st.ptr, data, static_cast<size_t>(bytes));
        VkBufferImageCopy r = {};
        r.bufferOffset = st.offset;
        r.bufferRowLength = w;
        r.bufferImageHeight = h;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
        r.imageOffset = {static_cast<int32_t>(x0), static_cast<int32_t>(y0), 0};
        r.imageExtent = {cw, ch, 1};
        ups.push_back({st, r});
        return true;
    };

    // A physical tile mapped at many places of the cache is the game's filler for unused slots (nothing samples them through the page
    // tables): those places stay non-resident (they read as zero) instead of each getting memory and an upload.
    std::vector<const uint8_t*> ptrs;
    texture_virtual_tile_ptrs(*t, ptrs);
    std::unordered_map<const uint8_t*, uint32_t> uses;
    for (const uint8_t* p : ptrs)
        if (p) ++uses[p];
    static const uint32_t filler_min = static_cast<uint32_t>(std::max<int64_t>(2, config_get_int("nvn", "sparse_filler_min", 4)));
    uint64_t skipped_filler = 0, skipped_zero = 0;

    int64_t done = 0;
    uint64_t skipped_unmapped = 0, failed = 0;
    for (uint64_t off : tiles) {
        {
            const size_t ti = static_cast<size_t>(off / kGuestTile);
            const uint8_t* p = ti < ptrs.size() ? ptrs[ti] : nullptr;
            if (!p) { ++skipped_unmapped; continue; }   // not mapped: nothing to read
            if (uses[p] >= filler_min) { ++skipped_filler; continue; }
        }
        if (done >= max_tiles || staged >= max_staged) { later.emplace_back(off, off + kGuestTile); continue; }
        const uint32_t layer = static_cast<uint32_t>(off / stride);
        const uint64_t in_layer = off - static_cast<uint64_t>(layer) * stride;
        uint32_t level = 0;
        while (level + 1 < g.levels && in_layer >= L.layout.levels[level + 1].tiled_offset) ++level;
        const tegra::LevelLayout& lv = L.layout.levels[level];
        if (!texture_read_virtual(*t, off, kGuestTile, raw.data())) { ++skipped_unmapped; continue; }
        {   // a mapped tile the game has not filled yet is zeros (an ASTC error block: magenta once decoded): leave it unbound
            const uint64_t* q = reinterpret_cast<const uint64_t*>(raw.data());
            bool zero = true;
            for (size_t i = 0; i < kGuestTile / 8 && zero; ++i) zero = q[i] == 0;
            if (zero) {
                ++skipped_zero;
                continue;
            }
        }
        // the tile's rectangle: tiles run along a block row of the level
        const uint64_t block_bytes = 512ull * lv.gob_blocks_y, per = kGuestTile / block_bytes;
        const uint64_t gob_cols = static_cast<uint64_t>(lv.blocks_x) * bpb / 64;
        const uint64_t first = (in_layer - lv.tiled_offset) / block_bytes;
        const uint64_t brow = first / gob_cols, bcol = first % gob_cols;
        const uint32_t nbx = static_cast<uint32_t>(per * 64 / bpb), nby = 8u * lv.gob_blocks_y;
        const uint32_t x0 = static_cast<uint32_t>(bcol * 64 / bpb) * bw, y0 = static_cast<uint32_t>(brow) * nby * bh;
        const uint32_t w = nbx * bw, h = nby * bh;
        const uint32_t lw = std::max(1u, g.base.width >> level), lh = std::max(1u, g.base.height >> level);
        if (x0 >= lw || y0 >= lh) continue;
        const uint32_t cw = std::min(w, lw - x0), ch = std::min(h, lh - y0);
        if (!sparse_bind_rect(g, layer, level, x0, y0, cw, ch) || !convert(raw.data(), w, h, lv.gob_blocks_y, level, layer, x0, y0, cw, ch)) {
            ++failed;
            continue;
        }
        ++done;
    }
    std::vector<uint8_t> lvbuf;
    for (const auto& wl : whole) {
        const uint32_t layer = wl.first, level = wl.second;
        const tegra::LevelLayout& lv = L.layout.levels[level];
        lvbuf.assign(static_cast<size_t>(lv.tiled_size), 0);
        texture_read_virtual(*t, static_cast<uint64_t>(layer) * stride + lv.tiled_offset, lv.tiled_size, lvbuf.data());   // unmapped parts are zeros
        const uint32_t w = lv.blocks_x * bw, h = lv.blocks_y * bh;
        const uint32_t lw = std::max(1u, g.base.width >> level), lh = std::max(1u, g.base.height >> level);
        if (!convert(lvbuf.data(), w, h, lv.gob_blocks_y, level, layer, 0, 0, std::min(w, lw), std::min(h, lh))) ++failed;
    }
    if (!sparse_flush_binds(g)) return;
    if (!ups.empty()) {
        move_layout(f, g, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        for (const Up& u : ups) vkCmdCopyBufferToImage(f.cb, u.st.buffer, g.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &u.r);
        move_layout(f, g, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else if (g.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        move_layout(f, g, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    sp.tiles_uploaded += static_cast<uint64_t>(done);
    g.uploaded = true;
    if (!later.empty()) {
        std::lock_guard<std::mutex> lk(t->sparse_mu);
        t->sparse_dirty.insert(t->sparse_dirty.end(), later.begin(), later.end());
        t->cpu_dirty.store(true);
    }
    static int logged = 0;
    if (logged++ < 40 || failed || logged % 50 == 0) {
        NXLOG_I(kTag, "texture %u: sparse upload: %lld tiles (%llu total), %zu whole levels, %llu unmapped, %llu zero and %llu filler skipped, %llu failed, %zu left; %llu MB bound",
                t->id, static_cast<long long>(done), static_cast<unsigned long long>(sp.tiles_uploaded), whole.size(),
                static_cast<unsigned long long>(skipped_unmapped), static_cast<unsigned long long>(skipped_zero), static_cast<unsigned long long>(skipped_filler), static_cast<unsigned long long>(failed), later.size(),
                static_cast<unsigned long long>(sp.bytes >> 20));
    }
}


// The image gets zeros (transparent black). Block formats are filled from a zeroed staging buffer; uncompressed ones are cleared.
void fill_zero(Frame& f, TexGpu& g) {
    ++g.h_zero_fills;
    if (!(g.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return;
    if (is_block_format(g.format)) {
        uint32_t bw = 0, bh = 0, bytes = 0;
        if (g.transcoded) {
            bw = 4; bh = 4; bytes = 16;
        } else if (g.fmt && g.format == g.fmt->vk) {
            bw = g.fmt->block_w; bh = g.fmt->block_h; bytes = g.fmt->bytes;
        } else {
            return;
        }
        std::vector<VkBufferImageCopy> regions;
        uint64_t total = 0;
        for (uint32_t l = 0; l < g.levels; ++l) {
            const VkExtent3D e = level_extent(g.base, l);
            const uint64_t size = div_up(e.width, bw) * div_up(e.height, bh) * bytes * e.depth * g.layers;
            VkBufferImageCopy r = {};
            r.bufferOffset = total;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, g.layers};
            r.imageExtent = e;
            regions.push_back(r);
            total += size;
        }
        UploadAlloc st = f.staging(total);
        if (!st) return;
        std::memset(st.ptr, 0, static_cast<size_t>(total));
        for (VkBufferImageCopy& r : regions) r.bufferOffset += st.offset;
        copy_regions_to_image(f, g, st.buffer, regions);
        return;
    }
    move_layout(f, g, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue zero = {};
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, g.levels, 0, g.layers};
    vkCmdClearColorImage(f.cb, g.img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
    move_layout(f, g, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

// ---- views ----------------------------------------------------------------------------------------------------------------
bool rt_check_on() {
    static const bool on = nxrt::config_get_bool("nvn", "rt_check", false);
    return on;
}

// The view with these fields, created once and cached on the image.
VkImageView view_for(TexGpu& g, VkImageViewType type, uint32_t base_level, uint32_t level_count, uint32_t base_layer, uint32_t layer_count,
                     VkFormat fmt, VkImageAspectFlags aspect, const VkComponentMapping& swz) {
    const std::array<uint32_t, 12> key = {static_cast<uint32_t>(type), base_level, level_count, base_layer, layer_count,
                                          static_cast<uint32_t>(fmt), static_cast<uint32_t>(aspect), static_cast<uint32_t>(swz.r),
                                          static_cast<uint32_t>(swz.g), static_cast<uint32_t>(swz.b), static_cast<uint32_t>(swz.a), 0u};
    if (g.last_view && g.last_key == key) {
        if (rt_check_on()) {   // [nvn] rt_check: the map holds the same view (notes/rt.md)
            const auto c = g.views.find(key);
            if (c == g.views.end() || c->second != g.last_view) NXLOG_W("nvn.rtcheck", "mismatch: view_for last view");
        }
        return g.last_view;
    }
    auto it = g.views.find(key);
    if (it != g.views.end()) {
        g.last_key = key;
        g.last_view = it->second;
        return it->second;
    }
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g.img.image;
    vi.viewType = type;
    vi.format = fmt;
    vi.components = swz;
    vi.subresourceRange = {aspect, base_level, level_count, base_layer, layer_count};
    // A view takes the usages of its image; a format of the view that cannot do one of them (an sRGB view cannot be stored to) restricts it.
    VkImageViewUsageCreateInfo uc = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    {
        constexpr VkImageUsageFlags kViewUsages = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkFormatProperties fp = {};
        vkGetPhysicalDeviceFormatProperties(device().physical(), fmt, &fp);
        VkImageUsageFlags u = g.usage & kViewUsages;
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) u &= ~VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) u &= ~VK_IMAGE_USAGE_STORAGE_BIT;
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) u &= ~VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (u != (g.usage & kViewUsages) && !(aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
            uc.usage = u;
            vi.pNext = &uc;
        }
    }
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(vkdev(), &vi, nullptr, &view) != VK_SUCCESS) {
        NXLOG_W(kTag, "vkCreateImageView failed for a view of format %d", static_cast<int>(fmt));
        return VK_NULL_HANDLE;
    }
    g.views.emplace(key, view);
    vk_gauge_image_views().add(1);
    return view;
}

VkImageView bad_view(const Texture& t, const char* what) {
    if (first_time("view " + std::to_string(t.id) + " " + what))
        NXLOG_W(kTag, "texture %u: view not possible (%s): the binding gets the dummy view", t.id, what);
    return VK_NULL_HANDLE;
}

const VkComponentMapping kIdentity = {};

// Dummy views: 1x1 (x1) textures of each view type, black (or depth 1.0), made the first time they are asked for.
struct Dummy {
    gfx::Image img;
    VkImageView view = VK_NULL_HANDLE;
    bool tried = false;
};
constexpr VkImageViewType kDummyTypes[6] = {VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                            VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, VK_IMAGE_VIEW_TYPE_3D};

int dummy_index(VkImageViewType type) {
    for (int i = 0; i < 6; ++i)
        if (kDummyTypes[i] == type) return i;
    return 1;   // anything else: a 2D dummy
}

struct Shared {
    std::map<uint64_t, std::vector<std::pair<SamplerInfo, VkSampler>>> samplers;
    VkSampler dummy_sampler = VK_NULL_HANDLE;
    Dummy color[6];
    Dummy sint[6], uint[6];
    Dummy depth[6];
    std::map<std::pair<int, int>, Dummy> storage;   // (view type, format): GENERAL-layout 1x1 storage images
};
Shared g_sh;

bool make_dummy(Dummy& d, VkImageViewType type, bool depth, int component) {
    d.tried = true;
    const VkFormat fmt = depth ? VK_FORMAT_D32_SFLOAT : component == 2 ? VK_FORMAT_R8G8B8A8_SINT :
                         component == 3 ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_UNORM;
    gfx::ImageDesc id;
    id.format = fmt;
    id.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    id.create_view = false;
    id.name = depth ? "nvn dummy depth" : "nvn dummy";
    switch (type) {
        case VK_IMAGE_VIEW_TYPE_1D: id.type = VK_IMAGE_TYPE_1D; break;
        case VK_IMAGE_VIEW_TYPE_3D: id.type = VK_IMAGE_TYPE_3D; break;
        case VK_IMAGE_VIEW_TYPE_CUBE:
        case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            id.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
            id.array_layers = 6;
            break;
        default: break;
    }
    std::string why;
    if (device().create_image(id, &d.img, &why) != VK_SUCCESS) {
        NXLOG_W(kTag, "dummy view image failed: %s", why.c_str());
        return false;
    }
    const VkImageAspectFlags asp = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const uint32_t layers = id.array_layers;
    const VkImage img = d.img.image;
    const bool ok = device().submit_once([&](VkCommandBuffer cmd) {
        image_barrier(cmd, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, asp, 0, 1, 0, layers);
        const VkImageSubresourceRange range = {asp, 0, 1, 0, layers};
        if (depth) {
            VkClearDepthStencilValue v = {1.0f, 0};
            vkCmdClearDepthStencilImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
        } else {
            VkClearColorValue c = {};
            vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &range);
        }
        image_barrier(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, asp, 0, 1, 0, layers);
    });
    if (!ok) {
        NXLOG_W(kTag, "dummy view clear failed");
        device().destroy_image(d.img);
        return false;
    }
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = type;
    vi.format = fmt;
    vi.subresourceRange = {asp, 0, 1, 0, layers};
    if (vkCreateImageView(vkdev(), &vi, nullptr, &d.view) != VK_SUCCESS) {
        d.view = VK_NULL_HANDLE;
        device().destroy_image(d.img);
        return false;
    }
    vk_gauge_image_views().add(1);
    return true;
}

// ---- samplers -------------------------------------------------------------------------------------------------------------
uint64_t sampler_hash(const SamplerInfo& s) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
        h ^= h >> 29;
    };
    auto bits = [](float f) {
        uint32_t u = 0;
        std::memcpy(&u, &f, 4);
        return static_cast<uint64_t>(u);
    };
    mix(static_cast<uint32_t>(s.min_filter));
    mix(static_cast<uint32_t>(s.mag_filter));
    mix(static_cast<uint32_t>(s.wrap_s));
    mix(static_cast<uint32_t>(s.wrap_t));
    mix(static_cast<uint32_t>(s.wrap_r));
    mix(bits(s.lod_min));
    mix(bits(s.lod_max));
    mix(bits(s.lod_bias));
    mix(bits(s.lod_snap));
    mix(static_cast<uint32_t>(s.compare_mode));
    mix(static_cast<uint32_t>(s.compare_func));
    for (float c : s.border_color) mix(bits(c));
    mix(static_cast<uint32_t>(s.border_kind));
    mix(bits(s.max_anisotropy));
    mix(static_cast<uint32_t>(s.reduction));
    return h;
}

VkSamplerAddressMode wrap_mode(int nvn_wrap) {
    const VkSamplerAddressMode m = vk_address_mode(nvn_wrap);
    if (m == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE && !device().features().sampler_mirror_clamp_to_edge)
        return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    return m;
}

// Without custom border colours: the nearest of transparent black, opaque black and opaque white.
VkBorderColor standard_border(const SamplerInfo& s) {
    float c[4];
    for (int k = 0; k < 4; ++k) {
        if (s.border_kind == 0) {
            c[k] = s.border_color[k];
        } else {
            uint32_t u = 0;
            std::memcpy(&u, &s.border_color[k], 4);
            c[k] = s.border_kind == 1 ? static_cast<float>(static_cast<int32_t>(u)) : static_cast<float>(u);
        }
    }
    const float cand[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 1}, {1, 1, 1, 1}};
    int best = 0;
    float best_d = 1e30f;
    for (int i = 0; i < 3; ++i) {
        float d = 0;
        for (int k = 0; k < 4; ++k) d += (c[k] - cand[i][k]) * (c[k] - cand[i][k]);
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    if (s.border_kind == 0) {
        static const VkBorderColor f[3] = {VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE};
        return f[best];
    }
    static const VkBorderColor i[3] = {VK_BORDER_COLOR_INT_TRANSPARENT_BLACK, VK_BORDER_COLOR_INT_OPAQUE_BLACK, VK_BORDER_COLOR_INT_OPAQUE_WHITE};
    return i[best];
}

// Null when the device refuses the sampler (the caller then uses the dummy sampler).
VkSampler create_sampler(const SamplerInfo& s) {
    const gfx::DeviceFeatures& ft = device().features();
    const bool mips = min_filter_uses_mips(s.min_filter);
    VkSamplerCustomBorderColorCreateInfoEXT cbc = {VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = vk_mag_filter(s.mag_filter);
    ci.minFilter = vk_min_filter(s.min_filter);
    ci.mipmapMode = mips ? vk_mipmap_mode(s.min_filter) : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = wrap_mode(s.wrap_s);
    ci.addressModeV = wrap_mode(s.wrap_t);
    ci.addressModeW = wrap_mode(s.wrap_r);
    ci.mipLodBias = s.lod_bias;
    ci.minLod = mips ? s.lod_min : 0.0f;
    ci.maxLod = mips ? s.lod_max : 0.0f;
    if (s.max_anisotropy > 1.0f && ft.sampler_anisotropy) {
        ci.anisotropyEnable = VK_TRUE;
        ci.maxAnisotropy = std::min(s.max_anisotropy, device().properties().limits.maxSamplerAnisotropy);
    }
    if (s.compare_mode == NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE) {
        ci.compareEnable = VK_TRUE;
        ci.compareOp = vk_compare_op(s.compare_func);
        // [nvn] shadow_always (NXRT_NVN_SHADOW_ALWAYS, default 0): a diagnostic that makes every depth comparison pass, so a pass
        // that reads a shadow map sees no shadow at all. The cloud sea's blue rim around characters flickers with the fog, and a
        // PCF lookup right at a silhouette is the remaining suspect (HANDOVER 90.20.3).
        static const bool always = nxrt::config_get_bool("nvn", "shadow_always", false);
        if (always) {
            ci.compareOp = VK_COMPARE_OP_ALWAYS;
            static bool told = false;
            if (!told) { told = true; NXLOG_I(kTag, "shadow_always: every depth comparison now passes (diagnostic): shadows are off"); }
        }
    }
    if (s.reduction != NVN_SAMPLER_REDUCTION_AVERAGE)
        note_unsupported("sampler reduction (min/max filtering): not enabled on the device, ignored");
    if (ft.custom_border_color) {
        // The border words are stored as the game gave them: float bits, or int / uint bits (border_kind).
        if (s.border_kind == 0) {
            ci.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            std::memcpy(cbc.customBorderColor.float32, s.border_color, sizeof(float) * 4);
        } else {
            ci.borderColor = VK_BORDER_COLOR_INT_CUSTOM_EXT;
            std::memcpy(cbc.customBorderColor.uint32, s.border_color, sizeof(uint32_t) * 4);
        }
        cbc.format = VK_FORMAT_UNDEFINED;
        ci.pNext = &cbc;
    } else {
        ci.borderColor = standard_border(s);
    }
    VkSampler out = VK_NULL_HANDLE;
    if (vkCreateSampler(vkdev(), &ci, nullptr, &out) != VK_SUCCESS) {
        NXLOG_W(kTag, "vkCreateSampler failed: the dummy sampler is used");
        return VK_NULL_HANDLE;
    }
    vk_gauge_samplers().add(1);
    return out;
}

}  // namespace

namespace {
// ---- CPU writes without a flush --------------------------------------------------------------------------------------------
// A texture in a CPU_UNCACHED pool is coherent on the console: the game writes it and the GPU sees the bytes without FlushMappedRange.
// ACNH's text renderer rasterizes the glyphs it needs into such a texture (an R8 2048x4096 glyph cache) as new characters come up; an
// image uploaded once kept the old glyph set and every later new glyph drew as nothing. The storage pages of an uploaded coherent texture
// are therefore armed in one write-watch region over the heap (nxrt/write_watch.h), before the storage is read for the upload. At the start
// of every submission the pages the CPU wrote since are handed to textures_cpu_wrote, as a flush of them would be: the textures there are
// uploaded again before their next use (and armed again). A texture the GPU renders to is not armed. [nvn] tex_write_watch = false: off.
mem::ww::Region* g_tex_ww = nullptr;
bool g_tex_ww_tried = false;
std::vector<uint64_t> g_tex_ww_pages;

mem::ww::Region* tex_ww() {
    if (!g_tex_ww_tried) {
        g_tex_ww_tried = true;
        if (nxrt::config_get_bool("nvn", "tex_write_watch", true) && mem::heap_exists())
            g_tex_ww = mem::ww::region_create(mem::kHeapBase, mem::heap_reserved());
    }
    return g_tex_ww;
}

bool tex_ww_wanted(const Texture& t, const TexGpu& g) { return t.cpu_coherent && t.mem && t.storage_size && !g.gpu_written && tex_ww(); }

void tex_ww_arm(const Texture& t, const TexGpu& g) {
    if (!tex_ww_wanted(t, g)) return;
    mem::ww::Region* r = tex_ww();
    const uint64_t a = reinterpret_cast<uint64_t>(t.mem), base = mem::ww::region_base(r);
    if (a < base) return;
    const uint64_t first = (a - base) >> 12, last = (a + t.storage_size - 1 - base) >> 12;
    mem::ww::arm(r, first, last - first + 1);   // false: a page it cannot protect (another view, a file read in progress): not watched
}

// ---- arming off the render thread ([nvn] tex_ww_async, default on) ---------------------------------------------------------------
// arm() is a VirtualQuery walk and a VirtualProtect under the region's exclusive lock. While the game streams an area those calls took the
// render thread 60 to 490 ms a frame (the hitch line's "write-watch arming", inside "uploads"). Here the render thread hashes the storage it
// uploads from and hands the arm to one worker thread. The worker arms first and hashes the storage again: a write after the arm faults and
// is reported as before (tex_poll_cpu_writes); a write between the upload's read and the arm shows as a different hash and is reported the
// same way (textures_cpu_wrote), so the texture is uploaded again. Nothing the CPU writes is missed; the only cost is that write's re-upload.
struct ArmJob {
    Ref<Texture> t;
    uint64_t first = 0, count = 0, hash = 0, seq = 0;
};
struct ArmQueue {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<ArmJob> q;
    std::unordered_map<Texture*, uint64_t> latest;     // newest job of a texture (older ones are skipped)
    uint64_t seq = 0;
    bool started = false;
};
ArmQueue* g_armq = nullptr;     // never destroyed: the worker runs until the process ends
std::atomic<uint64_t> g_arm_async_jobs{0}, g_arm_async_rewritten{0};
// the hitch log: arms the worker made, and uploads it found written before its arm (uploaded again), during a slow frame
const bool g_arm_hitch_registered =
    (nxrt::hitch_add_counter("tex_arms_async", []() -> uint64_t { return g_arm_async_jobs.load(std::memory_order_relaxed); }),
     nxrt::hitch_add_counter("tex_rewritten_before_arm", []() -> uint64_t { return g_arm_async_rewritten.load(std::memory_order_relaxed); }), true);

bool tex_ww_async_on() {
    static const bool on = nxrt::config_get_bool("nvn", "tex_ww_async", true);
    return on;
}

void arm_worker() {
    log_set_thread_name("nvn-ww-arm");
    ArmQueue& aq = *g_armq;
    std::unique_lock<std::mutex> lk(aq.mu);
    for (;;) {
        aq.cv.wait(lk, [&] { return !aq.q.empty(); });
        ArmJob j = std::move(aq.q.front());
        aq.q.pop_front();
        Texture* t = j.t.get();
        auto it = aq.latest.find(t);
        if (it == aq.latest.end() || it->second != j.seq) continue;   // a newer upload queued its own arm
        lk.unlock();
        if (!t->destroyed.load()) {
            mem::ww::arm(g_tex_ww, j.first, j.count);   // false: a page it cannot protect: not watched (as the synchronous arm)
            uint64_t h = 0;
            const bool same = texprep::hash_storage(*t, h) && h == j.hash;   // unreadable now: reported, as a write would be
            lk.lock();
            const bool newest = aq.latest.count(t) && aq.latest[t] == j.seq;
            if (newest) aq.latest.erase(t);
            lk.unlock();
            if (!same && newest) {      // written since the upload read it (or not readable): upload it again
                g_arm_async_rewritten.fetch_add(1, std::memory_order_relaxed);
                textures_cpu_wrote(t->mem, t->storage_size);
            }
        } else {
            lk.lock();
            if (aq.latest.count(t) && aq.latest[t] == j.seq) aq.latest.erase(t);
            lk.unlock();
        }
        g_arm_async_jobs.fetch_add(1, std::memory_order_relaxed);
        j.t = Ref<Texture>();     // the texture may be destroyed here
        lk.lock();
    }
}

// Render thread, after the storage was read for an upload of content `hash` (have_hash false: unknown). Arms the pages on the worker.
void tex_ww_arm_later(Texture* t, const TexGpu& g, bool have_hash, uint64_t hash) {
    if (!tex_ww_wanted(*t, g)) return;
    if (!have_hash) { tex_ww_arm(*t, g); return; }      // nothing to compare with after the arm (storage not readable): as before
    mem::ww::Region* r = tex_ww();
    const uint64_t a = reinterpret_cast<uint64_t>(t->mem), base = mem::ww::region_base(r);
    if (a < base) return;
    if (!g_armq) g_armq = new ArmQueue();
    ArmQueue& aq = *g_armq;
    std::lock_guard<std::mutex> lk(aq.mu);
    if (!aq.started) {
        aq.started = true;
        std::thread(arm_worker).detach();
    }
    ArmJob j;
    j.t = Ref<Texture>::share(t);
    j.first = (a - base) >> 12;
    j.count = ((a + t->storage_size - 1 - base) >> 12) - j.first + 1;
    j.hash = hash;
    j.seq = ++aq.seq;
    aq.latest[t] = j.seq;
    aq.q.push_back(std::move(j));
    aq.cv.notify_one();
}

// Before a GPU copy into level `level` of layer `layer` of a sparse texture: binds the host blocks of the guest tiles the game mapped
// there (a copy lands only on mapped tiles; on unbound blocks it is dropped, as on the console's unmapped pages).
void sparse_bind_for_copy(Texture* t, TexGpu& g, uint32_t layer, uint32_t level) {
    SparseState& sp = *g.sparse;
    const TexLayout& L = sp.L;
    if (layer >= g.layers || level >= g.levels || !sparse_level_chunked(sp, level)) return;   // other levels are bound at creation
    std::vector<const uint8_t*> ptrs;
    texture_virtual_tile_ptrs(*t, ptrs);
    const tegra::LevelLayout& lv = L.layout.levels[level];
    const uint32_t bw = L.desc.block_w, bh = L.desc.block_h, bpb = L.desc.bytes_per_block;
    const uint64_t base = static_cast<uint64_t>(layer) * L.layout.tiled_layer_stride + lv.tiled_offset;
    const uint64_t block_bytes = 512ull * lv.gob_blocks_y, per = kGuestTile / block_bytes;
    const uint64_t gob_cols = static_cast<uint64_t>(lv.blocks_x) * bpb / 64;
    const uint32_t nbx = static_cast<uint32_t>(per * 64 / bpb), nby = 8u * lv.gob_blocks_y;
    const uint32_t lw = std::max(1u, g.base.width >> level), lh = std::max(1u, g.base.height >> level);
    uint32_t mapped = 0;
    for (uint64_t off = base; off < base + lv.tiled_size; off += kGuestTile) {
        const size_t ti = static_cast<size_t>(off / kGuestTile);
        if (ti >= ptrs.size() || !ptrs[ti]) continue;
        const uint64_t first = (off - base) / block_bytes;
        const uint32_t x0 = static_cast<uint32_t>((first % gob_cols) * 64 / bpb) * bw, y0 = static_cast<uint32_t>(first / gob_cols) * nby * bh;
        if (x0 >= lw || y0 >= lh) continue;
        sparse_bind_rect(g, layer, level, x0, y0, std::min(nbx * bw, lw - x0), std::min(nby * bh, lh - y0));
        ++mapped;
    }
    sparse_flush_binds(g);
    static int logged = 0;
    if (logged < 12) {
        ++logged;
        NXLOG_I(kTag, "texture %u: copy into layer %u level %u: %u mapped tiles of %llu bound (%zu tile pointers); %llu MB bound", t->id, layer, level, mapped,
                static_cast<unsigned long long>(lv.tiled_size / kGuestTile), ptrs.size(), static_cast<unsigned long long>(sp.bytes >> 20));
    }
}

}  // namespace

// ---- texture interface (gpu::*, internal.h) -----------------------------------------------------------------------------
TexGpu* tex_gpu(Texture* t) { return tex_or_null(t); }

bool tex_gpu_rendered(Texture* t) {
    TexGpu* g = tex_or_null(t);
    return g && g->gpu_written;
}

TexGpu* tex_gpu_attachment(Texture* t) {
    if (!t || t->gpu || !active()) return tex_or_null(t);
    if (texture_registry_find_alias(t)) return tex_or_null(t);   // shares the image (and its scale) of the texture it aliases
    return tex_or_null(t, attachment_scale(*t));
}

TexGpu* tex_gpu_scaled(Texture* t, float scale) { return tex_or_null(t, scale); }

bool ladder_lock_active() {
    static const bool on = [] {
        if (nxrt::gfx::tuning().game_handles_render_quality.load(std::memory_order_relaxed)) return false;   // the game module sizes the 3D pass
        const nxrt::RenderQualityMode* m = nxrt::render_quality_mode(nxrt::config_get_str("upscale", "render_quality", "").c_str());
        const bool lock = m ? m->share > 0.0 : nxrt::config_get_bool("upscale", "lock_render_size", false);
        if (lock) NXLOG_I(kTag, "dynamic-resolution lock on (%s)", m ? "[upscale] render_quality" : "[upscale] lock_render_size");
        return lock;
    }();
    return on;
}

// Not 1 while any target scales: the callers ask "is scaling on". The ladder lock scales the lower rungs even when both scales are 1, so
// that case answers with a value just off 1.
float render_scale() {
    const float s = render_scale_now();
    if (s != 1.0f) return s;
    const float o = output_scale_now();
    if (o != 1.0f) return o;
    return ladder_lock_active() ? 1.0001f : 1.0f;
}

float render_scale_live() { return render_scale_now(); }

float output_scale_live() { return output_scale_now(); }

uint32_t quality_output_height_live() {
    const QualityScales& q = quality_scales();
    return (q.set && q.out_h > 0) ? static_cast<uint32_t>(q.out_h) : 0u;
}

float tex_scale(Texture* t) {
    return (t && t->gpu && !t->gpu->failed) ? t->gpu->scale : 1.0f;
}

VkExtent3D tex_image_extent(Texture* t, uint32_t level) {
    TexGpu* g = tex_or_null(t);
    return g ? level_extent(g->base, level) : tex_extent(t, level);
}

float tex_scale_wanted(Texture* t) {
    TexGpu* g = tex_or_null(t);
    if (!g || g->scale_blocked || g->transcoded || is_block_format(g->format)) return g ? g->scale : 1.0f;
    return attachment_scale(*t);
}

// Puts `ni` (shape s, format nf) in place of the texture's image, the content blitted over when the formats allow it. The old image and its
// views are destroyed after the frames that use them.
static void swap_image(Texture* t, TexGpu* g, Frame& f, const Shape& s, const gfx::Image& ni, VkFormat nf) {
    VkFormatProperties fp = {}, fq = {};
    vkGetPhysicalDeviceFormatProperties(device().physical(), g->format, &fp);
    vkGetPhysicalDeviceFormatProperties(device().physical(), nf, &fq);
    const bool can_blit = g->layout != VK_IMAGE_LAYOUT_UNDEFINED && s.samples <= 1 && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                          (fq.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) &&
                          (g->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && (g->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    VkImageLayout nl = VK_IMAGE_LAYOUT_UNDEFINED;
    if (can_blit) {
        move_layout(f, *g, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        image_barrier(f.cb, ni.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, g->aspect, 0, s.levels, 0, s.layers);
        std::vector<VkImageBlit> regions;
        for (uint32_t l = 0; l < s.levels; ++l) {
            const VkExtent3D a = level_extent(g->base, l), b = level_extent(s.base, l);
            VkImageBlit r = {};
            r.srcSubresource = {g->aspect, l, 0, s.layers};
            r.dstSubresource = {g->aspect, l, 0, s.layers};
            r.srcOffsets[1] = {static_cast<int32_t>(a.width), static_cast<int32_t>(a.height), 1};
            r.dstOffsets[1] = {static_cast<int32_t>(b.width), static_cast<int32_t>(b.height), 1};
            regions.push_back(r);
        }
        const VkFilter filter = (!g->depth && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                                    ? VK_FILTER_LINEAR
                                    : VK_FILTER_NEAREST;
        vkCmdBlitImage(f.cb, g->img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ni.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(regions.size()),
                       regions.data(), filter);
        nl = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    }
    gfx::Image old = g->img;
    std::vector<VkImageView> views;
    for (auto& kv : g->views) views.push_back(kv.second);
    g->views.clear();
    g->last_view = VK_NULL_HANDLE;
    g->last_req_valid = false;
    defer_destroy([old, views]() mutable {
        for (VkImageView v : views) { vkDestroyImageView(vkdev(), v, nullptr); vk_gauge_image_views().sub(1); }
        device().destroy_image(old);
    });
    g->img = ni;
    g->base = s.base;
    g->layout = nl;
    pool_texture_remade(t);
}

// Remakes the image at another scale (Ryujinx scales a texture when it becomes a render target and blacklists one that cannot be
// scaled). The content is blitted over when the format allows it (otherwise it starts undefined). Going to 1 is for good. The old image
// and its views are destroyed after the frames that use them.
bool tex_rescale(Texture* t, Frame& f, float to, const char* why) {
    TexGpu* g = tex_or_null(t);
    if (!g || g->scale == to) return false;
    if (to != 1.0f && (g->scale_blocked || g->transcoded || is_block_format(g->format))) return false;
    Shape s = shape_of(*t);
    if (to != 1.0f) {
        s.base.width = static_cast<uint32_t>(std::lround(s.base.width * to));
        s.base.height = static_cast<uint32_t>(std::lround(s.base.height * to));
    }
    gfx::Image ni;
    std::string err;
    if (device().create_image(make_desc(s, g->format, g->usage, base_flags(s, g->format)), &ni, &err) != VK_SUCCESS) {
        NXLOG_W(kTag, "texture %u: cannot remake it at %ux%u (%s): it keeps scale %.3f", t->id, s.base.width, s.base.height, err.c_str(), g->scale);
        if (to == 1.0f) g->scale_blocked = true;
        return false;
    }
    static int logged = 0;
    if (logged++ < 60)
        NXLOG_I(kTag, "texture %u: %s %dx%d now rendered at %ux%u (%s)", t->id, g->fmt ? g->fmt->name : "?", t->b.width, t->b.height, s.base.width, s.base.height, why);
    swap_image(t, g, f, s, ni, g->format);
    g->scale = to;
    if (to == 1.0f) g->scale_blocked = true;
    return true;
}

bool tex_promote_float(Texture* t, Frame& f, const char* why) {
    TexGpu* g = tex_or_null(t);
    const bool is_narrow = g && (g->format == VK_FORMAT_R8G8B8A8_UNORM || g->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32);
    if (!is_narrow || g->promoted || g->float_tried || g->type != VK_IMAGE_TYPE_2D || g->levels != 1 || g->layers != 1 || g->sparse) return false;
    constexpr VkFormat kFloat = VK_FORMAT_R16G16B16A16_SFLOAT;
    Shape s = shape_of(*t);
    if (s.samples > 1) return false;
    s.base = g->base;   // the scaled size
    const VkImageCreateFlags flags = base_flags(s, kFloat);
    gfx::Image ni;
    std::string err;
    if (!device().image_supported(make_desc(s, kFloat, g->usage, flags)) ||
        device().create_image(make_desc(s, kFloat, g->usage, flags), &ni, &err) != VK_SUCCESS) {
        NXLOG_W(kTag, "texture %u: cannot keep it as float16 (%s): it keeps its format", t->id, err.empty() ? "usage not supported" : err.c_str());
        g->float_tried = true;   // not tried again
        return false;
    }
    NXLOG_I(kTag, "texture %u: %s %ux%u now float16 for the HDR scene (%s)", t->id, g->fmt ? g->fmt->name : "?", s.base.width, s.base.height, why);
    swap_image(t, g, f, s, ni, kFloat);
    g->format = kFloat;
    g->promoted = true;
    g->mutable_fmt = srgb_partner(kFloat) != VK_FORMAT_UNDEFINED || bit_alias_class(kFloat);
    g->sampled_formats.clear();
    g->last_sampled_fmt = VK_FORMAT_MAX_ENUM;
    return true;
}

void tex_poll_cpu_writes() {
    if (!g_tex_ww) return;
    g_tex_ww_pages.clear();
    mem::ww::take_written(g_tex_ww, g_tex_ww_pages);
    if (g_tex_ww_pages.empty()) return;
    std::sort(g_tex_ww_pages.begin(), g_tex_ww_pages.end());
    const uint64_t base = mem::ww::region_base(g_tex_ww);
    for (size_t i = 0; i < g_tex_ww_pages.size();) {
        size_t j = i + 1;
        while (j < g_tex_ww_pages.size() && g_tex_ww_pages[j] <= g_tex_ww_pages[j - 1] + 1) ++j;   // a run of written pages: one call
        textures_cpu_wrote(reinterpret_cast<const void*>(base + (g_tex_ww_pages[i] << 12)), (g_tex_ww_pages[j - 1] - g_tex_ww_pages[i] + 1) << 12);
        i = j;
    }
}

// ---- GPU untile ([nvn] gpu_untile, default on) ----------------------------------------------------------------------------------
// A block-linear texture the CPU rewrites every frame (Pokopia: three 1024x1024 RGBA8 textures in turn) cost the render thread ~3 ms
// per upload: untile 4 MiB on the CPU, copy it into staging, copy that to the image. Instead a compute shader untiles straight from
// the pool (the game's memory, imported) into a device-local linear buffer, which is copied to the image: no CPU work. Like a sampler
// on the console, it reads the storage when the GPU runs the command. One level, one layer, 2D, block depth 1, rows of whole 16-byte
// pieces, the image in the storage's own format, 64 KiB and more; anything else takes the CPU path.
namespace {
#include "nvn_untile_shader.inc"
struct UntilePush { uint32_t base, ppr, total, gobs_x, ys, sw2; };
struct Untiler {
    bool tried = false, ok = false;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    static constexpr uint32_t kRing = 16;
    struct Entry { VkDescriptorSet set = VK_NULL_HANDLE; gfx::Buffer scratch; uint64_t serial = 0; };
    Entry ring[kRing];
    uint32_t next = 0;
    VkDeviceSize ssbo_align = 256;
};
Untiler g_untile;

bool untiler_init() {
    Untiler& u = g_untile;
    if (u.tried) return u.ok;
    u.tried = true;
    VkDevice d = vkdev();
    VkPhysicalDeviceProperties props = {};
    vkGetPhysicalDeviceProperties(device().physical(), &props);
    u.ssbo_align = std::max<VkDeviceSize>(16, props.limits.minStorageBufferOffsetAlignment);
    const VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                               {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo sli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sli.bindingCount = 2;
    sli.pBindings = b;
    if (vkCreateDescriptorSetLayout(d, &sli, nullptr, &u.set_layout) != VK_SUCCESS) return false;
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(UntilePush)};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &u.set_layout;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(d, &pli, nullptr, &u.layout) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof kUntileComp;
    mi.pCode = kUntileComp;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(d, &mi, nullptr, &m) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
    ci.layout = u.layout;
    const VkResult pr = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, nullptr, &u.pipe);
    vkDestroyShaderModule(d, m, nullptr);
    if (pr != VK_SUCCESS) return false;
    const VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * Untiler::kRing};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = Untiler::kRing;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(d, &dpi, nullptr, &u.pool) != VK_SUCCESS) return false;
    for (Untiler::Entry& e : u.ring) {
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = u.pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &u.set_layout;
        if (vkAllocateDescriptorSets(d, &ai, &e.set) != VK_SUCCESS) return false;
    }
    u.ok = true;
    NXLOG_I(kTag, "GPU untile on ([nvn] gpu_untile)");
    return true;
}

// A pitch-linear texture whose rows are whole texels: the copy to the image reads the pool directly (no CPU copy, no staging).
bool gpu_pitch_copy(Texture* t, TexGpu& g, Frame& f, const TexLayout& L) {
    const uint32_t bpb = L.fmt->bytes;
    if (!bpb || L.pitch % bpb || L.fmt->block_w != 1 || L.fmt->block_h != 1 || g.base.depth != 1) return false;
    const uint64_t bytes = L.pitch * g.base.height;
    if (bytes > t->storage_size) return false;
    const BufRef br = resolve_buffer(reinterpret_cast<uint64_t>(t->mem), bytes);
    if (!br.ok || br.offset % std::max<uint32_t>(4, bpb)) return false;
    memory_barrier(f.cb);                          // earlier GPU writes to the storage
    VkBufferImageCopy r = {};
    r.bufferOffset = br.offset;
    r.bufferRowLength = static_cast<uint32_t>(L.pitch / bpb);
    r.bufferImageHeight = g.base.height;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {g.base.width, g.base.height, 1};
    copy_regions_to_image(f, g, br.buffer, {r});
    return true;
}

// True when the image now gets the storage's content from a GPU untile (or pitch copy) recorded into f.
bool gpu_untile_impl(Texture* t, TexGpu& g, Frame& f, const char** why);
bool gpu_untile(Texture* t, TexGpu& g, Frame& f) {
    const char* why = "";
    if (gpu_untile_impl(t, g, f, &why)) return true;
    static int logged = 0;
    if (t->storage_size >= (1u << 20) && logged < 12) {
        ++logged;
        NXLOG_I(kTag, "texture %u: GPU untile not used (%s): CPU upload", t->id, why);
    }
    return false;
}

bool gpu_untile_impl(Texture* t, TexGpu& g, Frame& f, const char** why) {
    static const bool on = nxrt::config_get_bool("nvn", "gpu_untile", true);
    if (!on) return *why = "off", false;
    if (!t->mem || t->vpool || t->levels != 1 || t->layers != 1 || t->storage_size < (64u << 10)) return *why = "storage, levels or layers", false;
    if (g.levels != 1 || g.layers != 1 || g.transcoded || !g.fmt || g.format != g.fmt->vk || !(g.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return *why = "image format or usage", false;
    const TexLayout L = compute_texture_layout(t->b);
    if (!L.valid || !L.fmt || L.fmt->astc || L.levels != 1 || L.layers != 1) return *why = "layout", false;
    if (!L.block_linear) return gpu_pitch_copy(t, g, f, L) || (*why = "pitch", false);
    if (!t->block_linear || L.layout.levels.size() != 1) return *why = "layout levels", false;
    const tegra::LevelLayout& lv = L.layout.levels[0];
    const uint64_t row_bytes = static_cast<uint64_t>(lv.blocks_x) * L.desc.bytes_per_block;
    if (lv.depth != 1 || lv.gob_blocks_z != 1 || row_bytes % 16 || lv.tiled_offset != 0) return *why = "3D or row size", false;
    const uint64_t lin = row_bytes * lv.blocks_y;
    const uint64_t total = lin / 16;
    if (total == 0 || total > 64ull * 65535) return false;
    const uint32_t gobs_x = static_cast<uint32_t>((row_bytes + 63) / 64);
    uint32_t ys = 0;
    while ((1u << ys) < lv.gob_blocks_y) ++ys;
    // the GOBs of every block row, whole blocks: what the shader may read
    const uint64_t tiled = static_cast<uint64_t>((lv.blocks_y + 8 * lv.gob_blocks_y - 1) / (8 * lv.gob_blocks_y)) * gobs_x * lv.gob_blocks_y * 512;
    if (tiled > t->storage_size) return *why = "storage size", false;
    const BufRef br = resolve_buffer(reinterpret_cast<uint64_t>(t->mem), tiled);
    if (!br.ok) return *why = "not in a pool", false;
    if (!untiler_init()) return false;
    Untiler& u = g_untile;
    const VkDeviceSize boff = br.offset & ~(u.ssbo_align - 1);
    const VkDeviceSize delta = br.offset - boff;
    if (delta % 16) return false;
    Untiler::Entry& e = u.ring[u.next];
    if (e.serial && completed_serial() < e.serial) return false;     // its set and scratch may still be in use
    u.next = (u.next + 1) % Untiler::kRing;
    if (!e.scratch || e.scratch.size < lin) {
        if (e.scratch) {
            gfx::Buffer old = e.scratch;
            defer_destroy([old]() mutable { device().destroy_buffer(old); });
            e.scratch = gfx::Buffer{};
        }
        if (device().create_buffer(lin, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, gfx::MemoryUse::GpuOnly, &e.scratch, "nvn untile") != VK_SUCCESS) {
            e.scratch = gfx::Buffer{};
            return false;
        }
    }
    const VkDescriptorBufferInfo bi[2] = {{br.buffer, boff, delta + tiled}, {e.scratch.buffer, 0, lin}};
    VkWriteDescriptorSet w[2] = {};
    for (int i = 0; i < 2; ++i) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = e.set;
        w[i].dstBinding = static_cast<uint32_t>(i);
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[i].pBufferInfo = &bi[i];
    }
    vkUpdateDescriptorSets(vkdev(), 2, w, 0, nullptr);
    const UntilePush pc = {static_cast<uint32_t>(delta / 16), static_cast<uint32_t>(row_bytes / 16), static_cast<uint32_t>(total), gobs_x, ys,
                           L.desc.gob_switch2 ? 1u : 0u};
    memory_barrier(f.cb);                          // earlier writes to the storage, and earlier reads of the scratch
    vkCmdBindPipeline(f.cb, VK_PIPELINE_BIND_POINT_COMPUTE, u.pipe);
    vkCmdBindDescriptorSets(f.cb, VK_PIPELINE_BIND_POINT_COMPUTE, u.layout, 0, 1, &e.set, 0, nullptr);
    vkCmdPushConstants(f.cb, u.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(f.cb, static_cast<uint32_t>((total + 63) / 64), 1, 1);
    memory_barrier(f.cb);
    VkBufferImageCopy r = {};
    r.bufferRowLength = lv.blocks_x * L.desc.block_w;
    r.bufferImageHeight = lv.blocks_y * L.desc.block_h;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {g.base.width, g.base.height, 1};
    copy_regions_to_image(f, g, e.scratch.buffer, {r});
    e.serial = f.serial;
    return true;
}
}  // namespace

void tex_ensure_current(Texture* t, Frame& f) {
    NXFT_MIN("tex.ensure", 30000);
    TexGpu* g = tex_or_null(t);
    if (!g || g->depth) return;
    if (t->b.samples > 1 || target_is_multisample(t->b.target)) return;   // multisampled images are only ever rendered
    if (t->overflow) {   // host-backed storage (nvn_core.h): no bytes in the game's memory; the image starts cleared, then only the GPU writes it
        ++g->h_ensure;
        ++g->h_overflow;
        t->cpu_dirty.store(false);
        if (!g->uploaded && !g->gpu_written) fill_zero(f, *g);
        g->uploaded = true;
        return;
    }
    // A coherent texture the CPU rewrites every frame (Pokopia: three 1024x1024 RGBA8 textures in turn) cost one write-watch fault per 4 KiB
    // page per rewrite (~3500 a second on the main thread, inside the game's writes) because each upload armed its pages again. Once its CPU
    // uploads come kStreamGap presents apart or closer kStreamAfter times in a row, and the GPU untile path takes it, it is "streamed": never
    // armed again, and read from the pool once per present at its first use (a compute untile; the bytes the CPU wrote that frame, as a
    // console GPU sampling the memory would see them). [nvn] tex_stream = false: off.
    constexpr uint32_t kStreamGap = 4, kStreamAfter = 8;   // gap 4: Pokopia rewrites its three in turn (every third present each)
    static const bool stream_on = nxrt::config_get_bool("nvn", "tex_stream", true);
    const uint32_t now = static_cast<uint32_t>(counters().presents.load(std::memory_order_relaxed));
    if (g->streamed) {
        if (g->streamed_at == now && g->uploaded) return;
        t->cpu_dirty.exchange(false);
        if (gpu_untile(t, *g, f)) {
            g->uploaded = true;
            g->gpu_written = false;
            g->streamed_at = now;
            return;
        }
        g->streamed = false;                     // the untile path no longer takes it: back to write-watched uploads below
        t->cpu_dirty.store(true);
    }
    const bool dirty = t->cpu_dirty.load();
    ++g->h_ensure;
    if (g->uploaded && !dirty) { ++g->h_skip_uploaded; return; }   // the image already holds the storage's content
    nxrt::HitchTimer ht_upload(nxrt::kHpRenderUpload);   // the hitch line: an upload (or its GPU untile) on the render thread
    if (dirty && g->uploaded && stream_on && t->cpu_coherent) {   // an upload for a CPU write (not the first one)
        g->cpu_streak = now - g->cpu_upload_at <= kStreamGap ? g->cpu_streak + 1 : 1;
        g->cpu_upload_at = now;
        if (g->cpu_streak >= kStreamAfter && g->untiled) {
            g->streamed = true;
            g->streamed_at = now;
            NXLOG_I(kTag, "texture %u (%ux%u, %llu KiB): rewritten by the CPU every frame: read once per present, no longer write-watched", t->id,
                    g->base.width, g->base.height, static_cast<unsigned long long>(t->storage_size >> 10));
            t->cpu_dirty.exchange(false);
            if (gpu_untile(t, *g, f)) { g->uploaded = true; g->gpu_written = false; return; }
            g->streamed = false;
            t->cpu_dirty.store(true);
        }
    }
    if (g->gpu_written && !dirty) { ++g->h_skip_gpu; return; }   // the GPU rendered it and the CPU did not write since
    if (g->sparse) {                             // a sparse-residency image: the dirty tiles only
        t->cpu_dirty.exchange(false);
        sparse_update(t, *g, f);
        return;
    }
    if (g->scale != 1.0f && dirty && (g->uploaded || g->gpu_written)) {
        static int logged = 0;
        if (logged++ < 20) NXLOG_W(kTag, "texture %u: the CPU wrote a scaled render target: the write is not uploaded", t->id);
    }
    // A float16 render target of the HDR scene, or a scaled one: the NVN bytes in memory do not fit the image. It starts cleared.
    if (g->promoted || g->scale != 1.0f) {
        t->cpu_dirty.exchange(false);
        if (!g->uploaded) fill_zero(f, *g);
        g->uploaded = true;
        return;
    }
    t->cpu_dirty.exchange(false);
    // before the storage is read: a write from now on makes it dirty again. Off the render thread (tex_ww_arm_later): the content hash of what
    // the upload reads is taken here instead, and the worker compares it after arming.
    const bool arm_later = tex_ww_async_on() && tex_ww_wanted(*t, *g);
    if (!arm_later) tex_ww_arm(*t, *g);
    uint64_t content_hash = 0;
    bool have_hash = false;
    if (g->gpu_written) {
        static int logged = 0;
        if (logged++ < 20) NXLOG_W(kTag, "texture %u: the GPU wrote it, the game flushed memory it overlaps: its storage replaces the image content", t->id);
    }

    g->untiled = false;
    // the untile reads the pool when the GPU runs it: hashed now, armed after (only when the untile can take it: the image in the storage's format)
    if (arm_later && t->levels == 1 && t->layers == 1 && t->storage_size >= (64u << 10) && !g->transcoded && g->fmt && g->format == g->fmt->vk)
        have_hash = texprep::hash_storage(*t, content_hash);
    if (gpu_untile(t, *g, f)) {
        if (arm_later) tex_ww_arm_later(t, *g, have_hash, content_hash);
        g->untiled = true;
        ft::mark("tex.untile", t->id);
        be::tx_mark("tx.use", t);
        g->uploaded = true;
        g->gpu_written = false;
        texprep::note_uploaded(t);
        counters().texture_uploads.fetch_add(1);
        return;
    }

    const gfx::DeviceFeatures& ft = device().features();
    TexCaps caps;
    caps.bc = ft.bc;
    caps.astc = ft.astc_ldr;
    caps.bc7_transcode = true;
    caps.upgrade = true;
    caps.image_format = g->format;
    PreparedTexture prep;
    bool ok = false;
    bool from_job = false;
    const uint64_t t_prep0 = ft::now_ns();
    gfx::Buffer staged;                        // a big background result comes with its upload buffer already filled
    uint64_t take_hash = 0;
    if (texprep::take(t, prep, &staged, &take_hash)) {     // prepared in the background from the current storage content (nvn_texprep.h)
        if (prep.format == g->format) {
            content_hash = take_hash;
            have_hash = true;
            ok = from_job = true;
        } else {                               // another image format than the one it was made for (a fallback format): prepare it again
            prep = PreparedTexture();
            if (staged) device().destroy_buffer(staged);
            staged = gfx::Buffer{};
        }
    }
    if (!ok) {
        static const uint16_t zid = ft::zone_id("tex.prepare");
        ft::Scope zs(zid, 30000, t->id);
        if (arm_later && !have_hash) have_hash = texprep::hash_storage(*t, content_hash);   // before the read the upload uses
        // ASTC without a cache entry, needed now: a quick stand-in (preset 0) instead of the full transcode; the background job makes the real data
        caps.provisional = texprep::wants_provisional(t);
        ok = prepare_texture(*t, caps, prep);
    }
    be::tx_mark("tx.use", t);
    {
        static const bool log_uploads = nxrt::config_get_bool("nvn", "tex_prep_log", false);      // [nvn] tex_prep_log = 1: one line per upload with where the data came from
        if (log_uploads)
            NXLOG_I(kTag, "upload t%u %s %ux%ux%u L%u storage %llu KB%s sched 0x%x gen %u: %s %.2f ms", t->id, t->fmt ? t->fmt->name : "?", t->b.width, t->b.height, t->b.depth, t->levels,
                    static_cast<unsigned long long>(t->storage_size >> 10), t->vpool ? " sparse" : "", static_cast<unsigned>(t->prep_sched.load()), static_cast<unsigned>(t->prep_gen.load()),
                    from_job ? "background" : "render thread", static_cast<double>(ft::now_ns() - t_prep0) * 1e-6);
    }
    if (!ok || prep.format != g->format || !(g->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        NXLOG_E(kTag, "texture %u: not uploaded (%s): the image is cleared", t->id,
                !ok ? prep.error.c_str() : "the image format differs from the storage format or the image cannot be written");
        if (staged) device().destroy_buffer(staged);
        if (arm_later) tex_ww_arm_later(t, *g, have_hash, content_hash);   // as the synchronous arm: a later write tries again
        ++g->h_fail_clears;
        fill_zero(f, *g);
        g->uploaded = true;
        g->gpu_written = false;
        return;
    }

    {
        uint64_t w0 = 0;
        if (!prep.data.empty()) std::memcpy(&w0, prep.data.data(), std::min<size_t>(8, prep.data.size()));
        tev(t, "upload", w0, dirty ? 1 : 0);
    }
    const uint64_t bytes = staged ? staged.size : prep.data.size();
    UploadAlloc st = staged ? f.adopt_staging(staged) : f.staging(bytes);
    if (!st) {
        t->cpu_dirty.store(true);                // try again next time
        return;
    }
    if (!staged) std::memcpy(st.ptr, prep.data.data(), static_cast<size_t>(bytes));
    std::vector<VkBufferImageCopy> regions;
    regions.reserve(prep.level.size());
    for (uint32_t i = 0; i < prep.level.size(); ++i) {
        const PreparedLevel& pl = prep.level[i];
        VkBufferImageCopy r = {};
        r.bufferOffset = st.offset + pl.offset;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, g->layers};
        r.imageExtent = {pl.width, pl.height, pl.depth};
        regions.push_back(r);
    }
    copy_regions_to_image(f, *g, st.buffer, regions);
    {   // what the copy was given, for the texdump history line
        // Counted over the prepared data in host memory, never over the staging buffer: that one is write-combined, and reading
        // it back costs tens of ms per MB (a render thread upload of 9 MB took 1.7 s that way).
        const uint64_t n = std::min<uint64_t>(prep.data.size(), 1u << 20);
        uint64_t nz = 0;
        for (uint64_t i = 0; i < n; ++i) nz += prep.data[static_cast<size_t>(i)] != 0;
        g->h_uploads++;
        g->h_last_bytes = bytes;
        g->h_last_nonzero = prep.data.empty() ? ~0ull : nz;   // ~0: the data came with the staging buffer (background job), not counted
        g->h_last_layers = g->layers;
        g->h_last_regions = static_cast<uint32_t>(regions.size());
    }
    if (arm_later) tex_ww_arm_later(t, *g, have_hash, content_hash);
    g->uploaded = true;
    g->gpu_written = false;
    texprep::note_uploaded(t);
    if (prep.provisional) texprep::provisional_uploaded(t);
    else texprep::final_uploaded(t);
    counters().texture_uploads.fetch_add(1);
    counters().texture_upload_bytes.fetch_add(bytes);
    if (prep.transcoded) counters().bc7_transcodes.fetch_add(1);
}

void tex_transition(Texture* t, Frame& f, VkImageLayout layout) {
    TexGpu* g = tex_or_null(t);
    // Diagnostic (HANDOVER 33): an image that was written coming back through UNDEFINED loses its content (recreated image, or a
    // transition recorded as a discard). The probe list t50 is built and then found as one repeated value.
    if (g && g->layout == VK_IMAGE_LAYOUT_UNDEFINED && g->gpu_written)
        NXLOG_I(kTag, "t%u: transition from UNDEFINED after it was written (content discarded)", t->id);
    if (g && g->layout != layout) pool_note_layout(t, layout);
    if (g) move_layout(f, *g, layout);
}

VkImageLayout tex_layout(Texture* t) {
    return (t && t->gpu && !t->gpu->failed) ? t->gpu->layout : VK_IMAGE_LAYOUT_UNDEFINED;
}

void tex_sparse_before_copy(Texture* t, uint32_t layer, uint32_t level) {
    TexGpu* g = tex_or_null(t);
    if (g && g->sparse) sparse_bind_for_copy(t, *g, layer, level);
}

void tex_mark_gpu_written(Texture* t) {
    TexGpu* g = tex_or_null(t);
    if (!g) return;
    ++g->h_gpu_writes;
    g->gpu_written = true;
    t->cpu_dirty.store(false);                   // the GPU data is the newer one until the CPU writes again
}

VkImage tex_image(Texture* t) {
    TexGpu* g = tex_or_null(t);
    return g ? g->img.image : VK_NULL_HANDLE;
}

VkFormat tex_vk_format(Texture* t) {
    TexGpu* g = tex_or_null(t);
    return g ? g->format : VK_FORMAT_UNDEFINED;
}

VkImageAspectFlags tex_aspect(Texture* t) {
    TexGpu* g = tex_or_null(t);
    return g ? g->aspect : VK_IMAGE_ASPECT_COLOR_BIT;
}

VkExtent3D tex_extent(Texture* t, uint32_t level) { return level_extent(shape_of(*t).base, level); }

uint32_t tex_levels(Texture* t) { return t->levels; }

uint32_t tex_layers(Texture* t) { return t->layers; }

bool tex_is_depth(Texture* t) { return t->fmt && t->fmt->aspect != kAspectColor; }

bool tex_copy_source_ok(Texture* t) {
    TexGpu* g = tex_or_null(t);
    return g && (g->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) && g->layout != VK_IMAGE_LAYOUT_UNDEFINED && shape_of(*t).samples <= 1;
}

VkImageView tex_sampled_view(Texture* t, const ViewRequest& req) {
    TexGpu* g = tex_or_null(t);
    if (!g) return VK_NULL_HANDLE;
    if (g->last_req_valid &&
        g->last_req.type == req.type &&
        g->last_req.depth_compare == req.depth_compare &&
        g->last_req.base_level == req.base_level &&
        g->last_req.level_count == req.level_count &&
        g->last_req.base_layer == req.base_layer &&
        g->last_req.layer_count == req.layer_count &&
        g->last_req.format == req.format &&
        g->last_req.depth_aspect == req.depth_aspect &&
        g->last_req.component == req.component &&
        g->last_req.swizzle.r == req.swizzle.r &&
        g->last_req.swizzle.g == req.swizzle.g &&
        g->last_req.swizzle.b == req.swizzle.b &&
        g->last_req.swizzle.a == req.swizzle.a) {
        return g->last_req_view;
    }
    const bool is3d = g->type == VK_IMAGE_TYPE_3D;
    const uint32_t total_layers = is3d ? g->base.depth : g->layers;   // 3D images: the slices are the layers of 2D views
    const uint32_t bl = req.base_level;
    if (bl >= g->levels) return bad_view(*t, "base level out of range");
    const uint32_t nl = req.level_count ? req.level_count : g->levels - bl;
    if (nl == 0 || bl + nl > g->levels) return bad_view(*t, "level range out of range");
    const uint32_t bly = req.base_layer;
    uint32_t nly = 1;
    switch (req.type) {
        case VK_IMAGE_VIEW_TYPE_2D:
            // A 2D sampler over an array texture (or a texture view of several layers) reads the first layer of the range
            // (inferred for a 2D TEX over an array header; before, the binding got the black dummy).
            if (bly >= total_layers) return bad_view(*t, "2D view of a layer out of range");
            break;
        case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
            nly = req.layer_count ? req.layer_count : total_layers - bly;
            if (nly == 0 || bly + nly > total_layers) return bad_view(*t, "2D array layer range out of range");
            break;
        case VK_IMAGE_VIEW_TYPE_CUBE:
            if (!g->cube || is3d || bly % 6 != 0 || bly + 6 > g->layers) return bad_view(*t, "cube needs a cube-compatible image of 6 layers");
            nly = 6;
            break;
        case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            nly = req.layer_count ? req.layer_count : g->layers - bly;
            if (!g->cube || is3d || nly == 0 || nly % 6 != 0 || bly % 6 != 0 || bly + nly > g->layers)
                return bad_view(*t, "cube array needs a cube-compatible image with a multiple of 6 layers");
            break;
        case VK_IMAGE_VIEW_TYPE_3D:
            if (!is3d || bly != 0) return bad_view(*t, "3D view of an image that is not 3D");
            break;
        default:
            return bad_view(*t, "1D views are not supported (the image is 2D with height 1)");
    }
    VkFormat fmt = req.format == VK_FORMAT_UNDEFINED ? g->format : promoted_view_format(*g, req.format);
    if (req.component != 0 && g->mutable_fmt) {
        // The shader's sampled type decides how the bits read: float shaders over an integer texture (and the reverse) see the raw bits.
        // Apply this to explicit NVN views too. A UINT view of float storage is compatible with
        // the image, but not with the pool's float OpTypeImage (VUID-format-07753).
        VkFormat a = req.component == 1 ? float_alias(fmt) : req.component == 2 ? sint_alias(fmt) : uint_alias(fmt);
        if (a == VK_FORMAT_UNDEFINED && req.component == 1 && view_reinterpret_on()) a = unorm_alias(fmt);
        if (a != VK_FORMAT_UNDEFINED && format_view_ok(*g, a)) fmt = a;
    }
    if (!format_view_ok(*g, fmt)) {
        char what[160];
        snprintf(what, sizeof what, "view format %d is not compatible with the image's %d (NVN texture format %d, image mutable %d)", static_cast<int>(fmt),
                 static_cast<int>(g->format), static_cast<int>(t->b.format), g->mutable_fmt ? 1 : 0);
        return bad_view(*t, what);
    }
    VkImageAspectFlags asp = g->aspect;
    bool stencil_bits = false;   // the game reads the stencil plane through a float-declared sampler
    if (g->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        // NVN's depth_stencil_mode says which plane the game reads, and that is what decides (xc3-recomp does the same:
        // nvn_api_obj.c, "the back end samples that texture through a STENCIL view of the same image"). A float-declared
        // sampler over the STENCIL plane is not a mistake: Maxwell puts the integer in the float register unchanged, and
        // XC3's deferred-lighting class mask reads it back with floatBitsToInt(x) & 24. Only a texture in DEPTH mode read
        // by a float sampler takes the depth plane (HANDOVER sections 18-19).
        static const bool honour_mode = [] {
            if (nxrt::config_has("nvn", "ds_stencil_bits")) return nxrt::config_get_bool("nvn", "ds_stencil_bits", true);
            // Unset: the console's semantics on anything that tolerates the S8_UINT view, and the depth plane on NVIDIA.
            // There, a float-declared sampler over the stencil plane loses the device (measured 2026-11-18, issue #4:
            // ds_stencil_bits = 0 turned a device loss at 14 s into a normal main menu). AMD keeps the stencil plane,
            // which is what the deferred-lighting class mask reads.
            const uint32_t vendor = device().properties().vendorID;
            if (vendor == 0x10DE) {
                NXLOG_W(kTag, "ds_stencil_bits defaults to 0 on this NVIDIA device: the stencil view a float sampler needs "
                              "is undefined behaviour here and took the device down (the class mask then reads the depth plane)");
                return false;
            }
            return true;
        }();
        const bool int_shader = req.component == 2 || req.component == 3;   // sint or uint
        const bool float_shader = req.component == 1;
        if (honour_mode && !req.depth_aspect && !req.depth_compare) {
            asp = VK_IMAGE_ASPECT_STENCIL_BIT;
            stencil_bits = float_shader;
        } else {
            asp = int_shader ? VK_IMAGE_ASPECT_STENCIL_BIT
                : float_shader ? VK_IMAGE_ASPECT_DEPTH_BIT
                : (req.depth_aspect ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT);
        }
    }
    if (stencil_bits) {
        // The stencil plane has no float format in Vulkan; S8_UINT is the one view every driver accepts, and the shader
        // gets the raw byte, which is exactly the integer the game asks for. Bypasses the numeric-type check on purpose.
        return view_for(*g, req.type, bl, nl, bly, nly, VK_FORMAT_S8_UINT, VK_IMAGE_ASPECT_STENCIL_BIT, req.swizzle);
    }
    const int component = asp == VK_IMAGE_ASPECT_STENCIL_BIT ? 3 :
                          vk_format_is_integer(fmt) ? (vk_format_is_signed_int(fmt) ? 2 : 3) : 1;
    if (req.component && req.component != component) {
        // [nvn] int_tex_as_float: the same bargain the stencil plane gets above. The translated shaders declare every sampled
        // value as float, and the game samples 8/16-bit integer targets (masks) through them; Maxwell puts the bits in the
        // register unchanged. Binding the integer view to that sampler is undefined by the Vulkan spec but is what the console
        // does - off by default because NVIDIA took the device down once on the depth-stencil version of this (issue #4).
        static const bool int_as_float = nxrt::config_get_bool("nvn", "int_tex_as_float", false);
        if (int_as_float && req.component == 1 && asp == VK_IMAGE_ASPECT_COLOR_BIT && can_bind_integer_view(fmt)) {
            static std::set<uint32_t> told;
            if (told.insert(t->id).second)
                NXLOG_W(kTag, "texture %u: integer format %d sampled by a float shader, binding the integer view ([nvn] int_tex_as_float)",
                        t->id, static_cast<int>(fmt));
        } else {
        char why[200];
        snprintf(why, sizeof why, "sampled numeric type does not match the shader (shader %d, image gives %d; aspect 0x%x of 0x%x, format %d of %d)",
                 static_cast<int>(req.component), component, static_cast<unsigned>(asp), static_cast<unsigned>(g->aspect),
                 static_cast<int>(fmt), static_cast<int>(g->format));
        return bad_view(*t, why);
        }
    }
    if (req.depth_compare && !(asp & VK_IMAGE_ASPECT_DEPTH_BIT)) return bad_view(*t, "depth comparison needs a depth aspect");
    // Check the actual alias format, rather than only the image's original format. view_for
    // can restrict inherited usages, but a descriptor must still have sampled-image usage.
    // Cache per image/device; this is also called for every pool descriptor refresh.
    static const bool lean = nxrt::config_get_bool("nvn", "lean_draws", true);   // the last format's answer without the map (a property of the format)
    if (!lean || g->last_sampled_fmt != fmt) {
        auto [feature, inserted] = g->sampled_formats.try_emplace(fmt, false);
        if (inserted) {
            VkFormatProperties fp = {};
            vkGetPhysicalDeviceFormatProperties(device().physical(), fmt, &fp);
            feature->second = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
        }
        g->last_sampled_fmt = fmt;
        g->last_sampled_ok = feature->second;
    }
    if (!g->last_sampled_ok) return bad_view(*t, "view format does not support sampling");
    const VkImageView v = view_for(*g, req.type, bl, nl, bly, nly, fmt, asp, req.swizzle);
    if (v) {
        g->last_req = req;
        g->last_req_view = v;
        g->last_req_valid = true;
    }
    return v;
}

VkImageView tex_attachment_view(Texture* t, uint32_t level, uint32_t layer, uint32_t layer_count, VkFormat view_format, bool keep_format) {
    TexGpu* g = tex_or_null(t);
    if (!g) return VK_NULL_HANDLE;
    if (level >= g->levels) return bad_view(*t, "attachment level out of range");
    const uint32_t total_layers = g->type == VK_IMAGE_TYPE_3D ? g->base.depth : g->layers;
    const uint32_t n = layer_count > 1 ? layer_count : 1;
    if (layer >= total_layers || layer + n > total_layers) return bad_view(*t, "attachment layers out of range");
    const VkFormat fmt = attachment_format_of(*g, promoted_view_format(*g, view_format), keep_format);
    if (!format_view_ok(*g, fmt)) return bad_view(*t, "attachment format is not compatible with the image");
    const VkImageViewType type = n > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    return view_for(*g, type, level, 1, layer, n, fmt, g->aspect, kIdentity);
}

VkFormat tex_attachment_format(Texture* t, VkFormat view_format, bool keep_format) {
    TexGpu* g = tex_or_null(t);
    return g ? attachment_format_of(*g, promoted_view_format(*g, view_format), keep_format) : VK_FORMAT_UNDEFINED;
}

bool tex_has_storage(Texture* t) {
    TexGpu* g = tex_or_null(t);
    return g && (g->usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
}

bool tex_has_feedback_loop(Texture* t) {
    TexGpu* g = tex_or_null(t);
    return g && (g->usage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) != 0;
}

VkFormat tex_storage_format(Texture* t, VkFormat requested) {
    TexGpu* g = tex_or_null(t);
    const VkFormat f = requested != VK_FORMAT_UNDEFINED ? requested : g ? g->format : VK_FORMAT_UNDEFINED;
    if (!g || !g->mutable_fmt || !is_srgb(f) || srgb_partner(f) == VK_FORMAT_UNDEFINED) return requested;
    return srgb_partner(f);
}

VkImageLayout tex_sampled_layout(Texture* t) {
    return (t && t->fmt && t->fmt->aspect != kAspectColor) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

VkImageView tex_present_view(Texture* t) {
    TexGpu* g = tex_or_null(t);
    if (!g) return VK_NULL_HANDLE;
    // The UNORM alias of an sRGB image; the plain view when the image cannot be viewed as UNORM.
    const VkFormat fmt = (g->mutable_fmt && is_srgb(g->format)) ? srgb_partner(g->format) : g->format;
    return view_for(*g, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 0, 1, fmt, g->aspect, kIdentity);
}

// The HDR output path wants scene-linear values, but an 8-bit window texture holds display-referred bytes: the console blits
// them unchanged to a UNORM swapchain (an sRGB encode in the present would be a second gamma). Its sRGB view has the GPU decode
// them instead, so the output pass's linear -> PQ encode sees the right values. A float image is scene-linear already.
VkImageView tex_present_view_linear(Texture* t, bool* decoded) {
    if (decoded) *decoded = false;
    TexGpu* g = tex_or_null(t);
    if (!g) return VK_NULL_HANDLE;
    VkFormat fmt = g->format;
    if (!is_srgb(fmt)) {
        const VkFormat partner = g->mutable_fmt ? srgb_partner(fmt) : VK_FORMAT_UNDEFINED;   // only 8-bit and BCn formats have one
        if (partner != VK_FORMAT_UNDEFINED) {
            fmt = partner;
            if (decoded) *decoded = true;
        }
    } else if (decoded) {
        *decoded = true;
    }
    return view_for(*g, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 0, 1, fmt, g->aspect, kIdentity);
}

VkImageView dummy_view(VkImageViewType type, bool depth_compare) { return dummy_view(type, depth_compare, 1); }

VkImageView dummy_view(VkImageViewType type, bool depth_compare, int component) {
    const int idx = dummy_index(type);
    Dummy& d = (depth_compare ? g_sh.depth : component == 2 ? g_sh.sint : component == 3 ? g_sh.uint : g_sh.color)[idx];
    if (!d.tried) make_dummy(d, kDummyTypes[idx], depth_compare, component);
    return d.view;
}

VkImageView dummy_storage_view(VkImageViewType type, VkFormat format) {
    if (format == VK_FORMAT_UNDEFINED) format = VK_FORMAT_R8G8B8A8_UNORM;
    if (type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    const std::pair<int, int> key = {static_cast<int>(type), static_cast<int>(format)};
    auto& d = g_sh.storage[key];
    if (d.tried) return d.view;
    d.tried = true;
    gfx::ImageDesc id;
    id.format = format;
    id.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    id.create_view = false;
    id.name = "nvn dummy storage";
    if (type == VK_IMAGE_VIEW_TYPE_1D || type == VK_IMAGE_VIEW_TYPE_1D_ARRAY) id.type = VK_IMAGE_TYPE_1D;
    if (type == VK_IMAGE_VIEW_TYPE_3D) id.type = VK_IMAGE_TYPE_3D;
    if (type == VK_IMAGE_VIEW_TYPE_2D_ARRAY || type == VK_IMAGE_VIEW_TYPE_1D_ARRAY) id.array_layers = 6;
    std::string why;
    if (device().create_image(id, &d.img, &why) != VK_SUCCESS) {
        NXLOG_W(kTag, "dummy storage image failed: %s", why.c_str());
        return d.view;
    }
    const VkImage img = d.img.image;
    const uint32_t layers = id.array_layers;
    const bool ok = device().submit_once([&](VkCommandBuffer cmd) {
        image_barrier(cmd, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers);
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
        VkClearColorValue c = {};
        vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &range);
        image_barrier(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers);
    });
    if (!ok) {
        device().destroy_image(d.img);
        return d.view;
    }
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = type;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    if (vkCreateImageView(vkdev(), &vi, nullptr, &d.view) != VK_SUCCESS) {
        d.view = VK_NULL_HANDLE;
        device().destroy_image(d.img);
    } else {
        vk_gauge_image_views().add(1);
    }
    return d.view;
}

VkSampler dummy_sampler() {
    if (g_sh.dummy_sampler == VK_NULL_HANDLE) {
        VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        ci.magFilter = VK_FILTER_NEAREST;
        ci.minFilter = VK_FILTER_NEAREST;
        ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        ci.addressModeU = ci.addressModeV = ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        if (vkCreateSampler(vkdev(), &ci, nullptr, &g_sh.dummy_sampler) != VK_SUCCESS) g_sh.dummy_sampler = VK_NULL_HANDLE;
        else vk_gauge_samplers().add(1);
    }
    return g_sh.dummy_sampler;
}

// The sampler as the display settings want it (nxrt/gfx_tuning.h): more anisotropy on filtering samplers, a LOD bias on every sampler
// that samples colour. Nearest-filtered samplers, shadow comparison samplers and clamped single-level samplers are left as the game set them.
SamplerInfo tuned_sampler(const SamplerInfo& in) {
    SamplerInfo s = in;
    const int aniso = gfx::tuning().anisotropy.load(std::memory_order_relaxed);
    const float bias = gfx::tuning().lod_bias.load(std::memory_order_relaxed);
    const float up_bias = gfx::tuning().upscale_lod_bias.load(std::memory_order_relaxed);
    if (s.compare_mode == NVN_COMPARE_MODE_COMPARE_R_TO_TEXTURE) return s;
    const bool mips = min_filter_uses_mips(s.min_filter);
    const bool linear_mip = mips && vk_min_filter(s.min_filter) == VK_FILTER_LINEAR && vk_mag_filter(s.mag_filter) == VK_FILTER_LINEAR;
    // Check the game's original anisotropy before our override: reflection cubemaps and blur chains do not ask
    // for anisotropy, so restricting auto upscaler mip bias to game-aniso material samplers avoids corrupting them (#79).
    const bool game_aniso = (in.max_anisotropy > 1.0f);
    if (aniso > 1 && linear_mip)
        s.max_anisotropy = std::max(s.max_anisotropy, static_cast<float>(aniso));
    // In place of the game's own bias, not on top: XC3's materials carry -2, which is this formula at the console's 2x upscale.
    if (up_bias != 0.0f && game_aniso && linear_mip) s.lod_bias = up_bias;
    if (bias != 0.0f && mips) s.lod_bias += bias;
    return s;
}

// sampler_for's last few answers, for the game's sampler and the tuning tuned_sampler applies (render thread, as the map): a draw's
// samplers repeat from draw to draw (rt agent, notes/rt.md). Emptied with the map (tex_shutdown).
struct SamplerLast { SamplerInfo in; int aniso = 0; float bias = 0.0f; float up_bias = 0.0f; VkSampler out = VK_NULL_HANDLE; };
static SamplerLast g_sampler_last[4];
static unsigned g_sampler_last_next = 0;

VkSampler sampler_for(const SamplerInfo& game_sampler) {
    SamplerLast* last = g_sampler_last;
    unsigned& last_next = g_sampler_last_next;
    const int aniso = gfx::tuning().anisotropy.load(std::memory_order_relaxed);
    const float bias = gfx::tuning().lod_bias.load(std::memory_order_relaxed);
    const float up_bias = gfx::tuning().upscale_lod_bias.load(std::memory_order_relaxed);
    for (int i = 0; i < 4; ++i) {
        const SamplerLast& l = last[i];
        if (l.out && l.aniso == aniso && l.bias == bias && l.up_bias == up_bias && l.in == game_sampler) {
            if (rt_check_on()) {   // [nvn] rt_check: the map gives the same sampler
                const SamplerInfo s = tuned_sampler(game_sampler);
                VkSampler m = VK_NULL_HANDLE;
                for (const auto& e : g_sh.samplers[sampler_hash(s)]) if (e.first == s) m = e.second;
                if (m != l.out) NXLOG_W("nvn.rtcheck", "mismatch: sampler_for last sampler");
            }
            return l.out;
        }
    }
    const SamplerInfo s = tuned_sampler(game_sampler);
    auto& bucket = g_sh.samplers[sampler_hash(s)];
    for (const auto& e : bucket)
        if (e.first == s) {
            last[last_next++ % 4] = {game_sampler, aniso, bias, up_bias, e.second};
            return e.second;
        }
    const VkSampler v = create_sampler(s);
    if (v == VK_NULL_HANDLE) return dummy_sampler();
    bucket.emplace_back(s, v);
    last[last_next++ % 4] = {game_sampler, aniso, bias, up_bias, v};
    return v;
}

// A texture the game finalized gives its image reference back. Texture objects over the same storage share one image; the image stays for
// them, and the last owner's release also lets go of every borrower (a finalized texture whose pool entry stays registered and is drawn
// through the live image), or the image outlives its owners as long as that stale entry does (sets of 8192x8192 shadow maps piling up
// until video memory runs out). Ported from oakosb/xc3-ns2-recomp d7f069e (from metrist38/fefw-recomp 83538ad, GPL-3.0-or-later).
void tex_release(Texture* t) {
    t->released = true;
    TexGpu* img = t->gpu;
    if (!img) return;
    t->gpu = nullptr;
    pool_texture_remade(t);
    // bookkeeping first: destroy_texture_gpu runs tex_destroy at once when the back end is down, and img is gone after that
    const bool last_owner = --img->owners <= 0;
    std::vector<Ref<Texture>> borrowers;
    if (last_owner) borrowers.swap(img->borrowers);
    destroy_texture_gpu(img);   // t's reference
    for (const Ref<Texture>& borrower : borrowers) {
        borrower->gpu = nullptr;
        pool_texture_remade(borrower.get());
        destroy_texture_gpu(img);   // the borrower's reference
    }
}

void tex_destroy(TexGpu* g) {
    if (!g) return;
    if (--g->refs > 0) return;   // another texture object over the same storage still uses the image
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        if (!g_live_set.erase(g)) return;   // already destroyed by tex_shutdown
    }
    g_gauge_textures_live.sub(1);
    for (const Ref<Texture>& borrower : g->borrowers) borrower->gpu = nullptr;   // still listed only at shutdown
    for (auto& kv : g->views) { vkDestroyImageView(vkdev(), kv.second, nullptr); vk_gauge_image_views().sub(1); }
    g->views.clear();
    if (g->img) g_live_images.fetch_sub(1);
    device().destroy_image(g->img);
    if (g->sparse) {
        for (VkDeviceMemory m : g->sparse->chunks) vkFreeMemory(vkdev(), m, nullptr);
        delete g->sparse;
    }
    delete g;
}

TexStats tex_stats() {
    TexStats s;
    s.images = g_live_images.load();
    s.uploads = counters().texture_uploads.load();
    s.upload_bytes = counters().texture_upload_bytes.load();
    s.transcodes = counters().bc7_transcodes.load();
    s.failed = counters().textures_failed.load();
    return s;
}

// Frees every cached object this module made (samplers, dummy views and images). Render thread, device idle, no texture alive:
// called by the tests before shutdown_for_test (the back end's teardown does not call it yet).
void tex_shutdown() {
    texup::shutdown();                // the cache upgrade threads stop (their work is dropped, never half written)
    texprep::release_staging();       // upload buffers of finished background results belong to the device that is going away
    std::vector<TexGpu*> left;
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        left.assign(g_live_set.begin(), g_live_set.end());
    }
    // Textures that are still alive (the game never finalized them, or a test left them behind) keep their place in the registry. They
    // must not keep a pointer to the image object that is about to be freed: texture_registry_find_alias would hand it to the next texture
    // made over the same memory, and that texture would use freed memory (a barrier on VK_NULL_HANDLE, or a crash).
    texture_registry_detach_gpu();
    for (TexGpu* g : left) { g->refs = 1; tex_destroy(g); }
    for (auto& kv : g_sh.samplers)
        for (auto& e : kv.second) { vkDestroySampler(vkdev(), e.second, nullptr); vk_gauge_samplers().sub(1); }
    g_sh.samplers.clear();
    for (SamplerLast& l : g_sampler_last) l = SamplerLast();
    if (g_sh.dummy_sampler != VK_NULL_HANDLE) { vkDestroySampler(vkdev(), g_sh.dummy_sampler, nullptr); vk_gauge_samplers().sub(1); }
    for (auto& kv : g_sh.storage) {
        if (kv.second.view != VK_NULL_HANDLE) { vkDestroyImageView(vkdev(), kv.second.view, nullptr); vk_gauge_image_views().sub(1); }
        device().destroy_image(kv.second.img);
    }
    for (Dummy* set : {g_sh.color, g_sh.depth, g_sh.sint, g_sh.uint}) {
        for (int i = 0; i < 6; ++i) {
            if (set[i].view != VK_NULL_HANDLE) { vkDestroyImageView(vkdev(), set[i].view, nullptr); vk_gauge_image_views().sub(1); }
            device().destroy_image(set[i].img);
        }
    }
    g_sh = Shared();
}

namespace {
float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v;
    if (e == 0) v = std::ldexp(static_cast<float>(m), -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = std::ldexp(static_cast<float>(m + 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}
float small_float(uint32_t bits, int mant_bits) {   // unsigned 11 / 10 bit float (5 bit exponent)
    const uint32_t e = bits >> mant_bits, m = bits & ((1u << mant_bits) - 1);
    if (e == 0) return std::ldexp(static_cast<float>(m), -14 - mant_bits);
    if (e == 31) return m ? NAN : INFINITY;
    return std::ldexp(1.0f + static_cast<float>(m) / static_cast<float>(1u << mant_bits), static_cast<int>(e) - 15);
}
uint8_t to8(float v, bool hdr) {
    if (!(v == v)) return 255;
    if (hdr) v = v / (1.0f + v);          // display of a high dynamic range value
    return static_cast<uint8_t>(std::min(1.0f, std::max(0.0f, v)) * 255.0f + 0.5f);
}
}  // namespace

// The decode of a dump: texel bytes of a level to RGBA8 (saved as a PNG when path is not empty) plus per-channel statistics.
static bool convert_png_impl(const uint8_t* src, VkFormat f, VkExtent3D e, uint32_t bpp, VkImageAspectFlags aspect, const std::string& path, std::string* stats) {
    std::vector<uint8_t> rgba(static_cast<size_t>(e.width) * e.height * 4, 255);
    double sum[4] = {0, 0, 0, 0};
    float mn[4] = {1e30f, 1e30f, 1e30f, 1e30f}, mx[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
    uint64_t nonzero = 0;
    for (uint32_t i = 0; i < e.width * e.height; ++i) {
        const uint8_t* p = src + static_cast<size_t>(i) * bpp;
        float c[4] = {0, 0, 0, 1};
        bool hdr = false;
        auto u32 = [&](int k) { uint32_t v; std::memcpy(&v, p + 4 * k, 4); return v; };
        auto f32 = [&](int k) { float v; std::memcpy(&v, p + 4 * k, 4); return v; };
        auto u16 = [&](int k) { uint16_t v; std::memcpy(&v, p + 2 * k, 2); return v; };
        switch (f) {
            case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: for (int k = 0; k < 4; ++k) c[k] = p[k] / 255.0f; break;
            case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: c[0] = p[2] / 255.0f; c[1] = p[1] / 255.0f; c[2] = p[0] / 255.0f; c[3] = p[3] / 255.0f; break;
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32: { const uint32_t v = u32(0); c[0] = (v & 1023) / 1023.0f; c[1] = ((v >> 10) & 1023) / 1023.0f; c[2] = ((v >> 20) & 1023) / 1023.0f; c[3] = (v >> 30) / 3.0f; break; }
            case VK_FORMAT_R8G8_UNORM: c[0] = p[0] / 255.0f; c[1] = p[1] / 255.0f; c[2] = 0; break;
            case VK_FORMAT_R8_UNORM: c[0] = c[1] = c[2] = p[0] / 255.0f; break;
            case VK_FORMAT_R16_UNORM: c[0] = c[1] = c[2] = u16(0) / 65535.0f; break;
            case VK_FORMAT_R16_SFLOAT: c[0] = c[1] = c[2] = half_to_float(u16(0)); hdr = true; break;
            case VK_FORMAT_R16G16_SFLOAT: c[0] = half_to_float(u16(0)); c[1] = half_to_float(u16(1)); c[2] = 0; hdr = true; break;
            case VK_FORMAT_R16G16B16A16_SFLOAT: for (int k = 0; k < 4; ++k) c[k] = half_to_float(u16(k)); hdr = true; break;
            case VK_FORMAT_R16G16B16A16_UNORM: for (int k = 0; k < 4; ++k) c[k] = u16(k) / 65535.0f; break;
            case VK_FORMAT_R32_SFLOAT: c[0] = c[1] = c[2] = f32(0); hdr = true; break;
            case VK_FORMAT_R32G32_SFLOAT: c[0] = f32(0); c[1] = f32(1); c[2] = 0; hdr = true; break;
            case VK_FORMAT_R32G32B32A32_SFLOAT: for (int k = 0; k < 4; ++k) c[k] = f32(k); hdr = true; break;
            case VK_FORMAT_B10G11R11_UFLOAT_PACK32: { const uint32_t v = u32(0); c[0] = small_float(v & 2047, 6); c[1] = small_float((v >> 11) & 2047, 6); c[2] = small_float(v >> 22, 5); hdr = true; break; }
            case VK_FORMAT_R32_UINT: { const uint32_t v = u32(0); c[0] = (v & 255) / 255.0f; c[1] = ((v >> 8) & 255) / 255.0f; c[2] = ((v >> 16) & 255) / 255.0f; c[3] = (v >> 24) / 255.0f; break; }
            case VK_FORMAT_R32G32_UINT: { const uint32_t v = u32(0), w2 = u32(1); c[0] = (v & 255) / 255.0f; c[1] = ((v >> 8) & 255) / 255.0f; c[2] = (w2 & 255) / 255.0f; c[3] = ((w2 >> 8) & 255) / 255.0f; break; }
            case VK_FORMAT_R32G32B32A32_UINT: for (int k = 0; k < 4; ++k) c[k] = (u32(k) & 255) / 255.0f; break;
            case VK_FORMAT_D16_UNORM: c[0] = c[1] = c[2] = u16(0) / 65535.0f; break;
            case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: c[0] = c[1] = c[2] = f32(0); break;
            case VK_FORMAT_D24_UNORM_S8_UINT: c[0] = c[1] = c[2] = (u32(0) & 0xffffff) / 16777215.0f; break;
            default: break;
        }
        bool any = false;
        for (int k = 0; k < 4; ++k) {
            if (c[k] == c[k]) {
                sum[k] += c[k];
                mn[k] = std::min(mn[k], c[k]);
                mx[k] = std::max(mx[k], c[k]);
            }
            if (c[k] != 0.0f) any = true;
            rgba[static_cast<size_t>(i) * 4 + k] = (k == 3 && (aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) ? 255 : to8(c[k], hdr);
        }
        if (any) ++nonzero;
    }
    if (stats) {
        char b[400];
        const double n = static_cast<double>(e.width) * e.height;
        std::snprintf(b, sizeof b, "min %g %g %g %g max %g %g %g %g mean %g %g %g %g nonzero %.1f%%", mn[0], mn[1], mn[2], mn[3], mx[0], mx[1], mx[2], mx[3],
                      sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, 100.0 * static_cast<double>(nonzero) / n);
        *stats = b;
    }
    return path.empty() || gfx::save_png_rgba(path, rgba.data(), e.width, e.height);
}

// ---- mid-frame snapshots (debug): a copy of a texture recorded into the frame being replayed, written out after the frame
static uint32_t dump_bpp(VkFormat f, VkImageAspectFlags* aspect) {
    *aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_R16G16_SFLOAT:
            return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32_UINT: return 8;
        case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: return 16;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: return 2;
        case VK_FORMAT_R8_UNORM: return 1;
        case VK_FORMAT_D16_UNORM: *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return 2;
        // DEPTH24_STENCIL8 / DEPTH32F_STENCIL8: copy both aspects, so a dump's fourth byte is the stencil the game's passes are
        // gated on (the light bitmask t50 is built with "stencil EQUAL 64" - HANDOVER 42.9). Depth-only copies left that byte
        // as filler (0x3F) and made "is the mark set here?" unanswerable.
        case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT: *aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; return 4;
        case VK_FORMAT_D32_SFLOAT: *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return 4;
        default: return 0;
    }
}

namespace {
struct Snapshot {
    gfx::Buffer buf;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent3D e = {0, 0, 1};
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t bpp = 0;
    bool raw = false;                  // a block-compressed image copied as it is (the buffer is written to a file as it is)
};
std::vector<Snapshot> g_snaps;
}  // namespace

int snapshot_record(Texture* t, Frame& fr) {
    TexGpu* g = t ? t->gpu : nullptr;
    if (!g || g->failed || g->layout == VK_IMAGE_LAYOUT_UNDEFINED) return -1;
    Snapshot s;
    s.format = g->format;
    s.bpp = dump_bpp(g->format, &s.aspect);
    if (!s.bpp) return -1;
    const VkExtent3D full = level_extent(g->base, 0);
    const bool is3d = g->type == VK_IMAGE_TYPE_3D;
    const uint32_t slices = is3d ? full.depth : std::max<uint32_t>(1, g->layers);   // a 3D texture's slices or an array's layers, stacked into one tall image
    s.e = {full.width, full.height * slices, 1};
    const uint64_t size = static_cast<uint64_t>(s.e.width) * s.e.height * s.bpp;
    if (device().create_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &s.buf, "nvn snapshot") != VK_SUCCESS) return -1;
    const VkImageLayout prev = g->layout;
    move_layout(fr, *g, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy r = {};
    r.imageSubresource = {s.aspect, 0, 0, is3d ? 1u : slices};
    r.imageExtent = {full.width, full.height, is3d ? slices : 1u};
    vkCmdCopyImageToBuffer(fr.cb, g->img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.buf.buffer, 1, &r);
    move_layout(fr, *g, prev);
    g_snaps.push_back(std::move(s));
    g_gauge_texture_snapshots.add(1);
    return static_cast<int>(g_snaps.size()) - 1;
}

// A block-compressed image: every level and layer, copied as blocks (for comparing what the GPU holds with trace_dump_prepared's data).
int snapshot_record_raw(Texture* t, Frame& fr) {
    TexGpu* g = t ? t->gpu : nullptr;
    if (!g || g->failed || g->layout == VK_IMAGE_LAYOUT_UNDEFINED || g->depth) return -1;
    uint32_t bytes = 0;
    if (g->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && g->format <= VK_FORMAT_BC7_SRGB_BLOCK)
        bytes = (g->format <= VK_FORMAT_BC1_RGBA_SRGB_BLOCK || g->format == VK_FORMAT_BC4_UNORM_BLOCK || g->format == VK_FORMAT_BC4_SNORM_BLOCK) ? 8 : 16;
    if (!bytes) return -1;
    // every level, tight, level after level with all layers: the layout prepare_texture produces for block formats
    std::vector<VkBufferImageCopy> regions;
    uint64_t size = 0;
    for (uint32_t l = 0; l < g->levels; ++l) {
        const VkExtent3D e = level_extent(g->base, l);
        VkBufferImageCopy r = {};
        r.bufferOffset = size;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, g->layers};
        r.imageExtent = {e.width, e.height, 1};
        regions.push_back(r);
        size += static_cast<uint64_t>((e.width + 3) / 4) * ((e.height + 3) / 4) * bytes * g->layers;
    }
    Snapshot s;
    s.raw = true;
    s.format = g->format;
    s.e = {static_cast<uint32_t>(size), 1, 1};
    if (device().create_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &s.buf, "nvn raw snapshot") != VK_SUCCESS) return -1;
    const VkImageLayout prev = g->layout;
    move_layout(fr, *g, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(fr.cb, g->img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.buf.buffer, static_cast<uint32_t>(regions.size()), regions.data());
    move_layout(fr, *g, prev);
    g_snaps.push_back(std::move(s));
    g_gauge_texture_snapshots.add(1);
    return static_cast<int>(g_snaps.size()) - 1;
}

void trace_dump_prepared(Texture* t, const std::string& dir) {
    static std::unordered_set<uint32_t> done;
    if (!t || !done.insert(t->id).second) return;
    TexCaps caps;
    caps.bc = device().features().bc;
    caps.astc = device().features().astc_ldr;
    caps.bc7_transcode = true;
    PreparedTexture prep;
    const bool ok = prepare_texture(*t, caps, prep);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string base = dir + "/t" + std::to_string(t->id);
    if (FILE* f = std::fopen((base + ".txt").c_str(), "w")) {
        std::fprintf(f, "ok %d format %d levels %u layers %u block %ux%u bytes %u transcoded %d error %s\n", ok ? 1 : 0, static_cast<int>(prep.format), prep.levels, prep.layers,
                     prep.block_w, prep.block_h, prep.block_bytes, prep.transcoded ? 1 : 0, prep.error.c_str());
        for (const PreparedLevel& l : prep.level)
            std::fprintf(f, "level %u %u %u offset %llu size %llu row_blocks %u\n", l.width, l.height, l.depth, static_cast<unsigned long long>(l.offset),
                         static_cast<unsigned long long>(l.size), l.row_blocks);
        // What the image has been through (see TexGpu::h_*): uploads with zero bytes, a clear instead of an upload, GPU writes, and how
        // many layers the last copy named.
        const TexGpu* g = t->gpu;
        if (g)
            std::fprintf(f, "hist uploads %u zero_fills %u fail_clears %u gpu_writes %u ensure %u skip_uploaded %u skip_gpu %u overflow %u | last upload bytes %llu nonzero %llu layers %u regions %u | "
                            "image format %d levels %u layers %u uploaded %d gpu_written %d dirty %d layout %d refs %d\n",
                         g->h_uploads, g->h_zero_fills, g->h_fail_clears, g->h_gpu_writes, g->h_ensure, g->h_skip_uploaded, g->h_skip_gpu, g->h_overflow,
                         static_cast<unsigned long long>(g->h_last_bytes),
                         static_cast<unsigned long long>(g->h_last_nonzero), g->h_last_layers, g->h_last_regions, static_cast<int>(g->format), g->levels, g->layers,
                         g->uploaded ? 1 : 0, g->gpu_written ? 1 : 0, t->cpu_dirty.load() ? 1 : 0, static_cast<int>(g->layout), g->refs);
        std::fclose(f);
    }
    if (const TexGpu* g = t->gpu)
        NXLOG_I(kTag, "texdump t%u: uploads %u (last %llu bytes, %llu nonzero, %u layers, %u regions) zero_fills %u fail_clears %u gpu_writes %u ensure %u skip_uploaded %u skip_gpu %u overflow %u | image %d L%u x%u uploaded %d gpu_written %d dirty %d refs %d",
                t->id, g->h_uploads, static_cast<unsigned long long>(g->h_last_bytes), static_cast<unsigned long long>(g->h_last_nonzero), g->h_last_layers,
                g->h_last_regions, g->h_zero_fills, g->h_fail_clears, g->h_gpu_writes, g->h_ensure, g->h_skip_uploaded, g->h_skip_gpu, g->h_overflow,
                static_cast<int>(g->format), g->levels, g->layers, g->uploaded ? 1 : 0, g->gpu_written ? 1 : 0, t->cpu_dirty.load() ? 1 : 0, g->refs);
    if (ok)
        if (FILE* f = std::fopen((base + ".bin").c_str(), "wb")) {
            std::fwrite(prep.data.data(), 1, prep.data.size(), f);
            std::fclose(f);
        }
    // XC3: the guest storage as the game wrote it (block-linear or pitch-linear), for comparing a
    // prepared level with what the untiling rules make of it.
    if (t->mem && t->storage_size) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(t->storage_size, 1u << 20));
        if (FILE* f = std::fopen((base + ".raw").c_str(), "wb")) {
            std::fwrite(t->mem, 1, n, f);
            std::fclose(f);
        }
    }
}

bool snapshot_write(int index, const std::string& path, std::string* stats) {
    if (index < 0 || index >= static_cast<int>(g_snaps.size())) return false;
    Snapshot& s = g_snaps[static_cast<size_t>(index)];
    if (!s.buf) return false;
    device().invalidate_buffer(s.buf);
    if (s.raw) {
        bool wrote = false;
        if (FILE* f = std::fopen(path.c_str(), "wb")) {
            wrote = std::fwrite(s.buf.mapped, 1, static_cast<size_t>(s.e.width), f) == s.e.width;   // e.width holds the byte count of a raw copy
            std::fclose(f);
        }
        if (stats) *stats = "raw " + std::to_string(s.e.width) + " bytes";
        device().destroy_buffer(s.buf);
        s.buf = gfx::Buffer();
        return wrote;
    }
    const bool ok = convert_png_impl(static_cast<const uint8_t*>(s.buf.mapped), s.format, s.e, s.bpp, s.aspect, path, stats);
    const bool hdr = s.format == VK_FORMAT_R16G16B16A16_SFLOAT || s.format == VK_FORMAT_R16_SFLOAT || s.format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                     s.format == VK_FORMAT_R32_SFLOAT || s.format == VK_FORMAT_R16G16_SFLOAT;
    // integer targets too (the light-probe list t50 is RG32UI; a PNG keeps 8 of the 32 bits per channel)
    const bool integer = s.format == VK_FORMAT_R32G32_UINT || s.format == VK_FORMAT_R32_UINT || s.format == VK_FORMAT_R32G32B32A32_UINT;
    if ((s.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || s.format == VK_FORMAT_R16G16B16A16_UNORM || hdr || integer) {   // depth, 16-bit colour, float: the texel bytes too (<path>.bin), an 8-bit PNG loses the precision
        if (FILE* f = std::fopen((path + ".bin").c_str(), "wb")) {
            std::fwrite(s.buf.mapped, 1, static_cast<size_t>(s.e.width) * s.e.height * s.bpp, f);
            std::fclose(f);
        }
    }
    device().destroy_buffer(s.buf);
    s.buf = gfx::Buffer();
    return ok;
}

bool dump_texture(Texture* t, const std::string& path, std::string* stats) {
    TexGpu* g = t ? t->gpu : nullptr;
    if (!g || g->failed || g->layout == VK_IMAGE_LAYOUT_UNDEFINED) return false;
    const VkFormat f = g->format;
    uint32_t bpp = 0;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            bpp = 4; break;
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32_UINT: bpp = 8; break;
        case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: bpp = 16; break;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: bpp = 2; break;
        case VK_FORMAT_R8_UNORM: bpp = 1; break;
        case VK_FORMAT_D16_UNORM: bpp = 2; aspect = VK_IMAGE_ASPECT_DEPTH_BIT; break;
        case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: bpp = 4; aspect = VK_IMAGE_ASPECT_DEPTH_BIT; break;
        case VK_FORMAT_D24_UNORM_S8_UINT: bpp = 4; aspect = VK_IMAGE_ASPECT_DEPTH_BIT; break;
        default: return false;
    }
    const VkExtent3D e = level_extent(g->base, 0);
    const uint64_t size = static_cast<uint64_t>(e.width) * e.height * bpp;
    finish();
    gfx::Buffer rb;
    run_frame_sync([&](Frame& fr) {
        if (device().create_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &rb, "nvn texture dump") != VK_SUCCESS) return;
        const VkImageLayout prev = g->layout;
        move_layout(fr, *g, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy r = {};
        r.imageSubresource = {aspect, 0, 0, 1};
        r.imageExtent = {e.width, e.height, 1};
        vkCmdCopyImageToBuffer(fr.cb, g->img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 1, &r);
        move_layout(fr, *g, prev);
    });
    if (!rb) return false;
    device().invalidate_buffer(rb);
    const bool ok = convert_png_impl(static_cast<const uint8_t*>(rb.mapped), f, e, bpp, aspect, path, stats);
    device().destroy_buffer(rb);
    return ok;
}

void mark_texture_cpu_dirty(Texture* t) {
    if (!t) return;
    texprep::on_flushed(t);        // before the flag: a reader that sees the flag also sees the new generation
    t->cpu_dirty.store(true);
}

void texture_bound(Texture* t) { texprep::on_bound(t); }
void texture_registered(Texture* t) { texprep::on_registered(t); }

// Copies every level of a render target back into the game's storage (block-linear, tiled with tegra::tile). Only when the GPU
// image holds the newest data: it exists, it was written by the GPU (or uploaded) and the CPU did not write since. Pitch-linear,
// transcoded, depth and format-fallback textures are not read back.
bool download_texture(Texture* t) {
    if (!t || !active() || !t->mem || !t->fmt || !t->block_linear) return false;
    TexGpu* g = t->gpu;
    if (!g || g->failed || g->depth || g->transcoded || g->sparse || g->format != t->fmt->vk) return false;
    if (g->scale != 1.0f) {
        static int logged = 0;
        if (logged++ < 10) NXLOG_W(kTag, "texture %u: a scaled render target is not read back into game memory", t->id);
        return false;
    }
    if (t->cpu_dirty.load()) return false;
    if (!(g->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || g->layout == VK_IMAGE_LAYOUT_UNDEFINED) return false;
    const TexLayout L = compute_texture_layout(t->b);
    if (!L.valid || !L.block_linear) return false;
    const uint64_t size = L.layout.linear_size;

    finish();   // earlier submissions must be done before the copy reads the image
    gfx::Buffer rb;
    run_frame_sync([&](Frame& f) {
        if (device().create_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &rb, "nvn texture readback") != VK_SUCCESS)
            return;
        const VkImageLayout prev = g->layout;
        move_layout(f, *g, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        std::vector<VkBufferImageCopy> regions;
        for (uint32_t l = 0; l < L.levels; ++l) {
            const tegra::LevelLayout& lv = L.layout.levels[l];
            VkBufferImageCopy r = {};
            r.bufferOffset = lv.linear_offset;
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, g->layers};
            r.imageExtent = {lv.width, lv.height, lv.depth};
            regions.push_back(r);
        }
        vkCmdCopyImageToBuffer(f.cb, g->img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, static_cast<uint32_t>(regions.size()),
                               regions.data());
        move_layout(f, *g, prev);
    });
    if (!rb) return false;
    device().invalidate_buffer(rb);
    std::vector<uint8_t> lin(static_cast<size_t>(size));
    std::memcpy(lin.data(), rb.mapped, static_cast<size_t>(size));
    device().destroy_buffer(rb);
    tegra::tile(L.desc, L.layout, lin.data(), t->mem);
    return true;
}


// ---- BUFFER-target textures: texel buffer views -------------------------------------------------------------------------------
namespace {
struct BufViewKey {
    VkBuffer buffer;
    VkDeviceSize offset, range;
    VkFormat format;
    bool operator<(const BufViewKey& o) const {
        if (buffer != o.buffer) return buffer < o.buffer;
        if (offset != o.offset) return offset < o.offset;
        if (range != o.range) return range < o.range;
        return format < o.format;
    }
};
std::mutex g_bufview_mu;
std::map<BufViewKey, VkBufferView> g_bufviews;

bool buffer_format_ok(VkFormat f, bool storage) {
    static std::mutex mu;
    static std::map<VkFormat, VkFormatFeatureFlags> cache;
    std::lock_guard<std::mutex> lk(mu);
    auto it = cache.find(f);
    if (it == cache.end()) {
        VkFormatProperties p = {};
        vkGetPhysicalDeviceFormatProperties(device().physical(), f, &p);
        it = cache.emplace(f, p.bufferFeatures).first;
    }
    return (it->second & (storage ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)) != 0;
}
}  // namespace

VkBufferView make_buffer_view(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize range, VkFormat format) {
    std::lock_guard<std::mutex> lk(g_bufview_mu);
    const BufViewKey key{buffer, offset, range, format};
    if (auto it = g_bufviews.find(key); it != g_bufviews.end()) return it->second;
    VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
    ci.buffer = buffer;
    ci.format = format;
    ci.offset = offset;
    ci.range = range;
    VkBufferView v = VK_NULL_HANDLE;
    if (vkCreateBufferView(vkdev(), &ci, nullptr, &v) != VK_SUCCESS) v = VK_NULL_HANDLE;
    g_bufviews.emplace(key, v);   // a failure is remembered too (null), so it is not retried every draw
    return v;
}

void forget_buffer_views(VkBuffer buffer) {
    std::vector<VkBufferView> gone;
    {
        std::lock_guard<std::mutex> lk(g_bufview_mu);
        for (auto it = g_bufviews.lower_bound(BufViewKey{buffer, 0, 0, VK_FORMAT_UNDEFINED}); it != g_bufviews.end() && it->first.buffer == buffer;) {
            if (it->second) gone.push_back(it->second);
            it = g_bufviews.erase(it);
        }
    }
    if (!gone.empty())
        defer_destroy([gone]() { for (VkBufferView v : gone) vkDestroyBufferView(vkdev(), v, nullptr); });
}

VkBufferView tex_buffer_view(Texture* t, const TextureViewInfo* view, int component, VkFormat shader_format, bool storage,
                             uint64_t* gpu_address, uint64_t* bytes, VkFormat* format) {
    if (!t || !t->fmt || t->b.width <= 0) return VK_NULL_HANDLE;
    // A buffer fetch reads the texture's memory as a run of texels, whatever target the storage was built with (a texture view of BUFFER target,
    // or a 2D/3D texture the game left bound to a samplerBuffer slot): the run is the BUFFER texture's width, else the whole storage.
    const bool buffer_target = t->b.target == NVN_TEXTURE_TARGET_BUFFER;
    const FormatInfo* fi = t->fmt;
    if (view && view->has_format)
        if (const FormatInfo* vf = format_info(view->format)) fi = vf;
    VkFormat fmt = storage && shader_format != VK_FORMAT_UNDEFINED ? shader_format : fi->vk;
    if (fmt == VK_FORMAT_UNDEFINED) return VK_NULL_HANDLE;
    if (component != 0) {
        const VkFormat a = component == 1 ? float_alias(fmt) : component == 2 ? sint_alias(fmt) : uint_alias(fmt);
        if (a != VK_FORMAT_UNDEFINED) fmt = a;
        const int actual = vk_format_is_integer(fmt) ? (vk_format_is_signed_int(fmt) ? 2 : 3) : 1;
        if (actual != component) {
            bad_view(*t, "texel buffer numeric type does not match the shader");
            return VK_NULL_HANDLE;
        }
    }
    if (!buffer_format_ok(fmt, storage)) return VK_NULL_HANDLE;
    uint64_t addr = 0;
    if (t->vpool) addr = t->vpool->gpu_base + t->voffset;
    else if (t->mem) addr = reinterpret_cast<uint64_t>(t->mem);
    if (!addr) return VK_NULL_HANDLE;
    const VkPhysicalDeviceLimits& lim = device().properties().limits;
    if (!fi->bytes) return VK_NULL_HANDLE;
    uint64_t texels = static_cast<uint64_t>(t->b.width);
    if (!buffer_target) {
        texels = t->storage_size / fi->bytes;
        if (!texels) texels = static_cast<uint64_t>(t->b.width) * static_cast<uint64_t>(std::max(1, t->b.height)) * static_cast<uint64_t>(std::max(1, t->b.depth));
    }
    uint64_t n = std::min<uint64_t>(texels, lim.maxTexelBufferElements);
    const uint64_t size = n * fi->bytes;
    BufRef br = resolve_buffer(addr, size);
    if (!br.ok) return VK_NULL_HANDLE;
    const VkDeviceSize align = std::max<VkDeviceSize>(1, lim.minTexelBufferOffsetAlignment);
    if (br.offset % align) return VK_NULL_HANDLE;
    const VkDeviceSize range = std::min<VkDeviceSize>(size, br.avail) / fi->bytes * fi->bytes;
    if (!range) return VK_NULL_HANDLE;
    if (gpu_address) *gpu_address = addr;
    if (bytes) *bytes = range;
    if (format) *format = fmt;
    return make_buffer_view(br.buffer, br.offset, range, fmt);
}

VkBufferView dummy_buffer_view(VkFormat format, bool storage) {
    if (format == VK_FORMAT_UNDEFINED || !buffer_format_ok(format, storage)) format = VK_FORMAT_R32_SFLOAT;
    return make_buffer_view(dummy_buffer(), 0, 65536 - 32, format);   // the last 32 bytes are the unset-attribute defaults
}

void buffer_views_forget(VkBuffer buffer) {
    std::lock_guard<std::mutex> lk(g_bufview_mu);
    for (auto it = g_bufviews.lower_bound(BufViewKey{buffer, 0, 0, VK_FORMAT_UNDEFINED}); it != g_bufviews.end() && it->first.buffer == buffer;) {
        if (it->second) vkDestroyBufferView(vkdev(), it->second, nullptr);
        it = g_bufviews.erase(it);
    }
}

}  // namespace gpu
}  // namespace nxrt::nvn::be
