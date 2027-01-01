// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: the F1 menu (GamePlay::settings_menu, in place of the base settings page and the Diagnostics window).
// notes/menu.md has the design and how it was tested.
//
// One window over the dimmed game, tabs Display, Graphics, Frame rate, Audio, Controls, Game and Debug. F1 or Minus + Plus on the pad open
// and close it ([gfx] overlay_key, [gfx] overlay_pad); while it is open the game gets no input (play.cpp holds the keyboard, the mouse and
// the pad back). The mouse clicks and drags as usual; the pad navigates: the d-pad or the left stick moves, left / right change the value of
// the focused row, A opens a list or holds a slider, B goes back (and closes the menu when nothing is open), L / R switch tabs.
//
// Every change is applied at once and saved at once:
//   controls.ini (play mode's settings: window, vsync, frame limit, counter, audio, pad, HDR, picture) goes through UiHost::apply, which the
//   main thread applies at its next frame and writes back (play_config.cpp keeps the file's comments and unknown keys, nxrt::ini_merge);
//   fefw.ini (the game's [fefw] [dlss] [media] ... keys) is written with nxrt::config_write, which changes the value in place and keeps the
//   rest of the file as it is.
// What the runtime can change while running is live. What is read once at start (the game picks its render config once, the upscaler and
// frame generation are set up once, the frame-rate hooks are installed at start) says "restart", and the row shows the value in force until
// then; nothing pretends to be live. A key set by an environment variable (NXRT_...) wins over the file: the row says so and is locked.
#include "fefw_game.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"   // NavMoveRequestCancel: left / right change a value instead of moving the cursor
#include "extras/framegen.h"
#include "extras/temporal.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/extras.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/gauge.h"
#include "nxrt/gfx.h"
#include "nxrt/input_source.h"
#include "nxrt/log.h"
#include "nxrt/lowlat.h"
#include "nxrt/overlay.h"
#include "nxrt/platform.h"
#include "play_types.h"
#include "play_ui.h"

namespace nxrt::nvn::be {
const char* dlss_upscaler_in_use();   // nvn/api_dlss_replay.cpp
}

namespace nxrt::games::fefw {

namespace {

constexpr const char* kTag = "menu";
namespace hid = nxrt::hid;
using play::UiHost;

const ImVec4 kOrange(1.0f, 0.66f, 0.26f, 1.0f);
const ImVec4 kRestartTag(0.86f, 0.62f, 0.34f, 0.85f);
const ImVec4 kGreen(0.55f, 0.86f, 0.55f, 1.0f);
const ImVec4 kRed(1.0f, 0.42f, 0.38f, 1.0f);
const ImVec4 kAccent(0.42f, 0.78f, 0.96f, 1.0f);

enum Tab { kTabDisplay, kTabGraphics, kTabFrameRate, kTabAudio, kTabControls, kTabGame, kTabDebug, kTabCount };
constexpr const char* kTabNames[kTabCount] = {"Display", "Graphics", "Frame rate", "Audio", "Controls", "Game", "Debug"};

// ---- the fefw.ini keys the menu edits -------------------------------------------------------------------------------------------------
// The value read at start is kept (boot) so a restart-only row can show what is in force and the bottom bar can list what waits.
enum class Norm { Text, Bool, Number };
struct IniKey {
    const char* sec;
    const char* key;
    const char* def;     // the default the runtime uses when the key is missing
    Norm norm;
    bool restart;        // read once at start
    const char* label;   // for the "waits for a restart" list
};
constexpr IniKey kIni[] = {
    {"fefw", "output", "console", Norm::Text, true, "output size"},
    {"fefw", "render_ratio", "0", Norm::Number, true, "render scale"},
    {"fefw", "render", "", Norm::Text, true, "fixed render size"},
    {"fefw", "shadow_size", "0", Norm::Number, true, "shadow resolution"},
    {"fefw", "quality", "console", Norm::Text, true, "quality"},
    {"fefw", "fps60", "0", Norm::Bool, true, "60 fps"},
    {"fefw", "fps120", "0", Norm::Bool, true, "120 fps"},
    {"fefw", "smooth_step", "auto", Norm::Text, true, "smooth time step"},
    {"fefw", "clock_log", "10", Norm::Number, false, "game clock log"},
    {"dlss", "upscaler", "taau", Norm::Text, true, "upscaler"},
    {"dlss", "frame_gen", "0", Norm::Text, true, "frame generation"},
    {"dlss", "sharpness", "0", Norm::Number, true, "FSR 3 sharpening"},
    {"dlss", "history_weight", "12", Norm::Number, true, "TAAU history"},
    {"media", "movies", "host", Norm::Text, true, "movies"},
    {"log", "level", "info", Norm::Text, false, "log level"},
    {"gfx", "log_fps", "0", Norm::Bool, true, "frame rate log"},
    {"play", "log_status", "0", Norm::Bool, true, "play status log"},
    {"diag", "hitch_summary_s", "10", Norm::Number, true, "frame summary log"},
};

const IniKey* ini_key(const char* sec, const char* key) {
    for (const IniKey& k : kIni)
        if (!std::strcmp(k.sec, sec) && !std::strcmp(k.key, key)) return &k;
    return nullptr;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The value as it compares: booleans and numbers by meaning, text case-insensitively.
std::string normalized(const IniKey& k, const std::string& v) {
    const std::string l = lower(v);
    switch (k.norm) {
        case Norm::Bool: return (l == "1" || l == "true" || l == "yes" || l == "on") ? "1" : "0";
        case Norm::Number: {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%g", std::atof(l.c_str()));
            return buf;
        }
        default: return l;
    }
}

// ---- the menu's state (one per process; the presenting thread only) --------------------------------------------------------------------
struct Menu {
    bool loaded = false;
    play::Settings edit;          // the working copy of controls.ini's settings: resynced from the host whenever no widget is held
    play::Settings boot;          // in force since the start: what the restart-only rows compare against
    std::map<std::string, std::string> boot_ini;   // "sec.key" -> the value at start (kIni)
    int tab = kTabDisplay, tab_request = -1;
    bool focus_first = false;     // the first row of focus_tab takes the gamepad cursor (a tab switched by L / R)
    int focus_tab = -1;
    int last_frame = -100;        // ImGui frame of the last draw: a gap means the menu was just opened
    bool busy_last = false;       // a popup was open or a widget held at the end of the last frame (B / Escape belonged to it)
    std::string row_help;         // the current row's description
    std::string help;             // the focused or hovered row's description (bottom bar)
    std::string notice;
    bool notice_err = false;
    double notice_until = 0;
    std::vector<std::string> monitors;
    double monitors_at = -1e9;
    std::vector<std::string> audio_devices;
    bool audio_loaded = false;
    // Debug page
    double phase_prev[kHpCount] = {}, phase_ms[kHpCount] = {};
    uint64_t frames_prev = 0;
    double sample_at = -1, frame_ms_avg = 0;
};

Menu& menu() {
    static Menu m;
    return m;
}

float px(float v) { return v * ImGui::GetFontSize() / 16.0f; }

void notify(Menu& m, const std::string& text, bool err = false) {
    m.notice = text;
    m.notice_err = err;
    m.notice_until = ImGui::GetTime() + (err ? 8.0 : 4.0);
}

std::string ini_now(const IniKey& k) { return config_get_str(k.sec, k.key, k.def); }
bool ini_env(const IniKey& k) { return std::strcmp(config_source(k.sec, k.key), "env") == 0; }
const std::string& ini_boot(Menu& m, const IniKey& k) {
    const std::string id = std::string(k.sec) + "." + k.key;
    auto it = m.boot_ini.find(id);
    if (it == m.boot_ini.end()) it = m.boot_ini.emplace(id, ini_now(k)).first;
    return it->second;
}
bool ini_pending(Menu& m, const IniKey& k) { return k.restart && normalized(k, ini_now(k)) != normalized(k, ini_boot(m, k)); }

void ini_put(Menu& m, const IniKey& k, const std::string& value) {
    ini_boot(m, k);   // the value in force is known before the first write
    std::string err;
    if (config_write(k.sec, k.key, value, &err)) {
        NXLOG_I(kTag, "[%s] %s = %s written to %s%s", k.sec, k.key, value.c_str(), config_file_path().c_str(),
                k.restart ? " (applies on restart)" : "");
        notify(m, std::string("Saved [") + k.sec + "] " + k.key + " = " + value + (k.restart ? "  (applies on restart)" : ""));
    } else {
        NXLOG_W(kTag, "cannot write [%s] %s: %s", k.sec, k.key, err.c_str());
        notify(m, "Could not save [" + std::string(k.sec) + "] " + k.key + ": " + err, true);
    }
}

void apply(UiHost& host, Menu& m) { host.apply(m.edit); }

// ---- widgets: a two-column table of rows, label left, the control right ----------------------------------------------------------------
enum class When { Live, Restart, Info };

bool pressed(ImGuiKey a, ImGuiKey b, ImGuiKey c) { return ImGui::IsKeyPressed(a, true) || ImGui::IsKeyPressed(b, true) || ImGui::IsKeyPressed(c, true); }

// Left / right on the focused, not held, row: -1 / +1, and the cursor stays where it is.
int step_dir() {
    if (!ImGui::IsItemFocused() || ImGui::IsItemActive()) return 0;
    int d = 0;
    if (pressed(ImGuiKey_GamepadDpadLeft, ImGuiKey_LeftArrow, ImGuiKey_None)) d = -1;
    else if (pressed(ImGuiKey_GamepadDpadRight, ImGuiKey_RightArrow, ImGuiKey_None)) d = 1;
    if (d) ImGui::NavMoveRequestCancel();
    return d;
}

void after_item(Menu& m) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused()) m.help = m.row_help;
}

bool begin_rows(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) return false;
    ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthStretch, 0.42f);
    ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch, 0.58f);
    return true;
}
void end_rows() { ImGui::EndTable(); }

