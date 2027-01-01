// SPDX-License-Identifier: GPL-3.0-or-later
// Play mode settings page (src/gfx/play/play_ui.cpp) drawn headless: ImGui without a renderer or platform backend, a few frames
// at a time, against a fake host. Tabs are opened with the pad's R1, as a player does.
#include "test_framework.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"
#include "nxrt/input_source.h"
#include "play/play_ui.h"
#include "play_test_game.h"

NXTEST_GROUP(play_ui)

namespace {

namespace play = nxrt::play;
namespace hid = nxrt::hid;

// Records what the page asks of the host and answers from fields the test sets.
class FakeHost final : public play::UiHost {
public:
    play::Settings settings_ = play::default_settings();
    play::LiveStatus status_;
    std::vector<play::InputId> queued;   // capture results, handed out one per poll
    bool capturing_ = false;
    int applies = 0, begins = 0, cancels = 0;
    play::Settings last_applied;

    play::Settings settings() const override { return settings_; }
    play::Settings factory() const override { return play::default_settings(); }
    void apply(const play::Settings& s) override {
        applies++;
        last_applied = s;
    }
    play::LiveStatus status() const override { return status_; }
    std::string settings_path() const override { return "test_settings.ini"; }
    void begin_capture() override {
        begins++;
        capturing_ = true;
    }
    bool capturing() const override { return capturing_; }
    bool capture_result(play::InputId* out) override {
        if (queued.empty()) return false;
        *out = queued.front();
        queued.erase(queued.begin());
        capturing_ = false;
        return true;
    }
    void cancel_capture() override {
        cancels++;
        capturing_ = false;
    }
};

// One ImGui context without a backend, for the page of Xenoblade 3. ImGui 1.92 without RendererHasTextures builds the font atlas on
// request, so it is built here.
struct Headless {
    const nxtest::RegisteredGame registered{nxtest::xenoblade_info()};

    Headless() {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280, 720);
        io.DeltaTime = 1.0f / 60.0f;
        io.IniFilename = nullptr;   // no imgui.ini in the working directory
        io.LogFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        unsigned char* px = nullptr;
        int w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&px, &w, &h);
    }
    ~Headless() { ImGui::DestroyContext(); }
};

// Draws n frames of the Controls window with the settings page inside it.
void run_frames(play::UiHost& host, int n) {
    for (int i = 0; i < n; ++i) {
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(640, 720), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Controls")) play::draw_settings_page(host);
        ImGui::End();
        ImGui::Render();
    }
}

// Draws one frame and returns the text the page wrote into it.
std::string draw_frame_text(play::UiHost& host) {
    std::string text;
    ImGui::NewFrame();
    if (ImGui::Begin("Controls")) {
        ImGui::LogToBuffer();
        play::draw_settings_page(host);
        text = ImGui::GetCurrentContext()->LogBuffer.c_str();
        ImGui::LogFinish();
    }
    ImGui::End();
    ImGui::Render();
    return text;
}

constexpr int kTabCount = 6;

// Returns true when the last frame drew this tab: its rows are a child window whose id has the tab's id on the stack.
bool is_tab_open(const char* tab) {
    const ImGuiWindow* page = ImGui::FindWindowByName("Controls");
    if (!page) return false;
    const char* const rows = "##rows_pane";
    const ImGuiID rows_id = ImHashStr(rows, 0, ImHashStr(tab, 0, page->ID));
    char name[128];
    std::snprintf(name, sizeof name, "%s/%s_%08X", page->Name, rows, rows_id);
    const ImGuiWindow* pane = ImGui::FindWindowByName(name);
    return pane && pane->LastFrameActive == ImGui::GetFrameCount();
}

// Presses R1 until the tab is the open one. Returns false when a whole round did not reach it.
bool open_tab(play::UiHost& host, const char* tab) {
    for (int press = 0; press < kTabCount && !is_tab_open(tab); ++press) {
        ImGui::GetIO().AddKeyEvent(ImGuiKey_GamepadR1, true);
        run_frames(host, 1);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_GamepadR1, false);
        run_frames(host, 1);
    }
    return is_tab_open(tab);
}

