// SPDX-FileCopyrightText: Copyright 2026 IFreemz, bbport contributors, d3 contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// dcp: NVIDIA DLSS Super Resolution through the optional d3_dlss.dll bridge (gpu/dlss_bridge, MIT), loaded at run
// time from next to d3-loader.exe together with NVIDIA's nvngx_dlss.dll (tools/build-dlss.ps1). The port itself
// contains no NVIDIA code; without the DLLs, on other GPUs or with DCP_DLSS=0 nothing changes. Adapted from
// Supermedo's bloodborne_pc (vk_dlss), itself from IFreemz/shadPS4-Bloodborne-DLSS-FSR; Super Resolution only.

#pragma once

#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Dlss {
public:
    /// The process-wide instance, or null when the DLLs are absent or DCP_DLSS=0.
    static Dlss* Get();
    ~Dlss();

    /// Instance and device creation: adds what NGX needs (or disables DLSS when it is missing).
    void AppendInstanceExtensions(std::vector<const char*>& enabled);
    void AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical,
                                std::vector<const char*>& enabled);
    /// After the device exists.
    void Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device);
    /// The device could not be made with DLSS's extensions: DLSS stays off this run.
    void Disable(const std::string& reason);
    void Shutdown();

    [[nodiscard]] bool Available() const;
    /// Why DLSS cannot run on this system (empty when it can, or before device creation).
    [[nodiscard]] std::string Problem() const;

    struct Resource {
        vk::Image image;
        vk::ImageView view;
        vk::Format format;
        vk::ImageAspectFlags aspect;
        u32 width, height; ///< the image's
    };
    struct FeatureDesc {
        u32 input_width, input_height, output_width, output_height;
        int quality;
        bool operator==(const FeatureDesc&) const = default;
    };
    struct Frame {
        Resource color, depth, motion, output; ///< General layout
        u32 render_width, render_height;       ///< this frame's rectangle
        float jitter_x, jitter_y;
        bool reset;
        float frame_ms;
        float sharpness;
    };

    /// DLSS quality mode for an output/render size ratio (0 DLAA .. 4 Ultra Performance).
    static int QualityForScale(float scale);
    /// Records the feature creation. The GPU must be done with the previous one.
    bool CreateFeature(vk::CommandBuffer command, const FeatureDesc& desc);
    bool Evaluate(vk::CommandBuffer command, const Frame& frame);
    void ReleaseFeature();

private:
    Dlss();
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
