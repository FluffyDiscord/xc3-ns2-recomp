// SPDX-License-Identifier: GPL-3.0-or-later
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <vector>

#include "../src/media/nv12_convert.h"
#include "../src/media/video_keyframe.h"
#include "../src/media/video_ffmpeg.h"
#include "nxrt/dispatch.h"
#include "nxrt/game.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"
#include "nxrt/movie_vdec.h"
#include "nxrt/video_codec.h"
#include "test_framework.h"

NXTEST_GROUP(media_vcodec)

namespace nxrt::media {
bool media_film_active();
}

using namespace nxrt;

namespace {

uint64_t call_hle(const char* name, std::initializer_list<uint64_t> args) {
    const uint64_t addr = hle_address(name);
    if (!addr) return 0;
    ::Ctx c{};
    static thread_local unsigned char stack[512];
    c.x[31] = reinterpret_cast<uint64_t>(stack + 256);
    c.x[30] = 0x7100000100ull;
    int i = 0;
    for (uint64_t a : args) c.x[i++] = a;
    dispatch_call(&c, addr);
    return c.x[0];
}

void scalar_i420_to_nv12(std::vector<uint8_t>& out, uint32_t dst_w, uint32_t dst_h,
                         uint32_t src_w, uint32_t src_h,
                         const uint8_t* py, ptrdiff_t sy,
                         const uint8_t* pu, ptrdiff_t su,
                         const uint8_t* pv, ptrdiff_t sv) {
    out.assign(static_cast<size_t>(dst_w) * dst_h + static_cast<size_t>((dst_w + 1) / 2) * 2 * ((dst_h + 1) / 2), 0);
    for (uint32_t r = 0; r < src_h; ++r) {
        std::memcpy(out.data() + static_cast<size_t>(r) * dst_w, py + static_cast<ptrdiff_t>(r) * sy, src_w);
    }
    uint8_t* uv = out.data() + static_cast<size_t>(dst_w) * dst_h;
    const uint32_t cw = (src_w + 1) / 2, ch = (src_h + 1) / 2;
    const uint32_t uv_stride = ((dst_w + 1) / 2) * 2;
    for (uint32_t r = 0; r < ch; ++r) {
        const uint8_t* u = pu + static_cast<ptrdiff_t>(r) * su;
        const uint8_t* v = pv + static_cast<ptrdiff_t>(r) * sv;
        uint8_t* o = uv + static_cast<size_t>(r) * uv_stride;
        for (uint32_t x = 0; x < cw; ++x) {
            o[2 * x] = u[x];
            o[2 * x + 1] = v[x];
        }
    }
}

void check_i420_case(uint32_t src_w, uint32_t src_h, ptrdiff_t sy, ptrdiff_t su, ptrdiff_t sv) {
    const uint32_t dst_w = (src_w + 1) & ~1u;
    const uint32_t dst_h = (src_h + 1) & ~1u;
    const uint32_t cw = (src_w + 1) / 2, ch = (src_h + 1) / 2;
    std::vector<uint8_t> y(static_cast<size_t>(sy) * src_h, 0xA5);
    std::vector<uint8_t> u(static_cast<size_t>(su) * ch, 0x5A);
    std::vector<uint8_t> v(static_cast<size_t>(sv) * ch, 0x3C);
    for (uint32_t r = 0; r < src_h; ++r)
        for (uint32_t c = 0; c < src_w; ++c)
            y[static_cast<size_t>(r) * sy + c] = static_cast<uint8_t>((r * 37 + c * 13) & 0xff);
    for (uint32_t r = 0; r < ch; ++r)
        for (uint32_t c = 0; c < cw; ++c) {
            u[static_cast<size_t>(r) * su + c] = static_cast<uint8_t>((r * 19 + c * 7 + 11) & 0xff);
            v[static_cast<size_t>(r) * sv + c] = static_cast<uint8_t>((r * 29 + c * 5 + 101) & 0xff);
        }
    std::vector<uint8_t> ref;
    scalar_i420_to_nv12(ref, dst_w, dst_h, src_w, src_h, y.data(), sy, u.data(), su, v.data(), sv);
    std::vector<uint8_t> got(ref.size(), 0xCC);
    media::i420_to_nv12(got.data(), dst_w, dst_h, src_w, src_h, y.data(), sy, u.data(), su, v.data(), sv);
    CHECK(got == ref);
}

}  // namespace

