// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

class Semaphore {
public:
    explicit Semaphore(const Instance& instance_);
    ~Semaphore();

    [[nodiscard]] u64 CurrentTick() const noexcept {
        return current_tick.load(std::memory_order_acquire);
    }

    [[nodiscard]] u64 KnownGpuTick() const noexcept {
        return gpu_tick.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsFree(u64 tick) const noexcept {
        return KnownGpuTick() >= tick;
    }

    [[nodiscard]] u64 NextTick() noexcept {
        return current_tick.fetch_add(1, std::memory_order_release);
    }

    [[nodiscard]] vk::Semaphore Handle() const noexcept {
        return semaphore.get();
    }

    /// Refresh the known GPU tick
    void Refresh();

#ifdef __ANDROID__
    /// Acquire a reset binary fence for submitting `tick` without timeline semaphores.
    [[nodiscard]] vk::Fence AcquireFence();

    /// Track a submitted binary fence for `tick` on the background watcher thread.
    void NotifySubmitted(u64 tick, vk::Fence fence);

    /// Waits for `tick` or stops early when `stoken` is requested.
    bool WaitInterruptible(u64 tick, const std::stop_token& stoken);
#else
    void NotifySubmitted(u64 tick) {
        (void)tick;
        Refresh();
    }
#endif

    /// Waits for a tick to be hit on the GPU
    void Wait(u64 tick);

protected:
    const Instance& instance;
    vk::UniqueSemaphore semaphore;    ///< Timeline semaphore (desktop).
    std::atomic<u64> gpu_tick{0};     ///< Current known GPU tick.
    std::atomic<u64> current_tick{1}; ///< Current logical tick.
#ifdef __ANDROID__
    struct InFlight {
        u64 tick;
        vk::Fence fence;
    };
    std::mutex watch_mutex;
    std::condition_variable watch_cv;
    std::condition_variable done_cv;
    std::deque<InFlight> inflight;
    std::vector<vk::Fence> free_fences;
    bool watch_stop{false};
    std::thread watch_thread;
#endif
};

} // namespace Vulkan
