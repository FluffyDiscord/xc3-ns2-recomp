// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader_screen.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace nxrt::gfx {
namespace {

constexpr float kPi = 3.14159265f;
constexpr float kW = 1280.f, kH = 720.f;      // the picture is laid out in this size and scaled to the window
constexpr float kGlassX = 362.f;              // middle of the round glass with the face
float glass_y(float time) { return 330 + std::sin(time * 1.5f) * 6; }      // the sword floats

struct Color {
    float r = 0, g = 0, b = 0, a = 1;
};

constexpr Color rgb(uint32_t hex, float alpha = 1.f) {
    return {static_cast<float>(hex >> 16 & 255) / 255.f, static_cast<float>(hex >> 8 & 255) / 255.f, static_cast<float>(hex & 255) / 255.f, alpha};
}

Color mix(Color from, Color to, float t) {
    return {from.r + (to.r - from.r) * t, from.g + (to.g - from.g) * t, from.b + (to.b - from.b) * t, from.a + (to.a - from.a) * t};
}

constexpr Color kInk = rgb(0x1a1222), kWhite = rgb(0xffffff);
constexpr Color kRed = rgb(0xdc2a3e), kRedDark = rgb(0xa3182f), kRedDeep = rgb(0x6b1126), kRedLight = rgb(0xff8f86);
constexpr Color kGlow = rgb(0x2aa6ff), kFaceLight = rgb(0x8ff0ff);

using Points = std::vector<ImVec2>;

// The path calls of a 2D canvas, kept as points.
class Path {
public:
    Points points;
    Path& line(float x, float y) {
        points.push_back({x, y});
        return *this;
    }
    Path& quad(float cx, float cy, float x, float y) {
        const ImVec2 p = points.back();
        constexpr int kSteps = 14;
        for (int i = 1; i <= kSteps; ++i) {
            const float t = static_cast<float>(i) / kSteps, u = 1.f - t;
            line(u * u * p.x + 2 * u * t * cx + t * t * x, u * u * p.y + 2 * u * t * cy + t * t * y);
        }
        return *this;
    }
    Path& bezier(float ax, float ay, float bx, float by, float x, float y) {
        const ImVec2 p = points.back();
        constexpr int kSteps = 20;
        for (int i = 1; i <= kSteps; ++i) {
            const float t = static_cast<float>(i) / kSteps, u = 1.f - t;
            const float k0 = u * u * u, k1 = 3 * u * u * t, k2 = 3 * u * t * t, k3 = t * t * t;
            line(k0 * p.x + k1 * ax + k2 * bx + k3 * x, k0 * p.y + k1 * ay + k2 * by + k3 * y);
        }
        return *this;
    }
    Path& arc(float cx, float cy, float radius, float from, float to) {
        const int steps = std::max(8, static_cast<int>(std::abs(to - from) * 14.f));
        for (int i = 0; i <= steps; ++i) {
            const float angle = from + (to - from) * static_cast<float>(i) / static_cast<float>(steps);
            line(cx + std::cos(angle) * radius, cy + std::sin(angle) * radius);
        }
        return *this;
    }
};

Points circle(float x, float y, float radius) {
    Points points = Path().arc(x, y, radius, 0, 2 * kPi).points;
    points.pop_back();
    return points;
}

// The part of a polygon on the left of every edge of a convex clockwise polygon (y down).
Points clip_to(Points subject, const Points& window) {
    for (size_t i = 0; i < window.size() && !subject.empty(); ++i) {
        const ImVec2 a = window[i], b = window[(i + 1) % window.size()];
        const auto side = [&](ImVec2 p) { return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x); };
        Points kept;
        for (size_t k = 0; k < subject.size(); ++k) {
            const ImVec2 p = subject[k], q = subject[(k + 1) % subject.size()];
            const float sp = side(p), sq = side(q);
            if (sp >= 0) kept.push_back(p);
            if ((sp >= 0) != (sq >= 0)) {
                const float t = sp / (sp - sq);
                kept.push_back({p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t});
            }
        }
        subject = std::move(kept);
    }
    return subject;
}

Points clip_to_box(Points subject, float x0, float y0, float x1, float y1) { return clip_to(std::move(subject), {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}); }

// A line that runs to the right, cut at x.
Points cut_at(const Points& line, float x) {
    Points kept;
    for (const ImVec2 p : line) {
        if (p.x > x) {
            if (!kept.empty()) {
                const ImVec2 last = kept.back();
                const float t = (x - last.x) / (p.x - last.x);
                kept.push_back({x, last.y + (p.y - last.y) * t});
            }
            break;
        }
        kept.push_back(p);
    }
    return kept;
}

struct Stop {
    float at;
    Color color;
};

class Canvas {
public:
    float alpha = 1.f;

    Canvas(ImDrawList* list, float x, float y, float scale) : list_(list), m_{scale, 0, 0, scale, x, y} {}

