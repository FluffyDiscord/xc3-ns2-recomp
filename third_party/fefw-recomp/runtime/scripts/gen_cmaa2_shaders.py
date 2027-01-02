# Compiles the compute shaders of the CMAA2 spatial anti-aliasing pass (src/gfx/extras/cmaa2.h) with glslang and writes
# src/gfx/extras/cmaa2_shaders.inc (uint32 arrays). The .inc is committed, so building the runtime does not need a shader compiler.
# Run: python -I scripts/gen_cmaa2_shaders.py   (exit 1 and no .inc written if a shader fails to compile or validate)
# glslang: the GLSLANG environment variable, else glslang / glslangValidator on PATH, else the Vulkan SDK's. spirv-val (SPIRV_VAL, the Vulkan
# SDK's or PATH) is run when it is found.
# The shaders are ported from jmars125's xc3-recomp PR #151 (runtime/shaders/cmaa2_*.comp, MIT, Copyright (c) 2026 Valiantsin Dzerakh; see
# THIRD_PARTY_NOTICES.md). Changes: the destination is rgba16f instead of rgba8, and the blend nodes keep half-float colour instead of unorm8,
# so colour above 1.0 survives.
import os, shutil, subprocess, sys, tempfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
out_path = os.path.join(root, "src", "gfx", "extras", "cmaa2_shaders.inc")
vulkan_sdk_bin = r"C:\VulkanSDK\1.4.363.0\Bin"


def find_glslang():
    if os.environ.get("GLSLANG"):
        return os.environ["GLSLANG"]
    for name in ("glslang", "glslangValidator"):
        found = shutil.which(name)
        if found:
            return found
    sdk = os.path.join(vulkan_sdk_bin, "glslangValidator.exe")
    if os.path.exists(sdk):
        return sdk
    sys.stderr.write("glslang not found (set GLSLANG)\n")
    sys.exit(1)


def find_spirv_val():
    if os.environ.get("SPIRV_VAL"):
        return os.environ["SPIRV_VAL"]
    sdk = os.path.join(vulkan_sdk_bin, "spirv-val.exe")
    if os.path.exists(sdk):
        return sdk
    return shutil.which("spirv-val")


CTRL = r"""
layout(std430, set = 0, binding = CTRL_BINDING) buffer Ctrl {
    uint proc_gx, proc_gy, proc_gz, shape_count;
    uint apply_gx, apply_gy, apply_gz, blend_count;
    uint head_count;
} ctrl;
"""


def ctrl(binding, readonly=False):
    return CTRL.replace("CTRL_BINDING", str(binding)).replace("buffer Ctrl", "readonly buffer Ctrl" if readonly else "buffer Ctrl")


