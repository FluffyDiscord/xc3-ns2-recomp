// SPDX-License-Identifier: GPL-3.0-or-later
// S38: page write tracking (include/nxrt/write_watch.h).
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/memory.h"
#include "nxrt/write_watch.h"
#include "test_framework.h"

NXTEST_GROUP(write_watch)

namespace {

namespace mem = nxrt::mem;
namespace ww = nxrt::mem::ww;
constexpr uint64_t kPg = 4096;
constexpr uint64_t kHeap = 64ull << 20;
constexpr uint64_t kPages = 64;

DWORD prot_of(uint64_t addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi);
    return mbi.Protect & 0xff;
}

// A fresh heap with kPages committed pages at offset 0 and a region over them.
ww::Region* setup() {
    mem::shutdown();
    if (!mem::init() || !mem::heap_create(kHeap) || !mem::heap_commit(0, kPages * kPg)) return nullptr;
    return ww::region_create(mem::kHeapBase, kPages * kPg);
}

void teardown(ww::Region* r) {
    ww::region_destroy(r);
    mem::shutdown();
}

}  // namespace

NXTEST(arm_then_write_releases_the_page) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    CHECK_EQ(ww::region_pages(r), kPages);
    CHECK(ww::arm(r, 2, 4));
    CHECK(ww::all_valid(r, 2, 4));
    CHECK_EQ(prot_of(mem::kHeapBase + 3 * kPg), static_cast<DWORD>(PAGE_READONLY));
    std::vector<uint64_t> w;
    ww::take_written(r, w);
    CHECK(w.empty());
    const uint64_t before = ww::faults();
    *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + 3 * kPg + 8) = 0x1234;   // faults once, then goes through
    CHECK_EQ(*reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + 3 * kPg + 8), 0x1234u);
    CHECK_EQ(ww::faults(), before + 1);
    CHECK(!ww::page_valid(r, 3));
    CHECK(ww::page_valid(r, 2) && ww::page_valid(r, 4) && ww::page_valid(r, 5));
    CHECK_EQ(prot_of(mem::kHeapBase + 3 * kPg), static_cast<DWORD>(PAGE_READWRITE));
    ww::take_written(r, w);
    CHECK(w.size() == 1 && w[0] == 3);
    ww::invalidate(r, 4, 1);                                  // the owner wrote it (GPU): not valid, still read-only
    CHECK(!ww::page_valid(r, 4));
    CHECK_EQ(prot_of(mem::kHeapBase + 4 * kPg), static_cast<DWORD>(PAGE_READONLY));
    CHECK(ww::arm(r, 2, 4));                                  // re-arming a mix of armed and released pages
    CHECK(ww::all_valid(r, 2, 4));
    teardown(r);
}

NXTEST(destroy_makes_pages_writable) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    CHECK(ww::arm(r, 0, kPages));
    ww::region_destroy(r);
    CHECK_EQ(prot_of(mem::kHeapBase), static_cast<DWORD>(PAGE_READWRITE));
    *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + 10 * kPg) = 7;      // no region: a plain write
    mem::shutdown();
}

NXTEST(file_read_into_armed_pages) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    char tmp[MAX_PATH], path[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp);
    GetTempFileNameA(tmp, "nww", 0, path);
    std::vector<uint8_t> data(3 * kPg);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 7);
    FILE* f = std::fopen(path, "wb");
    REQUIRE(f != nullptr);
    std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING * 0, nullptr);
    REQUIRE(h != INVALID_HANDLE_VALUE);
    uint8_t* dst = reinterpret_cast<uint8_t*>(mem::kHeapBase + 8 * kPg);
    CHECK(ww::arm(r, 8, 3));
    DWORD got = 0;
    SetFilePointer(h, 0, nullptr, FILE_BEGIN);
    CHECK(!ReadFile(h, dst, static_cast<DWORD>(data.size()), &got, nullptr));   // what the scope is for: the kernel cannot write read-only pages
    {
        const ww::OsWriteScope ws(dst, data.size());
        CHECK(!ww::arm(r, 8, 3));                              // no arming while the read is in progress
        SetFilePointer(h, 0, nullptr, FILE_BEGIN);
        CHECK(ReadFile(h, dst, static_cast<DWORD>(data.size()), &got, nullptr) && got == data.size());
    }
    CHECK(std::memcmp(dst, data.data(), data.size()) == 0);
    CHECK(!ww::page_valid(r, 8));
    CHECK(ww::arm(r, 8, 3));                                   // the scope ended
    CloseHandle(h);
    DeleteFileA(path);
    teardown(r);
}