    struct Matrix {
        float a, b, c, d, x, y;
    };
    Matrix matrix() const { return m_; }
    void set_matrix(const Matrix& m) { m_ = m; }
    void translate(float x, float y) { m_ = {m_.a, m_.b, m_.c, m_.d, m_.a * x + m_.c * y + m_.x, m_.b * x + m_.d * y + m_.y}; }
    void scale(float x, float y) { m_ = {m_.a * x, m_.b * x, m_.c * y, m_.d * y, m_.x, m_.y}; }
    void rotate(float angle) {
        const float c = std::cos(angle), s = std::sin(angle);
        m_ = {m_.a * c + m_.c * s, m_.b * c + m_.d * s, m_.c * c - m_.a * s, m_.d * c - m_.b * s, m_.x, m_.y};
    }
    ImVec2 to_screen(ImVec2 p) const { return {m_.a * p.x + m_.c * p.y + m_.x, m_.b * p.x + m_.d * p.y + m_.y}; }
    float unit() const { return std::sqrt(std::abs(m_.a * m_.d - m_.b * m_.c)); }
    ImDrawList* list() const { return list_; }

    ImU32 pack(Color c) const {
        const auto byte = [](float v) { return static_cast<int>(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f); };
        return IM_COL32(byte(c.r), byte(c.g), byte(c.b), byte(c.a * alpha));
    }

    void fill(const Points& shape, Color color) {
        Points points = on_screen(shape);
        if (points.size() < 3) return;
        float area = 0;
        for (size_t i = 0; i < points.size(); ++i) {
            const ImVec2 p = points[i], q = points[(i + 1) % points.size()];
            area += p.x * q.y - q.x * p.y;
        }
        if (std::abs(area) < 1.f) return;
        if (area < 0) std::reverse(points.begin(), points.end());      // ImGui smooths the outside of clockwise shapes
        list_->AddConcavePolyFilled(points.data(), static_cast<int>(points.size()), pack(color));
    }

    // Round joins and ends, as in the drawing: ImGui has neither, so a disc covers every sharp corner. Only for opaque colours.
    void stroke(const Points& line, Color color, float width, bool closed = false) {
        const Points points = on_screen(line);
        if (points.size() < 2) return;
        const float thick = width * unit();
        const ImU32 packed = pack(color);
        list_->AddPolyline(points.data(), static_cast<int>(points.size()), packed, closed ? ImDrawFlags_Closed : 0, thick);
        if (color.a * alpha < 0.99f) return;
        const size_t n = points.size();
        for (size_t i = 0; i < n; ++i) {
            const bool is_end = !closed && (i == 0 || i == n - 1);
            bool is_sharp = is_end;
            if (!is_end) {
                const ImVec2 p = points[(i + n - 1) % n], q = points[i], r = points[(i + 1) % n];
                const float ax = q.x - p.x, ay = q.y - p.y, bx = r.x - q.x, by = r.y - q.y;
                is_sharp = ax * bx + ay * by < 0.9f * std::sqrt((ax * ax + ay * ay) * (bx * bx + by * by));
            }
            if (is_sharp) list_->AddCircleFilled(points[i], thick * 0.5f, packed);
        }
    }

    void outline(const Points& shape, float width = 7.f) { stroke(shape, kInk, width, true); }
    void line(float x0, float y0, float x1, float y1, Color color, float width) { stroke({{x0, y0}, {x1, y1}}, color, width); }

    // A soft halo around a line.
    void glow(const Points& line, Color color, float width, float reach, float strength, bool closed = false) {
        constexpr int kLayers = 6;
        const Points points = on_screen(line);
        if (points.size() < 2) return;
        for (int i = kLayers; i >= 1; --i) {
            const float spread = static_cast<float>(i) / kLayers;
            color.a = strength / kLayers * (1.6f - spread);
            list_->AddPolyline(points.data(), static_cast<int>(points.size()), pack(color), closed ? ImDrawFlags_Closed : 0, (width + 2 * reach * spread) * unit());
        }
    }

    // Columns from a top edge to a bottom edge with a colour at each end.
    void strip(const Points& top, const Points& bottom, Color top_color, Color bottom_color) {
        if (top.size() < 2 || top.size() != bottom.size()) return;
        const int n = static_cast<int>(top.size());
        list_->PrimReserve((n - 1) * 6, n * 2);
        const unsigned base = list_->_VtxCurrentIdx;
        const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
        const ImU32 c0 = pack(top_color), c1 = pack(bottom_color);
        for (int i = 0; i < n; ++i) {
            list_->PrimWriteVtx(to_screen(top[static_cast<size_t>(i)]), uv, c0);
            list_->PrimWriteVtx(to_screen(bottom[static_cast<size_t>(i)]), uv, c1);
        }
        for (unsigned i = 0; i + 1 < static_cast<unsigned>(n); ++i) {
            for (const unsigned k : {0u, 1u, 3u, 0u, 3u, 2u}) list_->PrimWriteIdx(static_cast<ImDrawIdx>(base + i * 2 + k));
        }
    }

    // A disc whose colour changes from its middle outwards; `stops` are radii.
    void radial(float x, float y, const std::vector<Stop>& stops) {
        constexpr int kSides = 72;
        const auto ring = [&](float radius) {
            Points points;
            for (int i = 0; i <= kSides; ++i) {
                const float angle = 2 * kPi * static_cast<float>(i) / kSides;
                points.push_back({x + std::cos(angle) * radius, y + std::sin(angle) * radius});
            }
            return points;
        };
        for (size_t i = 0; i + 1 < stops.size(); ++i) strip(ring(stops[i].at), ring(stops[i + 1].at), stops[i].color, stops[i + 1].color);
    }

