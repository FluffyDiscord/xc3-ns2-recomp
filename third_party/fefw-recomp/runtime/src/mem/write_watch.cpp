// SPDX-License-Identifier: GPL-3.0-or-later
// Page write tracking by page protection (include/nxrt/write_watch.h). Four bitmaps per region, one bit per 4 KiB page:
//   prot    the page is read-only because of us (set by arm, cleared by whoever makes it writable again)
//   valid   armed and not written since (the owner's copy of the page is current)
//   written the CPU wrote it since the owner last asked (take_written)
//   ban     never arm (another view of the page exists)
// VAMM regions let the OS record the writes, so their armed pages stay writable, except the quiet ones: asleep (see Region).
// The fault handler and before_os_write may run on any thread at any time; they only use atomics, VirtualProtect and the region's
// slim reader/writer lock: whoever releases armed pages holds it shared, arm(), region_destroy() and a wake hold it exclusive, so a page's bit
// and its protection change together as seen by everybody else (no page ends up read-only without its bit, or armed and writable). Regions are
// published in a fixed table; a reader counts itself in g_busy while it looks at a region, and region_destroy waits for that count to
// drop after taking the region out of the table.
#include "nxrt/write_watch.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <unordered_map>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/ftrace.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

namespace nxrt::mem::ww {

struct Region {
    uint64_t base = 0;          // address of page 0
    uint64_t npages = 0;
    uint64_t nwords = 0;
    std::unique_ptr<std::atomic<uint64_t>[]> prot, valid, written, ban;
    std::unique_ptr<std::atomic<uint64_t>[]> guard;     // PAGE_NOACCESS because of guard() (a subset of prot)
    std::atomic<uint64_t> valid_losses{0};              // drop_valid
    int slot = -1;
    SRWLOCK lock = SRWLOCK_INIT;
    std::unique_ptr<std::atomic<uint16_t>[]> releasing;   // per page: releasers that saw it armed and have not finished its VirtualProtect (release_page)
    uint64_t armed_lo = UINT64_MAX;   // conservative word range [armed_lo, armed_hi] containing all armed bits (protected by ExclusiveLock)
    uint64_t armed_hi = 0;
    bool vamm = false;
    // VAMM regions, under the exclusive lock: pages nobody wrote for a while are asleep, read-only because of us and left out of the queries.
    // The first write to one faults and wakes it, and the OS records that write as usual. A page falls asleep armed; it may lose its arm then.
    std::unique_ptr<std::atomic<uint64_t>[]> asleep;
    std::unique_ptr<std::atomic<uint64_t>[]> written_lately, written_before;   // written, armed or woken in this window of kQuietPolls polls, in the last one
    uint32_t polls = 0;
};

struct SharedLock {
    explicit SharedLock(Region* r) : r_(r) { AcquireSRWLockShared(&r_->lock); }
    ~SharedLock() { ReleaseSRWLockShared(&r_->lock); }
    Region* r_;
};
struct ExclusiveLock {
    explicit ExclusiveLock(Region* r) : r_(r) { AcquireSRWLockExclusive(&r_->lock); }
    ~ExclusiveLock() { ReleaseSRWLockExclusive(&r_->lock); }
    Region* r_;
};

namespace {

constexpr const char* kTag = "mem.ww";
constexpr int kSlots = 512;
std::atomic<Region*> g_slots[kSlots];
std::atomic<int> g_hi{0};              // slots [0, g_hi) may be in use
std::atomic<int> g_busy{0};            // fault handlers and os-write calls looking at the table
std::atomic<int> g_live{0};
std::atomic<uint64_t> g_faults{0};
std::atomic<uint64_t> g_waits{0};      // rounds a fault waited for another releaser (statistics, tests)
std::atomic<uint64_t> g_guard_faults{0};   // accesses that hit a guarded page
std::atomic<GuardHandler> g_guard_fn{nullptr};
std::mutex g_mu;                       // create / destroy
PVOID g_veh = nullptr;

// Operating-system writes in progress (OsWriteScope): arm() leaves these ranges alone, so a page cannot become read-only between the
// release in before_os_write and the end of the ReadFile that fills it. When every slot is taken, g_os_overflow stops all arming.
constexpr int kOsSlots = 32;
struct OsRange { std::atomic<uint64_t> lo{0}, hi{0}; };
OsRange g_os[kOsSlots];
std::atomic<int> g_os_overflow{0};

bool os_write_overlaps(uint64_t lo, uint64_t hi) {
    if (g_os_overflow.load(std::memory_order_seq_cst)) return true;
    for (OsRange& o : g_os) {
        const uint64_t h = o.hi.load(std::memory_order_seq_cst);
        if (h && o.lo.load(std::memory_order_seq_cst) < hi && lo < h) return true;
    }
    return false;
}

uint64_t bit(uint64_t page) { return uint64_t{1} << (page & 63); }

bool test(const std::atomic<uint64_t>* bm, uint64_t page) { return (bm[page >> 6].load(std::memory_order_acquire) & bit(page)) != 0; }

// Sets or clears the bits of pages [first, first + count) word by word.
void set_bits(std::atomic<uint64_t>* bm, uint64_t first, uint64_t count, bool on) {
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if (on) bm[w].fetch_or(mask, std::memory_order_acq_rel);
        else bm[w].fetch_and(~mask, std::memory_order_acq_rel);
        p += hi - lo;
    }
}

bool all_set(const std::atomic<uint64_t>* bm, uint64_t first, uint64_t count) {
    if (!count) return true;
    const uint64_t end = first + count;
    const uint64_t w0 = first >> 6, w1 = (end - 1) >> 6;
    if (w0 == w1) {
        const uint64_t lo = first & 63;
        const uint64_t mask = (count == 64) ? ~uint64_t{0} : (((uint64_t{1} << count) - 1) << lo);
        return (bm[w0].load(std::memory_order_acquire) & mask) == mask;
    }
    uint64_t p = first;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if ((bm[w].load(std::memory_order_acquire) & mask) != mask) return false;
        p += hi - lo;
    }
    return true;
}

bool any_set(const std::atomic<uint64_t>* bm, uint64_t first, uint64_t count) {
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if (bm[w].load(std::memory_order_acquire) & mask) return true;
        p += hi - lo;
    }
    return false;
}