NXTEST(memory_module_changes_are_respected) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    CHECK(ww::arm(r, 20, 2));
    CHECK(mem::protect(mem::kHeapBase + 20 * kPg, kPg, mem::Prot::R));   // the guest's own protection wins over the tracker's
    CHECK(!ww::page_valid(r, 20));
    CHECK(ww::page_valid(r, 21));
    CHECK_EQ(prot_of(mem::kHeapBase + 20 * kPg), static_cast<DWORD>(PAGE_READONLY));
    CHECK(!ww::arm(r, 20, 1));                                 // a page the guest made read-only is not armed
    CHECK(mem::protect(mem::kHeapBase + 20 * kPg, kPg, mem::Prot::RW));
    CHECK(ww::arm(r, 20, 1));
    CHECK(mem::heap_alias(0x10000, 0x10000) != 0);             // pages 16..31 get a second view: banned
    CHECK(ww::page_banned(r, 20));
    CHECK(!ww::page_valid(r, 20) && !ww::page_valid(r, 21));
    CHECK(!ww::arm(r, 16, 1));
    CHECK_EQ(prot_of(mem::kHeapBase + 21 * kPg), static_cast<DWORD>(PAGE_READWRITE));
    CHECK(ww::arm(r, 2, 1));                                   // pages outside the alias still work
    teardown(r);
}

NXTEST(writer_thread_while_arming) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> writes{0};
    std::thread t([&] {
        uint32_t n = 0;
        while (!stop.load()) {
            for (uint64_t p = 0; p < 16; ++p) *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + p * kPg + (n % 1024) * 4) = n;
            ++n;
            writes.fetch_add(16);
        }
    });
    int armed = 0;
    for (int i = 0; i < 3000; ++i)
        armed += ww::arm(r, static_cast<uint64_t>(i % 13), 4) ? 1 : 0;
    for (int i = 0; i < 5000 && writes.load() == 0; ++i) Sleep(1);     // the writer may start late on a loaded machine
    stop.store(true);
    t.join();
    CHECK(armed > 0);
    CHECK(writes.load() > 0);
    // Invariant: a valid page is read-only; a page that is not armed is writable.
    for (uint64_t p = 0; p < 20; ++p) {
        const DWORD pr = prot_of(mem::kHeapBase + p * kPg);
        if (ww::page_valid(r, p)) CHECK_EQ(pr, static_cast<DWORD>(PAGE_READONLY));
        CHECK(pr == PAGE_READONLY || pr == PAGE_READWRITE);
    }
    for (uint64_t p = 0; p < 16; ++p) *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + p * kPg) = 1;   // every page still writable through faults
    for (uint64_t p = 0; p < 16; ++p) CHECK(!ww::page_valid(r, p));
    teardown(r);
}

namespace {

// The store sits in a non-inlined callee: clang-cl's SEH only models faults at call sites (see test_memory.cpp).
__declspec(noinline) void store_word(uint64_t addr) { *reinterpret_cast<volatile uint32_t*>(addr) = 0x55aa; }

// A write that may fault; true when the fault went past the tracker to the caller's own handler. (SEH needs a function without destructors.)
__declspec(noinline) bool write_passes_or_faults(uint64_t addr) {
    __try {
        store_word(addr);
        return false;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return true;
    }
}

}  // namespace

