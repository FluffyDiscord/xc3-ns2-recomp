// SPDX-License-Identifier: GPL-3.0-or-later
// System tick and high-resolution sleep. Pattern from smo-recomp runtime/os/os_threads.c sleep_ns and SuperMarioWonderRecomp kernel.cpp system_tick.
#include <windows.h>
#include <intrin.h>
#include <x86intrin.h>

#include <algorithm>

#include "nxrt/kernel.h"
#include "nxrt/game.h"
#include "nxrt/tt.h"
#include "kernel_internal.h"

namespace nxrt::kernel {

uint64_t tick_hz() {
    static const uint64_t hz = game::info().platform == game::Platform::Switch2 ? kTickHzSwitch2 : kTickHzSwitch1;
    return hz;
}

uint64_t system_tick() {
    if (uint64_t vt; tt::virtual_tick(&vt)) return vt;      // deterministic mode: the virtual clock (test tooling)
    static const uint64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<uint64_t>(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const uint64_t v = static_cast<uint64_t>(c.QuadPart);
    const uint64_t hz = tick_hz();
    return (v / freq) * hz + (v % freq) * hz / freq;     // split so the multiplication cannot overflow
}

static bool has_timed_wait() {
    int registers[4] = {};
    __cpuid(registers, 0x80000001);
    return (registers[2] >> 29 & 1) != 0;
}

__attribute__((target("mwaitx"))) static void timed_wait_until_tsc(uint64_t deadline_tsc) {
    alignas(64) thread_local char watched_line = 0;
    for (uint64_t now = __rdtsc(); now < deadline_tsc; now = __rdtsc()) {
        _mm_monitorx(&watched_line, 0, 0);
        _mm_mwaitx(2, 0xf0, static_cast<unsigned>(deadline_tsc - now));   // 2: the timeout counts; 0xf0: stay in C0, so the thread is back at once
    }
}

void pause_until_tsc(uint64_t deadline_tsc) {
    static const bool timed_wait = has_timed_wait();
    if (timed_wait) return timed_wait_until_tsc(deadline_tsc);
    while (__rdtsc() < deadline_tsc)
        for (int i = 0; i < 64; ++i) _mm_pause();
}

static int64_t clock_ns() {
    LARGE_INTEGER frequency, count;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&count);
    return count.QuadPart / frequency.QuadPart * 1000000000 + count.QuadPart % frequency.QuadPart * 1000000000 / frequency.QuadPart;
}

// The TSC runs faster than 1 GHz, so a pause of `remaining` ticks ends before the deadline and the next one gets closer to it.
void pause_for(int64_t ns) {
    const int64_t deadline = clock_ns() + ns;
    for (int64_t remaining = ns; remaining > 0; remaining = deadline - clock_ns()) pause_until_tsc(__rdtsc() + static_cast<uint64_t>(remaining));
}

// SleepThread takes nanoseconds and the console timer is good to a few microseconds. Sleep() counts whole milliseconds on a
// 1 ms or 15.6 ms grid, so the wait runs on a high-resolution waitable timer (100 ns units); Sleep() is only the fallback.
// A zero or negative span yields, as on the console.
namespace {
void sleep_once(int64_t ns) {
    static thread_local HANDLE timer = nullptr;
    static thread_local bool no_timer = false;
    if (ns <= 0) {
        yield_host();
        return;
    }
    // Short sleeps (polls such as Pokopia's GPU-fence wait, 100 us a round) overshoot to about half a millisecond on the timer: yield until the
    // deadline instead. Longer ones keep the timer (no busy waiting while a thread idles).
    if (ns <= 200000) {
        constexpr int64_t kPauseBetweenYields = 10000;
        const int64_t deadline = clock_ns() + ns;
        for (int64_t remaining = ns; remaining > 0; remaining = deadline - clock_ns()) {
            yield_host();
            pause_for(std::min(remaining, kPauseBetweenYields));
        }
        return;
    }
    if (!timer && !no_timer) {
        timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) no_timer = true;
    }
    LARGE_INTEGER due;
    due.QuadPart = -((ns + 99) / 100);
    if (!timer || !SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
        Sleep(static_cast<DWORD>((ns + 999999) / 1000000));
    else
        WaitForSingleObject(timer, INFINITE);
}
}  // namespace

// On the thread set_blocked_hook names, a sleep longer than 10 ms is cut into 10 ms slices with the hook run between them, as in the kernel
// waits: Pokopia's main thread sleeps in SleepThread while the software keyboard applet is open (the freeze report's main stack).
void sleep_ns(int64_t ns) {
    if (tt::virtual_sleep(ns)) return;                      // deterministic mode: time advances, the thread only yields
    constexpr int64_t kSlice = 10000000;
    void (*fn)() = ns > kSlice ? detail::blocked_hook_here() : nullptr;
    if (!fn) return sleep_once(ns);
    const int64_t until = clock_ns() + ns;
    for (int64_t rem = ns; rem > 0; rem = until - clock_ns()) {
        if (rem <= kSlice) return sleep_once(rem);
        sleep_once(kSlice);
        fn();
    }
}

}  // namespace nxrt::kernel