NXTEST(hwdec_ladder_keeps_the_known_good_path_first) {
    // NVIDIA keeps Vulkan Video first: that is what ships, and it decoded 4K AV1 on the RTX 4060 laptop we could test
    // (3da072e). CUDA follows as the rescue for the cards where the second Vulkan device takes the process down
    // (#142/#152/#160, all NVIDIA), and D3D11VA is the long-standing last resort.
    const std::vector<media::HwDecBackend> nv = media::hwdec_ladder(0x10DEu);
    REQUIRE(nv.size() == 3);
    CHECK(nv[0] == media::HwDecBackend::Vulkan);
    CHECK(nv[1] == media::HwDecBackend::Cuda);
    CHECK(nv[2] == media::HwDecBackend::D3D11VA);
    // AMD keeps Vulkan Video first too: D3D11VA hands back mosaic frames at 4K on an RX 6800 XT (2026-11-21).
    const std::vector<media::HwDecBackend> amd = media::hwdec_ladder(0x1002u);
    REQUIRE(amd.size() == 2);
    CHECK(amd[0] == media::HwDecBackend::Vulkan);
    CHECK(amd[1] == media::HwDecBackend::D3D11VA);
    // Intel and unknown vendors go straight to the long-standing path: Intel's Vulkan Video crashes (igvkMedia64, #63/#87).
    CHECK(media::hwdec_ladder(0x8086u) == std::vector<media::HwDecBackend>{media::HwDecBackend::D3D11VA});
    CHECK(media::hwdec_ladder(0x0u) == std::vector<media::HwDecBackend>{media::HwDecBackend::D3D11VA});
    CHECK(media::hwdec_ladder(0x13B5u) == std::vector<media::HwDecBackend>{media::HwDecBackend::D3D11VA});
}

NXTEST(i420_to_nv12_matches_scalar_even_and_odd) {
    // Unaligned width with padded strides and odd chroma tail
    check_i420_case(35, 23, 64, 40, 48);
    // Exact SIMD multiple + tail
    check_i420_case(66, 18, 66, 33, 33);
    // Tight 4K horizontal slice (fast path for y memcpy + SSE2 UV interleave)
    check_i420_case(3840, 8, 3840, 1920, 1920);
}

