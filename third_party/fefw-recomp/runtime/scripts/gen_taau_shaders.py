# Compiles the compute shaders of the NVN2 DLSS host upscaler (src/gfx/extras/taau.h) with glslang and writes src/gfx/extras/taau_shaders.inc
# (uint32 arrays). The .inc is committed, so building the runtime does not need a shader compiler.
# Run: python -I scripts/gen_taau_shaders.py   (exit 1 and no .inc written if a shader fails to compile or validate)
# glslang: the GLSLANG environment variable, else glslang / glslangValidator on PATH (scoop's glslang works). spirv-val (SPIRV_VAL, the Vulkan
# SDK's or PATH) is run when it is found.
import os, shutil, subprocess, sys, tempfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
out_path = os.path.join(root, "src", "gfx", "extras", "taau_shaders.inc")


def find_glslang():
    if os.environ.get("GLSLANG"):
        return os.environ["GLSLANG"]
    for name in ("glslang", "glslangValidator"):
        found = shutil.which(name)
        if found:
            return found
    sys.stderr.write("glslang not found (set GLSLANG)\n")
    sys.exit(1)


def find_spirv_val():
    if os.environ.get("SPIRV_VAL"):
        return os.environ["SPIRV_VAL"]
    sdk = os.path.join(r"C:\VulkanSDK\1.4.363.0\Bin", "spirv-val.exe")
    if os.path.exists(sdk):
        return sdk
    return shutil.which("spirv-val")


COMMON = r"""
vec3 safe_color(vec3 c) { return clamp(mix(c, vec3(0.0), isnan(c)), vec3(0.0), vec3(65000.0)); }
"""