// @invariant the only way a page stops being valid, and the count rises after the bits are gone: a range found valid stays so while the
// count read before it is the same
void drop_valid(Region* r, uint64_t first, uint64_t count) {
    const bool has_valid = any_set(r->valid.get(), first, count);
    if (!has_valid) return;
    set_bits(r->valid.get(), first, count, false);
    r->valid_losses.fetch_add(1, std::memory_order_release);
}

DWORD page_protect(uint64_t addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi) != sizeof mbi) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    return mbi.Protect;
}

// One page of a region becomes writable and counts as written. True when the page is ours to handle (the faulting write may retry).
// The caller holds the region's lock shared.
bool release_page(Region* r, uint64_t page) {
    const uint64_t b = bit(page);
    const uint64_t w = page >> 6;
    // Announce the release before the bit goes: whoever finds the bit already clear can then tell "somebody is making this page writable"
    // (the count is up from before the bit went until after the VirtualProtect) from "nobody is": a foreign read-only page.
    std::atomic<uint16_t>& rel = r->releasing[page];
    const bool armed = (r->prot[w].load(std::memory_order_acquire) & b) != 0;
    if (armed) rel.fetch_add(1, std::memory_order_seq_cst);
    const uint64_t old = r->prot[w].fetch_and(~b, std::memory_order_acq_rel);
    drop_valid(r, page, 1);
    r->written[w].fetch_or(b, std::memory_order_acq_rel);
    const uint64_t addr = r->base + page * kPage;
    if (r->vamm) {   // the OS records the writes; what makes a page read-only here is its sleep, and wake_pages ends that
        if (armed) rel.fetch_sub(1, std::memory_order_seq_cst);
        return (old & b) != 0;
    }
    if (old & b) {
        bool ok = true;
        DWORD was = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(addr), kPage, PAGE_READWRITE, &was)) {
            ok = false;
        } else if ((was & 0xff) != PAGE_READONLY) {    // somebody else set this protection: give it back and let the fault through
            DWORD tmp = 0;
            VirtualProtect(reinterpret_cast<void*>(addr), kPage, was, &tmp);
            ok = false;
        }
        rel.fetch_sub(1, std::memory_order_seq_cst);
        return ok;
    }
    if (armed) rel.fetch_sub(1, std::memory_order_seq_cst);   // lost the race for the bit: not a releaser (and must not make others wait for it)
    // Not armed (any more): another releaser (also holding the lock shared) may be making it writable right now. Wait for it only while
    // such a release is in progress; with none, a read-only page is somebody else's and the fault goes on at once. The count is read before
    // the protection: a releaser that cleared the bit before our fetch_and has counted itself in before that, so a zero count means every
    // such release has finished and its effect is visible in the protection we read next.
    // The wait has no round limit: a releaser that is counted in will finish (it only has its VirtualProtect left), but it may be descheduled
    // for a long time on a busy machine, and giving up early would pass a fault on that is ours (seen as an unhandled access violation).
    for (int i = 0;; ++i) {
        const uint16_t busy = rel.load(std::memory_order_seq_cst);
        const DWORD pr = page_protect(addr) & 0xff;
        if (pr == PAGE_READWRITE || pr == PAGE_EXECUTE_READWRITE) return true;
        if (pr != PAGE_READONLY || busy == 0) return false;
        g_waits.fetch_add(1, std::memory_order_relaxed);
        if (i < 50) YieldProcessor();
        else if (i < 1000) Sleep(0);
        else Sleep(1);
    }
}

