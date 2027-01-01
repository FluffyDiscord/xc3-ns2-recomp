// SPDX-License-Identifier: GPL-3.0-or-later
// Page write tracking of guest memory (S38). The owner of a region "arms" pages: they become read-only for the CPU, and the first
// write to one of them faults; a vectored exception handler makes the page writable again, marks it written and lets the write go on.
// The owner (the NVN back end keeps device-local copies of pool pages, nvn_gpu_pool.cpp) then knows which pages changed without reading
// them. Only the CPU's view is protected: the GPU reaches the same physical pages through its own import and never faults.
//
// Limits, all handled here or by the callers named:
//  * Regions lie in the heap's primary view (mem::kHeapBase). A page the guest can also reach through an alias view (svcMapMemory and
//    friends, mem::heap_alias) is banned: a write through the alias would not fault. memory.cpp calls forget() for every change of
//    mapping or protection it makes, so an armed page never ends up with a protection somebody else chose.
//  * Writes by the operating system into guest memory (ReadFile into a buffer) do not raise an exception: the call fails instead. The file
//    readers call before_os_write() on the destination first (services/fs_*.cpp).
//  * Reads by the operating system from guest memory (WriteFile from a buffer, ReadProcessMemory) fail the same way on a guarded page
//    (PAGE_NOACCESS, the read guards below). Callers hold an OsReadScope over the source first.
//  * Granularity is the 4 KiB page.
#pragma once
#include <atomic>
#include <cstdint>
#include <vector>

