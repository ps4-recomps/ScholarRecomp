// SPDX-License-Identifier: GPL-2.0-or-later
// dcp: real Vulkan VK_QUERY_TYPE_OCCLUSION answers for PS4 EventWrite ZPASS_DONE tests
// (DCP_CULL_HIDDEN=1, default on when Vulkan 1.2 hostQueryReset is supported).
//
// Each draw inside an open ZPASS_DONE begin..end pair gets a Vulkan occlusion query inside its
// active render pass. Once the command buffer retires (DeferPriorityOperation), the CPU writes
// Ready | SeenPerBlock (visible) or Ready | 0 (occluded) into guest backing memory only if the
// sentinel mark is still intact. Any doubt (unpaired, unmeasured indirect draw, pool exhaustion,
// or stale frame > MaxFrames) conservatively answers visible so objects never vanish.
#pragma once

#include <memory>
#include <optional>

#include "common/types.h"
#include "video_core/renderer_vulkan/visibility_rules.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

class VisibilityTests {
public:
    static bool Wanted();

    VisibilityTests(const Instance& instance, Scheduler& scheduler);
    ~VisibilityTests();

    /// Called in stream order on the draw-recording thread for EventWrite ZPASS_DONE.
    void Event(VAddr address, u32 blocks);

    /// Called once per submitted frame to age out stale occlusion answers.
    void OnFrameEnd();

    [[nodiscard]] bool Testing() const noexcept {
        return open != 0;
    }

    struct Query {
        vk::QueryPool pool;
        u32 slot;
    };

    /// Allocates an occlusion query slot for a draw inside the open test.
    std::optional<Query> Measure();

    /// Marks the open test as conservatively visible (e.g. indirect or special draw).
    void Unmeasured() noexcept {
        certain = true;
    }

private:
    struct Shared;

    void Begin(VAddr address, u32 blocks);
    void End(VAddr address, u32 blocks);
    void Report();

    Scheduler& scheduler;
    std::shared_ptr<Shared> shared;
    VAddr open = 0;
    u64 serial = 0;
    u64 first_slot = 0;
    u64 next_slot = 0;
    bool certain = false;
};

} // namespace Vulkan
