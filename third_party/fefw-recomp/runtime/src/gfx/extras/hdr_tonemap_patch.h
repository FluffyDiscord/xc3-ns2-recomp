// SPDX-License-Identifier: GPL-3.0-or-later
// HDR patch of the game's tone-map fragment shader (S14).
//
// The shader maps the scene colour through a per-channel curve (cubic toe, linear middle, rational shoulder) into [0,1], samples two 3D
// colour-grading volumes with the curve output as coordinate and writes the result. With the shoulder moved to a display's peak by the runtime
// (extras::extend_shoulder on the 80-byte parameter block), the curve output y can exceed 1; the volumes clamp there, so the highlights would be
// lost. The patch multiplies each graded channel by max(y, 1): the grade is kept and the part of the curve above 1 is added on top, per channel.
// With y <= 1 everywhere (the unextended curve) the patched shader writes exactly what the original writes.
//
// The match is by structure, not by hash: the module must have a fragment entry point with exactly two 3D sampled images whose first sample's
// coordinate is a CompositeConstruct of three GLSL Fma results (curve, scale, bias). Anything else is left alone (the function returns false).
#pragma once
#include <cstdint>
#include <vector>

namespace nxrt::extras {

bool spirv_hdr_tonemap(const std::vector<uint32_t>& in, std::vector<uint32_t>& out);

// HDR patch of a LUT tone-map (Pokémon Pokopia's composite pass, KTGL's cbComposite shaders). The shader takes the exposed scene colour x per
// channel through a log shaper, coordinate = 0.0735 * log2(5.5556 * x + 0.048) + 0.386, into a 32^3 grading volume (g_tHdrLut) whose output is
// display-referred [0,1]; the area's LUT climbs about linearly and clips flat at 1 from x of about 0.85 to 1.1 (work/trace/ro_tex/t6112), so
// everything brighter is paper white. The patch keeps the graded colour and scales it at the end by
//   F = 1 + (R - 1) * (1 - exp(-max(m - 1, 0) / (R - 1))) * smoothstep(0.9, 1, max(rgb out))
// with m the largest channel of the scene colour x and R the peak ratio (peak / paper white): 1 below the clip, slope 1 at the knee and the
// display's peak as the asymptote; the smoothstep keeps colours the grade did not bring near white as they are, so a LUT with a soft shoulder
// is not brightened below it. Hue is the grade's (one factor for all three channels).
// Matched by structure: a fragment shader whose Location 0 vec4 output is written per component, with exactly three GLSL Fma(x, 5.5555558,
// 0.047996) (the shaper's input per channel). R is baked in (the module is made once per shader; a live peak change applies at the next start).
// Returns false (out untouched) when the shader is not one, or peak_ratio <= 1.001.
bool spirv_hdr_tonemap_lut(const std::vector<uint32_t>& in, float peak_ratio, std::vector<uint32_t>& out);

// HDR patch of a clipping LUT tone map (XC3) (Xenoblade Chronicles: Definitive Edition): the scene colour times the exposure is clamped to [0, 1] per channel, shaped
// (Log2, scale, Exp2) and looked up in one 3D grading volume whose output is display-encoded [0, 1]. The volume's curve flattens from about mid
// grey (scene 0.25) to white. The patch keeps the grade and scales the written colour by F^(1/2.2): F = hdr(m) / sdr(m) with m the largest scene
// channel before the clamp, sdr(v) the game's own display-linear response to a grey of v (its shaper and volume, sampled live) and hdr the curve
// that follows the game's slope at the knee instead of flattening, hdr(v) = sdr(k) + slope (v - k); F = 1 below the knee. The highlights leave
// the shader above 1 (linear, times paper white), for the output pass to fit to the display.
// Below the knee the shader writes exactly what the original writes. Matched by structure: a fragment shader with one or two 3D samples (two
// volumes blended by depth in the field) at one coordinate whose three components lead back to Exp2(Log2(FClamp(a * b, 0, 1)) * exponent), and a
// Location 0 vec4 output written per component with alpha 1.0 (the title screen's and the field's passes, with and without a depth write).
// With deband, the written colour also gets triangular noise of one 8-bit step (interleaved gradient noise at the pixel, none at 0 or 1), so the
// 8-bit target shows no bands in dark skies and fog; for SDR, without the highlights.
struct SceneToneMapPatch {
    bool highlights = true;
    bool deband = false;
};
bool spirv_hdr_tonemap_scene(const std::vector<uint32_t>& in, std::vector<uint32_t>& out, SceneToneMapPatch patch = {});

}  // namespace nxrt::extras