# Temporal upscale of one frame. The input is jittered: the centre of texel t of the colour region shows the scene at t + 0.5 - jitter
# (texels, +y down). Motion vectors give the previous position minus the current one; times mv_scale (plus mv_offset) they are in output UV
# units. The history keeps linear colour and, in alpha, the sample weight it has accumulated (at most max_weight).
TAAU = r"""
#version 450
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 0) uniform sampler2D u_color;
layout(set = 0, binding = 1) uniform sampler2D u_depth;
layout(set = 0, binding = 2) uniform sampler2D u_motion;
layout(set = 0, binding = 3) uniform sampler2D u_mask;
layout(set = 0, binding = 4) uniform sampler2D u_hist;
layout(set = 0, binding = 5, rgba16f) writeonly uniform image2D o_hist;

layout(push_constant) uniform Push {
    vec2 in_size;
    vec2 in_base;
    vec2 out_size;
    vec2 jitter;
    vec2 mv_scale;
    vec2 mv_offset;
    vec2 depth_base;
    vec2 depth_ratio;
    vec2 mv_base;
    vec2 mv_ratio;
    vec2 mask_base;
    vec2 mask_ratio;
    uint flags;
    float max_weight;
} pc;

const uint kReset = 1u, kDepthInverted = 2u, kMotionOut = 4u, kMask = 8u, kSpatial = 16u;
""" + COMMON + r"""
float maxc(vec3 c) { return max(max(c.r, c.g), c.b); }
// Reversible tone map around k, the neighbourhood's mean luma: the filter, the box and the blend do not depend on the scene's exposure
// (Fortune's Weave hands over pre-exposure HDR, mostly around 0.001 with highlights of 10 and more).
vec3 tonemap(vec3 c, float k) { return c / (k + maxc(c)); }
vec3 untonemap(vec3 c, float k) { return k * c / max(1.0 - maxc(c), 1e-6); }
vec3 ycocg(vec3 c) { return vec3(dot(c, vec3(0.25, 0.5, 0.25)), dot(c, vec3(0.5, 0.0, -0.5)), dot(c, vec3(-0.25, 0.5, -0.25))); }
vec3 rgb(vec3 y) { return vec3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }

ivec2 region(ivec2 t) { return clamp(t, ivec2(0), ivec2(pc.in_size) - 1); }
vec3 color_at(ivec2 t) { return safe_color(texelFetch(u_color, ivec2(pc.in_base) + region(t), 0).rgb); }
ivec2 aux(vec2 base, vec2 ratio, ivec2 t) { return ivec2(base + floor((vec2(t) + 0.5) * ratio)); }

// Catmull-Rom of the history in five bilinear taps.
vec3 history(vec2 uv) {
    vec2 pos = uv * pc.out_size;
    vec2 tc = floor(pos - 0.5) + 0.5;
    vec2 f = pos - tc;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 t0 = (tc - 1.0) / pc.out_size, t3 = (tc + 2.0) / pc.out_size, t12 = (tc + w2 / w12) / pc.out_size;
    vec3 r = textureLod(u_hist, vec2(t12.x, t0.y), 0.0).rgb * (w12.x * w0.y);
    r += textureLod(u_hist, vec2(t0.x, t12.y), 0.0).rgb * (w0.x * w12.y);
    r += textureLod(u_hist, t12, 0.0).rgb * (w12.x * w12.y);
    r += textureLod(u_hist, vec2(t3.x, t12.y), 0.0).rgb * (w3.x * w12.y);
    r += textureLod(u_hist, vec2(t12.x, t3.y), 0.0).rgb * (w12.x * w3.y);
    float ws = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return safe_color(r / ws);
}

vec3 clip_box(vec3 lo, vec3 hi, vec3 h) {
    vec3 c = 0.5 * (hi + lo), e = 0.5 * (hi - lo) + 1e-5;
    vec3 v = h - c;
    vec3 a = abs(v / e);
    float m = max(a.x, max(a.y, a.z));
    return m > 1.0 ? c + v / m : h;
}

void main() {
    ivec2 o = ivec2(gl_GlobalInvocationID.xy);
    if (o.x >= int(pc.out_size.x) || o.y >= int(pc.out_size.y)) return;
    vec2 uv = (vec2(o) + 0.5) / pc.out_size;
    vec2 q = uv * pc.in_size + pc.jitter;   // the pixel centre's scene point in the jittered input
    if ((pc.flags & kSpatial) != 0u) {
        vec2 b = q - 0.5;
        ivec2 i = ivec2(floor(b));
        vec2 f = b - vec2(i);
        vec3 c = mix(mix(color_at(i), color_at(i + ivec2(1, 0)), f.x), mix(color_at(i + ivec2(0, 1)), color_at(i + ivec2(1, 1)), f.x), f.y);
        imageStore(o_hist, o, vec4(c, 1.0));
        return;
    }
    ivec2 ic = ivec2(floor(q));
    vec2 kscale = pc.out_size / pc.in_size;
    bool inv = (pc.flags & kDepthInverted) != 0u;
    vec3 lin[9];
    float k = 0.0;
    for (int i = 0; i < 9; ++i) {
        lin[i] = color_at(ic + ivec2(i % 3 - 1, i / 3 - 1));
        k += dot(lin[i], vec3(0.25, 0.5, 0.25));
    }
    k = max(k / 9.0, 1e-8);
    vec3 sum = vec3(0.0), m1 = vec3(0.0), m2 = vec3(0.0), bmin = vec3(1e9), bmax = vec3(-1e9);
    ivec2 best = region(ic);   // the nearest-depth texel, the centre one on ties
    float best_z = texelFetch(u_depth, aux(pc.depth_base, pc.depth_ratio, best), 0).r;
    float wsum = 0.0, wmax = 0.0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            ivec2 t = ic + ivec2(dx, dy);
            ivec2 tc = region(t);
            vec3 c = tonemap(lin[(dy + 1) * 3 + dx + 1], k);
            vec2 d = (vec2(t) + 0.5 - q) * kscale;   // sample minus pixel centre, output pixels
            float w = exp(-2.0 * dot(d, d));
            sum += c * w;
            wsum += w;
            wmax = max(wmax, w);
            vec3 y = ycocg(c);
            m1 += y;
            m2 += y * y;
            bmin = min(bmin, y);
            bmax = max(bmax, y);
            float z = texelFetch(u_depth, aux(pc.depth_base, pc.depth_ratio, tc), 0).r;
            if (inv ? z > best_z : z < best_z) {
                best_z = z;
                best = tc;
            }
        }
    }
    vec3 cur = sum / max(wsum, 1e-6);
    vec3 mean = m1 / 9.0;
    vec3 sd = sqrt(max(m2 / 9.0 - mean * mean, vec3(0.0)));
    vec3 lo = max(bmin, mean - 1.25 * sd), hi = min(bmax, mean + 1.25 * sd);

    ivec2 mt = (pc.flags & kMotionOut) != 0u ? ivec2(pc.mv_base + floor((vec2(o) + 0.5) * pc.mv_ratio)) : aux(pc.mv_base, pc.mv_ratio, best);
    vec2 puv = uv + texelFetch(u_motion, mt, 0).rg * pc.mv_scale + pc.mv_offset;
    float hw = 0.0;
    vec3 hist = cur;
    if ((pc.flags & kReset) == 0u && all(greaterThanEqual(puv, vec2(0.0))) && all(lessThanEqual(puv, vec2(1.0)))) {
        vec3 hy = ycocg(tonemap(history(puv), k));
        vec3 cy = clip_box(lo, hi, hy);
        hist = rgb(cy);
        hw = textureLod(u_hist, puv, 0.0).a * clamp(1.0 - 4.0 * length(cy - hy), 0.0, 1.0);
    }
    if ((pc.flags & kMask) != 0u) hw *= 1.0 - clamp(texelFetch(u_mask, aux(pc.mask_base, pc.mask_ratio, region(ic)), 0).r, 0.0, 1.0);
    float total = min(hw + wmax, pc.max_weight);
    float a = total > 1e-6 ? clamp(wmax / total, 0.0, 1.0) : 1.0;
    imageStore(o_hist, o, vec4(untonemap(mix(hist, cur, a), k), total));
}
"""

