// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>

namespace nxrt::media {

// True when a packet can start a stream: a VP8 / VP9 key frame, or an AV1 temporal unit that carries a sequence header.
// 8 VP8, 9 VP9, 10 AV1 (the codec ids the decoders use).
inline bool packet_starts_stream(int codec, const uint8_t* d, size_t n) {
    if (!d || !n) return false;
    if (codec == 8) return (d[0] & 1) == 0;   // VP8 frame tag: bit 0 clear = key frame
    if (codec == 9) {                         // VP9 uncompressed header: marker(2) profile(2) [reserved] show_existing(1) frame_type(1)
        if ((d[0] >> 6) != 2) return false;
        const unsigned profile = ((d[0] >> 5) & 1u) | (((d[0] >> 4) & 1u) << 1);
        unsigned bit = 4;   // next unread bit of the first byte
        if (profile == 3) ++bit;
        const auto at = [&](unsigned b) { return (d[b >> 3] >> (7 - (b & 7))) & 1u; };
        if ((bit >> 3) >= n) return false;
        if (at(bit)) return false;   // show_existing_frame
        return ((bit + 1) >> 3) < n && at(bit + 1) == 0;
    }
    if (codec == 10) {   // AV1 OBUs: type 1 is the sequence header
        size_t i = 0;
        while (i < n) {
            const uint8_t h = d[i++];
            const unsigned type = (h >> 3) & 15u;
            if (type == 1) return true;
            if (h & 4) ++i;   // extension byte
            if (!(h & 2)) return false;   // no size field: the OBU runs to the end
            uint64_t sz = 0;
            for (unsigned s = 0; s < 8 && i < n; ++s) {
                const uint8_t b = d[i++];
                sz |= static_cast<uint64_t>(b & 0x7f) << (7 * s);
                if (!(b & 0x80)) break;
            }
            i += static_cast<size_t>(sz);
        }
    }
    return false;
}

}  // namespace nxrt::media