    // Adds light to everything drawn since `first` (a vertex count), as an additive blend would. ImGui has no such blend, so the colours of the
    // vertices change: large shapes under a light need vertices inside it. `stops`: radii in the present coordinates.
    int mark() const { return list_->VtxBuffer.Size; }
    void add_light(int first, float x, float y, const std::vector<Stop>& stops) {
        const float det = m_.a * m_.d - m_.b * m_.c;
        if (det == 0) return;
        for (int i = first; i < list_->VtxBuffer.Size; ++i) {
            ImDrawVert& vertex = list_->VtxBuffer[i];
            const float dx = vertex.pos.x - m_.x, dy = vertex.pos.y - m_.y;
            const float radius = std::hypot((m_.d * dx - m_.c * dy) / det - x, (m_.a * dy - m_.b * dx) / det - y);
            if (radius >= stops.back().at) continue;
            size_t k = 1;
            while (stops[k].at < radius) ++k;
            const Color light = mix(stops[k - 1].color, stops[k].color, (radius - stops[k - 1].at) / (stops[k].at - stops[k - 1].at));
            const auto lit = [&](int shift, float amount) {
                const int value = static_cast<int>(vertex.col >> shift & 255) + static_cast<int>(amount * light.a * 255.f + .5f);
                return static_cast<ImU32>(std::min(value, 255)) << shift;
            };
            vertex.col = (vertex.col & IM_COL32_A_MASK) | lit(IM_COL32_R_SHIFT, light.r) | lit(IM_COL32_G_SHIFT, light.g) | lit(IM_COL32_B_SHIFT, light.b);
        }
    }

    // `y` is the base line and `size` the em size, as on a canvas. `anchor`: 0 left, 0.5 middle, 1 right.
    void text(ImFont* font, const std::string& words, float x, float y, float size, Color color, float anchor = 0.f) {
        const float pixels = size * unit() * 1.33f;          // an ImGui size spans the ascent and the descent
        const ImVec2 at = to_screen({x, y});
        const float width = font->CalcTextSizeA(pixels, FLT_MAX, 0.f, words.c_str()).x;
        const float ascent = font->GetFontBaked(pixels)->Ascent;
        list_->AddText(font, pixels, {std::round(at.x - width * anchor), std::round(at.y - ascent)}, pack(color), words.c_str());
    }

private:
    Points on_screen(const Points& shape) const {
        Points points;
        points.reserve(shape.size());
        for (const ImVec2 p : shape) {
            const ImVec2 q = to_screen(p);
            const bool is_same = !points.empty() && std::abs(points.back().x - q.x) + std::abs(points.back().y - q.y) < 0.05f;
            if (!is_same) points.push_back(q);
        }
        return points;
    }
    ImDrawList* list_;
    Matrix m_;
};

// ---- the landscape ---------------------------------------------------------------------------------------------

struct Spot {
    float x, y, size, phase;
};

struct Scenery {
    std::vector<Spot> clouds, tufts, stars;      // phase: the speed of a cloud
    Scenery() {
        int64_t seed = 41;
        const auto next = [&seed] {
            seed = seed * 16807 % 2147483647;
            return static_cast<float>(static_cast<double>(seed) / 2147483647.0);
        };
        for (int i = 0; i < 7; ++i) {
            const float x = static_cast<float>(i) * 210 + next() * 90, y = 50 + next() * 250, size = .55f + next() * .8f;
            clouds.push_back({x, y, size, 5 + next() * 7});
        }
        for (int i = 0; i < 60; ++i) {
            const float x = next() * kW, y = 640 + next() * 76, size = 9 + next() * 12;
            tufts.push_back({x, y, size, next() * 6});
        }
        for (int i = 0; i < 22; ++i) {
            const float x = next() * kW, y = next() * 470, size = 5 + next() * 9;
            stars.push_back({x, y, size, next() * 6.28f});
        }
    }
};

struct View {
    float left, top, right, bottom;              // the window in picture units: more than 1280 x 720 when its shape differs
};

// The same things again beside the picture, for windows wider than 16:9.
template <class Draw>
void repeat_sideways(const View& view, Draw draw) {
    for (float shift = std::floor(view.left / kW) * kW; shift < view.right; shift += kW) draw(shift);
}

void draw_cloud(Canvas& canvas, float x, float y, float size, float day) {
    static constexpr float kPuffs[5][3] = {{0, 0, 40}, {46, -20, 50}, {98, -4, 42}, {138, 12, 28}, {-38, 14, 26}};
    for (const auto& puff : kPuffs) canvas.fill(circle(x + puff[0] * size, y + (puff[1] + 10) * size, puff[2] * size), mix(rgb(0x56709f), rgb(0xa9cdf0), day));
    for (const auto& puff : kPuffs) canvas.fill(circle(x + puff[0] * size, y + puff[1] * size, puff[2] * size), mix(rgb(0xa9b7d2), kWhite, day));
}

