// SPDX-License-Identifier: GPL-3.0-or-later
// The XAudio2 host sink (src/services/audio_xaudio2.cpp). The cases that open the user's output device run only with
// NXTEST_AUDIO_DEVICE set, and skip when there is none.
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <vector>

#include "nxrt/audio_sink.h"
#include "test_framework.h"

NXTEST_GROUP(svc_xaudio2)

using namespace nxrt;

namespace {

constexpr uint32_t kRate = 48000;
constexpr uint32_t kPieceFrames = kRate / 100;   // 10 ms

// `frames` frames of silence: these cases open the real output device and only look at its queue.
void fill_silence(std::vector<int16_t>& out, uint32_t frames, uint32_t channels) { out.assign(static_cast<size_t>(frames) * channels, 0); }

bool may_open_device() {
    const bool is_allowed = std::getenv("NXTEST_AUDIO_DEVICE") != nullptr;
    if (!is_allowed) nxtest::skip("NXTEST_AUDIO_DEVICE not set: the output device is left alone");
    return is_allowed;
}

}  // namespace

NXTEST(xaudio2_factory_returns_sink) {
    std::shared_ptr<audio::AudioSink> s = audio::make_xaudio2_sink();
    CHECK(s != nullptr);
    if (s) CHECK_EQ(std::string(s->name()), std::string("xaudio2"));
}

NXTEST(xaudio2_stereo_100ms_queues_and_accepts_all) {
    if (!may_open_device()) return;
    auto s = audio::make_xaudio2_sink();
    REQUIRE(s != nullptr);
    if (!s->open(kRate, 2)) {
        nxtest::skip("no audio device");
        return;
    }
    std::vector<int16_t> piece;
    uint32_t offered = 0, accepted = 0;
    for (int i = 0; i < 10; i++) {   // 10 x 10 ms = 100 ms
        fill_silence(piece, kPieceFrames, 2);
        accepted += s->write(piece.data(), kPieceFrames);
        offered += kPieceFrames;
    }
    CHECK_EQ(offered, 4800u);
    CHECK_EQ(accepted, offered);
    CHECK(s->queued_frames() > 0);
    s->close();
    CHECK_EQ(s->queued_frames(), 0u);
}

NXTEST(xaudio2_overfill_drops_and_does_not_crash) {
    if (!may_open_device()) return;
    auto s = audio::make_xaudio2_sink();
    REQUIRE(s != nullptr);
    if (!s->open(kRate, 2)) {
        nxtest::skip("no audio device");
        return;
    }
    std::vector<int16_t> piece;
    fill_silence(piece, kPieceFrames, 2);
    uint64_t offered = 0, accepted = 0;
    // 200 x 10 ms = 2 s offered faster than real time. Until 2026-11-21 the queue limit (about 12 buffers) dropped the
    // rest, which cost 1.9M frames and A/V drift on a long film; submit() now waits up to 5 ms for room instead
    // (audio_xaudio2.cpp, kMaxQueued). So nothing is dropped - and this write blocks for about the audio's own length.
    for (int i = 0; i < 200; i++) {
        accepted += s->write(piece.data(), kPieceFrames);
        offered += kPieceFrames;
    }
    CHECK(accepted > 0);
    CHECK_EQ(accepted, offered);
    s->close();
}

NXTEST(xaudio2_reopen_six_channels) {
    if (!may_open_device()) return;
    auto s = audio::make_xaudio2_sink();
    REQUIRE(s != nullptr);
    if (!s->open(kRate, 2)) {
        nxtest::skip("no audio device");
        return;
    }
    s->close();
    if (!s->open(kRate, 6)) {
        nxtest::skip("no 5.1 output (device refused 6 channels)");
        return;
    }
    std::vector<int16_t> piece;
    fill_silence(piece, kPieceFrames, 6);
    CHECK_EQ(s->write(piece.data(), kPieceFrames), kPieceFrames);
    CHECK(s->queued_frames() > 0);
    s->close();
}

NXTEST(xaudio2_double_close_is_safe) {
    if (!may_open_device()) return;
    auto s = audio::make_xaudio2_sink();
    REQUIRE(s != nullptr);
    s->close();   // never opened
    s->close();
    CHECK_EQ(s->queued_frames(), 0u);
    if (s->open(kRate, 2)) {
        s->close();
        s->close();
        CHECK_EQ(s->queued_frames(), 0u);
    }
}

NXTEST(xaudio2_rejects_bad_channel_count) {
    if (!may_open_device()) return;
    auto s = audio::make_xaudio2_sink();
    REQUIRE(s != nullptr);
    CHECK(!s->open(kRate, 4));
    CHECK_EQ(s->write(nullptr, 0), 0u);
}
