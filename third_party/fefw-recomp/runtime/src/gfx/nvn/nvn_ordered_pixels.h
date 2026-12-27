// SPDX-License-Identifier: GPL-3.0-or-later
// A game draws objects that blend into what is below them: each reads the pixel it draws to, so the game waits before every one. The rewritten
// shader reads that pixel from a storage image and writes its result there too, inside a fragment shader interlock: overlapping pixels run one
// after the other in the order they were drawn, and nothing has to wait.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace nxrt::nvn::be::gpu {

struct OwnTargetRead {
    uint32_t set = 0, binding = 0;   // the texture binding that holds one of the draw's colour targets
    uint32_t attachment = 0;         // which one

    bool operator==(const OwnTargetRead&) const = default;
};

// The k-th read becomes the storage image at set 3, binding k. False with a reason in `why`, `out` untouched, unless every read is proven to be of
// the shader's own pixel (`vertex` tells which varying holds the position) and the shader neither discards nor sets its depth.
bool order_own_pixel_reads(const std::vector<uint32_t>& vertex, const std::vector<uint32_t>& fragment, const std::vector<OwnTargetRead>& reads,
                           std::vector<uint32_t>& out, std::string& why);

}  // namespace nxrt::nvn::be::gpu
