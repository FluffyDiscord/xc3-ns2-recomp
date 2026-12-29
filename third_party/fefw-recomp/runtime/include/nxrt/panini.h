// SPDX-License-Identifier: GPL-3.0-or-later
// The Panini projection for wide pictures: the camera draws a wider flat picture, the pass after the upscaler (taau_panini.comp, which has
// find_panini_tangent() in GLSL) bends it, and points on the screen follow through bend_to_panini(). Lengths are on a plane at distance 1.
#pragma once

#include <algorithm>
#include <cmath>
#include <numbers>

namespace nxrt {

struct PaniniView {
    float strength = 0.0f;                          // 0: no projection, 1: the classic Panini picture
    float half_width = 0.0f, half_height = 0.0f;    // the screen's edges
    float enlargement = 1.0f;                       // the flat picture reaches this many times farther than the screen's edges
};

struct PaniniPoint { float x, y; };

// The tangent of the angle shown at `x` on the bent picture.
inline float find_panini_tangent(float strength, float x) {
    const float ratio = x / (strength + 1.0f);
    const float k = ratio * ratio;
    const float cosine = (std::sqrt(1.0f + k * (1.0f - strength * strength)) - k * strength) / (k + 1.0f);
    const float scale = (strength + 1.0f) / (strength + cosine);
    return x / (scale * cosine);
}

// The largest strength that enlarges the middle by no more than a third.
inline float find_panini_limit(float half_width) {
    const float widest = std::atan(half_width * 4.0f / 3.0f);
    const float sine = std::sin(widest);
    if (half_width <= sine) return 1.0f;
    return (std::min)(1.0f, (sine - half_width * std::cos(widest)) / (half_width - sine));
}

inline PaniniView make_panini_view(float strength, float vertical_fov_degrees, float aspect) {
    if (strength <= 0.0f) return {};
    if (vertical_fov_degrees <= 0.0f) return {};
    PaniniView view;
    view.half_height = std::tan(vertical_fov_degrees * std::numbers::pi_v<float> / 360.0f);
    view.half_width = view.half_height * aspect;
    view.strength = (std::min)(strength, find_panini_limit(view.half_width));
    view.enlargement = find_panini_tangent(view.strength, view.half_width) / view.half_width;
    return view;
}

// The vertical field of view, in degrees, of the flat picture the pass needs.
inline float find_wide_fov(const PaniniView& view) {
    return std::atan(view.half_height * view.enlargement) * 360.0f / std::numbers::pi_v<float>;
}

// Where a point of the flat picture is on the bent one.
inline PaniniPoint bend_to_panini(const PaniniView& view, PaniniPoint flat) {
    const float cosine = 1.0f / std::sqrt(1.0f + flat.x * flat.x);
    const float scale = (view.strength + 1.0f) / (view.strength + cosine) * cosine;
    return {flat.x * scale, flat.y * scale};
}

}  // namespace nxrt
