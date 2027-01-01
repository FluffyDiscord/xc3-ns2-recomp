// SPDX-License-Identifier: GPL-3.0-or-later
// Handing a command list to the render thread in parts (nvn_replay_ahead.h). A part may only go ahead when everything the game will submit before it is
// known and complete. That is learned from the last frames, by the order in which the game begins its lists: a list goes out in parts
// after kConfirmations frames in which the lists before it no longer grew once its first part would have been handed over.
#include "nvn_replay_ahead.h"

#include <algorithm>
#include <mutex>

#include "nvn_gpu.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::nvn::be {
namespace {

constexpr const char* kTag = "nvn.ahead";
constexpr int kConfirmations = 4;
constexpr size_t kMaxLists = 16;   // a frame with more lists goes out as the game submits it

struct Before {
    int place = -1;                       // the list's place among those the game began in the frame
    uint32_t records_at_first_part = 0;
};

struct Order {
    std::vector<Before> before;   // the lists the game submits before this one
    int confirmations = 0;
    bool is_checked = false;      // records_at_first_part is this frame's
    bool is_sent = false;         // this frame's first part is handed over
};

struct State {
    std::mutex lock;
    std::vector<Ref<CommandBuffer>> frame;   // the buffers of the lists begun since the last submit, in order
    Order orders[kMaxLists];                 // by place
    uint64_t frame_number = 0;               // submits of the game so far
    bool is_off = false;                     // the learned order was wrong once
};

State& st() {
    static State s;
    return s;
}

uint32_t read_part_length() {
    static const uint32_t length = static_cast<uint32_t>(std::max<int64_t>(config_get_int("nvn", "replay_ahead", 0), 0));
    return length;
}

// What `buffer` has recorded so far, as a list of its own; the buffer goes on with an empty one
Ref<CmdList> take_recorded(CommandBuffer& buffer) {
    CmdList& rest = *buffer.rec;
    Ref<CmdList> part(new CmdList());
    part->bytes.swap(rest.bytes);
    part->held.swap(rest.held);
    part->fence_syncs.swap(rest.fence_syncs);
    part->called.swap(rest.called);
    std::swap(part->record_count, rest.record_count);
    std::swap(part->draw_count, rest.draw_count);
    rest.bytes.reserve(part->bytes.size());
    if (buffer.tpool) rest.hold(buffer.tpool);
    rest.taken.push_back(part);
    return part;
}

// The buffer still recording the list that began at `place`, null when it cannot be taken.
// @invariant only this thread's lists: another thread could be recording into its list right now
CommandBuffer* find_takeable(const State& s, int place) {
    if (place < 0 || static_cast<size_t>(place) >= s.frame.size()) return nullptr;
    CommandBuffer* buffer = s.frame[place].get();
    if (buffer->recorder != std::this_thread::get_id()) return nullptr;
    const bool is_takeable = buffer->recording && buffer->rec && buffer->rec->place_in_frame == place && buffer->open_counters == 0;
    return is_takeable ? buffer : nullptr;
}

bool is_begun_in_frame(const State& s, const CmdList& list) { return list.place_in_frame >= 0 && list.frame_number == s.frame_number; }

void stop_after_wrong_order(State& s) {
    if (s.is_off) return;
    s.is_off = true;
    NXLOG_W(kTag, "a list was replayed in part before one it should follow: one frame's commands ran out of order. replay_ahead is off from here on.");
}

// The game submitted the list of `place` after `before`
void learn_order(State& s, int place, const std::vector<Before>& before) {
    Order& order = s.orders[place];
    bool is_as_learned = order.is_checked && order.before.size() == before.size();
    for (size_t i = 0; is_as_learned && i < before.size(); ++i) {
        const uint32_t expected = order.is_sent ? 0 : order.before[i].records_at_first_part;
        is_as_learned = order.before[i].place == before[i].place && before[i].records_at_first_part == expected;
    }
    if (order.is_sent && !is_as_learned) stop_after_wrong_order(s);
    order.is_checked = order.is_sent = false;
    order.confirmations = is_as_learned ? order.confirmations + 1 : 0;
    order.before = before;
}

}  // namespace

void note_list_begins(CommandBuffer& buffer) {
    if (read_part_length() == 0) return;
    State& s = st();
    std::lock_guard<std::mutex> lk(s.lock);
    if (s.is_off || s.frame.size() >= kMaxLists) return;
    buffer.open_counters = 0;
    buffer.recorder = std::this_thread::get_id();
    buffer.rec->place_in_frame = static_cast<int>(s.frame.size());
    buffer.rec->frame_number = s.frame_number;
    s.frame.push_back(Ref<CommandBuffer>::share(&buffer));
}

void prepare_recorded_part(CommandBuffer& buffer) {
    const uint32_t part_length = read_part_length();
    if (part_length == 0 || !buffer.rec || buffer.rec->record_count < part_length || buffer.open_counters != 0 || !gpu::can_prepare()) return;
    State& s = st();
    std::vector<Ref<CmdList>> parts;
    {
        std::lock_guard<std::mutex> lk(s.lock);
        if (s.is_off) return;
        if (find_takeable(s, buffer.rec->place_in_frame) != &buffer) return;
        Order& order = s.orders[buffer.rec->place_in_frame];
        bool is_ready = order.confirmations >= kConfirmations;
        for (Before& before : order.before) {
            const CommandBuffer* earlier = find_takeable(s, before.place);
            if (!earlier) is_ready = false;
            if (!order.is_checked) before.records_at_first_part = earlier ? earlier->rec->record_count : UINT32_MAX;
        }
        order.is_checked = true;
        if (!is_ready) return;
        if (!order.is_sent)
            for (const Before& before : order.before) parts.push_back(take_recorded(*find_takeable(s, before.place)));
        order.is_sent = true;
    }
    parts.push_back(take_recorded(buffer));
    gpu::prepare(parts);
}

void note_submitted_lists(const std::vector<Ref<CmdList>>& lists) {
    if (read_part_length() == 0) return;
    State& s = st();
    std::lock_guard<std::mutex> lk(s.lock);
    std::vector<Before> before;
    for (const Ref<CmdList>& list : lists) {
        if (list->place_in_frame < 0) break;
        learn_order(s, list->place_in_frame, before);
        for (const CalledList& target : list->called) {
            const Ref<CmdList> called = handle_lookup(target.handle, false);
            const bool is_of_this_frame = called && is_begun_in_frame(s, *called);
            if (!is_of_this_frame) continue;
            std::vector<Before> before_call = before;
            before_call.push_back({list->place_in_frame, target.records_before});
            learn_order(s, called->place_in_frame, before_call);
        }
        before.push_back({list->place_in_frame, list->record_count});
    }
    for (Order& order : s.orders) {
        if (order.is_sent) stop_after_wrong_order(s);
        if (order.is_checked) order.confirmations = 0;
        order.is_checked = order.is_sent = false;
    }
    s.frame.clear();
    ++s.frame_number;
}

}  // namespace nxrt::nvn::be