// [diag] ww_stats (env NXRT_DIAG_WW_STATS=1): faults per region and per 64 KiB block, the 10 busiest blocks logged every 10 s.
std::mutex g_fs_lock;
std::map<std::pair<uint64_t, uint64_t>, uint64_t> g_fs_blocks;   // (region base, 64 KiB block address) -> faults
std::unordered_map<uint64_t, uint64_t> g_fs_regions;     // region base -> faults
ULONGLONG g_fs_since = 0;
void fault_stat(const Region* r, uint64_t addr) {
    static const bool on = config_get_bool("diag", "ww_stats", false);
    if (!on) return;
    std::lock_guard<std::mutex> lk(g_fs_lock);
    g_fs_blocks[{r->base, addr & ~0xffffull}]++;
    g_fs_regions[r->base]++;
    const ULONGLONG now = GetTickCount64();
    if (!g_fs_since) g_fs_since = now;
    if (now - g_fs_since < 10000) return;
    const double secs = static_cast<double>(now - g_fs_since) / 1000.0;
    std::vector<std::pair<std::pair<uint64_t, uint64_t>, uint64_t>> v(g_fs_blocks.begin(), g_fs_blocks.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (const auto& [base, n] : g_fs_regions) NXLOG_I("ww", "faults over %.1f s: region %llx: %.0f/s", secs, static_cast<unsigned long long>(base), n / secs);
    for (size_t i = 0; i < v.size() && i < 10; ++i)
        NXLOG_I("ww", "  region %llx block %llx: %.0f faults/s", static_cast<unsigned long long>(v[i].first.first), static_cast<unsigned long long>(v[i].first.second),
                v[i].second / secs);
    g_fs_blocks.clear();
    g_fs_regions.clear();
    g_fs_since = now;
}

// The guarded pages among [first, first + count) become read-only (armed) again. The caller holds the region's lock exclusive.
void unguard_locked(Region* r, uint64_t first, uint64_t count) {
    for (uint64_t p = first; p < first + count;) {
        if (!test(r->guard.get(), p)) { ++p; continue; }
        uint64_t q = p;
        while (q < first + count && test(r->guard.get(), q)) ++q;
        // protection first, then the bit: a fault that finds the bit clear must find the page accessible (the read path takes no lock)
        DWORD was = 0;
        VirtualProtect(reinterpret_cast<void*>(r->base + p * kPage), static_cast<SIZE_T>((q - p) * kPage), PAGE_READONLY, &was);
        set_bits(r->guard.get(), p, q - p, false);
        p = q;
    }
}

bool guarded_at(uint64_t addr) {
    bool any = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int hi = g_hi.load(std::memory_order_seq_cst);
    for (int i = 0; i < hi && !any; ++i) {
        Region* r = g_slots[i].load(std::memory_order_seq_cst);
        if (!r || addr < r->base || addr >= r->base + r->npages * kPage) continue;
        any = test(r->guard.get(), (addr - r->base) / kPage);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    return any;
}

void drop_guard(uint64_t addr, uint64_t size);   // below
bool wake_for_write(uint64_t addr);              // below

LONG CALLBACK on_fault(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const ULONG_PTR kind = rec->ExceptionInformation[0];     // 0 read, 1 write, 8 execute
    if (kind != 0 && kind != 1) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t addr = static_cast<uint64_t>(rec->ExceptionInformation[1]);
    nxrt::HitchTimer ht(nxrt::kHpFaults);      // the hitch line: time in this handler (a wait for arm's exclusive lock included)
    if (kind == 1 && wake_for_write(addr)) {   // also when the last region went away since the write: its pages are writable
        g_faults.fetch_add(1, std::memory_order_relaxed);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (g_live.load(std::memory_order_acquire) == 0) return EXCEPTION_CONTINUE_SEARCH;
    // A guarded page (read or write): the owner makes it current first (outside every lock: it may wait for the GPU). A write then faults
    // again on the read-only page and is tracked as usual.
    if (guarded_at(addr)) {
        g_guard_faults.fetch_add(1, std::memory_order_relaxed);
        if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
        drop_guard(addr & ~(kPage - 1), kPage);   // still guarded (no handler, or it found nothing): read-only again, as it is
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (kind != 1) {
        // a guard dropped by another thread since the access: the page is readable again, let the read retry
        const DWORD pr = page_protect(addr) & 0xff;
        if (pr == PAGE_READONLY || pr == PAGE_READWRITE || pr == PAGE_EXECUTE_READ || pr == PAGE_EXECUTE_READWRITE) {
            bool in_region = false;
            const int hi0 = g_hi.load(std::memory_order_seq_cst);
            for (int i = 0; i < hi0 && !in_region; ++i) {
                Region* r = g_slots[i].load(std::memory_order_seq_cst);
                in_region = r && addr >= r->base && addr < r->base + r->npages * kPage;
            }
            if (in_region) return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (pr == PAGE_NOACCESS && guarded_at(addr)) {    // dropped and guarded again since the check above
            g_guard_faults.fetch_add(1, std::memory_order_relaxed);
            if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
            drop_guard(addr & ~(kPage - 1), kPage);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    bool ours = false, guarded_now = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int hi = g_hi.load(std::memory_order_seq_cst);
    // Pass 0 releases the page in the regions that armed it (usually one). Only when none did (another thread released it meanwhile) does
    // pass 1 ask release_page's slow path in every region: a VirtualQuery over the heap view (milliseconds), which the whole-heap texture
    // region paid for every fault on a pool copy's page, under its shared lock (notes/pacing.md).
    for (int pass = 0; pass < 2 && !ours && !guarded_now; ++pass) {
        for (int i = 0; i < hi; ++i) {
            Region* r = g_slots[i].load(std::memory_order_seq_cst);
            if (!r || addr < r->base || addr >= r->base + r->npages * kPage) continue;
            SharedLock lk(r);
            const uint64_t pg = (addr - r->base) / kPage;
            // guard() (exclusive lock) may have guarded the page since guarded_at above: under the shared lock the bit is final. Releasing a
            // guarded page cleared its armed bit and left it no-access with nobody to claim the fault (a crash in Dagsion, notes/pacing.md).
            if (test(r->guard.get(), pg)) { guarded_now = true; continue; }
            if (pass == 0 && !test(r->prot.get(), pg)) continue;
            const bool mine = release_page(r, pg);
            if (mine) fault_stat(r, addr);
            ours |= mine;
        }
    }
    if (guarded_now) {     // the guard fault as above; the write then faults again on the armed page and is released as usual
        g_busy.fetch_sub(1, std::memory_order_seq_cst);
        g_guard_faults.fetch_add(1, std::memory_order_relaxed);
        if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
        drop_guard(addr & ~(kPage - 1), kPage);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!ours) {   // a write fault in a tracked region that no region claims: what each one holds for the page (the crash report follows)
        const DWORD pr = page_protect(addr);
        for (int i = 0; i < hi; ++i) {
            Region* r = g_slots[i].load(std::memory_order_seq_cst);
            if (!r || addr < r->base || addr >= r->base + r->npages * kPage) continue;
            const uint64_t pg = (addr - r->base) / kPage;
            NXLOG_E(kTag, "unclaimed write fault at %llx (protection %lx): region %llx (+%llu pages) prot %d valid %d guard %d ban %d releasing %d",
                    static_cast<unsigned long long>(addr), static_cast<unsigned long>(pr), static_cast<unsigned long long>(r->base),
                    static_cast<unsigned long long>(r->npages), test(r->prot.get(), pg), test(r->valid.get(), pg), test(r->guard.get(), pg),
                    test(r->ban.get(), pg), static_cast<int>(r->releasing[pg].load()));
        }
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    if (!ours) return EXCEPTION_CONTINUE_SEARCH;
    g_faults.fetch_add(1, std::memory_order_relaxed);
    return EXCEPTION_CONTINUE_EXECUTION;
}

// Calls fn(region, first page, count) for the part of [addr, addr + size) inside every published region.
template <class Lock = SharedLock, class Fn>
void for_regions(uint64_t addr, uint64_t size, Fn&& fn) {
    if (g_live.load(std::memory_order_acquire) == 0 || size == 0) return;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int hi = g_hi.load(std::memory_order_seq_cst);
    for (int i = 0; i < hi; ++i) {
        Region* r = g_slots[i].load(std::memory_order_seq_cst);
        if (!r) continue;
        const uint64_t lo = std::max(addr, r->base), end = std::min(addr + size, r->base + r->npages * kPage);
        if (lo >= end) continue;
        const uint64_t first = (lo - r->base) / kPage, last = (end - 1 - r->base) / kPage;
        Lock lk(r);
        fn(r, first, last - first + 1);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
}

// ---- sleeping pages of VAMM regions ----------------------------------------------------------------------------------------------
constexpr uint64_t kGranuleBytes = 64ull << 10;

bool in_alias_window(uint64_t start, uint64_t end) {
    const uint64_t ab = alias_base();
    return start >= ab && end <= ab + kAliasSize && start < end;
}

uint64_t find_unit_end(const Region* r, uint64_t page, uint64_t unit) {   // first page of the region past the unit of bytes that holds page
    const uint64_t next = ((r->base + page * kPage) & ~(unit - 1)) + unit;
    return (next - r->base) / kPage;
}

// Changes the protection of pages [first, end). VirtualProtect takes one host reservation per call: a run over several goes one 64 KiB
// granule at a time. on_done(first, end) gets every part that changed.
template <class OnDone>
void protect_pages(Region* r, uint64_t first, uint64_t end, DWORD protection, OnDone&& on_done) {
    const auto protect = [&](uint64_t from, uint64_t to) {
        DWORD was = 0;
        return VirtualProtect(reinterpret_cast<void*>(r->base + from * kPage), static_cast<SIZE_T>((to - from) * kPage), protection, &was) != 0;
    };
    if (protect(first, end)) {
        on_done(first, end);
        return;
    }
    for (uint64_t from = first; from < end;) {
        const uint64_t to = std::min(end, find_unit_end(r, from, kGranuleBytes));
        if (protect(from, to)) on_done(from, to);
        from = to;
    }
}

std::atomic<uint64_t> g_woken{0};

void wake_locked(Region* r, uint64_t first, uint64_t count) {   // exclusive lock
    const uint64_t end = first + count;
    for (uint64_t page = first; page < end;) {
        const uint64_t bits = r->asleep[page >> 6].load(std::memory_order_acquire) >> (page & 63);
        if (!bits) {
            page = (page | 63) + 1;
            continue;
        }
        page += static_cast<uint64_t>(std::countr_zero(bits));
        if (page >= end) break;
        uint64_t run_end = page;
        while (run_end < end && test(r->asleep.get(), run_end)) ++run_end;
        protect_pages(r, page, run_end, PAGE_READWRITE, [](uint64_t, uint64_t) {});
        set_bits(r->asleep.get(), page, run_end - page, false);
        set_bits(r->written_lately.get(), page, run_end - page, true);
        g_woken.fetch_add(run_end - page, std::memory_order_relaxed);
        page = run_end;
    }
}

// Every region is asked: two may share pages, and the protection belongs to the address.
void wake_pages(uint64_t addr, uint64_t size) {
    if (in_alias_window(addr, addr + size)) for_regions<ExclusiveLock>(addr, size, wake_locked);
}

// True when the page is writable now: this call woke it, or another thread was faster.
bool wake_for_write(uint64_t addr) {
    if (!in_alias_window(addr, addr + 1)) return false;
    wake_pages(addr, 1);
    return (page_protect(addr) & 0xff) == PAGE_READWRITE;
}

// Guest memory the GPU holds through an import at its own address (keep_awake): changing the protection under one hung an NVIDIA GPU
// (svc_memory.cpp). A leaf lock.
std::mutex g_awake_mu;
std::vector<std::pair<uint64_t, uint64_t>> g_awake;   // address, size

bool is_watched_twice(const Region* r, uint64_t lo, uint64_t hi) {
    bool found = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int slots = g_hi.load(std::memory_order_seq_cst);
    for (int i = 0; i < slots && !found; ++i) {
        const Region* other = g_slots[i].load(std::memory_order_seq_cst);
        found = other && other != r && other->base < hi && lo < other->base + other->npages * kPage;
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    return found;
}

// One page to keep keeps the whole run. The owner of a second region over the same pages would miss the writes to a page that only this
// one wakes.
bool must_stay_awake(const Region* r, uint64_t lo, uint64_t hi) {
    if (os_write_overlaps(lo, hi) || is_watched_twice(r, lo, hi)) return true;
    std::lock_guard<std::mutex> lk(g_awake_mu);
    return std::any_of(g_awake.begin(), g_awake.end(), [&](const auto& held) { return held.first < hi && lo < held.first + held.second; });
}

void drop_guard(uint64_t addr, uint64_t size) {
    if (g_live.load(std::memory_order_acquire) == 0 || size == 0) return;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int hi = g_hi.load(std::memory_order_seq_cst);
    for (int i = 0; i < hi; ++i) {
        Region* r = g_slots[i].load(std::memory_order_seq_cst);
        if (!r) continue;
        const uint64_t lo = std::max(addr, r->base), end = std::min(addr + size, r->base + r->npages * kPage);
        if (lo >= end) continue;
        const uint64_t first = (lo - r->base) / kPage, last = (end - 1 - r->base) / kPage;
        if (!any_set(r->guard.get(), first, last - first + 1)) continue;
        ExclusiveLock lk(r);
        unguard_locked(r, first, last - first + 1);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
}

struct Gauges {
    Gauges() {
        nxrt::gauge_register("mem.ww.faults", [] { return static_cast<int64_t>(g_faults.load(std::memory_order_relaxed)); });
        nxrt::gauge_register("mem.ww.regions", [] { return static_cast<int64_t>(g_live.load(std::memory_order_relaxed)); });
    }
    ~Gauges() {
        nxrt::gauge_unregister("mem.ww.faults");
        nxrt::gauge_unregister("mem.ww.regions");
    }
};
Gauges g_gauges;

uint64_t get_watched(const Region* r, uint64_t word) {   // the armed pages of a word that a query has to cover
    return r->prot[word].load(std::memory_order_acquire) & ~r->asleep[word].load(std::memory_order_acquire);
}

uint64_t find_watched(const Region* r, uint64_t page, uint64_t end) {   // first watched page of [page, end); end when none
    while (page < end) {
        const uint64_t bits = get_watched(r, page >> 6) >> (page & 63);
        if (bits) return std::min(end, page + static_cast<uint64_t>(std::countr_zero(bits)));
        page = (page | 63) + 1;
    }
    return end;
}

uint64_t find_watched_end(const Region* r, uint64_t page, uint64_t end) {   // one past the last watched page of [page, end); page when none
    while (page < end) {
        const uint64_t last = end - 1;
        const uint64_t bits = get_watched(r, last >> 6) << (63 - (last & 63));
        if (bits) return std::max(page, end - static_cast<uint64_t>(std::countl_zero(bits)));
        end = last & ~uint64_t{63};
    }
    return page;
}

void drop_armed_page(Region* r, uint64_t page) {   // as a write fault would leave it
    const uint64_t b = bit(page);
    r->prot[page >> 6].fetch_and(~b, std::memory_order_acq_rel);
    drop_valid(r, page, 1);
    r->written[page >> 6].fetch_or(b, std::memory_order_acq_rel);
}

// Reads and resets the write-watch record of pages [first, end), at most kWatchBlock bytes: on_written(page) for each armed one the CPU
// wrote. False when they are not in one reservation. Exclusive lock.
template <class OnWritten>
bool query_written(Region* r, uint64_t first, uint64_t end, OnWritten&& on_written) {
    static thread_local std::vector<PVOID> addrs(kWatchBlock / kPage);
    ULONG_PTR count = addrs.size();
    DWORD granularity = 0;
    void* const from = reinterpret_cast<void*>(r->base + first * kPage);
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, from, static_cast<SIZE_T>((end - first) * kPage), addrs.data(), &count, &granularity) != 0) return false;
    for (ULONG_PTR i = 0; i < count; ++i) {
        const uint64_t written = (reinterpret_cast<uint64_t>(addrs[i]) - r->base) / kPage;
        if (test(r->prot.get(), written)) on_written(written);
    }
    return true;
}

// Reads and resets the write-watch record of the armed pages of a VAMM region, the sleeping ones left out (nobody wrote them):
// on_written(page) for each one the CPU wrote. The armed pages of a reservation that cannot be queried (unmapped) are dropped, and
// on_lost(count) is told. Returns the number of queries. The caller holds the region's lock exclusive.
template <class OnWritten, class OnLost>
uint64_t query_armed_pages(Region* r, OnWritten&& on_written, OnLost&& on_lost) {
    if (r->nwords == 0) return 0;
    while (r->armed_lo <= r->armed_hi && !r->prot[r->armed_lo].load(std::memory_order_acquire)) ++r->armed_lo;
    if (r->armed_lo > r->armed_hi) {
        r->armed_lo = UINT64_MAX;
        r->armed_hi = 0;
        return 0;
    }
    const uint64_t end = std::min(r->npages, (r->armed_hi + 1) * 64);
    uint64_t queries = 0;
    auto query = [&](uint64_t first, uint64_t last) {
        ++queries;
        return query_written(r, first, last, on_written);
    };
    // [memory] ww_span = 0: one query per 64 KiB granule, for bisecting from a player's install.
    static const bool span_enabled = nxrt::config_get_bool("memory", "ww_span", true);
    for (uint64_t page = find_watched(r, r->armed_lo * 64, end); page < end;) {
        const uint64_t block_end = std::min(end, find_unit_end(r, page, kWatchBlock));
        const uint64_t watched_end = find_watched_end(r, page, block_end);
        if (!span_enabled || !query(page, watched_end)) {
            for (uint64_t first = page; first < block_end;) {
                const uint64_t granule_end = std::min(block_end, find_unit_end(r, first, kGranuleBytes));
                if (!query(first, granule_end)) {
                    uint64_t lost = 0;
                    wake_locked(r, first, granule_end - first);
                    for (uint64_t p = first; p < granule_end; p = find_watched(r, p + 1, granule_end), ++lost) drop_armed_page(r, p);
                    on_lost(lost);
                }
                first = find_watched(r, granule_end, block_end);
            }
        }
        page = find_watched(r, block_end, end);
    }
    return queries;
}

// Quiet pages fall asleep, a few runs a call. The protection comes first, then a last query: a write since the poll is reported now, a
// later one faults. Exclusive lock, once per poll.
constexpr uint32_t kQuietPolls = 240;      // a page sleeps after one to two windows of so many polls without a write
constexpr uint32_t kPollsPerSleep = 8;
constexpr int kRunsPerSleep = 4;
template <class OnWritten>
void put_quiet_pages_to_sleep(Region* r, OnWritten&& on_written) {
    const uint32_t poll = ++r->polls;
    if (poll % kQuietPolls == 0) {
        r->written_before.swap(r->written_lately);
        for (uint64_t w = 0; w < r->nwords; ++w) r->written_lately[w].store(0, std::memory_order_relaxed);
    }
    const bool is_turn = (poll + static_cast<uint32_t>(r->slot)) % kPollsPerSleep == 0;   // not every region at the same poll
    if (!is_turn) return;
    int runs = 0;
    for (uint64_t w = r->armed_lo; w <= r->armed_hi && runs < kRunsPerSleep; ++w) {
        uint64_t quiet = get_watched(r, w) & ~r->written_lately[w].load(std::memory_order_relaxed) & ~r->written_before[w].load(std::memory_order_relaxed);
        while (quiet && runs < kRunsPerSleep) {
            const int shift = std::countr_zero(quiet), length = std::countr_one(quiet >> shift);
            const uint64_t first = w * 64 + static_cast<uint64_t>(shift), end = first + static_cast<uint64_t>(length);
            quiet &= length == 64 ? 0 : ~(((uint64_t{1} << length) - 1) << shift);
            if (must_stay_awake(r, r->base + first * kPage, r->base + end * kPage)) {
                set_bits(r->written_lately.get(), first, end - first, true);   // not asked again at every turn
                continue;
            }
            ++runs;
            protect_pages(r, first, end, PAGE_READONLY, [&](uint64_t from, uint64_t to) {
                set_bits(r->asleep.get(), from, to - from, true);
                if (!query_written(r, from, to, on_written)) wake_locked(r, from, to - from);
            });
        }
    }
}

// VAMM regions (r->vamm): the pages the CPU wrote since their arm lose their armed and valid bits and count as written, like a write
// fault elsewhere. Owner.
std::atomic<uint64_t> g_ww_polls{0}, g_ww_poll_us{0}, g_ww_poll_hits{0};
void poll_write_watch(Region* r) {
    NXFT_MIN("ww.poll", 1000000);
    const auto t0 = std::chrono::steady_clock::now();
    ExclusiveLock lk(r);
    uint64_t local_hits = 0;
    const uint64_t local_polls = query_armed_pages(
        r,
        [&](uint64_t page) {
            drop_armed_page(r, page);
            ++local_hits;
        },
        [&](uint64_t lost) { local_hits += lost; });
    if (local_polls) g_ww_polls.fetch_add(local_polls, std::memory_order_relaxed);
    if (local_hits) g_ww_poll_hits.fetch_add(local_hits, std::memory_order_relaxed);
    g_ww_poll_us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
    static std::atomic<uint64_t> last_ms{0};
    const uint64_t now = GetTickCount64();
    uint64_t l = last_ms.load();
    if (now - l >= 10000 && last_ms.compare_exchange_strong(l, now))
        NXLOG_I(kTag, "vamm write watch, last 10 s: %llu queries in %.1f ms, %llu written pages found",
                (unsigned long long)g_ww_polls.exchange(0), g_ww_poll_us.exchange(0) / 1000.0, (unsigned long long)g_ww_poll_hits.exchange(0));
}

// [memory] vamm_write_watch (default on): regions may also lie in the alias window [kAliasBase, +kAliasSize), where MapPhysicalMemory
// commits private pages (the nn::os VAMM: XC3 NS2's big vertex/index pools). arm() takes only private pages there (MEM_PRIVATE: a
// MapSharedMemory / MapTransferMemory view of the heap section in the same window is another view of heap pages and never armed), and
// svc_memory.cpp forgets the pages of every Map/UnmapPhysicalMemory before it changes them.
bool vamm_watch_on() {
    static const bool on = config_get_bool("memory", "vamm_write_watch", true);
    return on;
}

}  // namespace

void keep_awake(uint64_t addr, uint64_t size) {
    if (!in_alias_window(addr, addr + size)) return;
    {
        std::lock_guard<std::mutex> lk(g_awake_mu);
        g_awake.emplace_back(addr, size);
    }
    wake_pages(addr, size);   // after the entry: a page that falls asleep meanwhile did so before this gets the region's lock
}

void let_sleep(uint64_t addr, uint64_t size) {
    std::lock_guard<std::mutex> lk(g_awake_mu);
    const auto held = std::find(g_awake.begin(), g_awake.end(), std::make_pair(addr, size));
    if (held != g_awake.end()) g_awake.erase(held);
}

Region* region_create(uint64_t addr, uint64_t size) {
    if (!size) return nullptr;
    const uint64_t start = addr & ~(kPage - 1), end = (addr + size + kPage - 1) & ~(kPage - 1);
    const bool vamm = vamm_watch_on() && in_alias_window(start, end);
    if (!vamm && (!heap_exists() || start < kHeapBase || end > kHeapBase + heap_reserved())) return nullptr;
    auto r = std::make_unique<Region>();
    r->vamm = vamm;
    r->base = start;
    r->npages = (end - start) / kPage;
    r->nwords = (r->npages + 63) / 64;
    for (auto* bm : {&r->prot, &r->valid, &r->written, &r->ban, &r->guard}) {
        bm->reset(new std::atomic<uint64_t>[r->nwords]);
        for (uint64_t i = 0; i < r->nwords; ++i) (*bm)[i].store(0, std::memory_order_relaxed);
    }
    if (vamm)
        for (auto* bm : {&r->asleep, &r->written_lately, &r->written_before}) *bm = std::make_unique<std::atomic<uint64_t>[]>(r->nwords);
    r->releasing.reset(new std::atomic<uint16_t>[r->npages]);
    for (uint64_t i = 0; i < r->npages; ++i) r->releasing[i].store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_veh) g_veh = AddVectoredExceptionHandler(1, on_fault);
        if (!g_veh) {
            NXLOG_W(kTag, "AddVectoredExceptionHandler failed: no write tracking");
            return nullptr;
        }
        int slot = -1;
        for (int i = 0; i < kSlots; ++i)
            if (!g_slots[i].load()) { slot = i; break; }
        if (slot < 0) {
            NXLOG_W(kTag, "region table full (%d): no write tracking for %llx", kSlots, static_cast<unsigned long long>(start));
            return nullptr;
        }
        r->slot = slot;
        g_slots[slot].store(r.get(), std::memory_order_seq_cst);
        if (slot >= g_hi.load()) g_hi.store(slot + 1, std::memory_order_seq_cst);
        g_live.fetch_add(1, std::memory_order_seq_cst);
    }
    // Pages that another view shows can never be tracked. Published first, so an alias made from now on bans them through ban_section.
    std::vector<std::pair<uint64_t, uint64_t>> views;
    heap_alias_ranges(views);
    for (const auto& v : views) {
        const uint64_t lo = std::max(start, kHeapBase + v.first), hi = std::min(end, kHeapBase + v.first + v.second);
        if (lo < hi) set_bits(r->ban.get(), (lo - start) / kPage, (hi - lo) / kPage, true);
    }
    return r.release();
}

void region_destroy(Region* r) {
    if (!r) return;
    // Writable again first (faults on armed pages wait for the lock and then find the page writable), then out of the table.
    wake_pages(r->base, r->npages * kPage);
    {
    ExclusiveLock lk(r);
    for (uint64_t p = 0; p < r->npages && !r->vamm;) {
        if (!test(r->prot.get(), p)) { ++p; continue; }
        uint64_t q = p;
        while (q < r->npages && test(r->prot.get(), q)) ++q;
        set_bits(r->prot.get(), p, q - p, false);
        set_bits(r->guard.get(), p, q - p, false);
        DWORD was = 0;
        VirtualProtect(reinterpret_cast<void*>(r->base + p * kPage), static_cast<SIZE_T>((q - p) * kPage), PAGE_READWRITE, &was);
        p = q;
    }
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_slots[r->slot].store(nullptr, std::memory_order_seq_cst);
        g_live.fetch_sub(1, std::memory_order_seq_cst);
    }
    while (g_busy.load(std::memory_order_seq_cst) != 0) std::this_thread::yield();
    delete r;
}

uint64_t region_base(const Region* r) { return r ? r->base : 0; }
uint64_t region_pages(const Region* r) { return r ? r->npages : 0; }

bool arm(Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    nxrt::HitchTimer ht(nxrt::kHpWwArm);
    const uint64_t a = r->base + first * kPage, n = count * kPage;
    // The heap's page table says whether every page is committed read-write (memory.h heap_rw_pages). A VirtualQuery walk over the heap
    // view costs a walk of every page of the run of identical pages after the address (5 to 85 ms on a 10 GiB heap), under the exclusive
    // lock that the game's write faults wait for: the 70 ms frames of the hitch line's "write-watch arming" (notes/pacing.md). The table
    // is read before the lock (memory.cpp takes its lock first and region locks inside it); a change since shows in the epoch.
    const uint64_t epoch = heap_epoch();
    const int table = heap_rw_pages(a, n);
    wake_pages(a, n);
    ExclusiveLock lk(r);
    if (any_set(r->ban.get(), first, count)) return false;
    // A file read (or a mapping change in memory.cpp) into these pages is in progress: leave them alone. Its scope is published before it
    // releases pages under the shared lock, so either this sees it, or its release waits for this arm and undoes it.
    if (os_write_overlaps(a, a + n)) return false;
    if (table == 1 && heap_epoch() == epoch) {
        if (!r->vamm) {
            // what the walk below checks besides the table: no page read-guarded here, or read-only because another region armed it
            if (any_set(r->guard.get(), first, count)) return false;
            bool other = false;
            g_busy.fetch_add(1, std::memory_order_seq_cst);
            const int hi = g_hi.load(std::memory_order_seq_cst);
            for (int i = 0; i < hi && !other; ++i) {
                Region* o = g_slots[i].load(std::memory_order_seq_cst);
                if (!o || o == r) continue;
                const uint64_t lo = std::max(a, o->base), end = std::min(a + n, o->base + o->npages * kPage);
                if (lo < end) other = any_set(o->prot.get(), (lo - o->base) / kPage, (end - lo) / kPage);
            }
            g_busy.fetch_sub(1, std::memory_order_seq_cst);
            if (other) return false;
        }
    } else if (table == 0) {
        return false;
    } else {
        // every page committed read-write (the guest may have changed a protection; a page it made read-only is not ours to take)
        for (uint64_t cur = a; cur < a + n;) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof mbi) != sizeof mbi || mbi.State != MEM_COMMIT) return false;
            if (r->vamm && mbi.Type != MEM_PRIVATE) return false;   // a view of the heap section in the alias window: not trackable
            const DWORD pr = mbi.Protect & 0xff;
            const bool already = pr == PAGE_READONLY && all_set(r->prot.get(), (cur - r->base) / kPage,
                                                                (std::min<uint64_t>(a + n, reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize) - cur) / kPage);
            if ((pr != PAGE_READWRITE && !already) || (mbi.Protect & PAGE_GUARD)) return false;
            cur = std::min<uint64_t>(a + n, reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize);
        }
    }
    if (r->vamm) {   // the pages' write-watch record from now on; the owner polls it (take_written / capture_poll)
        if (ResetWriteWatch(reinterpret_cast<void*>(a), static_cast<SIZE_T>(n)) != 0) {
            for (uint64_t g = a & ~(kGranuleBytes - 1); g < a + n; g += kGranuleBytes) {
                const uint64_t lo = std::max(g, a), hi = std::min(g + kGranuleBytes, a + n);
                if (ResetWriteWatch(reinterpret_cast<void*>(lo), static_cast<SIZE_T>(hi - lo)) != 0) return false;
            }
        }
        set_bits(r->prot.get(), first, count, true);
        set_bits(r->valid.get(), first, count, true);
        set_bits(r->written_lately.get(), first, count, true);
        const uint64_t aw0 = first >> 6, aw1 = (first + count - 1) >> 6;
        if (aw0 < r->armed_lo) r->armed_lo = aw0;
        if (aw1 > r->armed_hi) r->armed_hi = aw1;
        return true;
    }
    // Under the exclusive lock no fault is handled until both bits and protection are in place; a write that faults meanwhile waits and
    // then releases the page. A write that lands before the protection does not fault, and the owner's copy (made later) still sees it.
    set_bits(r->prot.get(), first, count, true);
    set_bits(r->valid.get(), first, count, true);
    DWORD was = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(a), static_cast<SIZE_T>(n), PAGE_READONLY, &was)) {
        drop_valid(r, first, count);
        set_bits(r->prot.get(), first, count, false);
        return false;
    }
    const uint64_t aw0 = first >> 6, aw1 = (first + count - 1) >> 6;
    if (aw0 < r->armed_lo) r->armed_lo = aw0;
    if (aw1 > r->armed_hi) r->armed_hi = aw1;
    return true;
}

bool all_valid(const Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    return all_set(r->valid.get(), first, count);
}

uint64_t count_valid_losses(const Region* r) { return r->valid_losses.load(std::memory_order_acquire); }

bool page_valid(const Region* r, uint64_t page) { return r && page < r->npages && test(r->valid.get(), page); }
bool any_valid(const Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages) return false;
    const uint64_t end = first + std::min(count, r->npages - first);
    for (uint64_t p = first; p < end;) {
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if (r->valid[p >> 6].load(std::memory_order_acquire) & mask) return true;
        p += hi - lo;
    }
    return false;
}
bool page_banned(const Region* r, uint64_t page) { return !r || page >= r->npages || test(r->ban.get(), page); }

