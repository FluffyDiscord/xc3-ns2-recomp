// SPDX-License-Identifier: GPL-3.0-or-later
// Xenoblade Chronicles 3 - Switch 2 Edition: the factory keyboard/mouse scheme and settings of play mode (nxrt/game.h
// Info::play_defaults). Registered by xc3/src/xc3_boot.cpp and by the play mode tests. Needs src/gfx/play on the include path.
#pragma once

#include "play_types.h"

namespace nxrt::games::xc3ns2 {

// ---- the keyboard/mouse scheme the game starts with ---------------------------------------------------------------
// Play mode already feeds the binding engine (src/gfx/play/play_engine.h) from the SDL event pump and merges its
// Switch-pad output into every snapshot, for any game. XC3 had no factory bindings, so the engine had nothing to
// apply and the hardcoded keys in xc3_boot's LiveInput were the only way in. These are the defaults a fresh controls.ini
// is written with, and every one of them can be changed in the F1 page (controls.ini is the file that page edits).
inline constexpr const char* kPlaySettingsText = R"INI(
[meta]
defaults_rev = 14

[bindings.all]
# movement: WASD and the arrow keys
W = move_forward
S = move_back
A = move_left
D = move_right
Up = move_forward
Down = move_back
Left = move_left
Right = move_right
# camera by keyboard; the mouse drives the stick separately (see LiveInput)
I = look_up
K = look_down
J = look_left
L = look_right
# attack / confirm (A): E, and the left mouse button the way a PC port does it
E = btn_a
Mouse1 = btn_a
Return = btn_a
# jump / cancel (B)
Space = btn_b
Backspace = btn_b
Escape = btn_b
# lock-on (R): F. It used to be the right mouse button, but that button is the natural cancel in a menu (see [bindings.menu] in the
# settings file), and one button cannot be both without a menu/field context this game did not have.
# the face buttons on the number row; Q/R page the arts palette (ZL/ZR)
1 = btn_y
2 = btn_a
3 = btn_b
4 = btn_x
Q = btn_zl
R = btn_zr
# the shoulders; F is the lock-on above, so the left shoulder sits on G
G = btn_l
F = btn_r
# menu (Tab), map / minus (V); Esc stays cancel (B), which is what people expect. M carries the left-stick click.
Tab = btn_plus
V = btn_minus
M = btn_lstick
# the wheel scrolls up/down; Z/C drive d-pad left/right (blade switch, party commands, menus)
WheelUp = dpad_up
WheelDown = dpad_down
Z = dpad_left
C = dpad_right
# stick clicks (the left one sits on M, see above)
Left Ctrl = btn_rstick

[bindings.menu]
# Keyboard/mouse only: play mode picks this context from the game's own menu state, and a pad never sees it. One physical key then
# means two things - A/D select in a menu and move in the field, the right button cancels in a menu and does nothing in the field
# (lock-on is F) - and the wheel sends both axes, because a vertical list ignores left/right and a horizontal row ignores up/down.
# Both wheel directions are listed here: a binding of this section replaces the [bindings.all] one for the same input.
WheelUp = dpad_up
WheelUp = dpad_left
WheelDown = dpad_down
WheelDown = dpad_right
A = dpad_left
D = dpad_right
Mouse3 = btn_b

[mouse]
# The mouse drives the camera and its buttons are bound above, so it must not also act as a menu pointer: with
# menu_cursor on, the game's touch path takes the left click before the binding sees it, and Mouse1 = btn_a does
# nothing (issue #69). Set it back to 1 to use the mouse as a pointer in menus.
menu_cursor = 0

[display]
# 16x anisotropic filtering keeps angled ground/distant textures sharp at negligible GPU cost (issue #79).
anisotropy = 16
)INI";

