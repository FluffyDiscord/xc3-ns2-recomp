// SPDX-License-Identifier: GPL-3.0-or-later
// xc3_boot: the first real runtime harness for Xenoblade Chronicles: Definitive Edition (Switch 2 Edition).
//
// It does what the console's loader does, in the order the FEFW base documents:
//   1. map the four NSOs (rtld, main, subsdk0, sdk) at the bases the lifter baked into the generated code,
//   2. register the lifted module tables with the runtime (each library carries the ABI version it was built with),
//   3. link: the runtime's linker ([boot] link = host) or the game's own rtld (link = rtld),
//   4. adopt the host main thread as the guest main thread,
//   5. enter rtld at offset 0 with x0 = 0, x1 = the main thread handle.
//
// Graphics is off in this build ([boot] nvn = 0): the goal is the first SVC / host_import, not a frame.
//
//   xc3_boot --exefs DIR [--link host|rtld] [--max-seconds N] [--log FILE]
#include <windows.h>

#include <algorithm>
#include <array>
#include <numbers>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <string>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/render_quality.h"
#include "nxrt/dispatch.h"
#include "nxrt/fiber.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/framewarp.h"
#include "nxrt/gauge.h"
#include "nxrt/hooks.h"
#include "nxrt/input.h"
#include "nxrt/input_source.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/lowlat.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/movie_vdec.h"
#include "nxrt/nxmodule.h"
#include "nxrt/runtime.h"
#include "nxrt/screen_clock.h"
#include "nxrt/services_api.h"
#include "nxrt/svc.h"
#include "nxrt/gfx.h"
#include "nxrt/gfx_tuning.h"
#include "nxrt/nvn.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/overlay.h"
#include "nxrt/panini.h"
#include "nxrt/platform.h"
#include "nxrt/play.h"
#include "nxrt/services.h"

#include <filesystem>
#include <limits>
#include <memory>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "xc3ns2/xc3ns2_game.h"
#include "xc3ns2/xc3ns2_play_defaults.h"
#include "xc3_blended_objects.h"
#include "xc3_native_scene.h"
#include "xc3_parallel_scene.h"
#include "xc3_modules.h"
#include "xc3_nav_overlay.h"
#include "xc3_party_overlay.h"
#include "xc3_party_switch.h"
#include "xc3_prompts.h"
#include "voice/xc3_voice_overlay.h"

#include "play_types.h"

static const nxrt::game::Info& xc3_game_info() {
    static const nxrt::game::Info info = [] {
        nxrt::game::Info g = nxrt::games::xc3ns2::core_info();
        g.play_defaults = &nxrt::games::xc3ns2::play_defaults();
        return g;
    }();
    return info;
}

// The build the log reports. Both build paths fill this in: tools\build\build-boot.ps1 and xc3\release\CMakeLists.txt
// run `git describe --tags --always --dirty`, so a player's log says which build ran (tag, commit, and whether the
// tree was dirty) instead of a literal that goes stale the moment a release ships.
#ifndef XC3_BUILD_STAMP
#define XC3_BUILD_STAMP "dev"
#endif

extern "C" {
void xc3_opus301_install();    // opus301.cpp: hardware Opus -> the sdk's software OpusDecoder (HANDOVER 90)
void xc3_audio301_install();   // audio301.cpp: nn::audio OutputStream -> the runtime's audio sink (HANDOVER 90)
#ifndef XC3_RT_DLL
// The lifted modules live in the player's exe, not in this DLL: see xc3_modules.h.
extern const NxModule nxmod_main, nxmod_sdk, nxmod_subsdk0, nxmod_rtld;
extern const uint32_t nxmod_main_abi, nxmod_sdk_abi, nxmod_subsdk0_abi, nxmod_rtld_abi;
#ifdef XC3_MODULES_7
// The retail 3.0.1 ExeFS carries three more modules (HANDOVER 89): subsdk1 (42 MB, mostly a 34 MB data segment), subsdk2
// (18 MB rodata) and subsdk3. They are linked only when the build passes -Defines XC3_MODULES_7, so the dev/playable exe
// (4 modules) keeps building from the same source.
extern const NxModule nxmod_subsdk1, nxmod_subsdk2, nxmod_subsdk3;
extern const uint32_t nxmod_subsdk1_abi, nxmod_subsdk2_abi, nxmod_subsdk3_abi;
#endif
#endif  // XC3_RT_DLL
}

namespace {

static uint32_t g_main_handle = 0;   // set after main_thread_adopt; the SDK boot-parameter hook needs it

constexpr uint64_t kMainBase = 0x7100000000ull;

// The `main` addresses behind this switch belong to other game builds than 3.0.0 (build id D93B70BC...): there they point at unrelated code.
// Hooks for 3.0.0 check their own instruction words and need no switch.
static bool xc3_main_sites_enabled() {
    static const bool on = std::getenv("XC3_ARM_XC3_MAIN_SITES") != nullptr;
    return on;
}

// Module bases, filled from the table the exe hands over. File scope because the hook callbacks below are plain
// function pointers and cannot capture anything.
static uint64_t g_main_base = 0, g_sdk_base = 0, g_rtld_base = 0;

// The module table: the exe owns it (it links the lifted libraries) and the DLL is handed it, so a small range
// wrapper lets the loop below read the same in both builds.
struct ModuleTable {
    const ModEntry *first;
    int count;
    const ModEntry *begin() const { return first; }
    const ModEntry *end() const { return first + count; }
};

#ifdef XC3_RT_DLL
static const ModEntry *g_modules = nullptr;
static int g_module_count = 0;
extern "C" __declspec(dllexport) void xc3_rt_set_modules(const ModEntry *mods, int count) {
    g_modules = mods;
    g_module_count = count;
}
static ModuleTable module_table() { return ModuleTable{g_modules, g_module_count}; }
#else
// The console loader's order: rtld first (it is the entry), then main, the subsdks, sdk.
#ifdef XC3_MODULES_7
const ModEntry kModules[] = {
    {"rtld", &nxmod_rtld, &nxmod_rtld_abi},
    {"main", &nxmod_main, &nxmod_main_abi},
    {"subsdk0", &nxmod_subsdk0, &nxmod_subsdk0_abi},
    {"subsdk1", &nxmod_subsdk1, &nxmod_subsdk1_abi},
    {"subsdk2", &nxmod_subsdk2, &nxmod_subsdk2_abi},
    {"subsdk3", &nxmod_subsdk3, &nxmod_subsdk3_abi},
    {"sdk", &nxmod_sdk, &nxmod_sdk_abi},
};
#else
const ModEntry kModules[] = {
    {"rtld", &nxmod_rtld, &nxmod_rtld_abi},
    {"main", &nxmod_main, &nxmod_main_abi},
    {"subsdk0", &nxmod_subsdk0, &nxmod_subsdk0_abi},
    {"sdk", &nxmod_sdk, &nxmod_sdk_abi},
};
#endif
static ModuleTable module_table() { return ModuleTable{kModules, int(sizeof(kModules) / sizeof(kModules[0]))}; }
#endif  // XC3_RT_DLL

[[noreturn]] void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
    nxrt::log_flush();
    // A start-up failure must not run teardown. By the time die() is reachable the NVN back end is up and the shader
    // preload has six threads running, and their static destructors abort() inside std::exit - so the process died with
    // 0xC0000409 instead of 2 and the line above was the only clue (issue #122: setup reported "prefill crashed
    // (0xC0000409)" and the real reason, "module file not found: <exefs>\\rtld", sat on a stderr the setup discarded).
    std::_Exit(2);
}

bool file_exists(const std::string &p) {
    const DWORD a = GetFileAttributesA(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// SDL3: the pad state (and newly plugged pads) only move when its event queue is pumped, which nothing does for this
// game; the live source pumps it below. No SDL header here, only the two calls that are needed.
extern "C" void SDL_UpdateGamepads(void);

// Nothing pumps SDL's queue for this game, so window and pad events would pile up forever. Pump it from the input
// source on a 5 ms rhythm: it keeps the pad state fresh, opens pads that were plugged in, and makes the close button and
// Alt+F4 work. XC3_NO_SDL_PUMP=1 leaves it alone (then only the keyboard is live).
void pump_platform_events(bool any_pad) {
    static const bool off = std::getenv("XC3_NO_SDL_PUMP") != nullptr;
    if (off) return;
    static std::chrono::steady_clock::time_point next{};
    const auto now = std::chrono::steady_clock::now();
    if (now < next) return;
    next = now + (any_pad ? std::chrono::milliseconds(5) : std::chrono::milliseconds(500));   // discovery can be slow
    nxrt::platform::pump_events(false, 0);
    if (nxrt::platform::quit_requested()) {
        NXLOG_I("input", "window close requested: exiting");
        nxrt::log_flush();
        std::_Exit(0);
    }
}

nxrt::gfx::Renderer *g_renderer = nullptr;   // for the F12 screenshot hotkey

// ---- live input: keyboard and the first gamepad ---------------------------------------------------------------
// The base runtime puts its real input into the hid service from play mode, and play mode pumps the SDL queue on the
// game's main thread - a site XC3 never declares ("the game lists no frame-step sites", docs/FORK-PLAN). So the SDL
// queue is never pumped and its input source never updates: the window shows a game that ignores the keyboard.
// The hid service samples an InputSource every 5 ms from its own thread, so this source reads the state itself:
//   keyboard  Win32 GetAsyncKeyState (thread safe, needs no SDL; only while the window has the focus)
//   gamepad   platform::gamepad_poll (SDL's cached pad state, refreshed here with SDL_UpdateGamepads)
// XC3_PRESS presses stay on top of it, so a scripted run and a human can drive one process. XC3_NO_INPUT=1 turns the
// live part off (a scripted run that must not see the keyboard).
void route_record(const nxrt::hid::InputSnapshot &s);   // XC3_ROUTE_OUT (see "replay routes" below)

static std::atomic<uint64_t> g_field_turn_ns{0};        // the last step in which the stick could turn the field camera
static std::atomic<bool> g_mouse_turned_field{false};   // since the last input poll

// The field camera takes the mouse's own motion (take_mouse_turn) and the stick gets none. Frame Warp reads only the stick.
static bool does_field_camera_take_mouse() {
    constexpr uint64_t kFourWorldStepsNs = 133333333;
    const uint64_t turn_ns = g_field_turn_ns.load(std::memory_order_relaxed);
    const bool is_turning = turn_ns != 0 && nxrt::FrameLimiter::now_ns() < turn_ns + kFourWorldStepsNs;
    return is_turning && !nxrt::extras::framewarp_requested();
}

// A controller chord from nxrt.ini: Switch buttons joined by '+' with the [gfx] overlay_pad names ("zl+rstick"; l3/r3 also
// work), "none"/"off"/"" = no chord. An unknown term turns the chord off and says so once per key and value.
uint64_t xc3_pad_chord(std::string v, const char* key) {
    using namespace nxrt::hid;
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    v.erase(std::remove_if(v.begin(), v.end(), [](char c) { return c == ' ' || c == '\t'; }), v.end());
    if (v.empty() || v == "none" || v == "off" || v == "false" || v == "0") return 0;
    static const std::pair<const char*, NpadButtonBit> kNames[] = {
        {"a", kBtnA},         {"b", kBtnB},         {"x", kBtnX},         {"y", kBtnY},          {"l", kBtnL},
        {"r", kBtnR},         {"zl", kBtnZL},       {"zr", kBtnZR},       {"plus", kBtnPlus},    {"minus", kBtnMinus},
        {"up", kBtnUp},       {"down", kBtnDown},   {"left", kBtnLeft},   {"right", kBtnRight},  {"lstick", kBtnStickL},
        {"rstick", kBtnStickR}, {"l3", kBtnStickL}, {"r3", kBtnStickR}};
    uint64_t bits = 0;
    size_t from = 0;
    while (from <= v.size()) {
        size_t plus = v.find('+', from);
        if (plus == std::string::npos) plus = v.size();
        const std::string name = v.substr(from, plus - from);
        bool found = false;
        for (const auto& kv : kNames)
            if (name == kv.first) { bits |= btn(kv.second); found = true; }
        if (!found) {
            static std::string warned;
            const std::string tag = std::string(key) + "=" + v;
            if (warned != tag) {
                warned = tag;
                NXLOG_W("input", "[xc3] %s: unknown button '%s' in '%s'; the chord is off", key, name.c_str(), v.c_str());
            }
            return 0;
        }
        from = plus + 1;
    }
    return bits;
}

class LiveInput final : public nxrt::hid::ManualInputSource {
public:
    void poll(nxrt::hid::InputSnapshot &out) override {
        nxrt::hid::ManualInputSource::poll(out);   // scripted presses / connected pads from the harness
        live(out);
        const nxrt::hid::StickValue& camera = out.npad[0].right;   // the field camera and Frame Warp turn with the stick the game gets
        nxrt::extras::framewarp_note_stick(static_cast<float>(camera.x) / 32767.0f, static_cast<float>(camera.y) / 32767.0f);
        route_record(out);                         // what the game saw, for XC3_ROUTE_OUT
    }

private:
    static bool down(int vk) { return (::GetAsyncKeyState(vk) & 0x8000) != 0; }
    // A hotkey is polled once per presented frame, so a quick tap can fall between two polls (20-30 fps in the port). The low
    // bit is set when the key went down since the previous call and is cleared by it, which catches that tap.
    static bool tapped(int vk) { return (::GetAsyncKeyState(vk) & 0x0001) != 0; }
    void live(nxrt::hid::InputSnapshot &out);

    unsigned shots = 0;
    int f12_left = 0;              // frames still to write from one F12 press (NXRT_SHOT_BURST)
    std::vector<uint8_t> shot_raw_buf;     // NXRT_SHOT_RAW: the last captured frame, RGBA
    uint32_t shot_raw_w = 0, shot_raw_h = 0;
    bool shot_raw_have = false;
    unsigned shot_raw_idx = 0;
    void write_raw_frame();
    bool f12_was_down = false;
    bool f3_was_down = false;
    bool f11_was_down = false;
};

// Half resolution, raw RGBA, header of two uint32 (w, h): a burst that comes out in order and consecutive.
void LiveInput::write_raw_frame() {
    if (shot_raw_w < 2 || shot_raw_h < 2) return;
    // The capture fills the vector and the dimensions together; anything else means a frame was skipped and the two no
    // longer describe each other. Reading it without this check faulted at once (2026-11-21).
    const size_t want = static_cast<size_t>(shot_raw_w) * shot_raw_h * 4;
    if (shot_raw_buf.size() != want) {
        static bool said = false;
        if (!said) {
            said = true;
            NXLOG_E("input", "raw burst: buffer %zu bytes, but %ux%u needs %zu: skipped", shot_raw_buf.size(), shot_raw_w, shot_raw_h, want);
        }
        return;
    }
    const uint32_t w = shot_raw_w / 2, h = shot_raw_h / 2;
    std::vector<uint8_t> half(static_cast<size_t>(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* r0 = shot_raw_buf.data() + static_cast<size_t>(2 * y) * shot_raw_w * 4;
        const uint8_t* r1 = r0 + static_cast<size_t>(shot_raw_w) * 4;
        uint8_t* o = half.data() + static_cast<size_t>(y) * w * 4;
        for (uint32_t x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c)
                o[x * 4 + c] = static_cast<uint8_t>((r0[static_cast<size_t>(2 * x) * 4 + c] + r0[static_cast<size_t>(2 * x + 1) * 4 + c] +
                                                     r1[static_cast<size_t>(2 * x) * 4 + c] + r1[static_cast<size_t>(2 * x + 1) * 4 + c]) / 4);
    }
    CreateDirectoryA("shots_raw", nullptr);
    char path[64];
    std::snprintf(path, sizeof path, "shots_raw\\frame_%04u.bin", shot_raw_idx++);
    if (FILE* f = std::fopen(path, "wb")) {
        const uint32_t head[2] = {w, h};
        std::fwrite(head, sizeof head, 1, f);
        std::fwrite(half.data(), 1, half.size(), f);
        std::fclose(f);
    }
}

void LiveInput::live(nxrt::hid::InputSnapshot &out) {
    using namespace nxrt::hid;
    static const bool off = std::getenv("XC3_NO_INPUT") != nullptr;
    if (off) return;
    int kx = 0, ky = 0, klx = 0, kly = 0;       // keyboard sticks (full deflection)
    uint64_t kb = 0;
    bool mouse_moved = false;                   // the mouse counts moved this poll (for [prompts] style = auto)
    // Keys belong to the window that has the focus. SDL's own focus flag never changes here (nothing pumps its event
    // queue), so ask Win32 for the foreground window: the same answer without needing an event pump.
    const HWND own = static_cast<HWND>(nxrt::platform::native_hwnd());
    const HWND fg = ::GetForegroundWindow();
    const bool focused = own && fg == own;
    const bool menu_blocked = nxrt::play::overlay_blocks_game();
    // [xc3] frame_boundary = 1 gives play mode a frame clock (frame_boundary_tick), which is the only one XC3 has: the game
    // names no frame_update site, so play's own Update hook never runs and stats().frames stays 0. One line two seconds in,
    // so a scripted run shows the period the mouse camera normalises with - the camera itself needs the focus and does not
    // run in one (issue #69).
    {
        // Two lines: 2 s in (still the boot's shader compiles, so it is the pessimistic number) and 8 s later (steady state,
        // the one the normalisation converges on). Then silent.
        static int stage = 0;
        static uint64_t clock0_ns = 0, clock0_frames = 0;
        if (stage < 2) {
            const nxrt::play::FrameClock c = nxrt::play::frame_clock();
            if (c.ns != 0) {
                if (clock0_ns == 0) {
                    clock0_ns = c.ns;
                    clock0_frames = c.frames;
                } else {
                    const uint64_t want = stage == 0 ? 2000000000ull : 8000000000ull;
                    if (c.ns - clock0_ns > want && c.frames > clock0_frames) {
                        const double s = static_cast<double>(c.ns - clock0_ns) * 1e-9;
                        const double ms = s * 1000.0 / static_cast<double>(c.frames - clock0_frames);
                        NXLOG_I("input", "frame clock: %llu frames in %.2f s = %.2f ms per frame (%.1f fps)",
                                static_cast<unsigned long long>(c.frames - clock0_frames), s, ms, 1000.0 / ms);
                        ++stage;
                        clock0_ns = c.ns;
                        clock0_frames = c.frames;
                    }
                }
            }
        }
    }
    // Mouse camera: capture the pointer (relative mode, raw and unaccelerated counts) while the game has the focus and no
    // page is open. The field camera turns by the counts themselves; everything else gets them as right-stick deflection.
    // [xc3] mouse_capture = 0 leaves the pointer to the game.
    static const bool ini_mouse_cam = nxrt::config_get_bool("xc3", "mouse_capture", true);
    const bool mouse_cam = ini_mouse_cam && nxrt::play::live_pad_config().mouse_camera_capture;
    // The gain is the F1 page's [mouse] stick_scale (controls.ini), read live so its slider needs no restart.
    static const bool mouse_invert_y = nxrt::config_get_bool("xc3", "mouse_invert_y", false);
    static bool mouse_held = false;
    const bool want_mouse = mouse_cam && own != nullptr && focused && !menu_blocked;
    if (want_mouse != mouse_held) {
        mouse_held = want_mouse;
        nxrt::play::set_external_mouse_capture(mouse_held);
        nxrt::platform::set_relative_mouse(mouse_held);
        if (mouse_held) nxrt::input::mouse_delta_take();   // drop whatever piled up before the capture
        NXLOG_I("input", "mouse camera %s", mouse_held ? "on (pointer captured)" : "off");
    }
    // one line the first time a mapped key is down, so a hands-on session can be told from "the keyboard is not seen"
    static bool said_focus = false;
    if (!said_focus && own && (down('W') || down(VK_SPACE) || down(VK_RETURN) || down(VK_ESCAPE) || down('A'))) {
        said_focus = true;
        NXLOG_I("input", "keyboard seen: window %p, foreground %p (%s)", static_cast<void *>(own), static_cast<void *>(fg),
                focused ? "keys go to the game" : "the game does not have the focus: keys are ignored");
    }
    if (focused && !menu_blocked) {
        // The keyboard and mouse buttons are not read here: play mode's binding engine owns them (kPlaySettingsText in
        // xc3ns2_play_defaults.h, rebindable in the F1 page). PlaySource would merge the engine's output itself, but this source
        // replaces PlaySource on purpose (see the set_input_source call below), so ask the engine directly.
        uint64_t eb = 0;
        float blx = 0, bly = 0, brx = 0, bry = 0;
        if (nxrt::play::binding_output(nxrt::FrameLimiter::now_ns(), &eb, &blx, &bly, &brx, &bry)) {
            kb |= eb;
            if (blx != 0.0f || bly != 0.0f) {
                kx += static_cast<int>(std::lround(blx * 32767.0f));
                ky += static_cast<int>(std::lround(bly * 32767.0f));
            }
            if (brx != 0.0f || bry != 0.0f) {
                klx += static_cast<int>(std::lround(brx * 32767.0f));
                kly += static_cast<int>(std::lround(bry * 32767.0f));
            }
        }
        const bool field_takes_mouse = does_field_camera_take_mouse();
        if (field_takes_mouse) mouse_moved = g_mouse_turned_field.exchange(false, std::memory_order_relaxed);
        if (mouse_held && !field_takes_mouse) {
            // This source is polled every 5 ms but the game samples the pad once a frame (~16.7 ms), so the counts have to
            // outlive the tick that read them: summing them into a decaying accumulator keeps roughly a frame of motion
            // instead of handing the game only the last 5 ms of it (which is what made the camera crawl).
            static double acc_x = 0.0, acc_y = 0.0;
            const nxrt::input::MouseDelta d = nxrt::input::mouse_delta_take();
            if (d.dx != 0.0 || d.dy != 0.0) mouse_moved = true;
            acc_x += d.dx;
            acc_y += d.dy;
            const double full = (std::max)(1.0, static_cast<double>(nxrt::play::live_pad_config().mouse_stick_scale));

            // The game adds "stick * speed" to the camera every frame without a delta time, so a stick fed from a time-based
            // accumulator turns the view faster the higher the frame rate (issue #69: "above 30 fps the view turns faster").
            // Normalise the stick to a 60 Hz frame, the rate the default sensitivity was tuned at, so 30, 60 and 120 fps all turn
            // the same amount for the same mouse movement. The period comes from play mode's frame clock - frame_boundary_tick,
            // one tick per presented frame, the only frame counter XC3 has (stats().frames counts Update hook calls and never
            // moves here) - smoothed, and falls back to 1.0 while it is unknown.
            static uint64_t last_frame = ~0ull;
            static uint64_t last_frame_ns = 0;
            static double frame_s = 1.0 / 60.0;
            const nxrt::play::FrameClock clock = nxrt::play::frame_clock();
            const uint64_t frame = clock.frames;
            const uint64_t now = clock.ns != 0 ? clock.ns : nxrt::FrameLimiter::now_ns();
            if (frame != last_frame) {
                if (last_frame != ~0ull && last_frame_ns != 0 && now > last_frame_ns) {
                    const double measured = static_cast<double>(now - last_frame_ns) * 1e-9;
                    // Ignore stalls (loading, a shader compile) and impossible values: they are not the frame rate.
                    if (measured > 0.002 && measured < 0.2) frame_s = frame_s * 0.8 + measured * 0.2;
                }
                last_frame = frame;
                last_frame_ns = now;
            }
            // The bounds are a guard against a nonsense measurement, not a design choice, so they sit at the edges of what a
            // playable frame rate is: 0.05..3.0 covers 20..1200 fps, and 20 is where a scene that slow has other problems. The
            // ceiling was 2.0 (= exactly 30 fps) until an in-game 30 fps run settled at 35.5 ms and saturated it.
            const double frame_scale = std::clamp(frame_s * 60.0, 0.05, 3.0);

            // Counts past full deflection used to be clamped away, which is what "a fast flick stops early" is: keep the excess and
            // hand it out over the next few frames instead (at most two, so a flick never feels like it keeps sliding).
            static double carry_x = 0.0, carry_y = 0.0;
            const double dy = mouse_invert_y ? -acc_y : acc_y;
            const double want_x = acc_x * frame_scale / full + carry_x;
            const double want_y = -dy * frame_scale / full + carry_y;
            const double out_x = std::clamp(want_x, -1.0, 1.0);
            const double out_y = std::clamp(want_y, -1.0, 1.0);
            carry_x = std::clamp(want_x - out_x, -2.0, 2.0);
            carry_y = std::clamp(want_y - out_y, -2.0, 2.0);
            if (out_x != 0.0 || out_y != 0.0) {
                klx += static_cast<int>(std::lround(out_x * 32767.0));
                kly += static_cast<int>(std::lround(out_y * 32767.0));
            }
            // XC3_MOUSE_DEBUG=1: twice a second, what the camera actually got. The instrument for the 30/60/120 fps A/B.
            static const bool mouse_dbg = std::getenv("XC3_MOUSE_DEBUG") != nullptr;
            if (mouse_dbg) {
                static uint64_t said_ns = 0;
                if (now - said_ns > 500000000ull) {
                    said_ns = now;
                    NXLOG_I("input", "mouse: frame %.2f ms scale %.2f counts %.1f,%.1f stick %.2f,%.2f carry %.2f,%.2f",
                            frame_s * 1000.0, frame_scale, acc_x, acc_y, out_x, out_y, carry_x, carry_y);
                }
            }
            acc_x *= 0.55;      // ~10 ms of memory: a frame's worth at 60 fps, and no leftover after a stop
            acc_y *= 0.55;
        }
    }
    if (focused) {
        // F12: write the next presented frame as shots_manual/shot_NNNN.png (RGBA8). Works any time, also mid-cutscene.
        // NXRT_SHOT_BURST=N makes one press take the next N frames: a flicker that lasts a few frames cannot be caught by
        // hand, and a run of consecutive PNGs shows whether a part vanishes, moves or tears.
        static const int shot_burst = [] {
            const char* s = std::getenv("NXRT_SHOT_BURST");
            const int n = s ? std::atoi(s) : 1;
            return n > 0 ? n : 1;
        }();
        // NXRT_SHOT_RAW=1: the burst writes half-resolution raw RGBA instead of PNG. A 1440p PNG takes 200-300 ms to encode
        // and the capture is one slot, so at 60 fps only every tenth frame of a burst survives; raw frames come out in order
        // and consecutive, which is what a flicker that alternates per frame needs.
        static const bool shot_raw = std::getenv("NXRT_SHOT_RAW") != nullptr;
        const bool f12 = down(VK_F12) || tapped(VK_F12);
        if (f12 && !f12_was_down) {
            f12_left = shot_burst;
            shot_raw_have = false;
            shot_raw_idx = 0;
            NXLOG_I("input", "F12: %d frame(s) into %s", shot_burst, shot_raw ? "shots_raw" : "shots_manual");
        }
        f12_was_down = f12;
        const bool f3 = down(VK_F3) || tapped(VK_F3);
        if (f3 && !f3_was_down) {
            if (down(VK_SHIFT)) xc3::nav::cycle_color();
            else                xc3::nav::toggle();
        }
        f3_was_down = f3;
        static bool f4_was_down = false;
        const bool f4 = down(VK_F4) || tapped(VK_F4);
        if (f4 && !f4_was_down) nxrt::play::toggle_picker();
        f4_was_down = f4;
        static bool f5_was_down = false;
        const bool f5 = down(VK_F5) || tapped(VK_F5);
        if (f5 && !f5_was_down) {
            if (down(VK_CONTROL))    xc3::voice::toggle_log();
            else if (down(VK_SHIFT)) xc3::voice::cycle_density();
            else                     xc3::voice::toggle();
        }
        f5_was_down = f5;
        if (xc3::voice::debug_enabled()) {
            static bool f6_was_down = false;
            const bool f6 = down(VK_F6) || tapped(VK_F6);
            if (f6 && !f6_was_down) xc3::voice::trigger_mock(0);
            f6_was_down = f6;
            static bool f7_was_down = false;
            const bool f7 = down(VK_F7) || tapped(VK_F7);
            if (f7 && !f7_was_down) xc3::voice::trigger_mock(1);
            f7_was_down = f7;
            static bool f8_was_down = false;
            const bool f8 = down(VK_F8) || tapped(VK_F8);
            if (f8 && !f8_was_down) xc3::voice::toggle_mock_combat_mode();
            f8_was_down = f8;
        }
        // Rebindable keyboard party-leader cycling (F1 menu: SetA1..SetA4, defaults [ ] ; ').
        // Gated by [xc3] party_switch (F1 > Gameplay toggle) so moonjump-style LB+South cheats are not stolen.
        {
            xc3::party::sync_enabled();
            static bool party_act_init = false;
            static uint64_t party_act_prev[4] = {};
            static constexpr nxrt::play::Act kPartyActs[4] = {
                nxrt::play::Act::SetA1, nxrt::play::Act::SetA2,
                nxrt::play::Act::SetA3, nxrt::play::Act::SetA4,
            };
            static constexpr xc3::party::CycleMode kPartyModes[4] = {
                xc3::party::CycleMode::PrevDriver, xc3::party::CycleMode::NextDriver,
                xc3::party::CycleMode::PrevBlade,  xc3::party::CycleMode::NextBlade,
            };
            const bool party_on = xc3::party::enabled();
            for (int i = 0; i < 4; ++i) {
                const uint64_t cur = nxrt::play::act_activations(static_cast<int>(kPartyActs[i]));
                if (party_on && party_act_init && !menu_blocked && cur != party_act_prev[i]) {
                    xc3::party::request_cycle(kPartyModes[i]);
                    NXLOG_I("party", "keyboard binding: cycle mode %d requested", static_cast<int>(kPartyModes[i]));
                }
                party_act_prev[i] = cur;
            }
            party_act_init = true;
        }
        if (shot_raw) {
            if (f12_left > 0 && shot_raw_have) {
                write_raw_frame();     // the buffer filled at the end of the previous frame
                --f12_left;
            }
            if (f12_left > 0 && g_renderer) {
                g_renderer->capture_next_frame(&shot_raw_buf, &shot_raw_w, &shot_raw_h);
                shot_raw_have = true;
                if (f12_left == 1) NXLOG_I("input", "F12: %d raw frame(s) written", shot_raw_idx);
            }
        } else if (f12_left > 0 && g_renderer) {
            char path[64];
            std::snprintf(path, sizeof path, "shots_manual\\shot_%04u.png", ++shots);
            CreateDirectoryA("shots_manual", nullptr);
            g_renderer->request_screenshot(path);
            if (--f12_left == 0) NXLOG_I("input", "F12: %u screenshots written", shots);
        }
        // F9 or Ctrl+F11: trace the next presented frame (plain F11 is fullscreen toggle in play mode).
        const bool trace_key = (down(VK_F9) || tapped(VK_F9)) || (down(VK_CONTROL) && (down(VK_F11) || tapped(VK_F11)));
        if (trace_key && !f11_was_down) {
            static const int trace_span = [] {
                const char* s = std::getenv("NXRT_TRACE_SPAN");
                return s ? std::atoi(s) : 0;
            }();
            if (trace_span > 0) {
                nxrt::nvn::backend_trace_frames(trace_span);
                NXLOG_I("input", "F9/Ctrl+F11: tracing the next %d frames", trace_span);
            } else {
                nxrt::nvn::backend_trace_next_frame();
                NXLOG_I("input", "F9/Ctrl+F11: tracing the next frame (render targets -> trace_t<id>_<fmt>.png here)");
            }
        }
        f11_was_down = trace_key;
    } else if (down(VK_F12) || down(VK_F9)) {
        // a hotkey is held but the window does not have the focus: say so once, so a session log can tell it apart from
        // "the hotkey is broken"
        static bool said = false;
        if (!said) {
            said = true;
            NXLOG_I("input", "hotkey seen, but the game window is not the foreground window: click the window first");
        }
    }
    // mouse -> touch (HANDOVER 86.14): the 3.0.0 guest ignores the pad's button bits, so the menu can still be driven by clicking
    // it. Left button down = one finger at the pointer, scaled from the window's client area to the 1280x720 touch screen.
    // XC3_NO_TOUCH=1 turns it off.
    static const bool touch_off = std::getenv("XC3_NO_TOUCH") != nullptr;
    if (!touch_off && focused && own && !menu_blocked) {
        POINT pt{};
        RECT rc{};
        if (::GetCursorPos(&pt) && ::ScreenToClient(own, &pt) && ::GetClientRect(own, &rc)) {
            const int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
            const bool lmb = (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            if (lmb && cw > 0 && ch > 0) {
                int tx = static_cast<int>(static_cast<long long>(pt.x) * 1280 / cw);
                int ty = static_cast<int>(static_cast<long long>(pt.y) * 720 / ch);
                tx = std::clamp(tx, 0, 1279);
                ty = std::clamp(ty, 0, 719);
                out.touch.count = 1;
                out.touch.fingers[0].id = 0;
                out.touch.fingers[0].x = static_cast<uint32_t>(tx);
                out.touch.fingers[0].y = static_cast<uint32_t>(ty);
                static bool said = false;
                if (!said) {
                    said = true;
                    NXLOG_I("input", "touch: mouse -> touch at %d,%d (client %dx%d)", tx, ty, cw, ch);
                }
            }
        }
    }
    // gamepad: play mode pumps SDL's event queue on the window-owning main thread (play.cpp keyboard_service),
    // which keeps pad discovery and state fresh without cross-thread SDL_PollEvent races.
    const nxrt::play::LivePadConfig pcfg = nxrt::play::live_pad_config();
    const bool confirm_swap = xc3::prompts::swap_confirm_active();
    int px = 0, py = 0, prx = 0, pry = 0;
    uint64_t pb = 0;
    uint8_t phys_face = 0;   // physical face positions: bit0=south(Xbox A/Sw B), bit1=east(Xbox B/Sw A), bit2=west(Xbox X/Sw Y), bit3=north(Xbox Y/Sw X)
    uint32_t raw_buttons = 0;   // the SDL button mask as the pads report it (XC3_PAD_DEBUG)
    uint32_t raw_unmapped = 0;  // the device's own mask, before SDL's gamepad mapping
    if (nxrt::input::gamepad_count()) {
        // SDL hands a pad that went away and came back a NEW instance id (a power-save drop, a Bluetooth hiccup, the
        // window losing the foreground and getting it again: the log shows "gamepad 3 added ... removed ... gamepad 4
        // added ..."). A cached id nothing answers to means no pad input for the rest of the run, which reads as "the
        // controller stopped working although it is fine", so keep the cached id only while the list still has it.
        nxrt::input::GamepadInfo list[8];
        const size_t n = nxrt::input::gamepad_list(list, 8);
        // Poll EVERY pad and merge the results; never let the first entry of the list veto the rest. Virtual Desktop
        // (and similar software) installs an "XBOX Synthetic Gamepad" that enumerates BEFORE the real pad and answers
        // every poll with zeros - taking list[0] then reads as "the controller is dead" while it is perfectly fine
        // (HANDOVER 40.43). Merging also survives SDL handing a re-attached pad a new instance id.
        static int last_active_kind = -1;
        static bool prev_south = false, prev_east = false;
        static bool south_swap_latch = false, east_swap_latch = false;
        bool any_south = false, any_east = false;
        int fallback_kind = -1;
        bool last_present = false;
        for (size_t i = 0; i < n; ++i) {
            nxrt::platform::GamepadRaw raw;
            if (!nxrt::platform::gamepad_poll(list[i].id, &raw)) continue;
            const int cur_kind = static_cast<int>(list[i].kind);
            if (cur_kind == last_active_kind) last_present = true;
            if (fallback_kind < 0 || (fallback_kind == 0 && cur_kind > 0)) fallback_kind = cur_kind;
            // SDL's gamepad mapping can report axes but no buttons at all (a synthetic pad, or a device it has no mapping for):
            // then the unmapped mask is the only thing left, so fall back to it (HANDOVER 86.11). The bit positions differ:
            // SDL's gamepad order has BACK 4 / START 6 / LB 9 / RB 10 / L3 7 / R3 8, a device's own order is the HID one
            // (LB 4 / RB 5 / BACK 6 / START 7 / L3 8 / R3 9), so the fallback maps by that.
            const uint32_t m = raw.buttons;
            const bool raw_mode = (m == 0 && raw.raw_buttons != 0);
            raw_buttons |= raw_mode ? raw.raw_buttons : m;
            raw_unmapped |= raw.raw_buttons;
            const bool pad_active = (m != 0 || raw.raw_buttons != 0 ||
                                     std::abs(raw.axes[0]) > 6000 || std::abs(raw.axes[1]) > 6000 ||
                                     std::abs(raw.axes[2]) > 6000 || std::abs(raw.axes[3]) > 6000 ||
                                     raw.axes[4] > 8000 || raw.axes[5] > 8000);
            if (pad_active) { last_active_kind = cur_kind; last_present = true; }
            auto has = [&](int bit) { return (m >> bit) & 1u; };
            auto hasr = [&](int bit) { return (raw.raw_buttons >> bit) & 1u; };
            // Face mapping, the same answer the button icons use (xc3::prompts::swap_confirm_active):
            // - Xbox/PlayStation with [prompts] confirm = south (the default): South=A (confirm), East=B (cancel), West=X, North=Y.
            // - [prompts] confirm = east, or a Switch pad / Switch style: the console's diamond (East=A, South=B, North=X, West=Y).
            // Per-button rising-edge latch prevents accidental misfire while the setting changes with a button held.
            const bool legacy_label_fallback = confirm_swap;
            auto map_face = [&](bool south, bool east, bool west, bool north) {
                if (south) phys_face |= 0x1u;
                if (east)  phys_face |= 0x2u;
                if (west)  phys_face |= 0x4u;
                if (north) phys_face |= 0x8u;
                if (south) any_south = true;
                if (east)  any_east = true;
                if (west)  pb |= btn(legacy_label_fallback ? kBtnX : kBtnY);
                if (north) pb |= btn(legacy_label_fallback ? kBtnY : kBtnX);
            };
            if (raw_mode) {
                map_face(hasr(0), hasr(1), hasr(2), hasr(3));
                if (hasr(4)) pb |= btn(kBtnL);
                if (hasr(5)) pb |= btn(kBtnR);
                if (hasr(6)) pb |= btn(kBtnMinus);
                if (hasr(7)) pb |= btn(kBtnPlus);
                if (hasr(8)) pb |= btn(kBtnStickL);
                if (hasr(9)) pb |= btn(kBtnStickR);
                if (hasr(11)) pb |= btn(kBtnUp);
                if (hasr(12)) pb |= btn(kBtnDown);
                if (hasr(13)) pb |= btn(kBtnLeft);
                if (hasr(14)) pb |= btn(kBtnRight);
            } else {
                map_face(has(0), has(1), has(2), has(3));
                if (has(9)) pb |= btn(kBtnL);
                if (has(10)) pb |= btn(kBtnR);
                if (has(6)) pb |= btn(kBtnPlus);
                if (has(4)) pb |= btn(kBtnMinus);
                if (has(7)) pb |= btn(kBtnStickL);
                if (has(8)) pb |= btn(kBtnStickR);
                if (has(11)) pb |= btn(kBtnUp);
                if (has(12)) pb |= btn(kBtnDown);
                if (has(13)) pb |= btn(kBtnLeft);
                if (has(14)) pb |= btn(kBtnRight);
            }
            if (raw.axes[4] > 8000) pb |= btn(kBtnZL);
            if (raw.axes[5] > 8000) pb |= btn(kBtnZR);
            // sticks: keep the largest deflection any pad reports, so a second (silent) pad cannot zero a real one
            if (raw.axes[0] * raw.axes[0] > px * px) px = raw.axes[0];
            { const int v = -raw.axes[1]; if (v * v > py * py) py = v; }   // SDL y is down-positive, hid y is up-positive
            if (raw.axes[2] * raw.axes[2] > prx * prx) prx = raw.axes[2];
            { const int v = -raw.axes[3]; if (v * v > pry * pry) pry = v; }
        }
        const bool want_swap_ab = confirm_swap;
        if (any_south) {
            if (!prev_south) south_swap_latch = want_swap_ab;
            pb |= btn(south_swap_latch ? kBtnA : kBtnB);
        }
        if (any_east) {
            if (!prev_east) east_swap_latch = want_swap_ab;
            pb |= btn(east_swap_latch ? kBtnB : kBtnA);
        }
        prev_south = any_south;
        prev_east = any_east;
        if (!last_present) last_active_kind = -1;
        xc3::prompts::note_pad_kind(last_active_kind >= 0 ? last_active_kind : fallback_kind);
        // What the pad reports, before anything is applied: the F1 calibration shows it and stores the rest position.
        nxrt::play::publish_raw_left_stick(static_cast<float>(px) / 32767.0f, static_cast<float>(py) / 32767.0f);
        // A worn stick rests off zero, and a radial dead zone cannot fix that: it removes the small signal but the axis
        // still leans one way, so "push back" becomes a slow walk (issue #76). Subtract the measured centre first.
        nxrt::play::publish_raw_right_stick(static_cast<float>(prx) / 32767.0f, static_cast<float>(pry) / 32767.0f);
        px = std::clamp(px - pcfg.ls_center_x, -32767, 32767);
        py = std::clamp(py - pcfg.ls_center_y, -32767, 32767);
        prx = std::clamp(prx - pcfg.rs_center_x, -32767, 32767);
        pry = std::clamp(pry - pcfg.rs_center_y, -32767, 32767);
        auto apply_deadzone = [](int &sx, int &sy, float dz, float max_travel) {
            const float fx = static_cast<float>(sx) / 32767.0f;
            const float fy = static_cast<float>(sy) / 32767.0f;
            const float mag = std::sqrt(fx * fx + fy * fy);
            if (mag <= dz || dz >= 0.99f) { sx = 0; sy = 0; return; }
            const float span = (std::max)(0.05f, max_travel - dz);
            const float sc = (std::min)(1.0f, (mag - dz) / span) / mag;
            sx = std::clamp(static_cast<int>(std::lround(fx * sc * 32767.0f)), -32767, 32767);
            sy = std::clamp(static_cast<int>(std::lround(fy * sc * 32767.0f)), -32767, 32767);
        };
        apply_deadzone(px, py, pcfg.stick_deadzone, pcfg.stick_max);
        apply_deadzone(prx, pry, pcfg.right_deadzone, 1.0f);
        if (prx || pry) {
            prx = std::clamp(static_cast<int>(std::lround(static_cast<float>(prx) * pcfg.look_sens)), -32767, 32767);
            pry = std::clamp(static_cast<int>(std::lround(static_cast<float>(pry) * pcfg.look_sens)), -32767, 32767);
            if (pcfg.invert_y) pry = -pry;
        }
    }
    // XC3_PAD_DEBUG: what the pads report BEFORE the mapping, logged when the raw button mask changes (and every 3 s while a
    // pad is deflected). A pad whose sticks move but whose mask stays 0 is an SDL-level problem (mapping/instance), not ours;
    // a non-zero mask that does not reach the game is our mapping. HANDOVER 86.11.
    static const bool pad_dbg = std::getenv("XC3_PAD_DEBUG") != nullptr;
    if (pad_dbg && nxrt::input::gamepad_count()) {
        static uint32_t last_mask = 0xffffffffu;
        static uint64_t last_ns = 0;
        static uint32_t shown = 0;
        const uint64_t now = nxrt::platform::ticks_ns();
        const bool moved = px || py || prx || pry;
        if (raw_buttons != last_mask || (moved && now - last_ns > 3000000000ull)) {
            last_mask = raw_buttons;
            last_ns = now;
            if (shown++ < 400)
                NXLOG_I("input", "pad raw: mask=0x%x (unmapped 0x%x) pads=%zu mapped=0x%llx sticks %d,%d %d,%d",
                        raw_buttons, raw_unmapped, nxrt::input::gamepad_count(), static_cast<unsigned long long>(pb), px, py, prx, pry);
        }
    }
    // XC3_PAD_SWAP=1: diagnostic. Map the four face buttons onto the four direction bits, so "pressing A moves the cursor up"
    // tells a pad that never arrives apart from a guest that ignores bits 0..3 (HANDOVER 86.12).
    // XC3_PAD_ALL=1: diagnostic. Any face button also sets EVERY button bit 0..15, so one press tells "the guest's confirm bit is
    // somewhere in 0..15" apart from "the guest never looks at this field" (HANDOVER 86.13).
    static const bool pad_all = std::getenv("XC3_PAD_ALL") != nullptr;
    if (pad_all && (pb & (btn(kBtnA) | btn(kBtnB) | btn(kBtnX) | btn(kBtnY)))) pb |= 0xffffffull;   // 0..23: buttons and stick directions
    static const bool pad_swap = std::getenv("XC3_PAD_SWAP") != nullptr;
    if (pad_swap) {
        const uint64_t face = pb & (btn(kBtnA) | btn(kBtnB) | btn(kBtnX) | btn(kBtnY));
        if (face & btn(kBtnA)) pb |= btn(kBtnUp);
        if (face & btn(kBtnB)) pb |= btn(kBtnDown);
        if (face & btn(kBtnX)) pb |= btn(kBtnLeft);
        if (face & btn(kBtnY)) pb |= btn(kBtnRight);
    }
    // [prompts] style = auto follows the device used last. The play layer tracks that from its own frame hook, which this game does not
    // have, so it would stay "keyboard" for the whole session once a key had been pressed; report it from here instead.
    {
        static int last = -1;
        const bool pad_now = (pb != 0) || px != 0 || py != 0 || prx != 0 || pry != 0;
        const bool kbm_now = (kb != 0) || mouse_moved;
        const int dev = pad_now ? 2 : (kbm_now ? 1 : last);
        if (dev >= 0 && dev != last) {
            last = dev;
            xc3::prompts::note_last_device(dev);
        }
    }
    const uint64_t b_all = kb | pb;
    const int sx = kx ? kx : px, sy = ky ? ky : py, rx = klx ? klx : prx, ry = kly ? kly : pry;
    // Gamepad chords for 3D Navigation (Minus+Plus stays the F1 menu), remappable in F1 > Overlay > Controller Shortcuts:
    //   [xc3] nav_pad_toggle (default ZL + L3) = toggle 3D nav mode (F3)
    //   [xc3] nav_pad_picker (default ZL + R3) = open/close 3D nav destination picker (F4)
    // ZL + R3 is also the game's own camera reset (issue #10). With [xc3] nav_pad_hold (default on) a chord acts only once
    // it is held for kChordHoldNs; the buttons that completed it are kept from the game meanwhile, and a shorter press is
    // handed over on release as a kChordTapNs press of the whole chord (long enough for a 30 Hz guest poll), so the game's
    // own use of the same buttons keeps working. With F1 or the picker open the game sees no pad input, so a chord acts at once.
    static uint64_t nav_pad_prev = 0;
    static uint64_t nav_pad_mask = 0;
    static uint64_t nav_pad_inject = 0;
    {
        struct ChordState {
            uint64_t bits = 0;       // the chord (0: off)
            uint64_t since = 0;      // the chord went down and has not acted yet (0: nothing pending)
            uint64_t withheld = 0;   // the buttons that completed it, kept from the game while it is pending or after it acted
            bool fired = false;      // the hold acted; the withheld buttons stay away from the game until released
            uint64_t tap_until = 0;  // a short press is being handed to the game until this time
        };
        static ChordState chords[2];   // 0: nav toggle, 1: picker
        static bool hold = true;
        static uint64_t next_read = 0;
        constexpr uint64_t kChordHoldNs = 450ull * 1000000ull;
        constexpr uint64_t kChordTapNs = 100ull * 1000000ull;
        const uint64_t now = nxrt::platform::ticks_ns();
        if (now >= next_read) {   // F1 writes the keys live; re-read twice a second
            next_read = now + 500ull * 1000000ull;
            const uint64_t t = xc3_pad_chord(nxrt::config_get_str("xc3", "nav_pad_toggle", "zl+lstick"), "nav_pad_toggle");
            const uint64_t k = xc3_pad_chord(nxrt::config_get_str("xc3", "nav_pad_picker", "zl+rstick"), "nav_pad_picker");
            if (t != chords[0].bits) chords[0] = ChordState{t};
            if (k != chords[1].bits) chords[1] = ChordState{k};
            hold = nxrt::config_get_bool("xc3", "nav_pad_hold", true);
        }
        const uint64_t fresh_pb = pb & ~nav_pad_prev;
        nav_pad_inject = 0;
        for (int i = 0; i < 2; ++i) {
            ChordState& c = chords[i];
            if (!c.bits) continue;
            auto act = [&] {
                if (i == 0) xc3::nav::toggle();
                else nxrt::play::toggle_picker();
            };
            const bool down = (pb & c.bits) == c.bits;
            const bool fresh = down && (fresh_pb & c.bits);
            // the nav toggle keeps its old rule: not while F1 or the picker is open
            const bool allowed = i == 1 || !menu_blocked;
            if (fresh && allowed && (!hold || menu_blocked)) {
                act();
                nav_pad_mask |= c.bits;
                c.since = 0;
            } else if (fresh && allowed && hold && !c.since && !c.fired) {
                c.since = now ? now : 1;
                c.withheld = fresh_pb & c.bits;
            }
            if (c.since || c.fired) {
                if ((pb & c.withheld) != c.withheld) {
                    // let go before the hold: the press belongs to the game after all
                    if (c.since && !c.fired) c.tap_until = now + kChordTapNs;
                    c.since = 0;
                    c.fired = false;
                    c.withheld = 0;
                } else {
                    if (c.since && down && now - c.since >= kChordHoldNs) {
                        act();
                        c.since = 0;
                        c.fired = true;
                        NXLOG_I("input", "%s chord held: %s", i == 0 ? "nav toggle" : "picker", i == 0 ? "3D nav toggled" : "destination picker toggled");
                    }
                    nav_pad_mask |= c.withheld;
                }
            }
            if (now < c.tap_until) nav_pad_inject |= c.bits;
        }
        nav_pad_mask &= pb;
        nav_pad_prev = pb;
    }
    // Gamepad chords for on-the-fly leader switching (LB + physical face buttons):
    //   LB + West  (Xbox X / Switch Y) = previous active Driver
    //   LB + East  (Xbox B / Switch A) = next active Driver
    //   LB + South (Xbox A / Switch B) = previous Blade (field only)
    //   LB + North (Xbox Y / Switch X) = next Blade (field only)
    // While LB is held in-game (not in menus), face buttons are suppressed from reaching the game until released.
    // Off when [xc3] party_switch = false so LB+South reaches the game (e.g. moonjump cheats).
    static xc3::party::ChordState leader_chord;
    {
        xc3::party::sync_enabled();
        const uint64_t all_face = btn(kBtnA) | btn(kBtnB) | btn(kBtnX) | btn(kBtnY);
        const bool lb_held = (pb & btn(kBtnL)) != 0;
        const bool rb_held = (pb & btn(kBtnR)) != 0;
        const bool party_on = xc3::party::enabled();
        xc3::party::set_pad_modifiers(party_on && lb_held && !menu_blocked, rb_held);
        const bool ready = party_on && !menu_blocked && xc3::party::is_chord_ready();
        const xc3::party::CycleMode trig =
            xc3::party::poll_leader_chord(leader_chord, ready, lb_held, phys_face, pb, all_face);
        if (trig != xc3::party::CycleMode::None) {
            xc3::party::request_cycle(trig);
            NXLOG_I("party", "LB+face chord: cycle mode %d requested", static_cast<int>(trig));
        }
    }
    const uint64_t menu_mask = nxrt::play::note_external_pad(b_all, sx, sy, rx, ry) | nav_pad_mask | leader_chord.pad_mask;
    if (menu_blocked) return;
    const uint64_t b = (b_all & ~menu_mask) | nav_pad_inject;
    if (!b && !sx && !sy && !rx && !ry) return;
    // player 1 and the handheld entry the service also fills (XC3 asks for both)
    for (uint32_t slot : {0u, 9u}) {
        NpadInput &p = out.npad[slot];
        p.buttons |= b;
        if (sx || sy) { p.left.x = sx; p.left.y = sy; }
        if (rx || ry) { p.right.x = rx; p.right.y = ry; }
    }
}


// ---- replay routes (tools/run/route.ps1) ---------------------------------------------------------------
// A route is the input of one run written down: XC3_ROUTE_OUT=<file> records what the game saw (one line per change,
// milliseconds since the recorder started), XC3_ROUTE=<file> plays it back. Comparing two builds needs the same scene,
// and the same buttons at the same milliseconds is what gets there: two runs of the same XC3_PRESS script landed 4100
// and 736 draws/frame apart on 2026-11-20 (HANDOVER 228).
//
//   +1200 A            press A at 1.2 s
//   -1450 A            release A at 1.45 s
//   L3000 0 32767      left stick to (0, 32767) at 3.0 s, held until the next L/R line
namespace route {
struct Bit { const char *name; uint64_t bit; };
const Bit kBits[] = {{"A", nxrt::hid::btn(nxrt::hid::kBtnA)},     {"B", nxrt::hid::btn(nxrt::hid::kBtnB)},
                     {"X", nxrt::hid::btn(nxrt::hid::kBtnX)},     {"Y", nxrt::hid::btn(nxrt::hid::kBtnY)},
                     {"PLUS", nxrt::hid::btn(nxrt::hid::kBtnPlus)}, {"MINUS", nxrt::hid::btn(nxrt::hid::kBtnMinus)},
                     {"L", nxrt::hid::btn(nxrt::hid::kBtnL)},     {"R", nxrt::hid::btn(nxrt::hid::kBtnR)},
                     {"ZL", nxrt::hid::btn(nxrt::hid::kBtnZL)},   {"ZR", nxrt::hid::btn(nxrt::hid::kBtnZR)},
                     {"DPD", nxrt::hid::btn(nxrt::hid::kBtnDown)}, {"DPU", nxrt::hid::btn(nxrt::hid::kBtnUp)},
                     {"DPL", nxrt::hid::btn(nxrt::hid::kBtnLeft)}, {"DPR", nxrt::hid::btn(nxrt::hid::kBtnRight)}};
struct Rec {
    std::mutex mu;
    FILE *f = nullptr;
    bool init = false;
    std::chrono::steady_clock::time_point t0;
    uint64_t btn = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
};
Rec &rec() {
    static Rec r;
    return r;
}
// One origin for recording and playback, set when the input source goes live in main: the hid service only samples
// the source once the game asks for input (about 6 s in), so a recorder that started its own clock at the first
// sample wrote +880 for a press scheduled at 7 s, and a playback that started at its thread's start fired 6 s early.
std::chrono::steady_clock::time_point g_route_t0;
long long ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}
struct Ev { long long ms = 0; char kind = 'B'; bool down = false; uint64_t bit = 0; int32_t x = 0, y = 0; };
}  // namespace route

void route_record(const nxrt::hid::InputSnapshot &s) {
    static const char *path = [] {
        const char *p = std::getenv("XC3_ROUTE_OUT");
        return (p && *p) ? p : nullptr;
    }();
    if (!path) return;
    route::Rec &r = route::rec();
    std::lock_guard<std::mutex> lk(r.mu);
    const uint64_t buttons = s.npad[0].buttons;
    const int32_t lx = s.npad[0].left.x, ly = s.npad[0].left.y, rx = s.npad[0].right.x, ry = s.npad[0].right.y;
    if (!r.init) {
        r.init = true;
        r.t0 = std::chrono::steady_clock::now();
        r.f = std::fopen(path, "wb");
        if (r.f) std::fprintf(r.f, "# xc3 route v1, recorded by XC3_ROUTE_OUT; play it with XC3_ROUTE\n");
        r.btn = buttons;
        r.lx = lx; r.ly = ly; r.rx = rx; r.ry = ry;
        return;
    }
    if (!r.f) return;
    const long long ms = route::ms_since(route::g_route_t0);
    for (const route::Bit &b : route::kBits)
        if ((buttons ^ r.btn) & b.bit) std::fprintf(r.f, "%c%lld %s\n", (buttons & b.bit) ? '+' : '-', ms, b.name);
    r.btn = buttons;
    if (lx != r.lx || ly != r.ly) { std::fprintf(r.f, "L%lld %d %d\n", ms, lx, ly); r.lx = lx; r.ly = ly; }
    if (rx != r.rx || ry != r.ry) { std::fprintf(r.f, "R%lld %d %d\n", ms, rx, ry); r.rx = rx; r.ry = ry; }
    std::fflush(r.f);   // a route whose run ends with the window closed still has its tail on disk
}

// Reads the file and drives the source on its own thread. Unknown lines are skipped (a route is data, not a program).
static void route_start(const std::shared_ptr<nxrt::hid::ManualInputSource> &src, const char *path) {
    FILE *f = std::fopen(path, "rb");
    if (!f) {
        std::fprintf(stderr, "route: cannot open %s\n", path);
        return;
    }
    std::vector<route::Ev> evs;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p || *p == '#' || *p == '\r' || *p == '\n') continue;
        route::Ev e;
        if (*p == '+' || *p == '-') {          // a button edge
            e.down = *p == '+';
            char name[32] = {};
            if (std::sscanf(p + 1, "%lld %31s", &e.ms, name) != 2) continue;
            for (const route::Bit &b : route::kBits)
                if (!std::strcmp(b.name, name)) e.bit = b.bit;
            if (!e.bit) continue;
        } else if (*p == 'L' || *p == 'R') {   // a stick position
            e.kind = *p;
            if (std::sscanf(p + 1, "%lld %d %d", &e.ms, &e.x, &e.y) != 3) continue;
        } else {
            continue;
        }
        evs.push_back(e);
    }
    std::fclose(f);
    long long delay = 0;
    if (const char *d = std::getenv("XC3_ROUTE_DELAY")) delay = std::atoll(d);
    std::fprintf(stderr, "route: %zu events from %s, starting at +%lld ms\n", evs.size(), path, delay);
    std::thread([src, evs, delay] {
        const auto start = route::g_route_t0;
        for (const route::Ev &e : evs) {
            std::this_thread::sleep_until(start + std::chrono::milliseconds(delay + e.ms));
            if (e.kind == 'B') {
                if (e.down) src->press(0, e.bit);
                else src->release(0, e.bit);
            } else {
                src->stick(0, e.kind == 'R', e.x, e.y);
            }
        }
    }).detach();
}

}  // namespace

// Model-spawn probe (XC3_MODEL_PROBE=1): log the engine's model creation and resource loading with their raw arguments, and
// for every argument that points into the guest's memory the first bytes as hex text. A model that never appears in the
// frame is either never created (this probe stays silent for it) or created and culled (it shows up here). Answers the
// "did the game even ask for it?" half of HANDOVER 19.9 before anything in the renderer is touched.
static void model_probe_dump(const char *what, int n, Ctx *c) {
    std::fprintf(stderr, "model probe %s #%d:", what, n);
    for (int i = 0; i < 4; ++i) {
        const uint64_t v = c->x[i];
        std::fprintf(stderr, " x%d=0x%llx", i, static_cast<unsigned long long>(v));
        if (v > 0x7000000000ull && v < 0x8000000000ull) {   // a guest pointer: show what it points at
            const uint8_t *p = reinterpret_cast<const uint8_t *>(v);
            char txt[33];
            for (int k = 0; k < 32; ++k) {
                const uint8_t ch = p[k];
                txt[k] = (ch >= 32 && ch < 127) ? static_cast<char>(ch) : '.';
            }
            txt[32] = 0;
            std::fprintf(stderr, " [%s]", txt);
        }
    }
    std::fprintf(stderr, "\n");
}

// Arms the probe: hits the site hooks for ml::Scn::createMdl and the launcher's resource loader, both of which are already
// in build\sites-main.txt (so no re-lift is needed), and prints a running count every second so the log shows WHEN a scene
// created its models.
static void arm_model_probe(uint64_t main_base) {
    static std::atomic<int> n_mdl{0}, n_res{0}, n_alloc{0};
    nxrt::hook_add_entry(main_base + 0x7409ac, [](Ctx *c, uint64_t, void *) -> int {   // ml::Scn::createMdl
        const int n = n_mdl.fetch_add(1) + 1;
        if (n <= 120) model_probe_dump("createMdl", n, c);
        return 0;
    });
    nxrt::hook_add_entry(main_base + 0x1254, [](Ctx *c, uint64_t, void *) -> int {     // apps::FrameworkLauncher::mlthFnLoadResource
        const int n = n_res.fetch_add(1) + 1;
        if (n <= 120) model_probe_dump("loadResource", n, c);
        return 0;
    });
    std::fprintf(stderr, "model probe armed (createMdl 0x7409ac, loadResource 0x1254)\n");
    std::thread([&] {
        for (int t = 1; t <= 600; ++t) {
            Sleep(1000);
            std::fprintf(stderr, "model probe t=%ds: createMdl=%d loadResource=%d\n", t, n_mdl.load(), n_res.load());
        }
    }).detach();
}

// ---- frame rate (HANDOVER 55) -----------------------------------------------------------------------------------------------
// The game steps `interval x vsync period` per frame: the interval is 2 (set at boot, main+0xb75c40) and the period is the 1/60 the
// graphics device's virtual returns, a single float in rodata (0x7100f65a44). One frame therefore advances 1/30 s whatever the present
// rate, so 60 Hz runs the game at 2x and 120 Hz at 4x (the stairs run ends off the platform). [xc3] fps = 60|120 rewrites that float to
// 1 / (2 x fps): the step becomes 1/fps per frame and the game keeps real time. 0 (the default) leaves the game exactly as it is.
// (NS1 does the same through a patch page: frame_rate.c xc3_rate_store, patches-v301.txt set xc3fps. Their build reads the period through
// the virtual every frame; ours has to be checked - if the game caches it at boot, this write lands before the read either way.)
static nxrt::FrameLimiter *g_frame_limiter = nullptr;   // the play-mode limiter: its measured interval is the display time
static std::atomic<float> g_fps_limiter_step{1.0f / 60.0f};
static std::atomic<float> g_fps_game_step{1.0f / 60.0f};
static uint64_t g_fps_main_base = 0;

// Retail 3.0.1 vsync-period virtual override (main+0xba1320, vtable slot +0xc8 at main+0xe62780; zero direct BL callers).
// Separates NS1-style dual words without binary patching:
//   - renderSyncSys limiter (lr = main+0xb8eb4c / 0xb8ebd0) receives exact target step (1/90 gameplay, 1/60 cutscene), never self-locking;
//   - getFrameStep (0xb865bc, 0xb8e540) receives the 5-frame real-time moving average so gameplay/hair/cloth keep 1.0x real time.
static void host_vsync_period_301(::Ctx *c) {
    const uint64_t mb = g_fps_main_base;
    int32_t iv = 1;
    const uint64_t iv_addr = mb + 0xe95460;   // retail 3.0.1 vsync interval (written to 1 at boot by 0x735300)
    if (nxrt::mem::is_mapped(iv_addr, 4)) {
        std::memcpy(&iv, reinterpret_cast<const void *>(iv_addr), 4);
    }
    if (iv <= 0) iv = 2;   // matches cbz w8 -> 2*period in renderSyncSys (0xb8eba0)
    const uint64_t lr = c->x[30];
    const bool is_limiter = (lr == mb + 0xb8eb4c || lr == mb + 0xb8ebd0);
    static std::atomic<uint64_t> seen[8] = {};
    static std::atomic<int> nseen{0};
    bool known = false;
    const int n = nseen.load(std::memory_order_relaxed);
    for (int i = 0; i < n && i < 8; ++i) {
        if (seen[i].load(std::memory_order_relaxed) == lr) { known = true; break; }
    }
    if (!known && n < 8) {
        const int idx = nseen.fetch_add(1, std::memory_order_relaxed);
        if (idx < 8) {
            seen[idx].store(lr, std::memory_order_relaxed);
            NXLOG_I("xc3", "vsync_period(0xba1320): caller lr=0x%llx (main+0x%llx) role=%s iv=%d",
                    static_cast<unsigned long long>(lr), static_cast<unsigned long long>(lr - mb),
                    is_limiter ? "renderSyncSys-limiter" : "game-step", iv);
        }
    }
    const float step = is_limiter ? g_fps_limiter_step.load(std::memory_order_relaxed)
                                  : g_fps_game_step.load(std::memory_order_relaxed);
    c->v[0].u64[0] = 0;
    c->v[0].u64[1] = 0;
    c->v[0].f[0] = step / static_cast<float>(iv);
}

static std::atomic<int64_t> g_teardown_fps{60};
static nxrt::GuestFn g_orig_821b40 = nullptr;
static nxrt::GuestFn g_orig_822570 = nullptr;
static nxrt::GuestFn g_orig_822600 = nullptr;

// Scale guest-83's frame-counted 0x27d0 resource-bank teardown (main+0x820200 via 0x821b40/0x822570, and main+0x822600) back to <=60 Hz wall time.
// Main retires consumer nodes at 30 Hz (33.3 ms), while 60 fps teardown waits 4 rendered frames per stage (66.7 ms); above 60 fps,
// unmodified 2/4-frame thresholds finish in <=33.3 ms and unmap active pools during cutscene exit or fast travel.
static bool hold_teardown_counter(uint64_t bank, uint16_t off, uint16_t trigger_minus_one, uint16_t hold_limit, uint16_t& held) {
    if (held < hold_limit) {
        ++held;
        const uint16_t back = static_cast<uint16_t>(trigger_minus_one - 1);
        std::memcpy(reinterpret_cast<void*>(bank + off), &back, 2);
        return true;
    }
    return false;
}

static void handle_teardown_tick(uint64_t bank, bool is_820200) {
    if (!bank || !nxrt::mem::is_mapped(bank, 0x10c0)) return;
    const int64_t cur_fps = g_teardown_fps.load(std::memory_order_relaxed);
    const int64_t scale = (cur_fps > 60) ? ((cur_fps + 59) / 60) : 1;

    struct TeardownHold {
        uint64_t bank = 0;
        uint16_t h4184_3 = 0;
        uint16_t h4182_1 = 0;
        uint16_t h4182_3 = 0;
    };
    static std::mutex mu;
    static std::vector<TeardownHold> holds;
    static std::atomic<bool> logged_once{false};

    uint32_t flags = 0;
    std::memcpy(&flags, reinterpret_cast<const void*>(bank + 4284), 4);
    const bool phase4184 = is_820200 && ((flags & 0x40000u) == 0);
    const bool phase4182 = !is_820200 || ((flags & 0x40000u) != 0 && (flags & 0x8000000u) != 0);
    if (!phase4184 && !phase4182) return;

    std::lock_guard<std::mutex> lk(mu);
    auto it = std::find_if(holds.begin(), holds.end(), [bank](const TeardownHold& e) { return e.bank == bank; });
    if (scale <= 1) {
        if (it != holds.end()) holds.erase(it);
        return;
    }

    const uint16_t extra2 = static_cast<uint16_t>(2 * (scale - 1));
    const uint16_t extra4 = static_cast<uint16_t>(4 * (scale - 1));
    bool held_now = false;
    if (phase4184) {
        uint16_t c4184 = 0;
        std::memcpy(&c4184, reinterpret_cast<const void*>(bank + 4184), 2);
        if (c4184 == 0) {
            if (it != holds.end()) it->h4184_3 = 0;
            return;
        }
        if (c4184 != 3) return;
        if (it == holds.end()) {
            holds.push_back({bank, 0, 0, 0});
            it = holds.end() - 1;
        }
        held_now = hold_teardown_counter(bank, 4184, 3, extra4, it->h4184_3);
    } else {
        uint16_t c4182 = 0;
        std::memcpy(&c4182, reinterpret_cast<const void*>(bank + 4182), 2);
        if (c4182 == 0) {
            if (it != holds.end()) {
                it->h4182_1 = 0;
                it->h4182_3 = 0;
            }
            return;
        }
        if (c4182 == 1) {
            if (it == holds.end()) {
                holds.push_back({bank, 0, 0, 0});
                it = holds.end() - 1;
            }
            held_now = hold_teardown_counter(bank, 4182, 1, extra2, it->h4182_1);
        } else if (c4182 == 3) {
            if (it == holds.end()) {
                holds.push_back({bank, 0, 0, 0});
                it = holds.end() - 1;
            }
            held_now = hold_teardown_counter(bank, 4182, 3, extra2, it->h4182_3);
            if (!held_now) holds.erase(it);
        }
    }
    if (held_now && !logged_once.exchange(true, std::memory_order_relaxed)) {
        NXLOG_I("xc3", "teardown cadence: scaling bank 0x%llx cleanup at %lld fps (%lldx)",
                static_cast<unsigned long long>(bank), static_cast<long long>(cur_fps), static_cast<long long>(scale));
    }
}

static void wrap_teardown_821b40(::Ctx* c) {
    if (c) handle_teardown_tick(c->x[0], true);
    if (g_orig_821b40) g_orig_821b40(c);
}

static void wrap_teardown_822570(::Ctx* c) {
    if (c) handle_teardown_tick(c->x[0], true);
    if (g_orig_822570) g_orig_822570(c);
}

static void wrap_teardown_822600(::Ctx* c) {
    if (c) handle_teardown_tick(c->x[0], false);
    if (g_orig_822600) g_orig_822600(c);
}

static void arm_teardown_cadence_301(uint64_t main_base, int64_t fps) {
    if (fps <= 60) return;
    g_teardown_fps.store(fps, std::memory_order_relaxed);
    g_orig_821b40 = nxrt::fn_lookup(main_base + 0x821b40ull);
    g_orig_822570 = nxrt::fn_lookup(main_base + 0x822570ull);
    g_orig_822600 = nxrt::fn_lookup(main_base + 0x822600ull);
    if (g_orig_821b40) nxrt::fn_register(main_base + 0x821b40ull, wrap_teardown_821b40);
    if (g_orig_822570) nxrt::fn_register(main_base + 0x822570ull, wrap_teardown_822570);
    if (g_orig_822600) nxrt::fn_register(main_base + 0x822600ull, wrap_teardown_822600);
    NXLOG_I("xc3", "teardown cadence: wrapped indirect dispatch 821b40=%d 822570=%d 822600=%d for >60 fps safety (target %lld fps, scale %lldx)",
            g_orig_821b40 != nullptr, g_orig_822570 != nullptr, g_orig_822600 != nullptr,
            static_cast<long long>(fps), static_cast<long long>((fps + 59) / 60));
}

// Retail 3.0.1 manual-exposure ring-buffer clear fix (Issue #113):
// Cutscenes and minigames (e.g. Tiger! Tiger!, Indol cutscenes) lock manual exposure each tick via
// f_710085f420(env, val), which writes `back->ovr = 1` (+12) and `back->val = val` (+16) into the
// write slot `*(env + 1776)`. When the render env-update pass (f_71007e1160 via virtual thunk
// main+0x7b02c0) consumes `front->ovr == 1` (`*(env + 1768)`), it clears BOTH `front->ovr = 0` AND
// `back->ovr = 0` (unlike neighbouring override flags at +268/+388 which only clear `front`). When
// `front != back` in the multi-buffered env ring, clearing `back->ovr` erases the game thread's
// next-frame override for 4 consecutive frames, making exposure oscillate 4 frames locked / 4 frames
// auto-adapting (an 8-frame whole-screen brightness flicker). Preserve `back->ovr = 1` across
// main+0x7b02c0 whenever `front != back` and both were 1 before the call.
static nxrt::GuestFn g_orig_7b02c0 = nullptr;

static void wrap_env_update_7b02c0(::Ctx* c) {
    uint64_t saved_back[4] = {};
    if (c && c->x[0] && nxrt::mem::is_mapped(c->x[0] + 16, 8)) {
        uint64_t mgr = 0;
        std::memcpy(&mgr, reinterpret_cast<const void*>(c->x[0] + 16), 8);
        if (mgr && nxrt::mem::is_mapped(mgr + 288, 32)) {
            for (int s = 0; s < 4; ++s) {
                uint64_t env = 0;
                std::memcpy(&env, reinterpret_cast<const void*>(mgr + 288 + s * 8), 8);
                if (!env || !nxrt::mem::is_mapped(env + 1768, 16)) continue;
                uint64_t front = 0, back = 0;
                std::memcpy(&front, reinterpret_cast<const void*>(env + 1768), 8);
                std::memcpy(&back, reinterpret_cast<const void*>(env + 1776), 8);
                if (!front || !back || front == back) continue;
                if (!nxrt::mem::is_mapped(front + 12, 1) || !nxrt::mem::is_mapped(back + 12, 1)) continue;
                uint8_t f_ovr = 0, b_ovr = 0;
                std::memcpy(&f_ovr, reinterpret_cast<const void*>(front + 12), 1);
                std::memcpy(&b_ovr, reinterpret_cast<const void*>(back + 12), 1);
                if (f_ovr == 1 && b_ovr == 1) saved_back[s] = back;
            }
        }
    }
    if (g_orig_7b02c0) g_orig_7b02c0(c);
    static std::atomic<bool> logged_once{false};
    for (int s = 0; s < 4; ++s) {
        if (!saved_back[s]) continue;
        uint8_t cur = 0;
        std::memcpy(&cur, reinterpret_cast<const void*>(saved_back[s] + 12), 1);
        if (cur == 0) {
            const uint8_t one = 1;
            std::memcpy(reinterpret_cast<void*>(saved_back[s] + 12), &one, 1);
            if (!logged_once.exchange(true, std::memory_order_relaxed)) {
                NXLOG_I("xc3", "manual_exposure: preserved back-buffer override flag against front-consume clear (#113)");
            }
        }
    }
}

static void arm_manual_exposure_ring_fix_301(uint64_t main_base) {
    g_orig_7b02c0 = nxrt::fn_lookup(main_base + 0x7b02c0ull);
    if (g_orig_7b02c0) {
        nxrt::fn_register(main_base + 0x7b02c0ull, wrap_env_update_7b02c0);
        NXLOG_I("xc3", "manual_exposure: wrapped retail 3.0.1 env-update thunk at main+0x7b02c0 (#113)");
    }
}

// [xc3] grass_density: plants in place of each one of the grass
static uint32_t read_grass_density() {
    const double density = std::clamp(nxrt::config_get_double("xc3", "grass_density", 1.0), 1.0, 10.0);
    return static_cast<uint32_t>(std::lround(density));
}

// NVN performance/correctness defaults that do not depend on main-relative hook addresses (must run on 3.0.0 as well as
// builds with XC3_ARM_XC3_MAIN_SITES). User settings in nxrt.ini or NXRT_* env vars always win (config_has check).
static void arm_xc3_nvn_defaults() {
    static bool done = false;
    if (done) return;
    done = true;
    // [nvn] mirror_capture gives every submission the buffer bytes of its own submit call and the GPU no longer reads guest memory live.
    // The capture needs whole-pool copies in video memory, so it and the per-draw instance snapshots are "auto": the runtime turns the
    // capture on when the copies' budget can hold them (a 16 GB card, not a 12 GB one, an APU or a Steam Deck), else the snapshots.
    // [nvn] present_ahead = 0: no finished picture waits behind another one. Settings the player made win.
    NXLOG_I("xc3", "build stamp: %s media (end of stream is a separate output; the placeholder track ends with the picture)",
            XC3_BUILD_STAMP);
    {
        std::string switches;
        if (LPCH block = ::GetEnvironmentStringsA()) {
            for (const char* e = block; *e; e += std::strlen(e) + 1) {
                if (std::strncmp(e, "NXRT_", 5) != 0) continue;
                const char* eq = std::strchr(e, '=');
                if (!eq) continue;
                const std::string key(e, static_cast<std::size_t>(eq - e));
                if (key == "NXRT_NVN_SHADER_CACHE" || key == "NXRT_FS_ROMFS" || key == "NXRT_FS_SAVE_DIR" ||
                    key == "NXRT_AOC_DIR" || key == "NXRT_NVN_DUMP_MISSING" || key == "NXRT_INI" ||
                    key == "NXRT_DLSS_HOT_FILE" || key == "NXRT_NVN_SKIP_FS_FILE" || key == "NXRT_NVN_HOT_STATE_FILE")
                    continue;   // paths
                if (!switches.empty()) switches += ' ';
                switches += e;
            }
            ::FreeEnvironmentStringsA(block);
        }
        NXLOG_I("xc3", "launch switches: %s", switches.empty() ? "(none)" : switches.c_str());
    }
    if (!nxrt::config_has("nvn", "mirror_capture")) nxrt::config_set("nvn", "mirror_capture", "auto");
    if (!nxrt::config_has("nvn", "snapshot_instances")) nxrt::config_set("nvn", "snapshot_instances", "auto");
    if (!nxrt::config_has("nvn", "present_ahead")) nxrt::config_set("nvn", "present_ahead", "0");
    // XC3 records one list of about 20,000 commands in 3 ms and submits it whole: the render thread starts after the first 1,500
    if (!nxrt::config_has("nvn", "replay_ahead")) nxrt::config_set("nvn", "replay_ahead", "1500");
    // The effects' particle updates (vertex shaders writing storage) stay in the capture's copy: written back, their whole ranges
    // went over the CPU's next-frame words and the waterfall mist blinked (nvn_replay.cpp, [nvn] mirror_gfx_storage_writeback).
    if (!nxrt::config_has("nvn", "mirror_gfx_storage_writeback")) nxrt::config_set("nvn", "mirror_gfx_storage_writeback", "0");
    // Longer distances bring thousands of plants, which bind up to 100 MiB of the 320 MiB geometry pool each (nvn_gpu_pool.cpp). The game's own
    // distances keep the smaller copy, for cards with little video memory. Denser grass needs the whole one too: the GPU writes its rows there.
    const bool is_drawn_farther = nxrt::config_get_double("xc3", "draw_distance", 1.0) > 1.0 || nxrt::config_get_double("xc3", "grass_distance", 1.0) > 1.0;
    const bool needs_whole_copy = is_drawn_farther || read_grass_density() > 1;
    if (needs_whole_copy && !nxrt::config_has("nvn", "pool_mirror_whole_mb")) nxrt::config_set("nvn", "pool_mirror_whole_mb", "320");
    if (!nxrt::config_has("nvn", "early_fragment_tests")) nxrt::config_set("nvn", "early_fragment_tests", "early");
    NXLOG_I("xc3", "present_ahead = %s (0: the game waits for each present; [nvn] present_ahead overrides this default)",
            nxrt::config_get_str("nvn", "present_ahead", "").c_str());
    // Motion blur draws one quad per 20x20 tile of the 3D scene, sized by a 0/1 flag the geometry shader reads at the tile's centre.
    // Scaled, the flag texture's centre falls between texels and reads 0.5: the quad shrinks under an unshrunk picture and pastes
    // shifted strips of the scene (white L-shaped bars). Its tile textures keep their size: the 3D scene is at most 2/3 of the table.
    if (!nxrt::config_has("gfx", "render_scale_min_width")) {
        const int ultrawide_w = nxrt::gfx::tuning().uw_base_w.load(std::memory_order_relaxed);
        const int table_w = ultrawide_w > 0 ? ultrawide_w : 1920;
        const int widest_tile_texture = (table_w * 2 / 3 + 19) / 20;
        nxrt::config_set("gfx", "render_scale_min_width", std::to_string(widest_tile_texture + 1).c_str());
    }
}

constexpr double kConsoleFps = 60.0;
constexpr double kPowerSaverFps = 30.0;
constexpr double kUnlimitedFps = 1e6;

struct FrameRateSetting {
    bool follows_display;
    double fps;
};

static FrameRateSetting read_frame_rate_setting() {
    const std::string text = nxrt::config_get_str("xc3", "fps", "display");
    const bool is_display = text.empty() || _stricmp(text.c_str(), "display") == 0;
    if (is_display) return {true, kConsoleFps};
    const bool is_unlimited = _stricmp(text.c_str(), "unlimited") == 0;
    if (is_unlimited) return {false, kUnlimitedFps};
    char* end = nullptr;
    const double fps = std::strtod(text.c_str(), &end);
    const bool is_number = end != text.c_str() && *end == '\0' && std::isfinite(fps);
    if (is_number && fps >= 0.0) return {false, std::clamp(fps, kPowerSaverFps, kUnlimitedFps)};
    NXLOG_W("xc3", "[xc3] fps = %s is not a frame rate: set \"display\", \"unlimited\" or a number from 30 up. The display's rate is used.",
            text.c_str());
    return {true, kConsoleFps};
}

static double read_wanted_fps() {
    static const FrameRateSetting setting = read_frame_rate_setting();
    if (!setting.follows_display) return setting.fps;
    const double display_hz = nxrt::platform::display_refresh_hz();
    return display_hz > 0.0 ? display_hz : kConsoleFps;
}

// The real length of a frame, for the game code that takes 1/60 s a frame.
// @invariant the values are written at the frame boundary only, where no other thread of the game runs a frame.
struct FrameClock {
    bool can_pass_console_rate = false;
    bool passes_console_rate = false;
    bool is_console_tick = true;
    double held_fps = kConsoleFps;
    float seconds = 1.0f / 60.0f;
    float mean_seconds = 1.0f / 60.0f;
    std::atomic<bool> calls_sites{false};
    std::atomic<uint64_t> event_step_ns{0};
};
static FrameClock g_frame_clock;

// The game's frame limiter (main+0x1443300) reads the elapsed time (main+0x14565d0) in a loop until the frame is due. The thread waits here until
// then, and the game's own check ends the loop. Above 60 fps the runtime's limiter holds the rate. It does not wait while the game loads or
// Reflex paces, so this one does.
static nxrt::GuestFn g_read_elapsed = nullptr;

static bool is_rate_held_by_runtime() {
    const nxrt::extras::LowLatency* low_latency = nxrt::extras::lowlat();
    const bool is_held_by_reflex = low_latency && low_latency->paces_frames();
    return !is_held_by_reflex && !nxrt::frame_limiter_unpaced();
}

static double read_limiter_frame_ns(uint64_t vsync_interval_address) {
    constexpr double kGameShare = 0.997;
    if (g_frame_clock.passes_console_rate) return is_rate_held_by_runtime() ? 0.0 : kGameShare * 1e9 / g_frame_clock.held_fps;
    int32_t vsync_interval = 0;
    std::memcpy(&vsync_interval, reinterpret_cast<const void*>(vsync_interval_address), 4);
    const int32_t vsyncs = vsync_interval == 0 ? 2 : vsync_interval;
    return kGameShare * 1e9 / kConsoleFps * vsyncs;
}

static void read_elapsed_and_sleep(::Ctx* c) {
    constexpr int64_t kTimerErrorNs = 1000000;
    const bool is_limiter = c->x[30] == g_main_base + 0x14433dcull;
    g_read_elapsed(c);
    if (!is_limiter) return;
    const double elapsed_ns = static_cast<double>(c->v[0].f[0]) * 1e9;
    const int64_t remaining = static_cast<int64_t>(read_limiter_frame_ns(c->x[21]) - elapsed_ns);
    if (remaining > kTimerErrorNs) return nxrt::kernel::sleep_ns(remaining - kTimerErrorNs);
    if (remaining > 0) nxrt::kernel::pause_for(remaining);
    // @invariant the loop ends here, never by skipping the limiter: it waits for the display's image first (nvnSyncWait)
    if (g_frame_clock.passes_console_rate) c->v[0].f[0] = 1.0f;
}

struct CodeWord { uint64_t address; uint32_t word; };

static bool has_code(std::initializer_list<CodeWord> expected) {
    for (const CodeWord& code : expected) {
        uint32_t word = 0;
        const bool is_mapped = nxrt::mem::is_mapped(code.address, 4);
        if (is_mapped) std::memcpy(&word, reinterpret_cast<const void*>(code.address), 4);
        if (word != code.word) return false;
    }
    return true;
}

static void arm_limiter_sleep(uint64_t main_base) {
    if (!has_code({{main_base + 0x14433d8, 0xd63f0100u}, {main_base + 0x144337c, 0x72a7efe8u}, {main_base + 0x145660c, 0xd63f0100u}})) return;
    g_read_elapsed = nxrt::fn_lookup(main_base + 0x14565d0ull);
    if (!g_read_elapsed) return;
    nxrt::fn_register(main_base + 0x14565d0ull, read_elapsed_and_sleep);
    NXLOG_I("xc3", "the game's frame limiter sleeps instead of polling the clock");
}

static void hold_present_rate(double fps) {
    nxrt::set_present_interval_hz(fps);
    nxrt::services::viapi::set_display_vsync_hz(fps);
}

static void arm_frame_rate(uint64_t main_base) {
    constexpr double kFastestVsync = 240.0;
    const int64_t fps = std::llround((std::min)(read_wanted_fps(), kFastestVsync));
    arm_xc3_nvn_defaults();
    const uint64_t period_addr = main_base + 0xf65a44;      // the 1/60 the vsync-period virtual loads (0x3C888889) on 3.0.0
    float old = 0.0f;
    const bool has_300_slot = nxrt::mem::is_mapped(period_addr, 4) &&
                              (std::memcpy(&old, reinterpret_cast<const void*>(period_addr), 4), std::fabs(old - (1.0f / 60.0f)) <= 1e-4f);
    if (!has_300_slot) {
        arm_manual_exposure_ring_fix_301(main_base);
    }
    if (fps <= 30) return;
    if (!has_300_slot) {
        g_fps_main_base = main_base;
        const float init_step = static_cast<float>(1.0 / static_cast<double>(fps));
        g_fps_limiter_step.store(init_step, std::memory_order_relaxed);
        g_fps_game_step.store(init_step, std::memory_order_relaxed);
        nxrt::fn_register(main_base + 0xba1320, host_vsync_period_301);
        arm_teardown_cadence_301(main_base, fps);
        const int64_t cutscene_fps = nxrt::config_get_int("xc3", "cutscene_fps", fps > 60 ? 60 : 0);
        NXLOG_I("xc3", "frame rate: hooked retail 3.0.1 vsync_period virtual at main+0xba1320 (target %lld fps, cutscene %lld fps, step %.2f ms)",
                static_cast<long long>(fps), static_cast<long long>(cutscene_fps), static_cast<double>(init_step) * 1000.0);
        const bool follow = nxrt::config_get_bool("xc3", "fps_follow", true);
        if ((!follow && cutscene_fps <= 0) || !g_frame_limiter) return;
        std::thread([main_base, fps, cutscene_fps, follow] {
            constexpr uint64_t kCutsceneFlagOff = 0xedf1a0ull;
            int64_t cur_fps = fps;
            bool was_rt_cutscene = false;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                const bool in_movie = nxrt::media::is_movie_playing();
                bool in_rt_cutscene = false;
                const uint64_t flag_addr = main_base + kCutsceneFlagOff;
                if (nxrt::mem::is_mapped(flag_addr, 1)) {
                    uint8_t flag = 0;
                    std::memcpy(&flag, reinterpret_cast<const void *>(flag_addr), 1);
                    in_rt_cutscene = (flag & 1u) != 0;
                    if (in_rt_cutscene != was_rt_cutscene) {
                        was_rt_cutscene = in_rt_cutscene;
                        NXLOG_I("xc3", "real-time cutscene %s (main+0xedf1a0=0x%02x)", in_rt_cutscene ? "starts" : "ends", static_cast<unsigned>(flag));
                    }
                }
                const bool in_cutscene = in_movie || in_rt_cutscene;
                const int64_t want_fps = (in_cutscene && cutscene_fps > 0 && cutscene_fps < fps) ? cutscene_fps : fps;
                if (want_fps != cur_fps) {
                    cur_fps = want_fps;
                    g_teardown_fps.store(cur_fps, std::memory_order_relaxed);
                    nxrt::set_present_interval_hz(static_cast<double>(cur_fps));
                    nxrt::services::viapi::set_display_vsync_hz(static_cast<double>(cur_fps));
                    g_frame_limiter->set_target_fps(static_cast<double>(cur_fps));
                    NXLOG_I("xc3", "frame rate -> %lld fps (%s)", static_cast<long long>(cur_fps),
                            in_movie ? "AV1 movie" : in_rt_cutscene ? "real-time cutscene" : "gameplay");
                }
                const double target = 1.0 / static_cast<double>(cur_fps);
                g_fps_limiter_step.store(static_cast<float>(target), std::memory_order_relaxed);
                double step = target;
                if (follow) {
                    const double recent_ms = g_frame_limiter->recent_mean_ms(5, 250.0);
                    if (recent_ms > 0.0) step = (std::max)(target, recent_ms / 1000.0);
                    step = (std::min)(step, 1.0 / 15.0);
                }
                g_fps_game_step.store(static_cast<float>(step), std::memory_order_relaxed);
            }
        }).detach();
        return;
    }
    // [xc3] fps_interval (default 2): the game's "vsyncs per frame". 2 with period 1/(2 fps) is the shipping arrangement;
    // 1 makes the period 1/fps itself, as the NS1 patch page does (frame_rate.c interval_store), which also changes what
    // the code that counts vsyncs (present requests, lip sync) sees.
    const int64_t nvsync = (std::max)(1LL, nxrt::config_get_int("xc3", "fps_interval", 2));
    const float period = static_cast<float>(1.0 / (static_cast<double>(nvsync) * static_cast<double>(fps)));
    if (!nxrt::mem::protect(period_addr, 4, nxrt::mem::Prot::RW)) {
        NXLOG_W("xc3", "frame rate: cannot make the vsync period writable: the game keeps its own 30 fps step");
        return;
    }
    std::memcpy(reinterpret_cast<void*>(period_addr), &period, 4);
    NXLOG_I("xc3", "frame rate: vsync period %.6f -> %.6f s, %lld vsync(s) a frame, step %.2f ms (target %lld fps)",
            static_cast<double>(old), static_cast<double>(period), static_cast<long long>(nvsync),
            static_cast<double>(period) * static_cast<double>(nvsync) * 1000.0, static_cast<long long>(fps));
    // The game keeps the interval in the render object: [main+0x11c5378] is a pointer, its +0 a 32-bit vsync count (the
    // limiter f_7100722a04 reads it: wait = period x interval x 0.997, interval 0 meaning 2). Written again every 4 ms
    // because the game sets it itself while it boots and when a cutscene starts.
    if (nvsync != 2) {
        const uint64_t holder = main_base + 0x11c5378;
        std::thread([holder, nvsync] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                if (!nxrt::mem::is_mapped(holder, 8)) continue;
                uint64_t obj = 0;
                std::memcpy(&obj, reinterpret_cast<const void*>(holder), 8);
                if (!obj || !nxrt::mem::is_mapped(obj, 4)) continue;
                uint32_t have = 0;
                std::memcpy(&have, reinterpret_cast<const void*>(obj), 4);
                if (have == static_cast<uint32_t>(nvsync)) continue;
                nxrt::mem::protect(obj, 4, nxrt::mem::Prot::RW);
                const uint32_t v = static_cast<uint32_t>(nvsync);
                std::memcpy(reinterpret_cast<void*>(obj), &v, 4);
            }
        }).detach();
    }
    // [xc3] fps_follow (default on): the step follows the *measured* display interval, never below the target - the game's own limiter waits
    // interval x period x 0.997, so a frame that misses the target shows up in the recent average and raises the step: the game keeps real
    // time instead of running slow (NS1's xc3_rate_store does the same with a 5-frame average, at most 1/15 s).
    // Uses lock-free frame_times_recent (last 8 frames, ignoring loading stalls > 250 ms) instead of FrameLimiter::stats() (which locked and
    // sorted an 8192-frame ring 250 times/s), and only re-applies RW protection when the loader actually restored RO on that page.
    if (!nxrt::config_get_bool("xc3", "fps_follow", true) || !g_frame_limiter) return;
    const double target = 1.0 / static_cast<double>(fps);
    std::thread([period_addr, target, nvsync] {
        float last = static_cast<float>(target / static_cast<double>(nvsync));
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            float recent[8];
            const size_t n = nxrt::frame_times_recent(recent, 8);
            if (n < 2) continue;
            double sum = 0.0;
            size_t cnt = 0;
            for (size_t i = 0; i < n; ++i) {
                if (recent[i] > 0.0f && recent[i] < 250.0f) {
                    sum += static_cast<double>(recent[i]);
                    ++cnt;
                }
            }
            if (cnt == 0) continue;
            double step = (std::max)(target, (sum / static_cast<double>(cnt)) / 1000.0);
            step = (std::min)(step, 1.0 / 15.0);
            const float p = static_cast<float>(step / static_cast<double>(nvsync));
            if (std::fabs(p - last) <= 1e-5f) continue;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<const void*>(period_addr), &mbi, sizeof mbi) != sizeof mbi || mbi.State != MEM_COMMIT) continue;
            const DWORD prot = mbi.Protect & 0xFF;
            if (prot != PAGE_READWRITE && prot != PAGE_EXECUTE_READWRITE) {
                if (!nxrt::mem::protect(period_addr, 4, nxrt::mem::Prot::RW)) continue;
            }
            std::memcpy(reinterpret_cast<void*>(period_addr), &p, 4);
            last = p;
        }
    }).detach();
}

static int32_t g_boot_win_w = 0;
static int32_t g_boot_win_h = 0;

struct Xc3RenderIntent {
    int64_t mode = 0;
    int64_t rcls = 0;
    int32_t w = 2560;
    int32_t h = 1440;
    bool ultrawide = false;
    int32_t uw_base_w = 0;
    int32_t uw_base_h = 0;
    bool from_quality = false;
    const char* quality_key = "";
};

// Resolve effective XC3 render mode & target dimensions:
// 1. Explicit [xc3] native_res > 0 takes precedence with [xc3] native_w/native_h / [xc3] res_class.
// 2. When [xc3] native_res == 0 (the default), [upscale] render_quality uses the NVN attachment scaling path in
//    nvn_gpu_texture.cpp (quality_scales) together with xc3_lock_render_size() (#47).
static Xc3RenderIntent resolve_xc3_render_intent() {
    static const Xc3RenderIntent resolved = [] {
        Xc3RenderIntent r;
        int32_t am_w = 1920, am_h = 1080;
        const bool have_am_res = [&] {
            const std::string am_res = nxrt::config_get_str("am", "resolution", "");
            const size_t xpos = am_res.find_first_of("xX");
            if (xpos == std::string::npos) return false;
            const int32_t pw = std::atoi(am_res.c_str());
            const int32_t ph = std::atoi(am_res.c_str() + xpos + 1);
            if (pw >= 1280 && ph >= 720 && pw <= 7680 && ph <= 4320) {
                am_w = pw;
                am_h = ph;
                return true;
            }
            return false;
        }();
        int64_t explicit_mode = nxrt::config_get_int("xc3", "native_res", 0);
        int64_t explicit_rcls = nxrt::config_get_int("xc3", "res_class", 0);
        const std::string uw_cfg = nxrt::config_get_str("xc3", "ultrawide", "auto");
        const bool uw_off = (uw_cfg == "off" || uw_cfg == "0" || uw_cfg == "false" || uw_cfg == "OFF" || uw_cfg == "FALSE");
        if (!uw_off && g_boot_win_w >= 1280 && g_boot_win_h >= 720) {
            const double asp = static_cast<double>(g_boot_win_w) / static_cast<double>(g_boot_win_h);
            if (asp > 1.85 || asp < 1.72) {
                double tw = static_cast<double>(g_boot_win_w);
                double th = static_cast<double>(g_boot_win_h);
                if (tw > 7680.0) { th *= 7680.0 / tw; tw = 7680.0; }
                if (th > 2160.0) { tw *= 2160.0 / th; th = 2160.0; }
                int32_t uw_w = std::clamp<int32_t>((static_cast<int32_t>(std::llround(tw)) + 8) & ~15, 640, 7680);
                int32_t uw_h = std::clamp<int32_t>((static_cast<int32_t>(std::llround(th)) + 4) & ~7, 360, 2160);
                r.ultrawide = true;
                r.uw_base_w = uw_w;
                r.uw_base_h = uw_h;
                if (explicit_mode <= 0) explicit_mode = 2;
                explicit_rcls = 4;
            }
        }
        if (explicit_mode > 0) {
            r.mode = explicit_mode;
            r.rcls = explicit_rcls;
            const int32_t def_w = r.ultrawide ? r.uw_base_w : (have_am_res ? am_w : 2560);
            const int32_t def_h = r.ultrawide ? r.uw_base_h : (have_am_res ? am_h : 1440);
            const int64_t cw = nxrt::config_get_int("xc3", "native_w", 0);
            const int64_t ch = nxrt::config_get_int("xc3", "native_h", 0);
            const std::string q_key = nxrt::config_get_str("upscale", "render_quality", "");
            const nxrt::RenderQualityMode* rq = nxrt::render_quality_mode(q_key.c_str());
            if (cw <= 0 && ch <= 0 && explicit_mode == 2 && rq && rq->share > 0.0) {
                // Honor [upscale] render_quality % when native_res=2 has no explicit native_w/native_h override (issue #94).
                r.w = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(def_w) * rq->share * 0.5) * 2), 640, def_w);
                r.h = std::clamp<int32_t>(static_cast<int32_t>(std::llround(static_cast<double>(def_h) * rq->share * 0.5) * 2), 360, def_h);
                r.from_quality = true;
                r.quality_key = rq->key;
            } else {
                r.w = cw > 0 ? static_cast<int32_t>(cw) : def_w;
                r.h = ch > 0 ? static_cast<int32_t>(ch) : def_h;
            }
        } else {
            r.rcls = explicit_rcls;
            r.w = am_w;
            r.h = am_h;
        }
        return r;
    }();
    return resolved;
}

// The dynamic-resolution lock: when native_res is off, any render quality but the console's implies it; otherwise [upscale] lock_render_size decides.
static bool xc3_lock_render_size() {
    static const bool on = [] {
        if (resolve_xc3_render_intent().mode > 0) return false;
        const nxrt::RenderQualityMode* m = nxrt::render_quality_mode(nxrt::config_get_str("upscale", "render_quality", "").c_str());
        if (m && m->share > 0.0) return true;
        return nxrt::config_get_bool("upscale", "lock_render_size", false);
    }();
    return on;
}

// The game works in a 3840x2160 table: its 3D set is 1280x720 times the scene scale at the top level, its upscaler's output is made by
// f_7100fbb4b0 (main+0xfbb4b0) for a level, and the game then upscales that output to the window itself with a compute pass (the window
// step, f_7101074e90). At level 7 (the console's 2x preset) the pass is taken only when the output is exactly half of the window object
// (1920x1080); at any other level when it is smaller. A 3D set bigger than 1920x1080 (quality, balanced at 4K) needs an output bigger
// than itself, so the output is 0.8 of the table (3072x1728, the game's own 4th display size) and the window step is shown level 6 (the
// game sets level 7 again every frame). FSR3 then makes 3D -> 3072x1728 and the game's pass 3072x1728 -> window, as on the console.
// Native has an output of its own size instead: at 1440p smaller than the table, at 4K and ultrawide the whole table. The window step is only
// taken for an output smaller than the window, so for an equal one its two compares are answered as smaller. The game also turns its upscaler
// off for an output of the table's size (keep_upscaler_on).
static constexpr double kLargeOutShare = 0.8;
static constexpr int32_t kWindowStepLevel = 6;

// Before b.cs at main+0x1074f28 (height) and main+0x1074f38 (width): C and Z = the output is as big as the window.
static void take_window_step_at_equal_size(::Ctx* c, uint64_t, void*) {
    if (c->C && c->Z) c->C = 0;
}

// main+0x108c3a0(x0 = view): is the upscaler of this view on? The flag (+632 of the view's target set) is made with the 3D set as "the upscaler's
// output is not the table's size", so native at 4K and ultrawide reads as off: the tone mapping then draws straight to the window and the
// window step covers it with the upscaler's output, which nothing filled (a black scene under the menus). Same as XC1's main+0x84d230.
static int32_t g_table_w = 0, g_table_h = 0;
static int keep_upscaler_on(::Ctx* c, uint64_t, void*) {
    const uint64_t view = c->x[0];
    if (!view || !nxrt::mem::is_mapped(view + 0x1914, 0x14)) return 0;
    const uint64_t upscaler = *reinterpret_cast<const uint64_t*>(view + 0x1920);
    const int32_t* output = reinterpret_cast<const int32_t*>(view + 0x1914);
    if (!upscaler || output[0] != g_table_w || output[1] != g_table_h) return 0;
    c->x[0] = 1;
    return 1;
}

static void native_scene_output_remake(::Ctx* c, uint64_t, void*);

static void arm_large_scene(uint64_t main_base, double scene, bool is_native, int table_w, int table_h) {
    static int32_t g_3d_w = 0, g_3d_h = 0;
    static double g_out_share = kLargeOutShare;
    const auto round_up_to_4 = [](double length) { return static_cast<int32_t>((static_cast<unsigned>(std::ceil(length - 1e-3)) + 3u) & ~3u); };
    g_3d_w = round_up_to_4(table_w * scene / 3.0);
    g_3d_h = round_up_to_4(table_h * scene / 3.0);
    if (is_native) g_out_share = scene / 3.0;
    nxrt::hook_add_entry(main_base + 0xfbb4b0ull, [](::Ctx* c, uint64_t, void*) -> int {   // f_7100fbb4b0: getPresetInputSize(dlss, out, level, base w, base h)
        const uint64_t out = c->x[1];
        const int32_t base_w = static_cast<int32_t>(c->x[3]), base_h = static_cast<int32_t>(c->x[4]);
        if (!out || !nxrt::mem::is_mapped(out, 8) || base_w < g_3d_w || base_h < g_3d_h) return 0;
        const int32_t ow = static_cast<int32_t>((static_cast<unsigned>(std::ceil(base_w * g_out_share - 1e-3)) + 3u) & ~3u);
        const int32_t oh = static_cast<int32_t>((static_cast<unsigned>(std::ceil(base_h * g_out_share - 1e-3)) + 3u) & ~3u);
        if (ow < g_3d_w || oh < g_3d_h) return 0;
        std::memcpy(reinterpret_cast<void*>(out), &ow, 4);
        std::memcpy(reinterpret_cast<void*>(out + 4), &oh, 4);
        static int n = 0;
        if (n++ < 4) NXLOG_I("xc3", "large scene: the upscaler's output for level %d is %dx%d (3D set %dx%d)", static_cast<int>(c->x[2]), ow, oh, g_3d_w, g_3d_h);
        return 1;
    });
    // main+0x1074f10, in the window step (f_7101074e90, x20 = the upscaler, x22 = the view): x0 = the window object, right after it is fetched.
    nxrt::hook_add_inline(main_base + 0x1074f10ull, [](::Ctx* c, uint64_t, void*) {
        const uint64_t window = c->x[0], upscaler = c->x[20], view = c->x[22];
        if (!window || !upscaler || !view || !nxrt::mem::is_mapped(window + 172, 8) || !nxrt::mem::is_mapped(upscaler + 40, 8) || !nxrt::mem::is_mapped(view + 6416, 4)) return;
        const uint64_t target = *reinterpret_cast<const uint64_t*>(upscaler + 40);
        if (!target || !nxrt::mem::is_mapped(target + 172, 8)) return;
        const int32_t out_w = *reinterpret_cast<const int32_t*>(target + 172), window_w = *reinterpret_cast<const int32_t*>(window + 172);
        int32_t& level = *reinterpret_cast<int32_t*>(view + 6416);
        if (level == 7 && out_w * 2 != window_w) level = kWindowStepLevel;
    });
    if (is_native) {
        // as in arm_native_scene: the 3D set has the size the output was first noted with, so the game would keep its 8x8 stand-in
        nxrt::hook_add_inline(main_base + 0x10749acull, native_scene_output_remake);
        nxrt::hook_add_inline(main_base + 0x1074f28ull, take_window_step_at_equal_size);
        nxrt::hook_add_inline(main_base + 0x1074f38ull, take_window_step_at_equal_size);
        g_table_w = table_w;
        g_table_h = table_h;
        nxrt::hook_add_entry(main_base + 0x108c3a0ull, keep_upscaler_on);
    }
    NXLOG_I("xc3", "large scene: 3D set %dx%d, the upscaler's output is %.3f of the table %dx%d, the window step runs as level %d", g_3d_w, g_3d_h,
            g_out_share, table_w, table_h, kWindowStepLevel);
}

// [xc3] engine_scale = 1 (default): the game builds its own 3D targets at the size [upscale] render_quality asks for, instead of the runtime scaling
// them afterwards. The game derives the 3D size from the output (3840x2160 docked) times 0.5 times a per-level factor of one table of
// six floats in rodata (0.6667 0.6333 0.5833 0.5333 0.5 0.5 = 1280x720 ... 960x540; main+0x14ed0a4, and twice that at main+0x14ed08c).
// Multiplying both by the scene scale gives 1920x1080 for native at a 1080p output, and every target of the 3D set (the half-size
// ambient occlusion included) comes out at its own size, not at a fractional multiple of it. A locked render size makes every level the
// first (all six entries are the top one scaled once: a level above the top one is a set bigger than the game's 1920x1080 output set, which
// it draws without its upscaler, a black scene). The runtime keeps the targets made by the 3D set's code (recognised by the guest call
// stack) at 1x, so any output size works. Only for game version 3.0.0: the tables are checked against the values above and left alone when they differ.
static void arm_engine_scale(uint64_t main_base) {
    if (!nxrt::config_get_bool("xc3", "engine_scale", true)) return;
    // ultrawide: the game's table is the output's own size (3440x1440), not 3840x2160. Its 3D set is a third of it at scale 1, as at 4K.
    const int ultrawide_w = nxrt::gfx::tuning().uw_base_w.load(std::memory_order_relaxed);
    const int ultrawide_h = nxrt::gfx::tuning().uw_base_h.load(std::memory_order_relaxed);
    const bool is_ultrawide = ultrawide_w > 0 && ultrawide_h > 0;
    const int table_w = is_ultrawide ? ultrawide_w : 3840, table_h = is_ultrawide ? ultrawide_h : 2160;
    const nxrt::RenderQualityMode* m = nxrt::render_quality_mode(nxrt::config_get_str("upscale", "render_quality", "").c_str());
    double scene = 1.0, out = 1.0;
    int out_h = 1080;
    {
        const std::string am = nxrt::config_get_str("am", "resolution", "");
        const size_t x = am.find_first_of("xX");
        const int h = x == std::string::npos ? 0 : std::atoi(am.c_str() + x + 1);
        if (h >= 720 && h <= 4320) out_h = h;
    }
    if (m) nxrt::render_quality_scales(*m, out_h, &scene, &out);
    if (m && is_ultrawide && m->share > 0.0) scene = 3.0 * m->share;
    const bool has_quality = m && m->share > 0.0;
    const bool lock = xc3_lock_render_size() || (is_ultrawide && has_quality);
    if (scene == 1.0 && !lock) return;
    // The game's DLSS output is 1920x1080 whatever the real output (the runtime scales that set up), and a 3D set above its output is not drawn.
    // Above 1.5 (1920x1080 at the game's 3840x2160 table) the 3D set is bigger than the output the game's own preset makes (f_7100fbb4b0 at
    // level 7: half of the window object), so the upscaler's output is made bigger instead, as XC2 does with getPresetInputSize: see
    // arm_large_scene. A set bigger than the table (native above 4K) is left to the runtime.
    static bool g_port_large = false;
    const bool is_native = m && m->share >= 0.99;
    if (scene > 1.5 + 1e-3) {
        const double largest_scene = 3.0 * (is_native ? 1.0 : kLargeOutShare);
        if (scene > largest_scene + 1e-3) {
            NXLOG_W("xc3", "engine_scale: render quality %s asks for a 3D size the game's upscaler output should not hold (scene scale %.3f): left to the runtime", m ? m->key : "?", scene);
            return;
        }
        g_port_large = true;
    }
    static const float kLadder[6] = {2.0f / 3.0f, 0.6333333f, 0.5833333f, 0.5333333f, 0.5f, 0.5f};
    struct Table { uint64_t off; float mul; };
    static const Table kTables[] = {{0x14ed0a4ull, 1.0f}, {0x14ed08cull, 2.0f}};
    for (const Table& t : kTables) {
        float v[6];
        const uint64_t at = main_base + t.off;
        if (!nxrt::mem::is_mapped(at, sizeof v)) { NXLOG_W("xc3", "engine_scale: no resolution table (game version?): left alone"); return; }
        std::memcpy(v, reinterpret_cast<const void*>(at), sizeof v);
        for (int i = 0; i < 6; ++i)
            if (std::fabs(v[i] - kLadder[i] * t.mul) > 0.002f) { NXLOG_W("xc3", "engine_scale: the resolution table at main+%llx is not the 3.0.0 one: left alone", static_cast<unsigned long long>(t.off)); return; }
    }
    for (const Table& t : kTables) {
        float v[6];
        const uint64_t at = main_base + t.off;
        std::memcpy(v, reinterpret_cast<const void*>(at), sizeof v);
        const double top = v[0];
        for (int i = 0; i < 6; ++i) v[i] = static_cast<float>((lock ? top : static_cast<double>(v[i])) * scene);
        nxrt::mem::protect(at, sizeof v, nxrt::mem::Prot::RW);
        std::memcpy(reinterpret_cast<void*>(at), v, sizeof v);
    }
    nxrt::gfx::tuning().engine_3d_pc_lo.store(main_base + 0x1080d00ull, std::memory_order_relaxed);   // f_7101080d00: makes the 3D set
    nxrt::gfx::tuning().engine_3d_pc_hi.store(main_base + 0x1081a00ull, std::memory_order_relaxed);
    nxrt::gfx::tuning().engine_scene_scaled.store(true, std::memory_order_relaxed);
    nxrt::gfx::tuning().engine_half_is_output_size.store(std::fabs(scene - 3.0) < 1e-3, std::memory_order_relaxed);
    if (g_port_large) arm_large_scene(main_base, scene, is_native, table_w, table_h);
    NXLOG_I("xc3", "engine_scale: the game's 3D ladder is scaled by %.3f%s: top level %.0fx%.0f", scene, lock ? " and locked to its top level" : "",
            table_w * 0.5 * kLadder[0] * scene, table_h * 0.5 * kLadder[0] * scene);
}

// [upscale] render_quality = native: the game's 3D scene is held at its upscaler's output size every frame (1720x720 at 3440x1440,
// 1920x1080 at 16:9), so the runtime's one output scale makes it exactly the output size and DLSS runs as DLAA. The scale apply
// main+0x10792b0 stores the scene scale at RTmgr+0xabc/+0xac0 against the full table size (3440x1440, 3840x2160): 0.5 is the
// upscaler's output size (0.9 made a 3096x1296 set, which the game draws without its upscaler: a black scene; 1/3 is level 0, 1148x480).
// Both branches get 0.5 whatever the dynamic-resolution level. The computed branch (s8/s9, the level's ladder entry times 0.5)
// compares it with the stored one first and rebuilds the 3D set on a change, so it is set before that compare. The fixed branch's
// compare ignores the value; its store (s0, 1.0 or 0.5) gets 0.5.
// The upscaler's output is made by main+0x1074950 (object x19): with the upscaler on it skips the remake when the 3D size equals the
// one it stored (b.eq at main+0x10749ac), but at boot it made an 8x8 stand-in and stored the base size (1720x720), which the 3D size
// now equals: the stand-in stayed, DLSS refused the 8x8 output and the scene was black. The skip is taken only when the stored output
// size (+0x38/+0x3c) is also the wanted one ([[x19+8]+0x1914/+0x1918]), as the code after it checks.
// The other qualities hold the scene at level 0 instead, and the runtime's scene scale makes it the size they ask for.
static constexpr float kNativeSceneShare = 0.5f;
static float g_scene_share_x = kNativeSceneShare, g_scene_share_y = kNativeSceneShare;
static std::atomic<bool> g_native_scene_hit[3];

// Level 0 as the game rounds it (main+0x1079488): a third of the length, up to a multiple of 4
static float find_top_level_share(unsigned length) {
    const unsigned third = length / 3;
    const unsigned rounded = (third + 3) & ~3u;
    return (static_cast<float>(rounded) + 1e-4f) / static_cast<float>(length);
}

static void note_native_scene_hit(int site) {
    static const char *const kSiteNames[] = {"computed scale branch", "fixed scale branch", "upscaler output remake"};
    if (g_native_scene_hit[site].exchange(true, std::memory_order_relaxed)) return;
    NXLOG_I("xc3", "native_scene: the %s ran", kSiteNames[site]);
}

static void native_scene_output_remake(::Ctx* c, uint64_t, void*) {
    if (!c->Z) return;
    const uint64_t upscaler = c->x[19];
    if (!nxrt::mem::is_mapped(upscaler, 0x40)) return;
    const uint64_t renderer = *reinterpret_cast<const uint64_t*>(upscaler + 8);
    if (!nxrt::mem::is_mapped(renderer + 0x1914, 8)) return;
    const uint32_t *wanted = reinterpret_cast<const uint32_t*>(renderer + 0x1914);
    const uint32_t *stored = reinterpret_cast<const uint32_t*>(upscaler + 0x38);
    const bool same_width = stored[0] == wanted[0];
    const bool same_height = stored[1] == wanted[1];
    if (same_width && same_height) return;
    c->Z = 0;
    note_native_scene_hit(2);
}

static void arm_native_scene(uint64_t main_base) {
    const nxrt::RenderQualityMode* m = nxrt::render_quality_mode(nxrt::config_get_str("upscale", "render_quality", "").c_str());
    if (!m || m->share <= 0.0) return;
    if (nxrt::gfx::tuning().engine_scene_scaled.load(std::memory_order_relaxed)) return;
    const bool is_native = m->share == 1.0;
    if (!is_native) {
        const int wide_w = nxrt::gfx::tuning().uw_base_w.load(std::memory_order_relaxed), wide_h = nxrt::gfx::tuning().uw_base_h.load(std::memory_order_relaxed);
        g_scene_share_x = find_top_level_share(wide_w > 0 ? wide_w : 3840);
        g_scene_share_y = find_top_level_share(wide_h > 0 ? wide_h : 2160);
    }
    struct Site { uint64_t off; uint32_t word; };
    static const Site kSites[] = {{0x1079554ull, 0xbd4abe60u}, {0x10793d8ull, 0xbd4abe61u}, {0x10749acull, 0x540007e0u}};
    for (const Site& s : kSites) {
        uint32_t word = 0;
        const bool mapped = nxrt::mem::is_mapped(main_base + s.off, 4);
        if (mapped) std::memcpy(&word, reinterpret_cast<const void*>(main_base + s.off), 4);
        if (word != s.word) {
            NXLOG_W("xc3", "native_scene: main+%llx is not the 3.0.0 scene scale apply: the game's dynamic resolution stays on",
                    static_cast<unsigned long long>(s.off));
            return;
        }
    }
    nxrt::hook_add_inline(main_base + 0x1079554ull, [](::Ctx* c, uint64_t, void*) {
        c->v[8].f[0] = g_scene_share_x;
        c->v[9].f[0] = g_scene_share_y;
        note_native_scene_hit(0);
    });
    nxrt::hook_add_inline(main_base + 0x10793d8ull, [](::Ctx* c, uint64_t, void*) {
        c->v[0].f[0] = g_scene_share_x;
        note_native_scene_hit(1);
    });
    if (is_native) {
        nxrt::hook_add_inline(main_base + 0x10749acull, native_scene_output_remake);
        nxrt::gfx::tuning().engine_scene_share.store(1.0f, std::memory_order_relaxed);
    }
    NXLOG_I("xc3", "native_scene: the game's 3D scene is held at its %s every frame (dynamic resolution off)", is_native ? "upscaler's output size" : "largest dynamic size");
}

// True when the upscaler the runtime is actually running keeps no temporal history. Only a spatial upscaler
// needs the game's Halton(2,3) sub-pixel jitter removed: with no accumulation every frame is a resample at a
// different sub-pixel offset, which is the wobbling moire in #94. TAAU / FSR / DLSS consume the jitter and must
// keep it. The answer comes from the runtime's live setting (F1 hot-switches it mid-session), not from the raw
// ini string, so the three mismatches reported in #94 - "spatial" not recognised, a case-sensitive compare, and
// a default that disagreed with the runtime's - cannot come back.
static bool upscaler_is_spatial() {
    std::string up = nxrt::nvn::dlss_live_info().upscaler;
    for (char& ch : up) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return up == "bilinear" || up == "spatial" || up == "nearest" || up == "none";
}

// Render context singleton (returned by main+0x7ccc20 / 0x7ccc30: *(uint64_t*)(main_base + 0x11c4090)).
static uint64_t xc3_render_ctx(uint64_t main_base) {
    const uint64_t slot = main_base + 0x11c4090ULL;
    if (!main_base || !nxrt::mem::is_mapped(slot, 8)) return 0;
    uint64_t ctx = 0;
    std::memcpy(&ctx, reinterpret_cast<const void*>(slot), 8);
    return ctx;
}

// Reads the active view slot index at ctx+0x1d54 (7508). Slot 0 is the main display view (0x71007cf984);
// non-zero slots are secondary offscreen 3D views (0x71007cf9d4, e.g. Poppi's Chapter 2 intro / Blade
// preview RTs whose dimensions scale relative to 1280x720).
static bool ctx_view_index(uint64_t ctx, uint32_t* out_idx) {
    if (!ctx || !nxrt::mem::is_mapped(ctx + 0x1d54ULL, 4)) return false;
    uint32_t idx = 0;
    std::memcpy(&idx, reinterpret_cast<const void*>(ctx + 0x1d54ULL), 4);
    if (out_idx) *out_idx = idx;
    return true;
}

static bool ctx_is_main_view(uint64_t ctx) {
    uint32_t idx = 0;
    if (!ctx_view_index(ctx, &idx)) return true;
    return idx == 0;
}

static bool rtmgr_is_main_view(uint64_t rtmgr) {
    if (!rtmgr || !nxrt::mem::is_mapped(rtmgr + 8, 8)) return true;
    uint64_t ctx = 0;
    std::memcpy(&ctx, reinterpret_cast<const void*>(rtmgr + 8), 8);
    return ctx_is_main_view(ctx);
}

// Checks that the active view slot is 0 and, when available, that obj matches slot 0's per-view object
// at *(ctx + 0x120) (ctx + 288, indexed by view_idx in main+0x7cfc5c / 0x7cfd60).
static bool obj_is_main_view(uint64_t main_base, uint64_t obj) {
    const uint64_t ctx = xc3_render_ctx(main_base);
    if (!ctx_is_main_view(ctx)) return false;
    if (obj && ctx && nxrt::mem::is_mapped(ctx + 0x120ULL, 8)) {
        uint64_t slot0 = 0;
        std::memcpy(&slot0, reinterpret_cast<const void*>(ctx + 0x120ULL), 8);
        if (slot0 && obj != slot0) return false;
    }
    return true;
}

template <typename T>
static T guest_load(uint64_t address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof value);
    return value;
}

template <typename T>
static void guest_store(uint64_t address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof value);
}

// ---- ultrawide UI fit (XC3 NS2 3.0.0) ----------------------------------------------------------------------------------------
// The record-time approach of jmars125/xc3-recomp (MIT, runtime/nvn_api_cmd.c: ui_note_target, ui_note_cam, ui_fit, ui_rect,
// ui_node, ui_shift), moved to this game's 3.0.0 main. Issue #7 has the addresses and how they were found.
//
// On a window wider than 16:9 the game's resolution table is widened (ns2_patch_resolution_table), so the 3D scene widens Hor+,
// while the 2D UI layouts still draw onto a 16:9 clip space. Shrinking the Vulkan viewport in nvn_replay instead double-squishes
// the 3D-tilted menus, cuts off clipping panes and gauges, leaves bright strips beside full-screen dims and races on UBO address
// reuse. So each flat 2D UI element's clip-space transform (UBO 0: f[0], f[1], f[3]) and each clipping pane's viewport/scissor is
// narrowed as it is recorded, on the guest thread:
// - 3D-tilted menus (UBO 1 perspective camera, p[12..14] != 0) already use the real frame aspect. Beside the centre they move as a whole.
// - Full-canvas fades, dims and vignettes keep the full width.
// - Offscreen UI targets and draws inside an already narrowed clipping viewport are left alone.
// - Each layout (a top object of the UI draw-list walker main+0x1167ec0) moves as a whole: to a screen edge when all of it is on that
//   side of the 16:9 canvas (minimap, party list; [xc3] uw_ui_edges, default on), else it stays centred, like every menu.
// UI placed at a world position moves by the part of that shift its point has, so it stays on its target (uw_placer_entry).
#define UW_BIND_RET   0xfb80a0ull   // x30 in nvnCommandBufferBindUniformBuffer(s) from the UI wrapper (main+0xfb7fe0)
#define UW_BIND_LR    0x1175ae8ull  // wrapper's caller return address saved in its frame
#define UW_CLIP_LR    0x1175474ull  // clipping pane viewport/scissor setter's return address (bl 0xfbbaa0)
#define UW_ROOT_LR    0x1171130ull  // layout draw loop return address (main+0x1171100; list entry saved at fp+0x58)
#define UW_FULL_WIDTH 1.9f
#define UW_SIDE_REACH 0.4f    // the list of collected items ends at 0.49
#define UW_SURE_SIDE_REACH 0.85f
#define UW_LAYOUT_LAYER 0x120       // of a layout object, 16 bits: the game draws higher layers later (main+0x1146fb0 reads it)
#define UW_FIRST_MENU_LAYER 0x30    // the display of the field and of fights is on 0x26..0x2d; title, loading, options and button hints are on 0x38..0x5a
#define UW_LAYOUT_GONE 30   // frames without a draw

static unsigned g_uw_w = 0, g_uw_h = 0;
static float g_uw_k = 1.0f;
static bool g_uw_edges = true;
static int g_uw_trace = 0;

static thread_local int t_ui_on_output = 0;
static thread_local float t_ui_width = 0.0f, t_ui_height = 0.0f;   // of the target the UI is drawn on
static thread_local int t_ui_in_rect = 0;
static thread_local uint64_t t_ui_cam = 0;
static thread_local uint32_t t_ui_frame = 0;

static bool uw_stack_ok(uint64_t sp, uint64_t a, uint64_t len) {
    static thread_local uint64_t lo = 0, hi = 0;
    if (sp < lo || sp >= hi) {
        MEMORY_BASIC_INFORMATION mi{};
        if (!VirtualQuery(reinterpret_cast<void *>(sp), &mi, sizeof mi) || mi.State != MEM_COMMIT) { lo = hi = 0; return false; }
        lo = reinterpret_cast<uint64_t>(mi.BaseAddress);
        hi = lo + mi.RegionSize;
    }
    return a >= sp && a >= lo && a + len <= hi;
}

static uint64_t uw_frame_lr(uint64_t sp, uint64_t fp) {
    if (!fp || (fp & 7) || !uw_stack_ok(sp, fp, 16)) return 0;
    return *reinterpret_cast<const uint64_t *>(fp + 8);
}

static uint64_t uw_node(const ::Ctx *c) {
    const uint64_t sp = c->x[31], root_lr = g_main_base + UW_ROOT_LR;
    uint64_t fp = c->x[29];
    for (int d = 0; d < 32 && fp; ++d) {
        if ((fp & 7) || !uw_stack_ok(sp, fp, 0x60)) return 0;
        const uint64_t *f = reinterpret_cast<const uint64_t *>(fp);
        if (f[1] == root_lr) return f[11];   // caller's x19 (layout list entry) saved at fp + 0x58
        if (f[0] <= fp) return 0;
        fp = f[0];
    }
    return 0;
}

// The UI draw-list walker (main+0x1167ec0) draws one layout object: its elements, and its child objects through itself (the call at
// main+0x1168078). Its 0x60-byte frame sits at the entry sp - 0x60. The entry hook keeps this thread's active walkers (frame -> object);
// a new entry at a frame means every walker at or below that frame has returned.
#define UW_WALKER     0x1167ec0ull
#define UW_WALKER_END 0x116808cull
static thread_local uint64_t t_uw_walk_fp[32], t_uw_walk_obj[32];
static thread_local int t_uw_walk_n = 0;

static int uw_walker_entry(::Ctx *c, uint64_t, void *) {
    const uint64_t fp = c->x[31] - 0x60;
    while (t_uw_walk_n > 0 && t_uw_walk_fp[t_uw_walk_n - 1] <= fp) --t_uw_walk_n;
    if (t_uw_walk_n < 32) {
        t_uw_walk_fp[t_uw_walk_n] = fp;
        t_uw_walk_obj[t_uw_walk_n] = c->x[0];
        ++t_uw_walk_n;
    }
    return 0;
}

// The objects a UI draw sits in, from the layout's top object down (each a walker on the call stack): returns how many.
static int uw_object_chain(const ::Ctx *c, uint64_t *out, int max) {
    const uint64_t sp = c->x[31], root_lr = g_main_base + UW_ROOT_LR;
    const uint64_t walker = g_main_base + UW_WALKER, walker_end = g_main_base + UW_WALKER_END;
    uint64_t frames[16];
    int n = 0;
    uint64_t fp = c->x[29];
    for (int d = 0; d < 40 && fp; ++d) {
        if ((fp & 7) || !uw_stack_ok(sp, fp, 0x60)) return 0;
        const uint64_t *f = reinterpret_cast<const uint64_t *>(fp);
        if (f[1] >= walker && f[1] < walker_end && n < 16) frames[n++] = f[0];   // called from a walker: f[0] is that walker's frame
        if (f[1] == root_lr) break;
        if (f[0] <= fp) return 0;
        fp = f[0];
    }
    int depth = 0;
    for (int i = n - 1; i >= 0 && depth < max; --i) {
        for (int j = 0; j < t_uw_walk_n; ++j) {
            if (t_uw_walk_fp[j] != frames[i]) continue;
            out[depth++] = t_uw_walk_obj[j];
            break;
        }
    }
    return depth;
}

// UI the game places at a world position (quest markers, enemy labels, the target ring, name plates, talk bubbles, field icons). The
// game projects the point onto its 1920 wide canvas, which spans the whole 3D frame, clamps it there and hands the place to the layout
// position setter main+0x1150760. The hooks below keep each thread's last point and record its distance from the object the setter
// places; its draws move by the share of the edge shift the point has (uw_item_shift: none at the centre, all of it at an edge), and
// the game's own clamps, on-screen tests and culling keep working on 0..1920.
//
// The logic projects with its newest camera step, but the picture shows the camera the stick has turned since. So the setter's hook also
// keeps the point's world place, and the draws move by the distance to where the drawn camera has it.
#define UW_CANVAS_CENTRE  960.0f
#define UW_CANVAS_MIDDLE  540.0f

struct CanvasPoint { float x, y; };                        // on the 1920x1080 canvas
struct DrawnSteps { uint32_t from, to; float share; };     // the camera steps the picture blends
static std::optional<DrawnSteps> find_drawn_steps();
static uint32_t count_field_steps();
static std::optional<CanvasPoint> project_into_drawn_picture(const ::Ctx* c, const float world[3]);

struct UwProjectedPoint {
    float world[3] = {};
    CanvasPoint canvas = {UW_CANVAS_CENTRE, UW_CANVAS_MIDDLE};
    bool is_in_front = false;   // false: no world point
};
static thread_local float t_uw_point_x = UW_CANVAS_CENTRE;   // the final place, after the game's clamps
static thread_local UwProjectedPoint t_uw_projected;

// Where each kind of world UI has its point's final canvas x (clamped, and on the right side for a target behind the camera).
struct UwPointSite { uint64_t offset; int reg; };
static constexpr UwPointSite kUwPointSites[] = {
    {0x649634, 2},   // quest marker
    {0x7be2b4, 0},   // enemy label
    {0x8c25b4, 0},   // name plate
    {0x96dc08, 0},   // field target
    {0x96eb38, 0},   // target ring
};
static void uw_note_point(::Ctx *c, uint64_t, void *site) { t_uw_point_x = c->v[static_cast<const UwPointSite *>(site)->reg].f[0]; }

#define CAMERA_STATE_FOV  0x1f8   // the vertical field of view of a camera state, in degrees

// Where the Panini projection shows a point the game projected with a camera of this field of view.
static CanvasPoint bend_canvas_point(CanvasPoint flat, float fov_degrees) {
    const nxrt::gfx::Tuning &tuning = nxrt::gfx::tuning();
    const bool is_picture_bent = tuning.panini_fov.load(std::memory_order_relaxed) > 0.0f;
    if (!is_picture_bent) return flat;
    const nxrt::PaniniView view = nxrt::make_panini_view(tuning.panini_strength.load(std::memory_order_relaxed), fov_degrees,
                                                         tuning.panini_aspect.load(std::memory_order_relaxed));
    if (view.strength <= 0.0f) return flat;
    const nxrt::PaniniPoint bent = nxrt::bend_to_panini(view, {(flat.x / UW_CANVAS_CENTRE - 1.0f) * view.half_width,
                                                               (flat.y / UW_CANVAS_MIDDLE - 1.0f) * view.half_height});
    return {(bent.x / view.half_width + 1.0f) * UW_CANVAS_CENTRE, (bent.y / view.half_height + 1.0f) * UW_CANVAS_MIDDLE};
}

// main+0x2b1af0, the projection all world UI calls, once it has written {x, y} to [x20] for the world point [x19] and the camera x1.
// The game goes on with the bent point, so its clamps and on-screen tests fit the picture.
static void uw_note_projection(::Ctx *c, uint64_t, void *) {
    t_uw_projected.canvas = guest_load<CanvasPoint>(c->x[20]);
    std::memcpy(t_uw_projected.world, reinterpret_cast<const void *>(c->x[19]), sizeof t_uw_projected.world);
    t_uw_projected.is_in_front = (c->x[0] & 1) != 0;
    if (t_uw_projected.is_in_front) {
        const uint64_t camera_state = guest_load<uint64_t>(c->x[1] + 0x80);
        t_uw_projected.canvas = bend_canvas_point(t_uw_projected.canvas, guest_load<float>(camera_state + CAMERA_STATE_FOV));
        guest_store(c->x[20], t_uw_projected.canvas);
    }
    t_uw_point_x = t_uw_projected.canvas.x;
}

// main+0x96ef00, the target ring's own projection, for the world point x2 and the scene at [x0 + 0x10], to [x1]. It takes the shared one
// instead, so it is noted and bent like all others. Only its own turns a point behind the camera around (+0x96f084), to the right edge.
static int uw_project_ring(::Ctx *c, uint64_t, void *) {
    static const nxrt::GuestFn project = nxrt::fn_lookup(g_main_base + 0x2b1af0);
    if (!project) return 0;
    const uint64_t ring = c->x[0], canvas_point = c->x[1], world_point = c->x[2];
    c->x[0] = canvas_point;
    c->x[1] = guest_load<uint64_t>(ring + 0x10);
    project(c);
    const bool is_in_front = (c->x[0] & 1) != 0;
    if (is_in_front) return 1;
    c->x[0] = ring;
    c->x[1] = canvas_point;
    c->x[2] = world_point;
    return 0;
}

// main+0x77f988: a talk bubble that takes a fixed place on the canvas instead of its speaker's.
static void uw_note_fixed_place(::Ctx *, uint64_t, void *) {
    t_uw_point_x = UW_CANVAS_CENTRE;
    t_uw_projected = {};
}

#define UW_PLACER         0x1150760ull
#define UW_MARKED_SLOTS   1024
#define UW_LAYOUT_X       0x3c0   // the canvas x a layout object draws at this frame, between the places the setter was given
static std::atomic<uint64_t> g_uw_marked_obj[UW_MARKED_SLOTS];
static std::atomic<uint32_t> g_uw_marked_frame[UW_MARKED_SLOTS];

struct UwWorldPlace {
    uint32_t steps = 0;       // the camera steps made when it was set
    float world[3] = {};
    float point_x = 0.0f;     // on the canvas, after the game's clamps
    bool is_free = false;     // the game shows it at its world point; false: held at an edge, or without a world point
    bool has_world = false;
};
struct UwMarked {
    UwWorldPlace places[4];   // the last places, newest at next - 1
    uint32_t next = 0;
    float anchor_x = 0.0f, anchor_y = 0.0f;   // the point's canvas place minus the object's
};
static UwMarked g_uw_marked[UW_MARKED_SLOTS];
static std::mutex g_uw_marked_mu;

static unsigned uw_marked_home(uint64_t obj) { return static_cast<unsigned>(((obj >> 4) * 0x9E3779B97F4A7C15ull) >> 54); }

// The return addresses of the calls that place world UI: straight into the setter's thunk main+0x1146e50, or through main+0x708410,
// whose last call before the thunk returns to main+0xf78734 and has the caller in its frame.
static bool uw_places_world_ui(const ::Ctx *c) {
    static constexpr uint64_t kThunkCalls[] = {0x7bdc44, 0x7be894, 0x8c1f40, 0x8c2ba0};
    static constexpr uint64_t kWidgetCalls[] = {0x649660, 0x6496d0, 0x77f998, 0x8b1444, 0x8c61c0, 0x8c61e4, 0x96dc1c, 0x96ebe4};
    const uint64_t ret = c->x[30] - g_main_base;
    if (ret != 0xf78734ull) return std::ranges::count(kThunkCalls, ret) != 0;
    const uint64_t widget_ret = uw_frame_lr(c->x[31], c->x[29]) - g_main_base;
    return std::ranges::count(kWidgetCalls, widget_ret) != 0;
}

static int uw_placer_entry(::Ctx *c, uint64_t, void *) {
    if (!uw_places_world_ui(c)) return 0;
    const UwProjectedPoint &projected = t_uw_projected;
    const bool is_clamped = std::fabs(t_uw_point_x - projected.canvas.x) > 0.5f;
    const bool is_in_height = projected.canvas.y >= 0.0f && projected.canvas.y <= 2.0f * UW_CANVAS_MIDDLE;
    UwWorldPlace place;
    place.steps = count_field_steps();
    std::memcpy(place.world, projected.world, sizeof place.world);
    place.point_x = t_uw_point_x;
    place.has_world = projected.is_in_front || is_clamped;
    place.is_free = projected.is_in_front && !is_clamped && is_in_height;
    const uint64_t obj = c->x[0];
    const uint32_t frame = nxrt::nvn::guest_present_count();
    const unsigned home = uw_marked_home(obj);
    unsigned slot = home;
    for (unsigned probe = 0; probe < 4; ++probe) {   // its own slot, else the one marked longest ago
        const unsigned s = (home + probe) & (UW_MARKED_SLOTS - 1);
        if (g_uw_marked_obj[s].load(std::memory_order_relaxed) == obj) { slot = s; break; }
        if (frame - g_uw_marked_frame[s].load(std::memory_order_relaxed) > frame - g_uw_marked_frame[slot].load(std::memory_order_relaxed))
            slot = s;
    }
    {
        std::lock_guard<std::mutex> lk(g_uw_marked_mu);
        UwMarked &marked = g_uw_marked[slot];
        const bool is_new = g_uw_marked_obj[slot].load(std::memory_order_relaxed) != obj;
        if (is_new) marked = {};
        marked.places[marked.next++ % std::size(marked.places)] = place;
        marked.anchor_x = t_uw_point_x - c->v[0].f[0];
        if (place.is_free) marked.anchor_y = projected.canvas.y - c->v[1].f[0];
    }
    g_uw_marked_frame[slot].store(frame, std::memory_order_relaxed);
    g_uw_marked_obj[slot].store(obj, std::memory_order_release);
    return 0;
}

static int uw_find_marked_slot(uint64_t obj) {
    const unsigned home = uw_marked_home(obj);
    for (unsigned probe = 0; probe < 4; ++probe) {
        const unsigned s = (home + probe) & (UW_MARKED_SLOTS - 1);
        if (g_uw_marked_obj[s].load(std::memory_order_acquire) == obj) return static_cast<int>(s);
    }
    return -1;
}

// main+0x114e994, in the layout object's constructor: the memory of a marked object now holds another one.
static void uw_forget_object(::Ctx *c, uint64_t, void *) {
    const int slot = uw_find_marked_slot(c->x[19]);
    if (slot >= 0) g_uw_marked_obj[slot].store(0, std::memory_order_relaxed);
}

// The newest place set by the given camera step.
static const UwWorldPlace *uw_find_place(const UwMarked &marked, uint32_t step) {
    const uint32_t kept = (std::min)(marked.next, static_cast<uint32_t>(std::size(marked.places)));
    for (uint32_t age = 1; age <= kept; ++age) {
        const UwWorldPlace &place = marked.places[(marked.next - age) % std::size(marked.places)];
        const bool is_set_by_then = static_cast<int32_t>(step + 1 - place.steps) >= 0;
        if (is_set_by_then) return &place;
    }
    return nullptr;
}

// Where the drawn camera has the world point of a marked object. drawn: where the game draws it.
static CanvasPoint uw_project_marked(const ::Ctx *c, const UwMarked &marked, CanvasPoint drawn) {
    const std::optional<DrawnSteps> steps = find_drawn_steps();
    if (!steps) return drawn;
    const UwWorldPlace *to = uw_find_place(marked, steps->to);
    if (!to || !to->has_world) return drawn;
    const UwWorldPlace *older = uw_find_place(marked, steps->from);
    const UwWorldPlace *from = older && older->has_world ? older : to;
    float world[3];
    for (int axis = 0; axis < 3; ++axis) world[axis] = from->world[axis] + (to->world[axis] - from->world[axis]) * steps->share;
    const std::optional<CanvasPoint> point = project_into_drawn_picture(c, world);
    if (!point) return drawn;
    const bool is_inside = std::fabs(point->x - UW_CANVAS_CENTRE) <= std::fabs(to->point_x - UW_CANVAS_CENTRE) &&
                           std::fabs(point->y - UW_CANVAS_MIDDLE) <= UW_CANVAS_MIDDLE;
    if (!to->is_free && !is_inside) return drawn;
    return {std::clamp(point->x, 0.0f, 2.0f * UW_CANVAS_CENTRE), std::clamp(point->y, 0.0f, 2.0f * UW_CANVAS_MIDDLE)};
}

struct UwWorldPoint {
    float x;                  // -1 at the left edge of the frame, 1 at the right
    float shift_x, shift_y;   // from where the game draws it, in the same unit (y up)
};

// The point an object stands for.
static std::optional<UwWorldPoint> uw_find_world_point(const ::Ctx *c, uint64_t obj) {
    const int slot = uw_find_marked_slot(obj);
    if (slot < 0) return std::nullopt;
    std::lock_guard<std::mutex> lk(g_uw_marked_mu);
    const UwMarked &marked = g_uw_marked[slot];
    const CanvasPoint place = guest_load<CanvasPoint>(obj + UW_LAYOUT_X);
    const CanvasPoint drawn = {place.x + marked.anchor_x, place.y + marked.anchor_y};
    const CanvasPoint point = uw_project_marked(c, marked, drawn);
    return UwWorldPoint{std::clamp(point.x / UW_CANVAS_CENTRE - 1.0f, -1.0f, 1.0f), (point.x - drawn.x) / UW_CANVAS_CENTRE,
                        (drawn.y - point.y) / UW_CANVAS_MIDDLE};
}

// What a layout has covered since it appeared. That only grows, so its side can't change back and forth while items move in it.
struct UwLayout {
    uint32_t first_frame = 0, drawn_frame = 0;
    float lo = 1.0f, hi = -1.0f;
    std::optional<int> side;
    bool is_menu = false;           // it stays in the middle, like the menu's button hints
    bool has_inner_items = false;   // false: only items anchored on a screen edge, like the battle frame's corner glows
};

static bool uw_is_menu(uint64_t layout_object) { return guest_load<uint16_t>(layout_object + UW_LAYOUT_LAYER) >= UW_FIRST_MENU_LAYER; }

// Nothing while a layout in its first picture can still get the items that decide.
static std::optional<int> uw_find_side(const UwLayout &layout) {
    const bool is_right = layout.lo > 0.0f, is_left = layout.hi < 0.0f;
    if (layout.is_menu || (!is_right && !is_left)) return 0;
    const float reach = is_right ? layout.hi : -layout.lo;
    const bool may_get_more_items = layout.first_frame == t_ui_frame;
    if (may_get_more_items && reach < UW_SURE_SIDE_REACH) return std::nullopt;
    if (reach < UW_SIDE_REACH) return 0;
    return is_right ? 1 : -1;
}

// One picture later is better than one picture in the wrong place.
static float uw_find_side_shift(std::optional<int> side, float k) {
    constexpr float kOutOfPicture = 4.0f;
    return side ? static_cast<float>(*side) * (1.0f - k) : kOutOfPicture;
}

static const UwLayout &uw_add_item(uint64_t object, bool is_menu, float lo, float hi, bool is_on_edge) {
    static thread_local std::unordered_map<uint64_t, UwLayout> layouts;
    UwLayout &layout = layouts[object];
    const bool is_new = t_ui_frame - layout.drawn_frame > UW_LAYOUT_GONE;
    if (is_new) {
        layout = {};
        layout.first_frame = layout.drawn_frame = t_ui_frame;
        std::erase_if(layouts, [](const auto &entry) { return t_ui_frame - entry.second.drawn_frame > UW_LAYOUT_GONE; });
    }
    layout.drawn_frame = t_ui_frame;
    layout.lo = (std::min)(layout.lo, lo);
    layout.hi = (std::max)(layout.hi, hi);
    layout.has_inner_items |= !is_on_edge;
    layout.is_menu = is_menu;
    const std::optional<int> side = uw_find_side(layout);
    if (g_uw_trace && (is_new || side != layout.side)) {
        NXLOG_I("xc3", "uw: layout %llx -> side %d (%s, ends %.3f..%.3f, menu %d)", static_cast<unsigned long long>(object), side.value_or(9),
                is_new ? "new" : "changed", layout.lo, layout.hi, layout.is_menu);
    }
    layout.side = side;
    return layout;
}

// The shift of one item: that of its layout. edge: -1 or 1 for an item anchored on that screen edge.
struct UwShift { float x = 0.0f, y = 0.0f; };
static UwShift uw_item_shift(const ::Ctx* c, float lo, float hi, int edge, float k) {
    uint64_t objects[16];
    const int depth = uw_object_chain(c, objects, 16);
    for (int d = 0; d < depth; ++d) {
        const std::optional<UwWorldPoint> point = uw_find_world_point(c, objects[d]);
        if (!point) continue;
        if (g_uw_trace) {
            static thread_local uint64_t logged = 0;
            if (logged != objects[d]) NXLOG_I("xc3", "uw: object %llx is placed by a marker (depth %d of %d)", static_cast<unsigned long long>(objects[d]), d, depth);
            logged = objects[d];
        }
        return {point->x * (1.0f - k) + point->shift_x * k, point->shift_y};
    }
    const bool is_fitted = g_uw_w != 0;
    if (!is_fitted) return {};
    const bool is_menu = depth > 0 && uw_is_menu(objects[0]);
    const UwLayout &layout = uw_add_item(depth > 0 ? objects[0] : uw_node(c), is_menu, lo, hi, edge != 0);
    const std::optional<int> layout_side = g_uw_edges ? layout.side : 0;
    return {uw_find_side_shift(layout.has_inner_items ? layout_side : edge, k)};
}

static void uw_note_target(int w, int h, bool is_display) {
    (void)is_display;
    const bool is_fitted = g_uw_w != 0;   // otherwise only world UI moves, on any target
    const int on = !is_fitted || (w == static_cast<int>(g_uw_w) && h == static_cast<int>(g_uw_h)) ? 1 : 0;
    if (on) t_ui_frame = nxrt::nvn::guest_present_count();
    t_ui_on_output = on;
    t_ui_width = static_cast<float>(w);
    t_ui_height = static_cast<float>(h);
    t_ui_in_rect = 0;
    t_ui_cam = 0;
}

// Where an item of a tilted panel starts on the screen: -1 the left edge, 1 the right. Its length is in its vertices, so its end is unknown.
static std::optional<float> uw_project_item_start(const float *item, const float *camera) {
    const float x = item[3], y = item[7], z = item[11];
    const float w = camera[12] * x + camera[13] * y + camera[14] * z + camera[15];
    if (w <= 0.0f) return std::nullopt;
    return (camera[0] * x + camera[1] * y + camera[2] * z + camera[3]) / w;
}

// The tilted layouts of a picture can share one camera, so they have one side: that of all they covered in the last picture. Nothing in their
// first picture.
static std::optional<int> uw_find_tilted_side(const UwLayout &layout) {
    static thread_local UwLayout last, drawn;
    const bool is_next_picture = drawn.drawn_frame != t_ui_frame;
    if (is_next_picture) {
        last = drawn;
        drawn = {};
        drawn.drawn_frame = t_ui_frame;
    }
    constexpr float kSlack = 0.05f;   // the ability wheel starts 2 pixels from the centre
    drawn.lo = (std::min)(drawn.lo, layout.lo + kSlack);
    drawn.hi = (std::max)(drawn.hi, layout.hi - kSlack);
    drawn.is_menu |= layout.is_menu;
    const bool has_last_picture = last.drawn_frame != 0 && t_ui_frame - last.drawn_frame <= UW_LAYOUT_GONE;
    return has_last_picture ? uw_find_side(last) : std::nullopt;
}

// A tilted 3D panel beside the centre (the ability wheel of a fight) moves to its screen edge as a whole: its camera moves, so its shape stays.
static void uw_move_tilted_panel(const ::Ctx *c, const float *item, float *camera) {
    const bool is_fitted = g_uw_w != 0;
    if (!is_fitted) return;
    uint64_t objects[16];
    const int depth = uw_object_chain(c, objects, 16);
    const bool is_at_world_point = std::any_of(objects, objects + depth, [](uint64_t object) { return uw_find_marked_slot(object) >= 0; });
    const std::optional<float> start = uw_project_item_start(item, camera);
    if (depth == 0 || is_at_world_point || !start) return;
    static thread_local struct { uint64_t camera; float x0, x3, shift; } moved[64];
    const uint64_t address = reinterpret_cast<uint64_t>(camera);
    auto &last = moved[(address >> 8) & 63u];   // uniform buffers start at multiples of 256 bytes
    const bool is_moved = last.camera == address && last.x0 == camera[0] && last.x3 == camera[3];
    const float k = g_uw_k, own_start = (*start - (is_moved ? last.shift : 0.0f)) / k;
    const std::optional<int> side = uw_find_tilted_side(uw_add_item(objects[0], uw_is_menu(objects[0]), own_start, own_start, false));
    const bool can_move = g_uw_edges && side != 0 && !is_moved;
    if (!can_move) return;
    const float shift = uw_find_side_shift(side, k);
    for (int column = 0; column < 4; ++column) camera[column] += shift * camera[12 + column];
    last = {address, camera[0], camera[3], shift};
}

static void uw_ubo_bind(uint32_t stage, int index, uint64_t addr, uint64_t size) {
    if (!t_ui_on_output || stage != 0 || !addr) return;
    ::Ctx *c = nxrt::kernel::current_ctx();
    if (!c || c->x[30] != g_main_base + UW_BIND_RET) return;
    if (index == 1) {
        t_ui_cam = (size >= 0x40) ? addr : 0;
        return;
    }
    if (index != 0 || t_ui_in_rect || size < 0x80 || size > 0x400) return;
    if (uw_frame_lr(c->x[31], c->x[29]) != g_main_base + UW_BIND_LR) return;
    if (t_ui_cam) {   // perspective camera (3D-tilted X menu, etc.): game already projected for real aspect
        float *camera = reinterpret_cast<float *>(t_ui_cam);
        const bool is_tilted = camera[12] != 0.0f || camera[13] != 0.0f || camera[14] != 0.0f;
        if (is_tilted) return uw_move_tilted_panel(c, reinterpret_cast<const float *>(addr), camera);
    }
    float *f = reinterpret_cast<float *>(addr);
    if (f[2] != 0.0f || f[6] != 0.0f || f[8] != 0.0f || f[9] != 0.0f || f[10] != 0.0f || f[11] != 0.0f) return;
    static thread_local struct { uint64_t addr; float x, t; } done[256];
    const unsigned slot = static_cast<unsigned>(addr >> 4) & 255u;
    if (done[slot].addr == addr && done[slot].x == f[0] && done[slot].t == f[3]) return;
    const float a = f[3], b = f[3] + f[0];
    float lo = a < b ? a : b, hi = a < b ? b : a;
    const float rx = std::hypot(f[0], f[1]), ry = std::hypot(f[4], f[5]);
    const bool is_square = rx > 0.0f && std::fabs(ry / rx - 16.0f / 9.0f) <= 0.02f;
    // Full-canvas fades, dim layers, and vignettes keep full width; canvas-unit shapes (minimap ring/compass, and
    // non-uniformly scaled canvas-unit meshes such as the Objective backdrop with |f[0]| > 2.05) narrow by origin.
    if (std::fabs(f[0]) >= UW_FULL_WIDTH || (hi - lo >= 1.0f && (lo <= -0.99f || hi >= 0.99f))) {
        if (f[1] == 0.0f && f[4] == 0.0f && f[0] > 0.0f && f[5] < 0.0f &&
            std::fabs(f[3] + 1.0f) < 0.001f && std::fabs(f[7] - 1.0f) < 0.001f) {
            if (!nxrt::media::is_movie_playing()) return;
            // the whole-canvas quad of a movie (16:9 video): a centred 16:9 frame, black beside it
            f[0] *= g_uw_k;
            f[3] *= g_uw_k;
            done[slot].addr = addr;
            done[slot].x = f[0];
            done[slot].t = f[3];
            return;
        }
        const bool is_canvas_mesh = is_square || (std::fabs(f[0]) > 2.05f && (lo > -0.99f || hi < 0.99f));
        if (!is_canvas_mesh) return;
        // a canvas-unit layer placed at the screen centre is the whole screen (the tutorial's dim): it keeps full width
        if (std::fabs(f[3]) < 0.001f && std::fabs(f[7]) < 0.001f) return;
        lo = hi = f[3];
    } else if (is_square && rx >= UW_FULL_WIDTH) {   // a canvas-unit mesh that turns: its x scale shrinks, not the mesh
        lo = hi = f[3];
    }
    const float k = g_uw_k;
    const int edge = f[3] <= -0.99f ? -1 : f[3] >= 0.99f ? 1 : 0;
    const UwShift shift = uw_item_shift(c, lo, hi, edge, k);
    f[0] *= k;
    f[1] *= k;
    f[3] = f[3] * k + shift.x;
    f[7] += shift.y;
    done[slot].addr = addr;
    done[slot].x = f[0];
    done[slot].t = f[3];
}

static void uw_rect(float r[4], bool viewport) {
    const bool has_target = t_ui_width > 0.0f;
    if (!has_target || !t_ui_on_output) return;
    if (r[0] <= 0.0f && r[2] >= t_ui_width) {
        if (viewport) t_ui_in_rect = 0;
        return;
    }
    ::Ctx *c = nxrt::kernel::current_ctx();
    if (!c || uw_frame_lr(c->x[31], c->x[29]) != g_main_base + UW_CLIP_LR) return;
    const float k = g_uw_k;
    const float mid = t_ui_width * 0.5f;
    const float lo = r[0] / mid - 1.0f, hi = (r[0] + r[2]) / mid - 1.0f;
    const UwShift shift = uw_item_shift(c, lo, hi, 0, k);
    const float x = mid + (r[0] - mid) * k + shift.x * mid;
    const float w = r[2] * k;
    r[0] = std::floor(x + 0.5f);
    r[2] = std::floor(x + w + 0.5f) - r[0];
    r[1] -= std::floor(shift.y * t_ui_height * 0.5f + 0.5f);
    if (viewport) t_ui_in_rect = 1;
}

// ---- 3.0.0 built-in code patches and resolution table ------------------------------------------------------------------------
static constexpr uint64_t kNs2CanvasPatchOff = 0x1174540ull;                 // the UI canvas size, patched to stay 1920x1080
static constexpr uint32_t kNs2CanvasPatch    = 0x1e204060u;                  // fmov s0, s3
static constexpr uint64_t kNs2ResTableOff    = 0x14eab3cull;                 // 7 (w, h) u32 pairs in .rodata

// Set up applies tools/mods/xc3_builtin_patches.py to main before the lift; an older setup (or another build of the game) did
// not, and then none of this may arm: a widened table without the canvas fix shrinks the whole UI.
static bool ns2_builtin_patches_present(uint64_t main_base) {
    const uint64_t address = main_base + kNs2CanvasPatchOff;
    if (!nxrt::mem::is_mapped(address, 4)) return false;
    uint32_t word = 0;
    std::memcpy(&word, reinterpret_cast<const void*>(address), sizeof word);
    return word == kNs2CanvasPatch;
}

// Widens pairs 1..6 of the resolution table to the frame (pair 1, the full-size tier) and its steps down, each a multiple of 4
// so the game's quarter-resolution TSSAO gather never lands between depth texels (black splotches on the ground). Pair 0 stays.
// Refuses anything but the vanilla 3.0.0 table.
static bool ns2_patch_resolution_table(uint64_t main_base, unsigned w, unsigned h) {
    static constexpr uint32_t kVanilla[14] = {2560, 1440, 3840, 2160, 3072, 1728, 2560, 1440, 1920, 1080, 1536, 864, 1280, 720};
    auto r4 = [](double v) -> uint32_t {
        const uint32_t u = static_cast<uint32_t>(v + 2.0) & ~3u;
        return u < 4u ? 4u : u;
    };
    const uint64_t table_addr = main_base + kNs2ResTableOff;
    if (!nxrt::mem::is_mapped(table_addr, sizeof kVanilla)) return false;
    if (std::memcmp(reinterpret_cast<const void*>(table_addr), kVanilla, sizeof kVanilla) != 0) {
        NXLOG_W("xc3", "ultrawide: the resolution table at main+0x%llx is not 3.0.0's; left alone",
                static_cast<unsigned long long>(kNs2ResTableOff));
        return false;
    }
    const uint32_t want[14] = {
        2560, 1440,
        w, h,
        r4(w * 0.8),       r4(h * 0.8),
        r4(w * 2.0 / 3.0), r4(h * 2.0 / 3.0),
        r4(w * 0.5),       r4(h * 0.5),
        r4(w * 0.4),       r4(h * 0.4),
        r4(w / 3.0),       r4(h / 3.0),
    };
    if (!nxrt::mem::protect(table_addr, sizeof want, nxrt::mem::Prot::RW)) {
        NXLOG_W("xc3", "ultrawide: cannot make the resolution table writable");
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(table_addr), want, sizeof want);
    nxrt::mem::protect(table_addr, sizeof want, nxrt::mem::Prot::R);
    NXLOG_I("xc3", "ultrawide: resolution table widened to %ux%u (steps down to %ux%u)", w, h, want[12], want[13]);
    return true;
}

// The frame the UI fits: [xc3] uw_frame when set, else [am] resolution when it is wider than 16:9 (the F1 output resolution),
// else the window the game started in. Capped at 7680 wide and 2160 high (keeping the aspect) and rounded to multiples of 4, the
// size the widened table hands the game, which is what uw_note_target compares render targets against.
static bool ns2_uw_frame(unsigned* out_w, unsigned* out_h, const char** src) {
    const std::string mode = nxrt::config_get_str("xc3", "ultrawide", "auto");
    if (mode == "off" || mode == "0" || mode == "false" || mode == "OFF" || mode == "FALSE") return false;
    auto parse = [](const std::string& s, double* w, double* h) {
        unsigned a = 0, b = 0;
        if (s.empty() || std::sscanf(s.c_str(), "%u%*[xX]%u", &a, &b) != 2 || a < 640 || b < 360) return false;
        *w = a;
        *h = b;
        return true;
    };
    double w = 0, h = 0;
    if (parse(nxrt::config_get_str("xc3", "uw_frame", ""), &w, &h)) {
        *src = "[xc3] uw_frame";
    } else if (parse(nxrt::config_get_str("am", "resolution", ""), &w, &h) && w / h > 1.80) {
        *src = "[am] resolution";
    } else if (g_boot_win_w >= 640 && g_boot_win_h >= 360) {
        w = g_boot_win_w;
        h = g_boot_win_h;
        *src = "window";
    } else {
        return false;
    }
    if (w > 7680.0) { h *= 7680.0 / w; w = 7680.0; }
    if (h > 2160.0) { w *= 2160.0 / h; h = 2160.0; }
    *out_w = static_cast<unsigned>(w + 2.0) & ~3u;
    *out_h = static_cast<unsigned>(h + 2.0) & ~3u;
    return true;
}

// The 3D camera: the scene's caller (main+0x127a770) hands the perspective setter a fixed 16:9 aspect (0x3fe38e39), whatever size the
// widened table renders at, so the picture is stretched. The setter (main+0x11f8950) copies {fov, aspect, near, far} to [cam + 0x420];
// the projection updater (main+0x11fec50) covers cameras whose aspect was written without it. A 16:9 aspect becomes the frame's (Hor+).
static float g_ns2_camera_aspect = 16.0f / 9.0f;

static bool is_console_aspect(float aspect) {
    return aspect >= 1.70f && aspect <= 1.85f;
}

// The field camera turned in every picture. The game moves it 30 times a second and draws a blend of its last two steps, up to 33 ms late.
// Here each frame adds its part of the stick's turn, the blend shows it at once, and the next step takes the same sum: the speed stays the
// game's. Offsets in docs/XC3-MAIN-SITES.md.
struct FieldUpdate {
    nxrt::extras::FrameWarpOrbit orbit;
    float eye[3] = {};
    nxrt::extras::FrameWarpTurn by_stick;   // turned by the stick so far
    uint32_t number = 0;                    // counts the steps
};

constexpr uint64_t kCameraStateSize = 0x3a0;

struct FieldOrbit {
    std::mutex mu;
    FieldUpdate updates[8];   // the last steps, newest at next - 1
    uint32_t next = 0;
    float yaw_per_step = 0.0f, pitch_per_step = 0.0f;   // radians at full curve, from the last step the stick turned the camera
    bool invert_x = false, invert_y = false;
    float seconds = 0.0f, steps = 0.0f;                 // the step in progress
    bool stick_turns = false;                           // it turns from the stick
    bool takes_waiting = false;                         // it turns by the waiting part
    float waiting_x = 0.0f, waiting_y = 0.0f;           // stick curve times game steps, shown and not yet in a step
    nxrt::extras::FrameWarpTurn by_stick, wall_ahead;   // of the step in progress
    nxrt::extras::FrameWarpTurn shown_by_stick;         // turned by the stick so far, for the picture about to be drawn
    uint64_t shown_ns = 0;
    uint64_t blended = 0;                               // the blended camera of the next picture, 0: another camera has the scene
    FieldUpdate blended_from, blended_to;
    float blended_share = 0.0f;
    nxrt::extras::FrameWarpOrbit drawn;                 // the camera of the picture being drawn
    float drawn_eye[3] = {};
    alignas(16) uint8_t drawn_state[kCameraStateSize] = {};   // the game's camera state, with its matrices
    bool is_drawn = false;
    float look_down = 0.0f;                             // how far the picture moves down, as a part of its height
};
static FieldOrbit g_field;

static float distance_between(const float a[3], const float b[3]) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

static float blend(float from, float to, float share) {
    return from + (to - from) * share;
}

static float angle_between(float from, float to) {
    return std::remainder(to - from, 2.0f * std::numbers::pi_v<float>);
}

static float blend_angle(float from, float to, float share) {
    return from + angle_between(from, to) * share;
}

static float within_pitch_limits(const nxrt::extras::FrameWarpOrbit& o, float pitch) {
    const auto [lowest, highest] = std::minmax(o.pitch_min, o.pitch_max);
    return std::clamp(pitch, lowest, highest);
}

// The field camera's controller. Under g_field.mu.
static nxrt::extras::FrameWarpOrbit read_field_orbit(uint64_t fc) {
    const float to_radians = std::numbers::pi_v<float> / 180.0f;
    const float pitch_offset = guest_load<float>(fc + 0x260);
    const bool step_known = g_field.seconds > 0.0f && g_field.seconds < 0.5f && g_field.steps > 0.0f;
    const float steps_per_second = step_known ? g_field.steps / g_field.seconds : 0.0f;
    nxrt::extras::FrameWarpOrbit o;
    o.yaw = guest_load<float>(fc + 0x250);
    o.pitch = guest_load<float>(fc + 0x258);
    o.pitch_min = -guest_load<float>(fc + 0xf0) * to_radians - pitch_offset;
    o.pitch_max = guest_load<float>(fc + 0xec) * to_radians - pitch_offset;
    o.yaw_per_second = g_field.yaw_per_step * steps_per_second;
    o.pitch_per_second = g_field.pitch_per_step * steps_per_second;
    o.invert_x = g_field.invert_x;
    o.invert_y = g_field.invert_y;
    o.turning = g_field.stick_turns;
    return o;
}

// The most a step turns, in the game's own full turns. An eye that moves 2 units is a camera cut for the game, and its blend of two steps far
// apart is no even turn. A quick mouse turn reaches this limit, the stick does not. Under g_field.mu.
static float find_largest_turn(float radians_per_step, float turned_radians) {
    const float full_turn = radians_per_step * g_field.steps;
    if (g_field.next == 0 || full_turn <= 0.0f) return 1.0f;
    const FieldUpdate& last = g_field.updates[(g_field.next - 1) % std::size(g_field.updates)];
    const float distance = distance_between(last.eye, last.orbit.pivot) + 0.1f;
    const float largest = (std::min)(1.6f / distance, 0.35f);
    const float left = std::sqrt((std::max)(0.0f, largest * largest - turned_radians * turned_radians));
    return (std::max)(1.0f, left / full_turn);
}

// The part of the waiting turn a step takes, as the curve of the stick it reads. The rest waits for the next step. turned_radians: what the
// step already turned about the other axis. Under g_field.mu.
static float take_waiting_turn(float& waiting, float stick_curve, float radians_per_step, float turned_radians) {
    const float largest = find_largest_turn(radians_per_step, turned_radians);
    const float taken = g_field.takes_waiting ? std::clamp(waiting / g_field.steps, -largest, largest) : stick_curve;
    waiting = g_field.takes_waiting ? waiting - taken * g_field.steps : 0.0f;
    return taken;
}

static bool stick_turns_field_camera(uint64_t fc) {
    const bool turn_held = guest_load<float>(fc + 0x294) > 0.0f;
    const bool turn_skipped = (guest_load<uint8_t>(fc + 0x2ed) & 1) != 0;
    const bool stick_zooms = (guest_load<uint8_t>(fc + 0x1b8) & 0xc) != 0 && guest_load<uint8_t>(fc + 0x5502) == 0;
    return !turn_held && !turn_skipped && !stick_zooms;
}

// The mouse's motion since the last frame, in full turns of a step, with the signs the camera reads the stick with.
static nxrt::extras::CameraStick take_mouse_turn() {
    if (!does_field_camera_take_mouse()) return {};
    static const bool invert_y = nxrt::config_get_bool("xc3", "mouse_invert_y", false);
    const nxrt::input::MouseDelta moved = nxrt::input::mouse_delta_take();
    const bool has_moved = moved.dx != 0.0 || moved.dy != 0.0;
    if (!has_moved) return {};
    g_mouse_turned_field.store(true, std::memory_order_relaxed);
    const double counts_per_step = 10.0 * (std::max)(1.0f, nxrt::play::live_pad_config().mouse_stick_scale);
    const double down = invert_y ? -moved.dy : moved.dy;
    return {static_cast<float>(-moved.dx / counts_per_step), static_cast<float>(down / counts_per_step)};
}

// The mouse can push far past the highest or lowest view: what waits stops there, or the way back would start late. Under g_field.mu.
static void keep_waiting_turn_within_pitch_limits() {
    const bool has_step = g_field.next != 0 && g_field.pitch_per_step > 0.0f;
    if (!has_step || g_field.waiting_y == 0.0f) return;
    const nxrt::extras::FrameWarpOrbit& o = g_field.updates[(g_field.next - 1) % std::size(g_field.updates)].orbit;
    const float reached = within_pitch_limits(o, o.pitch + g_field.waiting_y * g_field.pitch_per_step);
    g_field.waiting_y = (reached - o.pitch) / g_field.pitch_per_step;
}

// At the start of every frame, right after the input was read and before the picture is drawn.
static void add_field_turn_of_frame() {
    const uint64_t game = guest_load<uint64_t>(g_main_base + 0x1b0ca20);
    if (!game) return;
    constexpr float kStepSeconds = 1.0f / 30.0f;
    const float frame_steps = std::clamp(guest_load<float>(game + 0x2f9c) / kStepSeconds, 0.0f, 1.0f);
    std::lock_guard<std::mutex> lk(g_field.mu);
    const uint64_t now = nxrt::FrameLimiter::now_ns();
    const nxrt::extras::CameraStick stick = nxrt::extras::camera_stick_between(g_field.shown_ns, now);
    g_field.shown_ns = now;
    if (g_field.stick_turns) {
        const nxrt::extras::CameraStick mouse = take_mouse_turn();
        const float turn_x = stick.x * frame_steps + mouse.x, turn_y = stick.y * frame_steps + mouse.y;
        g_field.waiting_x += g_field.invert_x ? -turn_x : turn_x;
        g_field.waiting_y += g_field.invert_y ? -turn_y : turn_y;
        keep_waiting_turn_within_pitch_limits();
    }
    g_field.shown_by_stick.yaw = g_field.by_stick.yaw + g_field.waiting_x * g_field.yaw_per_step;
    g_field.shown_by_stick.pitch = g_field.by_stick.pitch + g_field.waiting_y * g_field.pitch_per_step;
}

static void note_field_update(uint64_t fc, uint64_t sp) {
    std::lock_guard<std::mutex> lk(g_field.mu);
    const uint32_t number = g_field.next++;
    FieldUpdate& u = g_field.updates[number % std::size(g_field.updates)];
    u.number = number;
    u.orbit = read_field_orbit(fc);
    std::memcpy(u.eye, reinterpret_cast<const void*>(sp + 0x50), sizeof u.eye);
    std::memcpy(u.orbit.pivot, reinterpret_cast<const void*>(sp + 0x40), sizeof u.orbit.pivot);
    u.orbit.sampled_ns = nxrt::FrameLimiter::now_ns();
    u.by_stick = g_field.by_stick;
}

// [xc3] camera_lower: the step's camera looks lower from the same place. The orbit keeps the game's own target: the pictures in between turn the
// eye around it.
static void look_lower(const float eye[3], float target[3]) {
    std::lock_guard<std::mutex> lk(g_field.mu);
    const float fov = guest_load<float>(reinterpret_cast<uint64_t>(g_field.drawn_state) + CAMERA_STATE_FOV);
    const float level = std::hypot(target[0] - eye[0], target[2] - eye[2]);
    if (g_field.look_down <= 0.0f || fov <= 0.0f || level < 0.01f) return;
    const float half_height = std::tan(fov * std::numbers::pi_v<float> / 360.0f);
    const float down = std::atan(2.0f * half_height * g_field.look_down);
    constexpr float kSteepest = 1.5f;
    const float angle = (std::max)(std::atan2(target[1] - eye[1], level) - down, -kSteepest);
    target[1] = eye[1] + level * std::tan(angle);
}

// Two steps in a row with these eyes (within 2% of the orbit distance), the newest of equals: only the field camera has them.
static bool find_field_steps(const float from_eye[3], const float to_eye[3], FieldUpdate* from, FieldUpdate* to) {
    const int64_t now = static_cast<int64_t>(nxrt::FrameLimiter::now_ns());
    float best = 0.02f;
    bool found = false;
    for (uint32_t age = 1; age < std::size(g_field.updates); ++age) {
        const FieldUpdate& newer = g_field.updates[(g_field.next - age) % std::size(g_field.updates)];
        const FieldUpdate& older = g_field.updates[(g_field.next - age - 1) % std::size(g_field.updates)];
        const bool is_recent = older.orbit.sampled_ns && now - static_cast<int64_t>(older.orbit.sampled_ns) < 450000000;
        if (!is_recent) break;
        const float orbit_distance = distance_between(newer.eye, newer.orbit.pivot) + 0.1f;
        const float share = (distance_between(newer.eye, to_eye) + distance_between(older.eye, from_eye)) / orbit_distance;
        if (share >= best - 1e-4f) continue;
        best = share;
        found = true;
        *from = older;
        *to = newer;
    }
    return found;
}

// Turns v (a direction, or a place relative to the pivot) by yaw about the world's up axis, then by pitch about the level axis across the
// turned eye.
struct FieldTurn {
    float yaw = 0.0f, pitch = 0.0f;
    float across[3] = {1.0f, 0.0f, 0.0f};

    FieldTurn(float yaw, float pitch, const float eye_from_pivot[3]) : yaw(yaw), pitch(pitch) {
        const float cy = std::cos(yaw), sy = std::sin(yaw);
        const float turned_x = eye_from_pivot[0] * cy + eye_from_pivot[2] * sy, turned_z = eye_from_pivot[2] * cy - eye_from_pivot[0] * sy;
        const float level = std::hypot(turned_x, turned_z);
        if (level <= 1e-4f) return;
        across[0] = -turned_z / level;
        across[2] = turned_x / level;
    }

    void apply(float v[3]) const {
        const float cy = std::cos(yaw), sy = std::sin(yaw);
        const float x = v[0] * cy + v[2] * sy, y = v[1], z = v[2] * cy - v[0] * sy;
        const float cp = std::cos(pitch), sp = std::sin(pitch);
        const float along = (across[0] * x + across[2] * z) * (1.0f - cp);
        v[0] = x * cp - across[2] * y * sp + across[0] * along;
        v[1] = y * cp + (across[2] * x - across[0] * z) * sp;
        v[2] = z * cp + across[0] * y * sp + across[2] * along;
    }
};

static void turn_back_from_wall_ahead(float eye[3], const float pivot[3]) {
    std::lock_guard<std::mutex> lk(g_field.mu);
    float offset[3] = {eye[0] - pivot[0], eye[1] - pivot[1], eye[2] - pivot[2]};
    const FieldTurn back(-g_field.wall_ahead.yaw, -g_field.wall_ahead.pitch, offset);
    back.apply(offset);
    for (int axis = 0; axis < 3; ++axis) eye[axis] = pivot[axis] + offset[axis];
}

static nxrt::GuestFn g_blend_camera = nullptr, g_update_camera_matrices = nullptr;

// main+0x146ca60: x1 = the camera drawn = x0 (older step) blended to x2 (newer step) by v0. It runs before the frame reads its input.
static void blend_camera(::Ctx* c) {
    const uint64_t older = c->x[0], blended = c->x[1], newer = c->x[2];
    const uint64_t cut_flag = guest_load<uint64_t>(g_main_base + 0x1acaca0);
    const bool was_cut = guest_load<uint8_t>(cut_flag) != 0;
    const float asked_share = c->v[0].f[0];
    g_blend_camera(c);
    const bool is_cut = !was_cut && guest_load<uint8_t>(cut_flag) != 0;
    const float share = is_cut ? 0.0f : asked_share;   // at a cut the game draws the older step
    std::lock_guard<std::mutex> lk(g_field.mu);
    const bool is_field = find_field_steps(reinterpret_cast<const float*>(older + 0x10), reinterpret_cast<const float*>(newer + 0x10),
                                           &g_field.blended_from, &g_field.blended_to);
    if (!is_field) return;
    constexpr float kLongestStep = 2.0f;   // the game's own limit for a cut
    const bool target_jumps = distance_between(g_field.blended_from.orbit.pivot, g_field.blended_to.orbit.pivot) > kLongestStep;
    if (target_jumps) return;
    g_field.blended = blended;
    g_field.blended_share = share;
}

// The render thread, before it records a picture.
static void turn_blended_camera(::Ctx* c) {
    std::lock_guard<std::mutex> lk(g_field.mu);
    const uint64_t drawn = g_field.blended;
    g_field.blended = 0;
    g_field.is_drawn = false;
    if (!drawn || !g_field.shown_ns) return;
    const FieldUpdate& from = g_field.blended_from;
    const FieldUpdate& to = g_field.blended_to;
    const float share = g_field.blended_share;
    nxrt::extras::FrameWarpOrbit o = to.orbit;
    for (int axis = 0; axis < 3; ++axis) o.pivot[axis] = blend(from.orbit.pivot[axis], to.orbit.pivot[axis], share);
    o.yaw = blend_angle(from.orbit.yaw, to.orbit.yaw, share);
    o.pitch = blend(from.orbit.pitch, to.orbit.pitch, share);
    const float eye_yaw = o.yaw, eye_pitch = o.pitch;
    o.yaw += angle_between(blend_angle(from.by_stick.yaw, to.by_stick.yaw, share), g_field.shown_by_stick.yaw);
    o.pitch += g_field.shown_by_stick.pitch - blend(from.by_stick.pitch, to.by_stick.pitch, share);
    o.pitch = within_pitch_limits(o, o.pitch);
    o.sampled_ns = g_field.shown_ns;
    o.drawn_ahead = nxrt::extras::framewarp_turn_ahead(o);

    float* eye = reinterpret_cast<float*>(drawn + 0x10);
    float offset[3] = {eye[0] - o.pivot[0], eye[1] - o.pivot[1], eye[2] - o.pivot[2]};
    // the game's blend cuts straight across the circle between the two eyes, which brings the eye nearer in every other picture
    const float distance = blend(distance_between(from.eye, from.orbit.pivot), distance_between(to.eye, to.orbit.pivot), share);
    const float outwards = distance / (std::hypot(offset[0], offset[1], offset[2]) + 1e-6f);
    for (float& axis : offset) axis *= outwards;
    const FieldTurn turn(o.yaw + o.drawn_ahead.yaw - eye_yaw, o.pitch + o.drawn_ahead.pitch - eye_pitch, offset);
    turn.apply(offset);
    for (int axis = 0; axis < 3; ++axis) eye[axis] = o.pivot[axis] + offset[axis];
    for (uint64_t direction = drawn + 0x40; direction < drawn + 0x70; direction += 0x10) turn.apply(reinterpret_cast<float*>(direction));
    std::memcpy(reinterpret_cast<void*>(drawn + 0x70), eye, sizeof offset);
    guest_store<uint32_t>(drawn + 0x140, guest_load<uint32_t>(drawn + 0x140) | 0x11);   // its matrix changed
    c->x[0] = drawn + 0x10;
    g_update_camera_matrices(c);
    std::memcpy(g_field.drawn_eye, eye, sizeof g_field.drawn_eye);
    std::memcpy(g_field.drawn_state, reinterpret_cast<const void*>(drawn), sizeof g_field.drawn_state);
    g_field.drawn = o;
    g_field.is_drawn = true;
}

static std::optional<DrawnSteps> find_drawn_steps() {
    std::lock_guard<std::mutex> lk(g_field.mu);
    if (!g_field.is_drawn) return std::nullopt;
    return DrawnSteps{g_field.blended_from.number, g_field.blended_to.number, g_field.blended_share};
}

static uint32_t count_field_steps() {
    std::lock_guard<std::mutex> lk(g_field.mu);
    return g_field.next;
}

// main+0x1467810, the game's own projection onto its canvas, with the camera of the picture being drawn, then bent as that picture is. None
// behind the camera.
static std::optional<CanvasPoint> project_into_drawn_picture(const ::Ctx* c, const float world[3]) {
    static const nxrt::GuestFn project = nxrt::fn_lookup(g_main_base + 0x1467810);
    if (!project) return std::nullopt;
    const int32_t canvas[2] = {1920, 1080};
    uint64_t camera[0x88 / 8] = {};
    float point[4] = {};
    ::Ctx call = *c;
    std::lock_guard<std::mutex> lk(g_field.mu);
    camera[0x78 / 8] = camera[0x80 / 8] = reinterpret_cast<uint64_t>(g_field.drawn_state);
    call.x[0] = reinterpret_cast<uint64_t>(point);
    call.x[1] = reinterpret_cast<uint64_t>(camera);
    call.x[2] = 1;
    call.x[3] = reinterpret_cast<uint64_t>(world);
    call.x[4] = reinterpret_cast<uint64_t>(canvas);
    project(&call);
    const bool in_front = (call.x[0] & 1) != 0;
    if (!in_front) return std::nullopt;
    const float fov = guest_load<float>(reinterpret_cast<uint64_t>(g_field.drawn_state) + CAMERA_STATE_FOV);
    return bend_canvas_point({point[0], point[1]}, fov);
}

static void arm_frame_warp_camera(uint64_t main_base) {
    nxrt::hook_add_inline(main_base + 0x127a7e4, [](::Ctx* c, uint64_t, void*) {
        const uint64_t cam = c->x[22];
        if (!nxrt::mem::is_mapped(cam, 0x430)) return;
        const float* eye = reinterpret_cast<const float*>(cam + 0x3d4);
        const float* view = reinterpret_cast<const float*>(cam);
        nxrt::extras::FrameWarpOrbit orbit;
        {
            std::lock_guard<std::mutex> lk(g_field.mu);
            const bool same_eye = g_field.is_drawn && distance_between(eye, g_field.drawn_eye) < 0.01f;
            if (!same_eye) return;
            orbit = g_field.drawn;
        }
        // about 4 views a frame share the field camera's eye: the field camera has the screen's aspect and looks at the orbit target
        const float aspect = guest_load<float>(cam + 0x424);
        const bool screen_aspect = g_ns2_camera_aspect <= 0.0f || std::fabs(aspect - g_ns2_camera_aspect) < 0.01f;
        const float to_target[3] = {orbit.pivot[0] - eye[0], orbit.pivot[1] - eye[1], orbit.pivot[2] - eye[2]};
        const float to_target_length = std::sqrt(to_target[0] * to_target[0] + to_target[1] * to_target[1] + to_target[2] * to_target[2]);
        const float axis_length = std::sqrt(view[8] * view[8] + view[9] * view[9] + view[10] * view[10]);
        const float facing = (view[8] * to_target[0] + view[9] * to_target[1] + view[10] * to_target[2]) /
                             (to_target_length * axis_length + 1e-6f);
        const bool looks_at_target = std::fabs(facing) > 0.9f;
        if (!screen_aspect || !looks_at_target) return;
        nxrt::extras::framewarp_note_camera(reinterpret_cast<const float*>(cam), reinterpret_cast<const float*>(cam + 0x40), eye, orbit);
    });
    NXLOG_I("xc3", "Frame Warp: the field camera and its turn rates are handed to the runtime every frame");
}

static void arm_world_ui(uint64_t main_base) {
    nxrt::nvn::set_uw_ui_hooks(uw_note_target, uw_ubo_bind, uw_rect);
    nxrt::hook_add_entry(main_base + UW_WALKER, uw_walker_entry);
    for (const UwPointSite &site : kUwPointSites)
        nxrt::hook_add_inline(main_base + site.offset, uw_note_point, const_cast<UwPointSite *>(&site));
    nxrt::hook_add_inline(main_base + 0x2b1b40, uw_note_projection);
    nxrt::hook_add_entry(main_base + 0x96ef00, uw_project_ring);
    nxrt::hook_add_inline(main_base + 0x77f988, uw_note_fixed_place);
    nxrt::hook_add_inline(main_base + 0x114e994, uw_forget_object);
    nxrt::hook_add_entry(main_base + UW_PLACER, uw_placer_entry);
}

static void arm_field_camera(uint64_t main_base) {
    const bool is_300 = has_code({{main_base + 0x2bc0b0, 0xd503237fu}, {main_base + 0x2bc504, 0x1e2a0c00u}, {main_base + 0x2bc518, 0x7100051fu},
                                  {main_base + 0x2bc5d4, 0x1e200900u}, {main_base + 0x2bc608, 0x1e200940u}, {main_base + 0x2ba460, 0x1e2e1001u},
                                  {main_base + 0x2ba300, 0x1e220808u}, {main_base + 0x2bae60, 0x910143e0u}, {main_base + 0x127a7e4, 0x2d4d0a81u}, {main_base + 0x146ca60, 0xd503237fu},
                                  {main_base + 0x146ca64, 0xd101c3ffu}, {main_base + 0x146fdb0, 0xb9413008u}, {main_base + 0x147b9d0, 0xbd6f9d00u}});
    g_blend_camera = is_300 ? nxrt::fn_lookup(main_base + 0x146ca60) : nullptr;
    g_update_camera_matrices = is_300 ? nxrt::fn_lookup(main_base + 0x146fdb0) : nullptr;
    if (!g_blend_camera || !g_update_camera_matrices) {
        NXLOG_W("xc3", "field camera: this is not the 3.0.0 camera code, it turns 30 times a second and Frame Warp shows the pictures unwarped");
        return;
    }
    nxrt::fn_register(main_base + 0x146ca60, blend_camera);
    nxrt::hook_add_entry(main_base + 0x2bc0b0, [](::Ctx* c, uint64_t, void*) -> int {
        const uint64_t fc = c->x[0], step = c->x[1];
        const float game_x = guest_load<float>(fc + 0x1b0), game_y = guest_load<float>(fc + 0x1b4);
        std::lock_guard<std::mutex> lk(g_field.mu);
        g_field.seconds = guest_load<float>(step + 8);
        g_field.steps = guest_load<float>(step + 0xc);
        const bool turned_before = g_field.stick_turns;
        g_field.stick_turns = stick_turns_field_camera(fc) && g_field.steps > 0.0f;
        g_field.takes_waiting = turned_before && g_field.stick_turns;
        g_field_turn_ns.store(g_field.stick_turns ? nxrt::FrameLimiter::now_ns() : 0, std::memory_order_relaxed);
        // a push released before this step: the game turns only while it reads a pushed stick
        const bool released = g_field.takes_waiting && game_x == 0.0f && game_y == 0.0f;
        const bool turn_waits = std::fabs(g_field.waiting_x) > 1e-4f || std::fabs(g_field.waiting_y) > 1e-4f;
        if (released && turn_waits) guest_store<float>(fc + 0x1b0, 1e-3f);
        return 0;
    });
    // before the eye is built and pulled in front of walls: s1 = yaw, s0 = -(pitch offset + pitch). The wall is looked for where the held
    // stick has the camera when this step is drawn; after the pull (below) the eye goes back to the step's own angle.
    nxrt::hook_add_inline(main_base + 0x2ba300, [](::Ctx* c, uint64_t, void*) {
        const nxrt::extras::CameraStick stick = nxrt::extras::camera_stick_now();
        constexpr float kStepsUntilDrawn = 2.0f;
        std::lock_guard<std::mutex> lk(g_field.mu);
        g_field.wall_ahead = {};
        if (!g_field.stick_turns) g_field.waiting_x = g_field.waiting_y = 0.0f;
        if (g_field.stick_turns) {
            const nxrt::extras::FrameWarpOrbit o = read_field_orbit(c->x[19]);
            const float yaw = (o.invert_x ? -stick.x : stick.x) * g_field.yaw_per_step * kStepsUntilDrawn;
            const float pitch = (o.invert_y ? -stick.y : stick.y) * g_field.pitch_per_step * kStepsUntilDrawn;
            g_field.wall_ahead = {yaw, within_pitch_limits(o, o.pitch + pitch) - o.pitch};
        }
        c->v[1].f[0] += g_field.wall_ahead.yaw;
        c->v[0].f[0] -= g_field.wall_ahead.pitch;
    });
    nxrt::hook_add_inline(main_base + 0x2ba460, [](::Ctx* c, uint64_t, void*) {
        const uint64_t sp = c->x[31];
        turn_back_from_wall_ahead(reinterpret_cast<float*>(sp + 0x50), reinterpret_cast<const float*>(sp + 0x40));
    });
    // the step's camera is final here: near the ground the game moves the eye again after the pull
    const bool is_wide_screen = g_uw_w != 0;
    g_field.look_down = static_cast<float>(std::clamp(nxrt::config_get_double("xc3", "camera_lower", is_wide_screen ? 6.0 : 0.0), 0.0, 20.0)) / 100.0f;
    nxrt::hook_add_inline(main_base + 0x2bae60, [](::Ctx* c, uint64_t, void*) {
        const uint64_t sp = c->x[31];
        note_field_update(c->x[19], sp);
        look_lower(reinterpret_cast<const float*>(sp + 0x50), reinterpret_cast<float*>(sp + 0x40));
    });
    nxrt::hook_add_inline(main_base + 0x2bc504, [](::Ctx* c, uint64_t, void*) {
        std::lock_guard<std::mutex> lk(g_field.mu);
        g_field.invert_x = (c->x[8] & 0xffff) == 1;
    });
    nxrt::hook_add_inline(main_base + 0x2bc518, [](::Ctx* c, uint64_t, void*) {
        std::lock_guard<std::mutex> lk(g_field.mu);
        g_field.invert_y = (c->x[8] & 0xffff) == 1;
    });
    // s0 = the turn per step at full curve, s8 and s10 = the curve of the stick
    nxrt::hook_add_inline(main_base + 0x2bc5d4, [](::Ctx* c, uint64_t, void*) {
        std::lock_guard<std::mutex> lk(g_field.mu);
        g_field.yaw_per_step = c->v[0].f[0];
        c->v[8].f[0] = take_waiting_turn(g_field.waiting_x, c->v[8].f[0], g_field.yaw_per_step, 0.0f);
        g_field.by_stick.yaw = angle_between(0.0f, g_field.by_stick.yaw + c->v[8].f[0] * g_field.steps * g_field.yaw_per_step);
    });
    nxrt::hook_add_inline(main_base + 0x2bc608, [](::Ctx* c, uint64_t, void*) {
        std::lock_guard<std::mutex> lk(g_field.mu);
        g_field.pitch_per_step = c->v[0].f[0];
        const float turned_yaw = c->v[8].f[0] * g_field.steps * g_field.yaw_per_step;
        c->v[10].f[0] = take_waiting_turn(g_field.waiting_y, c->v[10].f[0], g_field.pitch_per_step, turned_yaw);
        const nxrt::extras::FrameWarpOrbit o = read_field_orbit(c->x[19]);
        g_field.by_stick.pitch += within_pitch_limits(o, o.pitch + c->v[10].f[0] * g_field.steps * g_field.pitch_per_step) - o.pitch;
    });
    const bool ui_hooks_armed = g_uw_w != 0;
    if (!ui_hooks_armed) {
        g_uw_edges = false;
        arm_world_ui(main_base);
    }
    NXLOG_I("xc3", "the field camera turns in every picture");
    if (nxrt::extras::framewarp_requested()) arm_frame_warp_camera(main_base);
}

static void arm_ns2_camera_aspect(uint64_t main_base, float aspect) {
    g_ns2_camera_aspect = aspect;
    nxrt::hook_add_entry(main_base + 0x11f8950, [](::Ctx* c, uint64_t, void*) -> int {
        const uint64_t params = c->x[1];
        if (!params || !nxrt::mem::is_mapped(params + 4, 4)) return 0;
        const float aspect = guest_load<float>(params + 4);
        if (!is_console_aspect(aspect)) return 0;
        guest_store<float>(params + 4, g_ns2_camera_aspect);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed))
            NXLOG_I("xc3", "ultrawide: camera aspect %.4f -> %.4f", aspect, g_ns2_camera_aspect);
        return 0;
    });
    nxrt::hook_add_entry(main_base + 0x11fec50, [](::Ctx* c, uint64_t, void*) -> int {
        if (!c->x[1] || !nxrt::mem::is_mapped(c->x[1] + 0x40, 8)) return 0;
        const uint64_t camera = guest_load<uint64_t>(c->x[1] + 0x40);
        if (!camera || !nxrt::mem::is_mapped(camera + 0x424, 4)) return 0;
        if (is_console_aspect(guest_load<float>(camera + 0x424))) guest_store<float>(camera + 0x424, g_ns2_camera_aspect);
        return 0;
    });
}

// main+0xfcd99c, in the update of a render view: s0, s1 = how far it moves the next picture, in parts of a pixel, from the game's DLSS or its own
// table. Only upscalers that gather pictures need that.
static void hold_view_still(::Ctx* c, uint64_t, void*) {
    // Jitter only helps a picture that a temporal upscaler gathers: a frame that no upscaler evaluated (the game's own native path, a
    // loading screen) shows the same shift as a tremble of the whole picture. The last evaluation is the guide: within 100 ms of it.
    nxrt::gfx::Tuning& tuning = nxrt::gfx::tuning();
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const bool is_gathering = now - tuning.last_temporal_eval_ns.load(std::memory_order_relaxed) < 100'000'000;
    if (tuning.upscaler_wants_jitter.load(std::memory_order_relaxed) && is_gathering) return;
    c->v[0].f[0] = 0.0f;
    c->v[1].f[0] = 0.0f;
}

// main+0x2f170 gives all effects (particles, trails, smoke) their camera for one of their passes. w3 = 1: the view's projection without the
// picture's jitter. The game asks for that in every see-through pass, but the upscaler takes the jitter out of everything drawn before it, so
// these effects wobbled by it. Only the pass after the upscaler, called from main+0x302b0, needs the projection without it.
static int give_effects_jitter(::Ctx* c, uint64_t, void*) {
    const bool is_after_upscaler = c->x[30] == g_main_base + 0x302b4;
    if (!is_after_upscaler) c->x[3] = 0;
    return 0;
}

// main+0xfccf98, in the update of render view x19 from its camera: s6 = the vertical field of view in degrees, s4 = the view's aspect. The
// view builds its matrices and culling from them. View 0 is the screen's; the game's own camera keeps its field of view.
static void update_screen_view(::Ctx* c, uint64_t, void*) {
    const uint64_t engine = guest_load<uint64_t>(c->x[19] + 0x8e0);
    const uint32_t view_index = guest_load<uint32_t>(engine + 0x4af8);
    if (view_index != 0) return;
    nxrt::gfx::Tuning& tuning = nxrt::gfx::tuning();
    const bool has_screen_aspect = std::fabs(c->v[4].f[0] - g_ns2_camera_aspect) < 0.01f;
    const float fov = has_screen_aspect ? c->v[6].f[0] : 0.0f;
    tuning.panini_fov.store(fov, std::memory_order_relaxed);
    const nxrt::PaniniView view = nxrt::make_panini_view(tuning.panini_strength.load(std::memory_order_relaxed), fov, g_ns2_camera_aspect);
    if (view.strength > 0.0f) c->v[6].f[0] = nxrt::find_wide_fov(view);
}

// [xc3] panini: the camera sees a wider picture, and the runtime bends it onto the screen after the upscaler (nxrt/panini.h).
static void arm_panini() {
    const float strength = static_cast<float>(std::clamp(nxrt::config_get_double("xc3", "panini", 0.75), 0.0, 1.0));
    if (strength == 0.0f) return;
    const bool needs_flat_picture = nxrt::extras::framewarp_requested() || nxrt::extras::framegen_requested();
    if (needs_flat_picture) {
        NXLOG_I("xc3", "Panini: off, [dlss] frame_gen works with the flat picture only");
        return;
    }
    nxrt::gfx::tuning().panini_strength.store(strength, std::memory_order_relaxed);
    nxrt::gfx::tuning().panini_aspect.store(g_ns2_camera_aspect, std::memory_order_relaxed);
    NXLOG_I("xc3", "Panini: armed, strength %.2f at %.4f", strength, g_ns2_camera_aspect);
}

static void arm_screen_view(uint64_t main_base) {
    const bool is_300 = has_code({{main_base + 0xfccf00, 0xd503237fu}, {main_base + 0xfccf94, 0xbd41f906u}, {main_base + 0xfccf98, 0x529f46a8u},
                                  {main_base + 0xfccfb0, 0x1e3f08c6u}, {main_base + 0xfcd998, 0x2d400520u}, {main_base + 0xfcd99c, 0xf945a109u},
                                  {main_base + 0xfee254, 0xb8366801u}, {main_base + 0x1467844, 0x1e240864u}, {main_base + 0x2f200, 0x720002ffu},
                                  {main_base + 0x2f21c, 0x9a881128u}, {main_base + 0x302b0, 0x97fffbb0u}});
    if (!is_300) {
        NXLOG_W("xc3", "the screen's view: not the 3.0.0 code, no Panini projection, the game's jitter stays on and its effects miss it");
        return;
    }
    if (g_uw_w != 0) arm_panini();
    nxrt::hook_add_inline(main_base + 0xfccf98, update_screen_view);
    nxrt::hook_add_inline(main_base + 0xfcd99c, hold_view_still);
    nxrt::hook_add_entry(main_base + 0x2f170, give_effects_jitter);
}

static void arm_xc3_ns2_ultrawide(uint64_t main_base) {
    if (!ns2_builtin_patches_present(main_base)) {
        NXLOG_I("xc3", "ultrawide: main has no built-in patches (Set up applies them to 3.0.0); UI fit off");
        return;
    }
    unsigned w = 0, h = 0;
    const char* src = "";
    if (!ns2_uw_frame(&w, &h, &src)) {
        NXLOG_I("xc3", "ultrawide: off ([xc3] ultrawide = %s)", nxrt::config_get_str("xc3", "ultrawide", "auto").c_str());
        return;
    }
    const float k = (16.0f / 9.0f) * static_cast<float>(h) / static_cast<float>(w);
    if (k >= 0.99f) {
        NXLOG_I("xc3", "ultrawide: %ux%u (%s) is not wider than 16:9; UI fit off", w, h, src);
        return;
    }
    if (!ns2_patch_resolution_table(main_base, w, h)) return;
    nxrt::gfx::tuning().uw_base_w.store(static_cast<int>(w), std::memory_order_relaxed);
    nxrt::gfx::tuning().uw_base_h.store(static_cast<int>(h), std::memory_order_relaxed);
    g_uw_w = w;
    g_uw_h = h;
    g_uw_k = k;
    g_uw_edges = nxrt::config_get_bool("xc3", "uw_ui_edges", true);
    g_uw_trace = std::getenv("XC3_UW_TRACE") != nullptr ? 1 : 0;
    arm_world_ui(main_base);
    arm_ns2_camera_aspect(main_base, static_cast<float>(w) / static_cast<float>(h));
    NXLOG_I("xc3", "ultrawide: UI fit armed for %ux%u from the %s (k %.4f, 1/k %.4f, HUD to the edges %s)", w, h, src, k, 1.0f / k,
            g_uw_edges ? "on" : "off");
}

// ---- graphics options (ported from jmars125/xc3-recomp PR 151) ---------------------------------------------------------------
// [xc3] keys read at start; each is the game's own look by default, and a hook is registered only when its option changes it. The sites
// are in xc3/sites/sites-main.txt ("Graphics options"); the Switch 1 patches they replace are in PR 151's recomp/patches-upd.txt.

// Max LOD: a map record is {metadata, radius, id}, 12 bytes. An ordinary mesh (both ids >= 0, radius > 0) selects and fades with the outer
// radius of its group's last record, so a shorter terminal radius cannot shrink its range. rec points at the record's id.
static void widen_record_radius(Ctx* c, uint64_t rec, uint32_t remaining, int radius_reg) {
    const uint64_t last = rec + static_cast<uint64_t>(remaining - 1u) * 12u;
    const int32_t ids = guest_load<int32_t>(last) | guest_load<int32_t>(rec);
    const float radius = c->v[radius_reg].f[0];
    if (ids >= 0 && radius > 0.0f) c->v[radius_reg].f[0] = std::fmax(guest_load<float>(last - 4), radius);
}

// Max LOD: multi-mesh groups with a positive projected area take the close-up area; single parts keep their authored threshold.
static void lod_group_area(Ctx* c, uint64_t, void*) {
    const int32_t mesh_count = guest_load<int32_t>(c->x[19] + 8);
    if (mesh_count - 1 > 0 && c->v[2].f[0] > 0.0f) c->v[2].f[0] = 16.0f;
}

// Draw, enemy and grass distance ([xc3] draw_distance, enemy_distance, grass_distance), set once at start.
struct Distances {
    float geometry_inv_sq = 1.0f, geometry = 1.0f, grass = 1.0f, enemy_inv_sq = 1.0f, enemy_inv = 1.0f;
    uint32_t enemy_budget = 70;   // enemies and NPCs at once
};
static Distances g_distances;

// The flags of cmp w, #imm, for a hook before the branch that reads them (the lifted code keeps NZCV in the Ctx).
static void set_compare_flags(Ctx* c, uint32_t lhs, uint32_t rhs) {
    const uint32_t diff = lhs - rhs;
    c->N = diff >> 31;
    c->Z = diff == 0 ? 1u : 0u;
    c->C = lhs >= rhs ? 1u : 0u;
    c->V = ((lhs ^ rhs) & (lhs ^ diff)) >> 31;
}

// main+0x7c640 first collects the ids of the creatures to look at on its stack: 256 places, then the count, with no check for a full list
// either. The 257th would overwrite the count. Here x12 is the place about to be written; it becomes the last one when the list is full.
static void keep_candidate_list_in_bounds(Ctx* c, uint64_t, void*) {
    constexpr uint64_t kPlaces = 256, kCount = 0x438;
    if (c->x[12] < kPlaces) return;
    c->x[12] = kPlaces - 1;
    guest_store<uint64_t>(c->x[31] + kCount, kPlaces - 1);   // the game reads the count again and adds 1
}

// PopBudgetManager registration with all 192 slots taken (x8, the free count, is 0): the farthest idle spawner (no live actors, not
// active, allowed or disabled) gives its slot to the incoming one when it is strictly farther. Active groups keep their handles.
static void pop_register_full(Ctx* c, uint64_t, void*) {
    constexpr uint64_t kSlots = 192, kOrder = 0x3c20, kCount = 0x3ce0, kFreeList = 0x3ce8, kFreeCount = 0x3da8, kPlayer = 0x3dc0;
    if (c->x[8] != 0) return;
    const uint64_t manager = c->x[0], info = c->x[1];
    if (!manager || !info) return;
    const float px = guest_load<float>(manager + kPlayer), py = guest_load<float>(manager + kPlayer + 4), pz = guest_load<float>(manager + kPlayer + 8);
    if (px == 0.0f && py == 0.0f && pz == 0.0f) return;   // the table filled before the player position was set
    const uint8_t type = guest_load<uint8_t>(info + 0x11);
    float incoming = 0.0f;
    if (type != 5) {
        const float dx = guest_load<float>(info) - px, dy = guest_load<float>(info + 4) - py, dz = guest_load<float>(info + 8) - pz;
        const float weight = type < 16 ? guest_load<float>(g_main_base + 0x14ea3dc + type * 4u) : 1.0f;
        incoming = (dx * dx + dy * dy + dz * dz) * weight;
    }
    const uint64_t active = guest_load<uint64_t>(manager + kCount);
    if (active == 0 || active > kSlots) return;
    for (uint64_t k = 0; k < active; ++k) {   // the order is by score, farthest first
        const uint8_t slot = guest_load<uint8_t>(manager + kOrder + k);
        if (slot >= kSlots) continue;
        const uint64_t entry = manager + slot * 0x50ull;
        if (!(guest_load<float>(entry + 0x44) > incoming)) break;
        const bool busy = guest_load<uint8_t>(entry + 0x48) || guest_load<uint8_t>(entry + 0x4c) || guest_load<uint8_t>(entry + 0x4d) ||
                          guest_load<uint64_t>(entry + 0x50) != guest_load<uint64_t>(entry + 0x58);
        if (busy) continue;
        guest_store<uint32_t>(entry + 0x40, 0xffffffu);
        std::memset(reinterpret_cast<void*>(entry + 0x48), 0, 7);   // the previous owner's age and retirement flags, as the guest's recycle path
        uint8_t* order = reinterpret_cast<uint8_t*>(manager + kOrder);
        std::memmove(order + k, order + k + 1, static_cast<size_t>(active - 1 - k));
        guest_store<uint64_t>(manager + kCount, active - 1);
        guest_store<uint8_t>(manager + kFreeList, slot);
        guest_store<uint64_t>(manager + kFreeCount, 1);
        c->x[8] = 1;
        return;
    }
}

// main+0x7c640 lists the creatures in reach on its stack: 128 places, then the count. The console has 70 at most, so the game never checks
// for a full list, and the 129th would overwrite the count. It takes the last place instead.
static void keep_creature_list_in_bounds(Ctx* c, uint64_t, void*) {
    constexpr uint64_t kPlaces = 128, kCount = 0x1440;
    const uint64_t count_address = c->x[31] + kCount;
    const bool is_full = guest_load<uint64_t>(count_address) >= kPlaces;
    if (is_full) guest_store<uint64_t>(count_address, kPlaces - 1);
}

// Swaying plants write their vertices into a 100 MiB buffer on the GPU. Each plant binds the whole rest of it, which fits no piece of the
// pool's copy in video memory (nvn_gpu_pool.cpp), so the GPU would read and write them in the PC's memory. main+0x1102ac0 resets the mark of
// what a frame has used, before the next frame takes anything: after a frame that used little, the plants bind a part that fits.
static int bind_used_plant_memory(Ctx* c, uint64_t, void*) {
    constexpr uint64_t kBoundSize = 0xd08 + 4, kUsedSize = 0xd40;
    constexpr uint32_t kLittleUsed = 8u << 20, kPartSize = 24u << 20, kWholeSize = 100u << 20;
    const uint64_t renderer = guest_load<uint64_t>(c->x[0]);
    const uint32_t used_size = guest_load<uint32_t>(renderer + kUsedSize);
    guest_store<uint32_t>(renderer + kBoundSize, used_size <= kLittleUsed ? kPartSize : kWholeSize);
    return 0;
}

static void arm_plant_memory(uint64_t main_base) {
    const bool is_known = has_code({{main_base + 0x1102ac4, 0xa9be7bfdu}, {main_base + 0x1102ae8, 0xb90d411fu}, {main_base + 0xfc0890, 0xb9400400u}, {main_base + 0x10fb9fc, 0x52a0c801u}});
    if (is_known) nxrt::hook_add_entry(main_base + 0x1102ac0, bind_used_plant_memory);
}

// A grass draw count the game just stored as u16: 65535 when the sum it came from no longer fits, instead of the wrapped value.
static void saturate_u16_count(uint64_t sum, uint64_t address) {
    if (static_cast<uint32_t>(sum) > 0xffffu) guest_store<uint16_t>(address, 0xffffu);
}

static thread_local uint64_t g_oom_size = 0, g_oom_tag = 0;

static void log_guest_oom(uint64_t descriptor, uint64_t size, uint64_t tag_address) {
    static std::atomic<unsigned> count{0};
    const unsigned n = ++count;
    if (n > 16) return;
    char tag[64] = "?";
    if (tag_address && nxrt::mem::is_mapped(tag_address, sizeof tag - 1)) {
        std::memcpy(tag, reinterpret_cast<const void*>(tag_address), sizeof tag - 1);
        tag[sizeof tag - 1] = 0;
    }
    NXLOG_W("xc3", "guest heap out of memory #%u (descriptor 0x%llx, %llu bytes, tag %.48s)", n, static_cast<unsigned long long>(descriptor),
            static_cast<unsigned long long>(size), tag);
}

static void arm_distances(uint64_t main_base) {
    const float draw = static_cast<float>(std::clamp(nxrt::config_get_double("xc3", "draw_distance", 1.0), 0.5, 10.0));
    const float enemy = static_cast<float>(std::clamp(nxrt::config_get_double("xc3", "enemy_distance", 1.0), 0.5, 3.0));
    const float grass = static_cast<float>(std::clamp(nxrt::config_get_double("xc3", "grass_distance", 1.0), 0.5, 10.0));
    xc3::set_grass_density(read_grass_density(), grass);
    g_distances.geometry_inv_sq = 1.0f / (draw * draw);
    g_distances.geometry = draw;
    g_distances.grass = grass;
    g_distances.enemy_inv_sq = 1.0f / (enemy * enemy);
    g_distances.enemy_inv = 1.0f / enemy;
    g_distances.enemy_budget = enemy > 1.0f ? static_cast<uint32_t>(70.0f * enemy + 0.5f) : 70u;

    // always, for the larger tables the static patches made: a full spawner table, a full contact pool, grass counts, guest heap failures
    nxrt::hook_add_inline(main_base + 0xcbb7c4, pop_register_full);
    const auto contact_capacity = [](Ctx* c, uint64_t, void*) {
        if ((c->x[0] & 1) && guest_load<int32_t>(c->x[21] + 0x3544) <= 0) c->x[0] = 0;   // the optional contact is skipped
    };
    nxrt::hook_add_inline(main_base + 0x1aa28, contact_capacity);
    nxrt::hook_add_inline(main_base + 0x1aa4c, contact_capacity);
    nxrt::hook_add_inline(main_base + 0x10259d0, [](Ctx* c, uint64_t, void*) {
        if (static_cast<uint32_t>(c->x[8]) > 0xffffu) c->x[8] = 0xffffu;
    });
    nxrt::hook_add_inline(main_base + 0x1027de4, [](Ctx* c, uint64_t, void*) { saturate_u16_count(c->x[10], c->x[8]); });
    nxrt::hook_add_inline(main_base + 0x1027e00, [](Ctx* c, uint64_t, void*) { saturate_u16_count(c->x[9], c->x[8]); });
    nxrt::hook_add_inline(main_base + 0x10283cc, [](Ctx* c, uint64_t, void*) { saturate_u16_count(c->x[14], c->x[12]); });
    nxrt::hook_add_inline(main_base + 0x10283dc, [](Ctx* c, uint64_t, void*) { saturate_u16_count(c->x[13], c->x[15]); });
    nxrt::hook_add_inline(main_base + 0x1486388, [](Ctx* c, uint64_t, void*) {   // both unlocked failure paths pass here
        g_oom_size = c->x[1];
        g_oom_tag = c->x[3];
    });
    nxrt::hook_add_inline(main_base + 0x14863bc, [](Ctx* c, uint64_t, void*) { log_guest_oom(c->x[24], g_oom_size, g_oom_tag); });
    nxrt::hook_add_inline(main_base + 0x14865f8, [](Ctx* c, uint64_t, void*) { log_guest_oom(c->x[24], c->x[22], c->x[21]); });

    if (draw != 1.0f) {
        const auto v0 = [](Ctx* c, uint64_t, void*) { c->v[0].f[0] *= g_distances.geometry_inv_sq; };
        const auto v1 = [](Ctx* c, uint64_t, void*) { c->v[1].f[0] *= g_distances.geometry_inv_sq; };
        for (const uint64_t site : {0x1041f38ull, 0x10e58f4ull, 0x10e7f44ull, 0x10e813cull, 0x10e6cc8ull}) nxrt::hook_add_inline(main_base + site, v1);
        for (const uint64_t site : {0x1042858ull, 0x10e59dcull, 0x10e5ad8ull, 0x10e5bd4ull}) nxrt::hook_add_inline(main_base + site, v0);
        nxrt::hook_add_inline(main_base + 0x1043740, [](Ctx* c, uint64_t, void*) {   // fadd v0.2s, v1.2s, v0.2s
            c->v[1].f[0] *= g_distances.geometry_inv_sq;
            c->v[0].f[0] *= g_distances.geometry_inv_sq;
        });
        nxrt::hook_add_inline(main_base + 0x1046620, [](Ctx* c, uint64_t, void*) {   // fadd v1.2s, v2.2s, v1.2s
            c->v[2].f[0] *= g_distances.geometry_inv_sq;
            c->v[1].f[0] *= g_distances.geometry_inv_sq;
        });
        nxrt::hook_add_inline(main_base + 0x10c8d4c, [](Ctx* c, uint64_t, void*) { c->v[1].f[0] *= g_distances.geometry; });
    }
    if (grass != 1.0f) {
        const auto v0 = [](Ctx* c, uint64_t, void*) { c->v[0].f[0] *= g_distances.grass; };
        const auto v10 = [](Ctx* c, uint64_t, void*) { c->v[10].f[0] *= g_distances.grass; };
        nxrt::hook_add_inline(main_base + 0x101e9a4, v0);
        nxrt::hook_add_inline(main_base + 0x1025dec, v0);
        nxrt::hook_add_inline(main_base + 0x1025fb4, v10);
        nxrt::hook_add_inline(main_base + 0x1026314, v10);
        nxrt::hook_add_inline(main_base + 0x101eed4, [](Ctx* c, uint64_t, void*) { c->v[8].f[0] *= g_distances.grass; });
        nxrt::hook_add_inline(main_base + 0x1022dd4, [](Ctx* c, uint64_t, void*) {   // fmov s8, w13 on the default path: 50.0
            const float radius = 50.0f * g_distances.grass;
            uint32_t bits;
            std::memcpy(&bits, &radius, sizeof bits);
            c->x[13] = bits;
        });
    }
    if (enemy != 1.0f) {
        nxrt::hook_add_inline(main_base + 0x3c050, [](Ctx* c, uint64_t, void*) { c->v[0].f[0] *= g_distances.enemy_inv; });
        nxrt::hook_add_inline(main_base + 0x56e7ac, [](Ctx* c, uint64_t, void*) { c->v[2].f[0] *= g_distances.enemy_inv_sq; });
        nxrt::hook_add_inline(main_base + 0x56e83c, [](Ctx* c, uint64_t, void*) { c->v[1].f[0] *= g_distances.enemy_inv; });
        nxrt::hook_add_inline(main_base + 0x10305c8, [](Ctx* c, uint64_t, void*) { c->v[2].f[0] *= g_distances.enemy_inv_sq; });
    }
    if (g_distances.enemy_budget != 70u) {
        nxrt::hook_add_inline(main_base + 0x7ca64, keep_creature_list_in_bounds);
        nxrt::hook_add_inline(main_base + 0xcbb604, [](Ctx* c, uint64_t, void*) {
            c->x[8] = (std::max)(g_distances.enemy_budget, static_cast<uint32_t>(c->x[22]));
        });
        nxrt::hook_add_inline(main_base + 0xcbb690, [](Ctx* c, uint64_t, void*) {
            set_compare_flags(c, static_cast<uint32_t>(c->x[16]), g_distances.enemy_budget);
        });
        const auto above_budget_w16 = [](Ctx* c, uint64_t, void*) {
            set_compare_flags(c, static_cast<uint32_t>(c->x[16]), g_distances.enemy_budget + 1);
        };
        for (const uint64_t site : {0xcbb6c4ull, 0xcbb6f0ull, 0xcbb72cull}) nxrt::hook_add_inline(main_base + site, above_budget_w16);
        nxrt::hook_add_inline(main_base + 0xcbb770, [](Ctx* c, uint64_t, void*) {
            set_compare_flags(c, static_cast<uint32_t>(c->x[11]), g_distances.enemy_budget + 1);
        });
        nxrt::hook_add_inline(main_base + 0x7c70c, keep_candidate_list_in_bounds);
    }
    NXLOG_I("xc3", "distances: geometry %.2fx, enemies and NPCs %.2fx (budget %u), grass %.2fx", draw, enemy, g_distances.enemy_budget, grass);
}

// [xc3] sharpening: the game's post pass sharpens the 3D picture by a strength from its render settings (RTmgr+0x148, one float per
// dynamic-resolution level), read into s8 by main+0x10a8a80. At main+0x10a8b08 a strength above 0 turns the ENABLE_SHARPEN variant
// on, and the pass's uniform block gets (1 + 4 * strength, strength); both read s8 (callee-saved) from here on.
static float g_sharpening = 1.0f;

// The menus' frosted panels (main+0x116e960) shrink the whole window picture into a 256x256 target (the object at +0x10, created by
// the call returning to main+0x116ea44) with five filtered taps per texel, blur it into a second 256x256 target and draw that. Five
// taps cover the console's 1920x1080 window; a larger window leaves most of its pixels unread, and text and edges show through the
// frost as blocks. The shrink target is drawn at the window's size against 1920x1080 (2x at 3440x1440): the blur reads it filtered
// at 256x256, so it gets the average of every 2x2.
static void arm_ui_blur_supersample(uint64_t main_base) {
    uint32_t word = 0;
    if (nxrt::mem::is_mapped(main_base + 0x116ea40, 4)) std::memcpy(&word, reinterpret_cast<const void*>(main_base + 0x116ea40), 4);
    if (word != 0x97f8f030u) {
        NXLOG_W("xc3", "ui blur: main+0x116ea40 is not the 3.0.0 blur target creation: left at its size");
        return;
    }
    const std::string am = nxrt::config_get_str("am", "resolution", "");
    const size_t x = am.find_first_of("xX");
    const double w = x == std::string::npos ? 0.0 : std::atof(am.c_str());
    const double h = x == std::string::npos ? 0.0 : std::atof(am.c_str() + x + 1);
    const float factor = w > 0 && h > 0 ? static_cast<float>(std::round(std::sqrt(w * h / (1920.0 * 1080.0)))) : 1.0f;
    if (factor <= 1.0f) return;
    nxrt::gfx::tuning().supersample.store(factor, std::memory_order_relaxed);
    nxrt::gfx::tuning().supersample_pc.store(main_base + 0x116ea44, std::memory_order_relaxed);
    NXLOG_I("xc3", "ui blur: the menus' shrunk window copy is drawn at %.0fx its 256x256 for a %s window", static_cast<double>(factor), am.c_str());
}

static void arm_graphics_options(uint64_t main_base) {
    arm_distances(main_base);
    arm_ui_blur_supersample(main_base);
    std::string armed;
    const auto note = [&](const char* name) { armed += armed.empty() ? name : std::string(", ") + name; };

    if (!nxrt::config_get_bool("xc3", "motion_blur", true)) {
        nxrt::hook_add_entry(main_base + 0x10b4000, [](Ctx*, uint64_t, void*) -> int { return 1; });   // the velocity blur gather pass
        note("motion blur off");
    }
    if (!nxrt::config_get_bool("xc3", "screen_effects", true)) {
        // Event data's "screen_effects" list stays empty (the parser's own result for an absent key); "special_shaders" still parses.
        nxrt::hook_add_entry(main_base + 0xdb4c70, [](Ctx* c, uint64_t, void*) -> int {
            if (c->x[30] != g_main_base + 0xd3bad4) return 0;
            const uint64_t result = c->x[8];
            const uint8_t present = 1;
            const uint64_t empty = 0;
            std::memcpy(reinterpret_cast<void*>(result), &present, sizeof present);
            std::memcpy(reinterpret_cast<void*>(result + 8), &empty, sizeof empty);
            return 1;
        });
        note("event screen effects off");
    }
    if (!nxrt::config_get_bool("xc3", "depth_of_field", true)) {
        nxrt::hook_add_entry(main_base + 0x1094360, [](Ctx*, uint64_t, void*) -> int { return 1; });
        note("depth of field off");
    } else if (nxrt::config_get_bool("xc3", "sharp_depth_of_field", false)) {
        // the circle-of-confusion pass: no 0.5 floor on the radius and no half-texel offset
        nxrt::hook_add_inline(main_base + 0x1097a38, [](Ctx* c, uint64_t, void*) {
            for (float& lane : c->v[10].f) lane = 0.0f;
        });
        note("sharp depth of field");
    }
    g_sharpening = static_cast<float>(std::clamp(nxrt::config_get_double("xc3", "sharpening", 1.0), 0.0, 2.0));
    if (g_sharpening != 1.0f) {
        nxrt::hook_add_inline(main_base + 0x10a8b08, [](Ctx* c, uint64_t, void*) { c->v[8].f[0] *= g_sharpening; });
        note(g_sharpening == 0.0f ? "sharpening off" : "sharpening scaled");
    }
    if (nxrt::config_get_bool("xc3", "max_lod", false)) {
        nxrt::hook_add_inline(main_base + 0x10c9054, lod_group_area);
        nxrt::hook_add_inline(main_base + 0x10c9148, lod_group_area);
        nxrt::hook_add_inline(main_base + 0x10e5cd8, [](Ctx* c, uint64_t, void*) {
            widen_record_radius(c, c->x[24], static_cast<uint32_t>(c->x[27]) - static_cast<uint32_t>(c->x[23]), 9);
        });
        nxrt::hook_add_inline(main_base + 0x1042944, [](Ctx* c, uint64_t, void*) {
            widen_record_radius(c, c->x[25], static_cast<uint32_t>(c->x[28]) - static_cast<uint32_t>(c->x[24]), 9);
        });
        nxrt::hook_add_inline(main_base + 0x10e5adc, [](Ctx* c, uint64_t, void*) {   // terrain prepass: x13 is the record base here
            const uint32_t group = guest_load<uint32_t>(c->x[15] + 0x5c);
            const uint64_t table = guest_load<uint64_t>(c->x[20] + 0x30);
            const int32_t count = (std::max)(guest_load<int32_t>(table + static_cast<uint64_t>(group) * 8 + 4), 1);
            widen_record_radius(c, c->x[13] + 8, static_cast<uint32_t>(count), 1);
        });
        nxrt::hook_add_inline(main_base + 0x10e7f58, [](Ctx* c, uint64_t, void*) {
            widen_record_radius(c, c->x[13], static_cast<uint32_t>(c->x[9]), 2);
        });
        nxrt::hook_add_inline(main_base + 0x10e8150, [](Ctx* c, uint64_t, void*) {
            widen_record_radius(c, c->x[13], static_cast<uint32_t>(c->x[10]), 2);
        });
        nxrt::hook_add_inline(main_base + 0x10e6d30, [](Ctx* c, uint64_t, void*) {
            widen_record_radius(c, c->x[28], static_cast<uint32_t>(c->x[26]), 0);
        });
        nxrt::hook_add_inline(main_base + 0x1043748, [](Ctx* c, uint64_t, void*) {
            widen_record_radius(c, c->x[21], static_cast<uint32_t>(c->x[8]), 1);
        });
        nxrt::hook_add_inline(main_base + 0x1046628, [](Ctx* c, uint64_t, void*) {
            widen_record_radius(c, c->x[20], static_cast<uint32_t>(c->x[8]), 2);
        });
        note("max LOD");
    }
    if (nxrt::config_get_bool("xc3", "better_shadows", false)) {
        // PR 151 leaves these raw bits in s0 / s1 for the ucvtf that follows: half sizes far larger, texel sizes near zero (a tighter filter)
        nxrt::hook_add_inline(main_base + 0x10f359c, [](Ctx* c, uint64_t, void*) {
            c->v[0].u32[0] = 0x43b40000u;
            c->v[1].u32[0] = 0x43340000u;
        });
        nxrt::hook_add_inline(main_base + 0x109f488, [](Ctx* c, uint64_t, void*) { c->v[1].f[0] = 0.125f; });   // cascade bounds: tan(fov / 8)
        note("better shadows");
    }
    // Shadow distance (1..4): the cascades cover that much more (the game rebuilds a cascade whose extent moved), characters cast that much
    // farther, and props cast down to 1/distance of their radius cutoff.
    static float shadow_distance = 1.0f;
    shadow_distance = static_cast<float>(std::clamp(nxrt::config_get_double("xc3", "shadow_distance", 1.0), 1.0, 4.0));
    if (shadow_distance > 1.0f) {
        const auto scale_s2 = [](Ctx* c, uint64_t, void*) { c->v[2].f[0] *= shadow_distance; };
        for (const uint64_t cascade_extent : {0x1083dccull, 0x1083eccull, 0x1083fccull}) nxrt::hook_add_inline(main_base + cascade_extent, scale_s2);
        nxrt::hook_add_inline(main_base + 0x10a0b18, [](Ctx* c, uint64_t, void*) { c->v[0].f[0] *= shadow_distance; });
        const auto scale_cutoff = [](Ctx* c, uint64_t, void*) { c->v[1].f[0] /= shadow_distance; };
        for (const uint64_t cutoff : {0x10359e8ull, 0x10359f4ull, 0x1035ce0ull}) nxrt::hook_add_inline(main_base + cutoff, scale_cutoff);
        note("shadow distance");
    }
    // Shadow resolution (1, 2 or 4): the renderer makes the shadow maps that many times larger (gfx::tuning().shadow_map_scale), and the
    // deferred shadow resolve's texel offsets and sizes follow; above 1 the screen-space shadow buffer is full resolution too.
    static float shadow_resolution = 1.0f;
    const int64_t resolution = nxrt::config_get_int("xc3", "shadow_resolution", 1);
    shadow_resolution = resolution >= 4 ? 4.0f : resolution >= 2 ? 2.0f : 1.0f;
    if (shadow_resolution > 1.0f) {
        nxrt::gfx::tuning().shadow_map_scale.store(static_cast<int>(shadow_resolution), std::memory_order_relaxed);
        nxrt::hook_add_inline(main_base + 0x107e43c, [](Ctx* c, uint64_t, void*) { c->v[0].f[0] *= shadow_resolution; });   // gOfs1
        nxrt::hook_add_inline(main_base + 0x107e4b0, [](Ctx* c, uint64_t, void*) { c->v[1].f[0] *= shadow_resolution; });   // gOfs2
        nxrt::hook_add_inline(main_base + 0x107e724, [](Ctx* c, uint64_t, void*) {   // gShwTexSize: 8 floats at x2
            for (uint64_t i = 0; i < 8; ++i) {
                const uint64_t at = c->x[2] + i * 4;
                const float size = guest_load<float>(at) * shadow_resolution;
                std::memcpy(reinterpret_cast<void*>(at), &size, sizeof size);
            }
        });
        nxrt::hook_add_inline(main_base + 0x107f38c, [](Ctx* c, uint64_t, void*) { c->v[0].f[0] *= shadow_resolution; });   // fallback PCF
        note(resolution >= 4 ? "shadow resolution x4" : "shadow resolution x2");
    }
    if (shadow_resolution > 1.0f || nxrt::config_get_bool("xc3", "full_res_shadow_mask", false)) {
        nxrt::hook_add_entry(main_base + 0x107a130, [](Ctx* c, uint64_t, void*) -> int {
            c->x[0] = 0;   // the full-resolution screen-space shadow receive buffer
            return 1;
        });
        note("full-resolution shadow mask");
    }
    NXLOG_I("xc3", "graphics options: %s", armed.empty() ? "the game's own" : armed.c_str());
}

// ---- native resolution override (3.0.1) -------------------------------------------------------------------------------------
// [xc3] native_res = 0 (off) | 1 (native 100%, DLSS off) | 2 (DLSS/FSR 1:1 Native AA at [xc3] native_w x native_h)
// [xc3] native_w / native_h: target 3D render size for native_res=2 (defaults to [am] resolution, fallback 2560x1440)
// [xc3] res_class  = 0 (auto) | 2 (force mode 5: 2560x1440) | 1 (force mode 1: 3840x2160)
static void arm_native_res(uint64_t main_base) {
    const Xc3RenderIntent ri = resolve_xc3_render_intent();
    static uint64_t g_nat_main_base = 0;
    g_nat_main_base = main_base;
    static int64_t g_nat_mode = 0;
    static int64_t g_rcls = 0;
    g_nat_mode = ri.mode;
    const int64_t mode = g_nat_mode;
    g_rcls = ri.rcls;
    const int64_t rcls = g_rcls;
    static int32_t g_nat_w = 2560;
    static int32_t g_nat_h = 1440;
    g_nat_w = ri.w;
    g_nat_h = ri.h;
    // Always attach lightweight RT rebuild logger (logs first 8 calls or size changes) so logs confirm actual 3D resolution.
    nxrt::hook_add_entry(main_base + 0x844120, [](::Ctx* c, uint64_t, void*) -> int {
        static int last_rw = -1, last_rh = -1, last_bw = -1, last_bh = -1, count = 0;
        const uint64_t rtmgr = c->x[0];
        int32_t d[4] = {};
        bool have_dims = false;
        bool main_view = true;
        uint32_t view_idx = 0;
        bool main_rt = false;
        if (rtmgr && nxrt::mem::is_mapped(rtmgr + 8, 8)) {
            uint64_t ctx = 0;
            std::memcpy(&ctx, reinterpret_cast<const void*>(rtmgr + 8), 8);
            const bool have_view_idx = ctx_view_index(ctx, &view_idx);
            main_view = !have_view_idx || view_idx == 0;
            if (ctx && nxrt::mem::is_mapped(ctx + 0x5e0, 8)) {
                uint64_t view = 0;
                std::memcpy(&view, reinterpret_cast<const void*>(ctx + 0x5e0), 8);
                if (view && nxrt::mem::is_mapped(view + 0x18, 16)) {
                    std::memcpy(d, reinterpret_cast<const void*>(view + 0x18), 16);
                    have_dims = (d[2] > 0 && d[3] > 0);
                    main_rt = have_dims && main_view;
                    // Clamp dynamic-resolution drops BEFORE updating viewport info or logging rt_rebuild (#55),
                    // so locked 1280x720 runs never report or publish transient 1216x684 / 960x540 rungs.
                    static uint32_t g_pin_w = 0, g_pin_h = 0;
                    static bool g_pin_init = false;
                    if (!g_pin_init) {
                        g_pin_init = true;
                        if (const char* s = std::getenv("XC3_RENDER_SIZE_PIN")) {
                            unsigned a = 0, b = 0;
                            if (std::sscanf(s, "%ux%u", &a, &b) == 2 && a && b) { g_pin_w = a; g_pin_h = b; }
                        }
                        if (!g_pin_w && xc3_lock_render_size()) { g_pin_w = 1280; g_pin_h = 720; }
                    }
                    if (main_rt && g_nat_mode == 0 && g_pin_w && d[0] > 0 && d[1] > 0 && d[0] <= 1920 && d[1] <= 1080 &&
                        (d[0] < static_cast<int32_t>(g_pin_w) || d[1] < static_cast<int32_t>(g_pin_h))) {
                        const uint32_t pinned[2] = {g_pin_w, g_pin_h};
                        std::memcpy(reinterpret_cast<void*>(view + 0x18), pinned, 8);
                        d[0] = static_cast<int32_t>(g_pin_w);
                        d[1] = static_cast<int32_t>(g_pin_h);
                    }
                    if (main_rt && d[0] > 0 && d[1] > 0) {
                        nxrt::nvn::set_game_viewport_info(static_cast<uint32_t>(d[0]), static_cast<uint32_t>(d[1]),
                                                          static_cast<uint32_t>(d[2]), static_cast<uint32_t>(d[3]),
                                                          g_rcls > 0, g_nat_mode == 1);
                    }
                    if (d[0] != last_rw || d[1] != last_rh || d[2] != last_bw || d[3] != last_bh || count < 3) {
                        last_rw = d[0]; last_rh = d[1]; last_bw = d[2]; last_bh = d[3];
                        ++count;
                        char note[40] = {};
                        if (!main_view) std::snprintf(note, sizeof(note), " (secondary view=%u, ignored)", view_idx);
                        NXLOG_I("xc3", "native_res: rt_rebuild #%d render=%dx%d base=%dx%d w1=%llu%s", count, d[0], d[1], d[2], d[3],
                                static_cast<unsigned long long>(c->x[1]), note);
                    }
                }
            }
        }
        if (main_rt && g_nat_mode == 2 && rtmgr && nxrt::mem::is_mapped(rtmgr + 0x928, 4)) {
            const float denom = (have_dims && d[2] > 0) ? static_cast<float>(d[2]) : 3840.0f;
            const float s = (std::min)(1.0f, static_cast<float>(g_nat_w) / denom);
            std::memcpy(reinterpret_cast<void*>(rtmgr + 0x928), &s, 4);
            // Switch dlss_rt+28 to XC3's direct-to-swapchain DLSS/FSR mode (0) with output = base (d[2] x d[3]),
            // so both 1:1 true native (4K/1440p/1080p) AND locked temporal upscaling (e.g. 1440p -> 4K) feed
            // FSR/TAAU cleanly into the full output swapchain without the spatial-blit black-screen bug.
            if (have_dims && d[2] > 0 && d[3] > 0 && nxrt::mem::is_mapped(rtmgr + 2316, 28)) {
                const uint32_t zero32 = 0;
                std::memcpy(reinterpret_cast<void*>(rtmgr + 2316), &zero32, 4);
                uint64_t dlss_rt = 0;
                std::memcpy(&dlss_rt, reinterpret_cast<const void*>(rtmgr + 2336), 8);
                if (dlss_rt && nxrt::mem::is_mapped(dlss_rt, 88)) {
                    const uint8_t one8 = 1;
                    const uint32_t bw = static_cast<uint32_t>(d[2]);
                    const uint32_t bh = static_cast<uint32_t>(d[3]);
                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 28), &zero32, 4);
                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 48), &bw, 4);
                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 52), &bh, 4);
                    std::memcpy(reinterpret_cast<void*>(dlss_rt + 64), &one8, 1);
                }
            }
        }
        return 0;
    });
    if (rcls > 0) {
        // XC3 3.0.1 docked mode table (c_00a6.cpp:5208-5223): 0x8d9ce0 returning 0 selects mode 1 (3840x2160),
        // returning 1 selects mode 4 (3072x1728), and returning 2 selects mode 5 (2560x1440).
        // For res_class=1 we return 0 (mode 1: 3840x2160); for res_class=3 (Native 1080p with full docked quality)
        // we select mode 5 (return 2) and patch its rodata dimensions at main+0xc346cc from 2560x1440 to 1920x1080.
        int64_t effective_rcls = rcls;
        if (rcls == 1) {
            effective_rcls = 0;
        } else if (rcls == 3 || rcls == 4) {
            effective_rcls = 2;
            const uint32_t target_w = (rcls == 4) ? static_cast<uint32_t>(ri.uw_base_w) : 1920u;
            const uint32_t target_h = (rcls == 4) ? static_cast<uint32_t>(ri.uw_base_h) : 1080u;
            const uint64_t dim_addr = main_base + 0xc346ccULL;
            if (nxrt::mem::is_mapped(dim_addr, 8)) {
                uint32_t cur[2] = {};
                std::memcpy(cur, reinterpret_cast<const void*>(dim_addr), 8);
                if (cur[0] == 2560 && cur[1] == 1440) {
                    nxrt::mem::protect(dim_addr, 8, nxrt::mem::Prot::RW);
                    const uint32_t target_dims[2] = {target_w, target_h};
                    std::memcpy(reinterpret_cast<void*>(dim_addr), target_dims, 8);
                    NXLOG_I("xc3", "native_res: %spatched docked mode 5 base dimensions 2560x1440 -> %ux%u",
                            (rcls == 4) ? "ultrawide " : "", target_w, target_h);
                }
            }
        }
        nxrt::hook_add_entry(main_base + 0x8d9ce0, [](::Ctx* c, uint64_t, void* u) -> int {
            c->x[0] = static_cast<uint64_t>(reinterpret_cast<intptr_t>(u));
            return 1;
        }, reinterpret_cast<void*>(static_cast<intptr_t>(effective_rcls)));
        NXLOG_I("xc3", "native_res: display res_class forced to %lld (effective %lld)",
                static_cast<long long>(rcls), static_cast<long long>(effective_rcls));
    }
    // Per-frame hook on getHaltonJitter (0x83f660, x0 = dlss_rt). Installed for every native_res mode: the jitter
    // the game adds is the same whether or not we are driving the render size, and #94 measured it on the
    // default native_res = 0 path, where nothing used to be hooked at all.
    // 1) mode 2 only: when target == base (e.g. true native 4K), keep dlss_rt+28 = 0 (direct-to-swapchain
    //    output) even if f_710084d250 re-sets mode 1/3 on a scene or display transition.
    // 2) always: zero the Halton(2,3) sub-pixel projection jitter when the upscaler that is actually running is
    //    spatial, and leave it alone for TAAU / FSR / DLSS, which need it.
    nxrt::hook_add_entry(main_base + 0x83f660, [](::Ctx* c, uint64_t, void*) -> int {
        if (g_nat_mode == 2) {
            const uint64_t dlss_rt = c->x[0];
            if (dlss_rt && nxrt::mem::is_mapped(dlss_rt, 88)) {
                uint64_t ctx = 0;
                std::memcpy(&ctx, reinterpret_cast<const void*>(dlss_rt), 8);
                if (ctx_is_main_view(ctx) && ctx && nxrt::mem::is_mapped(ctx + 0x5e0, 8)) {
                    uint64_t view = 0;
                    std::memcpy(&view, reinterpret_cast<const void*>(ctx + 0x5e0), 8);
                    if (view && nxrt::mem::is_mapped(view + 40, 8)) {
                        int32_t bw = 0, bh = 0;
                        std::memcpy(&bw, reinterpret_cast<const void*>(view + 40), 4);
                        std::memcpy(&bh, reinterpret_cast<const void*>(view + 44), 4);
                        if (bw > 0 && bh > 0 && g_nat_w >= bw && g_nat_h >= bh) {
                            uint32_t cur_mode = 0;
                            std::memcpy(&cur_mode, reinterpret_cast<const void*>(dlss_rt + 28), 4);
                            if (cur_mode != 0) {
                                const uint32_t zero32 = 0;
                                const uint8_t one8 = 1;
                                const uint32_t ubw = static_cast<uint32_t>(bw);
                                const uint32_t ubh = static_cast<uint32_t>(bh);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 28), &zero32, 4);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 48), &ubw, 4);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 52), &ubh, 4);
                                std::memcpy(reinterpret_cast<void*>(dlss_rt + 64), &one8, 1);
                                uint64_t rtmgr = 0;
                                std::memcpy(&rtmgr, reinterpret_cast<const void*>(dlss_rt + 8), 8);
                                if (rtmgr && nxrt::mem::is_mapped(rtmgr + 2316, 4)) {
                                    std::memcpy(reinterpret_cast<void*>(rtmgr + 2316), &zero32, 4);
                                }
                            }
                        }
                    }
                }
            }
        }
        if (upscaler_is_spatial()) {
            const uint64_t out = c->x[8];
            if (out && nxrt::mem::is_mapped(out, 8)) {
                const uint64_t zero = 0;
                std::memcpy(reinterpret_cast<void*>(out), &zero, 8);
            }
            return 1;
        }
        return 0;
    });
    if (mode <= 0) return;
    if (mode == 1) {
        nxrt::hook_add_entry(main_base + 0x84d230, [](::Ctx* c, uint64_t, void*) -> int {
            if (!rtmgr_is_main_view(c->x[0])) return 0;
            c->x[0] = 0;
            return 1;
        });
        nxrt::hook_add_entry(main_base + 0x85f090, [](::Ctx* c, uint64_t, void*) -> int {
            if (!obj_is_main_view(g_nat_main_base, c->x[0])) return 0;
            c->x[2] = 0;
            return 0;
        });
        nxrt::hook_add_entry(main_base + 0x85f3c0, [](::Ctx* c, uint64_t, void*) -> int {
            if (!obj_is_main_view(g_nat_main_base, c->x[0])) return 0;
            const uint64_t obj = c->x[0];
            if (obj && nxrt::mem::is_mapped(obj + 0x58c, 8)) {
                const float one = 1.0f;
                std::memcpy(reinterpret_cast<void*>(obj + 0x58c), &one, 4);
                std::memcpy(reinterpret_cast<void*>(obj + 0x590), &one, 4);
            }
            return 1;
        });
    } else if (mode == 2) {
        // When native_w x native_h == base (3840x2160), f_71008442e0 sets [fb+440]=0 (render==base),
        // causing f_710084d230 to return 0 and the tonemapper to write into t10 instead of the DLSS
        // input RT (t54), leaving DLSS reading a black t54. Keep f_710084d230 returning 1 so the
        // tonemapper always feeds DLSS cleanly, including at true native 4K (3840x2160).
        nxrt::hook_add_entry(main_base + 0x84d230, [](::Ctx* c, uint64_t, void*) -> int {
            if (!rtmgr_is_main_view(c->x[0])) return 0;
            c->x[0] = 1;
            return 1;
        });
        // Keep DLSS/FSR slot active and let 0x85f090 execute normally (including 0x85ee70 state sync and
        // half-res scale copies at +0x5a0/+0x5a8), feeding it our locked target scale via dynres (+0x24/+0x28).
        nxrt::hook_add_entry(main_base + 0x85f090, [](::Ctx* c, uint64_t, void*) -> int {
            const uint64_t obj = c->x[0];
            const uint64_t dynres = c->x[1];
            const int32_t bw = static_cast<int32_t>(c->x[3]);
            const int32_t bh = static_cast<int32_t>(c->x[4]);
            if (!obj || bw <= 0 || bh <= 0 || !obj_is_main_view(g_nat_main_base, obj) || !nxrt::mem::is_mapped(obj + 0x57c, 0x40)) return 0;
            const int32_t tw = (std::min)(bw, g_nat_w) & ~1;
            const int32_t th = (std::min)(bh, g_nat_h) & ~1;
            const float sx = static_cast<float>(tw) / static_cast<float>(bw);
            const float sy = static_cast<float>(th) / static_cast<float>(bh);
            const uint8_t one_b = 1;
            const float one_f = 1.0f;
            std::memcpy(reinterpret_cast<void*>(obj + 0x57e), &one_b, 1);
            std::memcpy(reinterpret_cast<void*>(obj + 0x584), &sx, 4);
            std::memcpy(reinterpret_cast<void*>(obj + 0x588), &sy, 4);
            std::memcpy(reinterpret_cast<void*>(obj + 0x598), &one_f, 4);
            std::memcpy(reinterpret_cast<void*>(obj + 0x59c), &one_f, 4);
            c->x[2] = 1;
            if (dynres && nxrt::mem::is_mapped(dynres, 0x44)) {
                const uint32_t zero_w = 0;
                const uint32_t preset3 = 3;
                std::memcpy(reinterpret_cast<void*>(dynres + 0x00), &one_b, 1);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x24), &sx, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x28), &sy, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x38), &zero_w, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x3c), &zero_w, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x40), &preset3, 4);
            }
            return 0;
        });
        // Lock dynres::update (0x7b8b30) so heavy scenes (e.g. Gormott) never step [dynres+0x38] (0..4)
        // or toggle U_POST ENABLE_SHARPEN/ENABLE_SAMPLE_BLOOM shader permutations mid-frame.
        nxrt::hook_add_entry(main_base + 0x7b8b30, [](::Ctx* c, uint64_t, void*) -> int {
            const uint64_t dynres = c->x[0];
            if (dynres && nxrt::mem::is_mapped(dynres, 0x44)) {
                const uint8_t one_b = 1;
                const uint32_t zero_w = 0;
                const uint32_t preset3 = 3;
                std::memcpy(reinterpret_cast<void*>(dynres + 0x00), &one_b, 1);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x38), &zero_w, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x3c), &zero_w, 4);
                std::memcpy(reinterpret_cast<void*>(dynres + 0x40), &preset3, 4);
            }
            return 1;
        });
        // Ensure nvn_dlss::getPresetInputSize (0x8eab90) returns native_w x native_h even on Frame 1
        // (when 0x844ad0 queries mode_idx=7 -> 1920x1080), so secondary RTs [x27+0x190..0x1b0] match
        // the 2560x1440 primary RTs and preserve NVN memory-pool VkImage aliasing.
        nxrt::hook_add_entry(main_base + 0x8eab90, [](::Ctx* c, uint64_t, void*) -> int {
            const uint64_t out = c->x[1];
            const int32_t bw = static_cast<int32_t>(c->x[3]);
            const int32_t bh = static_cast<int32_t>(c->x[4]);
            if (out && bw > 0 && bh > 0 && ctx_is_main_view(xc3_render_ctx(g_nat_main_base)) && nxrt::mem::is_mapped(out, 8)) {
                const int32_t tw = (std::min)(bw, g_nat_w) & ~1;
                const int32_t th = (std::min)(bh, g_nat_h) & ~1;
                std::memcpy(reinterpret_cast<void*>(out), &tw, 4);
                std::memcpy(reinterpret_cast<void*>(out + 4), &th, 4);
                return 1;
            }
            return 0;
        });
        nxrt::hook_add_entry(main_base + 0x85f3c0, [](::Ctx* c, uint64_t, void*) -> int {
            const uint64_t obj = c->x[0], pw = c->x[1], ph = c->x[2];
            if (!obj_is_main_view(g_nat_main_base, obj)) return 0;
            if (pw && ph && nxrt::mem::is_mapped(pw, 4) && nxrt::mem::is_mapped(ph, 4)) {
                int32_t bw = 0, bh = 0;
                std::memcpy(&bw, reinterpret_cast<const void*>(pw), 4);
                std::memcpy(&bh, reinterpret_cast<const void*>(ph), 4);
                if (bw <= 0 || bh <= 0) return 0;
                const int32_t tw = (std::min)(bw, g_nat_w) & ~1;
                const int32_t th = (std::min)(bh, g_nat_h) & ~1;
                std::memcpy(reinterpret_cast<void*>(pw), &tw, 4);
                std::memcpy(reinterpret_cast<void*>(ph), &th, 4);
                if (obj && nxrt::mem::is_mapped(obj + 0x58c, 8)) {
                    const float sx = static_cast<float>(tw) / static_cast<float>(bw);
                    const float sy = static_cast<float>(th) / static_cast<float>(bh);
                    std::memcpy(reinterpret_cast<void*>(obj + 0x58c), &sx, 4);
                    std::memcpy(reinterpret_cast<void*>(obj + 0x590), &sy, 4);
                }
            }
            return 1;
        });
        nxrt::hook_add_inline(main_base + 0x7cfc2c, [](::Ctx* c, uint64_t, void*) {
            // s0 was 0.5f; override to native_w / base_w (e.g. 2560/3840 = 0.6667f, or 1.0f at 1:1 native).
            if (!ctx_is_main_view(c->x[19])) return;
            float denom = 3840.0f;
            if (c->x[19] && nxrt::mem::is_mapped(c->x[19] + 1504, 8)) {
                uint64_t view = 0;
                std::memcpy(&view, reinterpret_cast<const void*>(c->x[19] + 1504), 8);
                if (view && nxrt::mem::is_mapped(view + 40, 8)) {
                    int32_t bdims[2] = {};
                    std::memcpy(bdims, reinterpret_cast<const void*>(view + 40), 8);
                    if (bdims[0] > 0) denom = static_cast<float>(bdims[0]);
                }
            }
            c->v[0].f[0] = (std::min)(1.0f, static_cast<float>(g_nat_w) / denom);
        });
    }
    if (ri.from_quality) {
        NXLOG_I("xc3", "native_res: armed mode %lld from [upscale] render_quality=%s (target %dx%d, res_class %lld)",
                static_cast<long long>(mode), ri.quality_key, g_nat_w, g_nat_h, static_cast<long long>(rcls));
    } else {
        NXLOG_I("xc3", "native_res: armed mode %lld (target %dx%d)", static_cast<long long>(mode), g_nat_w, g_nat_h);
    }
    if (ri.ultrawide) {
        static float g_uw_aspect = 16.0f / 9.0f;
        g_uw_aspect = static_cast<float>(ri.uw_base_w) / static_cast<float>(ri.uw_base_h);
        nxrt::hook_add_entry(main_base + 0xbbb0c0, [](::Ctx* c, uint64_t, void*) -> int {
            static std::atomic<bool> logged{false};
            const uint64_t cam = c->x[0];
            if (cam) {
                for (const uint64_t off : {0x80ULL, 0x78ULL}) {
                    if (!nxrt::mem::is_mapped(cam + off, 8)) continue;
                    uint64_t info = 0;
                    std::memcpy(&info, reinterpret_cast<const void*>(cam + off), 8);
                    if (!info || !nxrt::mem::is_mapped(info + 0x200, 4)) continue;
                    float asp = 0.0f;
                    std::memcpy(&asp, reinterpret_cast<const void*>(info + 0x200), 4);
                    if (asp >= 1.70f && asp <= 1.85f) {
                        std::memcpy(reinterpret_cast<void*>(info + 0x200), &g_uw_aspect, 4);
                        if (!logged.exchange(true, std::memory_order_relaxed)) {
                            NXLOG_I("xc3", "ultrawide: patched ScnObjCam aspect %.4f -> %.4f", asp, g_uw_aspect);
                        }
                    }
                }
            }
            return 0;
        });
    }
}

// ---- QTE ring render-frame interpolation (retail 3.0.1) ---------------------------------------------------------------------
// Menu/QTE logic (main+0x1492a0 -> 0x3992f0 -> 0x3d1840) runs on the 30 Hz fixed timestep even at 60/90/120 fps, so the
// shrinking QTE ring (POL_ring_v2, shared by Blade Special and Salvaging QTEs) only rebuilds its dynamic polygon vertices at
// 30 Hz (every 2 frames at 60 fps, alternating 2/3 frames at 90 fps). Rather than altering the 30 Hz logic or grading clock,
// this performs exact 1-tick PLL-smoothed visual interpolation of POL_ring_v2's vertices on every render-frame VB submit
// (main+0x920630), reusing the game's own triple-buffered GPU VB rotation.
static void arm_qte_ring_smooth(uint64_t main_base) {
    if (!nxrt::config_get_bool("gfx", "qte_ring_smooth", true)) {
        NXLOG_I("xc3", "qte ring smooth: off ([gfx] qte_ring_smooth = 0)");
        return;
    }
    struct RingTrack {
        uint64_t ring_obj = 0;
        uint64_t gpu_mesh = 0;
        float curr_r = 0.0f;
        float base_r = 0.0f;
        float vel = 0.0f;
        float half_w = 0.0f;
        float r_anchor = 0.0f;
        double t_anchor = 0.0;
        double t_logic = 0.0;
        float last_rendered_r = 0.0f;
        uint32_t vert_count = 0;
        bool active = false;
        uint8_t base_verts[32768];
    };
    struct State {
        uint64_t main_base = 0;
        std::mutex mu;
        RingTrack tracks[8];
        std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();
        double now_sec() const {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - epoch).count();
        }
    };
    auto* st = new State();
    st->main_base = main_base;

    // 1) POL_ring_v2::setRadius (main+0x781ee0): track shrinking QTE rings on the 30 Hz logic thread.
    nxrt::hook_add_entry(main_base + 0x781ee0, [](::Ctx* c, uint64_t, void* user) -> int {
        auto* s = static_cast<State*>(user);
        const uint64_t lr = c->x[30];
        const uint64_t mb = s->main_base;
        if (lr != mb + 0x434e10 && lr != mb + 0x4355c4 && lr != mb + 0x4356c8) return 0;
        const uint64_t ring_obj = c->x[0];
        if (!ring_obj) return 0;
        const float new_r = c->v[0].f[0];
        const double t = s->now_sec();

        std::lock_guard<std::mutex> lk(s->mu);
        RingTrack* slot = nullptr;
        for (RingTrack& tr : s->tracks) {
            if (tr.ring_obj == ring_obj) { slot = &tr; break; }
        }
        if (!slot) {
            for (RingTrack& tr : s->tracks) {
                if (tr.ring_obj == 0) { slot = &tr; slot->ring_obj = ring_obj; break; }
            }
        }
        if (!slot) return 0;

        const float dr = new_r - slot->curr_r;
        const double dt_real = t - slot->t_logic;
        if (slot->curr_r > 0.0f && dr < -0.0005f && dr > -0.25f && dt_real > 0.005 && dt_real < 0.12) {
            const float inst_vel = dr * 30.0f;
            const float prev_r = slot->curr_r;
            if (!slot->active) {
                // Exact 1-tick interpolation: start smoothly from prev_r (1.0) without an initial 30 Hz jump.
                slot->vel = inst_vel;
                slot->r_anchor = prev_r;
                slot->t_anchor = t;
                slot->last_rendered_r = prev_r;
                slot->active = true;
            } else {
                const float expected_r = slot->r_anchor + slot->vel * static_cast<float>(t - slot->t_anchor);
                const float err = prev_r - expected_r;
                slot->r_anchor = expected_r + err * 0.15f;
                slot->t_anchor = t;
                slot->vel = (std::fabs(inst_vel - slot->vel) > 0.15f) ? inst_vel : (slot->vel * 0.8f + inst_vel * 0.2f);
            }
            slot->curr_r = new_r;
        } else {
            slot->curr_r = new_r;
            slot->vel = 0.0f;
            slot->r_anchor = new_r;
            slot->t_anchor = t;
            slot->last_rendered_r = new_r;
            slot->active = false;
        }
        slot->t_logic = t;
        return 0;
    }, st);

    // 2) After f_90e520 in POL_ring_v2 upload (main+0x77af20): snapshot 30 Hz base vertices and bind gpu_mesh.
    nxrt::hook_add_inline(main_base + 0x77af20, [](::Ctx* c, uint64_t, void* user) {
        auto* s = static_cast<State*>(user);
        const uint64_t widget = c->x[19];
        if (!widget || !nxrt::mem::is_mapped(widget + 0xc8, 8) || !nxrt::mem::is_mapped(widget + 0x108, 8)) return;
        uint64_t gpu_mesh = 0, ring_obj = 0;
        std::memcpy(&gpu_mesh, reinterpret_cast<const void*>(widget + 0xc8), 8);
        std::memcpy(&ring_obj, reinterpret_cast<const void*>(widget + 0x108), 8);
        if (!gpu_mesh || !ring_obj || !nxrt::mem::is_mapped(ring_obj + 0x50, 16)) return;

        std::lock_guard<std::mutex> lk(s->mu);
        RingTrack* slot = nullptr;
        for (RingTrack& tr : s->tracks) {
            if (tr.ring_obj == ring_obj) { slot = &tr; break; }
        }
        if (!slot) return;

        slot->gpu_mesh = gpu_mesh;
        uint32_t segs = 0;
        float thick_base = 0.0f, thickness = 0.0f, actual_r = 0.0f;
        std::memcpy(&segs, reinterpret_cast<const void*>(ring_obj + 0x50), 4);
        std::memcpy(&thick_base, reinterpret_cast<const void*>(ring_obj + 0x54), 4);
        std::memcpy(&thickness, reinterpret_cast<const void*>(ring_obj + 0x58), 4);
        std::memcpy(&actual_r, reinterpret_cast<const void*>(ring_obj + 0x5c), 4);

        const uint32_t vcnt = segs * 2u;
        const uint64_t wslot_addr = s->main_base + 0xe8f908;
        if (!nxrt::mem::is_mapped(wslot_addr, 4)) return;
        int32_t write_slot = -1;
        std::memcpy(&write_slot, reinterpret_cast<const void*>(wslot_addr), 4);
        if (write_slot < 0 || write_slot > 2) return;

        const uint64_t src_slot_addr = gpu_mesh + 0x530 + static_cast<uint64_t>(write_slot) * 8;
        if (!nxrt::mem::is_mapped(src_slot_addr, 8)) return;
        uint64_t src_ptr = 0;
        std::memcpy(&src_ptr, reinterpret_cast<const void*>(src_slot_addr), 8);
        const uint64_t bytes = static_cast<uint64_t>(vcnt) * 20u;
        if (vcnt == 0 || bytes > sizeof(slot->base_verts) || !src_ptr || !nxrt::mem::is_mapped(src_ptr, bytes)) {
            slot->vert_count = 0;
            return;
        }

        std::memcpy(slot->base_verts, reinterpret_cast<const void*>(src_ptr), bytes);
        slot->vert_count = vcnt;
        slot->base_r = actual_r;
        slot->half_w = thick_base * 0.5f * thickness;
    }, st);

    // 3) UI polygon VB submit (main+0x920630): write smoothly interpolated vertices on every render frame.
    nxrt::hook_add_entry(main_base + 0x920630, [](::Ctx* c, uint64_t, void* user) -> int {
        auto* s = static_cast<State*>(user);
        const uint64_t gpu_mesh = c->x[0];
        if (!gpu_mesh) return 0;

        const uint64_t rslot_ptr_addr = s->main_base + 0xe71740;
        if (!nxrt::mem::is_mapped(rslot_ptr_addr, 8)) return 0;
        uint64_t rslot_ptr = 0;
        std::memcpy(&rslot_ptr, reinterpret_cast<const void*>(rslot_ptr_addr), 8);
        if (!rslot_ptr || !nxrt::mem::is_mapped(rslot_ptr, 4)) return 0;
        int32_t render_slot = -1;
        std::memcpy(&render_slot, reinterpret_cast<const void*>(rslot_ptr), 4);
        if (render_slot < 0 || render_slot > 2) return 0;

        const double t = s->now_sec();
        uint32_t vcnt = 0;
        float r0 = 0.0f, r1 = 0.0f, hw = 0.0f;
        uint8_t local_verts[32768];
        bool should_write = false;

        {
            std::lock_guard<std::mutex> lk(s->mu);
            RingTrack* slot = nullptr;
            for (RingTrack& tr : s->tracks) {
                if (tr.gpu_mesh == gpu_mesh) { slot = &tr; break; }
            }
            if (!slot || !slot->active || slot->vert_count == 0) return 0;

            if (t - slot->t_logic > 0.060) {
                slot->active = false;
                return 0;
            }

            const double dt_anchor = t - slot->t_anchor;
            const double clamped_dt = dt_anchor < 0.0 ? 0.0 : (dt_anchor > 0.055 ? 0.055 : dt_anchor);
            float pred = slot->r_anchor + slot->vel * static_cast<float>(clamped_dt);

            const float min_safe = slot->half_w + 0.02f;
            const float floor_r = slot->curr_r > min_safe ? slot->curr_r : min_safe;
            if (pred < floor_r) pred = floor_r;
            if (pred > slot->last_rendered_r) pred = slot->last_rendered_r;

            r0 = slot->base_r;
            r1 = pred;
            hw = slot->half_w;
            if (r0 - hw <= 0.002f || r0 + hw <= 0.002f) return 0;

            vcnt = slot->vert_count;
            std::memcpy(local_verts, slot->base_verts, static_cast<size_t>(vcnt) * 20u);
            slot->last_rendered_r = r1;
            should_write = true;
        }

        if (!should_write) return 0;

        const uint64_t dst_slot_addr = gpu_mesh + 0x530 + static_cast<uint64_t>(render_slot) * 8;
        if (!nxrt::mem::is_mapped(dst_slot_addr, 8) || !nxrt::mem::is_mapped(gpu_mesh + 0x430, 4)) return 0;
        uint64_t dst_ptr = 0;
        std::memcpy(&dst_ptr, reinterpret_cast<const void*>(dst_slot_addr), 8);
        const uint64_t bytes = static_cast<uint64_t>(vcnt) * 20u;
        if (!dst_ptr || !nxrt::mem::is_mapped(dst_ptr, bytes)) return 0;

        const float scale_out = (r1 + hw) / (r0 + hw);
        const float scale_in = (r1 - hw) / (r0 - hw);
        for (uint32_t i = 0; i < vcnt; ++i) {
            const float sc = (i & 1u) ? scale_in : scale_out;
            uint8_t* v = local_verts + static_cast<size_t>(i) * 20u;
            float xy[2];
            std::memcpy(xy, v, 8);
            xy[0] = 0.5f + (xy[0] - 0.5f) * sc;
            xy[1] = 0.5f + (xy[1] - 0.5f) * sc;
            std::memcpy(v, xy, 8);
        }
        std::memcpy(reinterpret_cast<void*>(dst_ptr), local_verts, bytes);

        uint32_t flags = 0;
        std::memcpy(&flags, reinterpret_cast<const void*>(gpu_mesh + 0x430), 4);
        flags |= (4u << render_slot);
        std::memcpy(reinterpret_cast<void*>(gpu_mesh + 0x430), &flags, 4);
        return 0;
    }, st);

    NXLOG_I("xc3", "qte_ring: 1-tick render-frame interpolation armed (POL_ring_v2)");
}

// ---- delta scan (diagnostic, HANDOVER 57) -----------------------------------------------------------------------------------
// [xc3] delta_scan_at = N (seconds, 0 = off): N seconds after boot, scan the main module's data and bss for floats that look like a frame
// delta (1/60 or 1/30) and log them. Run once at 60 fps and once at 30: an address that holds 0.0167 in one and 0.0333 in the other is a
// per-frame delta the game updates itself - the candidate for the animation clock that still runs at 30 Hz steps at 60 fps.
static void arm_delta_scan(uint64_t main_base) {
    const int64_t at = nxrt::config_get_int("xc3", "delta_scan_at", 0);
    if (at <= 0) return;
    std::thread([main_base, at] {
        std::this_thread::sleep_for(std::chrono::seconds(at));
        const uint64_t data_beg = main_base + 0x1171000, data_end = data_beg + 0x578e8;
        const uint64_t bss_beg = data_end, bss_end = bss_beg + 0x29af8750ull;
        int hits = 0;
        const uint64_t kStep = 0x10000;   // bss pages are committed on use: check every 64 KiB before reading it
        for (uint64_t base = data_beg; base < bss_end && hits < 120; base += kStep) {
            const uint64_t len = (std::min)(kStep, bss_end - base);
            if (!nxrt::mem::is_mapped(base, len)) continue;
            const uint8_t* q = reinterpret_cast<const uint8_t*>(base);
            for (uint64_t i = 0; i + 4 <= len; i += 4) {
                float f;
                std::memcpy(&f, q + i, 4);
                if (!(f > 0.0149f && f < 0.0182f) && !(f > 0.0320f && f < 0.0352f)) continue;
                NXLOG_I("xc3", "delta scan: %s 0x%llx = %.6f", base + i < data_end ? "data" : "bss",
                        static_cast<unsigned long long>(base + i), static_cast<double>(f));
                if (++hits >= 120) break;
            }
        }
        NXLOG_I("xc3", "delta scan done: %d hits", hits);
    }).detach();
}

// ---- period getter probe (diagnostic, HANDOVER 57) ---------------------------------------------------------------------------
// [xc3] period_probe = 1: log who calls the vsync period virtual (main+0x73a8f4) and how often. The callers are the frame-time getter
// (the step) and, through it, everything that consumes the frame delta; the return address names the lifted function to read.
static void arm_period_probe(uint64_t main_base) {
    if (!nxrt::config_get_bool("xc3", "period_probe", false)) return;
    static std::atomic<uint64_t> n{0};
    static std::atomic<uint64_t> seen[64];
    static std::atomic<int> nseen{0};
    nxrt::hook_add_entry(main_base + 0x73a8f4, [](Ctx *c, uint64_t, void *) -> int {
        const uint64_t k = n.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t lr = c->x[30];
        bool known = false;
        for (int i = 0; i < nseen.load(std::memory_order_relaxed); ++i) if (seen[i].load(std::memory_order_relaxed) == lr) { known = true; break; }
        if (!known) {
            const int i = nseen.fetch_add(1, std::memory_order_relaxed);
            if (i < 64) {
                seen[i].store(lr, std::memory_order_relaxed);
                NXLOG_I("xc3", "period getter: new caller lr=0x%llx (call #%llu)", static_cast<unsigned long long>(lr), static_cast<unsigned long long>(k));
            }
        }
        return 0;   // let the lifted function run: this only observes
    });
    std::thread([] {
        uint64_t last = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            const uint64_t c = n.load();
            NXLOG_I("xc3", "period getter: %.1f calls/s, %d distinct callers", static_cast<double>(c - last) / 2.0, nseen.load());
            last = c;
        }
    }).detach();
}

// ---- the frame rate above 60 fps (3.0.0; research and addresses: docs/XC3-MAIN-SITES.md, "The Frame Rate above 60 fps") ----------------------

static bool is_event_playing(uint64_t now_ns) {
    constexpr uint64_t kFourWorldStepsNs = 133333333;
    const uint64_t event_step_ns = g_frame_clock.event_step_ns.load(std::memory_order_relaxed);
    const bool steps_event = event_step_ns != 0 && now_ns - event_step_ns < kFourWorldStepsNs;
    if (steps_event) return true;
    const uint64_t play_report = guest_load<uint64_t>(g_main_base + 0x1b286d8);
    return play_report != 0 && guest_load<uint32_t>(play_report + 0x1e0) != 0;
}

// A game that Set up translated before the clock's sites were listed never calls them: it would run too fast above 60 fps.
static bool has_game_called_sites(uint64_t now_ns) {
    constexpr uint64_t kBootNs = 30000000000;
    static const uint64_t first_ns = now_ns;
    static bool is_reported = false;
    const bool calls_sites = g_frame_clock.calls_sites.load(std::memory_order_relaxed);
    const bool is_overdue = !calls_sites && now_ns - first_ns > kBootNs;
    if (is_overdue && !is_reported) {
        is_reported = true;
        NXLOG_W("xc3", "frame rate: 60 fps, because this game was set up before higher rates were supported. Run Set up again.");
    }
    return calls_sites;
}

static double read_rate_to_hold(uint64_t now_ns) {
    static const double cutscene_fps = nxrt::config_get_double("xc3", "cutscene_fps", kConsoleFps);
    static double wanted_fps = read_wanted_fps();
    static uint64_t display_read_ns = now_ns;
    constexpr uint64_t kDisplayReadNs = 500000000;
    if (now_ns - display_read_ns >= kDisplayReadNs) {
        display_read_ns = now_ns;
        wanted_fps = read_wanted_fps();
    }
    if (wanted_fps <= kConsoleFps) return wanted_fps;
    const bool can_pass = has_game_called_sites(now_ns);
    if (!can_pass) return kConsoleFps;
    if (cutscene_fps <= 0.0 || cutscene_fps >= wanted_fps) return wanted_fps;
    const bool is_cutscene = nxrt::media::is_movie_playing() || is_event_playing(now_ns);
    return is_cutscene ? cutscene_fps : wanted_fps;
}

static void hold_frame_rate(uint64_t now_ns) {
    const double fps = read_rate_to_hold(now_ns);
    if (fps == g_frame_clock.held_fps) return;
    g_frame_clock.held_fps = fps;
    g_frame_clock.passes_console_rate = fps > kConsoleFps;
    hold_present_rate(fps);
    if (fps >= kUnlimitedFps) {
        NXLOG_I("xc3", "frame rate: unlimited");
        return;
    }
    NXLOG_I("xc3", "frame rate: %.2f fps", fps);
}

// The mean length of the frames of the last world step.
static float read_mean_frame_seconds(float seconds) {
    constexpr float kWorldStepSeconds = 1.0f / 30.0f;
    static std::array<float, 256> lengths{};
    static size_t newest = 0;
    newest = (newest + 1) % lengths.size();
    lengths[newest] = seconds;
    float total = 0.0f;
    size_t frames = 0;
    while (frames < lengths.size() && total < kWorldStepSeconds) {
        const float length = lengths[(newest + lengths.size() - frames) % lengths.size()];
        if (length <= 0.0f) break;
        total += length;
        ++frames;
    }
    return frames == 0 ? seconds : total / static_cast<float>(frames);
}

// 60 ticks a second at any rate above 60 fps, and never two for one frame.
static bool take_console_tick(float seconds) {
    constexpr float kTickSeconds = 1.0f / 60.0f;
    static float since_tick = 0.0f;
    since_tick += seconds;
    if (since_tick < kTickSeconds) return false;
    since_tick = (std::min)(since_tick - kTickSeconds, kTickSeconds);
    return true;
}

// The length the game takes for a frame: the time it stays on the screen. Frames start up to some milliseconds early or late, and an even
// motion shakes if the game takes that for their length. The screen clock gives no length for a VRR screen, which follows the frames, and none
// without the driver's reports.
static float read_frame_length_on_screen(float measured, uint64_t start_ns) {
    constexpr float kLoadingPause = 0.1f;
    const nxrt::extras::LowLatency* latency = nxrt::extras::lowlat();
    const uint64_t frame = latency ? latency->sim_id() : 0;
    const std::optional<double> on_screen_ns = frame ? nxrt::screen_clock().take_length_ns(frame, start_ns) : std::nullopt;
    const bool has_length_on_screen = on_screen_ns && g_frame_clock.passes_console_rate && measured < kLoadingPause;
    return has_length_on_screen ? static_cast<float>(*on_screen_ns * 1e-9) : measured;
}

static void advance_frame_clock() {
    static uint64_t frame_start_ns = 0;
    const uint64_t now_ns = nxrt::FrameLimiter::now_ns();
    const bool is_first = frame_start_ns == 0;
    const float measured = is_first ? 1.0f / 60.0f : static_cast<float>(static_cast<double>(now_ns - frame_start_ns) * 1e-9);
    frame_start_ns = now_ns;
    hold_frame_rate(now_ns);
    const float seconds = read_frame_length_on_screen(measured, now_ns);
    g_frame_clock.seconds = seconds;
    g_frame_clock.mean_seconds = read_mean_frame_seconds(seconds);
    const bool is_tick = take_console_tick(seconds);
    g_frame_clock.is_console_tick = is_tick || !g_frame_clock.passes_console_rate;
    // @invariant the runtime's limiter waits before the game starts its own measurement: without this the world runs too slow.
    // At 60 fps the game's own limiter holds the rate inside that measurement, so its value is right.
    const bool is_console_rate = g_frame_clock.held_fps == kConsoleFps;
    if (is_console_rate) return;
    const uint64_t game = guest_load<uint64_t>(g_main_base + 0x1b0ca20);
    if (game) guest_store<float>(game + 0x2f9c, seconds);
}

static bool is_shorter_than_console_frame(float seconds) { return g_frame_clock.passes_console_rate && seconds < 1.0f / 60.0f; }

static void step_objects_by_frame_length(::Ctx* c, uint64_t, void*) {
    const bool takes_fixed_step = (c->x[8] & 4) != 0;
    if (takes_fixed_step) g_frame_clock.event_step_ns.store(nxrt::FrameLimiter::now_ns(), std::memory_order_relaxed);
    if (!is_shorter_than_console_frame(g_frame_clock.seconds)) return;
    c->v[0].f[0] = g_frame_clock.seconds;
    c->v[1].f[0] = g_frame_clock.seconds;
    guest_store<float>(c->x[19] + 0x214, g_frame_clock.seconds);
}

static void step_ui_by_frame_length(::Ctx* c, uint64_t, void*) {
    g_frame_clock.calls_sites.store(true, std::memory_order_relaxed);
    if (!is_shorter_than_console_frame(g_frame_clock.seconds)) return;
    c->v[0].f[0] = 1.0f / g_frame_clock.seconds;
    c->v[1].f[0] = g_frame_clock.seconds;
}

static void step_measured_ui_by_frame_length(::Ctx* c, uint64_t, void*) {
    if (!is_shorter_than_console_frame(g_frame_clock.seconds)) return;
    const float ui_speed = guest_load<float>(c->x[19] + 0xb0);
    c->v[0].f[0] = g_frame_clock.seconds * ui_speed;
    c->v[1].f[0] = g_frame_clock.seconds;
}

static void give_effects_mean_frame_length(::Ctx* c, uint64_t, void*) {
    if (is_shorter_than_console_frame(g_frame_clock.mean_seconds)) c->v[0].f[0] = g_frame_clock.mean_seconds;
}

static void step_fixed_effects_by_frame_length(::Ctx* c, uint64_t, void*) {
    if (is_shorter_than_console_frame(g_frame_clock.mean_seconds)) c->v[0].f[0] = g_frame_clock.mean_seconds * 30.0f;
}

static float read_frames_per_world_step() {
    return 1.0f / (30.0f * g_frame_clock.mean_seconds);
}

static void scale_ui_motion_by_frame_rate(::Ctx* c, uint64_t, void*) {
    if (is_shorter_than_console_frame(g_frame_clock.mean_seconds)) c->v[0].f[0] = read_frames_per_world_step();
}

static void scale_moving_ui_by_frame_rate(::Ctx* c, uint64_t, void*) {
    const bool is_console_scale = c->v[0].f[0] == 2.0f;
    const bool is_scaled = is_console_scale && is_shorter_than_console_frame(g_frame_clock.mean_seconds);
    if (is_scaled) c->v[0].f[0] = read_frames_per_world_step();
}

static void fade_by_frame_length(::Ctx* c, uint64_t, void*) {
    if (is_shorter_than_console_frame(g_frame_clock.mean_seconds)) c->v[0].f[0] *= g_frame_clock.mean_seconds * 60.0f;
}

// Many UI animations (menu parts, the ability wheel, damage numbers) are baked: a list of places and colors, 30 a second. main+0x1157e60
// (x0 = the object, x1 = the list) looks up the entry of the whole step in time. Here it does so for this step and the next, and what is
// drawn is their blend.
struct BakedUiTrack {
    uint32_t flags;
    float step;
    uint32_t unused;
    uint16_t first_step, last_step;
};
static_assert(sizeof(BakedUiTrack) == 0x10);

struct BakedUiLook {
    float place[16];   // a matrix, its movement in the last row
    float color[8];    // a factor, then what is added
    bool is_hidden;
};

struct BakedUiPart {
    float place[16], own_place[16];   // own: without the parent's
    float color[8], own_color[8];
    uint16_t entry;
    uint8_t flags;
    uint8_t unused[13];

    bool is_hidden() const { return (flags & 1) != 0; }

    BakedUiLook read_own_look() const {
        BakedUiLook look;
        std::copy(std::begin(own_place), std::end(own_place), look.place);
        std::copy(std::begin(own_color), std::end(own_color), look.color);
        look.is_hidden = is_hidden();
        return look;
    }

    // as main+0x11583e4 does
    void show(const BakedUiLook& own, const BakedUiPart* parent) {
        if (!parent) {
            std::copy(std::begin(own.place), std::end(own.place), place);
            std::copy(std::begin(own.color), std::end(own.color), color);
            return;
        }
        for (size_t i = 0; i < 16; ++i) {
            const float* row = own.place + (i & ~size_t{3});
            const float* column = parent->place + (i & 3);
            place[i] = row[0] * column[0] + row[1] * column[4] + row[2] * column[8] + row[3] * column[12];
        }
        for (size_t i = 0; i < 4; ++i) color[i] = own.color[i] * parent->color[i];
        for (size_t i = 4; i < 8; ++i) color[i] = own.color[i] + parent->color[i];
    }
};
static_assert(sizeof(BakedUiPart) == 0xd0);

struct BakedUiEntry {
    uint8_t flags;
    uint8_t property;
    uint16_t track;
    int16_t parent;   // a part before this one, -1: the object's own parent
    uint16_t animation;

    bool is_copy_of_parent() const { return (flags & 2) != 0; }
};
static_assert(sizeof(BakedUiEntry) == 8);

static nxrt::GuestFn g_look_up_baked_ui = nullptr;

static float find_next_baked_step(float step, float last_step) {
    const float next = std::floor(step) + 1.0f;
    return next <= last_step ? next : step;
}

static BakedUiLook blend_baked_looks(BakedUiLook look, const BakedUiLook& next, float share) {
    const float moved = std::hypot(next.place[12] - look.place[12], next.place[13] - look.place[13]);
    const bool is_cut = next.is_hidden || moved > UW_CANVAS_CENTRE;
    if (is_cut) return look;
    for (size_t i = 0; i < std::size(look.place); ++i) look.place[i] = blend(look.place[i], next.place[i], share);
    for (size_t i = 0; i < std::size(look.color); ++i) look.color[i] = blend(look.color[i], next.color[i], share);
    return look;
}

static int blend_baked_ui(::Ctx* c, uint64_t, void*) {
    static thread_local bool is_looking_up = false;
    if (is_looking_up) return 0;
    const uint64_t object = c->x[0], list = c->x[1], parent = c->x[2];
    const int32_t count = guest_load<int32_t>(list);
    if (count <= 0) return 0;
    const std::span entries(reinterpret_cast<const BakedUiEntry*>(guest_load<uint64_t>(list + 8)), static_cast<size_t>(count));
    const std::span parts(reinterpret_cast<BakedUiPart*>(guest_load<uint64_t>(guest_load<uint64_t>(object + 0x5a8) + 0x30)), static_cast<size_t>(count));
    const std::span tracks(reinterpret_cast<BakedUiTrack*>(guest_load<uint64_t>(object + 0x5c0)),
                           guest_load<uint32_t>(guest_load<uint64_t>(object + 0x118) + 0x28));
    const auto find_track = [&](size_t part) { return entries[part].track < tracks.size() ? &tracks[entries[part].track] : nullptr; };
    const auto look_up = [&] {
        for (BakedUiPart& part : parts) part.flags |= 8;   // else it keeps the look of an unchanged entry
        c->x[0] = object;
        c->x[1] = list;
        c->x[2] = parent;
        is_looking_up = true;
        g_look_up_baked_ui(c);
        is_looking_up = false;
    };

    static thread_local std::vector<float> steps;
    static thread_local std::vector<BakedUiLook> next_looks;
    static thread_local std::unordered_set<uint64_t> blended;   // these hold a blend, which the game must not take for its own entry
    steps.clear();
    for (size_t i = 0; i < parts.size(); ++i) {
        const BakedUiTrack* track = find_track(i);
        steps.push_back(track ? track->step : 0.0f);
    }
    const bool is_between_steps = std::any_of(steps.begin(), steps.end(), [](float step) { return step != std::floor(step); });
    if (!is_between_steps) {
        const bool holds_blend = blended.erase(object) != 0;
        if (holds_blend) look_up();
        return holds_blend ? 1 : 0;
    }

    for (size_t i = 0; i < parts.size(); ++i) {
        if (BakedUiTrack* track = find_track(i)) track->step = find_next_baked_step(steps[i], track->last_step);
    }
    look_up();
    next_looks.clear();
    for (const BakedUiPart& part : parts) next_looks.push_back(part.read_own_look());
    for (size_t i = 0; i < parts.size(); ++i) {
        if (BakedUiTrack* track = find_track(i)) track->step = steps[i];
    }
    look_up();
    blended.insert(object);
    // each part's own motion is blended by its own time, then placed in its parent, which is blended already
    for (size_t i = 0; i < parts.size(); ++i) {
        BakedUiPart& part = parts[i];
        const int16_t number = entries[i].parent;
        const BakedUiPart* above = number < 0 ? reinterpret_cast<const BakedUiPart*>(parent) : &parts[number];
        if (part.is_hidden()) continue;
        if (above && entries[i].is_copy_of_parent()) {
            std::copy(std::begin(above->place), std::end(above->place), part.place);
            std::copy(std::begin(above->color), std::end(above->color), part.color);
            continue;
        }
        const float share = steps[i] - std::floor(steps[i]);
        part.show(blend_baked_looks(part.read_own_look(), next_looks[i], share), above);
    }
    return 1;
}

static void count_up_on_console_tick(::Ctx* c, uint64_t, void*) {
    if (!g_frame_clock.is_console_tick) c->x[8] = static_cast<uint32_t>(c->x[8] - 1);
}

static void count_down_on_console_tick(::Ctx* c, uint64_t, void*) {
    if (!g_frame_clock.is_console_tick) c->x[9] = static_cast<uint32_t>(c->x[9] + 1);
}

// Counts the objects down that wait for their deletion, and deletes those that are due
static int delete_waiting_objects_on_console_tick(::Ctx*, uint64_t, void*) { return g_frame_clock.is_console_tick ? 0 : 1; }

struct ClockSite { uint64_t offset; uint32_t word; nxrt::InlineHookFn handler; };

static void arm_frame_clock(uint64_t main_base) {
    static constexpr ClockSite kSites[] = {
        {0x10d08, 0xbd021a60u, step_objects_by_frame_length},
        {0x1149634, 0x2d110660u, step_ui_by_frame_length},
        {0x11496a8, 0x2d128261u, step_measured_ui_by_frame_length},
        {0x4d1aa4, 0x1e217800u, give_effects_mean_frame_length},
        {0x4d1ac0, 0x1e200900u, step_fixed_effects_by_frame_length},
        {0x4d1b40, 0x1e200901u, step_fixed_effects_by_frame_length},
        {0x4d1b84, 0x1e200901u, step_fixed_effects_by_frame_length},
        {0x104aba4, 0x11000509u, count_up_on_console_tick},
        {0x104ac3c, 0x11000508u, count_up_on_console_tick},
        {0x104de74, 0x11000508u, count_up_on_console_tick},
        {0x10684, 0x11000508u, count_up_on_console_tick},
        {0x10874, 0x11000508u, count_up_on_console_tick},
        {0xfebdc8, 0x51000529u, count_down_on_console_tick},
        {0x1157c30, 0xf942d6a8u, scale_moving_ui_by_frame_rate},
        {0x11513f8, 0x1e200908u, scale_ui_motion_by_frame_rate},
        {0x1151420, 0x1e200920u, scale_ui_motion_by_frame_rate},
        {0xffa9dc, 0x1e212800u, fade_by_frame_length},
        {0xffaa38, 0x1e212000u, fade_by_frame_length},
        {0xffaa98, 0x1e212800u, fade_by_frame_length},
        {0xffaaf4, 0x1e212000u, fade_by_frame_length},
    };
    const bool has_sites = std::all_of(std::begin(kSites), std::end(kSites), [main_base](const ClockSite& site) {
        return has_code({{main_base + site.offset, site.word}});
    });
    const bool has_event_state = has_code({{main_base + 0x387714, 0xb000bd13u}, {main_base + 0x387738, 0xb941e109u}, {main_base + 0x387780, 0xf900f11fu}});
    const bool has_limiter = g_read_elapsed != nullptr;
    const bool has_boundary = nxrt::config_get_bool("xc3", "frame_boundary", true);
    const bool has_deletion_list = has_code({{main_base + 0x63380, 0xd503237fu}, {main_base + 0x63384, 0xa9bc7bfdu}, {main_base + 0x63388, 0xf9000bf7u}});
    const bool has_baked_ui = has_code({{main_base + 0x1157e60, 0xb9400028u}, {main_base + 0x1157e64, 0x7100051fu}, {main_base + 0x1158058, 0x1e38000du}});
    const bool is_300 = has_sites && has_event_state && has_deletion_list && has_baked_ui;
    g_look_up_baked_ui = is_300 ? nxrt::fn_lookup(main_base + 0x1157e60) : nullptr;
    const bool can_arm = is_300 && has_limiter && has_boundary && g_look_up_baked_ui;
    if (!can_arm) {
        NXLOG_I("xc3", "frame clock: not armed, the frame rate stays at 60 or below");
        return;
    }
    for (const ClockSite& site : kSites) nxrt::hook_add_inline(main_base + site.offset, site.handler);
    nxrt::hook_add_entry(main_base + 0x63380, delete_waiting_objects_on_console_tick);
    nxrt::hook_add_entry(main_base + 0x1157e60, blend_baked_ui);
    g_frame_clock.can_pass_console_rate = true;
    NXLOG_I("xc3", "frame clock: armed, [xc3] fps may pass 60 (%.2f fps wanted)", read_wanted_fps());
}

// The logic writes a model's shading values (a weapon that appears out of fire, glows, tints) once a step, 30 a second. They wait in one of
// three slots, marked, and each picture copies the marked ones of the slot that is due into the fourth, which the model is drawn with. The
// game blends one table, the material colors, with the slot of the step after it (main+0x103f360). Here the other tables get the same blend.
struct ShadingFields {
    uint32_t first_mark, marks;   // one mark, a bit, for each field
    uint32_t offset, stride;
    uint32_t floats;
};

struct ShadingTable {
    uint32_t pointer;   // in the model's data
    uint32_t slot_size;
    uint32_t marks_offset;
    uint64_t all_marks;   // the bits above were never set up
    std::span<const ShadingFields> fields;   // those with floats: the rest are switches and counts
};

static constexpr ShadingFields kObjectShading[] = {{0, 1, 0x00, 0, 3}, {1, 5, 0x0c, 4, 1}};
static constexpr ShadingFields kMaterialShading[] = {
    {0, 1, 0x00, 0, 1},  {2, 8, 0x08, 4, 1},  {10, 1, 0x30, 0, 3}, {11, 2, 0x40, 4, 1},  {13, 1, 0x48, 0, 3},
    {14, 1, 0x54, 0, 1}, {15, 2, 0x58, 12, 3}, {17, 1, 0x70, 0, 1}, {19, 8, 0x78, 4, 1},  {27, 1, 0x98, 0, 3},
    {28, 10, 0xa4, 4, 1}, {38, 3, 0xcc, 12, 3}, {41, 4, 0xf0, 4, 1},
};
static constexpr ShadingFields kShadingAt1f8[] = {{0, 17, 0x00, 4, 1}, {17, 1, 0x44, 0, 4}, {18, 1, 0x54, 0, 1}, {20, 2, 0x60, 16, 3}};
static constexpr ShadingFields kShadingAt200[] = {{0, 16, 0x00, 4, 1}, {16, 3, 0x40, 16, 4}};
static constexpr ShadingFields kShadingAt208[] = {{0, 2, 0x00, 16, 3}, {2, 4, 0x20, 4, 1}, {8, 1, 0x38, 0, 3}, {9, 2, 0x44, 4, 1}};
static constexpr ShadingFields kShadingAt218[] = {{0, 3, 0x00, 16, 3}, {3, 2, 0x30, 16, 4}, {5, 12, 0x50, 4, 1}};
static constexpr uint32_t kMaterialShadingPointer = 0x1f0;
static constexpr ShadingTable kShadingTables[] = {
    {0x1e8, 0x24, 0x20, 0x3f, kObjectShading},
    {kMaterialShadingPointer, 0x110, 0x100, 0x1fffffffffff, kMaterialShading},
    {0x1f8, 0x90, 0x80, 0x3fffff, kShadingAt1f8},
    {0x200, 0x78, 0x70, 0x7ffff, kShadingAt200},
    {0x208, 0x60, 0x50, 0x7ff, kShadingAt208},
    {0x218, 0xa0, 0x90, 0x7fffff, kShadingAt218},
};

struct DueShading {
    const ShadingTable* table;
    uint64_t due, next, drawn;   // slots
    uint64_t marks;

    size_t get_marks_size() const { return std::min<size_t>(table->slot_size - table->marks_offset, sizeof(uint64_t)); }

    uint64_t read_marks(uint64_t slot) const {
        uint64_t read = 0;
        std::memcpy(&read, reinterpret_cast<const void*>(slot + table->marks_offset), get_marks_size());
        return read & table->all_marks;
    }

    void keep_marks() const { std::memcpy(reinterpret_cast<void*>(due + table->marks_offset), &marks, get_marks_size()); }

    void blend_with_next_step(float share) const {
        const uint64_t blended = marks & read_marks(next);
        if (blended == 0) return;
        for (const ShadingFields& fields : table->fields) {
            for (uint32_t i = 0; i < fields.marks; ++i) {
                const bool is_blended = (blended >> (fields.first_mark + i) & 1) != 0;
                if (!is_blended) continue;
                const uint32_t offset = fields.offset + i * fields.stride;
                float* value = reinterpret_cast<float*>(drawn + offset);
                const float* next_value = reinterpret_cast<const float*>(next + offset);
                for (uint32_t k = 0; k < fields.floats; ++k) value[k] = blend(value[k], next_value[k], share);
            }
        }
    }
};

static thread_local std::vector<DueShading> t_due_shading;

static uint32_t read_due_slot() { return guest_load<uint32_t>(guest_load<uint64_t>(g_main_base + 0x1ae9cc0)); }

static uint32_t find_next_slot(uint32_t due) { return (due + 1) % 3; }

static bool is_last_picture_of_step() { return (guest_load<uint8_t>(guest_load<uint64_t>(g_main_base + 0x1aee8c0)) & 1) != 0; }

static bool is_drawn_at_step_rate() { return guest_load<uint32_t>(g_main_base + 0x1b089a0) == 30; }

// How far the drawn picture is from the due step to the next. The model's bones and material colors use it too.
static float read_share_of_step(uint64_t model) {
    return is_drawn_at_step_rate() ? 0.0f : guest_load<float>(guest_load<uint64_t>(model + 0x78) + 0x70);
}

// The same for models without bones, taken at the frame boundary: the game then sets the time to the next step for the picture after.
static std::atomic<float> g_share_of_drawn_step{0.0f};
static bool g_blends_shading = false;

static void note_share_of_drawn_step() {
    if (!g_blends_shading) return;
    const float seconds_to_next_step = guest_load<float>(g_main_base + 0x1be6c9c);
    g_share_of_drawn_step = std::clamp(1.0f - seconds_to_next_step * 30.0f, 0.0f, 1.0f);
}

static uint32_t count_shading_slots(const ShadingTable& table, uint64_t data) {
    if (table.pointer != kMaterialShadingPointer) return 1;
    const uint64_t shape = guest_load<uint64_t>(data + 0x20);
    const bool has_materials = shape && (guest_load<uint8_t>(shape + 3) & 2) != 0;
    return has_materials ? std::max<uint32_t>(guest_load<uint8_t>(shape + 0x95), 1) : 0;
}

// x19: the model. Its six copies come next, and they clear the marks.
static void remember_due_shading(::Ctx* c, uint64_t, void*) {
    t_due_shading.clear();
    const uint64_t data = guest_load<uint64_t>(c->x[19] + 0x30);
    if (!data) return;
    const uint32_t due = read_due_slot();
    for (const ShadingTable& table : kShadingTables) {
        const uint64_t slots = guest_load<uint64_t>(data + table.pointer);
        if (!slots) continue;
        const uint32_t count = count_shading_slots(table, data);
        for (uint32_t i = 0; i < count; ++i) {
            const auto find_slot = [&](uint32_t slot) { return slots + (uint64_t{i} * 4 + slot) * table.slot_size; };
            DueShading shading{&table, find_slot(due), find_slot(find_next_slot(due)), find_slot(3), 0};
            shading.marks = shading.read_marks(shading.due);
            if (shading.marks != 0) t_due_shading.push_back(shading);
        }
    }
}

// The step's last picture leaves the marks cleared, as the game does with the material colors: the slot gets its next values then.
static void blend_due_shading(::Ctx* c, uint64_t, void*) {
    if (t_due_shading.empty()) return;
    const bool is_last_of_step = is_last_picture_of_step();
    const float share = read_share_of_step(c->x[19]);
    for (const DueShading& shading : t_due_shading) {
        shading.blend_with_next_step(share);
        if (!is_last_of_step) shading.keep_marks();
    }
}

// How visible a whole model is waits in such slots too, without marks: an empty slot holds the largest float. Every kind of model has its own
// copy of that code. It has just taken the value of the due slot, s0, and emptied the slot.
struct VisibilitySite {
    uint64_t offset;
    uint32_t word;
    size_t model_register;
};

static constexpr VisibilitySite kVisibilitySites[] = {
    {0x101e7a8, 0xf0005649u, 19}, {0x1030c5c, 0xb00055c9u, 19}, {0x10318c8, 0x900055c9u, 19}, {0x10415c8, 0x90005549u, 19},
    {0x10417b4, 0x90005549u, 0},  {0x1047808, 0xd0005509u, 19}, {0x1047c08, 0xd0005509u, 19}, {0x104800c, 0xb9800129u, 19},
    {0x1048060, 0xb9800129u, 19}, {0x104c8d4, 0xb00054e9u, 19}, {0x104ce54, 0xb00054e9u, 19},
};

static void blend_model_visibility(::Ctx* c, uint64_t, void* site) {
    constexpr float kEmpty = (std::numeric_limits<float>::max)();
    const uint64_t model = c->x[static_cast<const VisibilitySite*>(site)->model_register], slots = model + 0xa70;
    const float visibility = c->v[0].f[0];
    const bool has_slots = (guest_load<uint8_t>(model + 0xac6) & 4) == 0;
    if (!has_slots || visibility == kEmpty) return;
    const uint32_t due = read_due_slot();
    const float next = guest_load<float>(slots + find_next_slot(due) * sizeof(float));
    const float share = is_drawn_at_step_rate() ? 0.0f : g_share_of_drawn_step.load();
    if (next != kEmpty) guest_store(model + 0xa88, blend(visibility, next, share));
    if (!is_last_picture_of_step()) guest_store(slots + due * sizeof(float), visibility);
}

static void arm_shading_blend(uint64_t main_base) {
    const bool has_visibility_sites = std::all_of(std::begin(kVisibilitySites), std::end(kVisibilitySites), [main_base](const VisibilitySite& site) {
        return has_code({{main_base + site.offset, site.word}});
    });
    const bool is_300 = has_visibility_sites && has_code({{main_base + 0x1033070, 0xaa1303e0u}, {main_base + 0x1033074, 0x94003333u},
                                                          {main_base + 0x10330a0, 0xf9469e60u}, {main_base + 0x103f454, 0xf9403e68u}});
    if (!is_300) {
        NXLOG_I("xc3", "shading blend: not armed, the code is not 3.0.0's");
        return;
    }
    for (const VisibilitySite& site : kVisibilitySites) nxrt::hook_add_inline(main_base + site.offset, blend_model_visibility, const_cast<VisibilitySite*>(&site));
    nxrt::hook_add_inline(main_base + 0x1033070, remember_due_shading);
    nxrt::hook_add_inline(main_base + 0x10330a0, blend_due_shading);
    g_blends_shading = true;
}

// The game animates distant characters less often: each has a level by its distance (0 near, 3 far). main+0xc931a0 gives one level, 2, a
// cheap animation with few real poses. It lets the levels above 1 skip steps after each pose.
static void give_no_level_cheap_animation(::Ctx* c, uint64_t, void*) { c->x[10] = 0xff; }

static void skip_no_animation_steps(::Ctx* c, uint64_t, void*) { c->x[9] = 0; }

static void arm_distant_animation(uint64_t main_base) {
    const bool is_300 = has_code({{main_base + 0xc932ec, 0x396d128au}, {main_base + 0xc932f0, 0x79431268u}, {main_base + 0xc9338c, 0xb8696a89u}, {main_base + 0xc93390, 0x39063269u}});
    if (!is_300) {
        NXLOG_I("xc3", "distant characters: left alone, the code is not 3.0.0's");
        return;
    }
    nxrt::hook_add_inline(main_base + 0xc932f0, give_no_level_cheap_animation);
    nxrt::hook_add_inline(main_base + 0xc93390, skip_no_animation_steps);
}

// [xc3] frame_boundary: the frame limiter and the low-latency modes wait where a game frame starts, before the game reads its input.
static bool arm_frame_boundary(uint64_t main_base) {
    if (!nxrt::config_get_bool("xc3", "frame_boundary", true)) return false;
    const bool is_300 = has_code({{main_base + 0x148d400, 0xd503237fu}, {main_base + 0x148d404, 0xa9bd7bfdu}, {main_base + 0x148d408, 0xa90157f6u}});
    if (!is_300 && !xc3_main_sites_enabled()) return false;
    const uint64_t frame_loop = main_base + (is_300 ? 0x148d400ull : 0xb8eaa0ull);
    const uint32_t hook = nxrt::hook_add_entry(frame_loop, [](Ctx *, uint64_t, void *) -> int {
        nxrt::play::frame_boundary_tick();
        if (g_frame_clock.can_pass_console_rate) advance_frame_clock();
        note_share_of_drawn_step();
        add_field_turn_of_frame();
        return 0;
    });
    NXLOG_I("xc3", "frame boundary: armed at main+0x%llx (hook %u)", static_cast<unsigned long long>(frame_loop - main_base), hook);
    return true;
}

// The game submits and presents a recorded picture at the start of its next frame. Here it does so as soon as the recording ends.
static bool g_presented_at_once = false, g_presents_now = false;
static nxrt::GuestFn g_submit_and_present = nullptr;

static void arm_present_at_once(uint64_t main_base) {
    const bool is_300 = has_code({{main_base + 0xfba990, 0xd503237fu}, {main_base + 0xfba9d0, 0xf9423ed6u}, {main_base + 0x143ca88, 0xf9400280u}});
    if (!is_300) return;
    g_submit_and_present = nxrt::fn_lookup(main_base + 0xfba990);
    if (!g_submit_and_present) return;
    nxrt::hook_add_entry(main_base + 0xfba990, [](::Ctx* c, uint64_t, void*) -> int {
        const bool done = g_presented_at_once;
        g_presented_at_once = false;
        const bool starts_a_picture = done || !g_presents_now;
        const uint64_t display = c->x[0];
        if (starts_a_picture) turn_blended_camera(c);
        c->x[0] = display;
        return done ? 1 : 0;
    });
    nxrt::hook_add_inline(main_base + 0x143ca88, [](::Ctx* c, uint64_t, void*) {
        // @invariant a worker still copies the film's picture here: the game waits for it between this point and its own submit
        const bool copies_film = nxrt::media::is_movie_playing();
        if (copies_film) return;
        const uint64_t graphics = guest_load<uint64_t>(g_main_base + 0x1b0ca30);
        const uint64_t display = graphics ? guest_load<uint64_t>(graphics + 0x6020) : 0;
        if (!display) return;
        // @invariant the function presents the command set recorded before the current one: the index says the current one is past
        const uint64_t recording_set = guest_load<uint64_t>(g_main_base + 0x1ae9478);
        const uint32_t recorded = guest_load<uint32_t>(recording_set);
        guest_store<uint32_t>(recording_set, recorded == 0 ? 1 : 0);
        c->x[0] = display;
        g_presents_now = true;
        g_submit_and_present(c);
        g_presents_now = false;
        guest_store<uint32_t>(recording_set, recorded);
        g_presented_at_once = true;
    });
    NXLOG_I("xc3", "a picture is presented as soon as it is recorded");
}

// ---- graphics object scan (diagnostic, HANDOVER 57) ---------------------------------------------------------------------------
// [xc3] obj_scan_at = N (seconds, 0 = off): N seconds after boot, follow [main+0x11c5888] (the object whose vtable slot +0x208 is the vsync
// period virtual) and log the floats that are exactly 1.0 in its first 0x4000 bytes - NS1's "graphics step" is a pair of 1.0 floats
// (+0x1c84 x +0x1c88) in that object, and its product is what still runs per frame at 30 Hz steps.
static void arm_obj_scan(uint64_t main_base) {
    const int64_t at = nxrt::config_get_int("xc3", "obj_scan_at", 0);
    if (at <= 0) return;
    std::thread([main_base, at] {
        std::this_thread::sleep_for(std::chrono::seconds(at));
        const uint64_t slot = main_base + 0x11c5000 + 888;
        uint64_t obj = 0;
        std::memcpy(&obj, reinterpret_cast<const void*>(slot), 8);
        NXLOG_I("xc3", "obj scan: [0x%llx] = 0x%llx", static_cast<unsigned long long>(slot), static_cast<unsigned long long>(obj));
        if (!obj || !nxrt::mem::is_mapped(obj, 0x4000)) return;
        const uint8_t* q = reinterpret_cast<const uint8_t*>(obj);
        for (uint32_t off = 0; off + 8 <= 0x4000; off += 4) {
            float a, b;
            std::memcpy(&a, q + off, 4);
            std::memcpy(&b, q + off + 4, 4);
            if (a == 1.0f && b == 1.0f)
                NXLOG_I("xc3", "obj scan: two 1.0 floats at +0x%x and +0x%x", off, off + 4);
        }
        NXLOG_I("xc3", "obj scan done");
    }).detach();
}

// ---- NS1 3.0.0 guest probes (diagnostic, HANDOVER 86) ------------------------------------------------------------------------
// The 2026 NS1 3.0.0 exefs (lift-ns1, HANDOVER 85) dies in DevFileThread once the menu resources have been read:
//   f_71006b3358 -> (indirect, vtable slot 2 of [x19+48]) f_710032d4bc -> f_71006e9f44 -> f_71006e927c -> svcBreak,
// and the guest log shows mlStackTrace 1..12 right before the break. Measured here: f_71006e927c(out, size, align, flag, name,
// line) is the region allocator every mtl::MemManager allocation goes through (f_71006e8f18 = create calls it with the region's
// size and name, f_71006e9f44 = allocate calls it with the request), so the 12-frame trace is printed by the allocator when the
// request does not fit: the last line this hook writes before svcBreak is the request that failed. The addresses are NS1-only: on
// the NS2 build no lifted function carries a site at those offsets, so the hooks never fire. Needs build\sites-main-ns1.txt and a
// lift that passed --sites (see HANDOVER 86).
static void ns1_read_str(uint64_t p, char* out, size_t cap) {
    out[0] = 0;
    if (!p || !nxrt::mem::is_mapped(p, 1)) return;
    const char* s = reinterpret_cast<const char*>(p);
    size_t i = 0;
    for (; i + 1 < cap; ++i) {
        const char ch = s[i];
        if (!ch) break;
        out[i] = (ch >= 0x20 && ch < 0x7f) ? ch : '.';
    }
    out[i] = 0;
}

struct Ns1Site {
    const char* tag;
    uint64_t off;
    int cap = 6;
    std::atomic<int> seen{0};
};


// ---- write watch on the dynamic-resolution record (HANDOVER 172, 189) --------------------------------------------------
// The live 3D size is a pair of int32 at [*(this+8)+0x5E0] + 24/+28. The read-point pin (XC3_RENDER_SIZE_PIN) writes that
// pair back just before the frame reads it, so the game's own switch bookkeeping never ran with the new value and the scene
// came out black (HANDOVER 189). This watches the store instead: the page holding the record is made read-only, the first
// write faults, the handler logs the store's host instruction pointer and single-steps the store, and - when a pin is
// configured - clamps what landed in the record. The game's handlers then run with the value the experiment asked for,
// which is exactly the case 189 could not test.
namespace rswatch {

struct Entry {
    uint64_t rip = 0;            // the host instruction that stored (x2_boot.exe + offset; the map file names it)
    uint64_t addr = 0;           // the address the store targeted
    uint32_t before[2] = {0, 0};
    uint32_t after[2] = {0, 0};
};

struct State {
    std::atomic<uint64_t> record{0};    // p: the struct that holds +24/+28
    uint64_t page[2] = {0, 0};
    int pages = 0;
    std::atomic<bool> armed{false};
    std::atomic<uint32_t> arms{0};
    std::atomic<uint32_t> other{0};     // faults on the page that were not the record
    bool pin = false;
    bool pin_checked = false;
    uint32_t pin_w = 0, pin_h = 0;
    std::atomic<uint32_t> head{0};
    Entry ring[32]{};
    bool started = false;
};

State& state() { static State s; return s; }

thread_local bool stepping = false;
thread_local Entry pending{};

bool watched(const State& st, uint64_t addr) {
    for (int i = 0; i < st.pages; ++i)
        if (addr >= st.page[i] && addr < st.page[i] + 0x1000) return true;
    return false;
}

void set_protect(const State& st, DWORD prot) {
    for (int i = 0; i < st.pages; ++i) {
        DWORD old = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(st.page[i]), 0x1000, prot, &old)) {
            MEMORY_BASIC_INFORMATION mbi{};
            VirtualQuery(reinterpret_cast<void*>(st.page[i]), &mbi, sizeof mbi);
            NXLOG_W("rsize", "protect %llx -> %lx failed (state %lx protect %lx, error %lu)",
                    static_cast<unsigned long long>(st.page[i]), prot, mbi.State, mbi.Protect, GetLastError());
        }
    }
}

void push(const Entry& e) {
    State& st = state();
    const uint32_t i = st.head.fetch_add(1) % 32;
    st.ring[i] = e;
}

LONG CALLBACK veh(EXCEPTION_POINTERS* ep) {
    State& st = state();
    if (!st.started) return EXCEPTION_CONTINUE_SEARCH;
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    if (er->ExceptionCode == EXCEPTION_SINGLE_STEP) {
        if (!stepping) return EXCEPTION_CONTINUE_SEARCH;
        stepping = false;
        ep->ContextRecord->ContextFlags |= CONTEXT_CONTROL;
        ep->ContextRecord->EFlags &= ~0x100u;
        const uint64_t p = st.record.load();
        const void* q = reinterpret_cast<const void*>(p + 24);
        std::memcpy(pending.after, q, 8);
        if (st.pin && pending.after[0] <= 1920 && pending.after[1] <= 1080 &&
            (pending.after[0] < st.pin_w || pending.after[1] < st.pin_h)) {
            const uint32_t clamped[2] = {st.pin_w, st.pin_h};
            std::memcpy(reinterpret_cast<void*>(p + 24), clamped, 8);
            pending.after[0] = st.pin_w;
            pending.after[1] = st.pin_h;
        }
        push(pending);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2 || er->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t addr = er->ExceptionInformation[1];
    if (!watched(st, addr)) return EXCEPTION_CONTINUE_SEARCH;
    st.armed.store(false);
    set_protect(st, PAGE_READWRITE);
    const uint64_t p = st.record.load();
    if (addr >= p + 24 && addr < p + 32) {
        pending = Entry{};
        pending.rip = reinterpret_cast<uint64_t>(er->ExceptionAddress);
        pending.addr = addr;
        std::memcpy(pending.before, reinterpret_cast<const void*>(p + 24), 8);
        stepping = true;
        ep->ContextRecord->ContextFlags |= CONTEXT_CONTROL;
        ep->ContextRecord->EFlags |= 0x100u;    // trap flag: the store completes, then SINGLE_STEP fires
    } else {
        st.other.fetch_add(1);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Called from the frame hook once per frame: arm the page again after the previous frame's fault, and print what the last
// writes did. Logging here (not in the handler) keeps the vectored handler out of the logger's locks.
void frame(uint64_t p) {
    State& st = state();
    if (!st.started) {
        st.started = true;
        st.record.store(p);
        for (int i = 0; i < 2; ++i) {
            const uint64_t pg = (p + 24 + i * 4) & ~0xFFFULL;
            if (st.pages == 0 || st.page[st.pages - 1] != pg) {
                if (st.pages < 2) st.page[st.pages++] = pg;
            }
        }
        if (const char* s = std::getenv("XC3_RENDER_SIZE_WRITE_PIN")) {
            unsigned a = 0, b = 0;
            if (std::sscanf(s, "%ux%u", &a, &b) == 2 && a && b) { st.pin = true; st.pin_w = a; st.pin_h = b; }
        }
        AddVectoredExceptionHandler(1, veh);
        NXLOG_I("rsize", "write watch: record %llx, %d page(s), pin %s",
                static_cast<unsigned long long>(p), st.pages,
                st.pin ? "on" : "off");
    }
    static uint32_t printed = 0;
    const uint32_t head = st.head.load();
    while (printed != head) {
        const Entry& e = st.ring[printed % 32];
        ++printed;
        NXLOG_I("rsize", "write %llx at %llx+%llx: %u x %u -> %u x %u%s", static_cast<unsigned long long>(e.addr),
                static_cast<unsigned long long>(reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr))),
                static_cast<unsigned long long>(e.rip), e.before[0], e.before[1], e.after[0], e.after[1],
                st.pin ? " (clamped)" : "");
    }
    // Re-arm every frame, not only after our own fault: something else in the runtime protects heap pages as it needs
    // them (the GPU back end before a texture upload, memory.cpp's page bookkeeping), and a single VirtualProtect there
    // silently undoes ours. Asking on every frame tells us which it is.
    if (st.arms.load() < 20000) {
        MEMORY_BASIC_INFORMATION mbi{};
        VirtualQuery(reinterpret_cast<void*>(st.page[0]), &mbi, sizeof mbi);
        if (!st.armed.load() || mbi.Protect != PAGE_READONLY) {
            if (st.armed.load() && st.other.load() == 0 && !st.pin_checked) {
                st.pin_checked = true;
                NXLOG_I("rsize", "page %llx was %lx, not read-only: something else re-protected it",
                        static_cast<unsigned long long>(st.page[0]), mbi.Protect);
            }
            st.arms.fetch_add(1);
            set_protect(st, PAGE_READONLY);
            st.armed.store(true);
        }
        if (st.arms.load() == 1) {
            MEMORY_BASIC_INFORMATION mbi{};
            VirtualQuery(reinterpret_cast<void*>(st.page[0]), &mbi, sizeof mbi);
            NXLOG_I("rsize", "armed page %llx: state %lx protect %lx", static_cast<unsigned long long>(st.page[0]), mbi.State,
                    mbi.Protect);
            if (std::getenv("XC3_RENDER_SIZE_WATCH_SELFTEST")) {   // does a write we make fault at all?
                const uint64_t q = st.record.load() + 24;
                uint32_t v[2] = {0, 0};
                std::memcpy(v, reinterpret_cast<const void*>(q), 8);
                NXLOG_I("rsize", "selftest: writing %u x %u to %llx", v[0], v[1], static_cast<unsigned long long>(q));
                std::memcpy(reinterpret_cast<void*>(q), v, 8);
                NXLOG_I("rsize", "selftest: write returned");
            }
        }
    }
}


}  // namespace rswatch

static void arm_ns1_probe(uint64_t main_base) {
    // XC3_NS1_PROBE turns on the logging sites; the two memory overrides below have their own switches and run without it.
    static const bool probe = std::getenv("XC3_NS1_PROBE") != nullptr;
    static Ns1Site s_log{"log+stacktrace", 0x6e9f44};
    static Ns1Site s_stack{"mlStackTrace", 0x6e927c};
    static Ns1Site s_virt{"failing-virtual", 0x32d4bc};
    static Ns1Site s_disp{"dispatcher", 0x6b3358};
    static Ns1Site s_caller{"caller", 0x6b1608};
    static Ns1Site s_file{"file-call", 0x6bc000};
    static Ns1Site s_create{"memmgr-create", 0x6e8f18};
    for (Ns1Site* s : {&s_log, &s_stack, &s_virt, &s_disp, &s_caller, &s_file}) {
        if (!probe) break;
        // 0x6e927c is the allocator every region goes through: log every call, so the last line before svcBreak is the request
        // that did not fit. The rest are context only.
        s->cap = (s == &s_stack || s == &s_log) ? 200000 : 6;
        nxrt::hook_add_entry(main_base + s->off, [](Ctx* c, uint64_t addr, void* user) -> int {
            Ns1Site* st = static_cast<Ns1Site*>(user);
            if (st->seen.fetch_add(1) >= st->cap) return 0;
            char s1[96] = {}, s2[96] = {}, s4[96] = {};
            ns1_read_str(c->x[1], s1, sizeof s1);
            ns1_read_str(c->x[2], s2, sizeof s2);
            ns1_read_str(c->x[4], s4, sizeof s4);
            // x0 points at the u32 the allocator reads and writes: its value on entry is the ALLOC_HANDLE (which region),
            // the value on return is the block. Logging it names the region the request went to.
            uint32_t handle = 0;
            if (nxrt::mem::is_mapped(c->x[0], 4)) std::memcpy(&handle, reinterpret_cast<const void*>(c->x[0]), 4);
            // Resolve handle -> the manager object the way the allocator does (handle table at [0x7100b8d328] + 8192/+8208),
            // then dump that object for big requests: its size/used fields are what the failure is about.
            uint64_t region = 0;
            const uint64_t tabp = 0x7100b8d328ull;
            if (nxrt::mem::is_mapped(tabp, 8)) {
                uint64_t base = 0;
                std::memcpy(&base, reinterpret_cast<const void*>(tabp), 8);
                if (base && nxrt::mem::is_mapped(base + 8192, 32)) {
                    uint32_t cnt = 0, mask = 0;
                    std::memcpy(&cnt, reinterpret_cast<const void*>(base + 8192), 4);
                    std::memcpy(&mask, reinterpret_cast<const void*>(base + 8208), 4);
                    if (cnt) {
                        const uint32_t key = handle & mask;
                        const uint64_t ent = base + static_cast<uint64_t>(key % cnt) * 16;
                        uint32_t k = 0;
                        std::memcpy(&k, reinterpret_cast<const void*>(ent + 8), 4);
                        if (k == key) std::memcpy(&region, reinterpret_cast<const void*>(ent), 8);
                    }
                }
            }
            static const uint64_t dump_min = [] {
                const char* v = std::getenv("XC3_NS1_DUMP_MIN");
                return v ? static_cast<uint64_t>(std::strtoull(v, nullptr, 0)) : 0x100000ull;
            }();
            if (region && c->x[1] >= dump_min && nxrt::mem::is_mapped(region, 0x100)) {
                const uint64_t* q = reinterpret_cast<const uint64_t*>(region);
                NXLOG_I("ns1", "  region %llx: +0=%llx +8=%llx +10=%llx +18=%llx +20=%llx +28=%llx +30=%llx +38=%llx +40=%llx +48=%llx +50=%llx +58=%llx +60=%llx +68=%llx +70=%llx +78=%llx +a8=%llx +b0=%llx",
                        static_cast<unsigned long long>(region), static_cast<unsigned long long>(q[0]), static_cast<unsigned long long>(q[1]),
                        static_cast<unsigned long long>(q[2]), static_cast<unsigned long long>(q[3]), static_cast<unsigned long long>(q[4]),
                        static_cast<unsigned long long>(q[5]), static_cast<unsigned long long>(q[6]), static_cast<unsigned long long>(q[7]),
                        static_cast<unsigned long long>(q[8]), static_cast<unsigned long long>(q[9]), static_cast<unsigned long long>(q[10]),
                        static_cast<unsigned long long>(q[11]), static_cast<unsigned long long>(q[12]), static_cast<unsigned long long>(q[13]),
                        static_cast<unsigned long long>(q[14]), static_cast<unsigned long long>(q[15]), static_cast<unsigned long long>(q[21]),
                        static_cast<unsigned long long>(q[22]));
            }
            NXLOG_I("ns1", "%s f_%llx: h=%u x0=%llx x1=%llx[%s] x2=%llx[%s] x3=%llx x4=%llx[%s] x5=%llx lr=%llx", st->tag,
                    static_cast<unsigned long long>(addr & 0xffffffffffULL), handle, static_cast<unsigned long long>(c->x[0]),
                    static_cast<unsigned long long>(c->x[1]), s1, static_cast<unsigned long long>(c->x[2]), s2,
                    static_cast<unsigned long long>(c->x[3]), static_cast<unsigned long long>(c->x[4]), s4,
                    static_cast<unsigned long long>(c->x[5]), static_cast<unsigned long long>(c->x[30]));
            return 0;   // observe only
        }, s);
    }
    // XC3_NS1_BUMP=Name=bytes[,Name=bytes]: raise a compiled-in mtl::MemManager region budget at create time. The NS1 3.0.0
    // build sizes GfFontRsc at 20 MiB (main+0x32d808, mov w1,#0x1400000) and pkg7's fonts need more than that: one 19.3 MB
    // allocation leaves ~1.4 MB, and the next 2.64 MB request is what aborts (HANDOVER 86). x1 is the size, x2 the name.
    struct Bump { std::string name; uint64_t bytes; };
    static std::vector<Bump> bumps;
    if (const char* spec = std::getenv("XC3_NS1_BUMP")) {
        const char* p = spec;
        while (*p) {
            const char* eq = std::strchr(p, '=');
            if (!eq) break;
            const char* end = std::strchr(eq + 1, ',');
            const std::string name(p, static_cast<size_t>(eq - p));
            const uint64_t bytes = std::strtoull(eq + 1, nullptr, 0);
            if (!name.empty() && bytes) bumps.push_back({name, bytes});
            if (!end) break;
            p = end + 1;
        }
    }
    // XC3_NS1_SCALE=<n>: multiply every region budget by n (diagnostic). The compiled budgets fit the NS1 asset set; pkg7's
    // menu/font data needs several times the space (HANDOVER 86). Nested regions scale with their parent, so this stays
    // self-consistent; the root arena has to be raised with XC3_NS1_ROOT_ARENA.
    static const uint64_t scale = [] {
        const char* v = std::getenv("XC3_NS1_SCALE");
        const uint64_t n = v ? std::strtoull(v, nullptr, 0) : 0;
        return n ? n : 1ull;
    }();
    s_create.cap = 200;
    nxrt::hook_add_entry(main_base + s_create.off, [](Ctx* c, uint64_t, void*) -> int {
        char nm[64];
        ns1_read_str(c->x[2], nm, sizeof nm);
        if (probe && s_create.seen.fetch_add(1) < s_create.cap)
            NXLOG_I("ns1", "memmgr-create %s: size 0x%llx = %llu KB", nm, static_cast<unsigned long long>(c->x[1]),
                    static_cast<unsigned long long>(c->x[1] >> 10));
        if (scale > 1 && c->x[1] > 0 && c->x[1] < 0x40000000ull) c->x[1] *= scale;
        for (const Bump& b : bumps) {
            if (b.name != nm) continue;
            NXLOG_W("ns1", "memmgr-create %s: budget 0x%llx -> 0x%llx (XC3_NS1_BUMP)", nm,
                    static_cast<unsigned long long>(c->x[1]), static_cast<unsigned long long>(b.bytes));
            c->x[1] = b.bytes;
            break;
        }
        return 0;   // let the lifted create run with the (possibly raised) size
    }, nullptr);
    // XC3_NS1_ROOT_ARENA=<bytes>: raise the root arena at MemManager::initialize(setup const*). The struct carries three
    // (address, size) pairs plus a u32; the 3.0.0 NS1 build asks for 0x8c400000 = 2244 MiB (main+0x6421b4) and every region is
    // carved out of it, so the compiled budgets only fit the NS1 asset set (HANDOVER 86). x0 = &struct, the root size is at +16.
    // The struct carries three arenas: +16 = 2244 MiB (MLSYSHANDLE), +32 = 216 MiB, +48 = 512 MiB (the GLIB* arena). Regions
    // are carved out of them, so both have to grow together with XC3_NS1_SCALE.
    static const uint64_t arena_scale = [] {
        const char* v = std::getenv("XC3_NS1_ARENA_SCALE");
        const uint64_t n = v ? std::strtoull(v, nullptr, 0) : 0;
        return n ? n : 1ull;
    }();
    static const uint64_t root_arena = [] {
        const char* v = std::getenv("XC3_NS1_ROOT_ARENA");
        return v ? static_cast<uint64_t>(std::strtoull(v, nullptr, 0)) : 0ull;
    }();
    if (arena_scale > 1 || root_arena) {
        nxrt::hook_add_entry(main_base + 0x6e3f34, [](Ctx* c, uint64_t, void*) -> int {
            if (!nxrt::mem::is_mapped(c->x[0], 64)) return 0;
            for (uint64_t off : {16ull, 32ull, 48ull}) {
                uint64_t old = 0;
                std::memcpy(&old, reinterpret_cast<const void*>(c->x[0] + off), 8);
                if (!old) continue;
                uint64_t want = old * arena_scale;
                if (off == 16 && root_arena) want = root_arena;
                std::memcpy(reinterpret_cast<void*>(c->x[0] + off), &want, 8);
                NXLOG_W("ns1", "MemManager::initialize: arena at +0x%llx 0x%llx -> 0x%llx", static_cast<unsigned long long>(off),
                        static_cast<unsigned long long>(old), static_cast<unsigned long long>(want));
            }
            return 0;   // let initialize run with the raised sizes
        }, nullptr);
    }
    // XC3_NS1_NPAD_PROBE=1: what the guest is handed by nn::hid::detail::GetNpadStates (sdk+0x203a4c). An entry hook has no return
    // hook, so it dumps the PREVIOUS call's out buffer; the game calls this every frame, so that is last frame's state. This is the
    // last link of the input chain: shared memory -> SDK -> guest (HANDOVER 86.16).
    if (std::getenv("XC3_NS1_NPAD_PROBE")) {
        // The game's own call: nn::hid::GetNpadState(out, &id) at sdk+0x21406c, ret at sdk+0x2140a4. arg0 is the caller's buffer,
        // so this shows exactly what the guest is handed (HANDOVER 86.17).
        static uint64_t pub_out = 0, pub_lr = 0;
        static uint32_t pub_id = 0, pub_calls = 0, pub_shown = 0;
        nxrt::hook_add_entry(0x750021406cull, [](Ctx* c, uint64_t, void*) -> int {
            pub_out = c->x[0];
            pub_lr = c->x[30];
            pub_id = nxrt::mem::is_mapped(c->x[1], 4) ? *reinterpret_cast<const uint32_t*>(c->x[1]) : 0;
            ++pub_calls;
            return 0;
        }, nullptr);
        nxrt::hook_add_mid(0x75002140a4ull, [](Ctx*, uint64_t, void*) -> int {
            if (!pub_out || !nxrt::mem::is_mapped(pub_out, 40) || pub_shown >= 60) return 0;
            const uint64_t buttons = *reinterpret_cast<const uint64_t*>(pub_out + 8);
            int32_t lx = 0, ly = 0;
            std::memcpy(&lx, reinterpret_cast<const void*>(pub_out + 16), 4);
            std::memcpy(&ly, reinterpret_cast<const void*>(pub_out + 20), 4);
            if (!buttons && !lx && !ly) return 0;
            ++pub_shown;
            NXLOG_I("ns1", "npad pub: buttons=%llx lx=%d ly=%d id=%u calls=%u lr=%llx", static_cast<unsigned long long>(buttons), lx, ly,
                    pub_id, pub_calls, static_cast<unsigned long long>(pub_lr));
            return 0;
        }, nullptr);
        // At the function's ret the out buffer holds the result; [sp+8] is where the prologue saved it.
        nxrt::hook_add_mid(0x7500203cb0ull, [](Ctx* c, uint64_t, void*) -> int {
            static uint32_t shown = 0;
            const uint64_t sp = c->x[31];
            if (!nxrt::mem::is_mapped(sp + 8, 8) || shown >= 80) return 0;
            uint64_t out = 0;
            std::memcpy(&out, reinterpret_cast<const void*>(sp + 8), 8);
            if (!out || !nxrt::mem::is_mapped(out, 40)) return 0;
            const uint64_t sampling = *reinterpret_cast<const uint64_t*>(out);
            const uint64_t buttons = *reinterpret_cast<const uint64_t*>(out + 8);
            int32_t lx = 0, ly = 0;
            std::memcpy(&lx, reinterpret_cast<const void*>(out + 16), 4);
            std::memcpy(&ly, reinterpret_cast<const void*>(out + 20), 4);
            uint32_t attr = 0;
            std::memcpy(&attr, reinterpret_cast<const void*>(out + 32), 4);
            if (!buttons && !lx && !ly) return 0;
            ++shown;
            NXLOG_I("ns1", "npad ret: buttons=%llx sampling=%llu lx=%d ly=%d attr=%x", static_cast<unsigned long long>(buttons),
                    static_cast<unsigned long long>(sampling), lx, ly, attr);
            return 0;
        }, nullptr);
        nxrt::hook_add_entry(0x7500203a4cull, [](Ctx* c, uint64_t, void*) -> int {
            static uint64_t last_out = 0;
            static uint32_t shown = 0, calls = 0;
            ++calls;
            if (last_out && nxrt::mem::is_mapped(last_out, 40) && shown < 60) {
                const uint64_t sampling = *reinterpret_cast<const uint64_t*>(last_out);
                const uint64_t buttons = *reinterpret_cast<const uint64_t*>(last_out + 8);
                int32_t lx = 0, ly = 0;
                std::memcpy(&lx, reinterpret_cast<const void*>(last_out + 16), 4);
                std::memcpy(&ly, reinterpret_cast<const void*>(last_out + 20), 4);
                uint32_t attr = 0;
                std::memcpy(&attr, reinterpret_cast<const void*>(last_out + 32), 4);
                uint32_t id = 0;
                if (nxrt::mem::is_mapped(c->x[3], 4)) std::memcpy(&id, reinterpret_cast<const void*>(c->x[3]), 4);
                if (buttons || lx || ly) {
                    ++shown;
                    NXLOG_I("ns1", "npad out: buttons=%llx sampling=%llu lx=%d ly=%d attr=%x (id %u, count %u, call %u)",
                            static_cast<unsigned long long>(buttons), static_cast<unsigned long long>(sampling), lx, ly, attr, id,
                            static_cast<unsigned>(c->x[2] & 0xffffffffu), calls);
                }
            }
            last_out = c->x[1];
            return 0;
        }, nullptr);
    }
    // XC3_RENDER_SIZE_PROBE=1: where the dynamic resolution actually lives. f_7100844120 (main+0x844120) reads four int32 at
    // [*(this+8) + 0x5E0] + 24..39, converts them to float and hands them to main+0x8442E0, which multiplies them by 1.0 or
    // 0.5 to size the twenty render targets. Those four are the live 3D size - not the lib_nx.ini settings object, which was
    // searched and came up empty (HANDOVER 95.16). Logging them (and, once they match the ladder, writing 1280x720 back) is
    // the host-side equivalent of what the NS1 quality mods do with one branch instruction.
    // Registered for the lock as well as the probe: [upscale] lock_render_size is what the launcher writes, and the hook
    // is the only place the pin can run. With the lock alone the hook stays quiet (no per-frame logging).
    static const bool rs_probe = std::getenv("XC3_RENDER_SIZE_PROBE") != nullptr;   // static: the hook is a plain fn pointer
    static const bool rs_watch = std::getenv("XC3_RENDER_SIZE_WATCH") != nullptr ||
                                 std::getenv("XC3_RENDER_SIZE_WRITE_PIN") != nullptr;
    const bool rs_lock = xc3_lock_render_size();
    if (rs_probe || rs_lock || rs_watch) {
        static int shown = 0;
        static uint32_t last0 = 0xFFFFFFFFu, last1 = 0xFFFFFFFFu;
        nxrt::hook_add_entry(main_base + 0x844120, [](Ctx* c, uint64_t, void*) -> int {
            const uint64_t self = c->x[0];
            if (!nxrt::mem::is_mapped(self + 8, 8)) return 0;
            uint64_t obj = 0;
            std::memcpy(&obj, reinterpret_cast<const void*>(self + 8), 8);
            if (!obj || !nxrt::mem::is_mapped(obj + 0x5E0, 8)) return 0;
            uint64_t p = 0;
            std::memcpy(&p, reinterpret_cast<const void*>(obj + 0x5E0), 8);
            if (!p || !nxrt::mem::is_mapped(p + 24, 16)) return 0;
            uint32_t v[4] = {};
            std::memcpy(v, reinterpret_cast<const void*>(p + 24), 16);
            // XC3_RENDER_SIZE_PIN=1280x720: pin the 3D render size instead of only logging it. The ladder only ever goes
            // down from 1280x720 (the console saves time, a desktop does not need to), and this record is what the twenty
            // render targets below are sized from. Pin only while the game is inside the 3D range: the first calls carry
            // the 4K output size, which must not be touched.
            static uint32_t pin_w = 0, pin_h = 0;
            static bool pin_read = false;
            if (!pin_read) {
                pin_read = true;
                if (const char* s = std::getenv("XC3_RENDER_SIZE_PIN")) {
                    unsigned a = 0, b = 0;
                    if (std::sscanf(s, "%ux%u", &a, &b) == 2 && a && b) { pin_w = a; pin_h = b; }
                }
                // The launcher's Picture page writes this: lock the ladder at its top rung (the game's fixed 1280x720).
                if (!pin_w && xc3_lock_render_size()) { pin_w = 1280; pin_h = 720; }
            }
            if (pin_w && v[0] <= 1920 && v[1] <= 1080 && (v[0] < pin_w || v[1] < pin_h)) {
                const uint32_t pinned[2] = {pin_w, pin_h};
                std::memcpy(reinterpret_cast<void*>(p + 24), pinned, 8);
                v[0] = pin_w;
                v[1] = pin_h;
            }
            // XC3_RENDER_SIZE_WATCH=1 (log) or XC3_RENDER_SIZE_WRITE_PIN=WxH (clamp): watch the store that sets the record
            // instead of writing the record back here, so the game's own switch handling runs with the pinned value (189).
            if (rs_watch && v[0] && v[1] && v[0] <= 1920 && v[1] <= 1080) rswatch::frame(p);
            // XC3_TAA_SHARP=2.0: the game's own per-rung TAA sharpening (tmaaSharpness_0..5, found at +0x3114 by
            // matching the lib_nx.ini defaults 0.4/0.6/0.6/0.72/0.8/0.9). Raising all six to one value answers the
            // question the values cannot: is that pass still in the chain when our FSR replaces the DLSS step? Written
            // every call, because the settings object is re-read each frame.
            static float taa_sharp = -1.0f;
            static bool taa_read = false;
            if (!taa_read) {
                taa_read = true;
                if (const char* s = std::getenv("XC3_TAA_SHARP")) taa_sharp = static_cast<float>(std::atof(s));
            }
            if (taa_sharp >= 0.0f && nxrt::mem::is_mapped(obj + 0x3114, 24)) {
                const float six[6] = {taa_sharp, taa_sharp, taa_sharp, taa_sharp, taa_sharp, taa_sharp};
                std::memcpy(reinterpret_cast<void*>(obj + 0x3114), six, sizeof six);
            }
            if (std::getenv("XC3_SETTINGS_DUMP")) {
                static bool dumped = false;
                if (!dumped) {
                    dumped = true;
                    // One contiguous window around the block the value scan pointed at (tmaa +0x3114, AA_Sharpness
                    // +0x3100), printed as offset: value so the keys can be matched by hand against lib_nx.ini order.
                    const uint32_t lo = 0x2F80, hi = 0x3180;
                    if (nxrt::mem::is_mapped(obj + lo, hi - lo)) {
                        for (uint32_t off = lo; off < hi; off += 16) {
                            float f[4];
                            std::memcpy(f, reinterpret_cast<const void*>(obj + off), 16);
                            NXLOG_I("settings", "+0x%04x  %11.6g %11.6g %11.6g %11.6g", off, static_cast<double>(f[0]),
                                    static_cast<double>(f[1]), static_cast<double>(f[2]), static_cast<double>(f[3]));
                        }
                    }
                }
            }
            if (std::getenv("XC3_SETTINGS_SCAN")) {
                static bool scanned = false;
                if (!scanned) {
                    scanned = true;
                    // The lib_nx.ini defaults are known from the archive itself (work/tmp/lib_nx.ini), so the settings
                    // object can be matched by value instead of by disassembling the parser: six consecutive sharpness
                    // rungs, the red_* block, and a few values nothing else uses. Offsets are from the object base.
                    const uint64_t base = obj;
                    const uint32_t span = 0x4000;
                    if (nxrt::mem::is_mapped(base, span)) {
                        std::vector<float> f(span / 4);
                        std::memcpy(f.data(), reinterpret_cast<const void*>(base), span);
                        auto dump = [&](uint32_t off, const char* what) {
                            NXLOG_I("settings", "%s at +0x%x (%.6g)", what, off, static_cast<double>(f[off / 4]));
                        };
                        for (uint32_t off = 0; off + 40 <= span; off += 4) {
                            const float* q = &f[off / 4];
                            if (q[0] == 0.4f && q[1] == 0.6f && q[2] == 0.6f && q[3] == 0.72f && q[4] == 0.8f && q[5] == 0.9f)
                                dump(off, "tmaaSharpness_0..5 run");
                            if (q[0] == 1.0f && q[1] == 1.0f && q[2] == 1.0f && q[3] == 1.0f && q[5] == 1.0f && q[6] == 1.0f &&
                                q[7] == 0.7f && q[8] == 0.7f && q[9] == 97.0f)
                                dump(off, "red_sclX..red_AtRate block");
                        }
                        for (uint32_t off = 0; off + 4 <= span; off += 4) {
                            const float x = f[off / 4];
                            if (x == 80000.0f) dump(off, "cam_far");
                            else if (x == 8.0f) dump(off, "AA_Sharpness");
                            else if (x == 0.75f) dump(off, "ao_blurScale");
                            else if (x == 0.35f) dump(off, "tssaoOutputAO");
                            else if (x == 0.2f) dump(off, "blurStr / godray-ish");
                        }
                    }
                }
            }
            if (rs_probe && (v[0] != last0 || v[1] != last1) && shown < 40) {
                ++shown;
                last0 = v[0];
                last1 = v[1];
                NXLOG_I("rsize", "render size: %u x %u (v2 %u v3 %u) obj %llx +5E0 %llx", v[0], v[1], v[2], v[3],
                        static_cast<unsigned long long>(obj), static_cast<unsigned long long>(p));
            }
            return 0;
        }, nullptr);
    }
    // XC3_NS1_UI_PROBE=1: the UI's own view of the input. f_7100830b18 (main+0x830b18) is a cursor widget update that reads the
    // per-player input word at [this + 160 + idx*4] (idx = *(u32*)(*(u64*)0x7100b8e000+1656)), tests the four direction bits (0xf000)
    // and moves its own cursor state at [this+168]. The pad flags carry A as 0x4 (HANDOVER 86.19), so this shows whether the UI is
    // handed that word at all: never 0x4 while A is down means the copy from the pad entries drops it; 0x4 present means the confirm
    // consumer (elsewhere) is gated.
    if (std::getenv("XC3_NS1_UI_PROBE")) {
        static uint32_t ui_last = 0xFFFFFFFFu, ui_shown = 0, ui_calls = 0;
        nxrt::hook_add_entry(main_base + 0x830b18, [](Ctx* c, uint64_t, void*) -> int {
            ++ui_calls;
            uint32_t idx = 0;
            const uint64_t gp = 0x7100b8e000ull + 1656;
            if (nxrt::mem::is_mapped(gp, 8)) {
                uint64_t p = 0;
                std::memcpy(&p, reinterpret_cast<const void*>(gp), 8);
                if (p && nxrt::mem::is_mapped(p, 4)) std::memcpy(&idx, reinterpret_cast<const void*>(p), 4);
            }
            const uint64_t thisp = c->x[0];
            const uint64_t wa = thisp + 160 + static_cast<uint64_t>(idx) * 4;
            uint32_t word = 0, st = 0;
            if (nxrt::mem::is_mapped(wa, 4)) std::memcpy(&word, reinterpret_cast<const void*>(wa), 4);
            if (nxrt::mem::is_mapped(thisp + 168, 4)) std::memcpy(&st, reinterpret_cast<const void*>(thisp + 168), 4);
            if (word != ui_last && ui_shown < 120) {
                ++ui_shown;
                ui_last = word;
                NXLOG_I("ns1", "ui word: this=%llx idx=%u word=0x%x state+168=0x%x calls=%u", static_cast<unsigned long long>(thisp),
                        idx, word, st, ui_calls);
            }
            return 0;
        }, nullptr);
        static uint32_t pad_last = 0xFFFFFFFFu, pad_shown = 0;
        nxrt::hook_add_entry(main_base + 0x6ac804, [](Ctx* c, uint64_t, void*) -> int {
            const uint64_t entry = c->x[1];
            uint32_t flags = 0;
            if (nxrt::mem::is_mapped(entry, 4)) std::memcpy(&flags, reinterpret_cast<const void*>(entry), 4);
            if (flags != pad_last && pad_shown < 80) {
                ++pad_shown;
                pad_last = flags;
                NXLOG_I("ns1", "pad flags: entry=%llx flags=0x%x", static_cast<unsigned long long>(entry), flags);
            }
            return 0;
        }, nullptr);
        NXLOG_W("ns1", "UI input probe armed at main+0x830b18 and main+0x6ac804 (XC3_NS1_UI_PROBE)");
    }
    if (probe) NXLOG_W("ns1", "NS1 guest probes armed at 6 entry sites (XC3_NS1_PROBE)");
}

// ---- NS2 dev build + pkg7: memory budgets (HANDOVER 87.12) -------------------------------------------------------------------
// The NS2 dev build creates its regions with mtl::MemManager::create(handle, size, name, bool, type, align, name2, line)
// (main+0x77ff84, already an entry site in build\sites-main.txt). HANDOVER 84 bumped ONE region through the MenuResource call
// site (midhook 0x6fa790) and the run aborted 0.6 ms later: the region bases are laid out ahead of time, so a single region that
// grows pushes into the next. Scaling EVERY region keeps that layout self-consistent - the trick HANDOVER 86 used on the NS1
// build. initialize() (main+0x77ef28) takes no argument here: the regions are carved from the game heap, so there is no separate
// arena struct to grow.
// XC3_NS2_SCALE_NAMES=GfMenu,MenuResource,... : only these regions are grown (empty: all of them).
// The name the create entry hook saw, per thread, so the return hook can pair it with the handle the call returns.
static thread_local char t_create_name[48];

static bool ns2_scale_name(const char* nm) {
    static const std::string list = [] {
        const char* v = std::getenv("XC3_NS2_SCALE_NAMES");
        return std::string(v ? v : "");
    }();
    if (list.empty()) return true;
    size_t pos = 0;
    while (pos <= list.size()) {
        const size_t comma = list.find(',', pos);
        const size_t end = comma == std::string::npos ? list.size() : comma;
        const std::string frag = list.substr(pos, end - pos);
        if (!frag.empty() && std::strcmp(frag.c_str(), nm) == 0) return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

// XC3_NS2_ROOT=MLSYSHANDLE=4096M,MLGRAHANDLE=1G : absolute sizes for the root arenas (K/M/G suffixes; 0 or absent = keep the
// size the game asks for). XC3_NS2_SIZE=<name>=<size>,... does the same for any region (AssetMain=1180M, MenuResource=600M):
// the regions the compiled budgets are too small for, one absolute number each, instead of one multiplier for a whole list.
static uint64_t ns2_env_bytes(const char* env, const char* nm) {
    static const std::string root_list = [] {
        const char* v = std::getenv("XC3_NS2_ROOT");
        return std::string(v ? v : "");
    }();
    static const std::string size_list = [] {
        const char* v = std::getenv("XC3_NS2_SIZE");
        return std::string(v ? v : "");
    }();
    const std::string& list = std::strcmp(env, "XC3_NS2_SIZE") == 0 ? size_list : root_list;
    if (list.empty() || !nm || !nm[0]) return 0;
    size_t pos = 0;
    while (pos <= list.size()) {
        const size_t comma = list.find(',', pos);
        const size_t end = comma == std::string::npos ? list.size() : comma;
        const std::string frag = list.substr(pos, end - pos);
        const size_t eq = frag.find('=');
        if (eq != std::string::npos && frag.compare(0, eq, nm) == 0) {
            const char* v = frag.c_str() + eq + 1;
            char* stop = nullptr;
            uint64_t n = std::strtoull(v, &stop, 0);
            if (stop && (*stop == 'K' || *stop == 'k')) n <<= 10;
            else if (stop && (*stop == 'M' || *stop == 'm')) n <<= 20;
            else if (stop && (*stop == 'G' || *stop == 'g')) n <<= 30;
            return n;
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return 0;
}

// A block of our own for a root arena. The four root arenas are created with
// mtl::MemManager::create(void* block, size, name, bool, type) (main+0x77fc6c) and the game hands in a block it allocated from its
// own heap. Those blocks sit back to back (measured: MLGRAHANDLE 0x780d35f000 + 512 MB = MLSYSHANDLE 0x782d35f000 + 2244 MB =
// MLDEBHANDLE 0x78b975f000 + 216 MB = sdkFileMem 0x78c6f5f000), so a region that grows in place runs into the next one - which is
// why AssetMain x2 moved the crash instead of fixing it (HANDOVER 84.3, 87.12).
//
// The block has to be HEAP memory even though the guest allocator must never hand it out: the engine maps thread stacks out of a
// region with svcMapMemory, and that call refuses a source outside the heap (svc_memory.cpp map_memory: in_heap(src, size, heap_now)).
// A block carved from the section above the guest's grant - the first thing tried - dies there: 20 MapMemory attempts at stack
// addresses, all 0xD401, then svcBreak at 0.44 s (measured). So the heap view itself is grown (nxrt::svc_heap_extend) and the block
// comes from the part above what SetHeapSize granted: heap memory as far as the SVCs are concerned, and invisible to the guest's
// allocator, which owns [kHeapBase, granted) only.
static uint64_t ns2_own_block(uint64_t size, const char* nm) {
    if (!nxrt::mem::heap_exists()) {
        NXLOG_E("ns2", "root %s: no guest heap yet, cannot place a block of our own", nm);
        return 0;
    }
    size = (size + 0xffffull) & ~0xffffull;
    const uint64_t addr = nxrt::svc_heap_extend(size);
    if (!addr) {
        NXLOG_E("ns2", "root %s: the heap cannot grow by %llu MB (heap %llu MB of the %llu MB section)", nm,
                static_cast<unsigned long long>(size >> 20), static_cast<unsigned long long>(nxrt::mem::heap_granted() >> 20),
                static_cast<unsigned long long>(nxrt::mem::heap_reserved() >> 20));
        return 0;
    }
    return addr;
}

static void arm_ns2_mem_probe(uint64_t main_base) {
    static const bool probe = std::getenv("XC3_NS2_PROBE") != nullptr;
    static const uint64_t scale = [] {
        const char* v = std::getenv("XC3_NS2_SCALE");
        const uint64_t n = v ? std::strtoull(v, nullptr, 0) : 0;
        return n ? n : 1ull;
    }();
    static const bool root_set = std::getenv("XC3_NS2_ROOT") != nullptr || std::getenv("XC3_NS2_SIZE") != nullptr ||
                                 std::getenv("XC3_NS2_QUEST_SKIP") != nullptr;
    if (!probe && scale == 1 && !root_set) return;
    static std::atomic<int> shown{0};
    nxrt::hook_add_entry(main_base + 0x77ff84, [](Ctx* c, uint64_t, void*) -> int {
        char nm[48] = {};
        if (nxrt::mem::is_mapped(c->x[2], 1)) {
            for (int i = 0; i < 40; ++i) {
                const char ch = *reinterpret_cast<const char*>(static_cast<uintptr_t>(c->x[2] + i));
                if (!ch) break;
                nm[i] = ch;
            }
        }
        const uint64_t size = c->x[1];
        if (probe) std::memcpy(t_create_name, nm, sizeof t_create_name);
        if (probe && shown.fetch_add(1) < 200)
            NXLOG_I("ns2", "memmgr create %-14s 0x%llx = %llu KB (align 0x%llx)", nm, static_cast<unsigned long long>(size),
                    static_cast<unsigned long long>(size >> 10), static_cast<unsigned long long>(c->x[5]));
        // Scaling EVERY region overflows the arenas that are fixed blocks (GLIBTOP 478 MB lives in MLGRAHANDLE, 512 MB):
        // XC3_NS2_SCALE_NAMES picks the regions to grow. The nested ones must grow together (GfMenu is the parent of
        // MenuResource, HANDOVER 86: 0x500000 + 0x5500000 = 0x5A00000 exactly), and their sum has to stay inside MLSYSHANDLE.
        const uint64_t abs = ns2_env_bytes("XC3_NS2_SIZE", nm);
        if (abs) {
            if (abs != size) NXLOG_W("ns2", "region %-14s %llu MB -> %llu MB (XC3_NS2_SIZE)", nm,
                                     static_cast<unsigned long long>(size >> 20), static_cast<unsigned long long>(abs >> 20));
            c->x[1] = abs;
        } else if (scale > 1 && size > 0 && size < 0x40000000ull && ns2_scale_name(nm)) {
            c->x[1] = size * scale;
        }
        return 0;
    }, nullptr);
    // The other two overloads: create(char const* name) and create(void* block, size, name, bool). The second one takes a fixed
    // memory block, which is how the root region is usually made; it is scaled too, so the children have room.
    nxrt::hook_add_entry(main_base + 0x77f770, [](Ctx* c, uint64_t, void*) -> int {
        char nm[48] = {};
        if (nxrt::mem::is_mapped(c->x[0], 1)) {
            for (int i = 0; i < 40; ++i) {
                const char ch = *reinterpret_cast<const char*>(static_cast<uintptr_t>(c->x[0] + i));
                if (!ch) break;
                nm[i] = ch;
            }
        }
        if (probe) NXLOG_I("ns2", "memmgr create(name) %s", nm);
        return 0;
    }, nullptr);
    nxrt::hook_add_entry(main_base + 0x77fc6c, [](Ctx* c, uint64_t, void*) -> int {
        char nm[48] = {};
        if (nxrt::mem::is_mapped(c->x[2], 1)) {
            for (int i = 0; i < 40; ++i) {
                const char ch = *reinterpret_cast<const char*>(static_cast<uintptr_t>(c->x[2] + i));
                if (!ch) break;
                nm[i] = ch;
            }
        }
        const uint64_t size = c->x[1];
        if (probe) NXLOG_I("ns2", "memmgr create(block) %-14s ptr=0x%llx size=0x%llx = %llu KB", nm,
                           static_cast<unsigned long long>(c->x[0]), static_cast<unsigned long long>(size),
                           static_cast<unsigned long long>(size >> 10));
        // Root arenas: replace (block, size) with a block of our own. Scaling the size in place cannot work here - the blocks are
        // adjacent, so a bigger one runs into its neighbour (HANDOVER 84.3). XC3_NS2_ROOT names the absolute size,
        // XC3_NS2_SCALE * SCALE_NAMES still multiplies (which is how the children are grown: AssetMain x2 needs MLSYSHANDLE x2).
        uint64_t want = ns2_env_bytes("XC3_NS2_ROOT", nm);
        if (!want && scale > 1 && ns2_scale_name(nm)) want = size * scale;
        if (want > size) {
            const uint64_t blk = ns2_own_block(want, nm);
            if (blk) {
                NXLOG_W("ns2", "root %-12s block 0x%llx (%llu MB) -> own block 0x%llx (%llu MB)", nm,
                        static_cast<unsigned long long>(c->x[0]), static_cast<unsigned long long>(size >> 20),
                        static_cast<unsigned long long>(blk), static_cast<unsigned long long>(want >> 20));
                c->x[0] = blk;
                c->x[1] = want;
            } else {
                NXLOG_W("ns2", "root %-12s keeps the game's block of %llu MB (no own block)", nm,
                        static_cast<unsigned long long>(size >> 20));
            }
        } else if (scale > 1 && size > 0 && size < 0x40000000ull && ns2_scale_name(nm)) {
            c->x[1] = size * scale;
        }
        return 0;
    }, nullptr);
    // Which region a big allocation goes to: allocate(ALLOC_HANDLE handle, size, align, bool, name, line) at main+0x781798
    // (an entry site already). Handles are handed out in creation order, so the Nth create in the log is handle N.
    static std::atomic<int> alloc_logs{0};
    nxrt::hook_add_entry(main_base + 0x781798, [](Ctx* c, uint64_t, void*) -> int {
        const uint64_t size = c->x[1];
        if (size >= 0x100000ull && alloc_logs.fetch_add(1) < 200) {
            char nm[32] = {};
            if (nxrt::mem::is_mapped(c->x[4], 1)) {
                for (int i = 0; i < 24; ++i) {
                    const char ch = *reinterpret_cast<const char*>(static_cast<uintptr_t>(c->x[4] + i));
                    if (!ch) break;
                    nm[i] = ch;
                }
            }
            NXLOG_I("ns2", "alloc h=%u size=%llu KB (%s)", static_cast<unsigned>(c->x[0]),
                    static_cast<unsigned long long>(size >> 10), nm);
        }
        return 0;
    }, nullptr);
    // The return of create (main+0x7802e4, the function's only ret): x0 is the handle the new region got. Pairing it with the name
    // the entry hook saved says which region an allocation handle belongs to (the handles are opaque tokens, not indices).
    nxrt::hook_add_mid(main_base + 0x7802e4, [](Ctx* c, uint64_t, void*) -> int {
        if (probe && t_create_name[0])
            NXLOG_I("ns2", "create ret %-14s -> handle 0x%x (%u)", t_create_name, static_cast<unsigned>(c->x[0]),
                    static_cast<unsigned>(c->x[0]));
        return 0;
    }, nullptr);
    // The NS2 dev build cannot hold 3.0.0's order-quest list: gf::GfQuestManager::reqistLinkQuest (main+0x36e594) pushes into a
    // mm::fixed_vector of capacity 16 (entries 0x48 bytes at this+0x4380000, count at this+0x8B80000) and asserts
    // "size() < capacity()" (mm_mtl/fixed_vector.h:227) on the 17th. pkg7's quest data has more than 16 that pass the filters;
    // the same program on pkg0 data never asserts (measured: 40 s clean), so this is the dev build being older than the data, the
    // same wall as HANDOVER 79 (btl WpnType) and 87.18 (sound/*.pck). XC3_NS2_QUEST_SKIP=1 skips the registration once the vector
    // is full instead of aborting - a diagnostic that lets the title applet finish so the NS2 UI/audio/input can be looked at, at
    // the cost of a truncated order-quest list. Every lifted function has an entry hook, so no re-lift is needed.
    if (std::getenv("XC3_NS2_QUEST_SKIP")) {
        static std::atomic<int> skipped{0};
        nxrt::hook_add_entry(main_base + 0x36e594, [](Ctx* c, uint64_t, void*) -> int {
            const uint64_t count_at = c->x[0] + 0x8B80000ull;   // movz 0x40000 + movk 0x8b8: movk replaces bits 31..16
            uint64_t n = 0;
            const bool mapped = nxrt::mem::is_mapped(count_at, 8);
            if (mapped) std::memcpy(&n, reinterpret_cast<const void*>(static_cast<uintptr_t>(count_at)), 8);
            static std::atomic<int> calls{0};
            const int call = calls.fetch_add(1);
            if (call < 4)
                NXLOG_I("ns2", "reqistLinkQuest #%d this=0x%llx id=0x%llx mapped=%d n=0x%llx", call,
                        static_cast<unsigned long long>(c->x[0]), static_cast<unsigned long long>(c->x[1]), mapped ? 1 : 0,
                        static_cast<unsigned long long>(n));
            // With pkg7's data the field holds 0x24924924924900ff (the 0x2492 fill pattern with 255 in the low bits); with pkg0
            // data the same address reads 0. Clearing it to 0 only moves the assert 1.7 ms later (the entry's own 16-slot inner
            // vector is uninitialised too), so the diagnostic skips the registrations outright.
            if (n < 16) return 0;                                    // room left: let the game register it
            if (skipped.fetch_add(1) == 0)
                NXLOG_W("ns2", "quest list full (%llu entries): skipping further registrations (XC3_NS2_QUEST_SKIP)", static_cast<unsigned long long>(n));
            return 1;                                                // handled: the function returns without pushing
        }, nullptr);
        NXLOG_W("ns2", "quest registration guard armed at main+0x36e594 (XC3_NS2_QUEST_SKIP)");
    }
    NXLOG_W("ns2", "memory probe armed at mtl::MemManager::create (scale %llu, probe %d, root %s)",
            static_cast<unsigned long long>(scale), probe ? 1 : 0, root_set ? std::getenv("XC3_NS2_ROOT") : "-");
}

// The release split (upstream's fefw_rt.dll / fefw_stub.cpp): the runtime and this boot code live in a DLL and
// the player's exe only hands it the process. Built with XC3_RT_DLL the entry is exported under a C name so the
// stub can find it; without the define this is still the exe entry it always was.
// One black frame; the overlay draws the shader screen on top.
static void present_progress_frame(nxrt::gfx::Renderer& renderer) {
    nxrt::gfx::FrameInfo frame;
    const bool began = renderer.begin_frame(&frame);
    if (!began) return;
    VkRenderingAttachmentInfo target = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    target.imageView = frame.view;
    target.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    target.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    target.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo pass = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    pass.renderArea = {{0, 0}, frame.extent};
    pass.layerCount = 1;
    pass.colorAttachmentCount = 1;
    pass.pColorAttachments = &target;
    vkCmdBeginRendering(frame.cmd, &pass);
    vkCmdEndRendering(frame.cmd);
    renderer.end_frame();
}

// The screen of both preparation steps: one progress, one clock.
class PrepareScreen {
public:
    // `done` and `total` count the work of both steps. Nothing is shown in the first moments: a few pipelines are ready before a picture is of use.
    void update(nxrt::gfx::Renderer& renderer, uint64_t done, uint64_t total) {
        const auto now = Clock::now();
        if (marks_.empty()) started_ = now;
        marks_.push_back({now, done});
        while (marks_.size() > 2 && now - marks_[1].at >= std::chrono::seconds(15)) marks_.pop_front();
        if (!is_shown_ && now - started_ < std::chrono::milliseconds(400)) return;
        is_shown_ = true;
        total_ = total;
        show(renderer, done, get_seconds_left(done, total), 0);
    }

    // The flash at the end.
    void finish(nxrt::gfx::Renderer& renderer) {
        const auto ended = Clock::now();
        for (double end = 0; is_shown_ && end < 2.8; end = seconds_since(ended)) {
            nxrt::diag_progress();
            nxrt::platform::pump_events(false, 0);
            if (nxrt::platform::quit_requested()) break;
            show(renderer, total_, 0, end);
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
        nxrt::gfx::hide_shader_screen();
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Mark {
        Clock::time_point at;
        uint64_t done;
    };
    static double seconds_since(Clock::time_point from) { return std::chrono::duration<double>(Clock::now() - from).count(); }

    // From the speed of the last 15 seconds: the first shaders are much cheaper than the later ones.
    double get_seconds_left(uint64_t done, uint64_t total) const {
        const double seconds = std::chrono::duration<double>(marks_.back().at - marks_.front().at).count();
        const uint64_t made = done > marks_.front().done ? done - marks_.front().done : 0;
        if (seconds < 3.0 || made == 0 || done > total) return -1.0;
        return static_cast<double>(total - done) * seconds / static_cast<double>(made);
    }

    void show(nxrt::gfx::Renderer& renderer, uint64_t done, double seconds_left, double end) {
        nxrt::gfx::show_shader_screen({done, total_, seconds_left, seconds_since(started_), end});
        present_progress_frame(renderer);
    }

    std::deque<Mark> marks_;
    Clock::time_point started_;
    uint64_t total_ = 0;
    bool is_shown_ = false;
};

// Before the game starts: every recorded pipeline the cache file lacks (first start, new driver). In the game the same work takes minutes on a
// few threads, and what is not ready is missing from the picture. `done_before`: programs run_shader_prepare has just done, so both steps share
// one bar. False: the player closed the window.
static bool run_pipeline_prepare(nxrt::gfx::Device& device, nxrt::gfx::Renderer& renderer, PrepareScreen& screen, uint64_t done_before) {
    nxrt::nvn::PipelinePrepareResult result;
    if (nxrt::config_get_bool("nvn", "prewarm_before_start", true)) {
        const uint64_t recorded = nxrt::nvn::recorded_pipelines();
        result = nxrt::nvn::prepare_pipelines([&](uint64_t done, uint64_t total) {
            nxrt::diag_progress();
            nxrt::platform::pump_events(false, 0);
            if (nxrt::platform::quit_requested()) return false;
            const uint64_t before = done_before + (std::max)(recorded, total) - total;      // with those of an earlier start that was stopped
            screen.update(renderer, before + done, before + total);
            return true;
        });
    }
    if (!result.cancelled) screen.finish(renderer);
    device.wait_idle();
    if (result.total)
        NXLOG_I("xc3", "pipelines before the start: %llu of %llu compiled (%llu failed) on %d threads in %.1f s%s", static_cast<unsigned long long>(result.built),
                static_cast<unsigned long long>(result.total), static_cast<unsigned long long>(result.failed), result.threads, result.seconds,
                result.cancelled ? ", stopped: the window was closed" : "");
    return !result.cancelled && !nxrt::platform::quit_requested();
}

static bool run_shader_prepare(nxrt::gfx::Device& device, nxrt::gfx::Renderer& renderer, bool interactive, bool force, const std::string& programs_file,
                               PrepareScreen* screen = nullptr, bool* cancelled = nullptr, uint64_t* programs_done = nullptr) {
    if (cancelled) *cancelled = false;
    nxrt::nvn::ShaderPrepareOptions o;
    o.programs_file = programs_file;
    o.only_if_needed = !force;
    o.force = force;

    std::atomic<uint64_t> done{0}, total{0};
    std::atomic<bool> stop{false}, finished{false};
    std::mutex mu;
    std::condition_variable cv;
    bool ok = false;
    nxrt::nvn::ShaderPrepareResult res;

    auto run_body = [&] {
        std::atomic<uint64_t> next_log{1000};
        o.progress = [&](uint64_t d, uint64_t t) -> bool {
            done.store(d, std::memory_order_relaxed);
            total.store(t, std::memory_order_relaxed);
            nxrt::diag_progress();
            uint64_t m = next_log.load(std::memory_order_relaxed);
            if ((d >= m || (t > 0 && d == t)) && next_log.compare_exchange_strong(m, d + 1000, std::memory_order_relaxed)) {
                NXLOG_I("xc3", "shader prepare: %llu / %llu programs", static_cast<unsigned long long>(d),
                        static_cast<unsigned long long>(t));
                if (!interactive) {
                    std::fprintf(stderr, "shader prepare: %llu / %llu\n", static_cast<unsigned long long>(d),
                                 static_cast<unsigned long long>(t));
                }
            }
            return !stop.load(std::memory_order_relaxed);
        };
        ok = nxrt::nvn::prepare_shaders(o, &res);
        {
            std::lock_guard<std::mutex> lk(mu);
            finished.store(true, std::memory_order_release);
        }
        cv.notify_all();
    };

    if (!interactive) {
        run_body();
    } else {
        nxrt::gfx::Overlay::Context context;
        context.device = &device;
        context.renderer = &renderer;
        const std::unique_ptr<nxrt::gfx::Overlay> overlay = nxrt::gfx::Overlay::create(context);
        if (overlay) overlay->install_on_renderer();
        std::thread worker(run_body);
        const bool is_first_of_two = nxrt::config_get_bool("nvn", "prewarm_before_start", true) && nxrt::config_get_bool("nvn", "prewarm", true);
        const uint64_t after = is_first_of_two ? nxrt::nvn::recorded_pipelines() : 0;   // run_pipeline_prepare follows, in the same bar
        {
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for(lk, std::chrono::milliseconds(5), [&] { return finished.load(std::memory_order_acquire); });
        }
        while (!finished.load(std::memory_order_acquire)) {
            nxrt::diag_progress();
            nxrt::platform::pump_events(false, 0);
            if (nxrt::platform::quit_requested()) stop.store(true, std::memory_order_relaxed);
            const uint64_t d = done.load(std::memory_order_relaxed);
            const uint64_t t = total.load(std::memory_order_relaxed);
            if (t) screen->update(renderer, d, t + after);
            std::unique_lock<std::mutex> lk(mu);
            cv.wait_for(lk, std::chrono::milliseconds(8), [&] { return finished.load(std::memory_order_acquire); });
        }
        worker.join();
        nxrt::gfx::hide_shader_screen();
        device.wait_idle();
        renderer.set_overlay_hook({});
    }

    if (cancelled) *cancelled = res.cancelled;
    if (programs_done && !res.already_ready) *programs_done = res.programs;
    if (!ok) {
        if (interactive && res.error.rfind("cannot open ", 0) == 0) {
            NXLOG_I("xc3", "shader prepare: skipped (%s)", res.error.c_str());
            return true;
        }
        NXLOG_W("xc3", "shader prepare failed: %s", res.error.c_str());
        if (!interactive) std::fprintf(stderr, "shader prepare failed: %s\n", res.error.c_str());
        return false;
    }
    if (res.already_ready) {
        NXLOG_I("xc3", "shader prepare: cache already up to date (%llu programs)",
                static_cast<unsigned long long>(res.programs));
        if (!interactive) {
            std::fprintf(stderr, "shader prepare: already ready (%llu programs)\n",
                         static_cast<unsigned long long>(res.programs));
        }
    } else {
        NXLOG_I("xc3", "shader prepare: %s (%llu/%llu prepared, %llu parts, %.2f s)",
                res.cancelled ? "cancelled" : "done", static_cast<unsigned long long>(res.prepared),
                static_cast<unsigned long long>(res.programs), static_cast<unsigned long long>(res.parts), res.seconds);
        if (!interactive) {
            std::fprintf(stderr, "shader prepare: %llu/%llu prepared, %llu missing, %llu failed, %llu parts in %.2f s\n",
                         static_cast<unsigned long long>(res.prepared), static_cast<unsigned long long>(res.programs),
                         static_cast<unsigned long long>(res.missing_shaders), static_cast<unsigned long long>(res.failed),
                         static_cast<unsigned long long>(res.parts), res.seconds);
        }
    }
    return !res.cancelled && res.failed == 0;
}

// A save written by the Switch 1 version (header format 9 or 10) is read in place: the game upgrades a save only when it
// *writes* one, which happens when the game is saved, never at boot. Its Event Theater then waits forever on "Loading..."
// for replay data that only a save written by this version carries (2026-12-12: a 100% Switch 1 save in the slot the
// title loads stalled the theater, while the same save re-saved once in game played; the runtime, the ini and the mods
// were all innocent). Say it at start-up instead of letting a player meet an endless spinner.
static void warn_legacy_saves() {
    namespace stdfs = std::filesystem;
    std::error_code ec;
    const stdfs::path base = stdfs::u8path(nxrt::services::save_dir());
    if (!stdfs::is_directory(base, ec)) return;
    // Account saves live in <save_dir>/account/<id>/; older layouts put <id>/ directly under <save_dir>.
    std::vector<stdfs::path> dirs;
    const stdfs::path account = base / "account";
    if (stdfs::is_directory(account, ec))
        for (const auto& de : stdfs::directory_iterator(account, ec))
            if (de.is_directory(ec)) dirs.push_back(de.path());
    for (const auto& de : stdfs::directory_iterator(base, ec))
        if (de.is_directory(ec) && de.path().filename() != "account") dirs.push_back(de.path());
    unsigned warned = 0;
    for (const stdfs::path& dir : dirs) {
        for (const auto& de : stdfs::directory_iterator(dir, ec)) {
            const std::string name = de.path().filename().string();
            if (name.size() < 12 || name.compare(0, 7, "bf3game") != 0 || name.compare(name.size() - 4, 4, ".sav") != 0) continue;
            std::FILE* f = std::fopen(de.path().string().c_str(), "rb");
            if (!f) continue;
            unsigned char h[8] = {};
            const size_t got = std::fread(h, 1, sizeof h, f);
            std::fclose(f);
            if (got != sizeof h) continue;
            // "6afa68b3" on disk, then the format as a little-endian u32.
            const bool magic = h[0] == 0x6a && h[1] == 0xfa && h[2] == 0x68 && h[3] == 0xb3;
            const uint32_t version = h[4] | (h[5] << 8) | (h[6] << 16) | (uint32_t(h[7]) << 24);
            if (!magic || version >= 11) continue;
            NXLOG_W("xc3", "save %s is format %u (written by the Switch 1 version). The game reads it in place and only "
                    "upgrades a save when it writes one, and the Event Theater of a save this version has not written yet "
                    "can wait on \"Loading...\" forever. Load that slot in game and save once to upgrade it",
                    de.path().filename().string().c_str(), version);
            if (++warned >= 6) return;
        }
    }
}

#ifdef XC3_RT_DLL
// The exe half (xc3_stub.cpp) carries the lifted game code and this DLL carries the runtime, so a pair from two builds
// crashes inside the guest with a break and no explanation (issue #71: a v0.2.7-10-g8105737-dirty exe beside a newer
// xc3_rt.dll). Both are compiled with the same XC3_BUILD_STAMP, so the stub can compare them exactly and refuse.
extern "C" __declspec(dllexport) const char* xc3_rt_build_stamp() { return XC3_BUILD_STAMP; }

extern "C" __declspec(dllexport) int xc3_rt_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
    std::string exefs;
    std::string link = "host";
    std::string entry_mode = "rtld";
    std::string programs_file;
    bool prepare_only = false;
    bool force_prepare = false;
    uint64_t addr_override = 0;
    const char *logp = "xc3_boot.log";
    for (int i = 1; i < argc; i++) {
        auto arg = [&](const char *n) { return !std::strcmp(argv[i], n) && i + 1 < argc; };
        if (arg("--exefs")) exefs = argv[++i];
        else if (arg("--link")) link = argv[++i];
        else if (arg("--log")) logp = argv[++i];
        else if (arg("--gfx")) ++i;   // parsed again below (window | headless)
        else if (arg("--entry")) entry_mode = argv[++i];
        else if (arg("--addr")) addr_override = std::strtoull(argv[++i], nullptr, 0);
        else if (!std::strcmp(argv[i], "--prepare-shaders")) prepare_only = true;
        else if (!std::strcmp(argv[i], "--force-prepare")) force_prepare = true;
        else if (arg("--programs")) programs_file = argv[++i];
        else die("usage: xc3_boot --exefs DIR [--link host|rtld] [--gfx window|headless] [--prepare-shaders] [--log FILE]");
    }
    if (!prepare_only && exefs.empty()) die("--exefs is required: point it at the ExeFS you dumped from your own copy");
    if (!exefs.empty() && exefs.back() == '\\') exefs.pop_back();

    // The game boundary: the core facts plus the factory bindings above, so play mode's binding engine has something to
    // apply. Before nxrt::init reads the title facts.
    nxrt::game::set_current(&xc3_game_info());

    nxrt::InitOptions opt;
    opt.log_path = logp;
    if (!nxrt::init(opt)) die("runtime start-up failed (address-space layout)");
    warn_legacy_saves();
    // Load play settings BEFORE creating the window, Vulkan device/renderer and NVN back end (nxrt/play.h start-up order),
    // so controls.ini's HDR, low latency, keep_aspect, ASTC quality and windowed size all take effect at boot.
    nxrt::play::load();
    const nxrt::play::DisplayConfig play_disp = nxrt::play::display();
    // ---- graphics: window (default) or headless; the NVN back end replays the game's command lists on Vulkan ----
    const char* gfxmode = "window";
    for (int i = 1; i < argc; i++)
        if (!std::strcmp(argv[i], "--gfx") && i + 1 < argc) gfxmode = argv[++i];
    const bool headless = prepare_only || !std::strcmp(gfxmode, "headless");
    std::unique_ptr<nxrt::gfx::Device> gfx_device;
    std::unique_ptr<nxrt::gfx::Renderer> gfx_renderer;
    nxrt::nvn::install();
    bool start_borderless = false;
    bool start_exclusive = false;
    if (!headless) {
        nxrt::platform::init();
        nxrt::platform::WindowDesc wd;
        wd.title = nxrt::game::info().title;
        start_borderless = (play_disp.window_mode == "borderless");
        start_exclusive = (play_disp.window_mode == "exclusive");
        const bool start_fullscreen = start_borderless || start_exclusive;
        int win_w = static_cast<int>(nxrt::config_get_int("gfx", "window_width", 0));
        int win_h = static_cast<int>(nxrt::config_get_int("gfx", "window_height", 0));
        const char* size_src = "[gfx] window_width/height";
        if (!start_fullscreen && (win_w <= 0 || win_h <= 0) && play_disp.width >= 320 && play_disp.height >= 240) {
            win_w = play_disp.width;
            win_h = play_disp.height;
            size_src = "controls.ini";
        }
        if (start_fullscreen || win_w <= 0 || win_h <= 0) {
            win_w = ::GetSystemMetrics(SM_CXSCREEN);
            win_h = ::GetSystemMetrics(SM_CYSCREEN);
            if (win_w < 320 || win_h < 240) { win_w = 1280; win_h = 720; }   // no desktop mode to ask (session 0)
            // Cap default windowed size at 1440p preserving aspect ratio so 4K desktops stay sharp without blowing VRAM at first boot.
            if (!start_fullscreen && win_h > 1440) {
                win_w = (std::max)(320, static_cast<int>(static_cast<long long>(win_w) * 1440 / win_h));
                win_h = 1440;
            }
            size_src = "auto display";
        }
        wd.width = win_w;
        wd.height = win_h;
        g_boot_win_w = win_w;
        g_boot_win_h = win_h;
        NXLOG_I("boot", "window %dx%d (%s, %s)", win_w, win_h, play_disp.window_mode.c_str(), size_src);
        if (!nxrt::platform::create_window(wd)) die("cannot create the window");
        // Paint the window background black immediately and apply a custom local .ico (if present) for the
        // taskbar, Alt+Tab switcher and title bar before entering fullscreen and creating the swapchain.
        if (HWND hwnd = static_cast<HWND>(nxrt::platform::native_hwnd())) {
            ::SetClassLongPtrW(hwnd, GCLP_HBRBACKGROUND, reinterpret_cast<LONG_PTR>(::GetStockObject(BLACK_BRUSH)));
            const int big_cx = ::GetSystemMetrics(SM_CXICON);
            const int big_cy = ::GetSystemMetrics(SM_CYICON);
            const int sm_cx = ::GetSystemMetrics(SM_CXSMICON);
            const int sm_cy = ::GetSystemMetrics(SM_CYSMICON);
            HINSTANCE hInst = ::GetModuleHandleW(nullptr);
            HICON hBig = static_cast<HICON>(::LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, big_cx, big_cy, LR_DEFAULTCOLOR));
            HICON hSm = static_cast<HICON>(::LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, sm_cx, sm_cy, LR_DEFAULTCOLOR));
            std::string icon_src = (hBig || hSm) ? "embedded PE resource #1" : "";
            if (!hBig && !hSm) {
                static const char* kIconNames[] = {"xc3_icon.ico", "mythra_ns2_301.ico", "mythra_icon.ico"};
                char exe_path[MAX_PATH] = {};
                std::string exe_dir;
                if (::GetModuleFileNameA(nullptr, exe_path, MAX_PATH) > 0) {
                    exe_dir = exe_path;
                    const size_t sl = exe_dir.find_last_of("\\/");
                    if (sl != std::string::npos) exe_dir.resize(sl + 1);
                    else exe_dir.clear();
                }
                for (const char* nm : kIconNames) {
                    if (file_exists(nm)) { icon_src = nm; break; }
                    if (!exe_dir.empty() && file_exists(exe_dir + nm)) { icon_src = exe_dir + nm; break; }
                }
                if (!icon_src.empty()) {
                    hBig = static_cast<HICON>(::LoadImageA(nullptr, icon_src.c_str(), IMAGE_ICON, big_cx, big_cy, LR_LOADFROMFILE));
                    hSm = static_cast<HICON>(::LoadImageA(nullptr, icon_src.c_str(), IMAGE_ICON, sm_cx, sm_cy, LR_LOADFROMFILE));
                }
            }
            if (hBig) {
                ::SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hBig));
                ::SetClassLongPtrW(hwnd, GCLP_HICON, reinterpret_cast<LONG_PTR>(hBig));
            }
            if (hSm) {
                ::SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hSm));
                ::SetClassLongPtrW(hwnd, GCLP_HICONSM, reinterpret_cast<LONG_PTR>(hSm));
            }
            if (!icon_src.empty()) {
                NXLOG_I("boot", "window icon loaded from %s", icon_src.c_str());
            }
            if (HDC hdc = ::GetDC(hwnd)) {
                RECT rc{};
                ::GetClientRect(hwnd, &rc);
                ::FillRect(hdc, &rc, static_cast<HBRUSH>(::GetStockObject(BLACK_BRUSH)));
                ::ReleaseDC(hwnd, hdc);
            }
        }
    } else {
        const int hw = static_cast<int>(nxrt::config_get_int("gfx", "window_width", 0));
        const int hh = static_cast<int>(nxrt::config_get_int("gfx", "window_height", 0));
        if (hw >= 1280 && hh >= 720) {
            g_boot_win_w = hw;
            g_boot_win_h = hh;
        }
    }
    {
        std::string err;
        nxrt::gfx::DeviceDesc dd;
        dd.headless = headless ? 1 : 0;
        gfx_device = nxrt::gfx::Device::create(dd, &err);
        if (!gfx_device) die("graphics device: %s", err.c_str());
        nxrt::gfx::RendererDesc rd;
        rd.headless_width = std::max<int32_t>(1280, g_boot_win_w);
        rd.headless_height = std::max<int32_t>(720, g_boot_win_h);
        gfx_renderer = nxrt::gfx::Renderer::create(*gfx_device, rd, &err);
        if (!gfx_renderer) die("renderer: %s", err.c_str());
        // Enter borderless/exclusive fullscreen only after the Vulkan device and initial swapchain exist so Windows
        // display/driver hooks cannot deadlock on an un-pumped borderless HWND before Vulkan enumeration (issue #18).
        if (!headless) {
            if (start_borderless) nxrt::platform::set_fullscreen(nxrt::platform::FullscreenMode::Borderless);
            else if (start_exclusive) nxrt::platform::set_fullscreen(nxrt::platform::FullscreenMode::Exclusive);
        }
        g_renderer = gfx_renderer.get();   // the F12 hotkey writes the next presented frame through it
        // Use play mode's shared FrameLimiter so the F1 overlay, corner FPS counter, present-mode switches and
        // arm_frame_rate all observe the same presented frames.
        nxrt::FrameLimiter *frame_limiter = nxrt::play::limiter();
        g_frame_limiter = frame_limiter;
        const Xc3RenderIntent ri = resolve_xc3_render_intent();
        if (ri.mode > 0 && xc3_main_sites_enabled() && !nxrt::config_has("gfx", "render_scale") && !nxrt::config_has("gfx", "output_scale")) {
            nxrt::gfx::tuning().game_handles_render_quality.store(true, std::memory_order_relaxed);
        }
        nxrt::nvn::BackendDesc bd;
        bd.device = gfx_device.get();
        bd.renderer = gfx_renderer.get();
        bd.limiter = frame_limiter;
        bd.keep_aspect = play_disp.keep_aspect;
        if (!nxrt::nvn::install_backend(bd)) die("NVN back end failed to start (see the log)");
        if (prepare_only) {
            const bool ok = run_shader_prepare(*gfx_device, *gfx_renderer, false, force_prepare, programs_file);
            nxrt::nvn::shutdown_backend();
            gfx_renderer.reset();
            gfx_device.reset();
            nxrt::shutdown();
            return ok ? 0 : 1;
        }
        PrepareScreen prepare_screen;
        uint64_t programs_done = 0;
        if (!headless && nxrt::config_get_bool("nvn", "auto_prepare", true)) {
            bool prep_cancelled = false;
            run_shader_prepare(*gfx_device, *gfx_renderer, true, force_prepare, programs_file, &prepare_screen, &prep_cancelled, &programs_done);
            if (prep_cancelled || nxrt::platform::quit_requested()) {
                nxrt::nvn::shutdown_backend();
                gfx_renderer.reset();
                gfx_device.reset();
                if (!headless) nxrt::platform::shutdown();
                nxrt::shutdown();
                return 0;
            }
        }
        nxrt::play::StartOptions po;
        po.device = gfx_device.get();
        po.renderer = gfx_renderer.get();
        po.window = !headless;
        po.overlay = !headless;
        // The external boundary is ticked by an XC3 main hook (arm_frame_boundary); without it play mode keeps its own clock.
        po.external_frame_boundary = nxrt::config_get_bool("xc3", "frame_boundary", true);
        nxrt::play::start(po);
        // after play::start: some shaders depend on the player's settings (HDR, deband)
        if (!headless && !run_pipeline_prepare(*gfx_device, *gfx_renderer, prepare_screen, programs_done)) {
            nxrt::log_flush();
            std::_Exit(0);   // as when the window is closed in the game
        }
        if (!headless) {
            xc3::nav::init(kMainBase);
            xc3::prompts::set_main_base(kMainBase);
            xc3::voice::init(kMainBase);
            nxrt::play::set_hud_callback([](const nxrt::gfx::HudCanvas& c) {
                xc3::nav::draw(c);
                xc3::voice::draw(c);
                xc3::party::draw_overlay(c);
                xc3::prompts::tick();
            });
            nxrt::play::set_picker(xc3::nav::make_picker_callbacks());
            // F1 > Overlay > Controller Shortcuts: the two 3D navigation chords (LiveInput re-reads them live)
            static const nxrt::play::PadChordSetting kNavChords[] = {
                {"nav_pad_picker", "xc3", "nav_pad_picker", "zl+rstick", "3D 导航目标选择", "3D Navigation Target",
                 "打开 / 关闭 3D 导航目标列表 (键盘 F4)。默认 ZL + R3 也是游戏自带的视角复位，可在此换成其他组合。",
                 "Opens or closes the 3D Navigation Target list (F4 on the keyboard). The default ZL + R3 is also the game's own "
                 "camera reset; pick another chord here if it gets in the way."},
                {"nav_pad_toggle", "xc3", "nav_pad_toggle", "zl+lstick", "3D 导航开关", "3D Navigation on / off",
                 "开关 3D 导航指引 (键盘 F3)。", "Turns the 3D navigation guide on or off (F3 on the keyboard)."},
            };
            static const nxrt::play::PadChordToggle kNavHold = {
                "nav_pad_hold", "xc3", "nav_pad_hold", true, "长按触发", "Hold to trigger",
                "开启时需按住组合约 0.45 秒才会触发；短按会原样交给游戏 (例如 ZL + R3 视角复位)。",
                "On: hold the chord for about 0.45 s to trigger it, and a short press goes to the game as usual (e.g. ZL + R3 "
                "camera reset). Off: the chord triggers on the press."};
            nxrt::play::set_pad_chord_settings(kNavChords, 2, &kNavHold);
        }
    }
    // Input: the hid service reads this source every 5 ms. It is live (keyboard + first gamepad, see LiveInput above)
    // and carries the scripted XC3_PRESS presses on top, so a run can be driven by a script, by a human, or both.
    // Must be set after play::start, which installs its own source.
    auto input_src = std::make_shared<LiveInput>();
    {
        nxrt::hid::InputSnapshot snap{};
        snap.npad[0].connected = true;
        snap.npad[0].style = nxrt::hid::NpadStyle::FullKey;
        snap.npad[9].connected = true;                     // handheld slot: keep it a valid pad too
        snap.npad[9].style = nxrt::hid::NpadStyle::Handheld;
        input_src->set(snap);
        route::g_route_t0 = std::chrono::steady_clock::now();   // the origin XC3_ROUTE_OUT and XC3_ROUTE share
        nxrt::hid::set_input_source(input_src);
        std::fprintf(stderr,
                     "input: live keyboard/gamepad on (WASD or arrows = move, IJKL = camera, Space/Enter = A, "
                     "Backspace/Esc = B, U = X, O = Y, Q = L, E = R, 1/2 = ZL/ZR, Tab or + = PLUS, - = MINUS, "
                     "Shift/Ctrl = stick clicks, F12 = screenshot into shots_manual\\\\); XC3_NO_INPUT=1 turns it off\n");
    }
    if (const char* press = std::getenv("XC3_PRESS")) {
        std::shared_ptr<nxrt::hid::ManualInputSource> src = input_src;   // presses land in the live source too
        std::thread([src, spec = std::string(press)] {
            // A button press at <t> is held 120 ms. A stick deflection (RSU/RSD/RSL/RSR/LSU/...) takes "<t>+<seconds>": held that
            // long and then centred. Without a window focus nothing can be driven by the keyboard, so this is how a run tilts the
            // camera on its own (a bug that only shows at a camera angle has to be reproducible in a scripted run).
            struct Ev { uint64_t at_ms; uint64_t btn; int stick; int32_t x, y; double hold_ms; };
            std::vector<Ev> evs;
            size_t i = 0;
            while (i < spec.size()) {
                size_t j = spec.find_first_of(",; ", i);
                if (j == std::string::npos) j = spec.size();
                std::string item = spec.substr(i, j - i);
                i = j + 1;
                if (item.empty()) continue;
                const size_t at = item.find_first_of("@#");
                if (at == std::string::npos) continue;
                const std::string name = item.substr(0, at);
                const double when = std::atof(item.c_str() + at + 1);
                double hold = 0.12;
                if (const size_t plus = item.find('+', at); plus != std::string::npos) hold = std::atof(item.c_str() + plus + 1);
                const uint64_t ms = static_cast<uint64_t>(when * (item[at] == '@' ? 1000.0 : 16.0));
                uint64_t bit = ~0ull;
                int stick = -1;
                int32_t sx = 0, sy = 0;
                if (name == "RSU") { stick = 1; sy = 32767; }
                else if (name == "RSD") { stick = 1; sy = -32767; }
                else if (name == "RSL") { stick = 1; sx = -32767; }
                else if (name == "RSR") { stick = 1; sx = 32767; }
                else if (name == "LSU") { stick = 0; sy = 32767; }
                else if (name == "LSD") { stick = 0; sy = -32767; }
                else if (name == "LSL") { stick = 0; sx = -32767; }
                else if (name == "LSR") { stick = 0; sx = 32767; }
                else if (name == "A") bit = nxrt::hid::btn(nxrt::hid::kBtnA);
                else if (name == "B") bit = nxrt::hid::btn(nxrt::hid::kBtnB);
                else if (name == "X") bit = nxrt::hid::btn(nxrt::hid::kBtnX);
                else if (name == "Y") bit = nxrt::hid::btn(nxrt::hid::kBtnY);
                else if (name == "PLUS") bit = nxrt::hid::btn(nxrt::hid::kBtnPlus);
                else if (name == "MINUS") bit = nxrt::hid::btn(nxrt::hid::kBtnMinus);
                else if (name == "L") bit = nxrt::hid::btn(nxrt::hid::kBtnL);
                else if (name == "R") bit = nxrt::hid::btn(nxrt::hid::kBtnR);
                else if (name == "ZL") bit = nxrt::hid::btn(nxrt::hid::kBtnZL);
                else if (name == "ZR") bit = nxrt::hid::btn(nxrt::hid::kBtnZR);
                else if (name == "DPD") bit = nxrt::hid::btn(nxrt::hid::kBtnDown);
                else if (name == "DPU") bit = nxrt::hid::btn(nxrt::hid::kBtnUp);
                else if (name == "DPL") bit = nxrt::hid::btn(nxrt::hid::kBtnLeft);
                else if (name == "DPR") bit = nxrt::hid::btn(nxrt::hid::kBtnRight);
                if (bit != ~0ull) evs.push_back({ms, bit, -1, 0, 0, hold * 1000.0});
                else if (stick >= 0) evs.push_back({ms, 0, stick, sx, sy, hold * 1000.0});
            }
            std::sort(evs.begin(), evs.end(), [](const Ev& a, const Ev& b) { return a.at_ms < b.at_ms; });
            const auto start = std::chrono::steady_clock::now();
            for (const Ev& e : evs) {
                std::this_thread::sleep_until(start + std::chrono::milliseconds(e.at_ms));
                if (e.stick < 0) {
                    src->press(0, e.btn);
                    std::this_thread::sleep_for(std::chrono::milliseconds(120));
                    src->release(0, e.btn);
                    std::fprintf(stderr, "input: pressed button 0x%llx at %llu ms\n", (unsigned long long)e.btn,
                                 (unsigned long long)e.at_ms);
                } else {
                    src->stick(0, e.stick == 1, e.x, e.y);
                    std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(e.hold_ms)));
                    src->stick(0, e.stick == 1, 0, 0);
                    std::fprintf(stderr, "input: %s stick (%d,%d) held %.0f ms at %llu ms\n", e.stick == 1 ? "right" : "left",
                                 e.x, e.y, e.hold_ms, (unsigned long long)e.at_ms);
                }
            }
        }).detach();
        std::fprintf(stderr, "scripted input armed: %s\n", press);
    }
    if (const char *route = std::getenv("XC3_ROUTE")) {   // a recorded run replayed (tools/run/route.ps1)
        std::shared_ptr<nxrt::hid::ManualInputSource> src = input_src;
        route_start(src, route);
    }
    nxrt::config_set("boot", "link", link.c_str());
    // The guest rtld relocates the images itself; when we skip it (host link + direct entry) the host's relocation must stay.
    nxrt::config_set("boot", "guest_relinks", (link == "host" && entry_mode == "rtld" && !addr_override) ? "1" : "0");
    nxrt::config_set("process", "program_id", "0x010074F013262000");
    // The "Switch 2 Edition" runs the Switch 1 graphics stack (NVN 3.5.0, Maxwell shaders), so its GPU memory
    // keeps Tegra X1 GOB order: with the Switch 2 order every block-linear texture is scrambled (the 16^3 colour
    // LUT came out green and turned the whole scene cyan - HANDOVER section 15).
    nxrt::config_set("nvn", "gob_switch1", "1");
    // Pacing. The game steps its logic 30 times a second but presents as fast as the host runs (48.9 fps here), so an animated layer
    // (the cloud sea) is sampled at 30 Hz and shown at 48.9 Hz: the cadence never divides, and the eye reads that as judder. The
    // console paces such a title by its present interval; XC3 never asks for one, so [nvn] present_interval_hz switches the
    // pacing on (0 turns it off), and hold_present_rate() gives it the rate of [xc3] fps, at most 60 until the frame clock runs.
    if (!nxrt::config_has("nvn", "present_interval_hz")) nxrt::config_set("nvn", "present_interval_hz", "30");
    hold_present_rate((std::min)(read_wanted_fps(), kConsoleFps));
    // [system] language. Monolith dev_setting refuses the zh-Hans the host reports, so a language left to the host (empty or
    // "auto", which falls to controls.ini and then Windows) becomes American English. A language named in nxrt.ini or by
    // NXRT_SYSTEM_LANGUAGE stays: the launcher hands nxrt.ini's over as the env value, and a game started without the launcher
    // honours the ini too (Japanese for the Unburger mod, which reads bdat/ub in place of bdat/jp, issue #1).
    {
        std::string lang = nxrt::config_get_str("system", "language", "");
        lang.erase(0, lang.find_first_not_of(" \t"));
        lang.erase(lang.find_last_not_of(" \t") + 1);
        for (char& ch : lang) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (lang.empty() || lang == "auto") nxrt::config_set("system", "language", "AmericanEnglish");
    }
    // The game's own languages (an older launch.env listed American English, which crashes the Event Theater); env wins over config_set.
    _putenv_s("NXRT_TITLE_SUPPORTED_LANGUAGES", "Japanese,BritishEnglish,French,German,Italian,Spanish,Chinese,Taiwanese,Korean,SimplifiedChinese,TraditionalChinese");
    nxrt::config_set("system", "region", "USA");
    // F11 (see LiveInput) traces the next frame; with this default the trace also writes every sampled texture's prepared
    // bytes next to the render target dumps (texdump_f11\t<id>.bin/.txt/.raw), so a hands-on bug report carries its own
    // textures. NXRT_NVN_TRACE_DUMP_TEX overrides the folder; "off" / "-" / an empty value turns the texture dump off (a multi-frame
    // trace would otherwise write tens of thousands of images).
    if (const char *dump_env = std::getenv("NXRT_NVN_TRACE_DUMP_TEX")) {
        const bool off = !*dump_env || !std::strcmp(dump_env, "off") || !std::strcmp(dump_env, "-");
        if (off) nxrt::config_set("nvn", "trace_dump_tex", "");
    } else {
        nxrt::config_set("nvn", "trace_dump_tex", "texdump_f11");
    }

    // 1+2. map and register
    for (const ModEntry &g : module_table()) {
        const std::string path = exefs + "\\" + g.file;
        if (!file_exists(path)) die("module file not found: %s", path.c_str());
        nxrt::LoadOptions lo;
        lo.name = g.file;
        lo.base = g.nx->base;
        std::string err;
        nxrt::Module *m = nxrt::module_load_nso_file(path.c_str(), lo, &err);
        if (!m) die("cannot load %s: %s", path.c_str(), err.c_str());
        if (m->base() != g.nx->base) die("module %s mapped at 0x%llx, lifted for 0x%llx", g.file,
                                         static_cast<unsigned long long>(m->base()), static_cast<unsigned long long>(g.nx->base));
        const nxrt::RegResult r = nxrt::nxmodule_register(m, g.nx, *g.abi);
        if (!r.ok()) die("lifted module %s refused: %s", g.file, r.message.c_str());
        NXLOG_I("boot", "module %s at 0x%llx", g.file, static_cast<unsigned long long>(m->base()));
    }

    // In the DLL build the lifted modules come from the exe, so ask the table rather than naming nxmod_*.
    const auto module_base = [&](const char *name) -> uint64_t {
        for (const ModEntry &g : module_table())
            if (!std::strcmp(g.file, name)) return g.nx->base;
        die("the module table handed to the runtime has no %s", name);
    };
    const uint64_t main_base = module_base("main");
    g_main_base = main_base;
    g_sdk_base = module_base("sdk");
    g_rtld_base = module_base("rtld");

    // XC3 NS2 3.0.0 ultrawide: the widened resolution table and the UI fit.
    arm_xc3_ns2_ultrawide(main_base);
    arm_screen_view(main_base);
    arm_graphics_options(main_base);

    // Model-spawn probe (XC3_MODEL_PROBE=1): "did the engine ever create this model?", logged with its arguments. Works
    // without a re-lift: both site addresses are already in build\sites-main.txt (HANDOVER 19.9, step P3).
    arm_xc3_nvn_defaults();
    arm_engine_scale(main_base);
    arm_plant_memory(main_base);
    arm_native_scene(main_base);
    arm_limiter_sleep(main_base);
    arm_frame_clock(main_base);
    arm_distant_animation(main_base);
    arm_shading_blend(main_base);
    // before arm_native_scene: both answer main+0x1025820, and this one has to be asked first
    const bool has_grass_code = has_code({{main_base + 0x1056fc4, 0xa9bb7bfdu}, {main_base + 0x10ea464, 0xa9bc7bfdu}, {main_base + 0x1025d80, 0xb9401868u},
                                          {main_base + 0x1025e24, 0xfc1c0fe8u}, {main_base + 0x101ed44, 0xb40003c8u}, {main_base + 0x101eb84, 0xa9be7bfdu},
                                          {main_base + 0x10ea604, 0xa9ba7bfdu}, {main_base + 0x10eb1e4, 0xa9bb7bfdu}, {main_base + 0x10eb460, 0x79c0b009u},
                                          {main_base + 0x10f0a84, 0xfc1c0fe8u}, {main_base + 0x1061164, 0xfc1d0fe8u}, {main_base + 0xfc2f10, 0xf9400800u}});
    const bool wants_parallel_scene = nxrt::config_get_bool("xc3", "parallel_scene", true);
    const bool is_parallel = has_grass_code && wants_parallel_scene && xc3::arm_parallel_scene(main_base);
    if (has_grass_code && wants_parallel_scene && !is_parallel) NXLOG_W("xc3", "parallel_scene: main+0x1025820 already has a hook");
    const bool has_scene_code = has_code({{main_base + 0x1027b40, 0x79404028u}, {main_base + 0x1025824, 0xfc180feau},
                                          {main_base + 0x10262c4, 0xd10283ffu}, {main_base + 0x10e58c4, 0xa9bc7bfdu}, {main_base + 0x10e6504, 0xfc190fe8u}, {main_base + 0x10e5b64, 0xd10343ffu},
                                          {main_base + 0x10f0c64, 0x6db63befu}, {main_base + 0x10f21fc, 0xb9400308u}, {main_base + 0x103ed04, 0xd10343ffu}, {main_base + 0x10e3c44, 0xa9ba7bfdu},
                                          {main_base + 0xf9fff0, 0x2d480c02u}, {main_base + 0x1104204, 0xa9bb7bfdu},
                                          {main_base + 0xfbdd00, 0x3100045fu}, {main_base + 0xfa8b60, 0xb0005a09u}, {main_base + 0xfa8d90, 0x90005cc8u},
                                          {main_base + 0x103ddb0, 0xf9455c08u}, {main_base + 0x103ddb4, 0xb7500968u}, {main_base + 0x1035dc0, 0x79562808u}, {main_base + 0x1035dc4, 0x37180248u},
                                          {main_base + 0xfddce4, 0xa9bb7bfdu}, {main_base + 0xfdcd18, 0x97ff6c9eu}, {main_base + 0xfdcde8, 0x97ff6c62u},
                                          {main_base + 0xfb7fe4, 0xa9bb7bfdu}, {main_base + 0xfb67a4, 0x5400058bu}, {main_base + 0xfb75e4, 0xa9bd7bfdu},
                                          {main_base + 0xfb7684, 0xa9bd7bfdu}, {main_base + 0xfb7704, 0xa9bd7bfdu}, {main_base + 0xfb6104, 0xa9bc7bfdu}});
    if (has_scene_code) {
        xc3::arm_native_scene(main_base);
        // safe with its hooks on main+0x103ddb0 and main+0xfddce0, which fill what the game writes after its first use
        if (!nxrt::config_has("nvn", "send_ahead")) nxrt::config_set("nvn", "send_ahead", "1");
    }
    const bool has_blended_objects = has_code({{main_base + 0x1017c9c, 0x52a1041bu}, {main_base + 0x1017d08, 0x52800280u}, {main_base + 0x1017f2c, 0x52a1041bu},
                                               {main_base + 0x1017f6c, 0x52800280u}, {main_base + 0x101800c, 0xf9455e68u}});
    if (has_blended_objects) xc3::arm_blended_objects(main_base);
    const bool has_frame_boundary = arm_frame_boundary(main_base);
    arm_present_at_once(main_base);
    if (has_frame_boundary) arm_field_camera(main_base);   // it turns there. Checks its own instruction words, like arm_native_scene
    if (!xc3_main_sites_enabled()) {
        NXLOG_W("boot", "the hooks for other game builds are not armed (XC3_ARM_XC3_MAIN_SITES forces them)");
    } else {   // closed after the XC3_TRACE_LAUNCHER block below; body left unindented to keep the diff against XC3 readable
    if (std::getenv("XC3_MODEL_PROBE")) arm_model_probe(main_base);
    arm_frame_rate(main_base);
    arm_native_res(main_base);
    xc3::party::arm_301(main_base);
    arm_qte_ring_smooth(main_base);
    // XC3_BUMP_MENU_RESOURCE=<bytes>: raise the compiled-in MenuResource budget (HANDOVER 84, DIAGNOSTIC). The 3.0.0 content
    // needs more than the 76,800 KB this build was built with, and the 64 region budgets use only 5,440 MiB of the 10,642 MiB
    // heap, so there is ~5.1 GiB of slack. The midhook sits on the bl that creates the region: x1 is the size.
    if (const char* v = std::getenv("XC3_BUMP_MENU_RESOURCE")) {
        const uint64_t bytes = std::strtoull(v, nullptr, 0);
        if (bytes) {
            nxrt::hook_add_mid(main_base + 0x6fa790, [](Ctx* c, uint64_t, void* u) -> int {
                static bool logged = false;
                const uint64_t want = reinterpret_cast<uint64_t>(u);
                if (!logged) {
                    logged = true;
                    NXLOG_W("dbg", "MenuResource budget 0x%llx -> 0x%llx (diagnostic, XC3_BUMP_MENU_RESOURCE)",
                            static_cast<unsigned long long>(c->x[1]), static_cast<unsigned long long>(want));
                }
                c->x[1] = want;
                return 0;
            }, reinterpret_cast<void*>(bytes));
        }
    }
    arm_delta_scan(main_base);
    arm_period_probe(main_base);
    arm_obj_scan(main_base);
    arm_ns1_probe(main_base);
    arm_ns2_mem_probe(main_base);

    // Bring-up probe (XC3_TRACE_LAUNCHER=1): which apps::FrameworkLauncher work function runs each frame. The engine draws a
    // frame with no geometry; this tells a standby (waiting for the applet/user) apart from a scene that failed to build.
    // An entry hook only fires where the lifter emitted nx_hook_entry, so these addresses must also be in build\sites-main.txt
    // (`entryhook 7100000658` ...) and main re-lifted; until then every counter stays 0.
    // Addresses are main-relative (tools/analysis/symat.py resolves them from .dynsym; the old
    // work/symresolve.py is archived under work/_archive/tools-20261112/ and needs lz4).
    if (std::getenv("XC3_TRACE_LAUNCHER")) {
        struct Site { const char* name; uint64_t off; unsigned* n; };
        static Site sites[] = {
            {"FW::update", 0x658, new unsigned(0)},          {"Scn::createMdl", 0x7409ac, new unsigned(0)},
            {"MT::update", 0x7570d4, new unsigned(0)},       {"MT::tail", 0x75731c, new unsigned(0)},
            {"MT::sleep", 0x756ef4, new unsigned(0)},        {"MT::switchThread", 0x756728, new unsigned(0)},
            {"MT::switchMain", 0x756720, new unsigned(0)},   {"MT::setupThread", 0x7564cc, new unsigned(0)},
            {"TLapp::initialize", 0x142c50, new unsigned(0)}, {"TLapp::update", 0x142cf0, new unsigned(0)},
            {"TLapp::execute", 0x1427b8, new unsigned(0)},   {"TLapp::nowLoading", 0x1420a0, new unsigned(0)},
            {"TLmain::create", 0x142f44, new unsigned(0)},   {"TLmain::update", 0x1439f4, new unsigned(0)},
            {"App::wkRender", 0x1fc4, new unsigned(0)},      {"App::wkUpdate", 0x1fc0, new unsigned(0)},
        };
        for (Site& s : sites) {
            nxrt::hook_add_entry(main_base + s.off, [](Ctx*, uint64_t, void* user) -> int {
                ++*static_cast<unsigned*>(user);
                return 0;
            }, s.n);
        }
        // ml::MicroThread::update(MLTHG*): which groups the frame loop actually pumps. The build microthread sleeps in a
        // group; a group that is never updated parks every microthread in it for good.
        static uint64_t g_groups[8] = {};
        static int g_group_n = 0;
        static uint64_t g_mt_this = 0, g_mt_group = 0;
        nxrt::hook_add_entry(main_base + 0x7570d4, [](Ctx* c, uint64_t, void*) -> int {
            const uint64_t g = c->x[1];
            g_mt_this = c->x[0];
            g_mt_group = g;
            for (int i = 0; i < g_group_n; i++)
                if (g_groups[i] == g) return 0;
            if (g_group_n < 8) g_groups[g_group_n++] = g;
            return 0;
        });
        // ml::MicroThread::createHandle(MLTHG*, unsigned int): the groups microthreads are actually created in.
        static uint64_t g_handles[8] = {};
        static int g_handle_n = 0;
        nxrt::hook_add_entry(main_base + 0x756908, [](Ctx* c, uint64_t, void*) -> int {
            const uint64_t g = c->x[0];
            for (int i = 0; i < g_handle_n; i++)
                if (g_handles[i] == g) return 0;
            if (g_handle_n < 8) g_handles[g_handle_n++] = g;
            return 0;
        });
        // Was the sleeping microthread ever released (removed from its group) or destroyed?
        static unsigned g_rel = 0, g_dst = 0;
        nxrt::hook_add_entry(main_base + 0x756bdc, [](Ctx*, uint64_t, void*) -> int { ++g_rel; return 0; });
        nxrt::hook_add_entry(main_base + 0x756614, [](Ctx*, uint64_t, void*) -> int { ++g_dst; return 0; });
        // XC3_TRACE_MEMMGR=1: log the big requests into mtl::MemManager (HANDOVER 80/81). pkg7 dies because
        // FileHandleTh::setReadBuffer asks a 320 KB region for up to 1.79 MB, so the interesting datum is which ALLOC_HANDLE
        // (which named region) the request goes to and how big it is. mtl::MemManager::allocate(ALLOC_HANDLE handle, size,
        // align, bool, name, line): x0 points at the handle word, x1 = size, x2 = align.
        if (std::getenv("XC3_TRACE_MEMMGR")) {
            nxrt::hook_add_entry(main_base + 0x781798, [](Ctx* c, uint64_t, void*) -> int {
                static std::atomic<int> n{0};
                const uint64_t hp = c->x[0];
                const uint64_t size = c->x[1], align = c->x[2];
                const bool okp = hp > 0x7000000000ull && hp < 0x8000000000ull;
                const uint32_t id = okp ? *reinterpret_cast<const uint32_t*>(hp) : 0u;
                if (size >= 0x100000 && n.fetch_add(1) < 2000)   // >= 1 MiB: the 512 KiB read buffers would drown it
                    NXLOG_I("dbg", "mtl::MemManager::allocate(handle %u, size 0x%llx = %llu KB, align 0x%llx, from 0x%llx)", id,
                            static_cast<unsigned long long>(size), static_cast<unsigned long long>(size >> 10),
                            static_cast<unsigned long long>(align), static_cast<unsigned long long>(c->x[30] & 0xffffffffffULL));
                return 0;
            });
            // Every region the game creates, with its name: mtl::MemManager::create(void*/HANDLE, size, char const* name, bool)
            // keeps the size in x1 and the name in x2, so base and pkg7 can be compared region by region.
            for (uint64_t a : {main_base + 0x77fc6c, main_base + 0x77ff84}) {
                nxrt::hook_add_entry(a, [](Ctx* c, uint64_t, void*) -> int {
                    const uint64_t size = c->x[1];
                    const uint64_t np = c->x[2];
                    const char* nm = (np > 0x7000000000ull && np < 0x8000000000ull) ? reinterpret_cast<const char*>(np) : "?";
                    NXLOG_I("dbg", "mtl::MemManager::create(%s) size 0x%llx = %llu KB  from 0x%llx", nm, static_cast<unsigned long long>(size),
                            static_cast<unsigned long long>(size >> 10), static_cast<unsigned long long>(c->x[30] & 0xffffffffffULL));
                    return 0;
                });
            }
        }
        // NXRT_DEBUG_ENTRY=0x71002a0000[,0x...]: log the arguments of the first calls of those entry-hooked functions.
        // Used to see what the resource manager is asked for (HANDOVER 77: pkg7 asserts on a table index of 526).
        if (const char* list = std::getenv("NXRT_DEBUG_ENTRY")) {
            for (const char* p = list; *p;) {
                char* end = nullptr;
                const unsigned long long a = std::strtoull(p, &end, 0);
                if (end == p) break;
                p = (*end == ',') ? end + 1 : end;
                if (!a) continue;
                nxrt::hook_add_entry(a, [](Ctx* c, uint64_t addr, void*) -> int {
                    static std::atomic<int> n{0};
                    if (n.fetch_add(1) < 64)
                        NXLOG_I("dbg", "entry f_%llx: x0=%llx x1=%llx x2=%llx x3=%llx lr=%llx", static_cast<unsigned long long>(addr & 0xffffffffffULL),
                                static_cast<unsigned long long>(c->x[0]), static_cast<unsigned long long>(c->x[1]),
                                static_cast<unsigned long long>(c->x[2]), static_cast<unsigned long long>(c->x[3]),
                                static_cast<unsigned long long>(c->x[30]));
                    return 0;
                });
            }
        }
        // XC3_SKIP_MT_SLEEP=1: make ml::MicroThread::sleep a no-op. Experiment only: if the launcher's build thread then
        // reaches the applet, the microthread scheduler is the blocker; it does not prove the rest of the boot is right.
        if (std::getenv("XC3_SKIP_MT_SLEEP")) {
            nxrt::hook_add_entry(main_base + 0x756ef4, [](Ctx* c, uint64_t, void*) -> int {
                c->x[0] = 0;
                return 1;   // handled: the lifted function returns at once
            });
            std::fprintf(stderr, "microthread sleep bypassed (XC3_SKIP_MT_SLEEP)\n");
        }
        // switchThread: after the "current fiber" call (x0 = its result, x19 = the target fiber) and at the bail target.
        static unsigned g_sw_bail = 0;
        static uint64_t g_sw_curfib = 0, g_sw_tgt = 0;
        nxrt::hook_add_mid(main_base + 0x75680c, [](Ctx* c, uint64_t, void*) -> int {
            g_sw_curfib = c->x[0];
            g_sw_tgt = c->x[19];
            return 0;
        });
        nxrt::hook_add_mid(main_base + 0x756824, [](Ctx*, uint64_t, void*) -> int { ++g_sw_bail; return 0; });
        // ml::MicroThreadNx::switchThread(MTHREAD* cur, MTHREAD* next): what update() picked. x1 = cur, x2 = next.
        static uint64_t g_sw_last = 0, g_sw_cur = 0;
        static unsigned g_sw_n = 0;
        nxrt::hook_add_entry(main_base + 0x756728, [](Ctx* c, uint64_t, void*) -> int {
            g_sw_cur = c->x[1];
            g_sw_last = c->x[2];
            ++g_sw_n;
            return 0;
        });
        // ml::MicroThreadNx::setupThread(MTHREAD*, entry): x1 is the MTHREAD the launcher's build thread lives in.
        // Watching its fields over time tells whether the sleep counter ever expires and whether the state changes.
        static uint64_t g_mt = 0;
        nxrt::hook_add_entry(main_base + 0x7564cc, [](Ctx* c, uint64_t, void*) -> int {
            if (!g_mt) g_mt = c->x[1];
            return 0;
        });
        // ml::MicroThread::createThread(MLTHG* group, entry, arg): the group the launcher's build thread is created in.
        static uint64_t g_cthreads[8] = {};
        static int g_cthread_n = 0;
        nxrt::hook_add_entry(main_base + 0x75749c, [](Ctx* c, uint64_t, void*) -> int {
            const uint64_t g = c->x[1];   // member function: x0 = this (the manager), x1 = the MLTHG* group
            for (int i = 0; i < g_cthread_n; i++)
                if (g_cthreads[i] == g) return 0;
            if (g_cthread_n < 8) g_cthreads[g_cthread_n++] = g;
            return 0;
        });
        // midhook inside ml::MicroThread::update (update+0x128, site `midhook 71007571fc`): x27 = the MTHREAD under
        // test, [x27+0x28] = sleep frames left, [sp+12] = elapsed time. Shows why a sleeping microthread is not picked.
        nxrt::hook_add_mid(main_base + 0x7571fc, [](Ctx* c, uint64_t, void*) -> int {
            static int n = 0;
            if (n++ < 40) {
                const uint64_t mt = c->x[27];
                const bool ok = mt > 0x7000000000ull && mt < 0x8000000000ull;
                const uint32_t frames = ok ? *reinterpret_cast<uint32_t*>(mt + 0x28) : 0;
                const float elapsed = *reinterpret_cast<float*>(c->x[31] + 12);
                std::fprintf(stderr, "mt scan #%d: mt=0x%llx frames=%u elapsed=%.6f\n", n, (unsigned long long)mt, frames,
                             static_cast<double>(elapsed));
            }
            return 0;
        });
        std::fprintf(stderr, "launcher probe armed (%zu sites)\n", sizeof(sites) / sizeof(sites[0]));
        std::thread([sites = &sites] {
            for (int t = 1; t <= 60; t++) {
                Sleep(1000);
                std::fprintf(stderr, "launcher probe t=%ds:", t);
                for (auto& s : *sites) std::fprintf(stderr, " %s=%u", s.name, *s.n);
                std::fprintf(stderr, "\n");
                if (t == 8 || t == 16) {   // where every guest fiber is suspended (LR = the guest address it resumes at)
                    std::fprintf(stderr, "group probe: %d distinct MicroThread::update group(s):", g_group_n);
                    for (int i = 0; i < g_group_n; i++) std::fprintf(stderr, " 0x%llx", (unsigned long long)g_groups[i]);
                    std::fprintf(stderr, "\n");
                    // The gate update() checks before it scans for a ready microthread: [head+8] (0 = no scan at all).
                    if (g_mt_this > 0x7000000000ull && g_mt_this < 0x8000000000ull && g_mt_group < 8) {
                        const uint64_t head = *reinterpret_cast<uint64_t*>(g_mt_this + g_mt_group * 8 + 8);
                        std::fprintf(stderr, "group probe: this=0x%llx group=%llu head=0x%llx",
                                     (unsigned long long)g_mt_this, (unsigned long long)g_mt_group, (unsigned long long)head);
                        if (head > 0x7000000000ull && head < 0x8000000000ull)
                            std::fprintf(stderr, " [head+8]=%u [head+537]=%u",
                                         *reinterpret_cast<uint32_t*>(head + 8), *reinterpret_cast<uint8_t*>(head + 537));
                        std::fprintf(stderr, "\n");
                    }
                    std::fprintf(stderr, "group probe: createHandle groups:");
                    for (int i = 0; i < g_handle_n; i++) std::fprintf(stderr, " 0x%llx", (unsigned long long)g_handles[i]);
                    std::fprintf(stderr, " | releaseThread=%u destroyThread=%u", g_rel, g_dst);
                    std::fprintf(stderr, " | createThread groups:");
                    for (int i = 0; i < g_cthread_n; i++) std::fprintf(stderr, " 0x%llx", (unsigned long long)g_cthreads[i]);
                    if (g_mt > 0x7000000000ull && g_mt < 0x8000000000ull) {
                        std::fprintf(stderr, " | mt=0x%llx state=%u sleep=%u bool=%u stamp=%llx [0x38]=%llx",
                                     (unsigned long long)g_mt, *reinterpret_cast<uint32_t*>(g_mt),
                                     *reinterpret_cast<uint32_t*>(g_mt + 0x28), *reinterpret_cast<uint8_t*>(g_mt + 0x2d),
                                     (unsigned long long)*reinterpret_cast<uint64_t*>(g_mt + 0x20),
                                     (unsigned long long)*reinterpret_cast<uint64_t*>(g_mt + 0x38));
                        std::fprintf(stderr, " fiber=[mt+0x10]=0x%llx", (unsigned long long)*reinterpret_cast<uint64_t*>(g_mt + 0x10));
                        const uint64_t fib = *reinterpret_cast<uint64_t*>(g_mt + 0x10);
                        if (fib > 0x7000000000ull && fib < 0x8000000000ull)
                            std::fprintf(stderr, " [fiber+0x60]=%u [fiber+0x64]=%u", *reinterpret_cast<uint32_t*>(fib + 0x60),
                                         *reinterpret_cast<uint32_t*>(fib + 0x64));
                    }
                    if (g_mt_this > 0x7000000000ull && g_mt_this < 0x8000000000ull) {
                        const uint64_t cur = *reinterpret_cast<uint64_t*>(g_mt_this + 704);   // current group head
                        std::fprintf(stderr, " | cur_group=0x%llx", (unsigned long long)cur);
                        std::fprintf(stderr, " | switchThread n=%u cur=0x%llx next=0x%llx", g_sw_n, (unsigned long long)g_sw_cur,
                                     (unsigned long long)g_sw_last);
                        std::fprintf(stderr, " tgt=0x%llx curfib=0x%llx bail=%u", (unsigned long long)g_sw_tgt,
                                     (unsigned long long)g_sw_curfib, g_sw_bail);
                        if (cur > 0x7000000000ull && cur < 0x8000000000ull)
                            std::fprintf(stderr, " next=[cur+1648]=0x%llx", (unsigned long long)*reinterpret_cast<uint64_t*>(cur + 1648));
                        const uint64_t vt = *reinterpret_cast<uint64_t*>(g_mt_this);
                        std::fprintf(stderr, " | manager vtable=0x%llx slots:", (unsigned long long)vt);
                        for (int i = 0; i < 6; i++)
                            std::fprintf(stderr, " [%d]=0x%llx", i, (unsigned long long)*reinterpret_cast<uint64_t*>(vt + i * 8));
                    }
                    if (g_mt_this > 0x7000000000ull && g_mt_this < 0x8000000000ull) {
                        std::fprintf(stderr, " | manager[+8..+32]:");
                        for (int i = 0; i < 4; i++)
                            std::fprintf(stderr, " 0x%llx", (unsigned long long)*reinterpret_cast<uint64_t*>(g_mt_this + 8 + i * 8));
                        std::fprintf(stderr, "\n");
                        for (int i = 0; i < 2; i++) {   // both groups: the run queue and its count
                            const uint64_t h = *reinterpret_cast<uint64_t*>(g_mt_this + 8 + i * 8);
                            if (h < 0x7000000000ull || h >= 0x8000000000ull) continue;
                            std::fprintf(stderr, "group probe:   group %d head=0x%llx [+8]=%u [+537]=%u [+528]=0x%llx",
                                         i, (unsigned long long)h, *reinterpret_cast<uint32_t*>(h + 8),
                                         *reinterpret_cast<uint8_t*>(h + 537), (unsigned long long)*reinterpret_cast<uint64_t*>(h + 528));
                            const uint64_t first = *reinterpret_cast<uint64_t*>(h + 528);
                            if (first > 0x7000000000ull && first < 0x8000000000ull)
                                std::fprintf(stderr, " first->[+0x28]=%u", *reinterpret_cast<uint32_t*>(first + 0x28));
                            std::fprintf(stderr, "\n");
                        }
                    }
                    nxrt::fiber_dump([](void*, uint64_t guest, uint64_t fn, uint64_t lr, uint64_t sp, int state) {
                        std::fprintf(stderr, "fiber probe: fiber 0x%llx entry 0x%llx state %d resume 0x%llx sp 0x%llx\n",
                                     (unsigned long long)guest, (unsigned long long)fn, state,
                                     (unsigned long long)lr, (unsigned long long)sp);
                    }, nullptr);
                }
            }
        }).detach();
    }
    }   // else: xc3_main_sites_enabled()

    // Debug: log the arguments of Monolith's allocator (the site is compiled in by --sites build\sites-main.txt).
    nxrt::hook_add_entry(g_sdk_base + 0x8f514, [](Ctx* c, uint64_t, void*) -> int {
        std::fprintf(stderr, "heap impl: SetHeapSize(out=0x%llx size=0x%llx)\n", (unsigned long long)c->x[1], (unsigned long long)c->x[2]);
        return 0;
    });
    nxrt::hook_add_mid(g_sdk_base + 0x8f52c, [](Ctx* c, uint64_t, void*) -> int {
        std::fprintf(stderr, "heap impl: svcSetHeapSize result=0x%x\n", static_cast<uint32_t>(c->x[0]));
        return 0;
    });    nxrt::hook_add_entry(g_sdk_base + 0x8e514, [](Ctx*, uint64_t, void*) -> int {
        *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(g_sdk_base + 0x92ccf0)) = g_main_handle;
        std::fprintf(stderr, "boot: boot-parameter hook wrote g_OsBootParamter[0] = 0x%x\\n", g_main_handle);
        return 0;
    });
    // XC3_301_BOOTPARAM=1 (HANDOVER 89): the retail 3.0.1 sdk keeps the main thread's handle in a boot parameter block. Its
    // thread manager ctor (sdk+0x170030, an entry site in build\sites-sdk.txt) reads *(*(sdk+0xe75408)) as that handle, and the
    // block's first word is 0 on our loader path, so every handle comparison degenerates: GetThreadPriority(0)/GetThreadId(0)
    // fail, and once 0 is answered with the calling thread,
    // nn::os::detail::InternalCriticalSectionImplByHorizon::IsLockedByCurrentThread() says "locked by me" and
    // nn::diag::detail::AbortImpl runs (measured: the abort predicate resolves through import slot 0xe7cba0). Writing the handle
    // main_thread_adopt gave the main thread into the block before the ctor reads it makes both correct.
    if (std::getenv("XC3_301_BOOTPARAM")) {
        nxrt::hook_add_entry(g_sdk_base + 0x170030, [](Ctx*, uint64_t, void*) -> int {
            const uint64_t pptr = g_sdk_base + 0xe75408;
            uint64_t block = 0;
            if (nxrt::mem::is_mapped(pptr, 8))
                std::memcpy(&block, reinterpret_cast<const void*>(static_cast<uintptr_t>(pptr)), 8);
            if (block && nxrt::mem::is_mapped(block, 4)) {
                std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(block)), &g_main_handle, 4);
                static std::atomic<int> n{0};
                if (n.fetch_add(1) == 0)
                    NXLOG_W("boot", "3.0.1 boot parameter block 0x%llx: main thread handle 0x%x written",
                            static_cast<unsigned long long>(block), g_main_handle);
            }
            return 0;
        }, nullptr);
        NXLOG_W("boot", "3.0.1 boot parameter hook armed at sdk+0x170030 (XC3_301_BOOTPARAM)");
    }
    // XC3_301_VAMM=1 (HANDOVER 90): the retail sdk's virtual address memory manager is enabled (GetInfo(16)
    // SystemResourceSize is non-zero), but nothing in this ExeFS calls nn::os::detail::VammManager::InitializeIfEnabled: it is
    // exported for other modules and no module here imports it, so VammManager::AllocateAddressRegion (sdk+0x16dcc0) reads the
    // address-space allocator at manager+0x40 == null and the game ends up memsetting the null region it got back (host AV).
    // Call the initializer once, right before the first AllocateAddressRegion, with the manager that call was handed - what
    // nn::os::Initialize does on the console. The whole register context is put back afterwards.
    if (std::getenv("XC3_301_VAMM")) {
        nxrt::hook_add_entry(g_sdk_base + 0x16dcc0, [](Ctx* c, uint64_t, void*) -> int {
            const uint64_t mgr = c->x[0];
            uint64_t inited = 0;
            if (nxrt::mem::is_mapped(mgr + 0x40, 8))
                std::memcpy(&inited, reinterpret_cast<const void*>(static_cast<uintptr_t>(mgr + 0x40)), 8);
            {
                static std::atomic<int> n{0};
                if (n.fetch_add(1) < 4)
                    NXLOG_I("boot", "VammManager::AllocateAddressRegion(mgr 0x%llx, out 0x%llx, size 0x%llx), +0x40 = 0x%llx",
                            static_cast<unsigned long long>(mgr), static_cast<unsigned long long>(c->x[1]),
                            static_cast<unsigned long long>(c->x[2]), static_cast<unsigned long long>(inited));
            }
            if (!inited) {
                static std::atomic<int> n{0};
                const Ctx saved = *c;
                c->x[0] = mgr;
                nxrt::dispatch_call(c, g_sdk_base + 0x16daa0);
                *c = saved;
                uint64_t after = 0;
                if (nxrt::mem::is_mapped(mgr + 0x40, 8))
                    std::memcpy(&after, reinterpret_cast<const void*>(static_cast<uintptr_t>(mgr + 0x40)), 8);
                if (n.fetch_add(1) == 0)
                    NXLOG_W("boot", "VammManager 0x%llx: InitializeIfEnabled called, +0x40 0x%llx -> 0x%llx",
                            static_cast<unsigned long long>(mgr), static_cast<unsigned long long>(inited),
                            static_cast<unsigned long long>(after));
            }
            return 0;
        }, nullptr);
        NXLOG_W("boot", "VAMM init hook armed at sdk+0x16dcc0 (XC3_301_VAMM)");
    }
    // rtld 0x1470: flag-setting helper (writes 1 at rtld+0x3000, returns to its caller). Handled in the host.
    nxrt::hook_add_entry(g_rtld_base + 0x1470, [](Ctx*, uint64_t, void*) -> int {
        *reinterpret_cast<uint32_t*>(static_cast<uintptr_t>(g_rtld_base + 0x3000)) = 1;
        std::fprintf(stderr, "rtld: flag helper -> [rtld+0x3000] = 1\n");
        return 1;
    });
    if (xc3_main_sites_enabled()) {   // XC3 main addresses (mtl::MemManager diagnostics), see xc3_main_sites_enabled()
    nxrt::hook_add_entry(main_base + 0x77ef28, [](Ctx* c, uint64_t, void*) -> int {
        std::fprintf(stderr, "MM: initialize(this=0x%llx)\n", (unsigned long long)c->x[0]); return 0; });
    nxrt::hook_add_entry(main_base + 0x77f770, [](Ctx* c, uint64_t, void*) -> int {
        std::fprintf(stderr, "MM: create(name=0x%llx)\n", (unsigned long long)c->x[0]); return 0; });
    nxrt::hook_add_entry(main_base + 0x77ff84, [](Ctx* c, uint64_t, void*) -> int {
        std::fprintf(stderr, "MM: create(h=0x%x size=0x%llx name=0x%llx type=0x%llx)\n",
                     static_cast<uint32_t>(c->x[0]), (unsigned long long)c->x[1], (unsigned long long)c->x[2], (unsigned long long)c->x[5]); return 0; });
    nxrt::hook_add_entry(main_base + 0x77fc6c, [](Ctx* c, uint64_t, void*) -> int {
        std::fprintf(stderr, "MM: create x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx x4=0x%llx x5=0x%llx\n",
                     (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                     (unsigned long long)c->x[3], (unsigned long long)c->x[4], (unsigned long long)c->x[5]); return 0; });
    nxrt::hook_add_entry(main_base + 0x77fb44, [](Ctx* c, uint64_t, void*) -> int {
        std::fprintf(stderr, "MM: Region::initialize x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx x4=0x%llx x5=0x%llx\n",
                     (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                     (unsigned long long)c->x[3], (unsigned long long)c->x[4], (unsigned long long)c->x[5]); return 0; });
    nxrt::hook_add_entry(0x7100781798ull, [](Ctx* c, uint64_t, void*) -> int {
        std::fprintf(stderr, "ml alloc: x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx lr=%llx\n",
                     (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                     (unsigned long long)c->x[3], (unsigned long long)c->x[4], (unsigned long long)c->x[30]);
        return 0;
    });
    }   // xc3_main_sites_enabled()
    // XC3_FS_TRACE=1: log the path (or mount name) the game hands to nn::fs. Bring-up aid for XC1 DE: the first abort there
    // is nn::fs::GetEntryType failing with 2-6905 (MountNameNotFound) and the runtime does not say which name. The sites are
    // in xc3/sites/sites-sdk.txt; sdk offsets from the lift's guest-symbols.names.
    if (std::getenv("XC3_FS_TRACE")) {
        struct FsSite { uint64_t off; const char* what; int arg; };
        static const FsSite fs_sites[] = {
            {0xca1c0, "GetEntryType", 1}, {0xca680, "OpenFile", 1}, {0xca8c0, "OpenFile", 1}, {0xca9a0, "OpenDirectory", 1},
            {0x104cb0, "MountRom", 0}, {0x104e70, "MountRom", 0}, {0x105030, "MountRom", 0}, {0x1051a0, "MountRom", 0},
            {0xd9590, "MountContent", 0}, {0xd9800, "MountContent", 0}, {0xd9880, "MountContent", 0}, {0xd9900, "MountContent", 0},
            {0xd9400, "MountCode", 0}, {0x106750, "MountSaveData", 0}, {0x106890, "MountSaveData", 0},
            {0x106ea0, "MountCacheStorage", 0}, {0x106fd0, "MountCacheStorage", 0}, {0x107100, "MountCacheStorage", 0},
            {0x106d70, "MountTemporaryStorage", 0}, {0xd7e30, "MountApplicationPackage", 0},
            {0xffc60, "MountHost", 0}, {0x100280, "MountHost", 0},
        };
        for (const FsSite& fs : fs_sites) {
            nxrt::hook_add_entry(g_sdk_base + fs.off, [](Ctx* c, uint64_t, void* u) -> int {
                const FsSite* site = static_cast<const FsSite*>(u);
                const uint64_t p = c->x[site->arg];
                char buf[256] = {};
                if (nxrt::mem::is_mapped(p, 1)) {
                    for (size_t i = 0; i < sizeof buf - 1 && nxrt::mem::is_mapped(p + i, 1); i++) {
                        const char ch = *reinterpret_cast<const char*>(static_cast<uintptr_t>(p + i));
                        if (!ch) break;
                        buf[i] = (ch >= 32 && ch < 127) ? ch : '?';
                    }
                }
                NXLOG_I("fstrace", "nn::fs::%s(\"%s\")", site->what, buf);
                return 0;
            }, const_cast<FsSite*>(&fs));
        }
        NXLOG_W("boot", "nn::fs trace armed (XC3_FS_TRACE)");
    }
    // XC3_301_OPUS=1: the hardware Opus decoder replaced by the SDK's own software one (opus301.cpp, HANDOVER 90).
    if (std::getenv("XC3_301_OPUS")) xc3_opus301_install();
    if (std::getenv("XC3_301_AUDIO")) xc3_audio301_install();
    // The game reaches NVN only through `nvnBootstrapLoader` (an sdk export): force it to the host NVN shell.
    nxrt::module_override_symbol("nvnBootstrapLoader");
    if (const uint64_t def = nxrt::nxmodule_find_export("nvnBootstrapLoader"))
        if (nxrt::HleFn fn = nxrt::hle_lookup("nvnBootstrapLoader")) nxrt::fn_register(def, fn);

    // 3. link
    if (link == "host") {
        if (!nxrt::module_link_all()) die("linking the modules failed (see the log)");
    } else {
        nxrt::module_protect_all();
    }

    // 4. the guest main thread (main.npdm: 1 MiB, priority 44, core 0)
    const uint64_t stack = static_cast<uint64_t>(nxrt::config_get_int("boot", "main_stack_kb", 1024)) << 10;
    const uint32_t h = nxrt::kernel::main_thread_adopt(stack, "main");
    if (!h) die("cannot create the main thread");
    Ctx *ctx = nxrt::kernel::current_ctx();

    // 5. The console path enters rtld at 0x7700000000; the experiments below skip rtld.
    // --entry main / --entry start use XC3's nnMain (main+0x69fb7c), which is not XC1 DE's. Only the default rtld entry is valid.
    if ((entry_mode == "main" || entry_mode == "start") && !addr_override && !xc3_main_sites_enabled())
        die("--entry %s needs nnMain's address, and main+0x69fb7c is XC3's. Use the default rtld entry, or find nnMain in XC1 DE's main.", entry_mode.c_str());
    uint64_t entry = entry_mode == "main" ? (main_base + 0x69fb7c) : module_base("rtld");
    if (addr_override) entry = addr_override;
    g_main_handle = h;   // the SDK boot-parameter hook (ThreadManagerImplByHorizon) needs it
    uint64_t a0 = 0, a1 = 0, a2 = 0, a3 = 0;
    if (entry_mode == "start") {
        // What the console loader does after relocation: run main's DT_INIT (the C++ constructors), then
        // nn::init::Start(0, main thread handle, nnMain, UserExceptionHandler).
        entry = module_base("sdk") + 0x68668;             // nn::init::Start
        a1 = h;
        a2 = main_base + 0x69fb7c;                  // nnMain
        a3 = module_base("sdk") + 0x8fea4;                // nn::os::detail::UserExceptionHandler
    }
    if (!nxrt::fn_lookup(entry)) die("the lifted module has no function at 0x%llx", (unsigned long long)entry);
    ctx->x[0] = a0;
    ctx->x[1] = a1;
    ctx->x[2] = a2;
    ctx->x[3] = a3;
    ctx->x[30] = 0;
    NXLOG_I("boot", "entering guest at 0x%llx (x1 = main thread handle 0x%x)", static_cast<unsigned long long>(entry), h);    nxrt::dispatch_call(ctx, entry);
    NXLOG_I("boot", "the entry function returned (x0 = 0x%llx)", static_cast<unsigned long long>(ctx->x[0]));
    nxrt::kernel::main_thread_release();
    xc3::prompts::shutdown();
    nxrt::shutdown();
    return static_cast<int>(ctx->x[0] & 0xff);
}



