void invalidate(Region* r, uint64_t first, uint64_t count) {
    if (!r || first >= r->npages) return;
    count = std::min(count, r->npages - first);
    drop_valid(r, first, count);
}

void set_guard_handler(GuardHandler fn) { g_guard_fn.store(fn, std::memory_order_release); }

bool guard(Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    if (r->vamm) return false;   // the GPU may hold these pages: they stay readable
    ExclusiveLock lk(r);
    if (!all_set(r->prot.get(), first, count) || any_set(r->ban.get(), first, count)) return false;
    const uint64_t a = r->base + first * kPage, n = count * kPage;
    if (os_write_overlaps(a, a + n)) return false;
    set_bits(r->guard.get(), first, count, true);
    DWORD was = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(a), static_cast<SIZE_T>(n), PAGE_NOACCESS, &was)) {
        VirtualProtect(reinterpret_cast<void*>(a), static_cast<SIZE_T>(n), PAGE_READONLY, &was);
        set_bits(r->guard.get(), first, count, false);
        return false;
    }
    return true;
}

void unguard(Region* r, uint64_t first, uint64_t count) {
    if (!r || first >= r->npages) return;
    count = std::min(count, r->npages - first);
    if (!count || !any_set(r->guard.get(), first, count)) return;
    ExclusiveLock lk(r);
    unguard_locked(r, first, count);
}