NXTEST(finalize_mid_film_joins_worker_and_ends_audio_decoder) {
    const game::Info* saved_info = &game::info();
    game::Info sw2 = *saved_info;
    sw2.platform = game::Platform::Switch2;
    sw2.movie_video_decoder = true;
    game::set_current(&sw2);

    CHECK(media::install_video_codec_hle());
    CHECK(media::install_audio_decoder_hle());

    const auto before = media::video_codec_stats();

    // Set up an AudioDecoder with registered frames and mark it gated/held behind video PTS
    alignas(16) uint8_t adec_obj[64]{};
    alignas(16) uint8_t af0[0x40]{};
    alignas(16) uint8_t abuf[0x40]{};
    std::vector<uint8_t> pcm_out(4096, 0);
    // AudioDecoder layout: AudioFrame +0x00 = Buffer*; Buffer +0x00 = data, +0x08 = cap, +0x10 = filled, +0x18 = time
    uint64_t p_buf = reinterpret_cast<uint64_t>(abuf);
    uint64_t p_data = reinterpret_cast<uint64_t>(pcm_out.data());
    uint64_t cap = pcm_out.size();
    std::memcpy(af0 + 0x00, &p_buf, 8);
    std::memcpy(abuf + 0x00, &p_data, 8);
    std::memcpy(abuf + 0x08, &cap, 8);
    uint64_t frame_list[1] = {reinterpret_cast<uint64_t>(af0)};

    call_hle("_ZN5movie12AudioDecoder10InitializeEPvmN2nn5movie13MediaMimeTypeENS_24AudioDecoderOutputFormatENS_14AudioCodecModeE",
             {reinterpret_cast<uint64_t>(adec_obj), 0, 0, 66, 2, 1});
    call_hle("_ZN5movie12AudioDecoder18RegisterAudioFrameEPPNS_10AudioFrameEi",
             {reinterpret_cast<uint64_t>(adec_obj), reinterpret_cast<uint64_t>(frame_list), 1});

    // Initialize an AV1 decoder, submit non-EOS packets while started, then finalize immediately with pending > 0
    alignas(16) uint8_t vdec_obj[64]{};
    call_hle("_ZN2nn5codec36InitializeAv1DecoderByTransferMemoryEPNS0_14Av1DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE",
             {reinterpret_cast<uint64_t>(vdec_obj), 0, 0, 0, 1280, 720, 1, 0, 3, 1});
    call_hle("_ZN2nn5codec15StartAv1DecoderEPNS0_14Av1DecoderTypeE", {reinterpret_cast<uint64_t>(vdec_obj)});

    const std::vector<uint8_t> pkt(256, 0);
    for (int i = 0; i < 4; ++i) {
        call_hle("_ZN2nn5codec27SubmitAv1DecoderInputBufferEPNS0_14Av1DecoderTypeEPKvmNS_8TimeSpanEb",
                 {reinterpret_cast<uint64_t>(vdec_obj), reinterpret_cast<uint64_t>(pkt.data()), pkt.size(),
                  static_cast<uint64_t>(i) * 33'000'000ull, 0});
    }

    // Finalizing while worker is busy / packets remain pending must join cleanly and mark audio EOS
    call_hle("_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE", {reinterpret_cast<uint64_t>(vdec_obj)});

    const auto after = media::video_codec_stats();
    CHECK_EQ(after.decoders_created, before.decoders_created + 1);
    CHECK_EQ(after.decoders_destroyed, before.decoders_destroyed + 1);
    CHECK(!media::media_film_active());

    // AudioDecoder must now deliver an EOS-flagged frame (byte +0x10 == 1) without hanging behind the gate
    uint64_t acquired = 0;
    int32_t rc_flag = -1;
    const uint64_t r = call_hle("_ZN5movie12AudioDecoder17AcquireAudioFrameEPPNS_10AudioFrameEPi",
                                {reinterpret_cast<uint64_t>(adec_obj), reinterpret_cast<uint64_t>(&acquired), reinterpret_cast<uint64_t>(&rc_flag)});
    CHECK_EQ(r, 0ull);
    CHECK_EQ(acquired, reinterpret_cast<uint64_t>(af0));
    CHECK_EQ(af0[0x10], 1);

    call_hle("_ZN5movie12AudioDecoder8FinalizeEv", {reinterpret_cast<uint64_t>(adec_obj)});
    game::set_current(saved_info);
}

