// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_visibility.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "core/memory.h"
#include "dcp_toggles.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

namespace {
constexpr u32 NumSlots = 2048;
constexpr u32 MaxFrames = 6;

bool Store(VAddr address, const Visibility::Words& words, u32 blocks) {
    const std::size_t bytes = blocks * 2 * sizeof(u64);
    auto* target = reinterpret_cast<void*>(address);
    if (Core::Memory::Instance()->TryWriteBacking(target, words.data(), bytes)) {
        return true;
    }
    std::memcpy(target, words.data(), bytes);
    return false;
}
} // namespace

struct VisibilityTests::Shared {
    explicit Shared(vk::Device device_) : device{device_} {
        pool = Check(device.createQueryPoolUnique({
            .queryType = vk::QueryType::eOcclusion,
            .queryCount = NumSlots,
        }));
        device.resetQueryPool(*pool, 0, NumSlots);
    }

    void Write(VAddr address, u32 blocks, u64 test_serial, bool seen) {
        const std::size_t bytes = blocks * 2 * sizeof(u64);
        Visibility::Words now{}, mark{}, answer{};
        Visibility::Mark(mark, blocks, test_serial);
        auto* memory = Core::Memory::Instance();
        memory->CopySparseMemory(address, reinterpret_cast<u8*>(now.data()), bytes);
        if (std::memcmp(now.data(), mark.data(), bytes) != 0) {
            gone.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        Visibility::Answer(answer, blocks, seen);
        memory->TryWriteBacking(reinterpret_cast<void*>(address), answer.data(), bytes);
        (seen ? visible : hidden).fetch_add(1, std::memory_order_relaxed);
    }

    vk::Device device;
    vk::UniqueQueryPool pool;
    std::atomic<u64> freed{0};
    std::atomic<u32> frame_number{0};
    std::atomic<u64> visible{0}, hidden{0}, gone{0}, late{0};
    u64 measured_draws = 0, no_slot = 0, unpaired = 0;
};

bool VisibilityTests::Wanted() {
    static const bool wanted = [] {
        const char* env = std::getenv("DCP_CULL_HIDDEN");
        return !(env && env[0] == '0');
    }();
    return wanted;
}

VisibilityTests::VisibilityTests(const Instance& instance, Scheduler& scheduler_)
    : scheduler{scheduler_} {
    if (instance.IsHostQueryResetSupported()) {
        shared = std::make_shared<Shared>(instance.GetDevice());
    }
    std::printf("GPU: occlusion culling %s (DCP_CULL_HIDDEN)\n",
                shared ? "enabled (Vulkan VK_QUERY_TYPE_OCCLUSION)" : "disabled (no hostQueryReset)");
}

VisibilityTests::~VisibilityTests() = default;

void VisibilityTests::OnFrameEnd() {
    if (shared) {
        shared->frame_number.fetch_add(1, std::memory_order_relaxed);
    }
}

void VisibilityTests::Event(VAddr address, u32 blocks) {
    blocks = std::clamp(blocks, 1u, Visibility::MaxBlocks);
    if ((address % 16) == 0) {
        Begin(address, blocks);
    } else {
        End(address - 8, blocks);
    }
    if (DcpStats::enabled && shared) {
        Report();
    }
}

void VisibilityTests::Begin(VAddr address, u32 blocks) {
    open = address;
    ++serial;
    certain = !shared;
    Visibility::Words mark{};
    Visibility::Mark(mark, blocks, serial);
    certain |= !Store(address, mark, blocks);
}

std::optional<VisibilityTests::Query> VisibilityTests::Measure() {
    if (!shared || certain) {
        certain = true;
        return std::nullopt;
    }
    if (next_slot - shared->freed.load(std::memory_order_acquire) >= NumSlots) {
        ++shared->no_slot;
        certain = true;
        return std::nullopt;
    }
    ++shared->measured_draws;
    return Query{*shared->pool, static_cast<u32>(next_slot++ % NumSlots)};
}

void VisibilityTests::End(VAddr address, u32 blocks) {
    const u64 first = std::exchange(first_slot, next_slot);
    const u64 count = next_slot - first;
    const bool paired = std::exchange(open, 0) == address;
    const bool measured = paired && !certain && count != 0;
    if (!measured) {
        Visibility::Words answer{};
        Visibility::Answer(answer, blocks, true);
        Store(address, answer, blocks);
        if (shared) {
            shared->visible.fetch_add(1, std::memory_order_relaxed);
            shared->unpaired += !paired;
        }
    }
    if (count == 0 || !shared) {
        return;
    }
    const u32 frame = shared->frame_number.load(std::memory_order_relaxed);
    scheduler.DeferPriorityOperation(
        [shared = shared, address, blocks, test_serial = serial, first, count, measured, frame] {
            bool seen = false;
            for (u64 i = first; i < first + count; ++i) {
                const u32 slot = static_cast<u32>(i % NumSlots);
                std::array<u64, 2> result{};
                const auto status = shared->device.getQueryPoolResults(
                    *shared->pool, slot, 1, sizeof(result), result.data(), sizeof(result),
                    vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
                seen |= status != vk::Result::eSuccess || result[1] == 0 || result[0] != 0;
                shared->device.resetQueryPool(*shared->pool, slot, 1);
            }
            shared->freed.store(first + count, std::memory_order_release);
            if (!measured) {
                return;
            }
            if (shared->frame_number.load(std::memory_order_relaxed) - frame > MaxFrames) {
                shared->late.fetch_add(1, std::memory_order_relaxed);
                seen = true;
            }
            shared->Write(address, blocks, test_serial, seen);
        });
}

void VisibilityTests::Report() {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last).count();
    if (seconds < 5.0) {
        return;
    }
    last = now;
    auto& s = *shared;
    std::printf("Occlusion tests: %.0f/s visible, %.0f/s hidden, %llu draws measured "
                "(late %llu, gone %llu, no_slot %llu, unpaired %llu)\n",
                s.visible.exchange(0) / seconds, s.hidden.exchange(0) / seconds,
                static_cast<unsigned long long>(s.measured_draws),
                static_cast<unsigned long long>(s.late.exchange(0)),
                static_cast<unsigned long long>(s.gone.exchange(0)),
                static_cast<unsigned long long>(s.no_slot),
                static_cast<unsigned long long>(s.unpaired));
    s.measured_draws = 0;
    s.no_slot = 0;
    s.unpaired = 0;
}

} // namespace Vulkan
