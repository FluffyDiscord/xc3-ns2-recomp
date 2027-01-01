// SPDX-License-Identifier: GPL-3.0-or-later
// The render thread's side of nxrt/instance_rows.h
#pragma once

#include <memory>
#include <vector>

#include "nvn_gpu_internal.h"
#include "nxrt/instance_rows.h"

namespace nxrt::nvn::be::gpu {

using RowLists = std::vector<std::unique_ptr<instance_rows::RowList>>;

RowLists take_row_lists();                         // any thread: what the game listed since the last call
void record_row_lists(Frame& f, RowLists lists);   // after the copies of the game memory taken together with them
void instance_rows_shutdown();

}  // namespace nxrt::nvn::be::gpu