bool all_armed(const Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    return all_set(r->prot.get(), first, count);
}

bool all_valid_or_armed(const Region* r, uint64_t first, uint64_t count, const std::atomic<uint64_t>* alt) {
    if (!r || !alt || !count || first >= r->npages || count > r->npages - first) return false;
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        const uint64_t ok = r->valid[w].load(std::memory_order_acquire) |
                            (r->prot[w].load(std::memory_order_acquire) & alt[w].load(std::memory_order_acquire));
        if ((ok & mask) != mask) return false;
        p += hi - lo;
    }
    return true;
}

uint64_t guard_faults() { return g_guard_faults.load(std::memory_order_relaxed); }

std::atomic<bool> g_capture_owns_vamm{false};
std::atomic<uint64_t> g_cap_forgot{0}, g_cap_pollfail{0};
CaptureStats take_capture_stats() {
    CaptureStats stats;
    stats.forgotten = g_cap_forgot.exchange(0);
    stats.failed_queries = g_cap_pollfail.exchange(0);
    stats.woken = g_woken.exchange(0);
    for_regions(alias_base(), kAliasSize, [&](Region* r, uint64_t, uint64_t) {
        for (uint64_t w = 0; w < r->nwords; ++w) {
            stats.asleep += static_cast<uint64_t>(std::popcount(r->asleep[w].load(std::memory_order_relaxed)));
            stats.watched += static_cast<uint64_t>(std::popcount(get_watched(r, w)));
        }
    });
    return stats;
}
void set_capture_owns_vamm(bool on) { g_capture_owns_vamm.store(on); }
bool region_is_vamm(const Region* r) { return r && r->vamm; }