// Handover 80 §368: the DLC's second CG froze for 35 s because a burst delivery left two frames in `ready` while the AutoClear
// output event can hold one signal. The client wakes once per AcquireAudioFrame, so the frame that carries the end flag - the
// audio track ends about 0.8 s before the picture - was never picked up and AllTracksEndOfStream waited out its timeout.
// The fix re-signals inside adec_acquire while `ready` still holds a frame; this asserts the wake, not just the delivery.
NXTEST(adec_resignals_so_the_end_frame_is_not_stranded) {
    const game::Info* saved_info = &game::info();
    game::Info sw2 = *saved_info;
    sw2.platform = game::Platform::Switch2;
    sw2.movie_video_decoder = true;
    game::set_current(&sw2);

    CHECK(media::install_video_codec_hle());
    CHECK(media::install_audio_decoder_hle());

    alignas(16) uint8_t adec_obj[64]{};
    alignas(16) uint8_t af0[0x40]{}, af1[0x40]{};
    alignas(16) uint8_t abuf0[0x40]{}, abuf1[0x40]{};
    std::vector<uint8_t> pcm0(4096, 0), pcm1(4096, 0);
    uint64_t b0 = reinterpret_cast<uint64_t>(abuf0), b1 = reinterpret_cast<uint64_t>(abuf1);
    uint64_t d0 = reinterpret_cast<uint64_t>(pcm0.data()), d1 = reinterpret_cast<uint64_t>(pcm1.data());
    uint64_t c0 = pcm0.size(), c1 = pcm1.size();
    std::memcpy(af0 + 0x00, &b0, 8);
    std::memcpy(abuf0 + 0x00, &d0, 8);
    std::memcpy(abuf0 + 0x08, &c0, 8);
    std::memcpy(af1 + 0x00, &b1, 8);
    std::memcpy(abuf1 + 0x00, &d1, 8);
    std::memcpy(abuf1 + 0x08, &c1, 8);

    uint64_t frame_list[2] = {reinterpret_cast<uint64_t>(af0), reinterpret_cast<uint64_t>(af1)};
    call_hle("_ZN5movie12AudioDecoder10InitializeEPvmN2nn5movie13MediaMimeTypeENS_24AudioDecoderOutputFormatENS_14AudioCodecModeE",
             {reinterpret_cast<uint64_t>(adec_obj), 0, 0, 66, 2, 1});
    call_hle("_ZN5movie12AudioDecoder18RegisterAudioFrameEPPNS_10AudioFrameEi",
             {reinterpret_cast<uint64_t>(adec_obj), reinterpret_cast<uint64_t>(frame_list), 2});

    // The burst: both frames land in `ready` and the event is signalled once, which is all an AutoClear event can hold.
    media::adec_test_seed_ready(reinterpret_cast<uint64_t>(adec_obj), 2);
    CHECK(media::adec_test_take_output_signal(reinterpret_cast<uint64_t>(adec_obj)));

    uint64_t got = 0;
    int32_t rc_flag = -1;
    call_hle("_ZN5movie12AudioDecoder17AcquireAudioFrameEPPNS_10AudioFrameEPi",
             {reinterpret_cast<uint64_t>(adec_obj), reinterpret_cast<uint64_t>(&got), reinterpret_cast<uint64_t>(&rc_flag)});
    const uint64_t first = got;
    CHECK(first == reinterpret_cast<uint64_t>(af0) || first == reinterpret_cast<uint64_t>(af1));
    // The frame still in `ready` is the one the burst left behind: it is the one that carries the end flag when the audio track
    // ends first, and the one §368 stranded.
    const uint64_t second = first == reinterpret_cast<uint64_t>(af0) ? reinterpret_cast<uint64_t>(af1) : reinterpret_cast<uint64_t>(af0);
    *reinterpret_cast<uint8_t*>(second + 0x10) = 1;
    // Without the re-signal the client never wakes again and the film stalls to its 35 s timeout.
    CHECK(media::adec_test_take_output_signal(reinterpret_cast<uint64_t>(adec_obj)));

    got = 0;
    rc_flag = -1;
    call_hle("_ZN5movie12AudioDecoder17AcquireAudioFrameEPPNS_10AudioFrameEPi",
             {reinterpret_cast<uint64_t>(adec_obj), reinterpret_cast<uint64_t>(&got), reinterpret_cast<uint64_t>(&rc_flag)});
    CHECK_EQ(got, second);
    CHECK_EQ(*reinterpret_cast<uint8_t*>(second + 0x10), 1);

    call_hle("_ZN5movie12AudioDecoder8FinalizeEv", {reinterpret_cast<uint64_t>(adec_obj)});
    game::set_current(saved_info);
}

