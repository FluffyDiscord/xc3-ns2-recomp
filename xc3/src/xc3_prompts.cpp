// SPDX-License-Identifier: GPL-3.0-or-later
// The Xbox / PlayStation / Switch face-button icons of Xenoblade Chronicles 3 (Switch 2 Edition): [prompts] style in controls.ini (the F1 menu's
// Controller page) is applied live to the game's two button atlases. The work is in xc3_prompts_live.h; the rest of this API stays what
// xc3_boot.cpp was written against (is_active() stays false). swap_confirm_active() is the one answer the pad mapping and the icons share.
#include <cstdint>

#include "xc3_prompts.h"
#include "xc3_prompts_live.h"

namespace xc3::prompts {

void set_main_base(uint64_t main_base) { detail::g_main_base.store(main_base, std::memory_order_relaxed); }
void note_pad_kind(int) {}
bool is_active() { return false; }
bool swap_confirm_active() { return detail::confirm_swap_now(nxrt::play::live_pad_config()); }
bool keyboard_style_active() { return false; }
void note_last_device(int) {}

// Called once per rendered frame from the HUD callback: starts the watcher thread on the first one (it does nothing twice).
void tick() { start_watcher(); }

void shutdown() { detail::g_stop.store(true, std::memory_order_relaxed); }

}  // namespace xc3::prompts