struct Hill {
    float y, height, length, offset;
    Color night, day;
    float peaks = 0;
};

void draw_hill(Canvas& canvas, const View& view, const Hill& hill, float day) {
    Points top, bottom;
    for (float x = view.left; x < view.right + 10; x += 6) {
        const float peak = std::abs(std::sin(x / 90 + hill.offset)) * hill.peaks + std::abs(std::sin(x / 37)) * hill.peaks * .3f;
        const float y = hill.y + std::sin(x / hill.length + hill.offset) * hill.height - (hill.peaks > 0 ? peak : 0);
        top.push_back({x, y});
        bottom.push_back({x, view.bottom});
    }
    const Color color = mix(hill.night, hill.day, day);
    Points middle = top;
    for (ImVec2& p : middle) p.y = (p.y + view.bottom) * .5f;
    canvas.strip(top, middle, color, color);
    canvas.strip(middle, bottom, color, color);
    canvas.stroke(top, color, 1.5f);             // smooths the edge
}

void draw_landscape(Canvas& canvas, const View& view, float t, float day) {
    static const Scenery scenery;
    const Color sky[3] = {mix(rgb(0x101f45), rgb(0x1f74d6), day), mix(rgb(0x34528f), rgb(0x6fbcf7), day), mix(rgb(0xff9f5a), rgb(0xdff3ff), day)};
    const auto sky_at = [&](float y) { return y < 330 ? mix(sky[0], sky[1], std::max(0.f, y / 330)) : mix(sky[1], sky[2], std::min(1.f, (y - 330) / 270)); };
    const auto row = [&](float y) {
        Points points;
        for (float x = view.left; x < view.right + 13; x += 13) points.push_back({x, y});
        return points;
    };
    const float sky_end = std::min(view.bottom, 660.f);      // the hills cover the rest
    for (float y = view.top; y < sky_end; y += 12) canvas.strip(row(y), row(y + 12), sky_at(y), sky_at(y + 12));
    repeat_sideways(view, [&](float shift) {
        for (const Spot& star : scenery.stars) canvas.fill(circle(star.x + shift, star.y * .6f, 1.6f), rgb(0xffffff, 1 - day));
    });
    const float way = view.right - view.left + 280;
    for (const Spot& cloud : scenery.clouds) draw_cloud(canvas, std::fmod(cloud.x + t * cloud.phase, way) + view.left - 170, cloud.y, cloud.size, day);
    draw_hill(canvas, view, {560, 10, 300, 1, rgb(0x33456f), rgb(0x7fb2dc), 62}, day);
    draw_hill(canvas, view, {572, 18, 190, .6f, rgb(0x22405a), rgb(0x4fa08a)}, day);
    draw_hill(canvas, view, {612, 16, 150, 2.4f, rgb(0x1b3a48), rgb(0x348f63)}, day);
    draw_hill(canvas, view, {654, 10, 210, 4, rgb(0x132c38), rgb(0x23754f)}, day);
    const Color grass = mix(rgb(0x2b5a5c), rgb(0x5cb878), day);
    repeat_sideways(view, [&](float shift) {
        for (const Spot& tuft : scenery.tufts) {
            const float x = tuft.x + shift, wind = std::sin(t * 2 + tuft.x * .01f) * 4 + 5;
            for (const float d : {-4.f, 0.f, 4.f}) canvas.stroke(Path().line(x + d, tuft.y).quad(x + d, tuft.y - tuft.size * .6f, x + d * 1.8f + wind, tuft.y - tuft.size).points, grass, 2.5f);
        }
    });
    for (int i = 0; i < 6; ++i) {
        const float k = static_cast<float>(i), x = std::fmod(t * (230 + k * 40) + k * 330, view.right - view.left + 420) + view.left - 250, y = 90 + k * 83;
        canvas.stroke(Path().line(x, y).bezier(x + 60, y - 8, x + 120, y + 8, x + 170 + k * 12, y).points, rgb(0xffffff, .5f), 2);
    }
}

// ---- the sword: x along the blade, the middle of the round glass at 0,0 ------------------------------------------

void add_teeth(Path& path, float length, float depth, float side) {
    for (float x = length - (side < 0 ? 34.f : 66.f); x > 130; x -= 34) path.line(x + 8, -2).line(x + 4, -2 + side * depth).line(x - 10, -2 + side * depth).line(x - 14, -2);
    path.line(0, -2);
}

Points make_upper_shell(float length, float teeth) {
    Path path;
    path.line(-64, -96).line(-14, -127).line(60, -125).line(108, -95).line(length * .34f, -90).line(length * .34f + 20, -74);
    path.line(length - 84, -70).line(length, -26).line(length - 6, -2);
    add_teeth(path, length, teeth, -1);
    return path.points;
}

Path make_lower_rim(float length) {      // the outer side of the lower shell, from the hilt to the tip
    return Path().line(-96, 66).line(-128, 92).quad(-134, 104, -122, 116).bezier(-76, 164, 18, 168, 82, 134).bezier(124, 110, 152, 98, 214, 97).line(length - 120, 95)
        .bezier(length - 50, 93, length - 8, 56, length, -2);
}