# The input pass of the SDK upscalers (FSR 3, DLSS through Streamline): the game's colour, depth and motion vectors copied into the images
# of the TemporalFrame (temporal.h): colour rgba16f, depth r32f, motion rg16f in render UV units (previous minus current).
PREP = r"""
#version 450
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 0) uniform sampler2D u_color;
layout(set = 0, binding = 1) uniform sampler2D u_depth;
layout(set = 0, binding = 2) uniform sampler2D u_motion;
layout(set = 0, binding = 3, rgba16f) writeonly uniform image2D o_color;
layout(set = 0, binding = 4, r32f) writeonly uniform image2D o_depth;
layout(set = 0, binding = 5, rg16f) writeonly uniform image2D o_motion;

layout(push_constant) uniform Push {
    vec2 in_size;
    vec2 in_base;
    vec2 mv_scale;
    vec2 mv_offset;
    vec2 depth_base;
    vec2 depth_ratio;
    vec2 mv_base;
    vec2 mv_ratio;
} pc;
""" + COMMON + r"""
// DLSS keeps what isn't a number in its history, and the picture stays black. Two screens are farther than any motion that is still in view.
float safe_depth(float d) { return isnan(d) ? 0.0 : clamp(d, 0.0, 1.0); }
vec2 safe_motion(vec2 m) { return clamp(mix(m, vec2(0.0), isnan(m)), vec2(-2.0), vec2(2.0)); }

void main() {
    ivec2 t = ivec2(gl_GlobalInvocationID.xy);
    if (t.x >= int(pc.in_size.x) || t.y >= int(pc.in_size.y)) return;
    imageStore(o_color, t, vec4(safe_color(texelFetch(u_color, ivec2(pc.in_base) + t, 0).rgb), 1.0));
    float depth = texelFetch(u_depth, ivec2(pc.depth_base + floor((vec2(t) + 0.5) * pc.depth_ratio)), 0).r;
    imageStore(o_depth, t, vec4(safe_depth(depth), 0.0, 0.0, 0.0));
    vec2 mv = texelFetch(u_motion, ivec2(pc.mv_base + floor((vec2(t) + 0.5) * pc.mv_ratio)), 0).rg * pc.mv_scale + pc.mv_offset;
    imageStore(o_motion, t, vec4(safe_motion(mv), 0.0, 0.0));
}
"""

# Post-pass for SDK upscalers (FSR 4.1.2, issue #96): force output.a = 1.0 in place before blit_out().
# FSR 4.1.2 writes 0.0 to the output alpha channel; when blitted into an RGBA8 game target and later
# composited with SRC_ALPHA (e.g. XC3 Blade Resonance), the entire 3D scene becomes transparent/black.
OPAQUE_ALPHA = r"""
#version 450
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 0, rgba16f) uniform image2D io_color;

layout(push_constant) uniform Push {
    uvec2 size;
} pc;

void main() {
    uvec2 p = gl_GlobalInvocationID.xy;
    if (p.x >= pc.size.x || p.y >= pc.size.y) return;
    vec4 c = imageLoad(io_color, ivec2(p));
    imageStore(io_color, ivec2(p), vec4(c.rgb, 1.0));
}
"""

