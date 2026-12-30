// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>

namespace Vulkan::SceneResolution {
struct Size {
    uint32_t width = 1920, height = 1080;
    bool operator==(const Size&) const = default;
};
inline Size ForPreset(int preset, Size output = {}) {
    // 16:9 presets with dimensions divisible by 4 so half-res (960x540) and quarter-res (480x270)
    // post-processing targets scale cleanly.
    if (output.width == 1920 && output.height == 1080) {
        constexpr std::array<Size, 5> presets{{
            {1920, 1080}, // 0: 1080p (Native)
            {1600, 900},  // 1: 900p (83%)
            {1280, 720},  // 2: 720p (67%)
            {1068, 600},  // 3: 600p (56%)
            {960, 540},   // 4: 540p (50%)
        }};
        return presets[std::clamp(preset, 0, 4)];
    }
    constexpr std::array<double, 5> scales{1.0, 1.2, 1.5, 1.8, 2.0};
    const double scale = scales[std::clamp(preset, 0, 4)];
    return {uint32_t(std::max(1l, std::lround(output.width / scale / 4)) * 4),
            uint32_t(std::max(1l, std::lround(output.height / scale / 4)) * 4)};
}
constexpr uint32_t Pack(Size size) { return size.width | (size.height << 16); }
constexpr Size Unpack(uint32_t packed) {
    return packed ? Size{packed & 65535u, packed >> 16} : Size{};
}
// A proxy and the guest-size image hold the same logical surface. Native shader reads
// need a resolve after proxy writes; native writes invalidate the cached proxy.
struct Coherence {
    bool valid = false, dirty = false;
    void ProxyWrite() { valid = dirty = true; }
    void CopiedToProxy() { valid = true; dirty = false; }
    void Resolved() { dirty = false; }
    void NativeWrite() { valid = dirty = false; }
};
} // namespace Vulkan::SceneResolution