// Draws every tab: one frame so the page exists, then each tab is opened in turn with two more frames, and checked to be the open one.
// The page goes back to its first tab, which it keeps for the life of the process. Returns false when a tab did not open.
bool draw_all_tabs(play::UiHost& host) {
    static const char* const kTabs[kTabCount] = {"tab_display", "tab_graphics", "tab_audio", "tab_controls", "tab_gameplay", "tab_overlay"};
    bool ok = true;
    run_frames(host, 1);
    for (const char* t : kTabs) {
        const bool opened = open_tab(host, t);
        run_frames(host, 2);
        if (!opened || !is_tab_open(t)) {
            std::printf("    tab did not open: %s\n", t);
            ok = false;
        }
    }
    return open_tab(host, kTabs[0]) && ok;
}

}  // namespace

NXTEST(default_settings_draw_20_frames) {
    Headless ui;
    FakeHost host;
    run_frames(host, 20);
    CHECK_EQ(host.applies, 0);   // drawing never applies by itself
    CHECK_EQ(host.begins, 0);
}

NXTEST(every_tab_draws_with_default_settings) {
    Headless ui;
    FakeHost host;
    CHECK(draw_all_tabs(host));
    CHECK_EQ(host.applies, 0);
    CHECK_EQ(host.begins, 0);
}

// The page keeps its working copy for the life of the process, so the binding counts run in a fresh process each.
NXTEST_CHILD(play_ui_empty_bindings) {
    Headless ui;
    FakeHost host;
    host.settings_.bindings.clear();
    return draw_all_tabs(host) ? 0 : 1;
}

NXTEST_CHILD(play_ui_300_bindings) {
    Headless ui;
    FakeHost host;
    host.settings_.bindings.clear();
    for (int i = 0; i < 300; ++i) {
        play::Binding b;
        b.in.kind = play::InKind::Key;
        b.in.code = 4 + i % 26;   // SDL scancodes of the letters
        b.ctx = (i % 2) ? play::Ctx::All : play::Ctx::Menu;   // the layers and an action the Controls tab lists
        b.act = play::Act::BtnA;
        b.trig = play::Trig::Tap;
        b.ms = 200;
        host.settings_.bindings.push_back(b);
    }
    return draw_all_tabs(host) ? 0 : 1;
}

NXTEST(bindings_empty_and_300_each_in_fresh_process) {
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const char* kids[] = {"play_ui_empty_bindings", "play_ui_300_bindings"};
    for (const char* k : kids) {
        // cmd /c strips the outer pair of quotes, so the whole command is wrapped in one more pair.
        const std::string cmd = std::string("\"\"") + exe + "\" --child " + k + "\"";
        const int rc = std::system(cmd.c_str());
        CHECK_MSG(rc == 0, std::string("child ") + k + " returned " + std::to_string(rc));
    }
}

NXTEST(status_values_draw) {
    Headless ui;
    FakeHost host;
    host.status_.fps = 59.94;
    host.status_.pads = 1;
    host.status_.pad_name = "Test pad";
    host.status_.pad_gyro = true;
    host.status_.refresh_hz = 60.0f;
    host.status_.window_mode = "windowed";
    host.status_.present_mode = "fifo";
    host.status_.width = 1280;
    host.status_.height = 720;
    host.status_.aim = "aim on";
    host.status_.input_calls = 0;
    CHECK(draw_all_tabs(host));
    host.status_.input_calls = 5;
    host.status_.out.buttons = hid::btn(hid::kBtnA);
    host.status_.out.ly = 1.0f;
    CHECK(draw_all_tabs(host));
    CHECK_EQ(host.applies, 0);
}

NXTEST(capture_hint_and_result_are_consumed) {
    Headless ui;
    FakeHost host;
    host.begin_capture();   // the host is capturing: the page shows the hint line
    run_frames(host, 3);
    play::InputId key;
    key.kind = play::InKind::Key;
    key.code = 4;
    host.queued.push_back(key);
    run_frames(host, 1);
    CHECK(host.queued.empty());   // the page takes the result even when it did not ask for one
    CHECK_EQ(host.applies, 0);
}

// The frame rate counter is live: the game's hotkey can flip fps.show after the page has loaded. Drawing every tab after that must not
// hand anything to the host, and the page keeps drawing.
NXTEST(fps_flip_after_load_draws_without_apply) {
    Headless ui;
    FakeHost host;
    CHECK(draw_all_tabs(host));
    host.settings_.fps.show = true;
    host.settings_.fps.corner = play::Corner::BottomRight;
    CHECK(draw_all_tabs(host));
    CHECK_EQ(host.applies, 0);
    CHECK_EQ(host.begins, 0);
}

