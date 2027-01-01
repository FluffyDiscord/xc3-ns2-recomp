// SPDX-License-Identifier: GPL-3.0-or-later
// HDR patch of XC3's tone map: the highlights from the scene (hdr_tonemap_patch.h, spirv_hdr_tonemap_scene).
#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "extras/hdr_tonemap_patch.h"

namespace nxrt::extras {
namespace {

enum : uint32_t {
    kOpExtInstImport = 11, kOpExtInst = 12, kOpEntryPoint = 15, kOpTypeInt = 21, kOpTypeFloat = 22, kOpTypeVector = 23, kOpTypeImage = 25,
    kOpTypeSampledImage = 27, kOpTypePointer = 32, kOpConstant = 43, kOpFunction = 54, kOpFunctionEnd = 56, kOpVariable = 59, kOpLoad = 61,
    kOpStore = 62, kOpAccessChain = 65, kOpDecorate = 71, kOpCompositeConstruct = 80, kOpImageSampleImplicitLod = 87, kOpFAdd = 129, kOpFSub = 131,
    kOpFMul = 133, kOpFDiv = 136, kOpVectorTimesScalar = 142, kOpCompositeExtract = 81, kOpLabel = 248, kOpReturn = 253,
    kGlslFract = 10, kGlslPow = 26, kGlslExp2 = 29, kGlslLog2 = 30, kGlslFMin = 37, kGlslFMax = 40, kGlslFClamp = 43, kGlslFma = 50,
    kExecFragment = 4, kDim3D = 2, kDecBuiltIn = 11, kDecLocation = 30, kBuiltInFragCoord = 15, kScInput = 1, kScOutput = 3,
};

struct Inst {
    size_t pos;
    uint32_t op, len;
};

uint32_t float_bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

}  // namespace

bool spirv_hdr_tonemap_scene(const std::vector<uint32_t>& in, std::vector<uint32_t>& out, SceneToneMapPatch patch) {
    if (in.size() < 8 || in[0] != 0x07230203u) return false;
    if (!patch.highlights && !patch.deband) return false;
    std::vector<Inst> insts;
    std::unordered_map<uint32_t, size_t> def;   // result id -> instruction (the kinds the match follows)
    for (size_t i = 5; i < in.size();) {
        const uint32_t op = in[i] & 0xffff, len = in[i] >> 16;
        if (len == 0 || i + len > in.size()) return false;
        insts.push_back({i, op, len});
        if ((op == kOpTypeImage || op == kOpTypeSampledImage) && len >= 2) def[in[i + 1]] = insts.size() - 1;
        if ((op == kOpLoad || op == kOpExtInst || op == kOpCompositeConstruct || op == kOpFMul) && len >= 3) def[in[i + 2]] = insts.size() - 1;
        i += len;
    }
    auto get = [&](uint32_t id) -> const Inst* {
        auto it = def.find(id);
        return it == def.end() ? nullptr : &insts[it->second];
    };

    uint32_t glsl = 0, entry = 0, t_float = 0, t_int = 0, t_v4 = 0, c0 = 0, c1 = 0;
    size_t entry_inst = SIZE_MAX;
    for (size_t k = 0; k < insts.size(); ++k) {
        const uint32_t* w = &in[insts[k].pos];
        if (insts[k].op == kOpEntryPoint && insts[k].len >= 3 && w[1] == kExecFragment) { entry = w[2]; entry_inst = k; }
        if (insts[k].op == kOpExtInstImport && insts[k].len >= 5 && std::memcmp(&w[2], "GLSL.std.450", 12) == 0) glsl = w[1];
        if (insts[k].op == kOpTypeFloat && insts[k].len == 3 && w[2] == 32) t_float = w[1];
    }
    if (!entry || !glsl || !t_float) return false;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.pos];
        if (n.op == kOpTypeInt && n.len == 4 && w[2] == 32 && w[3] == 1) t_int = w[1];
        if (n.op == kOpTypeVector && n.len == 4 && w[2] == t_float && w[3] == 4) t_v4 = w[1];
        if (n.op == kOpConstant && n.len == 4 && w[1] == t_float && w[3] == float_bits(0.0f) && !c0) c0 = w[2];
        if (n.op == kOpConstant && n.len == 4 && w[1] == t_float && w[3] == float_bits(1.0f) && !c1) c1 = w[2];
    }
    if (!t_int || !t_v4 || !c0 || !c1) return false;

    size_t fn_begin = SIZE_MAX, fn_end = SIZE_MAX;
    std::unordered_map<uint32_t, uint32_t> stored;   // Function variable -> the one value stored to it (0: stored more than once)
    for (size_t k = 0; k < insts.size(); ++k) {
        const Inst& n = insts[k];
        const uint32_t* w = &in[n.pos];
        if (n.op == kOpFunction && n.len >= 3 && w[2] == entry) fn_begin = k;
        if (n.op == kOpFunctionEnd && fn_begin != SIZE_MAX && fn_end == SIZE_MAX) fn_end = k;
        if (n.op == kOpStore && n.len == 3) {
            auto [it, fresh] = stored.try_emplace(w[1], w[2]);
            if (!fresh) it->second = 0;
        }
    }
    if (fn_begin == SIZE_MAX || fn_end == SIZE_MAX) return false;
    // through a Function variable written once: the value stored
    auto resolve = [&](uint32_t id) {
        for (int i = 0; i < 4; ++i) {
            const Inst* d = get(id);
            if (!d || d->op != kOpLoad) break;
            auto it = stored.find(in[d->pos + 3]);
            if (it == stored.end() || !it->second) break;
            id = it->second;
        }
        return id;
    };
    auto glsl_op = [&](uint32_t id, uint32_t fn, uint32_t len) -> const Inst* {
        const Inst* d = get(resolve(id));
        return d && d->op == kOpExtInst && d->len == len && in[d->pos + 3] == glsl && in[d->pos + 4] == fn ? d : nullptr;
    };

    // two coordinates built from the same three values (each read back through its variable)
    auto same_coord = [&](uint32_t a, uint32_t b) {
        if (a == b) return true;
        const Inst* x = get(a);
        const Inst* y = get(b);
        if (!x || !y || x->op != kOpCompositeConstruct || y->op != kOpCompositeConstruct || x->len != y->len) return false;
        for (uint32_t i = 3; i < x->len; ++i)
            if (resolve(in[x->pos + i]) != resolve(in[y->pos + i])) return false;
        return true;
    };
    // one or two 3D samples (the grading volumes; two are blended by depth) at one coordinate: three Fma(Fma(sel, d, shaped), scale, bias)
    int n3d = 0;
    uint32_t coord = 0;
    std::vector<size_t> volume_samples;
    for (size_t k = 0; k < insts.size(); ++k) {
        const Inst& n = insts[k];
        if (n.op != kOpImageSampleImplicitLod || n.len < 5) continue;
        const Inst* si = get(in[n.pos + 3]);
        const Inst* sty = si && si->op == kOpLoad ? get(in[si->pos + 1]) : nullptr;
        const Inst* img = sty && sty->op == kOpTypeSampledImage ? get(in[sty->pos + 2]) : nullptr;
        if (!img || img->op != kOpTypeImage || in[img->pos + 3] != kDim3D) continue;
        volume_samples.push_back(k);
        if (n3d++ == 0) {
            coord = in[n.pos + 4];
        } else if (!same_coord(in[n.pos + 4], coord)) {
            return false;
        }
    }
    if (n3d < 1 || n3d > 2) return false;
    const Inst* cc = get(coord);
    if (!cc || cc->op != kOpCompositeConstruct || cc->len != 6) return false;
    // each component back to the shaper: Exp2(Log2(FClamp(x * exposure, 0, 1)) * exponent), x the scene channel
    std::vector<size_t> clamps;
    struct Channel { uint32_t exposed, offset_a, offset_b; } channels[3] = {};   // the scene channel times the exposure; the inner Fma's product
    uint32_t lut_scale = 0, lut_bias = 0, shaper_exp = 0;
    for (int c = 0; c < 3; ++c) {
        const Inst* f = glsl_op(in[cc->pos + 3 + c], kGlslFma, 8);
        // XC3 Switch 1 wraps Exp2 in an inner Fma(sel, d, Exp2(...)); XC3 Switch 2 Edition 3.0.0 feeds Exp2 directly into the LUT Fma.
        const Inst* inner = f ? glsl_op(in[f->pos + 5], kGlslFma, 8) : nullptr;
        const Inst* ex = inner ? glsl_op(in[inner->pos + 7], kGlslExp2, 6)
                               : (f ? glsl_op(in[f->pos + 5], kGlslExp2, 6) : nullptr);
        const Inst* ml = ex ? get(resolve(in[ex->pos + 5])) : nullptr;
        if (!ml || ml->op != kOpFMul || ml->len != 5) return false;
        const Inst* lg = glsl_op(in[ml->pos + 3], kGlslLog2, 6);
        const uint32_t e = lg ? in[ml->pos + 4] : in[ml->pos + 3];
        if (!lg) lg = glsl_op(in[ml->pos + 4], kGlslLog2, 6);
        const Inst* cl = lg ? glsl_op(in[lg->pos + 5], kGlslFClamp, 8) : nullptr;
        if (!cl || in[cl->pos + 6] != c0 || in[cl->pos + 7] != c1) return false;
        const Inst* x = get(resolve(in[cl->pos + 5]));
        if (!x || x->op != kOpFMul) return false;
        const size_t k = static_cast<size_t>(cl - insts.data());
        if (k < fn_begin || k > fn_end) return false;
        clamps.push_back(k);
        channels[c] = {in[cl->pos + 5], inner ? in[inner->pos + 5] : 0, inner ? in[inner->pos + 6] : 0};
        if (c == 0) { lut_scale = in[f->pos + 6]; lut_bias = in[f->pos + 7]; shaper_exp = e; }
    }
    if (clamps[0] == clamps[1] || clamps[1] == clamps[2] || clamps[0] == clamps[2]) return false;
    // one block: the values above are read again at the end of the entry function
    uint32_t t_v3 = 0;
    int labels = 0;
    for (size_t k = 0; k < insts.size(); ++k) {
        const uint32_t* w = &in[insts[k].pos];
        if (insts[k].op == kOpTypeVector && insts[k].len == 4 && w[2] == t_float && w[3] == 3) t_v3 = w[1];
        if (insts[k].op == kOpLabel && k > fn_begin && k < fn_end) ++labels;
    }
    if (labels != 1 || !t_v3) return false;
    for (size_t clamp : clamps)
        if (clamp > volume_samples.front()) return false;
    // the fade variants clamp again after the volumes: FClamp(Fma(added light, exposure, graded), 0, 1)
    struct Fade { uint32_t graded, exposure, white; };   // white: the light a fade to white adds; the rest of the added light is the scene's own
    std::unordered_map<size_t, Fade> fade_clamps;
    for (size_t k = volume_samples.front(); k < fn_end; ++k) {
        const uint32_t* w = &in[insts[k].pos];
        const bool is_unit_clamp = insts[k].op == kOpExtInst && insts[k].len == 8 && w[3] == glsl && w[4] == kGlslFClamp && w[6] == c0 && w[7] == c1;
        const Inst* sum = is_unit_clamp ? glsl_op(w[5], kGlslFma, 8) : nullptr;
        const Inst* added = sum ? glsl_op(in[sum->pos + 5], kGlslFma, 8) : nullptr;
        const bool adds_to_graded = added && glsl_op(in[sum->pos + 7], kGlslExp2, 6);
        if (adds_to_graded) fade_clamps[k] = {in[sum->pos + 7], in[sum->pos + 6], in[added->pos + 7]};
    }

    // the output: an Output vec4 at Location 0, written per component through Output float pointers
    std::unordered_map<uint32_t, uint32_t> location, int_value;
    uint32_t p_out_v4 = 0, p_out_f = 0, out_var = 0;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.pos];
        if (n.op == kOpDecorate && n.len == 4 && w[2] == kDecLocation) location[w[1]] = w[3];
        if (n.op == kOpConstant && n.len == 4 && w[1] == t_int) int_value[w[2]] = w[3];
        if (n.op == kOpTypePointer && n.len == 4 && w[2] == kScOutput && w[3] == t_v4) p_out_v4 = w[1];
        if (n.op == kOpTypePointer && n.len == 4 && w[2] == kScOutput && w[3] == t_float) p_out_f = w[1];
    }
    if (!p_out_v4 || !p_out_f) return false;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.pos];
        if (n.op == kOpVariable && n.len >= 4 && w[1] == p_out_v4 && w[3] == kScOutput && location.count(w[2]) && location[w[2]] == 0) out_var = w[2];
    }
    if (!out_var) return false;
    uint32_t idx[3] = {0, 0, 0}, alpha_ptr = 0;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.pos];
        if (n.op != kOpAccessChain || n.len != 5 || w[1] != p_out_f || w[3] != out_var) continue;
        auto it = int_value.find(w[4]);
        if (it != int_value.end() && it->second < 3) idx[it->second] = w[4];
        if (it != int_value.end() && it->second == 3) alpha_ptr = w[2];
    }
    if (!idx[0] || !idx[1] || !idx[2] || !alpha_ptr) return false;
    // an opaque pass: alpha is written as 1.0 (a blended effect that grades through a LUT is left alone)
    bool alpha_one = false;
    for (const Inst& n : insts)
        if (n.op == kOpStore && n.len == 3 && in[n.pos + 1] == alpha_ptr) alpha_one = in[n.pos + 2] == c1;
    if (!alpha_one) return false;
    size_t first_fn = SIZE_MAX, first_decorate = SIZE_MAX;
    for (size_t k = 0; k < insts.size(); ++k) {
        if (insts[k].op == kOpFunction && first_fn == SIZE_MAX) first_fn = k;
        if (insts[k].op == kOpDecorate && first_decorate == SIZE_MAX) first_decorate = k;
    }
    // deband: the pixel position, from the module's FragCoord input or a new one
    uint32_t frag_coord = 0;
    for (const Inst& n : insts) {
        const uint32_t* w = &in[n.pos];
        if (n.op == kOpDecorate && n.len == 4 && w[2] == kDecBuiltIn && w[3] == kBuiltInFragCoord) frag_coord = w[1];
    }

    // new ids
    uint32_t bound = in[3];
    const uint32_t over = bound++, graded_coord = bound++, cBrightest = bound++;
    uint32_t gain = 0;
    const bool new_frag_coord = patch.deband && !frag_coord;
    const uint32_t p_in_v4 = new_frag_coord ? bound++ : 0;
    if (new_frag_coord) frag_coord = bound++;
    // interleaved gradient noise: fract(52.98 * fract(dot(p, (0.0671, 0.00584)))), twice (the second at p + (17, 31)) for a triangular sum
    const uint32_t cIgnX = bound++, cIgnY = bound++, cIgnZ = bound++, cIgnOffset = bound++, cSteps = bound++, cStep = bound++;
    const uint32_t cEncode = bound++, cDecode = bound++;
    const struct { uint32_t id; float v; } noise_consts[] = {{cIgnX, 0.06711056f}, {cIgnY, 0.00583715f}, {cIgnZ, 52.9829189f},
                                                             {cIgnOffset, 17.0f * 0.06711056f + 31.0f * 0.00583715f}, {cSteps, 255.0f},
                                                             {cStep, 1.0f / 255.0f}, {cEncode, 1.0f / 2.2f}, {cDecode, 2.2f}};

    out.clear();
    out.reserve(in.size() + 220);
    out.insert(out.end(), in.begin(), in.begin() + 5);
    auto emit = [&](std::initializer_list<uint32_t> words, uint32_t op) {
        out.push_back((static_cast<uint32_t>(words.size() + 1) << 16) | op);
        out.insert(out.end(), words.begin(), words.end());
    };
    auto ext = [&](uint32_t res, uint32_t fn, std::initializer_list<uint32_t> args) {
        out.push_back((static_cast<uint32_t>(5 + args.size()) << 16) | kOpExtInst);
        out.push_back(t_float);
        out.push_back(res);
        out.push_back(glsl);
        out.push_back(fn);
        out.insert(out.end(), args.begin(), args.end());
    };
    // one 8-bit step of triangular noise on each written channel, scaled down to none at 0 and at 1 and above (black, white and highlights
    // stay). The step is one of the 8-bit picture the window shows.
    auto emit_deband = [&] {
        const uint32_t pos = bound++, x = bound++, y = bound++, xs = bound++, dot = bound++, dot2 = bound++;
        emit({t_v4, pos, frag_coord}, kOpLoad);
        emit({t_float, x, pos, 0}, kOpCompositeExtract);
        emit({t_float, y, pos, 1}, kOpCompositeExtract);
        emit({t_float, xs, x, cIgnX}, kOpFMul);
        ext(dot, kGlslFma, {y, cIgnY, xs});
        emit({t_float, dot2, dot, cIgnOffset}, kOpFAdd);
        auto ign = [&](uint32_t d) {
            const uint32_t f = bound++, s = bound++, r = bound++;
            ext(f, kGlslFract, {d});
            emit({t_float, s, f, cIgnZ}, kOpFMul);
            ext(r, kGlslFract, {s});
            return r;
        };
        const uint32_t n1 = ign(dot), n2 = ign(dot2), sum = bound++, noise = bound++;
        emit({t_float, sum, n1, n2}, kOpFAdd);
        emit({t_float, noise, sum, c1}, kOpFSub);
        for (int c = 0; c < 3; ++c) {
            const uint32_t ptr = bound++, lin = bound++, pos = bound++, col = bound++, inv = bound++, edge = bound++, steps = bound++,
                           room = bound++, d = bound++, dithered = bound++, res = bound++;
            emit({p_out_f, ptr, out_var, idx[c]}, kOpAccessChain);
            emit({t_float, lin, ptr}, kOpLoad);
            ext(pos, kGlslFMax, {lin, c0});
            ext(col, kGlslPow, {pos, cEncode});
            emit({t_float, inv, c1, col}, kOpFSub);
            ext(edge, kGlslFMin, {col, inv});
            emit({t_float, steps, edge, cSteps}, kOpFMul);
            ext(room, kGlslFClamp, {steps, c0, c1});
            emit({t_float, d, room, noise}, kOpFMul);
            ext(dithered, kGlslFma, {d, cStep, col});
            ext(res, kGlslPow, {dithered, cDecode});
            emit({ptr, res}, kOpStore);
        }
    };
    std::vector<uint32_t> interface_add;
    if (patch.deband) {   // an Input is listed in every version: a FragCoord the module declares but never read may be missing there
        const Inst& entry = insts[entry_inst];
        size_t operand = entry.pos + 3;   // past the execution model and the function: the name, then the interface
        while (operand < entry.pos + entry.len && (in[operand] >> 24) != 0) ++operand;
        const auto listed = std::find(in.begin() + static_cast<std::ptrdiff_t>(operand + 1),
                                      in.begin() + static_cast<std::ptrdiff_t>(entry.pos + entry.len), frag_coord);
        if (new_frag_coord || listed == in.begin() + static_cast<std::ptrdiff_t>(entry.pos + entry.len)) interface_add.push_back(frag_coord);
    }
    for (size_t k = 0; k < insts.size(); ++k) {
        const Inst& n = insts[k];
        const auto copy = [&] { out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(n.pos), in.begin() + static_cast<std::ptrdiff_t>(n.pos + n.len)); };
        if (k == entry_inst && !interface_add.empty()) {
            out.push_back(((n.len + static_cast<uint32_t>(interface_add.size())) << 16) | n.op);
            out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(n.pos + 1), in.begin() + static_cast<std::ptrdiff_t>(n.pos + n.len));
            out.insert(out.end(), interface_add.begin(), interface_add.end());
            continue;
        }
        if (k == first_decorate && new_frag_coord) emit({frag_coord, kDecBuiltIn, kBuiltInFragCoord}, kOpDecorate);
        if (k == first_fn) {   // globals: the brightest light kept (a white level of 0 gives infinity), the noise's constants and input
            if (patch.highlights) emit({t_float, cBrightest, float_bits(1024.0f)}, kOpConstant);
            if (patch.deband) {
                for (const auto& c : noise_consts) emit({t_float, c.id, float_bits(c.v)}, kOpConstant);
                if (new_frag_coord) {
                    emit({p_in_v4, kScInput, t_v4}, kOpTypePointer);
                    emit({p_in_v4, frag_coord, kScInput}, kOpVariable);
                }
            }
        }
        if (n.op == kOpReturn && k > fn_begin && k < fn_end && patch.deband) emit_deband();
        if (!patch.highlights) {
            copy();
            continue;
        }
        if (k == volume_samples.front()) {
            // over = the largest scene channel, at least 1 (the game's white). The volumes are read at the colour divided by it, so they grade
            // the hue the scene has instead of three clipped channels.
            const uint32_t red_green = bound++, largest = bound++, inverse = bound++;
            ext(red_green, kGlslFMax, {channels[0].exposed, channels[1].exposed});
            ext(largest, kGlslFMax, {red_green, channels[2].exposed});
            ext(over, kGlslFClamp, {largest, c1, cBrightest});
            emit({t_float, inverse, c1, over}, kOpFDiv);
            const auto shape = [&](uint32_t value) {
                const uint32_t log = bound++, scaled = bound++, shaped = bound++;
                ext(log, kGlslLog2, {value});
                emit({t_float, scaled, log, shaper_exp}, kOpFMul);
                ext(shaped, kGlslExp2, {scaled});
                return shaped;
            };
            uint32_t parts[3];
            for (int c = 0; c < 3; ++c) {
                const uint32_t scaled = bound++, clamped = bound++;
                emit({t_float, scaled, channels[c].exposed, inverse}, kOpFMul);
                ext(clamped, kGlslFClamp, {scaled, c0, c1});
                uint32_t shaped = shape(clamped);
                if (channels[c].offset_a) {
                    const uint32_t moved = bound++;
                    ext(moved, kGlslFma, {channels[c].offset_a, channels[c].offset_b, shaped});
                    shaped = moved;
                }
                parts[c] = bound++;
                ext(parts[c], kGlslFma, {shaped, lut_scale, lut_bias});
            }
            emit({t_v3, graded_coord, parts[0], parts[1], parts[2]}, kOpCompositeConstruct);
            gain = shape(over);
        }
        const bool is_volume_sample = std::find(volume_samples.begin(), volume_samples.end(), k) != volume_samples.end();
        if (is_volume_sample) {   // the graded colour gets the light above white back, display-encoded like the colour
            const uint32_t type = in[n.pos + 1], result = in[n.pos + 2], sampled = bound++;
            copy();
            const size_t at = out.size() - n.len;
            out[at + 2] = sampled;
            out[at + 4] = graded_coord;
            emit({type, result, sampled, gain}, kOpVectorTimesScalar);
            continue;
        }
        const auto fade = fade_clamps.find(k);
        if (fade != fade_clamps.end()) {   // the limit is the light the pixel has, a flash included, and white again as a fade to white covers it
            const uint32_t sum = in[n.pos + 5], added = bound++, white = bound++, flash = bound++, cover = bound++, left = bound++, light = bound++, limit = bound++;
            emit({t_float, added, sum, fade->second.graded}, kOpFSub);
            emit({t_float, white, fade->second.white, fade->second.exposure}, kOpFMul);
            emit({t_float, flash, added, white}, kOpFSub);
            ext(cover, kGlslFClamp, {white, c0, c1});
            emit({t_float, left, c1, cover}, kOpFSub);
            ext(light, kGlslFma, {over, left, flash});
            ext(limit, kGlslFClamp, {light, c1, cBrightest});
            ext(in[n.pos + 2], kGlslFClamp, {sum, c0, limit});
            continue;
        }
        copy();
    }
    out[3] = bound;
    return true;
}

}  // namespace nxrt::extras