void capture_poll(Region* r, std::vector<uint64_t>& out) {
    if (!r || !r->vamm) return;
    ExclusiveLock lk(r);
    const auto on_written = [&](uint64_t page) {
        out.push_back(page);
        r->written_lately[page >> 6].fetch_or(bit(page), std::memory_order_relaxed);
    };
    query_armed_pages(r, on_written, [](uint64_t) { g_cap_pollfail.fetch_add(1, std::memory_order_relaxed); });
    static const bool may_sleep = config_get_bool("memory", "ww_sleep", true);
    if (may_sleep) put_quiet_pages_to_sleep(r, on_written);
}

void release_written(Region* r, uint64_t pg) {
    if (!r || pg >= r->npages) return;
    ExclusiveLock lk(r);
    drop_armed_page(r, pg);
}

void take_written(Region* r, std::vector<uint64_t>& out) {
    if (!r) return;
    if (r->vamm && !g_capture_owns_vamm.load(std::memory_order_relaxed)) poll_write_watch(r);
    for (uint64_t w = 0; w < r->nwords; ++w) {
        if (!r->written[w].load(std::memory_order_relaxed)) continue;
        uint64_t v = r->written[w].exchange(0, std::memory_order_acq_rel);
        while (v) {
            const unsigned long b = static_cast<unsigned long>(std::countr_zero(v));
            v &= v - 1;
            const uint64_t page = w * 64 + b;
            if (page < r->npages) out.push_back(page);
        }
    }
}