# Pass 1: perceptual edge detection with local contrast adaptation, the unchanged copy into the destination, the head clear, and the list of
# shape candidates with the group count of pass 2's indirect dispatch.
EDGES = r"""
#version 450
layout(local_size_x = 16, local_size_y = 16) in;

layout(set = 0, binding = 0) uniform sampler2D u_src;
layout(set = 0, binding = 1, rgba16f) uniform writeonly image2D u_dst;
layout(set = 0, binding = 2, r8ui) uniform writeonly uimage2D u_edges;
layout(set = 0, binding = 3, r32ui) uniform writeonly uimage2D u_head;
""" + ctrl(4) + r"""
layout(std430, set = 0, binding = 5) writeonly buffer ShapeList {
    uint shapes[];
};

layout(push_constant) uniform PC {
    int w, h;
    uint max_shapes;
    float edge_thresh;
} pc;

// 20x20 colour tile covering group_origin + [-2, +17] in X and Y.
shared vec3 s_col[20][20];
// 17x17 right/bottom edge bits covering group_origin + [-1, +15] in X and Y.
shared uint s_rb[17][17];

float edge_diff(vec3 a, vec3 b) {
    vec3 d = abs(a - b);
    // Rec.601 luma difference plus half max-channel delta so isoluminant colour borders are caught too.
    return max(dot(d, vec3(0.299, 0.587, 0.114)), 0.5 * max(d.r, max(d.g, d.b)));
}

vec3 fetch_clamped(ivec2 p) {
    return texelFetch(u_src, clamp(p, ivec2(0), ivec2(pc.w - 1, pc.h - 1)), 0).rgb;
}

uint calc_rb(int sx, int sy) {
    const float LCA = 0.15;
    vec3 c  = s_col[sy][sx];
    vec3 l  = s_col[sy][sx - 1];
    vec3 r  = s_col[sy][sx + 1];
    vec3 rr = s_col[sy][sx + 2];
    vec3 t  = s_col[sy - 1][sx];
    vec3 tr = s_col[sy - 1][sx + 1];
    vec3 b  = s_col[sy + 1][sx];
    vec3 br = s_col[sy + 1][sx + 1];
    vec3 bl = s_col[sy + 1][sx - 1];
    vec3 bb = s_col[sy + 2][sx];

    float eR = edge_diff(c, r);
    float eB = edge_diff(c, b);
    float eL = edge_diff(c, l);
    float eT = edge_diff(c, t);

    float max_nb_R = max(max(eL, edge_diff(r, rr)), max(edge_diff(t, tr), edge_diff(b, br)));
    float max_nb_B = max(max(eT, edge_diff(b, bb)), max(edge_diff(l, bl), edge_diff(r, br)));

    uint bitR = (eR - max_nb_R * LCA > pc.edge_thresh) ? 1u : 0u;
    uint bitB = (eB - max_nb_B * LCA > pc.edge_thresh) ? 2u : 0u;
    return bitR | bitB;
}

void main() {
    if (gl_GlobalInvocationID.x == 0u && gl_GlobalInvocationID.y == 0u) {
        ctrl.proc_gy = 1u;
        ctrl.proc_gz = 1u;
        ctrl.apply_gy = 1u;
        ctrl.apply_gz = 1u;
    }
    ivec2 origin = ivec2(gl_WorkGroupID.xy) * 16;
    int lx = int(gl_LocalInvocationID.x);
    int ly = int(gl_LocalInvocationID.y);

    s_col[ly][lx] = fetch_clamped(origin + ivec2(lx - 2, ly - 2));
    if (lx < 4) s_col[ly][lx + 16] = fetch_clamped(origin + ivec2(lx + 14, ly - 2));
    if (ly < 4) s_col[ly + 16][lx] = fetch_clamped(origin + ivec2(lx - 2, ly + 14));
    if (lx < 4 && ly < 4) s_col[ly + 16][lx + 16] = fetch_clamped(origin + ivec2(lx + 14, ly + 14));
    barrier();

    s_rb[ly][lx] = calc_rb(lx + 1, ly + 1);
    if (lx == 0) s_rb[ly][16] = calc_rb(17, ly + 1);
    if (ly == 0) s_rb[16][lx] = calc_rb(lx + 1, 17);
    if (lx == 0 && ly == 0) s_rb[16][16] = calc_rb(17, 17);
    barrier();

    ivec2 p = origin + ivec2(lx, ly);
    if (p.x >= pc.w || p.y >= pc.h) return;

    uint c_rb = s_rb[ly + 1][lx + 1];
    uint right  = c_rb & 1u;
    uint bottom = (c_rb >> 1u) & 1u;
    uint left   = s_rb[ly + 1][lx] & 1u;
    uint top    = (s_rb[ly][lx + 1] >> 1u) & 1u;
    uint edges  = right | (bottom << 1u) | (left << 2u) | (top << 3u);

    imageStore(u_dst, p, vec4(s_col[ly + 2][lx + 2], 1.0));
    imageStore(u_edges, p, uvec4(edges, 0u, 0u, 0u));
    imageStore(u_head, p, uvec4(0xffffffffu, 0u, 0u, 0u));

    bool is_cand = ((edges & 0x5u) != 0u) && ((edges & 0xAu) != 0u);
    if (is_cand && p.x >= 1 && p.y >= 1 && p.x < pc.w - 1 && p.y < pc.h - 1) {
        uint idx = atomicAdd(ctrl.shape_count, 1u);
        if (idx < pc.max_shapes) {
            shapes[idx] = (uint(p.x) << 16u) | uint(p.y);
            if ((idx & 63u) == 0u) atomicAdd(ctrl.proc_gx, 1u);
        }
    }
}
"""

