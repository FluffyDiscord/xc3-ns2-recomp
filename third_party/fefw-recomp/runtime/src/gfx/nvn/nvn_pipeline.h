// SPDX-License-Identifier: GPL-3.0-or-later
// Pipeline layouts and pipelines of the NVN back end (render thread only). A program (one translated shader per stage) has
// one pipeline layout of four descriptor sets with the Ryujinx binding scheme (set 0 uniform buffers, 1 storage buffers,
// 2 textures, 3 images; see docs/S4d.md). Graphics pipelines use dynamic rendering and as much dynamic state as Vulkan 1.3
// offers (viewports, scissors, cull mode, front face, topology, depth/stencil tests and ops, depth bias, stencil references
// and masks, blend constants, line width, vertex strides); everything else is part of the key.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include <volk.h>

#include "nxrt/gauge.h"
#include "nxrt/nvn_backend.h"

#include "nvn_core.h"
#include "nvn_shaders.h"
#include "nvn_spirv_patch.h"

namespace nxrt::nvn::be::gpu {

struct Frame;

struct BindingDesc {
    uint32_t set = 0, binding = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    VkShaderStageFlags stages = 0;
    const ShaderInfo* shader = nullptr;         // the stage module that declares it
    int index = -1;                             // into shader->refl.bindings
    int nvn_stage = 0;                          // NVNshaderStage of that module (0 vertex, 1 fragment, 2 geometry, 5 compute)
};

struct DescTemplateSlot {
    union {
        VkDescriptorBufferInfo buf;
        VkDescriptorImageInfo img;
        VkBufferView texel;
    };
};

struct ProgLayout {
    VkDescriptorSetLayout sets[5] = {};         // 0..3 the program's own; kPoolSet (4) the shared pool arrays, when a stage samples through them
    VkDescriptorUpdateTemplate templates[4] = {};   // bulk descriptor update templates (sets 0..3, VK_NULL_HANDLE if fallback needed)
    VkPipelineLayout layout = VK_NULL_HANDLE;
    uint64_t content_id = 0;                    // of the descriptors behind `layout`: the same in every run
    std::vector<BindingDesc> bindings;          // every used descriptor of every stage, sorted by (set, binding)
    std::vector<uint32_t> set_binding_idx[4];   // indices into `bindings` per descriptor set (0..3), matching templates[set] 1:1 (preserves resolve_memo!)
    std::vector<uint32_t> sampler_binding_idx;  // indices into `bindings` for SamplerBinding/HandleInUniform COMBINED_IMAGE_SAMPLER
    std::vector<uint32_t> prep_tex_idx;         // indices into `bindings` for STORAGE_IMAGE + COMBINED_IMAGE_SAMPLER (fast prepare_textures)
    bool has_sampler = false;                   // some binding is a combined image sampler (feedback_prepare can skip the others)
    bool has_sampler_3d = false;                // some binding is a 3D combined image sampler (vol3d_prepare skips all others in O(1))
    bool has_storage_writes = false;            // some binding is a storage buffer or storage image that a shader writes
    bool uses_support_buffer = false;           // some binding uses NvnSource::SupportBuffer
    bool has_set[5] = {};
    VkShaderStageFlags push_stages = 0;         // push constant range [0, push_bytes) of generated stages (ShaderInfo::push_bytes); 0 = none
    uint32_t push_bytes = 0;
    // Set 0 (the uniform buffers) is a push descriptor set ([nvn] push_uniforms): the replay pushes its buffers with each draw that changes
    // them (vkCmdPushDescriptorSetKHR) instead of finding or making a descriptor set for them. Every binding of it is a buffer.
    bool push_set0 = false;
    // Set 0 is pushed and nothing outside it depends on the uniform buffers (no texture handle read from a uniform block): a draw whose
    // only change is a uniform buffer binding pushes set 0 again and keeps the other sets it has bound ([nvn] ubo_only_rebind).
    bool ubo_only = false;
    bool has_handle_in_ubo = false;             // some binding reads a texture handle from a uniform block (HandleInUniform)
    uint16_t ubo_mask[6] = {};                  // bit k: stage uses UBO slot k (NS1 XC3_BIND_SKIP port)
    uint16_t ssbo_mask[6] = {};                 // bit k: stage uses SSBO slot k
};

// [nvn] push_uniforms (default true): programs whose set 0 fits the device's push descriptor limit push it (ProgLayout::push_set0). False when the
// device has no VK_KHR_push_descriptor.
bool push_uniforms_on();

// Stages by NVN stage index (0 vertex, 1 fragment, 2 geometry, 5 compute); null = absent.
const ProgLayout* prog_layout(const ShaderInfo* const stages[6]);
uint64_t prog_layout_gen();

// Vertex input for the key.
struct KeyAttr {
    uint8_t location = 0, binding = 0;
    uint16_t offset = 0;
    uint32_t format = 0;                        // VkFormat
};

struct GraphicsKey {
    const ShaderInfo* stage[3] = {};            // vertex, fragment, geometry
    uint32_t color_format[8] = {};              // VkFormat per attachment slot (0 = unused slot)
    uint32_t color_count = 0;
    uint32_t depth_format = 0, stencil_format = 0;
    uint32_t samples = 1;
    uint32_t attr_count = 0;
    KeyAttr attr[16] = {};
    uint8_t binding_instance[16] = {};          // 0 = per-vertex rate, 1 = per-instance rate (the step is binding_divisor)
    // blend, per colour slot
    uint8_t blend_enable[8] = {};
    uint8_t blend_src_rgb[8] = {}, blend_dst_rgb[8] = {}, blend_src_a[8] = {}, blend_dst_a[8] = {};   // VkBlendFactor
    uint8_t blend_op_rgb[8] = {}, blend_op_a[8] = {};                                                 // VkBlendOp
    uint8_t write_mask[8] = {};
    uint8_t logic_op_enable = 0, logic_op = 0;
    uint8_t topology = 0;                       // VkPrimitiveTopology (class; the exact topology is dynamic)
    uint8_t polygon_mode = 0;                   // VkPolygonMode
    uint8_t depth_clamp = 0, alpha_to_coverage = 0, depth_neg_one = 0;
    uint8_t patch_control_points = 0;
    uint8_t dummy_binding = 0;                  // 1 + the vertex binding that feeds unset attributes (stride 0, defaults buffer); 0 = none
    uint8_t xfb = 0;                            // the vertex shader runs with transform feedback (captured outputs, no fragment stage)
    uint8_t dual_src = 0;                       // a blend factor of an enabled attachment reads the second source (fragment output moved to Location 0, Index 1)
    uint8_t no_out = 0;                         // the pass has no colour attachment: the fragment shader's outputs become private variables
    uint8_t sdr_tone_map = 0;                   // HDR scene shown as SDR: a patched tone-map shader runs as the game's own (extras/hdr_live.h)
    // Tessellation control and evaluation stages (null: none). Last, so that the prewarm key file keeps its record layout (it records the bytes
    // before these and never a tessellated key). A key with them has topology PATCH_LIST and patch_control_points = the NVN patch size.
    const ShaderInfo* tess[2] = {};
    // Fragment refl.bindings bitmask (indices < 64) declared Float but fed with unsigned integer colour textures (R8_UINT/R16_UINT/R32_UINT).
    // Kept after tess[] so nvn_prewarm's kRestBytes record layout stays unchanged.
    uint64_t uint_samplers = 0;
    // Per-instance bindings that step every N instances (NVN divisor N > 1), else 0. After tess[] for the same reason as uint_samplers.
    uint32_t binding_divisor[16] = {};
    bool operator==(const GraphicsKey& o) const;
    uint64_t hash() const;
};

// The blend factors and equations of targets that don't blend change nothing, but the game leaves others there each time. Cleared, keys that
// draw the same are one pipeline.
void clear_unused_blends(GraphicsKey& key);

// The pipeline for a key, created on first use (logged; counters). Null on failure (the draw is skipped).
// may_defer ([nvn] pipe_skip): asked only when the pipeline is not ready (its shader parts are still compiling in the background) and
// frames are flowing. true: the lookup returns null and the draw is skipped until the parts are in (the render thread does not wait).
// false: the render thread builds what is missing now, as while loading. Null: always true (the draw's targets are not known here).
using DeferPolicy = bool (*)();
VkPipeline graphics_pipeline(const GraphicsKey& key, const ProgLayout& layout, DeferPolicy may_defer = nullptr);
// The creation itself: no lookup, no bookkeeping; safe to call from any thread (the prewarm workers). Null on failure.
VkPipeline build_graphics_pipeline(const GraphicsKey& key, const ProgLayout& layout, bool only_from_file = false);

// The fragment shader with its Location outputs declared as unsigned integers and the stored values bitcast (nvn_spirv_patch.h):
// for a draw whose colour target has an integer format and whose state asks for a logic op. Null when the shader cannot be rewritten.
VkShaderModule fs_int_output_module(const ShaderInfo* fs);
bool fs_int_outputs_available(const ShaderInfo* fs);
// The shader module each stage of a key runs (the translated one or a patched variant: varyings the next stage reads, integer attributes,
// stream-out, dual-source, private outputs, HDR tone map), by stage slot as in GraphicsKey::stage, then 3 tessellation control and 4 evaluation
// (GraphicsKey::tess); null = no such stage. False on a Vulkan error.
struct StageModules { VkShaderModule m[5] = {}; };
bool resolve_stage_modules(const GraphicsKey& key, StageModules* out);
// The vertex inputs the vertex shader declares as floats that this key feeds with integer attributes (the shader module is then a patched variant).
std::vector<SpvIntSlot> key_int_slots(const GraphicsKey& key);
// The dynamic state list every graphics pipeline and pipeline library uses.
const VkPipelineDynamicStateCreateInfo* pipeline_dynamic_state();
// The vertex input state of a key, shared by whole pipelines and the vertex-input library: one binding per stream at its rate (with its
// divisor when above 1 and the device has VK_EXT/KHR_vertex_attribute_divisor) and the attributes. info points into the struct: fill it in place.
struct VertexInputState {
    VkVertexInputBindingDescription bindings[16];
    VkVertexInputAttributeDescription attributes[16];
    VkVertexInputBindingDivisorDescriptionEXT divisors[16];
    VkPipelineVertexInputDivisorStateCreateInfoEXT divisor_info;
    VkPipelineVertexInputStateCreateInfo info;
};
void fill_vertex_input(const GraphicsKey& key, VertexInputState& state);
// The pNext of every translated shader stage: robust uniform buffer access ([nvn] robust_ubo), or null when off or not supported.
const void* ubo_robustness();
// The file of compiled pipelines ([nvn] pipeline_cache, nvn_pipeline_store.h). A pipeline is created from its entry; without one it is
// compiled and its entry written. Key 0: not kept. Any thread.
uint64_t pipeline_file_key(char kind, std::initializer_list<uint64_t> parts);
uint64_t graphics_file_key(const GraphicsKey& key);                  // the same in every run
uint64_t compute_file_key(const ShaderInfo* shader);
bool pipeline_is_cached(uint64_t file_key);
bool pipeline_cache_is_written();                                         // finished pipelines go to the cache file, so the next start has them
VkResult create_graphics_pipeline(uint64_t file_key, const VkGraphicsPipelineCreateInfo& gi, VkPipeline* out, bool only_from_file = false);     // VK_PIPELINE_COMPILE_REQUIRED
VkResult create_compute_pipeline(uint64_t file_key, const VkComputePipelineCreateInfo& ci, VkPipeline* out);
void note_pipeline_created(double ms, const char* what);             // counters
bool should_save_pipeline_cache(const std::string& mode, uint32_t vendor_id);

// ---- prewarm (nvn_prewarm.cpp) ----------------------------------------------------------------------------------------------
// Every pipeline that had to be created at a draw is recorded in a key file ([nvn] pipeline_keys). The next run compiles the recorded
// pipelines of a program on worker threads as soon as the game sets the program's shaders, long before its first draw.
// A recorded key without an entry in the pipeline cache file is compiled from start; one with an entry is loaded once the game has the programs to draw it. Both use
// stand-in shaders from the shader cache (ShaderCache::load_stub: the same SPIR-V and reflection as the game's own). A draw finds the pipeline
// by content (shader hashes and key bytes), not by ShaderInfo pointer.
struct PipeUpgrade;
std::shared_lock<std::shared_mutex> use_stand_in_shaders();               // held while a build reads the words or modules of stand-in shaders
void prewarm_init();                                                      // loads the key file, queues the keys that are not compiled yet (idempotent)
uint64_t prewarm_records_in_file();                                       // nvn_backend.h: recorded_pipelines
nxrt::nvn::PipelinePrepareResult prewarm_finish(const std::function<bool(uint64_t done, uint64_t total)>& progress);   // nvn_backend.h: prepare_pipelines
void prewarm_record(const GraphicsKey& key);                              // a draw used this key (built, linked or waiting for its parts)
size_t prewarm_program(const ShaderInfo* const stages[6]);                // a program got its shaders: its recorded pipelines go first in line (how many it has)
void prewarm_program_bound(const ShaderInfo* const stages[6]);            // a command buffer uses the program: its compute pipeline is made
// Ready: *out was built ahead. Loading: a background thread is making it and may_skip() allowed this draw to be left out, so the render thread
// goes on; a draw that may not be left out waits. None: build it here, except that when can_link() says the draw can link it from parts now,
// *later gets the whole pipeline that will replace the linked one (link with no upgrade of its own).
enum class PrewarmResult { None, Ready, Loading };
PrewarmResult prewarm_take(const GraphicsKey& key, VkPipeline* out, const std::function<bool()>& can_link, const std::function<bool()>& may_skip,
                           std::shared_ptr<PipeUpgrade>* later);
void prewarm_compute(const ShaderInfo* shader);                           // a compute shader will be dispatched: its pipeline is made on a worker
void prewarm_shutdown();                                                  // stops the workers (before the device is torn down)
void prewarm_hot_disable();                                               // [nvn] spv_hot: the key file's pipelines were made from words that changed
struct PrewarmStats {
    uint64_t recorded = 0, loaded = 0, queued = 0, built = 0, taken = 0, waited = 0, claimed = 0;
    uint64_t failed = 0, promoted = 0, linked_meanwhile = 0;   // builds that failed; jobs moved ahead by a program set; draws linked while the whole build ran
    uint64_t skipped = 0;                    // draws left out for a frame while their pipeline was loaded in the background
    uint64_t released = 0;                   // built ahead and dropped again: no draw took them
    double wait_ms = 0;
};
PrewarmStats prewarm_stats();
VkPipeline compute_pipeline(const ShaderInfo* cs, const ProgLayout& layout);
VkShaderModule shader_module(const ShaderInfo* s);
// [nvn] spv_hot (ShaderCache::hot_poll): the shader's SPIR-V words were replaced in place. Drops the modules made from the old words and every
// pipeline that used it, so the next draw builds them from the new ones; the program layouts stay (the interface did not change). Waits for the
// GPU first. Render thread, between frames.
void pipeline_hot_shader_changed(const ShaderInfo* s);
// A content id of a shader module (hash of the words it was made from): two modules made from the same words have the same id, so the shader
// parts built for the stand-in shaders of the key file are found again by the game's own. Any thread.
uint64_t module_content_id(VkShaderModule m);
uint64_t pipelines_built_at_draw();          // whole pipelines the render thread built itself at a draw (session)
// Session totals of the render thread's own builds: time of those whole pipelines, compute pipelines built at a dispatch and their time.
void render_thread_builds(double* whole_ms, uint64_t* compute, double* compute_ms);
// [nvn] pipe_skip, keys built whole: draws skipped while their whole pipeline was built in the background, builds queued, one-shot draws that built or waited.
void whole_defer_stats(uint64_t* deferred, uint64_t* queued, uint64_t* blocked);
// Bytes of one captured vertex of the stage's (vertex or geometry) transform feedback variant (0: none could be made).
uint32_t xfb_stride(const ShaderInfo* stage, uint32_t gs_topo = 0xffu);

// Persistent buffers every draw may bind: the driver constants (c[0]) image and a shader's constant data (c[1]).
VkBuffer constant_data_buffer(const ShaderInfo* s, VkDeviceSize* range);
VkBuffer driver_constants_buffer(VkDeviceSize* range);

// ---- texture and sampler pools as descriptor arrays (kPoolSet, nvn_shaders.h) -------------------------------------------------------
// One set layout for every program that samples through the pools: kPoolSamplers (4096 samplers), kPoolTex2D and kPoolTexCube (65536
// sampled images each), partially bound and updated after bind. Null when the device cannot (descriptor indexing, its limits): those
// programs get no layout and their draws are skipped.
VkDescriptorSetLayout pool_set_layout();
// The set for a texture and sampler pool pair, brought up to date with the registrations since it was last current: only the ids changed since
// are written. A set the GPU may still be reading is left alone and another one of the pair's few is made current instead. Element i of
// the 2D / cube array is texture id i viewed as that shape (a black dummy when it is not one, or not registered); element j of the
// samplers is sampler id j. Null without a pool or a layout.
VkDescriptorSet pool_set(TexturePool* tp, SamplerPool* sp, Frame& f);
// The textures registered in tp that are not ready to be sampled (written by the CPU since the last upload, or not in their sampled
// layout), appended to `out`: the replay uploads and transitions them before a draw that samples through the pool. Cheap when nothing
// moved: it looks at the ids registered since the last call and the textures tex_transition moved since (pool_note_layout), and at every
// registered texture only when the CPU wrote textures since (g_tex_scan_epoch).
void pool_textures_to_prepare(TexturePool* tp, std::vector<Texture*>& out);
// Some registration, layout move or CPU write since the pair was last made current: the replay sets its bindings again. O(1).
bool pool_state_moved(TexturePool* tp, SamplerPool* sp);
void pool_sets_shutdown();                       // device idle

// ---- pipeline libraries (nvn_gpl.cpp, VK_EXT_graphics_pipeline_library) ------------------------------------------------------
// A pipeline is linked from four parts: vertex input, pre-rasterisation shaders (vertex/geometry code + raster state), fragment shader
// (fragment code), fragment output (blend and attachment formats). The two shader parts hold all the compile time and depend on very little
// state (the shaders of a program and three raster flags), so they are compiled by background threads when the game sets a program's
// shaders, long before the draw whose blend state and formats are only known then. The draw links the parts.
bool gpl_active();                                                   // enabled and supported (first call reads the settings)
// The optimised pipeline that replaces a linked one: made by a background thread, taken by the draw side on a later lookup (state 1 = ready;
// pipe may be null when the build failed). The linked pipeline stays in use until then.
struct PipeUpgrade {
    std::atomic<int> state{0};
    VkPipeline pipe = VK_NULL_HANDLE;
};
// null: not possible for this key, build it whole. *up (when given) gets the upgrade the linked pipeline will be replaced by (null: none queued).
VkPipeline gpl_link(const GraphicsKey& key, const ProgLayout& layout, std::shared_ptr<PipeUpgrade>* up = nullptr, bool* pending = nullptr,
                    DeferPolicy may_defer = nullptr);
// [nvn] gpl_async: a draw whose shader parts are not compiled yet gets no pipeline while frames are flowing (*pending = true: skip it and ask
// again later); the parts compile on the background threads ahead of everything else. While the game loads (no present for 100 ms) the draw
// builds them itself as before, so one-time renders of a loading screen are never lost.
void gpl_note_presents(uint64_t presents);   // the replay, once per submission: when presents were last seen moving
// [nvn] pipe_skip: true when a draw may be deferred now (gpl_async on, pipeline libraries on, frames flowing). gpl_queue_whole builds the whole
// pipeline of a key the parts cannot serve on the background threads, first in line; state turns 1 when pipe is set (null: failed). Null: not queued.
bool gpl_defer_possible();
std::shared_ptr<PipeUpgrade> gpl_queue_whole(const GraphicsKey& key, const ProgLayout& layout);
bool gpl_ab_whole();                                                 // measurement only ([nvn] gpl_ab): true in the windows that run the optimised pipelines
void gpl_take_upgrade(VkPipeline& current, VkPipeline& alt, std::shared_ptr<PipeUpgrade>& up);   // render thread: swaps in the finished optimised pipeline (the old one is destroyed once the GPU is done with it)
void gpl_program(const ShaderInfo* const stages[6], bool covered);   // a program got its shaders: queue its shader parts (covered: the key file has pipelines for it, skip)
void gpl_program_bound(const ShaderInfo* const stages[6]);           // a command buffer was recorded with the program bound: its parts go first
// The parts (all four) of a pipeline the key file holds, built on the background threads. `resolve` runs there and gives the key and layout
// (false: nothing to build). The newest job runs first (the game just set one of its shaders).
void gpl_prebuild(std::function<bool(GraphicsKey&, const ProgLayout*&)> resolve);
bool gpl_run_in_background(std::function<void()> job);                // runs before every other shader job. False: there are no background threads
// True when the draw can link this key now: eligible, and its two shader parts are built.
bool gpl_ready(const GraphicsKey& key, const ProgLayout& layout);
void gpl_progress_log();                                             // one log line when something changed since the last call
void gpl_stop();                                                     // stops the workers (before modules and layouts go)
void gpl_shutdown();                                                 // destroys the parts (after the pipelines)
struct GplStats {
    uint64_t upgrades_queued = 0, upgrades_done = 0, upgrades_failed = 0, upgrades_taken = 0;
    double upgrade_ms = 0;
    uint64_t linked = 0, link_failed = 0, parts_ahead = 0, parts_at_draw = 0, parts_waited = 0, parts_hit = 0, jobs = 0, jobs_skipped = 0;
    uint64_t jobs_pending = 0;                       // shader-part jobs queued or running at this moment (0 once every job queued so far has finished)
    uint64_t prog_set = 0, prog_covered = 0, prog_new = 0, prog_bound = 0, prog_bound_new = 0, jobs_run = 0, jobs_no_layout = 0, jobs_no_modules = 0;
    uint64_t draws_deferred = 0, parts_async = 0;    // [nvn] gpl_async: draws skipped while their parts compiled, parts compiled for them
    uint64_t draws_blocked = 0;                      // [nvn] pipe_skip: draws that would have been skipped but whose targets are one-shot: built at the draw
    double blocked_ms = 0;                           // ... the render thread's time for those
    uint64_t shader_parts_at_draw = 0;               // pre-raster and fragment parts the render thread compiled or waited for (not the cheap input/output parts)
    double shader_part_ms = 0;
    uint64_t prog_single = 0;                        // programs with only one of vertex and fragment shader (Pokopia sets them apart): nothing to queue per program
    uint64_t prebuild_jobs = 0, prebuild_run = 0;    // key-file keys whose parts were queued, run
    double link_ms = 0, draw_part_ms = 0, wait_ms = 0, worker_ms = 0;
};
GplStats gpl_stats();
void* compile_thread_handle();                       // the calling thread, for boost_compile_thread
void boost_compile_thread(void* thread);             // full speed for a background build the render thread waits for
void set_compile_thread_priority(bool background = true);                                  // [nvn] compile_priority for the threads that build pipelines in the background

// ---- shader preparation (nvn_gpl.cpp, S24) ---------------------------------------------------------------------------------
// Compiles the shader parts of every program in a list (setup writes it from the player's own game files: <shader cache>/../programs.bin)
// before the game runs, so the driver has them in its cache and the game's own requests are fast. The parts are thrown away as soon as they exist.
using PrepareOptions = nxrt::nvn::ShaderPrepareOptions;
using PrepareResult = nxrt::nvn::ShaderPrepareResult;
bool gpl_prepare(const PrepareOptions& o, PrepareResult* r);       // false: nothing could be done (see r->error)
void module_cache_clear();                                          // destroys every cached shader module and variant (nothing may be creating pipelines)
void module_cache_drop(const std::unordered_set<const ShaderInfo*>& shaders);   // the same for these shaders only (nothing may be using them)

bool early_fragment_tests_active();   // true when hardware EarlyFragmentTests is injected for all storage-image fragment shaders
void pipeline_shutdown();
size_t pipeline_count();

// Pipelines being compiled right now, on any thread (a frame that ran long while this was non-zero was waiting on, or competing with, a compile): the
// hitch log shows it. Every vkCreateGraphicsPipelines of the back end goes through the wrapper.
inline std::atomic<int>& compiles_in_flight() {
    static std::atomic<int> n{0};
    return n;
}
void configure_guest_subgroup(VkPipelineShaderStageCreateInfo& stage,
                              VkPipelineShaderStageRequiredSubgroupSizeCreateInfo& size);


}  // namespace nxrt::nvn::be::gpu