NXTEST(foreign_fault_passes_on_at_once) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    DWORD was = 0;
    REQUIRE(VirtualProtect(reinterpret_cast<void*>(mem::kHeapBase + 30 * kPg), kPg, PAGE_READONLY, &was));   // inside the region, not armed by us
    const uint64_t faults0 = ww::faults(), waits0 = ww::fault_waits();
    CHECK(write_passes_or_faults(mem::kHeapBase + 30 * kPg + 16));          // nobody is releasing: not ours, no waiting
    CHECK(write_passes_or_faults(mem::kHeapBase + 30 * kPg + 32));
    CHECK_EQ(ww::fault_waits(), waits0);
    CHECK_EQ(ww::faults(), faults0);
    CHECK_EQ(prot_of(mem::kHeapBase + 30 * kPg), static_cast<DWORD>(PAGE_READONLY));
    // an armed page next to it is still handled
    CHECK(ww::arm(r, 31, 1));
    CHECK(!write_passes_or_faults(mem::kHeapBase + 31 * kPg));
    CHECK_EQ(ww::faults(), faults0 + 1);
    // after a release has finished, a second fault on the same page (a late writer) finds it writable and goes on without waiting
    CHECK(!write_passes_or_faults(mem::kHeapBase + 31 * kPg + 4));
    teardown(r);
}

NXTEST(writers_race_for_the_same_armed_pages) {
    ww::Region* r = setup();
    REQUIRE(r != nullptr);
    std::atomic<bool> stop{false};
    std::atomic<int> failed{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
        ts.emplace_back([&, t] {
            uint32_t n = static_cast<uint32_t>(t);
            while (!stop.load()) {
                for (uint64_t p = 0; p < 8; ++p)
                    if (write_passes_or_faults(mem::kHeapBase + p * kPg + (n % 1024) * 4)) failed.fetch_add(1);   // a fault the tracker did not handle
                ++n;
            }
        });
    // keep arming until the writers have really raced the arms (they start late on a loaded machine): at least 3000 arms and 20000 faults, or 5 s
    const uint64_t faults0 = ww::faults();
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 3000 || (ww::faults() - faults0 < 20000 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5)); ++i) ww::arm(r, 0, 8);
    stop.store(true);
    for (auto& t : ts) t.join();
    CHECK_EQ(failed.load(), 0);
    CHECK(ww::faults() > faults0);
    teardown(r);
}

// ---- pages whose writes the OS records (the alias window), and [memory] ww_sleep ----------------------------------------------------
namespace {

constexpr int kPollsToSleep = 600;      // more than the two windows without a write that a page needs

// kPages pages in two reservations, as MapPhysicalMemory makes them, with a region over them.
struct RecordedPages {
    uint64_t base = 0;
    ww::Region* region = nullptr;

    RecordedPages() {
        mem::shutdown();
        if (!mem::init()) return;
        mem::release_alias_guard();
        base = mem::alias_base();
        for (uint64_t half = 0; half < 2; ++half) {
            void* const at = reinterpret_cast<void*>(base + half * kPages / 2 * kPg);
            if (VirtualAlloc(at, kPages / 2 * kPg, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE) != at) return;
        }
        region = ww::region_create(base, kPages * kPg);
    }

    ~RecordedPages() {
        ww::region_destroy(region);
        for (uint64_t half = 0; half < 2; ++half) VirtualFree(reinterpret_cast<void*>(base + half * kPages / 2 * kPg), 0, MEM_RELEASE);
        mem::shutdown();
    }

    std::vector<uint64_t> poll() const {
        std::vector<uint64_t> written;
        ww::capture_poll(region, written);
        return written;
    }

    void poll_until_quiet() const {
        for (int i = 0; i < kPollsToSleep; ++i) poll();
    }

    volatile uint64_t& value(uint64_t page) const { return *reinterpret_cast<volatile uint64_t*>(base + page * kPg + 16); }
    bool is_asleep(uint64_t page) const { return prot_of(base + page * kPg) == PAGE_READONLY; }
};

}  // namespace