// Graphics options that only apply at the next start (debanding, texture quality, shader prewarm, GPU memory, GPU waits) say so in the
// explanation next to them.
NXTEST(restart_only_graphics_options_say_so) {
    Headless ui;
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    FakeHost host;
    run_frames(host, 1);
    REQUIRE(open_tab(host, "tab_graphics"));

    std::set<ImGuiID> restart_options;
    for (int step = 0; step < 40; ++step) {
        const ImGuiContext* ctx = ImGui::GetCurrentContext();
        const std::string text = draw_frame_text(host);
        const bool says_restart = text.find("需重启游戏后生效") != std::string::npos || text.find("Applies after restart") != std::string::npos;
        const bool on_an_option = ctx->NavWindow && std::strstr(ctx->NavWindow->Name, "##rows_pane");
        if (says_restart && on_an_option) restart_options.insert(ctx->NavId);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_GamepadDpadDown, true);
        run_frames(host, 1);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_GamepadDpadDown, false);
        run_frames(host, 2);
    }
    CHECK_MSG(restart_options.size() >= 5u, std::to_string(restart_options.size()) + " options say so");
    CHECK_EQ(host.applies, 0);
    CHECK(open_tab(host, "tab_display"));
}

NXTEST(gamepad_dpad_nav_stays_in_rows_pane) {
    Headless ui;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    FakeHost host;

    auto draw_once = [&](bool first_open) {
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(1280, 720), ImGuiCond_Always);
        if (first_open) ImGui::SetNextWindowFocus();
        if (ImGui::Begin("##xc3_settings_modal")) {
            ImGui::Button("Quit game");
            ImGui::SameLine();
            ImGui::Button("Close");
            play::draw_settings_page(host);
        }
        ImGui::End();
        ImGui::Render();
    };
    auto press_key = [&](ImGuiKey key) {
        for (int f = 0; f < 3; ++f) {
            io.AddKeyEvent(key, f == 0);
            draw_once(false);
        }
    };

    draw_once(true);
    draw_once(false);
    draw_once(false);

    ImGuiContext* ctx = ImGui::GetCurrentContext();
    REQUIRE(ctx->NavWindow != nullptr);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    const ImGuiID id0 = ctx->NavId;
    CHECK(id0 != 0);

    // D-pad Down moves to card 2 inside ##rows_pane, never wiping NavId or escaping to ##xc3_settings_modal.
    press_key(ImGuiKey_GamepadDpadDown);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    const ImGuiID id1 = ctx->NavId;
    CHECK(id1 != 0);
    CHECK(id1 != id0);

    // D-pad Right then Left adjusts card 2's value without moving focus out of card 2.
    press_key(ImGuiKey_GamepadDpadRight);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    CHECK_EQ(ctx->NavId, id1);
    press_key(ImGuiKey_GamepadDpadLeft);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    CHECK_EQ(ctx->NavId, id1);
    press_key(ImGuiKey_GamepadDpadUp);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    CHECK_EQ(ctx->NavId, id0);
    press_key(ImGuiKey_GamepadDpadDown);
    CHECK_EQ(ctx->NavId, id1);

    // R1 switches to Graphics tab and keeps focus inside the new tab's ##rows_pane; Down moves through multiple cards.
    press_key(ImGuiKey_GamepadR1);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    const ImGuiID tab2_id0 = ctx->NavId;
    CHECK(tab2_id0 != 0);

    press_key(ImGuiKey_GamepadDpadDown);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    const ImGuiID tab2_id1 = ctx->NavId;
    CHECK(tab2_id1 != 0);
    CHECK(tab2_id1 != tab2_id0);

    press_key(ImGuiKey_GamepadDpadDown);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    CHECK(ctx->NavId != 0);
    CHECK(ctx->NavId != tab2_id1);

    // Step across to Controls tab (Display -> Graphics -> Audio -> Controls) and verify Down crosses all cards + skips monitor lamps cleanly.
    press_key(ImGuiKey_GamepadR1);
    press_key(ImGuiKey_GamepadR1);
    CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
    ImGuiID prev_ctrl = ctx->NavId;
    CHECK(prev_ctrl != 0);
    for (int step = 0; step < 8; ++step) {
        press_key(ImGuiKey_GamepadDpadDown);
        CHECK(std::strstr(ctx->NavWindow->Name, "##rows_pane") != nullptr);
        CHECK(ctx->NavId != 0);
        CHECK(ctx->NavId != prev_ctrl);
        prev_ctrl = ctx->NavId;
    }

    // ZR (GamepadR2) applies & saves settings cleanly from gamepad.
    press_key(ImGuiKey_GamepadR2);
    CHECK(host.applies >= 1);
}