namespace {
// An OS-call slot over [p, p + n) (OsWriteScope, OsReadScope): arm() and guard() leave the range alone while it is held.
int os_slot_acquire(const void* p, uint64_t n) {
    const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = (reinterpret_cast<uint64_t>(p) + n + kPage - 1) & ~(kPage - 1);
    for (int i = 0; i < kOsSlots; ++i) {
        uint64_t expect = 0;
        if (g_os[i].hi.load(std::memory_order_relaxed) == 0 && g_os[i].lo.compare_exchange_strong(expect, lo | 1, std::memory_order_seq_cst)) {
            g_os[i].lo.store(lo, std::memory_order_seq_cst);
            g_os[i].hi.store(hi, std::memory_order_seq_cst);
            return i;
        }
    }
    g_os_overflow.fetch_add(1, std::memory_order_seq_cst);
    return kOsSlots;
}

void os_slot_release(int slot) {
    if (slot < 0) return;
    if (slot == kOsSlots) {
        g_os_overflow.fetch_sub(1, std::memory_order_seq_cst);
        return;
    }
    g_os[slot].hi.store(0, std::memory_order_seq_cst);
    g_os[slot].lo.store(0, std::memory_order_seq_cst);
}
}  // namespace

OsWriteScope::OsWriteScope(const void* p, uint64_t n) {
    if (!n) return;
    slot_ = os_slot_acquire(p, n);
    before_os_write(p, n);
}