# Pass 2: the candidates are searched for symmetrical Z-shapes (up to 16 pixels per arm) and conservative L-shape corners; the blended colours
# go to a lock-free per-pixel list (u_head: the newest node of the pixel, nodes: colour and the next node).
PROCESS = r"""
#version 450
layout(local_size_x = 64, local_size_y = 1) in;

layout(set = 0, binding = 0) uniform sampler2D u_src;
layout(set = 0, binding = 1) uniform usampler2D u_edges;
layout(set = 0, binding = 2, r32ui) uniform coherent uimage2D u_head;
""" + ctrl(3) + r"""
layout(std430, set = 0, binding = 4) readonly buffer ShapeList {
    uint shapes[];
};

layout(std430, set = 0, binding = 5) writeonly buffer HeadList {
    uint head_coords[];
};

layout(std430, set = 0, binding = 6) writeonly buffer BlendNodes {
    uvec4 nodes[];   // packHalf2x16(rg), packHalf2x16(b, 0), next node, unused
};

layout(push_constant) uniform PC {
    int w, h;
    uint max_heads;
    uint max_blends;
} pc;

const uint E_R = 1u;
const uint E_B = 2u;
const uint E_L = 4u;
const uint E_T = 8u;
const int MAX_Z_ARM = 16;

uint get_edges(ivec2 p) {
    if (p.x < 0 || p.y < 0 || p.x >= pc.w || p.y >= pc.h) return 0u;
    return texelFetch(u_edges, p, 0).r;
}

vec3 get_col(ivec2 p) {
    return texelFetch(u_src, clamp(p, ivec2(0), ivec2(pc.w - 1, pc.h - 1)), 0).rgb;
}

void store_blend(ivec2 pos, vec3 col) {
    if (pos.x < 0 || pos.y < 0 || pos.x >= pc.w || pos.y >= pc.h) return;
    uint nidx = atomicAdd(ctrl.blend_count, 1u);
    if (nidx >= pc.max_blends) return;
    uint prev = imageAtomicExchange(u_head, pos, nidx);
    vec3 c = clamp(col, vec3(0.0), vec3(65000.0));
    nodes[nidx] = uvec4(packHalf2x16(c.rg), packHalf2x16(vec2(c.b, 0.0)), prev, 0u);
    if (prev == 0xffffffffu) {
        uint hidx = atomicAdd(ctrl.head_count, 1u);
        if (hidx < pc.max_heads) {
            head_coords[hidx] = (uint(pos.x) << 16u) | uint(pos.y);
            if ((hidx & 63u) == 0u) atomicAdd(ctrl.apply_gx, 1u);
        }
    }
}

bool valid_z(int a, int b) {
    int total = a + b;
    int mn = min(a, b);
    int mx = max(a, b);
    return mn >= 1 && total >= 4 && mx <= mn * 2 + 1;
}

void blend_z_arm(ivec2 start, ivec2 step_dir, ivec2 nb_off, int len) {
    float flen = float(len);
    for (int i = 0; i < len; i++) {
        ivec2 q = start + step_dir * i;
        float w = 0.5 * (1.0 - (float(i) + 0.5) / flen);
        vec3 c0 = get_col(q);
        vec3 c1 = get_col(q + nb_off);
        store_blend(q, mix(c0, c1, w));
    }
}

bool try_horizontal_z(ivec2 p, uint e, uint eL) {
    if ((e & E_L) == 0u) return false;
    int norm_l = 0, norm_r = 0;
    if ((e & E_T) != 0u && (eL & E_B) != 0u) {
        for (int i = 0; i < MAX_Z_ARM; i++) {
            uint qe = get_edges(p + ivec2(i, 0));
            if ((qe & E_T) == 0u || (i > 0 && (qe & E_L) != 0u)) break;
            norm_r++;
        }
        for (int i = 0; i < MAX_Z_ARM; i++) {
            uint qe = get_edges(p + ivec2(-1 - i, 0));
            if ((qe & E_B) == 0u || (i > 0 && (qe & E_R) != 0u)) break;
            norm_l++;
        }
    }
    int inv_l = 0, inv_r = 0;
    if ((e & E_B) != 0u && (eL & E_T) != 0u) {
        for (int i = 0; i < MAX_Z_ARM; i++) {
            uint qe = get_edges(p + ivec2(i, 0));
            if ((qe & E_B) == 0u || (i > 0 && (qe & E_L) != 0u)) break;
            inv_r++;
        }
        for (int i = 0; i < MAX_Z_ARM; i++) {
            uint qe = get_edges(p + ivec2(-1 - i, 0));
            if ((qe & E_T) == 0u || (i > 0 && (qe & E_R) != 0u)) break;
            inv_l++;
        }
    }
    bool norm_ok = valid_z(norm_l, norm_r);
    bool inv_ok  = valid_z(inv_l, inv_r);
    if (!norm_ok && !inv_ok) return false;
    if (norm_ok && (!inv_ok || (norm_l + norm_r) >= (inv_l + inv_r))) {
        blend_z_arm(p, ivec2(1, 0), ivec2(0, -1), norm_r);
        blend_z_arm(p + ivec2(-1, 0), ivec2(-1, 0), ivec2(0, 1), norm_l);
    } else {
        blend_z_arm(p, ivec2(1, 0), ivec2(0, 1), inv_r);
        blend_z_arm(p + ivec2(-1, 0), ivec2(-1, 0), ivec2(0, -1), inv_l);
    }
    return true;
}

bool try_vertical_z(ivec2 p, uint e, uint eT) {
    if ((e & E_T) == 0u) return false;
    int norm_u = 0, norm_d = 0;
    if ((e & E_L) != 0u && (eT & E_R) != 0u) {
        for (int i = 0; i < MAX_Z_ARM; i++) {
            uint qe = get_edges(p + ivec2(0, i));
            if ((qe & E_L) == 0u || (i > 0 && (qe & E_T) != 0u)) break;
            norm_d++;
        }
        for (int i = 0; i < MAX_Z_ARM; i++) {
            uint qe = get_edges(p + ivec2(0, -1 - i));
            if ((qe & E_R) == 0u || (i > 0 && (qe & E_B) != 0u)) break;
            norm_u++;
        }
    }
    int inv_u = 0, inv_d = 0;
    if ((e & E_R) != 0u && (eT & E_L) != 0u) {
        for (int i = 0; i < MAX_Z_ARM; i++) {
            uint qe = get_edges(p + ivec2(0, i));
            if ((qe & E_R) == 0u || (i > 0 && (qe & E_T) != 0u)) break;
            inv_d++;
        }
        for (int i = 0; i < MAX_Z_ARM; i++) {
            uint qe = get_edges(p + ivec2(0, -1 - i));
            if ((qe & E_L) == 0u || (i > 0 && (qe & E_B) != 0u)) break;
            inv_u++;
        }
    }
    bool norm_ok = valid_z(norm_u, norm_d);
    bool inv_ok  = valid_z(inv_u, inv_d);
    if (!norm_ok && !inv_ok) return false;
    if (norm_ok && (!inv_ok || (norm_u + norm_d) >= (inv_u + inv_d))) {
        blend_z_arm(p, ivec2(0, 1), ivec2(-1, 0), norm_d);
        blend_z_arm(p + ivec2(0, -1), ivec2(0, -1), ivec2(1, 0), norm_u);
    } else {
        blend_z_arm(p, ivec2(0, 1), ivec2(1, 0), inv_d);
        blend_z_arm(p + ivec2(0, -1), ivec2(0, -1), ivec2(-1, 0), inv_u);
    }
    return true;
}

void main() {
    uint sidx = gl_GlobalInvocationID.x;
    if (sidx >= ctrl.shape_count) return;
    uint packed = shapes[sidx];
    ivec2 p = ivec2(int(packed >> 16u), int(packed & 0xffffu));

    uint e  = get_edges(p);
    uint eL = get_edges(p + ivec2(-1, 0));
    uint eR = get_edges(p + ivec2(1, 0));
    uint eT = get_edges(p + ivec2(0, -1));
    uint eB = get_edges(p + ivec2(0, 1));

    bool did_z = try_horizontal_z(p, e, eL);
    did_z = try_vertical_z(p, e, eT) || did_z;
    if (did_z) return;

    // Conservative simple-shape L-corner blending when no Z-shape matched at this pixel.
    int n_edges = bitCount(e);
    if (n_edges != 2) return;   // leave 3-sided line tips and 4-sided 1-px highlights untouched

    float wR = 0.0, wB = 0.0, wL = 0.0, wT = 0.0;
    if ((e & (E_T | E_L)) == (E_T | E_L)) {
        bool ch = (eR & E_T) != 0u, cv = (eB & E_L) != 0u;
        wT = ch ? (cv ? 0.125 : 0.20) : 0.08;
        wL = cv ? (ch ? 0.125 : 0.20) : 0.08;
    } else if ((e & (E_T | E_R)) == (E_T | E_R)) {
        bool ch = (eL & E_T) != 0u, cv = (eB & E_R) != 0u;
        wT = ch ? (cv ? 0.125 : 0.20) : 0.08;
        wR = cv ? (ch ? 0.125 : 0.20) : 0.08;
    } else if ((e & (E_B | E_L)) == (E_B | E_L)) {
        bool ch = (eR & E_B) != 0u, cv = (eT & E_L) != 0u;
        wB = ch ? (cv ? 0.125 : 0.20) : 0.08;
        wL = cv ? (ch ? 0.125 : 0.20) : 0.08;
    } else if ((e & (E_B | E_R)) == (E_B | E_R)) {
        bool ch = (eL & E_B) != 0u, cv = (eT & E_R) != 0u;
        wB = ch ? (cv ? 0.125 : 0.20) : 0.08;
        wR = cv ? (ch ? 0.125 : 0.20) : 0.08;
    }

    float wsum = wR + wB + wL + wT;
    if (wsum > 0.0) {
        vec3 c = get_col(p) * (1.0 - wsum);
        if (wR > 0.0) c += get_col(p + ivec2(1, 0)) * wR;
        if (wB > 0.0) c += get_col(p + ivec2(0, 1)) * wB;
        if (wL > 0.0) c += get_col(p + ivec2(-1, 0)) * wL;
        if (wT > 0.0) c += get_col(p + ivec2(0, -1)) * wT;
        store_blend(p, c);
    }
}
"""

