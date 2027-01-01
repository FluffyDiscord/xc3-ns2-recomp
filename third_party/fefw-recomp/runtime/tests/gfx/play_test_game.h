// SPDX-License-Identifier: GPL-3.0-or-later
// The games the play mode tests register: Xenoblade 3 with the factory settings xc3_boot registers, and a scope that puts the test
// executable's own game (NXRT_TEST_GAME) back.
#pragma once

#include "nxrt/game.h"
#include "xc3ns2/xc3ns2_play_defaults.h"

namespace nxtest {

class RegisteredGame {
public:
    explicit RegisteredGame(const nxrt::game::Info& info) : previous_(nxrt::game::current()) { nxrt::game::set_current(&info); }
    ~RegisteredGame() { nxrt::game::set_current(previous_); }
    RegisteredGame(const RegisteredGame&) = delete;
    RegisteredGame& operator=(const RegisteredGame&) = delete;

private:
    const nxrt::game::Info* previous_;
};

inline const nxrt::game::Info& xenoblade_info() {
    static const nxrt::game::Info info = [] {
        nxrt::game::Info xenoblade;
        xenoblade.id = "xc3ns2";
        xenoblade.play_defaults = &nxrt::games::xc3ns2::play_defaults();
        return xenoblade;
    }();
    return info;
}

}  // namespace nxtest