// The `all` layer, not `play`: play mode takes the engine's context from the game table's frame callback, and XC3
// declares no frame-step site, so the context never leaves `menu` - a `play` binding would never apply.
//
// controls.ini files written before those bindings existed carry empty [bindings.*] sections, and an empty section
// means "this file is the whole truth", so the factory text above never reaches them. The additions are what play
// mode appends to such a file (defaults_rev 3 -> 4), keeping the old one as .bak.
inline constexpr play::GameDefaultAddition kPlayAdditions[] = {
    {7, play::Ctx::All, "W", play::Act::MoveForward},
    {7, play::Ctx::All, "S", play::Act::MoveBack},
    {7, play::Ctx::All, "A", play::Act::MoveLeft},
    {7, play::Ctx::All, "D", play::Act::MoveRight},
    {7, play::Ctx::All, "Up", play::Act::MoveForward},
    {7, play::Ctx::All, "Down", play::Act::MoveBack},
    {7, play::Ctx::All, "Left", play::Act::MoveLeft},
    {7, play::Ctx::All, "Right", play::Act::MoveRight},
    {7, play::Ctx::All, "I", play::Act::LookUp},
    {7, play::Ctx::All, "K", play::Act::LookDown},
    {7, play::Ctx::All, "J", play::Act::LookLeft},
    {7, play::Ctx::All, "L", play::Act::LookRight},
    {7, play::Ctx::All, "E", play::Act::BtnA},
    {7, play::Ctx::All, "Mouse1", play::Act::BtnA},
    {7, play::Ctx::All, "Return", play::Act::BtnA},
    {7, play::Ctx::All, "Space", play::Act::BtnB},
    {7, play::Ctx::All, "Backspace", play::Act::BtnB},
    {7, play::Ctx::All, "Escape", play::Act::BtnB},
    {7, play::Ctx::All, "Mouse3", play::Act::BtnR},
    {11, play::Ctx::All, "M", play::Act::BtnLStick},
    {10, play::Ctx::All, "WheelUp", play::Act::DpadUp},
    {10, play::Ctx::All, "WheelDown", play::Act::DpadDown},
    {13, play::Ctx::All, "Z", play::Act::DpadLeft},
    {13, play::Ctx::All, "C", play::Act::DpadRight},
    {13, play::Ctx::All, "V", play::Act::BtnMinus},
    {9, play::Ctx::All, "1", play::Act::BtnY},
    {9, play::Ctx::All, "2", play::Act::BtnA},
    {9, play::Ctx::All, "3", play::Act::BtnB},
    {9, play::Ctx::All, "4", play::Act::BtnX},
    {7, play::Ctx::All, "Q", play::Act::BtnZL},
    {7, play::Ctx::All, "R", play::Act::BtnZR},
    {7, play::Ctx::All, "F", play::Act::BtnL},
    {7, play::Ctx::All, "G", play::Act::BtnR},
    {7, play::Ctx::All, "Tab", play::Act::BtnPlus},
    {7, play::Ctx::All, "M", play::Act::BtnMinus},
    {8, play::Ctx::All, "V", play::Act::BtnLStick},
    {7, play::Ctx::All, "Left Ctrl", play::Act::BtnRStick},
};

// Readable names for the slots the F1 rebind page lists. The settings-file key stays act_info(a).name ("btn_a"); these
// are only what the page shows, so "1 = Y" reads as "Y" and "Mouse3 = R" as "锁定 (R)".
inline constexpr play::GameActLabel kPlayLabels[] = {
    {play::Act::MoveForward, "前进", "移动"},
    {play::Act::MoveBack, "后退", "移动"},
    {play::Act::MoveLeft, "左移", "移动"},
    {play::Act::MoveRight, "右移", "移动"},
    {play::Act::LookUp, "视角上", "视角"},
    {play::Act::LookDown, "视角下", "视角"},
    {play::Act::LookLeft, "视角左", "视角"},
    {play::Act::LookRight, "视角右", "视角"},
    {play::Act::BtnA, "确认 / 攻击 (A)", "按键"},
    {play::Act::BtnB, "取消 / 跳跃 (B)", "按键"},
    {play::Act::BtnX, "X", "按键"},
    {play::Act::BtnY, "Y", "按键"},
    {play::Act::BtnL, "L", "按键"},
    {play::Act::BtnR, "锁定 (R)", "按键"},
    {play::Act::BtnZL, "ZL (技能盘翻页)", "按键"},
    {play::Act::BtnZR, "ZR (技能盘翻页)", "按键"},
    {play::Act::BtnPlus, "菜单 (+)", "按键"},
    {play::Act::BtnMinus, "地图 (-)", "按键"},
    {play::Act::BtnLStick, "左摇杆按下", "按键"},
    {play::Act::BtnRStick, "右摇杆按下", "按键"},
    {play::Act::DpadUp, "十字键 上", "按键"},
    {play::Act::DpadDown, "十字键 下", "按键"},
    {play::Act::DpadLeft, "十字键 左", "按键"},
    {play::Act::DpadRight, "十字键 右", "按键"},
};

inline const play::GameVocabulary& play_vocabulary() {
    static const play::GameVocabulary v = [] {
        play::GameVocabulary g;
        g.labels = kPlayLabels;
        g.label_count = static_cast<unsigned>(sizeof kPlayLabels / sizeof kPlayLabels[0]);
        return g;
    }();
    return v;
}
// Settings a later revision changed, for a controls.ini that still holds the old factory value: the mouse pointer
// (rev 12) was on by default until the keyboard/mouse scheme made it take the left click.
inline constexpr play::GameDefaultChange kPlayChanges[] = {
    {12, "mouse", "menu_cursor", "1", "0"},
    {13, "display", "anisotropy", "0", "16"},
};

// No title-registered live toggles: the Xenoblade Chronicles DE party-leader switch does not exist in this game.

inline const play::GameDefaults& play_defaults() {
    static const play::GameDefaults d = [] {
        play::GameDefaults g;
        g.settings_text = kPlaySettingsText;
        g.defaults_rev = 14;
        g.additions = kPlayAdditions;
        g.addition_count = static_cast<unsigned>(sizeof kPlayAdditions / sizeof kPlayAdditions[0]);
        g.vocabulary = &play_vocabulary();
        g.changes = kPlayChanges;
        g.change_count = static_cast<unsigned>(sizeof kPlayChanges / sizeof kPlayChanges[0]);
        return g;
    }();
    return d;
}

}  // namespace nxrt::games::xc3ns2
