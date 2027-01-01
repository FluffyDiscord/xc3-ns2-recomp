// SPDX-License-Identifier: GPL-3.0-or-later
#include "nxrt/screen_clock.h"

#include <algorithm>
#include <bit>
#include <cmath>

#include "nxrt/log.h"

namespace nxrt {

ScreenClock& screen_clock() {
    static ScreenClock clock;
    return clock;
}

void ScreenClock::forget() {
    wait_count_ = 0;
    newest_ = {};
    last_refresh_.reset();
}

void ScreenClock::start_over(double shortest_ns) {
    forget();
    shortest_ns_ = shortest_ns;
    longer_ns_ = 0.0;
    reported_ = {};
    whole_steps_ = ~uint64_t{0};
    is_variable_ = false;
}

void ScreenClock::set_refresh(double shortest_ns) {
    std::lock_guard<std::mutex> lk(mu_);
    const auto is_correction_of = [&](double known_ns) { return shortest_ns > 0.0 && std::abs(shortest_ns - known_ns) < 0.01 * shortest_ns; };
    const bool is_longer = shortest_ns_ > 0.0 && shortest_ns > shortest_ns_;
    if (is_correction_of(shortest_ns_)) {
        shortest_ns_ = shortest_ns;
        longer_ns_ = 0.0;
    } else if (is_longer) {
        if (!is_correction_of(longer_ns_)) longer_since_ = reported_.frame;
        longer_ns_ = shortest_ns;
    } else {
        start_over(shortest_ns);
    }
}

// On a fixed refresh, two pictures are whole refreshes apart (after a stutter, some reports are not). With VRR they are not, and NVIDIA's
// driver repeats old times.
void ScreenClock::tell_vrr_apart(uint64_t frame, uint64_t shown_ns) {
    constexpr int kFewestOnFixed = 48;   // of 64
    const Shown last = reported_;
    reported_ = {frame, shown_ns};
    if (last.frame == 0 || last.frame + 1 != frame) return;
    const double refreshes = (static_cast<double>(shown_ns) - static_cast<double>(last.ns)) / shortest_ns_;
    const double whole = std::round(refreshes);
    const bool is_whole = whole >= 1.0 && std::abs(refreshes - whole) < 0.02 + 0.001 * whole;
    whole_steps_ = whole_steps_ << 1 | (is_whole ? 1 : 0);
    const int count = std::popcount(whole_steps_);
    const bool is_variable = is_variable_ ? count < 64 : count < kFewestOnFixed;
    if (is_variable == is_variable_) return;
    is_variable_ = is_variable;
    forget();
    NXLOG_I("gfx", "screen times: %s", is_variable ? "VRR, the game takes the measured frame lengths" : "whole refreshes, no VRR");
}

void ScreenClock::note_shown(uint64_t frame, uint64_t shown_ns) {
    constexpr uint64_t kLastingFrames = 64;
    std::lock_guard<std::mutex> lk(mu_);
    if (shortest_ns_ <= 0.0 || frame <= reported_.frame) return;
    const bool stays_longer = longer_ns_ > 0.0 && frame > longer_since_ + kLastingFrames;
    if (stays_longer) start_over(longer_ns_);
    tell_vrr_apart(frame, shown_ns);
    const Shown last = newest_;
    const bool can_follow = !is_variable_ && frame > last.frame && shown_ns > last.ns;
    if (!can_follow) return;
    const double passed = last.frame == 0 ? 0.0 : static_cast<double>(shown_ns - last.ns) / shortest_ns_;
    newest_ = {frame, shown_ns, last.refresh + std::llround(passed)};
    const Frame& started = frames_[frame % frames_.size()];
    if (started.id != frame) return;
    waits_[wait_count_ % waits_.size()] = static_cast<int64_t>(shown_ns - started.start_ns);
    ++wait_count_;
}

std::optional<int64_t> ScreenClock::predict_refresh(uint64_t frame) const {
    constexpr size_t kFewestWaits = 16;
    constexpr double kTimestampNoise = 0.02;   // of a refresh
    const bool can_predict = wait_count_ >= kFewestWaits && frame > newest_.frame && frame - newest_.frame < frames_.size() / 2;
    if (!can_predict) return std::nullopt;
    // @invariant the shortest wait: a longer one holds time in which a finished frame waited for its refresh
    const int64_t wait = *std::min_element(waits_.begin(), waits_.begin() + (std::min)(wait_count_, waits_.size()));
    int64_t refresh = newest_.refresh;
    for (uint64_t id = newest_.frame + 1; id <= frame; ++id) {
        const Frame& started = frames_[id % frames_.size()];
        if (started.id != id) continue;
        const int64_t after_newest = static_cast<int64_t>(started.start_ns - newest_.ns) + wait;
        const double due = std::ceil(static_cast<double>(after_newest) / shortest_ns_ - kTimestampNoise);
        refresh = (std::max)(refresh + 1, newest_.refresh + static_cast<int64_t>(due));
    }
    return refresh;
}

std::optional<double> ScreenClock::take_length_ns(uint64_t frame, uint64_t start_ns) {
    std::lock_guard<std::mutex> lk(mu_);
    frames_[frame % frames_.size()] = {frame, start_ns};
    if (is_variable_) return std::nullopt;
    const std::optional<int64_t> refresh = predict_refresh(frame);
    const std::optional<int64_t> last = last_refresh_;
    last_refresh_ = refresh;
    if (!refresh || !last) return std::nullopt;
    const int64_t passed = (std::max)(int64_t{1}, *refresh - *last);
    last_refresh_ = *last + passed;
    return static_cast<double>(passed) * shortest_ns_;
}

}  // namespace nxrt