void section(const char* title) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
    ImGui::SeparatorText(title);
    ImGui::PopStyleColor();
}

// Starts a row: the label (with a "restart" tag for what applies at the next start), then the control's cell, full width.
void row(Menu& m, const char* label, When when, const char* help) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    if (when == When::Restart) {
        ImGui::SameLine();
        ImGui::TextColored(kRestartTag, "restart");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Applies on restart: the game reads this once, when it starts.");
    }
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
    m.row_help = help ? help : "";
    if (m.focus_first && m.tab == m.focus_tab) {
        ImGui::SetKeyboardFocusHere();
        ImGui::SetNavCursorVisible(true);   // A acts on the focused row only while the cursor shows
        m.focus_first = false;
    }
}

// Under a restart-only control: what runs until the restart.
void pending_note(bool pending, const std::string& running) {
    if (!pending) return;
    ImGui::TextColored(kOrange, "Applies on restart (running: %s)", running.empty() ? "default" : running.c_str());
}

// A value row that is set by an environment variable: shown, locked.
bool env_locked(const IniKey& k) {
    if (!ini_env(k)) return false;
    ImGui::TextDisabled("%s (set by %s)", ini_now(k).c_str(), config_env_name(k.sec, k.key).c_str());
    return true;
}

// A list. *idx may be -1 (a value no entry holds): `other` is shown then. Left / right step through the entries.
bool combo(Menu& m, const char* id, int* idx, const char* const* names, int n, const char* other = "Custom") {
    bool changed = false;
    const char* preview = *idx >= 0 && *idx < n ? names[*idx] : other;
    if (ImGui::BeginCombo(id, preview, ImGuiComboFlags_HeightLarge)) {
        for (int i = 0; i < n; ++i) {
            const bool sel = i == *idx;
            if (ImGui::Selectable(names[i], sel) && !sel) {
                *idx = i;
                changed = true;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    after_item(m);
    if (const int d = step_dir()) {
        const int to = std::clamp((*idx < 0 ? 0 : *idx) + d, 0, n - 1);
        if (to != *idx) {
            *idx = to;
            changed = true;
        }
    }
    return changed;
}

bool check(Menu& m, const char* id, bool* v) {
    bool changed = ImGui::Checkbox(id, v);
    after_item(m);
    if (const int d = step_dir()) {
        const bool to = d > 0;
        if (to != *v) {
            *v = to;
            changed = true;
        }
    }
    return changed;
}

// A slider; true when the value is to be applied (released after a drag, or stepped with left / right). *dragging: it moved this frame.
bool slider(Menu& m, const char* id, double* v, double lo, double hi, double step, const char* fmt, bool* dragging = nullptr,
            ImGuiSliderFlags flags = 0) {
    float f = static_cast<float>(*v);
    const bool moved = ImGui::SliderFloat(id, &f, static_cast<float>(lo), static_cast<float>(hi), fmt, flags | ImGuiSliderFlags_AlwaysClamp);
    after_item(m);
    if (moved) *v = f;
    bool commit = ImGui::IsItemDeactivatedAfterEdit();
    if (const int d = step_dir()) {
        const double to = std::clamp(std::round((*v + d * step) / step) * step, lo, hi);
        if (to != *v) {
            *v = to;
            commit = true;
        }
    }
    if (dragging) *dragging = moved;
    return commit;
}

bool islider(Menu& m, const char* id, int* v, int lo, int hi, int step, const char* fmt) {
    int x = *v;
    const bool moved = ImGui::SliderInt(id, &x, lo, hi, fmt, ImGuiSliderFlags_AlwaysClamp);
    after_item(m);
    if (moved) *v = x;
    bool commit = ImGui::IsItemDeactivatedAfterEdit();
    if (const int d = step_dir()) {
        const int to = std::clamp(*v + d * step, lo, hi);
        if (to != *v) {
            *v = to;
            commit = true;
        }
    }
    return commit;
}

bool button(Menu& m, const char* label) {
    const bool b = ImGui::Button(label);
    after_item(m);
    return b;
}

// A fefw.ini list row: the entries' values in `vals`, the label of the running value when it is pending.
void ini_combo_row(Menu& m, const IniKey& k, const char* label, const char* help, const char* const* names, const char* const* vals, int n,
                   const char* other = "Custom (set in the ini)") {
    row(m, label, k.restart ? When::Restart : When::Live, help);
    if (env_locked(k)) return;
    const std::string now = normalized(k, ini_now(k));
    int idx = -1;
    for (int i = 0; i < n; ++i)
        if (normalized(k, vals[i]) == now) idx = i;
    ImGui::PushID(k.key);
    if (combo(m, "##v", &idx, names, n, other)) ini_put(m, k, vals[idx]);
    ImGui::PopID();
    if (k.restart && ini_pending(m, k)) {
        const std::string boot = normalized(k, ini_boot(m, k));
        std::string running = ini_boot(m, k);
        for (int i = 0; i < n; ++i)
            if (normalized(k, vals[i]) == boot) running = names[i];
        pending_note(true, running);
    }
}

// ---- Display ----------------------------------------------------------------------------------------------------------------------------
constexpr const char* kWindowModeNames[] = {"Windowed", "Borderless fullscreen", "Exclusive fullscreen"};
constexpr const char* kWindowModeKeys[] = {"windowed", "borderless", "exclusive"};
constexpr int kSizes[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
constexpr const char* kSizeNames[] = {"1280 x 720", "1600 x 900", "1920 x 1080", "2560 x 1440", "3840 x 2160"};
constexpr const char* kCornerNames[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
constexpr const char* kDetailNames[] = {"Frame rate", "Frame rate and frame time", "Plus 1% low and the worst frame"};
constexpr const char* kScaleNames[] = {"Bilinear (plain)", "FSR 1 (AMD, sharpened)", "NIS (NVIDIA Image Scaling)"};
constexpr extras::UpscaleMode kScaleModes[] = {extras::UpscaleMode::Off, extras::UpscaleMode::Fsr1, extras::UpscaleMode::Nis};

void refresh_monitors(Menu& m) {
    const double now = ImGui::GetTime();
    if (now - m.monitors_at < 2.0) return;
    m.monitors_at = now;
    m.monitors.clear();
    const int n = platform::display_count();
    for (int i = 1; i <= n; ++i) {
        char buf[192];
        if (platform::display_name(i, buf, sizeof buf)) m.monitors.emplace_back(buf);
    }
}

void display_page(UiHost& host, Menu& m, const play::LiveStatus& live) {
    play::DisplaySettings& d = m.edit.display;
    section("Window");
    if (begin_rows("win")) {
        row(m, "Window mode", When::Live, "Borderless fullscreen keeps the desktop resolution and switches at once; exclusive takes over the display. Alt+Enter flips windowed and fullscreen.");
        int mode = 0;
        for (int i = 0; i < 3; ++i)
            if (d.window_mode == kWindowModeKeys[i]) mode = i;
        if (combo(m, "##wm", &mode, kWindowModeNames, 3)) {
            d.window_mode = kWindowModeKeys[mode];
            apply(host, m);
        }

        refresh_monitors(m);
        row(m, "Monitor", When::Live, "The display the window moves to; the fullscreen modes use it.");
        {
            std::vector<const char*> names = {"Automatic (where the window is)"};
            for (const std::string& s : m.monitors) names.push_back(s.c_str());
            int idx = d.monitor <= static_cast<int>(m.monitors.size()) ? d.monitor : -1;
            if (combo(m, "##mon", &idx, names.data(), static_cast<int>(names.size()), "Not connected")) {
                d.monitor = idx;
                apply(host, m);
            }
        }

        row(m, "Window size", When::Live, "The client size in windowed mode. It changes at once while windowed; in fullscreen it is the size the window goes back to.");
        int sz = -1;
        for (int i = 0; i < 5; ++i)
            if (kSizes[i][0] == d.width && kSizes[i][1] == d.height) sz = i;
        char custom[48];
        std::snprintf(custom, sizeof custom, "%d x %d", d.width, d.height);
        if (combo(m, "##ws", &sz, kSizeNames, 5, custom)) {
            d.width = kSizes[sz][0];
            d.height = kSizes[sz][1];
            apply(host, m);
        }

        row(m, "Keep 16:9, letterbox the rest", When::Live, "Off stretches the picture to the window.");
        if (check(m, "##ka", &d.keep_aspect)) apply(host, m);
        end_rows();
    }
    ImGui::TextDisabled("Now: %s, %d x %d, %.2f Hz display, present mode %s", live.window_mode, live.width, live.height,
                        static_cast<double>(live.refresh_hz), live.present_mode);

    section("Scaling to the window");
    if (begin_rows("scale")) {
        extras::UpscaleSettings& u = m.edit.extras.upscale;
        row(m, "Filter", When::Live,
            "How the game's output (Graphics > Output size) is scaled to the window when they differ. FSR 1 and NIS sharpen while they enlarge; "
            "a smaller window is always averaged.");
        int idx = -1;
        for (int i = 0; i < 3; ++i)
            if (u.mode == kScaleModes[i]) idx = i;
        if (combo(m, "##flt", &idx, kScaleNames, 3, "Other (set in controls.ini)")) {
            u.mode = kScaleModes[idx];
            apply(host, m);
        }
        if (u.mode == extras::UpscaleMode::Fsr1 || u.mode == extras::UpscaleMode::Nis) {
            row(m, "Sharpness", When::Live, "1 is the sharpest.");
            if (slider(m, "##shp", &u.sharpness, 0.0, 1.0, 0.05, "%.2f")) apply(host, m);
        }
        end_rows();
    }

    section("Frame rate counter");
    if (begin_rows("fps")) {
        play::FpsSettings& f = m.edit.fps;
        row(m, "Show the counter", When::Live, "A small frame rate counter in a corner. The hotkey flips it in the game.");
        if (check(m, "##show", &f.show)) apply(host, m);
        row(m, "Corner", When::Live, nullptr);
        int corner = static_cast<int>(f.corner);
        if (combo(m, "##corner", &corner, kCornerNames, 4)) {
            f.corner = static_cast<play::Corner>(corner);
            apply(host, m);
        }
        row(m, "Detail", When::Live, nullptr);
        int detail = std::clamp(f.detail, 0, 2);
        if (combo(m, "##detail", &detail, kDetailNames, 3)) {
            f.detail = detail;
            apply(host, m);
        }
        row(m, "Also in screenshots", When::Live, "Screenshots leave the counter out unless this is on.");
        if (check(m, "##shots", &f.in_screenshots)) apply(host, m);
        row(m, "Hotkey", When::Info, "[fps] key in controls.ini.");
        const std::string key = play::input_name(f.key);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(key.empty() ? "none" : key.c_str());
        end_rows();
    }
}

// ---- Graphics ---------------------------------------------------------------------------------------------------------------------------
constexpr const char* kOutputNames[] = {"Console (the game's choice: 1440p docked)", "1280 x 720", "1920 x 1080", "2560 x 1440", "3840 x 2160",
                                        "The window's size at start"};
constexpr const char* kOutputVals[] = {"console", "720p", "1080p", "1440p", "2160p", "window"};
constexpr const char* kRatioNames[] = {"Game default (half per side)", "33% (ultra performance)", "50% (performance)", "59% (balanced)",
                                       "67% (quality)", "75%", "85%", "100% (native: anti-aliasing only)"};
constexpr const char* kRatioVals[] = {"0", "0.33", "0.5", "0.59", "0.67", "0.75", "0.85", "1.0"};
constexpr const char* kShadowNames[] = {"Game default (2048 docked)", "1024", "1536", "2048", "3072", "4096", "6144", "8192"};
constexpr const char* kShadowVals[] = {"0", "1024", "1536", "2048", "3072", "4096", "6144", "8192"};
constexpr const char* kQualityNames[] = {"Console (handheld configs keep their cuts)", "Docked quality in every config"};
constexpr const char* kQualityVals[] = {"console", "docked"};
constexpr const char* kUpscalerNames[] = {"TAAU (built in, temporal)", "DLSS (NVIDIA RTX, through Streamline)", "FSR 3 (AMD FidelityFX)",
                                          "Bilinear (no anti-aliasing)", "Auto (DLSS, else FSR 3, else TAAU)"};
constexpr const char* kUpscalerVals[] = {"taau", "dlss", "fsr3", "bilinear", "auto"};
constexpr const char* kFgNames[] = {"Off", "DLSS Frame Generation (RTX 40 or newer)", "FSR 3 frame generation"};
constexpr const char* kFgVals[] = {"0", "dlss", "fsr3"};
constexpr const char* kHdrModeNames[] = {"Off", "Auto", "On", "Native"};
constexpr const char* kHdrFormatNames[] = {"Auto", "HDR10", "scRGB"};

// The output size an [fefw] output value means (0 x 0: the config's own).
void output_size(const std::string& v, int* w, int* h) {
    *w = *h = 0;
    const std::string o = lower(v);
    if (o == "720p") *w = 1280, *h = 720;
    else if (o == "1080p") *w = 1920, *h = 1080;
    else if (o == "1440p") *w = 2560, *h = 1440;
    else if (o == "2160p" || o == "4k") *w = 3840, *h = 2160;
    else if (o == "window") platform::pixel_size(w, h);
    else std::sscanf(o.c_str(), "%dx%d", w, h);
}

void resolution_group(Menu& m) {
    section("Resolution");
    ImGui::TextWrapped("The game chooses its render configuration once, at start: these apply on restart (notes/resolution.md).");
    if (begin_rows("res")) {
        // the output: the entries, or a WxH from the ini shown as it is
        const IniKey& out = *ini_key("fefw", "output");
        {
            const std::string v = lower(ini_now(out));
            const char* cur = v == "4k" ? "2160p" : v.c_str();
            row(m, "Output size", When::Restart,
                "The size the game renders its picture, UI and post effects at (its DLSS output). Up to 3840 x 2160. The window scales it "
                "(Display > Scaling to the window).");
            if (!env_locked(out)) {
                int idx = -1;
                for (int i = 0; i < 6; ++i)
                    if (cur == std::string(kOutputVals[i])) idx = i;
                const std::string other = "Custom: " + ini_now(out);
                if (combo(m, "##out", &idx, kOutputNames, 6, other.c_str())) ini_put(m, out, kOutputVals[idx]);
                pending_note(ini_pending(m, out), ini_boot(m, out));
            }
        }
        ini_combo_row(m, *ini_key("fefw", "render_ratio"), "Render scale",
                      "The 3D render size per side as a share of the output; the game's upscaler (Graphics > Upscaler) fills the rest. "
                      "100% renders at the output size and only anti-aliases.",
                      kRatioNames, kRatioVals, 8);
        const IniKey& fixed = *ini_key("fefw", "render");
        if (!ini_now(fixed).empty() || ini_pending(m, fixed)) {
            row(m, "Fixed render size", When::Restart, "[fefw] render = WxH wins over the render scale. Clear it to use the scale.");
            if (!env_locked(fixed)) {
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(ini_now(fixed).empty() ? "(cleared)" : ini_now(fixed).c_str());
                if (!ini_now(fixed).empty()) {
                    ImGui::SameLine();
                    if (button(m, "Clear##render")) ini_put(m, fixed, "");
                }
                pending_note(ini_pending(m, fixed), ini_boot(m, fixed));
            }
        }
        ini_combo_row(m, *ini_key("fefw", "shadow_size"), "Shadow resolution", "The shadow map's base size. Larger is sharper and costs GPU time and memory (8192: about 1.3 GB more).",
                      kShadowNames, kShadowVals, 8);
        ini_combo_row(m, *ini_key("fefw", "quality"), "Quality",
                      "Docked gives every render configuration the docked one's shadows and effects, so a handheld or 1080p answer keeps them.",
                      kQualityNames, kQualityVals, 2);
        end_rows();
    }
    // what the chosen sizes mean
    int ow = 0, oh = 0;
    output_size(ini_now(*ini_key("fefw", "output")), &ow, &oh);
    const double ratio = std::atof(ini_now(*ini_key("fefw", "render_ratio")).c_str());
    if (ow > 0 && oh > 0) {
        int rw = ratio > 0 ? 2 * static_cast<int>(std::lround(ow * std::clamp(ratio, 0.25, 1.0) / 2)) : (ow + 1) / 2;
        int rh = ratio > 0 ? 2 * static_cast<int>(std::lround(oh * std::clamp(ratio, 0.25, 1.0) / 2)) : (oh + 1) / 2;
        const bool capped = !res_rt_pool_extended() && static_cast<int64_t>(ow) * oh > 2560 * 1440 && (rw > (ow + 1) / 2 || rh > (oh + 1) / 2);
        if (capped) rw = (ow + 1) / 2, rh = (oh + 1) / 2;
        ImGui::TextDisabled("Next start: %d x %d rendered into %d x %d%s", rw, rh, ow, oh,
                            capped ? " (above 1440p the game's render-target pool holds half per side at most)" : "");
    }
}

void upscaler_group(Menu& m) {
    section("Upscaler and frame generation");
    if (begin_rows("ups")) {
        const IniKey& up = *ini_key("dlss", "upscaler");
        ini_combo_row(m, up, "Upscaler",
                      "What answers the game's DLSS calls. TAAU needs nothing; DLSS needs an RTX GPU and the Streamline DLLs ([upscale] dlss_dll); "
                      "FSR 3 the FidelityFX DLLs ([upscale] fsr_dll). One that cannot run falls back to TAAU and says so in the log.",
                      kUpscalerNames, kUpscalerVals, 5);
        const std::string u = lower(ini_now(up));
        if (u == "fsr3")
            ini_combo_row(m, *ini_key("dlss", "sharpness"), "FSR 3 sharpening", nullptr,
                          std::array<const char*, 5>{"Off", "0.25", "0.5", "0.75", "1 (sharpest)"}.data(),
                          std::array<const char*, 5>{"0", "0.25", "0.5", "0.75", "1"}.data(), 5);
        if (u == "taau" || u.empty())
            ini_combo_row(m, *ini_key("dlss", "history_weight"), "TAAU history",
                          "How much of the history TAAU keeps: higher is smoother and slower to follow change.",
                          std::array<const char*, 5>{"6 (sharper in motion)", "8", "12 (default)", "16", "24 (smoother)"}.data(),
                          std::array<const char*, 5>{"6", "8", "12", "16", "24"}.data(), 5);
        const IniKey& fg = *ini_key("dlss", "frame_gen");
        {
            row(m, "Frame generation", When::Restart,
                "One generated frame per rendered frame. Keep vsync and low latency off. DLSS-G needs an RTX 40 or newer GPU, the Streamline "
                "DLLs and Windows' hardware-accelerated GPU scheduling; FSR 3 needs amd_fidelityfx_vk.dll v1.1.4 ([dlss] frame_gen_dll).");
            if (!env_locked(fg)) {
                std::string v = lower(ini_now(fg));
                if (v == "1") v = "dlss";
                if (v == "3") v = "fsr3";
                int idx = -1;
                for (int i = 0; i < 3; ++i)
                    if (v == kFgVals[i]) idx = i;
                if (combo(m, "##fg", &idx, kFgNames, 3, ("Other: " + ini_now(fg)).c_str())) ini_put(m, fg, kFgVals[idx]);
                pending_note(ini_pending(m, fg), ini_boot(m, fg));
            }
        }
        end_rows();
    }
    const char* in_use = nvn::be::dlss_upscaler_in_use();
    ImGui::TextDisabled("Running: %s; frame generation %s. DLLs found: DLSS %s, FSR 3 %s.", in_use ? in_use : "no DLSS call yet",
                        extras::framegen_running() ? "on" : extras::framegen_requested() ? "asked for, not running (see the log)" : "off",
                        extras::temporal_dlss_available() ? "yes" : "no", extras::temporal_ffx_available() ? "yes" : "no");
    if (extras::framegen_requested() && (m.edit.display.vsync || m.edit.extras.latency.mode != extras::LatencyMode::Off))
        ImGui::TextColored(kOrange, "Frame generation wants vsync and low latency off (Frame rate tab).");
}

void hdr_group(UiHost& host, Menu& m) {
    extras::HdrSettings& h = m.edit.extras.hdr;
    section("HDR");
    if (begin_rows("hdr")) {
        row(m, "HDR output", When::Restart, "Off keeps SDR; Auto uses HDR when the display and Windows offer it; On runs the HDR pipeline anyway; Native uses the levels the game declares for an HDR TV.");
        int mode = static_cast<int>(h.mode);
        if (combo(m, "##hm", &mode, kHdrModeNames, 4)) {
            h.mode = static_cast<extras::HdrMode>(mode);
            apply(host, m);
        }
        pending_note(h.mode != m.boot.extras.hdr.mode, kHdrModeNames[static_cast<int>(m.boot.extras.hdr.mode)]);
        row(m, "Signal", When::Restart, "HDR10 or scRGB; Auto picks HDR10 when the display offers it.");
        int fmt = static_cast<int>(h.format);
        if (combo(m, "##hf", &fmt, kHdrFormatNames, 3)) {
            h.format = static_cast<extras::HdrFormat>(fmt);
            apply(host, m);
        }
        pending_note(h.format != m.boot.extras.hdr.format, kHdrFormatNames[static_cast<int>(m.boot.extras.hdr.format)]);
        row(m, "Peak brightness", When::Live, "Nits of the brightest highlights; 0 = what the display reports.");
        if (slider(m, "##pk", &h.peak_nits, 0, 4000, 50, h.peak_nits <= 0 ? "auto" : "%.0f nits")) {
            if (h.peak_nits > 0 && h.peak_nits < 200) h.peak_nits = 200;
            apply(host, m);
        }
        row(m, "Paper white", When::Live, "Nits of ordinary white; 0 = 203, the standard level.");
        if (slider(m, "##pw", &h.paper_white_nits, 0, 500, 10, h.paper_white_nits <= 0 ? "auto" : "%.0f nits")) {
            if (h.paper_white_nits > 0 && h.paper_white_nits < 80) h.paper_white_nits = 80;
            apply(host, m);
        }
        row(m, "Highlight boost", When::Live, "0 keeps the SDR look, 1 lets highlights reach the peak, 2 pushes them further.");
        if (slider(m, "##hb", &h.highlight_boost, 0.0, 2.0, 0.1, "%.2f")) apply(host, m);
        end_rows();
    }
    const extras::HdrState hs = extras::hdr_state();
    ImGui::TextDisabled("Now: HDR scene %s, swapchain %s, paper white %.0f, peak %.0f nits; the display reports HDR: %s", hs.scene_hdr ? "on" : "off",
                        extras::output_kind_name(hs.output), static_cast<double>(hs.paper_white_nits), static_cast<double>(hs.peak_nits),
                        hs.display_hdr ? "yes" : "no");
}

void picture_group(UiHost& host, Menu& m) {
    extras::PictureSettings& c = m.edit.extras.picture;
    section("Picture");
    if (begin_rows("pic")) {
        row(m, "Preset", When::Live, "Neutral is the game's own picture; Vivid adds a little contrast and colour.");
        int preset = c.neutral() ? 0 : -1;
        extras::PictureSettings vivid;
        extras::picture_preset("vivid", &vivid);
        if (c.contrast == vivid.contrast && c.saturation == vivid.saturation && c.black == vivid.black && c.gamma == vivid.gamma) preset = 1;
        constexpr const char* kPresets[] = {"Neutral", "Vivid"};
        if (combo(m, "##pp", &preset, kPresets, 2, "Custom")) {
            extras::picture_preset(preset == 0 ? "neutral" : "vivid", &c);
            extras::set_picture_live(c);
            apply(host, m);
        }
        struct S { const char* label; const char* id; double* v; double lo, hi, step; const char* fmt; const char* help; };
        const S rows[] = {{"Contrast", "##ct", &c.contrast, 0.5, 1.5, 0.05, "%.2f", "Spreads the tones from mid grey; 1 is the game's own."},
                          {"Saturation", "##sa", &c.saturation, 0.0, 2.0, 0.05, "%.2f", "Colour intensity; 0 is grey, 1 the game's own."},
                          {"Black level", "##bl", &c.black, -0.5, 0.25, 0.01, "%.2f", "Below 0 pulls dark tones to black, above 0 lifts them."},
                          {"Gamma", "##gm", &c.gamma, 0.5, 2.0, 0.05, "%.2f", "Mid-tone brightness: above 1 brightens."}};
        for (const S& s : rows) {
            row(m, s.label, When::Live, s.help);
            bool d = false;
            const bool commit = slider(m, s.id, s.v, s.lo, s.hi, s.step, s.fmt, &d);
            if (d || commit) extras::set_picture_live(c);   // shows while dragged
            if (commit) apply(host, m);
        }
        end_rows();
    }
}

void graphics_page(UiHost& host, Menu& m) {
    resolution_group(m);
    upscaler_group(m);
    hdr_group(host, m);
    picture_group(host, m);
}

// ---- Frame rate -------------------------------------------------------------------------------------------------------------------------
constexpr int kFpsChoices[] = {-1, 0, 30, 60, 72, 90, 120, 144, 165, 240};
constexpr const char* kLatencyNames[] = {"Off", "Auto", "On", "Boost"};

void fps_name(int v, char* buf, size_t n) {
    if (v < 0) std::snprintf(buf, n, "Refresh rate");
    else if (v == 0) std::snprintf(buf, n, "Unlimited");
    else std::snprintf(buf, n, "%d fps", v);
}

void framerate_page(UiHost& host, Menu& m, const play::LiveStatus& live, gfx::Overlay& ov) {
    const ClockInfo ck = clock_info();
    section("The game's frame rate");
    ImGui::TextWrapped("The game steps its world by its own frame rate; the hooks that change it are installed at start.");
    if (begin_rows("game")) {
        const IniKey& k60 = *ini_key("fefw", "fps60");
        const IniKey& k120 = *ini_key("fefw", "fps120");
        row(m, "Gameplay frame rate", When::Restart,
            "30 is the game's own. 60 runs gameplay at 60 at the right speed (dialogue text types twice as fast). 120 needs a frame limit of 120 "
            "or more and a fast PC; frame-counted effects such as the dialogue typing run 4 times as fast.");
        if (!(ini_env(k60) || ini_env(k120))) {
            const auto is_on = [](const IniKey& k) { return normalized(k, ini_now(k)) == "1"; };
            int idx = is_on(k120) ? 2 : is_on(k60) ? 1 : 0;
            constexpr const char* kNames[] = {"30 (the game's own)", "60", "120"};
            if (combo(m, "##rate", &idx, kNames, 3)) {
                if (idx == 2) ini_put(m, k120, "1");
                else {
                    ini_put(m, k60, idx == 1 ? "1" : "0");
                    if (is_on(k120)) ini_put(m, k120, "0");
                }
            }
            const int running = ck.fps120 ? 2 : ck.fps60 ? 1 : 0;   // the hooks installed at start
            pending_note(idx != running, kNames[running]);
        } else {
            ImGui::TextDisabled("set by the environment (%s / %s)", config_env_name("fefw", "fps60").c_str(), config_env_name("fefw", "fps120").c_str());
        }
        constexpr const char* kSmooth[] = {"Auto (on at 120)", "On", "Off"};
        constexpr const char* kSmoothVals[] = {"auto", "1", "0"};
        ini_combo_row(m, *ini_key("fefw", "smooth_step"), "Smooth time step",
                      "Keeps the game clock exact when frames are uneven: the game's step plus a quarter of the time it still owes.", kSmooth,
                      kSmoothVals, 3);
        end_rows();
    }
    if (ck.valid)
        ImGui::TextDisabled("Game clock %.3fx real time over %d s (1.000 is right), target %d fps, display rate %d, step %.2f frames", ck.rate,
                            ck.window_s, ck.target, ck.display, static_cast<double>(ck.step));
    else
        ImGui::TextDisabled("Game clock: not running yet (title or loading)");

    play::DisplaySettings& d = m.edit.display;
    section("Presentation");
    if (begin_rows("pres")) {
        row(m, "Vsync", When::Live, "Off: no forced vsync, the lowest latency; works with G-Sync / FreeSync and the frame limit. On: the display paces.");
        if (check(m, "##vs", &d.vsync)) apply(host, m);
        row(m, "Frame limit", When::Live, "Refresh rate follows the display. The game's own pace (30 / 60 / 120) still holds under it.");
        std::vector<std::string> names;
        int idx = -1;
        for (int i = 0; i < static_cast<int>(std::size(kFpsChoices)); ++i) {
            char b[32];
            fps_name(kFpsChoices[i], b, sizeof b);
            names.emplace_back(b);
            if (kFpsChoices[i] == d.fps_cap) idx = i;
        }
        std::vector<const char*> ptrs;
        for (const std::string& s : names) ptrs.push_back(s.c_str());
        char cur[32];
        fps_name(d.fps_cap, cur, sizeof cur);
        if (combo(m, "##cap", &idx, ptrs.data(), static_cast<int>(ptrs.size()), cur)) {
            d.fps_cap = kFpsChoices[idx];
            apply(host, m);
        }
        if (ck.fps120 && d.fps_cap > 0 && d.fps_cap < 120) ImGui::TextColored(kOrange, "120 fps gameplay needs a limit of 120 or more.");
        row(m, "Low latency", When::Restart, "NVIDIA Reflex or AMD Anti-Lag 2, whichever the GPU has. Keep it off with frame generation.");
        int lat = static_cast<int>(m.edit.extras.latency.mode);
        if (combo(m, "##lat", &lat, kLatencyNames, 4)) {
            m.edit.extras.latency.mode = static_cast<extras::LatencyMode>(lat);
            apply(host, m);
        }
        pending_note(m.edit.extras.latency.mode != m.boot.extras.latency.mode, kLatencyNames[static_cast<int>(m.boot.extras.latency.mode)]);
        end_rows();
    }
    const FrameLimiter* lim = ov.context().limiter;
    ImGui::TextDisabled("Now: %.1f fps presented; frame limit %.1f, pacing to %.1f fps (the lower of the limit and the game's rate); present mode %s",
                        live.fps, lim ? lim->target_fps() : 0.0, lim ? lim->effective_fps() : 0.0, live.present_mode);
}

// ---- Audio ------------------------------------------------------------------------------------------------------------------------------
void audio_page(UiHost& host, Menu& m) {
    play::AudioSettings& a = m.edit.audio;
    section("Sound");
    if (begin_rows("aud")) {
        row(m, "Master volume", When::Live, "Everything the game plays.");
        double pct = a.volume * 100.0;
        bool drag = false;
        const bool commit = slider(m, "##vol", &pct, 0, 100, 5, "%.0f%%", &drag);
        if (drag || commit) {
            a.volume = std::clamp(pct / 100.0, 0.0, 1.0);
            audio::set_master_volume(static_cast<float>(a.volume));   // heard while dragged
        }
        if (commit) apply(host, m);
        row(m, "Mute in the background", When::Live, "Silent while the window is not in focus.");
        if (check(m, "##mute", &a.mute_unfocused)) apply(host, m);

        if (!m.audio_loaded) {
            m.audio_devices.clear();
            for (const audio::OutputDevice& dev : audio::list_output_devices())
                if (!dev.name.empty()) m.audio_devices.push_back(dev.name);
            m.audio_loaded = true;
        }
        row(m, "Output device", When::Restart, "The game opens its audio device once.");
        std::vector<const char*> names = {"System default"};
        for (const std::string& s : m.audio_devices) names.push_back(s.c_str());
        int idx = a.device.empty() || a.device == "default" ? 0 : -1;
        for (size_t i = 0; i < m.audio_devices.size(); ++i)
            if (a.device == m.audio_devices[i]) idx = static_cast<int>(i) + 1;
        if (combo(m, "##dev", &idx, names.data(), static_cast<int>(names.size()), a.device.c_str())) {
            a.device = idx == 0 ? "default" : m.audio_devices[static_cast<size_t>(idx - 1)];
            apply(host, m);
        }
        pending_note(a.device != m.boot.audio.device, m.boot.audio.device);
        end_rows();
    }
}

// ---- Controls ---------------------------------------------------------------------------------------------------------------------------
constexpr const char* kPadSrcLabels[play::kPadSrcCount] = {
    "A / Cross (bottom)", "B / Circle (right)", "X / Square (left)", "Y / Triangle (top)", "LB / L1", "RB / R1", "LT / L2", "RT / R2",
    "Menu / Options", "View / Create", "Left stick click", "Right stick click", "D-pad up", "D-pad down", "D-pad left", "D-pad right"};
constexpr const char* kPadChoiceNames[] = {"Default", "Nothing", "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Plus", "Minus",
                                           "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Left stick click", "Right stick click"};
constexpr hid::NpadButtonBit kPadChoiceBits[] = {hid::kBtnA,    hid::kBtnB,    hid::kBtnX,    hid::kBtnY,     hid::kBtnL,
                                                 hid::kBtnR,    hid::kBtnZL,   hid::kBtnZR,   hid::kBtnPlus,  hid::kBtnMinus,
                                                 hid::kBtnUp,   hid::kBtnDown, hid::kBtnLeft, hid::kBtnRight, hid::kBtnStickL,
                                                 hid::kBtnStickR};
constexpr int kPadChoiceCount = 18;
constexpr const char* kPromptNames[] = {"Switch (the game's own)", "Xbox", "PlayStation", "Keyboard and mouse", "Auto (the last device used)"};

uint64_t pad_choice_value(int c) { return c == 0 ? play::kPadDefault : c == 1 ? 0 : static_cast<uint64_t>(hid::btn(kPadChoiceBits[c - 2])); }

void controls_page(UiHost& host, Menu& m, const play::LiveStatus& live) {
    play::PadSettings& p = m.edit.pad;
    section("Controller");
    if (begin_rows("pad")) {
        row(m, "Face buttons", When::Live,
            "By label: the button printed A is the Switch A (Xbox layout). By position: the bottom button is the Switch B, as on a Switch pad.");
        int lay = p.label_abxy ? 0 : 1;
        constexpr const char* kLayout[] = {"By label (Xbox A = Switch A)", "By position (bottom = Switch B)"};
        if (combo(m, "##lay", &lay, kLayout, 2)) {
            p.label_abxy = lay == 0;
            apply(host, m);
        }
        row(m, "Button prompts", When::Live, "Which button icons the game shows ([prompts] style).");
        int ps = static_cast<int>(m.edit.prompts.style);
        if (combo(m, "##pr", &ps, kPromptNames, play::kPromptStyleCount)) {
            m.edit.prompts.style = static_cast<play::PromptStyle>(ps);
            apply(host, m);
        }
        row(m, "Left stick dead zone", When::Live, "How far the stick moves before it counts, as a share of its travel.");
        if (slider(m, "##dz", &p.stick_deadzone, 0.0, 0.5, 0.01, "%.2f")) apply(host, m);
        row(m, "Right stick dead zone", When::Live, "The same for the right stick (the camera).");
        if (slider(m, "##rdz", &p.right_deadzone, 0.0, 0.5, 0.01, "%.2f")) apply(host, m);
        row(m, "Left stick full tilt at", When::Live, "Lower it if the stick never reaches full speed (it tops out early).");
        if (slider(m, "##smax", &p.stick_max, 0.5, 1.0, 0.01, "%.2f")) apply(host, m);
        row(m, "Trigger threshold", When::Live, "Analog trigger travel that counts as ZL / ZR pressed.");
        if (slider(m, "##trig", &p.trigger_threshold, 0.05, 1.0, 0.05, "%.2f")) apply(host, m);
        row(m, "Rumble", When::Live, nullptr);
        if (check(m, "##rum", &p.rumble)) apply(host, m);
        row(m, "Rumble strength", When::Live, nullptr);
        if (slider(m, "##rums", &p.rumble_scale, 0.0, 2.0, 0.1, "%.1fx")) apply(host, m);
        end_rows();
    }
    if (live.pads == 0) ImGui::TextDisabled("No controller connected.");
    else ImGui::TextDisabled("%d connected: %s (rumble %s)", live.pads, live.pad_name.c_str(), live.pad_rumble ? "yes" : "no");

    section("Button mapping");
    ImGui::TextWrapped("What each controller button presses on the Switch pad. Default keeps the layout above.");
    if (begin_rows("map")) {
        for (int i = 0; i < play::kPadSrcCount; ++i) {
            uint64_t& v = p.remap[i];
            int sel = -1;
            for (int c = 0; c < kPadChoiceCount; ++c)
                if (pad_choice_value(c) == v) sel = c;
            ImGui::PushID(i);
            row(m, kPadSrcLabels[i], When::Live, "Left / right or A to change.");
            if (combo(m, "##map", &sel, kPadChoiceNames, kPadChoiceCount, "Custom (set in controls.ini)")) {
                v = pad_choice_value(sel);
                apply(host, m);
            }
            ImGui::PopID();
        }
        end_rows();
    }
    if (button(m, "Reset the mapping")) {
        for (uint64_t& v : p.remap) v = play::kPadDefault;
        apply(host, m);
    }
    ImGui::Spacing();
    ImGui::TextDisabled("This menu: F1, or Minus and Plus together on the pad. The game gets no input while it is open.");
}

// ---- Game -------------------------------------------------------------------------------------------------------------------------------
void game_page(UiHost& host, Menu& m) {
    section("Movies");
    if (begin_rows("mov")) {
        constexpr const char* kNames[] = {"Play them (AV1 on the CPU)", "Skip them"};
        constexpr const char* kVals[] = {"host", "skip"};
        ini_combo_row(m, *ini_key("media", "movies"), "Movies", "The game's movies are decoded on the CPU (dav1d). Skip makes each one end at once, as a skip does.",
                      kNames, kVals, 2);
        end_rows();
    }
    section("Files");
    ImGui::TextDisabled("Game settings: %s", config_file_path().empty() ? "(none)" : config_file_path().c_str());
    ImGui::TextDisabled("Controls and display: %s", host.settings_path().c_str());
    ImGui::TextDisabled("Every key: runtime/docs/CONFIG.md");
    section("About");
    play::draw_about_page(host.settings_path());
}

// ---- Debug ------------------------------------------------------------------------------------------------------------------------------
constexpr const char* kLevelNames[] = {"Errors", "Warnings", "Info (default)", "Debug", "Trace"};
constexpr const char* kLevelVals[] = {"error", "warn", "info", "debug", "trace"};

struct PhaseRow { int phase; const char* name; int depth; };
constexpr PhaseRow kPhases[] = {
    {kHpRenderReplay, "Render thread: replay (record and submit)", 0},
    {kHpRenderGpuWait, "waiting for a GPU slot", 1},
    {kHpRenderSubmit, "queue submit", 1},
    {kHpRenderUpload, "texture uploads", 1},
    {kHpRenderPipeline, "pipeline creation", 1},
    {kHpRenderLockWait, "waits on other threads", 1},
    {kHpRenderPresent, "Render thread: present", 0},
    {kHpRenderLimiter, "frame limiter wait", 1},
    {kHpRenderAcquire, "swapchain acquire", 1},
    {kHpRenderPresentEnd, "submit and vkQueuePresent", 1},
    {kHpRenderIdle, "Render thread: idle (waiting for the game)", 0},
    {kHpGameBackpressure, "Game: waiting for the render thread", 0},
    {kHpGameSyncWait, "Game: GPU sync waits", 0},
    {kHpGameSvc, "Game thread: system calls", 0},
    {kHpGameIpc, "service requests", 1},
    {kHpGameWait, "waits and sleeps", 1},
    {kHpFaults, "Write-watch faults (all threads)", 0},
    {kHpPoolImport, "Memory pool imports", 0},
};

void sample_timings(Menu& m, gfx::Renderer* r) {
    const double now = ImGui::GetTime();
    if (m.sample_at >= 0 && now - m.sample_at < 0.5) return;
    const uint64_t frames = r ? r->stats().frames : 0;
    const uint64_t df = frames - m.frames_prev;
    for (int i = 0; i < kHpCount; ++i) {
        const double t = hitch_phase_total_ms(i);
        if (m.sample_at >= 0 && df > 0) m.phase_ms[i] = (t - m.phase_prev[i]) / static_cast<double>(df);
        m.phase_prev[i] = t;
    }
    if (m.sample_at >= 0 && df > 0) m.frame_ms_avg = (now - m.sample_at) * 1000.0 / static_cast<double>(df);
    m.frames_prev = frames;
    m.sample_at = now;
}

void debug_page(UiHost& host, Menu& m, gfx::Overlay& ov) {
    gfx::Renderer* r = ov.context().renderer;
    section("Frame times");
    {
        static float ft[300];
        const size_t n = frame_times_recent(ft, 300);
        float mx = 0, sum = 0;
        for (size_t i = 0; i < n; ++i) {
            mx = std::max(mx, ft[i]);
            sum += ft[i];
        }
        std::vector<float> sorted(ft, ft + n);
        std::sort(sorted.begin(), sorted.end());
        const float p99 = n ? sorted[std::min(n - 1, static_cast<size_t>(static_cast<double>(n) * 0.99))] : 0.f;
        const float avg = n ? sum / static_cast<float>(n) : 0.f;
        char overlay[128];
        std::snprintf(overlay, sizeof overlay, "avg %.2f ms (%.1f fps)  99%% %.1f ms  worst %.1f ms", avg, avg > 0 ? 1000.0 / avg : 0.0, p99, mx);
        const float top = std::max(34.f, std::ceil(mx / 8.33f) * 8.33f);
        ImGui::PlotLines("##ft", ft, static_cast<int>(n), 0, overlay, 0.f, top, ImVec2(-FLT_MIN, px(110)));
        ImGui::TextDisabled("The last %d presented frames; the scale tops out at %.0f ms (16.7 ms = 60 fps, 33.3 ms = 30 fps).", static_cast<int>(n),
                            static_cast<double>(top));
    }

    section("Where the frame goes (ms per presented frame, last half second)");
    sample_timings(m, r);
    if (ImGui::BeginTable("phases", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupColumn("Phase", ImGuiTableColumnFlags_WidthStretch, 0.62f);
        ImGui::TableSetupColumn("ms / frame", ImGuiTableColumnFlags_WidthStretch, 0.19f);
        ImGui::TableSetupColumn("share of the frame", ImGuiTableColumnFlags_WidthStretch, 0.19f);
        ImGui::TableHeadersRow();
        for (const PhaseRow& p : kPhases) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (p.depth) ImGui::Indent(px(18));
            ImGui::TextUnformatted(p.name);
            if (p.depth) ImGui::Unindent(px(18));
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%.2f", m.phase_ms[p.phase]);
            ImGui::TableSetColumnIndex(2);
            if (m.frame_ms_avg > 0) ImGui::Text("%.0f%%", 100.0 * m.phase_ms[p.phase] / m.frame_ms_avg);
        }
        ImGui::EndTable();
    }
    if (r) {
        const gfx::RendererStats rs = r->stats();
        ImGui::Text("Frame %.2f ms on average. GPU, the present pass (output, scaling, this menu): %.2f ms (avg %.2f).", m.frame_ms_avg,
                    static_cast<double>(rs.gpu_ms_last), static_cast<double>(rs.gpu_ms_avg));
        const VkExtent2D e = r->extent();
        ImGui::TextDisabled("GPU %s; swapchain %u x %u, %u images, present mode %s; %llu frames, %llu swapchains", ov.context().device->gpu().name.c_str(),
                            e.width, e.height, r->image_count(), gfx::present_mode_name(r->present_mode()),
                            static_cast<unsigned long long>(rs.frames), static_cast<unsigned long long>(rs.swapchain_creates));
    }
    if (const extras::LowLatency* ll = extras::lowlat(); ll && ll->stats().enabled) {
        const extras::LowLatency::Stats st = ll->stats();
        ImGui::TextDisabled("%s: input to present %.2f ms, input to GPU end %.2f ms, sleep %.2f ms", ll->backend_name(), st.input_to_present_ms,
                            st.input_to_gpu_ms, st.sleep_ms_avg);
    }
    if (const int left = gfx::shader_backlog(); left > 0) ImGui::TextColored(kOrange, "Preparing shaders: %d left", left);
    if (button(m, "Write the last 30 s of frame times to the log")) {
        NXLOG_I(kTag, "frame times (F1 menu):\n%s", frame_times_summary(30.0).c_str());
        notify(m, "Frame time summary written to the log.");
    }

    section("Game clock");
    const ClockInfo ck = clock_info();
    if (ck.valid)
        ImGui::Text("%.3fx real time over %d s (1.000 is right); target %d fps, display rate %d, step %.2f frames", ck.rate, ck.window_s, ck.target,
                    ck.display, static_cast<double>(ck.step));
    else
        ImGui::TextDisabled("Not running yet (title or loading).");
    ImGui::TextDisabled("Hooks at start: fps60 %s, fps120 %s, smooth step %s", ck.fps60 ? "on" : "off", ck.fps120 ? "on" : "off", ck.smooth ? "on" : "off");

    section("Logging");
    if (begin_rows("log")) {
        const IniKey& clk = *ini_key("fefw", "clock_log");
        row(m, "Game clock log", When::Live, "A log line with the game clock's speed every this many seconds ([fefw] clock_log); 0 is off.");
        if (!env_locked(clk)) {
            int period = ck.period_s;
            if (islider(m, "##clk", &period, 0, 60, 5, period ? "every %d s" : "off")) {
                set_clock_log(period);
                ini_put(m, clk, std::to_string(period));
            }
        }
        const IniKey& lvl = *ini_key("log", "level");
        row(m, "Log level", When::Live, "The lowest level written to the log ([log] level).");
        if (!env_locked(lvl)) {
            int idx = static_cast<int>(log_level());
            if (combo(m, "##lvl", &idx, kLevelNames, 5)) {
                log_set_level(static_cast<LogLevel>(idx));
                ini_put(m, lvl, kLevelVals[idx]);
            }
        }
        constexpr const char* kOnOff[] = {"Off", "On"};
        constexpr const char* kOnOffVals[] = {"0", "1"};
        ini_combo_row(m, *ini_key("gfx", "log_fps"), "Frame rate log", "One line a second with the presented frame rate and the present pass's GPU time ([gfx] log_fps).",
                      kOnOff, kOnOffVals, 2);
        ini_combo_row(m, *ini_key("play", "log_status"), "Play status log", "One line a second with play mode's input state ([play] log_status).", kOnOff,
                      kOnOffVals, 2);
        constexpr const char* kSum[] = {"Off", "Every 5 s", "Every 10 s (default)", "Every 30 s", "Every 60 s"};
        constexpr const char* kSumVals[] = {"0", "5", "10", "30", "60"};
        ini_combo_row(m, *ini_key("diag", "hitch_summary_s"), "Frame summary log", "Frames, mean and 1% low fps, worst frame ([diag] hitch_summary_s).", kSum,
                      kSumVals, 5);
        row(m, "Low latency timings", When::Restart, "One line of Reflex / Anti-Lag timings a second ([latency] log_timings in controls.ini).");
        bool lt = m.edit.extras.latency.log_timings;
        if (check(m, "##lt", &lt)) {
            m.edit.extras.latency.log_timings = lt;
            apply(host, m);
        }
        pending_note(lt != m.boot.extras.latency.log_timings, m.boot.extras.latency.log_timings ? "on" : "off");
        end_rows();
    }
    ImGui::TextDisabled("Log: %llu errors, %llu warnings so far", static_cast<unsigned long long>(log_count(LogLevel::Error)),
                        static_cast<unsigned long long>(log_count(LogLevel::Warn)));
}

// ---- what waits for a restart -----------------------------------------------------------------------------------------------------------
std::string pending_list(Menu& m) {
    std::string s;
    auto add = [&](const char* what) { s += (s.empty() ? "" : ", ") + std::string(what); };
    for (const IniKey& k : kIni)
        if (ini_pending(m, k)) add(k.label);
    const play::Settings& e = m.edit;
    const play::Settings& b = m.boot;
    if (e.extras.hdr.mode != b.extras.hdr.mode) add("HDR output");
    if (e.extras.hdr.format != b.extras.hdr.format) add("HDR signal");
    if (e.extras.latency.mode != b.extras.latency.mode) add("low latency");
    if (e.extras.latency.log_timings != b.extras.latency.log_timings) add("latency log");
    if (e.audio.device != b.audio.device) add("audio device");
    return s;
}

}  // namespace

// ---- the window -------------------------------------------------------------------------------------------------------------------------
void settings_menu(play::UiHost& host, gfx::Overlay& ov) {
    Menu& m = menu();
    if (!m.loaded) {
        m.boot = host.settings();
        for (const IniKey& k : kIni) ini_boot(m, k);
        m.loaded = true;
    }
    const int frame = ImGui::GetFrameCount();
    const bool opened = frame != m.last_frame + 1;
    m.last_frame = frame;
    if (opened) {   // the gamepad cursor starts on the first row of the page shown, so A and the d-pad work at once
        m.focus_first = true;
        m.focus_tab = m.tab;
    }
    if (!ImGui::IsAnyItemActive()) m.edit = host.settings();   // the working copy follows the game (the counter hotkey, Alt+Enter)
    const play::LiveStatus live = host.status();

    // B or Escape go back; with nothing open or held they close the menu
    const bool back = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    if (back && !m.busy_last && !opened) ov.request_hide();
    // L / R switch tabs (not while a widget is held: L / R then tweak its speed)
    if (!ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) ? 1 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) ? -1 : 0;
        if (step) {
            m.tab_request = (m.tab + step + kTabCount) % kTabCount;
            m.focus_tab = m.tab_request;
            m.focus_first = true;
        }
    }

    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), disp, IM_COL32(0, 0, 0, 130));
    const float w = std::min(disp.x - px(32), std::max(px(720), std::min(px(1180), disp.x * 0.86f)));
    const float h = std::min(disp.y - px(32), std::max(px(480), std::min(px(860), disp.y * 0.88f)));
    ImGui::SetNextWindowPos(ImVec2(disp.x * 0.5f, disp.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
    if (opened) ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(10));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, px(5));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(px(8), px(4)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(18), px(14)));
    const ImGuiWindowFlags wf = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##fefw_menu", nullptr, wf)) {
        ImGui::TextColored(kAccent, "Fire Emblem: Fortune's Weave");
        ImGui::SameLine();
        ImGui::TextDisabled(" settings");
        const char* hint = "L / R tabs   A select   B close";
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::CalcTextSize(hint).x);
        ImGui::TextDisabled("%s", hint);

        m.help.clear();
        const float help_h = ImGui::GetTextLineHeightWithSpacing() * 2.2f;
        const float bottom = help_h + ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y * 3;
        if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons | ImGuiTabBarFlags_FittingPolicyShrink)) {
            for (int t = 0; t < kTabCount; ++t) {
                char label[48];
                std::snprintf(label, sizeof label, "  %s  ###tab%d", kTabNames[t], t);
                if (!ImGui::BeginTabItem(label, nullptr, m.tab_request == t ? ImGuiTabItemFlags_SetSelected : 0)) continue;
                m.tab = t;
                ImGui::BeginChild("##page", ImVec2(0, -bottom), ImGuiChildFlags_NavFlattened);
                ImGui::PushItemWidth(-FLT_MIN);
                switch (t) {
                    case kTabDisplay: display_page(host, m, live); break;
                    case kTabGraphics: graphics_page(host, m); break;
                    case kTabFrameRate: framerate_page(host, m, live, ov); break;
                    case kTabAudio: audio_page(host, m); break;
                    case kTabControls: controls_page(host, m, live); break;
                    case kTabGame: game_page(host, m); break;
                    case kTabDebug: debug_page(host, m, ov); break;
                }
                ImGui::PopItemWidth();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            m.tab_request = -1;
            ImGui::EndTabBar();
        }

        // bottom: the row's description, the notice or what waits for a restart, Close
        ImGui::Separator();
        ImGui::PushTextWrapPos(0.f);
        if (!m.help.empty()) ImGui::TextUnformatted(m.help.c_str());
        else ImGui::TextDisabled("Changes apply at once and are saved. Rows marked restart apply when the game starts again.");
        ImGui::PopTextWrapPos();
        ImGui::SetCursorPosY(ImGui::GetWindowHeight() - ImGui::GetStyle().WindowPadding.y - ImGui::GetFrameHeight());
        const std::string waits = pending_list(m);
        if (!m.notice.empty() && ImGui::GetTime() < m.notice_until) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(m.notice_err ? kRed : kGreen, "%s", m.notice.c_str());
        } else if (!waits.empty()) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kOrange, "Restart the game to apply: %s", waits.c_str());
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("Saved to %s and %s", config_file_path().c_str(), host.settings_path().c_str());
        }
        const char* close = "Close";
        const float bw = ImGui::CalcTextSize(close).x + ImGui::GetStyle().FramePadding.x * 6;
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bw);
        if (ImGui::Button(close, ImVec2(bw, 0))) ov.request_hide();
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    m.busy_last = ImGui::IsAnyItemActive() || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
    static const bool debug_nav = config_get_bool("menu", "debug_nav", false);   // [menu] debug_nav: log the gamepad cursor (test aid)
    if (debug_nav) {
        ImGuiContext& g = *GImGui;
        static ImGuiID last_nav = 1;
        static bool last_pop = false;
        const bool pop = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
        if (g.NavId != last_nav || pop != last_pop || opened)
            NXLOG_I(kTag, "nav: id %08x window %s cursor %d active %08x popup %d focus_first %d tab %d", g.NavId, g.NavWindow ? g.NavWindow->Name : "-",
                    g.NavCursorVisible ? 1 : 0, g.ActiveId, pop ? 1 : 0, m.focus_first ? 1 : 0, m.tab);
        last_nav = g.NavId;
        last_pop = pop;
    }
}

}  // namespace nxrt::games::fefw
