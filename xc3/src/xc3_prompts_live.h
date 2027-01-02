// SPDX-License-Identifier: GPL-3.0-or-later
// Taken from oakosb/xc3-ns2-recomp (GPL-3.0-or-later): xc3/src/xc3_prompts.h at 8d09d1d, plus the stop flag of the watcher thread and the
// minus / plus / L / R / ZL / ZR cells. The Menu / View / shoulder glyph shapes follow the Xenoblade 2 build (xc2_prompts.cpp).
// Live Xbox / PlayStation / Switch button prompt icon swapping for Xenoblade Chronicles 3 (Switch 2 Edition).
//
// XC3 NS2 draws its button prompts from two HD BC7 atlases:
//   - /menu/image/icon_button.wilay   (1024x512 BC7, 128x128 cells: white discs with dark cutout glyphs)
//   - /menu/image/icon_button_y.wilay (1152x576 BC7, 144x144 cells: cream discs with a translucent glyph & pink-red glow)
// Row 0: minus, plus (cols 2, 3) and X (North), Y (West), A (East), B (South) (cols 4..7). Row 1, cols 4..7: L, R, ZL, ZR.
//
// Each atlas is identified live in GPU texture memory by (NVN_FORMAT_BPTC_UNORM, width, height) + FNV-1a 64 hash
// of its first 4096 bytes of tiled storage (no game data shipped). Original Switch BC7 blocks are snapshotted across
// all mip levels before patching so F1 Settings -> Controls -> Controller / Prompts hot-swaps cleanly at runtime.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include <nxrt/input.h>
#include <nxrt/log.h>
#include <nxrt/memory.h>
#include <nxrt/play.h>
#include <nxrt/tex_patch.h>

