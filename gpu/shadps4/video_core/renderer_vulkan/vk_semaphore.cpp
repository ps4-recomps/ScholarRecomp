// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <limits>
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"

#include "common/assert.h"

namespace Vulkan {

// Finite 1 s slice instead of UINT64_MAX: older Mesa Turnip KGSL drivers overflow
// `os_time_get_nano() + UINT64_MAX` in kgsl_queue_wait_fence (Mesa MR !44838).
constexpr u64 WAIT_TIMEOUT = 1'000'000'000ULL;

Semaphore::Semaphore(const Instance& instance_) : instance{instance_} {
#ifdef __ANDROID__
    // On Mesa Turnip KGSL drivers prior to upstream MR !44838 (commit e984ef29), timeline
    // semaphores poll pending points with timeout=0 inside BOTH vkGetSemaphoreCounterValue() AND
    // vkQueueSubmit() (vk_sync_timeline_gc), which KGSL interprets as an indefinite blocking wait
    // for the entire GPU queue. Avoid VK_SEMAPHORE_TYPE_TIMELINE completely on Android by tracking
    // submissions with a pool of binary VkFences waited asynchronously with non-zero timeouts.
    watch_thread = std::thread([this] {
        Common::SetCurrentThreadName("dcp:VkSemWatch");
        const vk::Device device = instance.GetDevice();
        while (true) {
            InFlight item{};
            {
                std::unique_lock lk{watch_mutex};
                watch_cv.wait(lk, [this] { return watch_stop || !inflight.empty(); });
                if (watch_stop && inflight.empty()) {
                    return;
                }
                item = inflight.front();
            }
            while (true) {
                const auto res = device.waitForFences(item.fence, VK_TRUE, 100'000'000ULL);
                if (res == vk::Result::eSuccess) {
                    Check(device.resetFences(item.fence));
                    {
                        std::scoped_lock lk{watch_mutex};
                        inflight.pop_front();
                        free_fences.push_back(item.fence);
                        u64 prev = gpu_tick.load(std::memory_order_acquire);
                        while (prev < item.tick &&
                               !gpu_tick.compare_exchange_weak(prev, item.tick,
                                                               std::memory_order_release,
                                                               std::memory_order_relaxed)) {
                        }
                    }
                    done_cv.notify_all();
                    break;
                }
                if (res == vk::Result::eTimeout) {
                    std::scoped_lock lk{watch_mutex};
                    if (watch_stop) {
                        return;
                    }
                    continue;
                }
                return;
            }
        }
    });
#else
    const vk::StructureChain semaphore_chain = {
        vk::SemaphoreCreateInfo{},
        vk::SemaphoreTypeCreateInfo{
            .semaphoreType = vk::SemaphoreType::eTimeline,
            .initialValue = 0,
        },
    };
    auto [semaphore_result, sem] =
        instance.GetDevice().createSemaphoreUnique(semaphore_chain.get());
    ASSERT_MSG(semaphore_result == vk::Result::eSuccess, "Failed to create master semaphore: {}",
               vk::to_string(semaphore_result));
    semaphore = std::move(sem);
#endif
}

Semaphore::~Semaphore() {
#ifdef __ANDROID__
    {
        std::scoped_lock lk{watch_mutex};
        watch_stop = true;
    }
    watch_cv.notify_all();
    done_cv.notify_all();
    if (watch_thread.joinable()) {
        watch_thread.join();
    }
    const vk::Device device = instance.GetDevice();
    for (auto f : free_fences) {
        device.destroyFence(f);
    }
    for (const auto& item : inflight) {
        device.destroyFence(item.fence);
    }
#endif
}

#ifdef __ANDROID__
vk::Fence Semaphore::AcquireFence() {
    {
        std::scoped_lock lk{watch_mutex};
        if (!free_fences.empty()) {
            const vk::Fence f = free_fences.back();
            free_fences.pop_back();
            return f;
        }
    }
    return Check<"create semaphore fence">(instance.GetDevice().createFence({}));
}

void Semaphore::NotifySubmitted(u64 tick, vk::Fence fence) {
    {
        std::scoped_lock lk{watch_mutex};
        inflight.push_back({tick, fence});
    }
    watch_cv.notify_one();
}

bool Semaphore::WaitInterruptible(u64 tick, const std::stop_token& stoken) {
    if (IsFree(tick)) {
        return true;
    }
    std::unique_lock lk{watch_mutex};
    while (!IsFree(tick) && !watch_stop && !stoken.stop_requested()) {
        done_cv.wait_for(lk, std::chrono::milliseconds(5));
    }
    return IsFree(tick);
}
#endif

void Semaphore::Refresh() {
#ifdef __ANDROID__
    return;
#else
    u64 this_tick{};
    u64 counter{};
    do {
        this_tick = gpu_tick.load(std::memory_order_acquire);
        auto [counter_result, cntr] = instance.GetDevice().getSemaphoreCounterValue(*semaphore);
        ASSERT_MSG(counter_result == vk::Result::eSuccess,
                   "Failed to get master semaphore value: {}", vk::to_string(counter_result));
        counter = cntr;
        if (counter < this_tick) {
            return;
        }
    } while (!gpu_tick.compare_exchange_weak(this_tick, counter, std::memory_order_release,
                                             std::memory_order_relaxed));
#endif
}

void Semaphore::Wait(u64 tick) {
    // No need to wait if the GPU is ahead of the tick
    if (IsFree(tick)) {
        return;
    }
#ifdef __ANDROID__
    std::unique_lock lk{watch_mutex};
    done_cv.wait(lk, [this, tick] { return IsFree(tick) || watch_stop; });
#else
    // Update the GPU tick and try again
    Refresh();
    if (IsFree(tick)) {
        return;
    }

    // If none of the above is hit, fallback to a regular wait
    const vk::SemaphoreWaitInfo wait_info = {
        .semaphoreCount = 1,
        .pSemaphores = &semaphore.get(),
        .pValues = &tick,
    };

    // dcp: only a timeout is retried. A lost device returns at once, so retrying everything spun forever: the
    // game showed its last frame with the sound still playing (Supermedo/bloodborne_pc eb7a197).
    vk::Result result;
    while ((result = instance.GetDevice().waitSemaphores(&wait_info, WAIT_TIMEOUT)) == vk::Result::eTimeout) {
    }
    ASSERT_MSG(result == vk::Result::eSuccess, "Waiting for the GPU failed: {} (the GPU device was lost?)",
               vk::to_string(result));
    u64 prev = gpu_tick.load(std::memory_order_acquire);
    while (prev < tick &&
           !gpu_tick.compare_exchange_weak(prev, tick, std::memory_order_release,
                                           std::memory_order_relaxed)) {
    }
    Refresh();
#endif
}

} // namespace Vulkan