namespace nxrt::mem::ww {

struct Region;

// Largest host reservation of MapPhysicalMemory (svc_memory.cpp), aligned to its size: what one GetWriteWatch query covers.
constexpr uint64_t kWatchBlock = 2ull << 20;

// A region over [addr, addr + size) (page aligned down/up). Null when the range is not inside the heap's primary view or the tracker is
// unavailable. Any thread; the region has one owner thread for the calls below marked "owner".
Region* region_create(uint64_t addr, uint64_t size);
// Makes every armed page writable again and frees the region. Owner.
void region_destroy(Region* r);
uint64_t region_base(const Region* r);
uint64_t region_pages(const Region* r);

// Owner: arms pages [first, first + count): read-only, and valid until written. False when a page could not be protected (not committed
// read-write, banned): nothing in the run is armed then.
bool arm(Region* r, uint64_t first, uint64_t count);
// Owner: true when every page of the run is armed and nobody wrote it since.
bool all_valid(const Region* r, uint64_t first, uint64_t count);
// Any thread: how often pages stopped being valid. A range that was all valid after this was read still is while it reads the same.
uint64_t count_valid_losses(const Region* r);
bool page_valid(const Region* r, uint64_t page);
// Owner: some page of [first, first + count) is valid (pages past the region are not); word by word (rt agent).
bool any_valid(const Region* r, uint64_t first, uint64_t count);
bool page_banned(const Region* r, uint64_t page);
// Owner: the owner changed the pages itself (the GPU wrote them): no longer valid, still armed (the next arm() re-validates them).
void invalidate(Region* r, uint64_t first, uint64_t count);
// Owner: appends the pages written by the CPU since the last call (page indices) and clears that record.
void take_written(Region* r, std::vector<uint64_t>& out);

// ---- submit-time capture (VAMM regions only; the nvn pool mirrors, nvn_gpu_pool.cpp mirror_capture) ----------------------------------
// The OS write-watch record of a region has one consumer. With set_capture_owns_vamm(true) that is the capture on the game's submitting
// thread: take_written no longer polls VAMM regions (it still returns pages release_written gave back).
void set_capture_owns_vamm(bool on);
bool region_is_vamm(const Region* r);
// Any thread: appends the armed pages the CPU wrote since the last poll (and resets their watch, so a write from now on is seen by the next
// poll). The pages STAY armed and valid: the caller copies their bytes now and keeps the copy current. A reservation that cannot be queried
// (unmapped) drops its armed pages the old way (written, not valid) instead of appending them.
// [memory] ww_sleep: a page nobody wrote for a few hundred polls falls asleep. It becomes read-only and later polls skip it; its first write
// faults once, wakes it and is reported by the next poll like any other.
void capture_poll(Region* r, std::vector<uint64_t>& out);
// Any thread, around the life of a GPU import of guest memory at its own address: no page in [addr, addr + size) is asleep meanwhile, because
// a protection change under a live import hung an NVIDIA GPU. One let_sleep per keep_awake, with the same range.
void keep_awake(uint64_t addr, uint64_t size);
void let_sleep(uint64_t addr, uint64_t size);
// Any thread: a page capture_poll returned that the caller does not copy, or a copy it gives up: not armed, not valid, written. A sleeping
// page stays asleep.
void release_written(Region* r, uint64_t page);
struct CaptureStats {
    uint64_t forgotten = 0;        // since the last call: tracked pages dropped by forget (Map/UnmapPhysicalMemory),
    uint64_t failed_queries = 0;   // reservations capture_poll could not query,
    uint64_t woken = 0;            // sleeping pages woken
    uint64_t asleep = 0;           // now: pages capture_poll skips
    uint64_t watched = 0;          // and pages it asks about
};
CaptureStats take_capture_stats();

// Any thread: the operating system is about to write [p, p + n) (a file read into guest memory): armed pages in the range become writable
// and count as written. Cheap when no region exists.
void before_os_write(const void* p, uint64_t n);
// The same for the lifetime of the object, and no page of the range is armed again until it ends: hold it around the ReadFile calls,
// and memory.cpp holds it around every change of mapping or protection it makes.
class OsWriteScope {
public:
    OsWriteScope(const void* p, uint64_t n);
    ~OsWriteScope();
    OsWriteScope(const OsWriteScope&) = delete;
    OsWriteScope& operator=(const OsWriteScope&) = delete;
private:
    int slot_ = -1;
};
// Any thread: the operating system is about to read [p, p + n) (WriteFile from guest memory): guarded pages in the range are made
// current by the guard handler and become readable. Armed pages stay armed. Cheap when no region exists.
void before_os_read(const void* p, uint64_t n);
// The same for the lifetime of the object, and no page of the range is guarded (or armed) again until it ends: hold it around the OS
// call that reads guest memory.
class OsReadScope {
public:
    OsReadScope(const void* p, uint64_t n);
    ~OsReadScope();
    OsReadScope(const OsReadScope&) = delete;
    OsReadScope& operator=(const OsReadScope&) = delete;
private:
    int slot_ = -1;
};
// memory.cpp: the mapping or protection of [addr, addr + size) is about to change. Armed pages there are made read-write again and
// forgotten (no longer valid or armed); memory.cpp then sets its own protection. ban: they can never be armed again (another view of
// them exists).
void forget(uint64_t addr, uint64_t size, bool ban);
// Section offsets [offset, offset + size) got another view (memory.cpp, heap_alias): those pages are banned in every region.
void ban_section(uint64_t offset, uint64_t size);

// ---- read guards (the NVN back end's deferred compute results, nvn_gpu_pool.cpp) ----------------------------------------------
// The owner's copy of guarded pages is newer than the CPU's: they are PAGE_NOACCESS, and the first CPU access of any kind (read or
// write, any thread) calls the guard handler with the address before the access goes on. The handler makes the CPU's pages current and
// calls unguard(); if a page is still guarded when it returns, it is unguarded here (the access then sees what the pages hold). Only
// armed pages (read-only because of arm) can be guarded; unguard makes them read-only again (armed, not valid). A file read into guarded
// pages (before_os_write) calls the handler first; a change of mapping or protection (forget) drops the guard without it.
using GuardHandler = void (*)(uint64_t addr);
void set_guard_handler(GuardHandler fn);
// Owner: guards pages [first, first + count). False when a page is not armed (written since, never armed, banned) or a file read is
// in progress there: nothing is guarded then. Pages already guarded stay so.
bool guard(Region* r, uint64_t first, uint64_t count);
// Any thread: the guarded pages among [first, first + count) become read-only (armed) again.
void unguard(Region* r, uint64_t first, uint64_t count);
// Owner: true when every page of the run is still armed (read-only or guarded: the CPU did not write it since it was armed).
bool all_armed(const Region* r, uint64_t first, uint64_t count);
// Owner: true when every page of the run is valid, or still armed with its bit set in `alt` (one bit per page of the region, the caller's
// own bitmap). A word of 64 pages at a time: the NVN back end asks this for every buffer a draw binds.
bool all_valid_or_armed(const Region* r, uint64_t first, uint64_t count, const std::atomic<uint64_t>* alt);
uint64_t guard_faults();   // accesses that hit a guarded page (statistics)

uint64_t faults();     // write faults handled so far (statistics)
uint64_t fault_waits(); // rounds a fault spent waiting for another thread's release of the same page (statistics; stays 0 for foreign faults)

}  // namespace nxrt::mem::ww