Points make_lower_shell(float length, float teeth) {
    Path path = make_lower_rim(length);
    path.line(length - 34, 10 * teeth / 15 - 2);
    add_teeth(path, length, teeth, 1);
    return path.points;
}

Points make_cutting_edge(float length) {
    return Path().line(-112, 82).bezier(-66, 140, 20, 142, 72, 110).bezier(118, 82, 150, 72, 214, 71).line(length - 124, 69).bezier(length - 74, 67, length - 42, 44, length - 28, 18).points;
}

// How far the light reaches at a height, for a blade of half width `half`: straight, then a pointed end.
float light_end(float y, float half) {
    const float h = std::abs(y) / half;
    if (h >= 1) return 70;
    if (h > .8f) return 70 + 630 * (1 - h) / .2f;
    float from = 0, to = 1;                      // the height along the end curve falls from 0.8 to 0
    for (int i = 0; i < 18; ++i) {
        const float s = (from + to) * .5f, u = 1 - s;
        (u * u * .8f + 2 * u * s * .6f > h ? from : to) = s;
    }
    const float s = (from + to) * .5f, u = 1 - s;
    return u * u * 700 + 2 * u * s * 840 + s * s * 900;
}

class Sword {
public:
    Sword(Canvas& canvas, float t, float progress) : c_(canvas), t_(t), p_(progress) {
        const float k = std::min(1.f, progress / .1f);
        open_ = k * k * (3 - 2 * k);
        length_ = 722 - 352 * open_;
        front_ = 100 + 800 * progress;
        half_ = std::max(1.f, 49 * open_);
        teeth_ = 11 * open_;
    }

    // `first`: the vertex count before the landscape, which the end of the light blade shines on.
    void draw(int first) {
        const Canvas::Matrix saved = c_.matrix();
        c_.translate(kGlassX, glass_y(t_));
        c_.rotate(-.12f + std::sin(t_ * 1.1f) * .006f);
        c_.scale(.95f, .95f);
        draw_handle();
        draw_light(first);
        draw_upper_shell();
        draw_lower_shell();
        draw_glass();
        if (p_ > 0 && p_ < 1) draw_sparks();
        c_.set_matrix(saved);
    }

private:
    // A line in the metal that lights up as far as x.
    void draw_vein(const Points& line, float x, float width) {
        c_.stroke(line, rgb(0xdfe8ee), width);
        const Points lit = cut_at(line, x);
        c_.stroke(lit, rgb(0x8df0ff), width);
        c_.stroke(lit, kWhite, width * .35f);
    }

    void draw_handle() {
        const Points grip = {{-300, -44}, {-120, -44}, {-120, 14}, {-292, 0}};
        c_.fill(grip, kRed);
        c_.fill(clip_to_box(grip, -310, -16, -110, 24), kRedDark);
        for (float x = -262; x < -170; x += 24) c_.fill(clip_to_box(grip, x, -12, x + 11, 18), kRedDeep);
        c_.outline(grip);
        draw_vein({{-262, -30}, {-140, -30}}, p_ > 0 ? 400.f : -400.f, 6);
        c_.fill(circle(-308, -22, 30), kRed);
        c_.outline(circle(-308, -22, 30));
        c_.fill(circle(-308, -22, 16), mix(rgb(0x34528f), rgb(0x8fcdfa), p_));
        c_.stroke(circle(-308, -22, 16), rgb(0xe6eef4), 6, true);
        c_.outline(circle(-308, -22, 11), 3.5f);
        const Points collar = {{-164, -60}, {-146, -72}, {-60, -104}, {-60, 80}, {-146, 34}, {-170, 26}};
        c_.fill(collar, kRedDark);
        c_.outline(collar);
    }

    float front_at(float y) const {
        if (p_ >= 1) return 960;
        return front_ + 20 * std::cos(y / 36) - 10 + std::sin(y * .16f + t_ * 9) * 6 + std::sin(y * .37f - t_ * 13) * 4;
    }

    Points light_shape(float half, bool whole) const {
        Path path;
        path.line(whole ? 70.f : 60.f, -half);
        const int steps = 56;
        for (int i = 0; i <= steps; ++i) {
            const float y = half * std::sin((static_cast<float>(i) / steps - .5f) * kPi);      // closer together at the edges
            const float end = light_end(y, half);
            path.line(whole ? end : std::max(60.f, std::min(end, front_at(y))), y);
        }
        path.line(whole ? 70.f : 60.f, half);
        return path.points;
    }

    // One layer of the light, in rows with vertices all along it for the glow at its end.
    void fill_light(float half, Color color) {
        constexpr int kRows = 56, kColumns = 16;      // as many rows as light_shape has steps
        const auto row = [&](int i) {
            const float y = half * std::sin((static_cast<float>(i) / kRows - .5f) * kPi), end = std::max(60.f, std::min(light_end(y, half), front_at(y)));
            Points points;
            for (int k = 0; k <= kColumns; ++k) points.push_back({end - (end - 60) * std::pow(1 - static_cast<float>(k) / kColumns, 2.f), y});      // closer together at the end
            return points;
        };
        for (int i = 0; i < kRows; ++i) c_.strip(row(i), row(i + 1), color, color);
        const Points shape = light_shape(half, false);
        c_.stroke(Points(shape.begin() + 1, shape.end() - 1), color, 1.2f);      // smooths the edge
    }

