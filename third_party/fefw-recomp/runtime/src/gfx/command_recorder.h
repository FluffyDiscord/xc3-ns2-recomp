// SPDX-License-Identifier: GPL-3.0-or-later
// Records Vulkan commands on a thread of its own ("nvn-record").
//
// install() puts writers in the place of volk's vkCmd* pointers. For a command buffer started with begin(), a writer copies the call into a ring;
// the recorder thread runs the calls in order. Every other command buffer goes straight to the driver on the calling thread.
//
// One thread writes the stream: the one that calls begin().
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include <volk.h>

namespace nxrt::gfx::recorder {

void install(bool enabled);   // after volkLoadDevice
void start();                 // does nothing unless install() was called with true
void stop();                  // runs what is written, then ends the thread
bool is_running();

void begin(VkCommandBuffer cb);
void end(VkCommandBuffer cb);
void flush();         // the recorder sees everything written so far
void forget_open();   // the open command buffers were reset

// Waits until everything written so far ran on the recorder thread. From any thread.
void drain();

// While it lives, the open command buffers are recorded by the calling thread: for libraries that record into them on their own.
class DirectScope {
public:
    DirectScope();
    ~DirectScope();
    DirectScope(const DirectScope&) = delete;
    DirectScope& operator=(const DirectScope&) = delete;

private:
    VkCommandBuffer open_[2];
};

namespace detail {
struct Entry {
    void (*run)(Entry*);
    Entry* next;
    uint64_t end;   // stream position behind the entry
};
constexpr size_t kLargestKept = 256u << 10;

void* reserve(size_t bytes);
void append(Entry* entry);
}  // namespace detail

// Copies `count` values into the stream, for a call posted next. Null stays null.
template <class T>
const T* keep(const T* values, size_t count) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (!is_running() || !values || count == 0) return values;
    void* kept = detail::reserve(sizeof(T) * count);
    std::memcpy(kept, values, sizeof(T) * count);
    return static_cast<const T*>(kept);
}

// Runs `call` on the recorder thread, after everything written before it.
template <class Call>
void post(const Call& call) {
    static_assert(std::is_trivially_copyable_v<Call> && std::is_trivially_destructible_v<Call>);
    if (!is_running()) {
        call();
        return;
    }
    struct Kept : detail::Entry {
        Call call;
    };
    auto* kept = static_cast<Kept*>(detail::reserve(sizeof(Kept)));
    std::memcpy(static_cast<void*>(&kept->call), &call, sizeof call);
    kept->run = [](detail::Entry* entry) { static_cast<Kept*>(entry)->call(); };
    detail::append(kept);
}

}  // namespace nxrt::gfx::recorder
