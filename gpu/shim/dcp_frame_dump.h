// SPDX-License-Identifier: GPL-2.0-or-later
// Diagnostics: the presented frames of a time window saved as pictures, for flicker and corruption hunts.
// DCP_FRAME_DUMP=<folder> turns it on; DCP_FRAME_DUMP_AT=<seconds after the first presented frame> (default 60) and
// DCP_FRAME_DUMP_COUNT=<frames> (default 120) choose the window; DCP_FRAME_DUMP_EVERY=<milliseconds> keeps one frame per
// interval instead of every frame (menu walks). Each frame is f<NNNN>.ppm (binary RGB) and a line in
// frames.txt (index, milliseconds since the first frame, reused, game frame, guest draws so far). For diagnostics.

#pragma once

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
class Scheduler;
} // namespace Vulkan

namespace DcpFrameDump {

/// Present thread, with the frame image in TransferSrcOptimal: records its copy when this frame is to be saved.
/// True when a copy was recorded.
bool Record(const Vulkan::Instance& instance, vk::CommandBuffer cmdbuf, vk::Image image, vk::Format format, u32 width,
            u32 height, bool reused, bool game_frame, u64 draws);

/// Present thread, after every presentation's submission (`tick`): pictures whose copy the GPU has finished go to
/// the writer thread. It waits only when all copy buffers are in flight, so the game keeps its pace.
void Collect(Vulkan::Scheduler& scheduler, u64 tick);

} // namespace DcpFrameDump