namespace xc3::prompts {

namespace detail {

inline std::atomic<bool> g_stop{false};   // set by xc3::prompts::shutdown(): the watcher thread leaves its loop

constexpr const char *kTag = "xc3.prompts";
constexpr int kNvnFormatBptcUnorm = 0x4d;  // NVN_FORMAT_BPTC_UNORM (77)
constexpr int kBc7FastQuality = 2;

enum Style : int {
    kStyleSwitch = 0,
    kStyleXbox = 1,
    kStylePlayStation = 2,
};

enum PsGlyph : int {
    kPsTriangle = 0,
    kPsSquare = 1,
    kPsCircle = 2,
    kPsCross = 3,
};

struct AtlasSpec {
    const char *name;
    uint32_t width;
    uint32_t height;
    uint32_t cell;
    uint64_t prefix_hash;
    bool warm_glow;
};

constexpr AtlasSpec kAtlases[2] = {
    {"icon_button.wilay",   1024, 512, 128, 0xa5eeb559b9f2c026ull, false},
    {"icon_button_y.wilay", 1152, 576, 144, 0x16d7685c30d45f95ull, true},
};

// The cells of the atlas that are patched: the face buttons X, Y, A, B (row 0, cols 4..7), then minus, plus (row 0, cols 2, 3) and
// L, R, ZL, ZR (row 1, cols 4..7).
constexpr int kSlotCount = 10;
constexpr int kSlotRowCol[kSlotCount][2] = {{0, 4}, {0, 5}, {0, 6}, {0, 7}, {0, 2}, {0, 3}, {1, 4}, {1, 5}, {1, 6}, {1, 7}};

struct TrackedAtlas {
    uint32_t tex_id = 0;
    int applied_style = -1;
    bool applied_label_abxy = false;
    bool saved = false;
    int fails = 0;   // consecutive failed writes: the game freed the texture and loaded the atlas again under a new id
    std::array<std::vector<uint8_t>, kSlotCount> orig_blocks{};
};

inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

inline float smoothstep(float e0, float e1, float x) {
    const float t = clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline float sd_segment(float px, float py, float ax, float ay, float bx, float by) {
    const float pax = px - ax, pay = py - ay;
    const float bax = bx - ax, bay = by - ay;
    const float denom = bax * bax + bay * bay;
    const float h = denom > 1e-8f ? clamp01((pax * bax + pay * bay) / denom) : 0.0f;
    return std::hypot(pax - bax * h, pay - bay * h);
}

// Signed distance to a PlayStation face symbol in normalized cell coords [-0.5, +0.5].
inline float sd_ps_symbol(PsGlyph g, float px, float py) {
    constexpr float t = 0.044f;
    switch (g) {
        case kPsCross: {
            constexpr float s = 0.165f;
            return std::min(sd_segment(px, py, -s, -s, s, s), sd_segment(px, py, -s, s, s, -s)) - t;
        }
        case kPsCircle: {
            return std::fabs(std::hypot(px, py) - 0.175f) - t;
        }
        case kPsSquare: {
            constexpr float s = 0.155f;
            const float dx = std::fabs(px) - s;
            const float dy = std::fabs(py) - s;
            const float outer = std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f);
            return std::fabs(outer) - t;
        }
        case kPsTriangle: {
            const float ax = 0.0f, ay = -0.185f;
            const float bx = 0.185f, by = 0.145f;
            const float cx = -0.185f, cy = 0.145f;
            const float d0 = sd_segment(px, py, ax, ay, bx, by);
            const float d1 = sd_segment(px, py, bx, by, cx, cy);
            const float d2 = sd_segment(px, py, cx, cy, ax, ay);
            return std::min(d0, std::min(d1, d2)) - t;
        }
    }
    return 1.0f;
}

// Xbox Menu / PlayStation Options (three bars), the plus cell.
inline float sd_menu_bars(float px, float py) {
    const float d1 = sd_segment(px, py, -0.18f, -0.12f, 0.18f, -0.12f) - 0.032f;
    const float d2 = sd_segment(px, py, -0.18f, 0.00f, 0.18f, 0.00f) - 0.032f;
    const float d3 = sd_segment(px, py, -0.18f, 0.12f, 0.18f, 0.12f) - 0.032f;
    return std::min(d1, std::min(d2, d3));
}

inline float sd_round_box(float px, float py, float hx, float hy, float r) {
    const float qx = std::fabs(px) - (hx - r);
    const float qy = std::fabs(py) - (hy - r);
    return std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
}

// Xbox View (two overlapping windows), the minus cell.
inline float sd_view_windows(float px, float py) {
    const float back = std::fabs(sd_round_box(px + 0.06f, py + 0.06f, 0.13f, 0.10f, 0.015f)) - 0.024f;
    const float front = std::fabs(sd_round_box(px - 0.06f, py - 0.06f, 0.13f, 0.10f, 0.015f)) - 0.024f;
    const float front_fill = sd_round_box(px - 0.06f, py - 0.06f, 0.12f, 0.09f, 0.015f);
    return std::min(std::max(back, -front_fill), front);
}

// PlayStation Create / Share (three rays), the minus cell.
inline float sd_ps_create(float px, float py) {
    const float d1 = sd_segment(px, py, -0.13f, 0.11f, -0.19f, -0.10f) - 0.028f;
    const float d2 = sd_segment(px, py, 0.00f, 0.12f, 0.00f, -0.15f) - 0.028f;
    const float d3 = sd_segment(px, py, 0.13f, 0.11f, 0.19f, -0.10f) - 0.028f;
    return std::min(d1, std::min(d2, d3));
}

// Stroke letters for LB RB LT RT L1 R1 L2 R2 (y down), w x h box, stroke half-width t.
inline float sd_char(char ch, float px, float py, float w, float h, float t) {
    const float hw = w * 0.5f, hh = h * 0.5f;
    float d = 1e9f;
    auto seg = [&](float x0, float y0, float x1, float y1) {
        d = std::min(d, sd_segment(px, py, x0 * hw, y0 * hh, x1 * hw, y1 * hh) - t);
    };
    switch (ch) {
        case 'L':
            seg(-0.85f, -1.f, -0.85f, 1.f);
            seg(-0.85f, 1.f, 0.90f, 1.f);
            break;
        case 'R':
            seg(-0.85f, -1.f, -0.85f, 1.f);
            seg(-0.85f, -1.f, 0.35f, -1.f);
            seg(0.35f, -1.f, 0.80f, -0.72f);
            seg(0.80f, -0.72f, 0.80f, -0.22f);
            seg(0.80f, -0.22f, 0.35f, 0.05f);
            seg(-0.85f, 0.05f, 0.35f, 0.05f);
            seg(0.15f, 0.05f, 0.85f, 1.f);
            break;
        case 'B':
            seg(-0.85f, -1.f, -0.85f, 1.f);
            seg(-0.85f, -1.f, 0.35f, -1.f);
            seg(0.35f, -1.f, 0.78f, -0.74f);
            seg(0.78f, -0.74f, 0.78f, -0.25f);
            seg(0.78f, -0.25f, 0.35f, -0.02f);
            seg(-0.85f, -0.02f, 0.42f, -0.02f);
            seg(0.42f, -0.02f, 0.86f, 0.25f);
            seg(0.86f, 0.25f, 0.86f, 0.74f);
            seg(0.86f, 0.74f, 0.42f, 1.f);
            seg(-0.85f, 1.f, 0.42f, 1.f);
            break;
        case 'T':
            seg(-0.95f, -1.f, 0.95f, -1.f);
            seg(0.f, -1.f, 0.f, 1.f);
            break;
        case '1':
            seg(-0.45f, -0.62f, 0.10f, -1.f);
            seg(0.10f, -1.f, 0.10f, 1.f);
            seg(-0.55f, 1.f, 0.65f, 1.f);
            break;
        case '2':
            seg(-0.78f, -0.58f, -0.42f, -0.96f);
            seg(-0.42f, -0.96f, 0.38f, -0.96f);
            seg(0.38f, -0.96f, 0.78f, -0.58f);
            seg(0.78f, -0.58f, 0.78f, -0.22f);
            seg(0.78f, -0.22f, -0.80f, 1.f);
            seg(-0.80f, 1.f, 0.85f, 1.f);
            break;
        default:
            break;
    }
    return d;
}

inline float sd_two_chars(const char *text, float px, float py) {
    constexpr float w = 0.16f, h = 0.26f, gap = 0.05f, t = 0.028f;
    const float off = (w + gap) * 0.5f;
    return std::min(sd_char(text[0], px + off, py, w, h, t), sd_char(text[1], px - off, py, w, h, t));
}

// What a patched cell shows. shape: 0 round disc, 1 L tab, 2 R tab, 3 ZL tab, 4 ZR tab. glyph: 0..3 PsGlyph, then the system glyphs
// (kArtMenu, kArtView, kArtCreate) or kArtText with the two letters in `text`.
enum ArtGlyph : int { kArtMenu = 4, kArtView = 5, kArtCreate = 6, kArtText = 7 };
struct Art {
    int shape = 0;
    int glyph = 0;
    const char *text = nullptr;
};

inline float sd_art_glyph(const Art &art, float u, float v) {
    switch (art.glyph) {
        case kArtMenu: return sd_menu_bars(u, v);
        case kArtView: return sd_view_windows(u, v);
        case kArtCreate: return sd_ps_create(u, v);
        case kArtText: return sd_two_chars(art.text, u, v);
        default: return sd_ps_symbol(static_cast<PsGlyph>(art.glyph), u, v);
    }
}

// Silhouettes measured on the game's cells (a 128 px cell): the discs, and the L / R / ZL / ZR tabs with one big rounded corner.
// The warm atlas draws the same shapes about 11 % smaller and a little lower.
inline float sd_art_shape(int shape, float u, float v, bool warm) {
    if (shape == 0) return std::hypot(u, v) - (warm ? 0.345f : 0.395f);
    const float s = warm ? 0.89f : 1.0f;
    const float px = u / s, py = (v - (warm ? (shape <= 2 ? 0.024f : 0.010f) : 0.0f)) / s;
    float hx = 0.41f, hy = shape <= 2 ? 0.355f : 0.41f;
    float rtl = 0.02f, rtr = 0.02f;
    if (shape == 1) rtl = 0.23f;
    else if (shape == 2) rtr = 0.23f;
    else if (shape == 3) { rtl = 0.40f; rtr = 0.17f; }
    else { rtl = 0.17f; rtr = 0.40f; }
    const float r = px > 0.0f ? (py > 0.0f ? 0.02f : rtr) : (py > 0.0f ? 0.02f : rtl);
    const float qx = std::fabs(px) - (hx - r);
    const float qy = std::fabs(py) - (hy - r);
    return (std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r) * s;
}

// Render one 4x-supersampled cell matching XC3's button atlas style.
inline std::vector<uint8_t> render_cell(uint32_t cell, const Art &art, bool warm_glow) {
    std::vector<uint8_t> rgba(static_cast<size_t>(cell) * cell * 4, 0);
    const float inv = 1.0f / static_cast<float>(cell);
    const float disc_r = warm_glow ? 0.345f : 0.395f;
    const float aa = 1.15f * inv;

    for (uint32_t y = 0; y < cell; ++y) {
        for (uint32_t x = 0; x < cell; ++x) {
            float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;
            for (int sy = 0; sy < 2; ++sy) {
                for (int sx = 0; sx < 2; ++sx) {
                    const float u = (static_cast<float>(x) + (sx ? 0.75f : 0.25f)) * inv - 0.5f;
                    const float v = (static_cast<float>(y) + (sy ? 0.75f : 0.25f)) * inv - 0.5f;
                    const float sd_shape = sd_art_shape(art.shape, u, v, warm_glow);
                    const float disc = 1.0f - smoothstep(-aa, aa, sd_shape);
                    const float sym = 1.0f - smoothstep(-aa, aa, sd_art_glyph(art, u, v));

                    float cr = 0.0f, cg = 0.0f, cb = 0.0f, ca = 0.0f;
                    if (!warm_glow) {
                        // icon_button.wilay: crisp white disc with dark/transparent cutout symbol.
                        const float ring = disc * (1.0f - sym * 0.92f);
                        cr = 1.0f;
                        cg = 1.0f;
                        cb = 1.0f;
                        ca = ring;
                    } else {
                        // icon_button_y.wilay: pink-red outer glow + cream disc + a symbol drawn in the glow colour, 58 % opaque
                        // (the game's own cells do the same, measured on its A button).
                        const float glow = (1.0f - smoothstep(-0.02f, 0.485f - disc_r, sd_shape)) * 0.78f;
                        const float bg_r = 1.0f, bg_g = 0.486f, bg_b = 0.384f;
                        const float d_r = 1.0f * (1.0f - sym) + bg_r * sym;
                        const float d_g = 0.976f * (1.0f - sym) + bg_g * sym;
                        const float d_b = 0.906f * (1.0f - sym) + bg_b * sym;
                        ca = disc * (1.0f - 0.42f * sym) + (1.0f - disc) * glow;
                        if (ca > 1e-4f) {
                            const float w = disc;
                            cr = d_r * w + bg_r * (1.0f - w);
                            cg = d_g * w + bg_g * (1.0f - w);
                            cb = d_b * w + bg_b * (1.0f - w);
                        }
                    }
                    acc_r += cr * ca;
                    acc_g += cg * ca;
                    acc_b += cb * ca;
                    acc_a += ca;
                }
            }
            const float a = acc_a * 0.25f;
            uint8_t *dst = rgba.data() + (static_cast<size_t>(y) * cell + x) * 4;
            if (a > 1e-4f) {
                dst[0] = static_cast<uint8_t>(std::clamp(std::lround((acc_r / acc_a) * 255.0f), 0l, 255l));
                dst[1] = static_cast<uint8_t>(std::clamp(std::lround((acc_g / acc_a) * 255.0f), 0l, 255l));
                dst[2] = static_cast<uint8_t>(std::clamp(std::lround((acc_b / acc_a) * 255.0f), 0l, 255l));
                dst[3] = static_cast<uint8_t>(std::clamp(std::lround(a * 255.0f), 0l, 255l));
            }
        }
    }
    return rgba;
}

inline bool is_switch_pad_name(const char *name) {
    if (!name) return false;
    return std::strstr(name, "Joy-Con") != nullptr || std::strstr(name, "Pro Controller") != nullptr;
}

inline Style resolve_style(const nxrt::play::LivePadConfig &pcfg) {
    switch (pcfg.prompt_style) {
        case 0: return kStyleSwitch;
        case 1: return kStyleXbox;
        case 2: return kStylePlayStation;
        case 3: return kStyleSwitch;  // Keyboard: keep Switch face icons on atlas
        default: break;               // Auto (4)
    }
    // Auto: follow the connected pads, the first one that answers. gamepad_kind_of() matches the SDL instance id (always > 0),
    // never the list index: asking for index 0 is "no pad", so every pad resolved to Xbox and a Switch pad kept the Xbox layout
    // and icons. Read the list and use each pad's own kind and name.
    nxrt::input::GamepadInfo infos[8];
    const size_t n = nxrt::input::gamepad_list(infos, 8);
    for (size_t i = 0; i < n; ++i) {
        const nxrt::input::PadKind k = infos[i].kind;
        if (k == nxrt::input::PadKind::PlayStation) return kStylePlayStation;
        if (k == nxrt::input::PadKind::Switch) return kStyleSwitch;
        if (k == nxrt::input::PadKind::Xbox) return kStyleXbox;
        if (is_switch_pad_name(infos[i].name)) return kStyleSwitch;   // Other, but a Nintendo pad by name
        return kStyleXbox;                                            // the first pad decides, as before
    }
    return kStyleSwitch;
}

// True when a Xbox / PlayStation pad confirms with its bottom button ([prompts] confirm = south): the pad's labels then match the game's
// letters. The pad mapping in xc3_boot.cpp and the icons below read this one answer. A Switch pad keeps the console's diamond.
inline bool confirm_swap(const nxrt::play::LivePadConfig &pcfg) {
    if (pcfg.prompt_confirm != 0) return false;
    if (pcfg.prompt_style == 0) return false;
    if (pcfg.prompt_style == 1 || pcfg.prompt_style == 2 || pcfg.prompt_style == 3) return true;
    return resolve_style(pcfg) != kStyleSwitch;
}

// The game's battle state, for the face buttons. A battle-state object at main+0x1b27ec8 (a pointer to it) holds 0 in the field and while an
// enemy only hunts the party, and 3 from the moment the arts palette is on screen until it is gone (+0x90 and +0xb8 both, found by comparing
// memory in the field and in fights, 99.4 % of 770 polls agreeing with the palette on screen). Outside a fight the pad answers the printed
// letters; in a fight it answers the console's diamond, because the arts palette sits on the diamond's positions. The flag is held for 400 ms
// after it drops so that a chain of fights does not flip the mapping between them. Game 3.0.0 only, like the rest of this file.
inline std::atomic<uint64_t> g_main_base{0};
inline std::atomic<int64_t> g_battle_seen_ns{0};
constexpr uint64_t kBattleObjSlot = 0x1b27ec8ull;
constexpr uint64_t kBattleStateOff = 0x90ull;

// The battle HUD (the arts diamond, gauges, chain attack...) loads BC7 textures that the game frees after the fight. They are alive as soon as the diamond is
// on screen, which is earlier than the fight flag below (the target is selected and the weapons are out, nobody attacks yet). Found by size and an FNV-1a
// hash of their first 4096 bytes of tiled storage, like the atlases: each of them is in two fights and in none of three field snapshots of the live texture
// registry. Measured against the palette on screen: 24 alive within a second of it appearing, 0 within a second of its going. The watcher counts them.
struct BattleTex {
    uint32_t w, h;
    uint64_t hash;
};
constexpr BattleTex kBattleTex[] = {
    {1000, 600, 0x4f5d4a62717e7819ull}, {544, 544, 0xa450e2ec472579daull}, {864, 432, 0x12f4dd6d486426d1ull}, {1536, 256, 0x2570cee4cd131361ull},
    {720, 272, 0x5dd5daa16687d114ull},  {1280, 144, 0xde21a91380f43531ull}, {640, 360, 0x1ffa84b45a3a2355ull}, {1000, 200, 0xab9ba88399069f61ull},
    {976, 232, 0x1363435d8e18ea2dull},  {472, 472, 0x79abf3f24658186aull},  {416, 328, 0x752152d4a6ef2a97ull}, {768, 160, 0x703830f7cea8e13dull},
    {384, 384, 0x597bd7d8c99eb917ull},  {1360, 96, 0x06b2fb12766bc307ull},  {336, 336, 0x19ec7a602174663bull}, {1280, 88, 0xff52973566cf027bull},
    {320, 320, 0x29a6b14c942adf89ull},  {296, 296, 0x7b813a8824b2c43aull},  {304, 304, 0x5a3b947e040ee8b3ull}, {1152, 128, 0x5278dc56d286e563ull},
    {272, 272, 0x07b52bbd7d0f9271ull},  {528, 144, 0x52e6af28d2a75a61ull},  {504, 160, 0xbdb2689ed40b3b81ull}, {488, 144, 0xf683b86483f64062ull},
};
constexpr int kBattleTexOn = 6;    // this many alive: the battle HUD is up
constexpr int kBattleTexOff = 1;   // this few: it is gone
inline std::atomic<bool> g_tex_battle{false};

inline bool battle_flag_raw() {
    if (g_tex_battle.load(std::memory_order_relaxed)) return true;
    const uint64_t mb = g_main_base.load(std::memory_order_relaxed);
    if (!mb) return false;
    uint64_t obj = 0;
    if (!nxrt::mem::is_mapped(mb + kBattleObjSlot, sizeof obj)) return false;
    std::memcpy(&obj, reinterpret_cast<const void *>(mb + kBattleObjSlot), sizeof obj);
    if (obj < 0x10000ull || !nxrt::mem::is_mapped(obj + kBattleStateOff, 1)) return false;
    uint8_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void *>(obj + kBattleStateOff), 1);
    return v != 0;
}

inline bool in_battle() {
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (battle_flag_raw()) {
        g_battle_seen_ns.store(now, std::memory_order_relaxed);
        return true;
    }
    const int64_t seen = g_battle_seen_ns.load(std::memory_order_relaxed);
    return seen != 0 && now - seen < 400'000'000;
}

// The answer the pad mapping and the icons share: the letters of the pad outside a fight, the console's diamond in one.
inline bool confirm_swap_now(const nxrt::play::LivePadConfig &pcfg) { return confirm_swap(pcfg) && !in_battle(); }

inline const char *style_name(Style s) {
    switch (s) {
        case kStyleXbox: return "Xbox";
        case kStylePlayStation: return "PlayStation";
        default: return "Switch";
    }
}

// Self-contained BC7 Mode 6 encoder (1 subset, 7-bit RGBA endpoints + p-bit, 4-bit indices) so PlayStation
// prompt glyphs work identically even when NXRT_ASTC2BC7=OFF.
inline void encode_bc7_mode6_block(const uint8_t *rgba, uint32_t stride_px, uint8_t out[16]) {
    uint8_t px[16][4];
    int e0[4] = {255, 255, 255, 255};
    int e1[4] = {0, 0, 0, 0};
    for (uint32_t y = 0; y < 4; ++y) {
        for (uint32_t x = 0; x < 4; ++x) {
            const uint8_t *p = rgba + (static_cast<size_t>(y) * stride_px + x) * 4;
            const int i = static_cast<int>(y * 4 + x);
            for (int c = 0; c < 4; ++c) {
                px[i][c] = p[c];
                if (p[c] < e0[c]) e0[c] = p[c];
                if (p[c] > e1[c]) e1[c] = p[c];
            }
        }
    }
    int p0 = 0, p1 = 0;
    for (int c = 0; c < 4; ++c) {
        p0 += (e0[c] & 1);
        p1 += (e1[c] & 1);
    }
    p0 = (p0 >= 2) ? 1 : 0;
    p1 = (p1 >= 2) ? 1 : 0;
    int q0[4], q1[4];
    for (int c = 0; c < 4; ++c) {
        q0[c] = (e0[c] & 0xfe) | p0;
        q1[c] = (e1[c] & 0xfe) | p1;
    }
    static constexpr int kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    uint8_t idx[16];
    for (int i = 0; i < 16; ++i) {
        int best_k = 0, best_err = 0x7fffffff;
        for (int k = 0; k < 16; ++k) {
            const int w = kW4[k];
            int err = 0;
            for (int c = 0; c < 4; ++c) {
                const int v = ((64 - w) * q0[c] + w * q1[c] + 32) >> 6;
                const int d = static_cast<int>(px[i][c]) - v;
                err += d * d;
            }
            if (err < best_err) {
                best_err = err;
                best_k = k;
            }
        }
        idx[i] = static_cast<uint8_t>(best_k);
    }
    if (idx[0] >= 8) {
        for (int c = 0; c < 4; ++c) std::swap(q0[c], q1[c]);
        std::swap(p0, p1);
        for (int i = 0; i < 16; ++i) idx[i] = static_cast<uint8_t>(15 - idx[i]);
    }
    std::fill(out, out + 16, uint8_t{0});
    unsigned bitpos = 0;
    auto put = [&](unsigned val, unsigned n) {
        for (unsigned b = 0; b < n; ++b, ++bitpos) {
            if ((val >> b) & 1u) out[bitpos >> 3] |= static_cast<uint8_t>(1u << (bitpos & 7));
        }
    };
    put(0x40u, 7);  // mode 6
    for (int c = 0; c < 4; ++c) {
        put(static_cast<unsigned>(q0[c] >> 1), 7);
        put(static_cast<unsigned>(q1[c] >> 1), 7);
    }
    put(static_cast<unsigned>(p0), 1);
    put(static_cast<unsigned>(p1), 1);
    put(idx[0], 3);
    for (int i = 1; i < 16; ++i) put(idx[i], 4);
}

inline std::vector<uint8_t> encode_bc7_mip_chain(const std::vector<uint8_t> &rgba0, uint32_t cell) {
    std::vector<uint8_t> img = rgba0;
    std::vector<uint8_t> blocks;
    uint32_t dim = cell;
    while (dim >= 4 && (dim & 3u) == 0) {
        const uint32_t nb = dim / 4;
        const size_t base = blocks.size();
        blocks.resize(base + static_cast<size_t>(nb) * nb * 16);
        for (uint32_t by = 0; by < nb; ++by) {
            for (uint32_t bx = 0; bx < nb; ++bx) {
                encode_bc7_mode6_block(img.data() + (static_cast<size_t>(by * 4) * dim + bx * 4) * 4, dim,
                                       blocks.data() + base + (static_cast<size_t>(by) * nb + bx) * 16);
            }
        }
        if ((dim & 7u) != 0) break;
        const uint32_t hdim = dim / 2;
        std::vector<uint8_t> next(static_cast<size_t>(hdim) * hdim * 4, 0);
        for (uint32_t y = 0; y < hdim; ++y) {
            for (uint32_t x = 0; x < hdim; ++x) {
                float a = 0.0f, rgb[3] = {0.0f, 0.0f, 0.0f};
                for (uint32_t dy = 0; dy < 2; ++dy) {
                    for (uint32_t dx = 0; dx < 2; ++dx) {
                        const uint8_t *p = img.data() + (static_cast<size_t>(y * 2 + dy) * dim + x * 2 + dx) * 4;
                        const float pa = static_cast<float>(p[3]);
                        a += pa;
                        for (int c = 0; c < 3; ++c) rgb[c] += static_cast<float>(p[c]) * pa;
                    }
                }
                uint8_t *dst = next.data() + (static_cast<size_t>(y) * hdim + x) * 4;
                for (int c = 0; c < 3; ++c) dst[c] = static_cast<uint8_t>(a > 0.0f ? std::min(255.0f, rgb[c] / a + 0.5f) : 0.0f);
                dst[3] = static_cast<uint8_t>(a * 0.25f + 0.5f);
            }
        }
        img = std::move(next);
        dim = hdim;
    }
    return blocks;
}

inline bool write_slot(const AtlasSpec &spec, TrackedAtlas &tr, int slot, const uint8_t *blocks, size_t size) {
    return nxrt::gfx::texture_write_bc7_mip_blocks(tr.tex_id, static_cast<uint32_t>(kSlotRowCol[slot][1]) * spec.cell,
                                                   static_cast<uint32_t>(kSlotRowCol[slot][0]) * spec.cell, spec.cell, spec.cell,
                                                   blocks, size);
}

inline bool write_art(const AtlasSpec &spec, TrackedAtlas &tr, int slot, const Art &art) {
    const std::vector<uint8_t> blocks = encode_bc7_mip_chain(render_cell(spec.cell, art, spec.warm_glow), spec.cell);
    return write_slot(spec, tr, slot, blocks.data(), blocks.size());
}

inline bool write_original(const AtlasSpec &spec, TrackedAtlas &tr, int slot, int from) {
    return write_slot(spec, tr, slot, tr.orig_blocks[from].data(), tr.orig_blocks[from].size());
}

inline bool apply_atlas(const AtlasSpec &spec, TrackedAtlas &tr, Style style, bool label_abxy) {
    if (!tr.saved) {
        for (int k = 0; k < kSlotCount; ++k) {
            const uint32_t cx = static_cast<uint32_t>(kSlotRowCol[k][1]) * spec.cell;
            const uint32_t cy = static_cast<uint32_t>(kSlotRowCol[k][0]) * spec.cell;
            if (!nxrt::gfx::texture_read_bc7_mip_blocks(tr.tex_id, cx, cy, spec.cell, spec.cell, &tr.orig_blocks[k])) {
                return false;
            }
        }
        tr.saved = true;
    }

    bool ok = true;
    if (style == kStyleSwitch || (style == kStyleXbox && label_abxy)) {
        // Restore native Switch letters (X, Y, A, B): also matches Xbox when label_abxy=true.
        for (int k = 0; k < 4 && ok; ++k) ok = write_original(spec, tr, k, k);
    } else if (style == kStyleXbox) {
        // Positional Xbox swap: col4(North X)->Y(1), col5(West Y)->X(0), col6(East A)->B(3), col7(South B)->A(2).
        constexpr int kSwap[4] = {1, 0, 3, 2};
        for (int k = 0; k < 4 && ok; ++k) ok = write_original(spec, tr, k, kSwap[k]);
    } else {
        // PlayStation glyphs: positional [Triangle, Square, Circle, Cross], or label-matched [Square, Triangle, Cross, Circle].
        constexpr PsGlyph kPos[4] = {kPsTriangle, kPsSquare, kPsCircle, kPsCross};
        constexpr PsGlyph kLab[4] = {kPsSquare, kPsTriangle, kPsCross, kPsCircle};
        const PsGlyph *map = label_abxy ? kLab : kPos;
        for (int k = 0; k < 4 && ok; ++k) ok = write_art(spec, tr, k, Art{0, static_cast<int>(map[k]), nullptr});
    }

    // Minus, plus and the shoulder / trigger cells: the console's own for Switch, the pad's names otherwise (Xbox Menu / View and
    // LB RB LT RT, PlayStation Options / Create and L1 R1 L2 R2).
    if (style == kStyleSwitch) {
        for (int k = 4; k < kSlotCount && ok; ++k) ok = write_original(spec, tr, k, k);
    } else {
        const bool xbox = style == kStyleXbox;
        const Art arts[kSlotCount - 4] = {
            {0, xbox ? kArtView : kArtCreate, nullptr},
            {0, kArtMenu, nullptr},
            {1, kArtText, xbox ? "LB" : "L1"},
            {2, kArtText, xbox ? "RB" : "R1"},
            {3, kArtText, xbox ? "LT" : "L2"},
            {4, kArtText, xbox ? "RT" : "R2"},
        };
        for (int k = 4; k < kSlotCount && ok; ++k) ok = write_art(spec, tr, k, arts[k - 4]);
    }

    if (ok) {
        tr.applied_style = static_cast<int>(style);
        tr.applied_label_abxy = label_abxy;
        NXLOG_I(kTag, "patched %s (tex %u) -> %s%s", spec.name, tr.tex_id, style_name(style),
                label_abxy ? " (label_abxy)" : "");
    }
    return ok;
}

}  // namespace detail