UI_MASK = r"""
#version 450
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 0) uniform sampler2D u_final;
layout(set = 0, binding = 1) uniform sampler2D u_hudless;
layout(set = 0, binding = 2, rgba8) writeonly uniform image2D o_mask;

layout(push_constant) uniform Push {
    uvec2 size;
} pc;

void main() {
    uvec2 u = gl_GlobalInvocationID.xy;
    if (u.x >= pc.size.x || u.y >= pc.size.y) return;
    ivec2 p = ivec2(u);
    vec3 diff = abs(texelFetch(u_final, p, 0).rgb - texelFetch(u_hudless, p, 0).rgb);
    float a = any(greaterThan(diff, vec3(1.5 / 255.0))) ? 1.0 : 0.0;
    imageStore(o_mask, p, vec4(0.0, 0.0, 0.0, a));
}
"""

# The Panini projection (include/nxrt/panini.h): the upscaler's flat, wider picture bent into the game's output texture. The middle is
# enlarged, which a flat picture larger than the bent one makes up for. It is read with Catmull-Rom, limited to the four nearest texels (no
# dark or bright rims at hard edges).
PANINI = r"""
#version 450
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 0) uniform sampler2D u_flat;
layout(set = 0, binding = 1) writeonly uniform image2D o_bent;   // no format: RGBA8 or float16

layout(push_constant) uniform Push {
    vec2 half_size;      // the screen's edges on a plane at distance 1
    float strength;
    float enlargement;   // the flat picture reaches this many times farther
    ivec2 origin;        // of the picture in o_bent
    ivec2 size;          // of the picture in o_bent
} pc;

// find_panini_tangent() of nxrt/panini.h, with the height it goes with
vec2 find_flat_point(vec2 bent) {
    float ratio = bent.x / (pc.strength + 1.0);
    float k = ratio * ratio;
    float cosine = (sqrt(1.0 + k * (1.0 - pc.strength * pc.strength)) - k * pc.strength) / (k + 1.0);
    float scale = (pc.strength + 1.0) / (pc.strength + cosine);
    return bent / (scale * cosine);
}

vec4 find_catmull_rom_weights(float f) {
    float f2 = f * f, f3 = f2 * f;
    return 0.5 * vec4(-f + 2.0 * f2 - f3, 2.0 - 5.0 * f2 + 3.0 * f3, f + 4.0 * f2 - 3.0 * f3, f3 - f2);
}

vec3 read_sharp(vec2 uv, ivec2 size) {
    vec2 texel = uv * vec2(size) - 0.5;
    ivec2 base = ivec2(floor(texel));
    vec2 f = texel - vec2(base);
    vec4 across = find_catmull_rom_weights(f.x), down = find_catmull_rom_weights(f.y);
    vec3 sum = vec3(0.0), lowest = vec3(1e9), highest = vec3(-1e9);
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            vec3 color = texelFetch(u_flat, clamp(base + ivec2(x, y) - 1, ivec2(0), size - 1), 0).rgb;
            sum += color * across[x] * down[y];
            bool is_nearest = (x == 1 || x == 2) && (y == 1 || y == 2);
            if (!is_nearest) continue;
            lowest = min(lowest, color);
            highest = max(highest, color);
        }
    }
    return clamp(sum, lowest, highest);
}

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(p, pc.size))) return;
    vec2 bent = ((vec2(p) + 0.5) / vec2(pc.size) * 2.0 - 1.0) * pc.half_size;
    vec2 uv = find_flat_point(bent) / (pc.half_size * pc.enlargement) * 0.5 + 0.5;
    imageStore(o_bent, pc.origin + p, vec4(read_sharp(uv, textureSize(u_flat, 0)), 1.0));
}
"""