NXTEST(av1_delayed_frames_drain_on_eos) {
    const char* path = std::getenv("NXRT_TEST_AV1_PKTS");
    if (!path || !*path) {
        nxtest::skip("NXRT_TEST_AV1_PKTS is not set");
        return;
    }
    FILE* f = std::fopen(path, "rb");
    CHECK(f != nullptr);
    if (!f) return;
    uint32_t count = 0;
    std::fread(&count, 4, 1, f);
    std::vector<std::vector<uint8_t>> pkts(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t sz = 0;
        std::fread(&sz, 4, 1, f);
        pkts[i].resize(sz);
        std::fread(pkts[i].data(), 1, sz, f);
    }
    std::fclose(f);

    const game::Info* saved_info = &game::info();
    game::Info sw2 = *saved_info;
    sw2.platform = game::Platform::Switch2;
    sw2.movie_video_decoder = true;
    game::set_current(&sw2);
    CHECK(media::install_video_codec_hle());

    const auto before = media::video_codec_stats();

    alignas(16) uint8_t pref[64]{};
    {
        ::Ctx c{};
        static thread_local unsigned char stack[512];
        c.x[31] = reinterpret_cast<uint64_t>(stack + 256);
        c.x[30] = 0x7100000100ull;
        c.x[8] = reinterpret_cast<uint64_t>(pref);
        c.x[0] = 3840;
        c.x[1] = 2160;
        c.x[2] = 3;
        c.x[3] = 0;
        dispatch_call(&c, hle_address("_ZN2nn5codec25MakeDecodeImagePreferenceEttNS0_24VideoDecoderOutputFormatENS0_15ImageTilingModeE"));
    }

    size_t pool_sz = 0, pool_align = 0;
    call_hle("_ZN2nn5codec31CalculateDecoderImagePoolBufferEPmS1_RKNS0_27VideoDecoderImagePreferenceEj",
             {reinterpret_cast<uint64_t>(&pool_sz), reinterpret_cast<uint64_t>(&pool_align), reinterpret_cast<uint64_t>(pref), 4});
    std::vector<uint8_t> pool_mem(pool_sz + 4096);
    alignas(16) uint8_t pool_obj[64]{};
    call_hle("_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_27VideoDecoderImagePreferenceEj",
             {reinterpret_cast<uint64_t>(pool_obj), reinterpret_cast<uint64_t>(pool_mem.data()), pool_sz, reinterpret_cast<uint64_t>(pref), 4});

    alignas(16) uint8_t vdec_obj[64]{};
    call_hle("_ZN2nn5codec36InitializeAv1DecoderByTransferMemoryEPNS0_14Av1DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE",
             {reinterpret_cast<uint64_t>(vdec_obj), 0, 0, 0, 3840, 2160, 1, 0, 3, 1});
    for (uint32_t i = 0; i < 4; ++i) {
        call_hle("_ZN2nn5codec24RegisterAv1DecoderBufferEPNS0_14Av1DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj",
                 {reinterpret_cast<uint64_t>(vdec_obj), i, reinterpret_cast<uint64_t>(pool_obj), i});
    }
    call_hle("_ZN2nn5codec15StartAv1DecoderEPNS0_14Av1DecoderTypeE", {reinterpret_cast<uint64_t>(vdec_obj)});

    const auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < count; ++i) {
        call_hle("_ZN2nn5codec27SubmitAv1DecoderInputBufferEPNS0_14Av1DecoderTypeEPKvmNS_8TimeSpanEb",
                 {reinterpret_cast<uint64_t>(vdec_obj), reinterpret_cast<uint64_t>(pkts[i].data()), pkts[i].size(),
                  static_cast<uint64_t>(i) * 33'333'333ull, 0});
    }
    call_hle("_ZN2nn5codec27SubmitAv1DecoderInputBufferEPNS0_14Av1DecoderTypeEPKvmNS_8TimeSpanEb",
             {reinterpret_cast<uint64_t>(vdec_obj), 0, 0, 0, 1});

    uint32_t pictures = 0;
    bool got_eos = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!got_eos && std::chrono::steady_clock::now() < deadline) {
        uint32_t idx = 0;
        uint64_t fence[2]{};
        const uint64_t rc = call_hle("_ZN2nn5codec29AcquireAv1DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14Av1DecoderTypeE",
                                     {reinterpret_cast<uint64_t>(&idx), reinterpret_cast<uint64_t>(fence), reinterpret_cast<uint64_t>(vdec_obj)});
        if (rc != 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        while (!call_hle("_ZN2nn2gs17TryWaitNativeSyncERKNS0_16NativeSyncHandleE", {reinterpret_cast<uint64_t>(fence)})) {
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (std::chrono::steady_clock::now() >= deadline) break;
        uint16_t pw = 0, ph = 0, dummy0 = 0, dummy1 = 0;
        int64_t pts = 0;
        uint8_t eos = 0;
        call_hle("_ZN2nn5codec35GetAv1DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS0_14Av1DecoderTypeEj",
                 {reinterpret_cast<uint64_t>(&pw), reinterpret_cast<uint64_t>(&ph), reinterpret_cast<uint64_t>(&dummy0),
                  reinterpret_cast<uint64_t>(&dummy1), reinterpret_cast<uint64_t>(&pts), reinterpret_cast<uint64_t>(&eos),
                  reinterpret_cast<uint64_t>(vdec_obj), idx});
        if (eos) {
            got_eos = true;
            break;
        }
        if (pw == 3840 && ph == 2160) ++pictures;
        call_hle("_ZN2nn5codec29ReleaseAv1DecoderOutputBufferEPNS0_14Av1DecoderTypeEjNS_2gs16NativeSyncHandleE",
                 {reinterpret_cast<uint64_t>(vdec_obj), idx, 0, 0});
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  real 4K AV1 via video_codec: %u/%u pictures in %.1f ms (%.1f fps), eos=%d\n",
                pictures, count, ms, pictures * 1000.0 / ms, got_eos ? 1 : 0);

    call_hle("_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE", {reinterpret_cast<uint64_t>(vdec_obj)});
    call_hle("_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE", {reinterpret_cast<uint64_t>(pool_obj)});

    const auto after = media::video_codec_stats();
    CHECK(got_eos);
    CHECK_EQ(pictures, count);
    CHECK_EQ(after.decode_errors, before.decode_errors);
    game::set_current(saved_info);
}

// A Flush has to rebuild the output queues rather than append to them, and drop the stream's end-of-stream bookkeeping.
// The old code pushed every registered buffer into pend/fifo again (one picture could land in the same buffer twice and
// the client could acquire it twice), and a latched eos_queued swallowed the next stream's end, leaving the player to
// wait out its ~35 s timeout. Both are what a loop / seek / stop-start on the same decoder hits ([media] audit A1/B3).
NXTEST(flush_rebuilds_queues_and_resets_the_end_of_stream) {
    const game::Info* saved_info = &game::info();
    game::Info sw2 = *saved_info;
    sw2.platform = game::Platform::Switch2;
    sw2.movie_video_decoder = true;
    game::set_current(&sw2);
    CHECK(media::install_video_codec_hle());

    alignas(16) uint8_t pref[64]{};
    {
        ::Ctx c{};
        static thread_local unsigned char stack[512];
        c.x[31] = reinterpret_cast<uint64_t>(stack + 256);
        c.x[30] = 0x7100000100ull;
        c.x[8] = reinterpret_cast<uint64_t>(pref);
        c.x[0] = 3840;
        c.x[1] = 2160;
        c.x[2] = 3;
        c.x[3] = 0;
        dispatch_call(&c, hle_address("_ZN2nn5codec25MakeDecodeImagePreferenceEttNS0_24VideoDecoderOutputFormatENS0_15ImageTilingModeE"));
    }
    size_t pool_sz = 0, pool_align = 0;
    call_hle("_ZN2nn5codec31CalculateDecoderImagePoolBufferEPmS1_RKNS0_27VideoDecoderImagePreferenceEj",
             {reinterpret_cast<uint64_t>(&pool_sz), reinterpret_cast<uint64_t>(&pool_align), reinterpret_cast<uint64_t>(pref), 2});
    std::vector<uint8_t> pool_mem(pool_sz + 4096);
    alignas(16) uint8_t pool_obj[64]{};
    call_hle("_ZN2nn5codec26InitializeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeEPvmRKNS0_27VideoDecoderImagePreferenceEj",
             {reinterpret_cast<uint64_t>(pool_obj), reinterpret_cast<uint64_t>(pool_mem.data()), pool_sz, reinterpret_cast<uint64_t>(pref), 2});

    alignas(16) uint8_t vdec_obj[64]{};
    call_hle("_ZN2nn5codec36InitializeAv1DecoderByTransferMemoryEPNS0_14Av1DecoderTypeEPvmmttjNS0_23VideoDecoderInputFormatENS0_24VideoDecoderOutputFormatENS0_22VideoDecoderOutputModeE",
             {reinterpret_cast<uint64_t>(vdec_obj), 0, 0, 0, 3840, 2160, 1, 0, 3, 1});
    for (uint32_t i = 0; i < 2; ++i)
        call_hle("_ZN2nn5codec24RegisterAv1DecoderBufferEPNS0_14Av1DecoderTypeEjPNS0_25VideoDecoderImagePoolTypeEj",
                 {reinterpret_cast<uint64_t>(vdec_obj), i, reinterpret_cast<uint64_t>(pool_obj), i});
    call_hle("_ZN2nn5codec15StartAv1DecoderEPNS0_14Av1DecoderTypeE", {reinterpret_cast<uint64_t>(vdec_obj)});

    auto acquire = [&](uint32_t* idx) {
        uint64_t fence[2]{};
        return call_hle("_ZN2nn5codec29AcquireAv1DecoderOutputBufferEPjPNS_2gs16NativeSyncHandleEPNS0_14Av1DecoderTypeE",
                        {reinterpret_cast<uint64_t>(idx), reinterpret_cast<uint64_t>(fence), reinterpret_cast<uint64_t>(vdec_obj)});
    };
    auto flush = [&] { call_hle("_ZN2nn5codec15FlushAv1DecoderEPNS0_14Av1DecoderTypeE", {reinterpret_cast<uint64_t>(vdec_obj)}); };
    auto submit_eos = [&] {
        return call_hle("_ZN2nn5codec27SubmitAv1DecoderInputBufferEPNS0_14Av1DecoderTypeEPKvmNS_8TimeSpanEb",
                        {reinterpret_cast<uint64_t>(vdec_obj), 0, 0, 0, 1});
    };
    auto wait_for_eos = [&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            uint32_t i = 0;
            uint64_t fence[2]{};
            if (acquire(&i) != static_cast<uint64_t>(0)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            while (!call_hle("_ZN2nn2gs17TryWaitNativeSyncERKNS0_16NativeSyncHandleE", {reinterpret_cast<uint64_t>(fence)})) {
                if (std::chrono::steady_clock::now() >= deadline) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (std::chrono::steady_clock::now() >= deadline) break;
            uint16_t pw = 0, ph = 0, d0 = 0, d1 = 0;
            int64_t pts = 0;
            uint8_t eos = 0;
            call_hle("_ZN2nn5codec35GetAv1DecoderOutputBufferPropertiesEPtS1_S1_S1_PNS_8TimeSpanEPbPNS0_14Av1DecoderTypeEj",
                     {reinterpret_cast<uint64_t>(&pw), reinterpret_cast<uint64_t>(&ph), reinterpret_cast<uint64_t>(&d0),
                      reinterpret_cast<uint64_t>(&d1), reinterpret_cast<uint64_t>(&pts), reinterpret_cast<uint64_t>(&eos),
                      reinterpret_cast<uint64_t>(vdec_obj), i});
            if (eos) return true;
            call_hle("_ZN2nn5codec29ReleaseAv1DecoderOutputBufferEPNS0_14Av1DecoderTypeEjNS_2gs16NativeSyncHandleE",
                     {reinterpret_cast<uint64_t>(vdec_obj), i, 0, 0});
        }
        return false;
    };

    // 1) Flush while both registered buffers are still waiting: the queues must be rebuilt, not appended to. Appending
    //    leaves four fifo entries for two buffers, so the third Acquire would succeed instead of answering 3604.
    flush();
    uint32_t i0 = 0, i1 = 0, i2 = 0;
    const uint64_t a0 = acquire(&i0), a1 = acquire(&i1), a2 = acquire(&i2);
    CHECK_EQ(a0, static_cast<uint64_t>(0));
    CHECK_EQ(a1, static_cast<uint64_t>(0));
    CHECK(a2 != static_cast<uint64_t>(0));   // 3604: only two buffers exist

    // 2) An end of stream after a Flush still reaches a buffer.
    flush();
    CHECK_EQ(submit_eos(), static_cast<uint64_t>(0));
    CHECK(wait_for_eos());

    // 3) ... and the Flush dropped the latch, so a second stream's end is delivered too (the old eos_queued swallowed it).
    flush();
    CHECK_EQ(submit_eos(), static_cast<uint64_t>(0));
    CHECK(wait_for_eos());

    call_hle("_ZN2nn5codec18FinalizeAv1DecoderEPNS0_14Av1DecoderTypeE", {reinterpret_cast<uint64_t>(vdec_obj)});
    call_hle("_ZN2nn5codec24FinalizeDecoderImagePoolEPNS0_25VideoDecoderImagePoolTypeE", {reinterpret_cast<uint64_t>(pool_obj)});
    game::set_current(saved_info);
}

// What the CPU decoder is replayed from when the hardware one fails mid-stream: packet headers taken from real encoder output.
NXTEST(packet_starts_stream_vp8_vp9_av1) {
    using nxrt::media::packet_starts_stream;
    const uint8_t vp9_key[] = {0xa2, 0x49, 0x83, 0x42}, vp9_inter[] = {0xa6, 0x00, 0x40, 0x92};
    const uint8_t vp9_p2_key[] = {0x92, 0x49, 0x83, 0x42}, vp9_p2_inter[] = {0x96, 0x00, 0x40, 0x92};
    const uint8_t vp9_show_existing[] = {0x88, 0x00};
    CHECK(packet_starts_stream(9, vp9_key, sizeof vp9_key));
    CHECK(!packet_starts_stream(9, vp9_inter, sizeof vp9_inter));
    CHECK(packet_starts_stream(9, vp9_p2_key, sizeof vp9_p2_key));
    CHECK(!packet_starts_stream(9, vp9_p2_inter, sizeof vp9_p2_inter));
    CHECK(!packet_starts_stream(9, vp9_show_existing, sizeof vp9_show_existing));
    const uint8_t vp8_key[] = {0x70, 0x51, 0x00, 0x9d}, vp8_inter[] = {0x91, 0x06, 0x00, 0x0f};
    CHECK(packet_starts_stream(8, vp8_key, sizeof vp8_key));
    CHECK(!packet_starts_stream(8, vp8_inter, sizeof vp8_inter));
    const uint8_t av1_key[] = {0x12, 0x00, 0x0a, 0x0b, 0x02, 0x00, 0x00, 0x05, 0x61, 0xe7, 0xf6, 0x63};
    const uint8_t av1_inter[] = {0x12, 0x00, 0x32, 0x8c, 0x02, 0x28, 0x04, 0x00, 0x40, 0x00, 0x00, 0x3d};
    CHECK(packet_starts_stream(10, av1_key, sizeof av1_key));
    CHECK(!packet_starts_stream(10, av1_inter, sizeof av1_inter));
    CHECK(!packet_starts_stream(9, nullptr, 0));
}