    void draw_light(int first) {
        if (open_ > .05f) {                      // the whole blade to come, with a dashed edge
            const float before = std::exchange(c_.alpha, c_.alpha * open_);
            const Points shape = light_shape(half_, true);
            c_.fill(shape, rgb(0xd7eeff, .22f));
            draw_dashes(shape);
            c_.alpha = before;
        }
        if (p_ <= 0) return;
        draw_halo();
        fill_light(half_, rgb(0x1f86ee));
        fill_light(half_ * .8f, rgb(0x49b6ff));
        fill_light(half_ * .52f, rgb(0xa4e4ff));
        fill_light(half_ * .24f, kWhite);
        for (int i = 0; i < 12; ++i) {
            const float k = static_cast<float>(i);
            const float x = std::fmod(t_ * (420 + k * 23) + k * 131, 1050.f), y = (static_cast<float>(i * 37 % 100) / 50 - 1) * half_ * .78f;
            const float from = std::max(70.f, x), to = std::min({x + 50 + k * 7, light_end(y, half_), front_at(y)});
            if (to > from + 3) c_.line(from, y, to, y * .98f, i % 3 ? rgb(0xffffff, .75f) : rgb(0xaae8ff, .9f), 2 + static_cast<float>(i % 3));
        }
        if (p_ >= 1) return;
        const float size = 105 * (.55f + .45f * open_) * (1 + .1f * std::sin(t_ * 9));
        c_.add_light(first, front_, 0, {{0, rgb(0xebfaff)}, {size * .25f, rgb(0x82d7ff, .65f)}, {size, rgb(0x288cff, 0)}});
    }

    void draw_dashes(const Points& shape) {
        constexpr float kOn = 14, kOff = 12;
        float at = 0;
        Points dash;
        for (size_t i = 0; i < shape.size(); ++i) {
            const ImVec2 a = shape[i], b = shape[(i + 1) % shape.size()];
            const float length = std::hypot(b.x - a.x, b.y - a.y);
            for (float done = 0; done < length;) {
                const bool is_on = at < kOn;
                const float step = std::min(length - done, (is_on ? kOn : kOn + kOff) - at);
                const auto point = [&](float s) { return ImVec2{a.x + (b.x - a.x) * s / length, a.y + (b.y - a.y) * s / length}; };
                if (is_on) {
                    if (dash.empty()) dash.push_back(point(done));
                    dash.push_back(point(done + step));
                }
                done += step;
                at += step;
                if (at >= kOn - 1e-3f && !dash.empty()) c_.stroke(std::exchange(dash, {}), rgb(0xffffff, .6f), 2.5f);
                if (at >= kOn + kOff - 1e-3f) at = 0;
                else if (std::abs(at - kOn) < 1e-3f) at = kOn;
            }
        }
    }

    void draw_halo() {
        for (const float side : {-1.f, 1.f}) {
            Points edge, near_edge, far_edge;
            for (float x = 60; x <= 900; x += 12) {
                if (x > front_at(side * half_)) break;
                float h = half_;
                if (x > 70) h = half_ * (1 - .2f * std::min(1.f, (x - 70) / 630));
                if (x > 700) {
                    const float s = (140 - std::sqrt(std::max(0.f, 19600.f - 80 * (x - 700)))) / 80;      // x on the end curve
                    h = half_ * ((1 - s) * (1 - s) * .8f + 2 * (1 - s) * s * .6f);
                }
                edge.push_back({x, side * h});
                const float reach = std::min(1.f, (900 - x) / 90);      // none left at the point
                near_edge.push_back({x, side * (h + 12 * reach)});
                far_edge.push_back({x, side * (h + 42 * reach)});
            }
            c_.strip(edge, near_edge, mix(kGlow, rgb(0x2aa6ff, 0), .28f), mix(kGlow, rgb(0x2aa6ff, 0), .62f));
            c_.strip(near_edge, far_edge, mix(kGlow, rgb(0x2aa6ff, 0), .62f), rgb(0x2aa6ff, 0));
        }
    }

    void draw_window(float x, float y, float width, bool is_lit) {
        const Points shape = {{x + 12, y - 17}, {x + width - 12, y - 17}, {x + width, y - 4}, {x + width - 9, y + 17}, {x + 9, y + 17}, {x, y - 4}};
        c_.fill(shape, is_lit ? rgb(0x4fd0ff) : rgb(0x2a0b18));
        for (int i = 0; i < 3; ++i) {
            const float left = x + 12 + static_cast<float>(i) * (width - 20) / 3;
            const Points bar = Path().line(left, y + 17).line(left, y - 2).quad(left, y - 6, left + 4, y - 6).line(left + 5, y - 6).quad(left + 9, y - 6, left + 9, y - 2).line(left + 9, y + 17).points;
            c_.fill(clip_to(bar, shape), is_lit ? rgb(0xd8f9ff) : rgb(0x5d2030));
        }
        c_.outline(shape, 5);
    }