inline void start_watcher() {
    static std::atomic<bool> started{false};
    if (started.exchange(true, std::memory_order_relaxed)) return;
    std::thread([] {
        std::array<std::vector<detail::TrackedAtlas>, 2> tracked;
        std::array<std::vector<uint32_t>, 2> seen_ids;
        int last_logged_style = -1;
        uint32_t tick = 0;
        for (; !detail::g_stop.load(std::memory_order_relaxed);) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            if (detail::g_stop.load(std::memory_order_relaxed)) break;
            ++tick;
            {
                int alive = 0;
                for (const detail::BattleTex &b : detail::kBattleTex) {
                    if (!nxrt::gfx::texture_find_by_hash(detail::kNvnFormatBptcUnorm, b.w, b.h, b.hash, 4096).empty()) ++alive;
                }
                const bool was = detail::g_tex_battle.load(std::memory_order_relaxed);
                const bool now = was ? alive > detail::kBattleTexOff : alive >= detail::kBattleTexOn;
                if (now != was) {
                    detail::g_tex_battle.store(now, std::memory_order_relaxed);
                    NXLOG_I(detail::kTag, "battle HUD textures %s (%d of %zu alive)", now ? "up" : "gone", alive,
                            sizeof detail::kBattleTex / sizeof detail::kBattleTex[0]);
                }
            }
            const nxrt::play::LivePadConfig pcfg = nxrt::play::live_pad_config();
            const detail::Style style = detail::resolve_style(pcfg);
            const bool label_abxy = detail::confirm_swap_now(pcfg);
            {
                static int last_battle = -1;
                const int b = detail::in_battle() ? 1 : 0;
                if (b != last_battle) { last_battle = b; NXLOG_I(detail::kTag, "battle stance %d: the pad answers the %s", b, b ? "console's diamond" : "printed letters"); }
            }
            if (static_cast<int>(style) != last_logged_style) {
                last_logged_style = static_cast<int>(style);
                NXLOG_I(detail::kTag, "active prompt style -> %s (req=%d, label_abxy=%d)",
                        detail::style_name(style), pcfg.prompt_style, label_abxy ? 1 : 0);
            }
            // Look for atlases not seen before once a second: the game frees its UI textures when a screen goes away and loads them again under a
            // new id, and the copy it draws from is then the unpatched one.
            const bool do_scan = (tick % 4u == 0u);
            for (size_t i = 0; i < 2; ++i) {
                const auto &spec = detail::kAtlases[i];
                if (do_scan) {
                    const std::vector<uint32_t> found = nxrt::gfx::texture_find_by_hash(
                        detail::kNvnFormatBptcUnorm, spec.width, spec.height, spec.prefix_hash, 4096, &seen_ids[i]);
                    for (uint32_t id : found) {
                        seen_ids[i].push_back(id);
                        detail::TrackedAtlas tr;
                        tr.tex_id = id;
                        tracked[i].push_back(std::move(tr));
                        NXLOG_I(detail::kTag, "tracked %s as live texture %u (%ux%u)", spec.name, id, spec.width, spec.height);
                    }
                }
                for (auto &tr : tracked[i]) {
                    if (tr.applied_style == static_cast<int>(style) && tr.applied_label_abxy == label_abxy) continue;
                    // Avoid writing untouched Switch blocks on initial discovery when Switch is selected.
                    if (tr.applied_style == -1 && style == detail::kStyleSwitch) {
                        tr.applied_style = static_cast<int>(style);
                        tr.applied_label_abxy = label_abxy;
                        continue;
                    }
                    if (detail::apply_atlas(spec, tr, style, label_abxy)) tr.fails = 0;
                    else ++tr.fails;
                }
                const size_t before = tracked[i].size();
                tracked[i].erase(std::remove_if(tracked[i].begin(), tracked[i].end(), [](const detail::TrackedAtlas &a) { return a.fails >= 3; }),
                                 tracked[i].end());
                if (tracked[i].size() != before) NXLOG_I(detail::kTag, "dropped %zu freed copy(ies) of %s", before - tracked[i].size(), spec.name);
            }
        }
    }).detach();
}

}  // namespace xc3::prompts
