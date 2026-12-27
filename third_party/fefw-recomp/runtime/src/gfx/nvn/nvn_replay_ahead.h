// SPDX-License-Identifier: GPL-3.0-or-later
// [nvn] replay_ahead: the render thread replays the part of a command list that is already recorded while the game still records the rest.
// It goes to the GPU from the game's own submit on (gpu::prepare).
#pragma once
#include <vector>

#include "nvn_cmd.h"

namespace nxrt::nvn::be {

void note_list_begins(CommandBuffer& buffer);                           // game thread, buffer.rec is the new list
void prepare_recorded_part(CommandBuffer& buffer);                       // game thread, where the next render targets are set
void note_submitted_lists(const std::vector<Ref<CmdList>>& lists);      // game thread, before the game's own submit

}  // namespace nxrt::nvn::be