HEADER = """// GENERATED by scripts/gen_taau_shaders.py: do not edit
// SPIR-V of the NVN2 DLSS host upscaler (taau.h), compiled with glslang -V --target-env vulkan1.3 -Os.
//
// kTaauComp: compute, local size 8 x 8 x 1, dispatch (ceil(out w / 8), ceil(out h / 8), 1).
//   Set 0: binding 0..4 COMBINED_IMAGE_SAMPLER (colour, depth, motion vectors, bias mask, history; texelFetch except the history, which is
//   filtered), binding 5 STORAGE_IMAGE rgba16f (the new history). Push constants: 104 bytes (TaauPush in taau.cpp).
// kTaauPrepComp: compute, local size 8 x 8 x 1, dispatch (ceil(in w / 8), ceil(in h / 8), 1).
//   Set 0: binding 0..2 COMBINED_IMAGE_SAMPLER (colour, depth, motion vectors), binding 3..5 STORAGE_IMAGE rgba16f, r32f, rg16f.
//   Push constants: 64 bytes (PrepPush in taau.cpp).
// kTaauOpaqueAlphaComp: compute, local size 8 x 8 x 1, dispatch (ceil(out w / 8), ceil(out h / 8), 1).
//   Set 0: binding 0 STORAGE_IMAGE rgba16f (read/write in place, sets alpha = 1.0). Push constants: 8 bytes (uvec2 size).
// kTaauUiMaskComp: compute, local size 8 x 8 x 1, dispatch (ceil(w / 8), ceil(h / 8), 1).
//   Set 0: binding 0..1 COMBINED_IMAGE_SAMPLER (final frame, HUD-less frame; texelFetch), binding 2 STORAGE_IMAGE rgba8 (the mask: alpha 1.0
//   where any channel differs by more than 1.5 / 255, else 0.0; rgb 0.0). Push constants: 8 bytes (uvec2 size).
// kTaauPaniniComp: compute, local size 8 x 8 x 1, dispatch (ceil(w / 8), ceil(h / 8), 1).
//   Set 0: binding 0 COMBINED_IMAGE_SAMPLER (the upscaler's result; texelFetch), binding 1 STORAGE_IMAGE without a format, write only (needs
//   shaderStorageImageWriteWithoutFormat). Push constants: 32 bytes (PaniniPush in taau.cpp).
"""


def compile_one(glslang, spirv_val, tmp, name, src):
    comp = os.path.join(tmp, name + ".comp")
    spv = os.path.join(tmp, name + ".spv")
    with open(comp, "w", newline="\n") as f:
        f.write(src)
    res = subprocess.run([glslang, "-V", "--target-env", "vulkan1.3", "-Os", "-o", spv, comp], capture_output=True, text=True)
    if res.returncode != 0:
        sys.stderr.write("glslang failed on %s:\n%s%s" % (name, res.stdout, res.stderr))
        sys.exit(1)
    data = open(spv, "rb").read()
    if len(data) % 4 or len(data) == 0:
        sys.stderr.write("%s: bad SPIR-V size\n" % name)
        sys.exit(1)
    if spirv_val:
        v = subprocess.run([spirv_val, "--target-env", "vulkan1.3", spv], capture_output=True, text=True)
        if v.returncode != 0:
            sys.stderr.write("spirv-val failed on %s:\n%s\n" % (name, v.stdout + v.stderr))
            sys.exit(1)
    return [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]


def main():
    glslang = find_glslang()
    spirv_val = find_spirv_val()
    with tempfile.TemporaryDirectory() as tmp:
        arrays = [("kTaauComp", compile_one(glslang, spirv_val, tmp, "taau", TAAU)),
                  ("kTaauPrepComp", compile_one(glslang, spirv_val, tmp, "taau_prep", PREP)),
                  ("kTaauOpaqueAlphaComp", compile_one(glslang, spirv_val, tmp, "taau_opaque_alpha", OPAQUE_ALPHA)),
                  ("kTaauUiMaskComp", compile_one(glslang, spirv_val, tmp, "taau_ui_mask", UI_MASK)),
                  ("kTaauPaniniComp", compile_one(glslang, spirv_val, tmp, "taau_panini", PANINI))]
    lines = [HEADER]
    for name, words in arrays:
        lines.append("static const uint32_t %s[] = {" % name)
        for i in range(0, len(words), 8):
            lines.append("    " + ", ".join("0x%08x" % w for w in words[i:i + 8]) + ",")
        lines.append("};")
    with open(out_path, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote %s (%s)%s" % (out_path, ", ".join("%s %d words" % (n, len(w)) for n, w in arrays),
                                "" if spirv_val else "; spirv-val not found, not validated"))


if __name__ == "__main__":
    main()
