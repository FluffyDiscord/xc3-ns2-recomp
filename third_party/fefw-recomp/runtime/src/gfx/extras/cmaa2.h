// SPDX-License-Identifier: GPL-3.0-or-later
// CMAA2 spatial anti-aliasing: three compute passes over one image, no history. Pass 1 finds the edges (luma and max-channel contrast with
// local contrast adaptation, threshold 0.07 of display-referred [0, 1] colour) and copies the source into the destination; pass 2 blends
// along Z-shaped stair steps (arms up to 16 pixels) and L-shaped corners into per-pixel lists; pass 3 writes each listed pixel as the mean
// of its blends. Pixels away from edges keep the source colour exactly.
// Ported from jmars125's xc3-recomp PR #151 (MIT, see THIRD_PARTY_NOTICES.md). Shaders: scripts/gen_cmaa2_shaders.py -> cmaa2_shaders.inc.
#pragma once
#include <volk.h>

#include <cstdint>
#include <functional>

#include "nxrt/gfx.h"

namespace nxrt::extras {

class Cmaa2 {
public:
    static constexpr uint32_t kPasses = 3;   // edges, process, apply: one descriptor set each

    // The pipelines of `dev`, made on first use; null when they cannot be made (logged once).
    static Cmaa2* get(gfx::Device& dev);
    // Destroys the pipelines and scratch resources of the device being shut down (device idle).
    static void shutdown();

    VkDescriptorSetLayout set_layout(uint32_t pass) const { return set_layouts_[pass]; }

    // Record into cb, outside any render pass. sets[i] is a set of set_layout(i) that lives until the GPU has run cb. src is read with
    // texelFetch in SHADER_READ_ONLY_OPTIMAL, dst is an rgba16f storage image in GENERAL; both cover width x height from (0, 0). The caller
    // orders src's writes before the pass and dst's readers after it (compute shader storage writes). The scratch images and buffers grow on
    // demand; the outgrown ones go to `retire`, which must run its function once the GPU is done with every command recorded so far.
    // False: nothing recorded (scratch allocation failed).
    using Retire = void (*)(std::function<void()>);
    bool record(VkCommandBuffer cb, const VkDescriptorSet sets[kPasses], VkImageView src, VkImageView dst, uint32_t width, uint32_t height,
                Retire retire);

private:
    explicit Cmaa2(gfx::Device& dev) : dev_(&dev) {}
    bool init();
    bool ensure_scratch(uint32_t width, uint32_t height, Retire retire);
    void free_scratch();
    void destroy();

    gfx::Device* dev_;
    VkSampler nearest_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layouts_[kPasses] = {};
    VkPipelineLayout layouts_[kPasses] = {};
    VkPipeline pipes_[kPasses] = {};

    gfx::Image edges_, heads_;                           // r8ui edge bits, r32ui newest blend node per pixel
    gfx::Buffer ctrl_, shapes_, head_coords_, nodes_;
    uint32_t width_ = 0, height_ = 0;
    uint32_t max_shapes_ = 0, max_heads_ = 0, max_blends_ = 0;
};

}  // namespace nxrt::extras