    void draw_upper_shell() {
        const Canvas::Matrix saved = c_.matrix();
        c_.translate(0, -50 * open_);
        c_.scale(1, 1 - .26f * open_);
        const Points shell = make_upper_shell(length_, teeth_);
        c_.fill(shell, kRed);
        c_.fill(clip_to_box(shell, 80, -30, 740, 10), kRedDark);
        c_.line(-6, -113, 52, -111, kRedLight, 7);
        draw_window(146, -50, 84, p_ > .1f);
        if (open_ < 1) {
            const float before = std::exchange(c_.alpha, c_.alpha * (1 - open_));
            draw_window(400, -42, 92, false);
            c_.alpha = before;
        }
        c_.outline(shell);
        draw_vein({{length_ * .34f + 32, -58}, {length_ - 92, -55}, {length_ - 52, -34}}, p_ > 0 ? 170 + (length_ - 170) * open_ * 2 : 0.f, 6);
        c_.set_matrix(saved);
    }

    void draw_lower_shell() {
        const Canvas::Matrix saved = c_.matrix();
        c_.translate(0, 50 * open_);
        c_.scale(1, 1 - .26f * open_);
        const Points shell = make_lower_shell(length_, teeth_), edge = make_cutting_edge(length_);
        c_.fill(shell, kRed);
        Points dark = edge;                      // between the cutting edge and the rim
        const Points rim = make_lower_rim(length_).points;
        for (size_t i = rim.size(); i-- > 1;)
            if (rim[i].y > 12) dark.push_back(rim[i]);
        dark.push_back({-114, 81});
        c_.fill(dark, kRedDeep);
        c_.line(170, 36, length_ - 110, 34, kRedLight, 7);
        draw_vein(edge, p_ > 0 ? -130 + (length_ + 130) * open_ : -400.f, 7);
        c_.outline(shell);
        c_.set_matrix(saved);
    }

    void draw_glass() {
        const Points ring = circle(0, 0, 114), lit_side = circle(-10, -16, 106);
        c_.fill(ring, kRedDark);
        c_.fill(clip_to(ring, lit_side), kRed);
        c_.outline(ring, 8);
        c_.stroke(circle(0, 0, 94), kInk, 19, true);
        c_.stroke(circle(0, 0, 94), rgb(0xd5dee6), 11, true);
        if (p_ > 0) {
            const Points arc = Path().arc(0, 0, 94, -kPi / 2, -kPi / 2 + 2 * kPi * p_).points;
            c_.glow(arc, kGlow, 11, 12, .45f);
            c_.stroke(arc, rgb(0x2fa8ff), 11);
            c_.stroke(arc, rgb(0xd6f4ff), 4);
        }
        const Color middle = mix(rgb(0x16304f), rgb(0x1b66b0), p_);
        c_.radial(0, 0, {{0, middle}, {10, middle}, {77, rgb(0x071526)}});
        c_.outline(circle(0, 0, 77));
        c_.stroke(Path().arc(0, 0, 62, kPi * 1.1f, kPi * 1.36f).points, rgb(0xffffff, .55f), 7);
        draw_face();
    }

    void draw_face_line(const Points& line, float width) {
        for (const ImVec2 p : line) c_.radial(p.x, p.y, {{0, rgb(0x37bdff, .3f)}, {width * .6f, rgb(0x37bdff, .24f)}, {width * .5f + 16, rgb(0x37bdff, 0)}});
        c_.stroke(line, kFaceLight, width);
    }

    void draw_face() {                           // asleep, awake, and a smile at the end
        const float x = 14 + 3 * std::sin(t_ * .9f);
        for (const float side : {-1.f, 1.f}) {
            if (p_ < .1f) {
                draw_face_line({{x + side * 27 - 11, 0}, {x + side * 27 + 11, 0}}, 7);
            } else if (p_ >= 1) {
                draw_face_line({{x + side * 27 - 12, 2}, {x + side * 27, -11}, {x + side * 27 + 12, 2}}, 7);
            } else {
                const bool is_blinking = std::fmod(t_, 3.6f) > 3.45f;
                const Canvas::Matrix saved = c_.matrix();
                c_.translate(x + side * 25, -2);
                c_.scale(1, is_blinking ? .12f : 1.f);
                const Points eye = Path().line(-10, side < 0 ? -20.f : -12.f).line(10, side < 0 ? -12.f : -20.f).line(10, 10).quad(10, 19, 0, 19).quad(-10, 19, -10, 10).points;
                for (const float y : {-7.f, 6.f}) c_.radial(0, y, {{0, rgb(0x37bdff, .55f)}, {12, rgb(0x37bdff, .4f)}, {30, rgb(0x37bdff, 0)}});
                c_.fill(eye, kFaceLight);
                c_.fill(Path().line(-5, -6).quad(-5, -9, -2, -9).quad(1, -9, 1, -6).line(1, 2).quad(1, 5, -2, 5).quad(-5, 5, -5, 2).points, kWhite);
                c_.set_matrix(saved);
            }
        }
        if (p_ >= 1) draw_face_line(Path().line(x - 15, 22).quad(x + 4, 32, x + 17, 17).points, 5);
    }

