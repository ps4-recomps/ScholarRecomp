// SPDX-License-Identifier: GPL-2.0-or-later
// dcp: DCP_GPU_TIMER=1 - where the GPU's time goes, without changing the frame's structure. A timestamp is written
// right before each render pass begins and right after it ends (outside the pass, where no barrier or pass break is
// added); the time inside is charged to the pass, grouped by its size, attachment count and targets, and the time
// from one pass's end to the next one's begin (copies, compute dispatches such as detiling, barriers, clears) to
// "between passes". Each submission gets its own slice of the query pool, read only once the scheduler's timeline
// says that submission completed (no wait), then reset from the host and reused. The older DCP_GPU_PROFILE
// (vk_gpu_profiler.h) hangs Diablo III at start-up (2026-11-10).

#pragma once

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_platform.h"

namespace Vulkan {

class GpuTimer {
public:
    static bool Enabled() {
        static const bool enabled = [] {
            const char* env = std::getenv("DCP_GPU_TIMER");
            return env && env[0] == '1';
        }();
        return enabled;
    }
    static GpuTimer*& Instance() {
        static GpuTimer* timer = nullptr;
        return timer;
    }

    GpuTimer(vk::Device device_, double period_ns_) : device{device_}, period_ns{period_ns_} {
        const vk::QueryPoolCreateInfo info = {
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = NumSlices * SliceQueries,
        };
        pool = Check<"create GPU timer query pool">(device.createQueryPoolUnique(info));
        device.resetQueryPool(*pool, 0, NumSlices * SliceQueries);
        for (u32 i = 0; i < NumSlices; ++i) {
            free_slices.push_back(i);
        }
        std::printf("GPU timer: on (timestamp period %.2f ns, %u slices of %u queries)\n", period_ns, NumSlices,
                    SliceQueries);
    }

    /// Before a pass's begin is recorded: the query index to write, or -1 (nothing recorded).
    s32 PassBegin(u64 key, u16 width, u16 height, u32 colors, bool depth, u64 first_target) {
        std::scoped_lock lock{mutex};
        if (!Acquire() || slices[active].used + 2 > SliceQueries) {
            return -1;
        }
        if (!labels.contains(key)) {
            labels.emplace(key, Label{width, height, colors, depth, first_target});
        }
        auto& slice = slices[active];
        const u32 query = slice.used++;
        slice.passes.push_back({key, query, ~0u});
        open = true;
        return s32(active * SliceQueries + query);
    }
    /// After a pass's end is recorded: the query index to write, or -1.
    s32 PassEnd() {
        std::scoped_lock lock{mutex};
        if (!open || active < 0) {
            return -1;
        }
        open = false;
        auto& slice = slices[active];
        if (slice.passes.empty() || slice.used >= SliceQueries) {
            return -1;
        }
        const u32 query = slice.used++;
        slice.passes.back().end = query;
        return s32(active * SliceQueries + query);
    }
    /// The submission that carries the active slice was handed to the queue with this tick.
    void Submitted(u64 tick) {
        std::scoped_lock lock{mutex};
        if (active < 0) {
            return;
        }
        slices[active].tick = tick;
        pending.push_back(u32(active));
        active = -1;
        open = false;
    }
    /// Reads the slices whose submissions completed (`done(tick)`).
    template <typename Done>
    void Poll(Done&& done) {
        std::scoped_lock lock{mutex};
        while (!pending.empty() && done(slices[pending.front()].tick)) {
            Read(pending.front());
            free_slices.push_back(pending.front());
            pending.pop_front();
        }
    }
    /// Every 5 s from the frame stats: GPU ms per frame by pass label and between passes.
    void Report(u32 frames) {
        std::scoped_lock lock{mutex};
        if (!frames) {
            return;
        }
        std::vector<std::pair<u64, Total>> rows(totals.begin(), totals.end());
        std::ranges::sort(rows, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
        double in_passes = 0;
        for (const auto& row : rows) {
            in_passes += row.second.ms;
        }
        std::printf("GPU timer: %.2f ms/frame in render passes (%zu kinds), %.2f ms/frame between them; %u frames\n",
                    in_passes / frames, rows.size(), between_ms / frames, frames);
        for (size_t i = 0; i < rows.size() && i < 20; ++i) {
            const auto& [key, total] = rows[i];
            const auto& label = labels[key];
            std::printf("  %6.3f ms/frame %6.1f/frame  %ux%u, %u colour%s%s, target %llx\n", total.ms / frames,
                        double(total.count) / frames, label.width, label.height, label.colors,
                        label.colors == 1 ? "" : "s", label.depth ? " + depth" : "",
                        static_cast<unsigned long long>(label.first_target & 0xffffff));
        }
        totals.clear();
        between_ms = 0;
    }
    vk::QueryPool Pool() const {
        return *pool;
    }

private:
    static constexpr u32 NumSlices = 64;
    static constexpr u32 SliceQueries = 2048;
    struct Pass {
        u64 key;
        u32 begin, end;
    };
    struct Slice {
        u32 used = 0;
        u64 tick = 0;
        std::vector<Pass> passes;
    };
    struct Label {
        u16 width, height;
        u32 colors;
        bool depth;
        u64 first_target;
    };
    struct Total {
        double ms = 0;
        u64 count = 0;
    };

    bool Acquire() {
        if (active >= 0) {
            return true;
        }
        if (free_slices.empty()) {
            return false; // every slice waits for its submission: this one goes untimed
        }
        active = s32(free_slices.back());
        free_slices.pop_back();
        auto& slice = slices[active];
        if (slice.used) {
            device.resetQueryPool(*pool, u32(active) * SliceQueries, slice.used);
        }
        slice.used = 0;
        slice.passes.clear();
        return true;
    }
    void Read(u32 index) {
        auto& slice = slices[index];
        if (slice.used == 0) {
            return;
        }
        std::vector<u64> stamps(slice.used);
        const auto result = device.getQueryPoolResults(*pool, index * SliceQueries, slice.used,
                                                       slice.used * sizeof(u64), stamps.data(), sizeof(u64),
                                                       vk::QueryResultFlagBits::e64);
        if (result != vk::Result::eSuccess) {
            return; // not all written (a pass left open): skip this submission
        }
        const Pass* previous = nullptr;
        for (const auto& pass : slice.passes) {
            if (pass.end == ~0u) {
                continue;
            }
            auto& total = totals[pass.key];
            total.ms += double(stamps[pass.end] - stamps[pass.begin]) * period_ns / 1e6;
            ++total.count;
            if (previous) {
                between_ms += double(stamps[pass.begin] - stamps[previous->end]) * period_ns / 1e6;
            }
            previous = &pass;
        }
    }

    std::mutex mutex;
    vk::Device device;
    double period_ns;
    vk::UniqueQueryPool pool;
    std::array<Slice, NumSlices> slices{};
    std::vector<u32> free_slices;
    std::deque<u32> pending;
    s32 active = -1;
    bool open = false;
    std::unordered_map<u64, Label> labels;
    std::unordered_map<u64, Total> totals;
    double between_ms = 0;
};

} // namespace Vulkan
