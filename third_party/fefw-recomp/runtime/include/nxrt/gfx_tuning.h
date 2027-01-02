// SPDX-License-Identifier: GPL-3.0-or-later
// Display tuning that the NVN back end reads on the render thread (S10): texture filtering overrides. Play mode writes them
// from the settings page; the sampler cache includes them in its key, so a change takes effect on the next draw without a restart.
#pragma once
#include <atomic>
#include <cstdint>

namespace nxrt::gfx {

// Process-wide snapshot of the physical GPU chosen by Device::create(), kept header-light (no Vulkan headers)
// so media/FFmpeg (nxrt) can read it without depending on nxrt_gfx (issues #63/#87).
struct RenderGpuInfo {
    int vulkan_index = -1;       // index in vkEnumeratePhysicalDevices (-1 before Device::create)
    uint32_t vendor_id = 0;      // PCI vendor ID (0x10DE NVIDIA, 0x1002 AMD, 0x8086 Intel)
    char name[256] = {};
};
void note_render_gpu_info(int index, uint32_t vendor_id, const char* name);
RenderGpuInfo render_gpu_info();
// Asynchronously prewarm the FFmpeg hardware video device (Vulkan Video / D3D11VA) once gfx::Device::create() has finished,
// avoiding both the #42 driver-init race at t=0.001s and the ~100 ms cold-start hitch on the first cutscene.
void prewarm_hwdec_async();

struct Tuning {
    std::atomic<int> anisotropy{0};        // 0 = what the game's samplers ask for; 2, 4, 8, 16 = at least this much on every filtering sampler
    std::atomic<float> lod_bias{0.0f};     // added to the LOD bias of every sampler (negative = sharper)
    std::atomic<float> upscale_lod_bias{0.0f};   // automatic negative mip bias from temporal upscaler (material samplers only, issue #79)
    std::atomic<int64_t> last_temporal_eval_ns{0};   // steady_clock time of the last evaluation of a temporal upscaler (DLSS, FSR 3, TAAU): a game module jitters its camera only while pictures are gathered
    std::atomic<bool> upscaler_wants_jitter{true};   // false: the upscaler gathers no pictures, so a game module may hold its camera still
    std::atomic<bool> deband{true};        // SDR: the tone map adds one step of the 8-bit picture as noise (read when its shader module is made)
    std::atomic<int> shadow_map_scale{1};  // the game module's shadow resolution: square DEPTH16 maps of 512 or more are made this many times larger
    std::atomic<float> render_scale{0.0f};  // the NVN back end's resolution scale from the game's play settings ([display] render_scale); 0 = not set
    std::atomic<bool> game_handles_render_quality{false};   // true when the game module implements [upscale] render_quality in-engine; NVN stays 1.0x
    // A render target created by the guest code at this return address is drawn at `supersample` times its size; its readers
    // sample it filtered at its own size, so they get a box-filtered copy (XC3: the UI blur's shrunk copy of a wide window).
    std::atomic<uint64_t> supersample_pc{0};
    std::atomic<float> supersample{1.0f};
std::atomic<uint64_t> engine_3d_pc_lo{0}, engine_3d_pc_hi{0};   // guest code range whose texture creations are the game's own 3D targets (see engine_scene_scaled)
std::atomic<bool> engine_half_is_output_size{false};   // engine_scene_scaled with a 3D set of the whole table: its half-size targets have the size of the stock output set
std::atomic<bool> engine_scene_scaled{false};   // true when the game module has scaled the game's own 3D ladder: the scene scale of [upscale] render_quality is then 1.0x here (the output scale stays)
    std::atomic<float> engine_scene_share{0.0f};   // > 0: the game module holds the game's 3D scene at this share of the output base size; the runtime scales it to the output size exactly
    std::atomic<int> uw_base_w{0};                          // when > 0, game table slot [1] width (e.g. 3440) for ultrawide [upscale] render_quality scaling
    std::atomic<int> uw_base_h{0};                          // when > 0, game table slot [1] height (e.g. 1440) for ultrawide [upscale] render_quality scaling
    // The game module's Panini projection of the 3D picture (nxrt/panini.h), taken by each DLSS evaluation when it is recorded.
    std::atomic<float> panini_strength{0.0f};               // 0 = off
    std::atomic<float> panini_aspect{0.0f};                 // width / height of the screen's 3D picture
    std::atomic<float> panini_fov{0.0f};                    // the game's vertical field of view in degrees; 0: the camera was not widened
    // A game's live scale on some floats of one fragment shader's uniform block (Pokopia: the fog strength on its height-fog pass). When the
    // scale is not 1, that block is bound from a copy in the upload ring with the chosen floats multiplied; the game's memory is left alone.
    std::atomic<uint64_t> ufs_hash{0};     // the fragment shader's hash (its 16 hex digits as a number); 0 = off
    std::atomic<int> ufs_block{-1};        // the uniform block (NVN index, the N of fp_cN)
    std::atomic<uint32_t> ufs_mask{0};     // bit i: the float at byte offset 4 * i of the block
    std::atomic<float> ufs_scale{1.0f};
};

Tuning& tuning();                          // process-wide

}  // namespace nxrt::gfx