    void draw_sparks() {
        for (int i = 0; i < 12; ++i) {
            const float k = static_cast<float>(i), age = std::fmod(t_ * 1.3f + k * .083f, 1.f), angle = std::fmod(k * 2.4f, 3.f) - 1.5f;
            const float x = front_ + 14 + std::cos(angle) * 110 * age, y = std::sin(angle) * 100 * age;
            Color color = i % 2 ? kWhite : rgb(0x9fe0ff);
            color.a = 1 - age;
            c_.line(x, y, x + std::cos(angle) * 16, y + std::sin(angle) * 16, color, 3 * (1 - age) + 1);
        }
    }

    Canvas& c_;
    float t_, p_;
    float open_ = 0, length_ = 0, front_ = 0, half_ = 0, teeth_ = 0;
};

// ---- the words -------------------------------------------------------------------------------------------------

std::string with_commas(uint64_t value) {
    std::string digits = std::to_string(value);
    for (size_t i = digits.size(); i > 3; i -= 3) digits.insert(i - 3, ",");
    return digits;
}

std::string time_left_text(double seconds) {
    if (seconds < 0) return "";
    const int whole = static_cast<int>(std::ceil(seconds));
    return whole > 59 ? "about " + std::to_string((whole + 59) / 60) + " min left" : "about " + std::to_string(whole) + " s left";
}

void draw_banner(Canvas& canvas, ImFont* font, const ShaderScreenView& view, float progress) {
    const bool is_ready = progress >= 1;
    const Color soft = rgb(0xaac3dc);
    canvas.fill({{222, 536}, {1094, 536}, {1074, 646}, {202, 646}}, rgb(0x091224, .88f));
    canvas.fill({{222, 536}, {234, 536}, {214, 646}, {202, 646}}, rgb(0x35adff));
    canvas.text(font, std::to_string(static_cast<int>(progress * 100 + 1e-4f)) + "%", 390, 611, 54, kWhite, 1);
    canvas.text(font, is_ready ? "Ready" : "Preparing shaders", 424, 586, 27, kWhite);
    canvas.text(font, with_commas(view.done) + " / " + with_commas(view.total), 1054, 585, 22, rgb(0x7fd0ff), 1);
    canvas.text(font, "First launch only, or after a graphics driver update.", 424, 618, 16, soft);
    canvas.text(font, is_ready ? "Starting the game" : time_left_text(view.seconds_left), 1050, 618, 16, soft, 1);
    if (!is_ready) canvas.text(font, "You can close this window. Progress is kept.", 648, 686, 16, kWhite, .5f);
}

// A flash along the blade, then the picture closes around the glass.
void draw_ending(Canvas& canvas, const View& view, int first, float time, float end) {
    const float flash = std::max(0.f, 1 - std::abs(end - .3f) / .5f);
    if (flash > 0) {
        const Canvas::Matrix saved = canvas.matrix();
        canvas.translate(760, 290);
        canvas.rotate(-.12f);
        canvas.scale(1, .34f);
        canvas.add_light(first, 0, 0, {{0, rgb(0xc8eeff, flash)}, {304, rgb(0x46aaff, flash * .5f)}, {760, rgb(0x2882ff, 0)}});
        canvas.set_matrix(saved);
    }
    // The picture closes to a circle, which waits around the face, then closes all the way.
    constexpr float kFace = 200;
    const auto ease = [end](float from, float to) {
        const float t = std::clamp((end - from) / (to - from), 0.f, 1.f);
        return t * t * (3 - 2 * t);
    };
    const float closing = ease(.8f, 1.5f);
    if (closing <= 0) return;
    const float reach = (view.right - view.left) + (view.bottom - view.top);
    const Color dark = rgb(0x050a14);
    const float open = std::max(1100.f, reach * .6f);
    const float radius = (open + (kFace - open) * closing) * (1 - ease(2.5f, 2.8f));
    canvas.radial(kGlassX, glass_y(time), {{radius, dark}, {radius + reach, dark}});
}

}  // namespace

void draw_shader_screen(ImDrawList* list, ImFont* font, ImVec2 size, const ShaderScreenView& view) {
    const float scale = std::min(size.x / kW, size.y / kH);
    const float x = (size.x - kW * scale) * .5f, y = (size.y - kH * scale) * .5f;
    Canvas canvas(list, x, y, scale);
    const View shown = {-x / scale, -y / scale, kW + x / scale, kH + y / scale};
    const float progress = view.total ? static_cast<float>(std::min(1.0, static_cast<double>(view.done) / static_cast<double>(view.total))) : 0.f;
    const float time = static_cast<float>(view.time);
    const int first = canvas.mark();
    draw_landscape(canvas, shown, time, progress);
    Sword(canvas, time, progress).draw(first);
    draw_banner(canvas, font, view, progress);
    if (progress >= 1) draw_ending(canvas, shown, first, time, static_cast<float>(view.end));
}

}  // namespace nxrt::gfx