# Pass 3: each pixel with a blend list gets the mean of its blended colours (at most 16).
APPLY = r"""
#version 450
layout(local_size_x = 64, local_size_y = 1) in;

layout(set = 0, binding = 0, rgba16f) uniform writeonly image2D u_dst;
layout(set = 0, binding = 1, r32ui) uniform readonly uimage2D u_head;
""" + ctrl(2, readonly=True) + r"""
layout(std430, set = 0, binding = 3) readonly buffer HeadList {
    uint head_coords[];
};

layout(std430, set = 0, binding = 4) readonly buffer BlendNodes {
    uvec4 nodes[];
};

void main() {
    uint hidx = gl_GlobalInvocationID.x;
    if (hidx >= ctrl.head_count) return;
    uint packed = head_coords[hidx];
    ivec2 pos = ivec2(int(packed >> 16u), int(packed & 0xffffu));

    uint idx = imageLoad(u_head, pos).r;
    vec3 sum = vec3(0.0);
    int count = 0;
    while (idx != 0xffffffffu && count < 16) {
        uvec4 node = nodes[idx];
        sum += vec3(unpackHalf2x16(node.x), unpackHalf2x16(node.y).x);
        idx = node.z;
        count++;
    }
    if (count > 0)
        imageStore(u_dst, pos, vec4(sum / float(count), 1.0));
}
"""