OsWriteScope::~OsWriteScope() { os_slot_release(slot_); }

OsReadScope::OsReadScope(const void* p, uint64_t n) {
    if (!n) return;
    slot_ = os_slot_acquire(p, n);   // first: guard() cannot take a page of the range back between the fetch and the OS call
    before_os_read(p, n);
}

OsReadScope::~OsReadScope() { os_slot_release(slot_); }

void before_os_read(const void* p, uint64_t n) {
    // guarded pages only: their owner makes them current and they become read-only (armed) again, which the OS can read. Armed pages
    // stay armed: a read does not change them.
    if (!n || g_live.load(std::memory_order_acquire) == 0) return;
    const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = reinterpret_cast<uint64_t>(p) + n;
    for (uint64_t a = lo; a < hi; a += kPage)
        if (guarded_at(a)) {
            if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(a);
            drop_guard(a, kPage);
        }
}

void before_os_write(const void* p, uint64_t n) {
    // guarded pages first: their owner makes them current (the write may cover only part of a page), outside the region locks
    if (n && g_live.load(std::memory_order_acquire) != 0) {
        const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = reinterpret_cast<uint64_t>(p) + n;
        for (uint64_t a = lo; a < hi; a += kPage)
            if (guarded_at(a)) {
                if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(a);
                drop_guard(a, kPage);
            }
    }
    for_regions(reinterpret_cast<uint64_t>(p), n, [](Region* r, uint64_t first, uint64_t count) {
        for (uint64_t q = first; q < first + count; ++q)
            if (test(r->prot.get(), q)) release_page(r, q);
    });
    wake_pages(reinterpret_cast<uint64_t>(p), n);   // no longer armed: they cannot fall asleep again
}

void forget(uint64_t addr, uint64_t size, bool ban) {
    for_regions(addr, size, [ban](Region* r, uint64_t first, uint64_t count) {
        if (ban) set_bits(r->ban.get(), first, count, true);
        if (!any_set(r->prot.get(), first, count) && !any_set(r->valid.get(), first, count)) return;
        for (uint64_t q = first; q < first + count; ++q)
            if (test(r->valid.get(), q)) g_cap_forgot.fetch_add(1, std::memory_order_relaxed);
        for (uint64_t q = first; q < first + count; ++q)           // guarded pages: read-only first (the owner's newer copy is dropped)
            if (test(r->guard.get(), q)) {              // protection first, then the bit (see unguard_locked)
                DWORD was = 0;
                VirtualProtect(reinterpret_cast<void*>(r->base + q * kPage), kPage, PAGE_READONLY, &was);
                r->guard[q >> 6].fetch_and(~bit(q), std::memory_order_acq_rel);
            }
        for (uint64_t q = first; q < first + count; ++q)           // armed pages go back to read-write (the caller may then set its own)
            if (test(r->prot.get(), q)) release_page(r, q);
        drop_valid(r, first, count);
        set_bits(r->written.get(), first, count, true);
    });
    wake_pages(addr, size);
}

void ban_section(uint64_t offset, uint64_t size) { forget(kHeapBase + offset, size, true); }

uint64_t faults() { return g_faults.load(std::memory_order_relaxed); }
uint64_t fault_waits() { return g_waits.load(std::memory_order_relaxed); }

}  // namespace nxrt::mem::ww

