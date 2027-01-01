// SPDX-License-Identifier: GPL-3.0-or-later
// The time a frame takes on a screen with a fixed refresh. The driver reports when earlier frames were shown (gfx/extras/screen_times.cpp).
// From that the clock learns how long a frame is on its way, and tells the game at which refresh the frame that starts now will be shown.
// A VRR screen shows a frame when it is finished: no length is given then. Drivers call such a screen fixed, so the clock tells the two apart
// by the reported times themselves.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>

namespace nxrt {

class ScreenClock {
public:
    // Presenting thread. shortest_ns: one refresh (0: not known, then no length is given). The driver corrects it by some microseconds all the
    // time.
    void set_refresh(double shortest_ns);
    void note_shown(uint64_t frame, uint64_t shown_ns);

    // The game's thread, once a frame. The time from the frame before to this one on the screen, nothing while too few frames are known.
    std::optional<double> take_length_ns(uint64_t frame, uint64_t start_ns);

private:
    struct Frame { uint64_t id = 0, start_ns = 0; };
    struct Shown { uint64_t frame = 0, ns = 0; int64_t refresh = 0; };

    void forget();
    void start_over(double shortest_ns);
    void tell_vrr_apart(uint64_t frame, uint64_t shown_ns);
    std::optional<int64_t> predict_refresh(uint64_t frame) const;

    mutable std::mutex mu_;
    double shortest_ns_ = 0.0;
    double longer_ns_ = 0.0;             // reported since longer_since_: with VRR the driver gives a longer one for some frames
    uint64_t longer_since_ = 0;
    bool is_variable_ = false;
    Shown reported_;                     // the newest report, as the driver gave it
    uint64_t whole_steps_ = ~uint64_t{0};   // the last 64 reports, 1: whole refreshes after the one before
    std::array<Frame, 64> frames_{};
    std::array<int64_t, 256> waits_{};   // from the start of a frame until it is shown
    size_t wait_count_ = 0;
    Shown newest_;
    std::optional<int64_t> last_refresh_;
};

ScreenClock& screen_clock();

}  // namespace nxrt