HEADER = """// GENERATED by scripts/gen_cmaa2_shaders.py: do not edit
// SPIR-V of the CMAA2 spatial anti-aliasing pass (cmaa2.h), compiled with glslang -V --target-env vulkan1.3 -Os. Ported from jmars125's
// xc3-recomp PR #151 (MIT, Copyright (c) 2026 Valiantsin Dzerakh; see THIRD_PARTY_NOTICES.md).
//
// Ctrl buffer (36 bytes, zeroed before pass 1): proc_gx/gy/gz, shape_count, apply_gx/gy/gz, blend_count, head_count. Offset 0 is pass 2's
// indirect dispatch, offset 16 pass 3's.
// kCmaa2EdgesComp: compute, local size 16 x 16 x 1, dispatch (ceil(w / 16), ceil(h / 16), 1).
//   Set 0: binding 0 COMBINED_IMAGE_SAMPLER (source), 1..3 STORAGE_IMAGE rgba16f (destination), r8ui (edges), r32ui (list heads),
//   4..5 STORAGE_BUFFER (ctrl, shapes). Push constants: 16 bytes (int w, h; uint max_shapes; float edge_thresh).
// kCmaa2ProcessComp: compute, local size 64 x 1 x 1, indirect dispatch at ctrl offset 0.
//   Set 0: binding 0..1 COMBINED_IMAGE_SAMPLER (source, edges), 2 STORAGE_IMAGE r32ui (list heads), 3..6 STORAGE_BUFFER (ctrl, shapes,
//   head coordinates, blend nodes of 16 bytes). Push constants: 16 bytes (int w, h; uint max_heads, max_blends).
// kCmaa2ApplyComp: compute, local size 64 x 1 x 1, indirect dispatch at ctrl offset 16.
//   Set 0: binding 0..1 STORAGE_IMAGE rgba16f (destination), r32ui (list heads), 2..4 STORAGE_BUFFER (ctrl, head coordinates, blend nodes).
//   No push constants.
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
        arrays = [("kCmaa2EdgesComp", compile_one(glslang, spirv_val, tmp, "cmaa2_edges", EDGES)),
                  ("kCmaa2ProcessComp", compile_one(glslang, spirv_val, tmp, "cmaa2_process", PROCESS)),
                  ("kCmaa2ApplyComp", compile_one(glslang, spirv_val, tmp, "cmaa2_apply", APPLY))]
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