NXTEST(quiet_pages_sleep_until_somebody_writes) {
    const RecordedPages pages;
    ww::Region* const r = pages.region;
    REQUIRE(r != nullptr && ww::region_is_vamm(r));
    CHECK(ww::arm(r, 0, kPages));
    int wrong_polls = 0;
    for (int i = 0; i < kPollsToSleep; ++i) {
        pages.value(5) = i;
        wrong_polls += pages.poll() != std::vector<uint64_t>{5};
    }
    CHECK_EQ(wrong_polls, 0);
    CHECK(!pages.is_asleep(5) && pages.is_asleep(20) && pages.is_asleep(kPages - 1));
    const ww::CaptureStats stats = ww::take_capture_stats();
    CHECK(stats.asleep == kPages - 1 && stats.watched == 1);

    const uint64_t faults = ww::faults();
    pages.value(20) = 77;
    CHECK(pages.value(20) == 77 && ww::faults() == faults + 1);
    CHECK(ww::page_valid(r, 20) && !pages.is_asleep(20));
    CHECK(pages.poll() == std::vector<uint64_t>{20});
    CHECK(pages.poll().empty());
    pages.value(20) = 78;
    CHECK(pages.poll() == std::vector<uint64_t>{20} && ww::faults() == faults + 1);

    {
        const ww::OsWriteScope scope(reinterpret_cast<const void*>(pages.base + 30 * kPg), 2 * kPg);
        CHECK(!pages.is_asleep(30) && !pages.is_asleep(31) && !ww::page_valid(r, 30));
    }
    ww::release_written(r, 40);                              // given back asleep: its next write only wakes it
    pages.value(40) = 1;
    CHECK(!pages.is_asleep(40) && !ww::all_armed(r, 40, 1));
    CHECK(pages.poll().empty());
    ww::forget(pages.base + 41 * kPg, kPg, false);
    CHECK(!pages.is_asleep(41) && !ww::all_armed(r, 41, 1));

    ww::keep_awake(pages.base + 48 * kPg, 8 * kPg);          // as a GPU import does
    ww::keep_awake(pages.base + 52 * kPg, 4 * kPg);
    CHECK(!pages.is_asleep(48) && !pages.is_asleep(55) && pages.is_asleep(56));
    pages.poll_until_quiet();
    CHECK(!pages.is_asleep(48) && !pages.is_asleep(55));
    ww::let_sleep(pages.base + 48 * kPg, 8 * kPg);
    pages.poll_until_quiet();
    CHECK(!pages.is_asleep(52));                             // the second import still holds it
    ww::let_sleep(pages.base + 52 * kPg, 4 * kPg);
    pages.poll_until_quiet();
    CHECK(pages.is_asleep(48) && pages.is_asleep(52));
}

NXTEST(second_region_keeps_its_pages_awake) {
    const RecordedPages pages;
    REQUIRE(pages.region != nullptr);
    CHECK(ww::arm(pages.region, 0, kPages));
    pages.poll_until_quiet();
    CHECK(pages.is_asleep(10) && pages.is_asleep(20));
    ww::Region* const second = ww::region_create(pages.base + 8 * kPg, 4 * kPg);
    REQUIRE(second != nullptr);
    CHECK(ww::arm(second, 0, 4));
    pages.poll_until_quiet();
    CHECK(!pages.is_asleep(10) && pages.is_asleep(20));
    ww::region_destroy(second);
}

NXTEST(destroy_wakes_every_page) {
    RecordedPages pages;
    REQUIRE(pages.region != nullptr);
    CHECK(ww::arm(pages.region, 0, kPages));
    pages.poll_until_quiet();
    CHECK(pages.is_asleep(10));
    ww::region_destroy(pages.region);
    pages.region = nullptr;
    CHECK(!pages.is_asleep(10));
}

NXTEST(no_write_to_a_sleeping_page_gets_lost) {
    const RecordedPages pages;
    REQUIRE(pages.region != nullptr);
    CHECK(ww::arm(pages.region, 0, kPages));
    std::vector<std::atomic<uint64_t>> written(kPages);
    std::vector<uint64_t> copies(kPages);
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        for (uint64_t n = 1; !stop.load(); ++n) {
            const uint64_t page = n % kPages;
            pages.value(page) = n;
            written[page].store(n, std::memory_order_seq_cst);
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(100);
            while (std::chrono::steady_clock::now() < until) YieldProcessor();
        }
    });
    uint64_t lost = 0;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < end) {
        std::vector<uint64_t> before(kPages);
        for (uint64_t page = 0; page < kPages; ++page) before[page] = written[page].load(std::memory_order_seq_cst);
        for (const uint64_t page : pages.poll()) copies[page] = pages.value(page);
        for (uint64_t page = 0; page < kPages; ++page) lost += copies[page] < before[page];
    }
    stop.store(true);
    writer.join();
    const uint64_t woken = ww::take_capture_stats().woken;
    std::printf("    sleeping pages woken by a write: %llu\n", static_cast<unsigned long long>(woken));
    CHECK_EQ(lost, 0ull);
    CHECK(woken > 100);
}
