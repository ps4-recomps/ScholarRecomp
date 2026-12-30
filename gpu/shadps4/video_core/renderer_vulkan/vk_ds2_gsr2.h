// SPDX-License-Identifier: GPL-2.0-or-later
// Dark Souls II: SotFS Snapdragon GSR 2 temporal upscaling spike (2-pass Qualcomm SGSR 2 with
// fragment MRT output for Adreno UBWC + camera motion vectors + depth-reprojection history rejection).
//
// Controls:
//   DCP_GSR2=1              enable SGSR 2 when SceneTargets is reduced (540p/600p/720p/900p -> 1080p)
//   DCP_GSR2_DEBUG=1..4     show motion vectors (1), reprojected prev (2), error x4 (3), rejection (4)
//   DCP_GSR2_PROFILE=1      log GPU pass timings (motion, convert, upscale, total ms) every 5 s
//   DCP_GSR2_JITTER=0       disable Halton sub-pixel viewport jitter (A/B test)
//   DCP_GSR2_JITTER_SIGN=-1 invert jitter sign passed to GSR 2 (A/B test)
//   DCP_GSR2_REJECT=<f>     depth-rejection relative threshold (default 0.04; 0 = off)
//   DCP_GSR2_HISTORY=bilinear use bilinear history instead of 5-tap Catmull-Rom

#pragma once

#include <array>
#include <chrono>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace AmdGpu {
struct ViewportBounds;
struct ViewportControl;
} // namespace AmdGpu

namespace Vulkan {

class Instance;
class Scheduler;

class Ds2Gsr2 {
public:
    Ds2Gsr2(const Instance& instance, Scheduler& scheduler);
    ~Ds2Gsr2();

    [[nodiscard]] bool Enabled() const noexcept;
    [[nodiscard]] bool JitterOn() const noexcept { return Enabled() && jitter_on; }
    [[nodiscard]] std::array<float, 2> Jitter() const noexcept { return jitter; }

    /// DS2 G-buffer vertex shader camera constant buffer size (bytes).
    static constexpr u64 CameraCbSize = 320;
    /// DS2 post-process FXAA pass 1 (pre-UI boundary) and pass 2 pixel shader hashes.
    static constexpr u64 FxaaPass1PsHash = 0xa3de0b68ULL;
    static constexpr u64 FxaaPass2PsHash = 0xdd66c6adULL;

    /// Inspect a 320-byte vertex constant buffer for DS2's camera (Projection + View + Position).
    void OnVertexConstants(const float* data);

    /// Record the scene depth buffer and native viewport from a G-buffer draw.
    void NoteSceneDepth(VideoCore::ImageId depth_id, u64 depth_uid,
                        const AmdGpu::ViewportBounds& vp, const AmdGpu::ViewportControl& ctrl);

    [[nodiscard]] bool IsSceneDepth(VideoCore::ImageId id, u64 uid) const noexcept {
        return scene_depth.id && id == scene_depth.id && uid == scene_depth.uid;
    }
    [[nodiscard]] VideoCore::ImageId SceneDepthId() const noexcept { return scene_depth.id; }
    [[nodiscard]] u64 SceneDepthUid() const noexcept { return scene_depth.uid; }

    /// Record motion + convert + SGSR 2 fragment upscale (writing native_ldr_image + history).
    /// `color_view` and `depth_view` must be in eGeneral layout (from SceneTargets::Read).
    /// `native_ldr_image` must already be transitioned to eColorAttachmentOptimal.
    bool RecordUpscale(vk::Image color_image, vk::ImageView color_view, vk::ImageView depth_view,
                       vk::Image native_ldr_image, vk::Format native_ldr_format,
                       u32 rw, u32 rh, u32 ow, u32 oh);

    /// Advance frame history (previous = current) and compute next frame's Halton jitter.
    void EndFrame(bool upscaled, u32 render_width);

private:
    struct Camera {
        std::array<double, 16> proj{};  ///< row-major Projection
        std::array<double, 9>  vrot{};  ///< row-major 3x3 View rotation
        std::array<double, 3>  pos{};   ///< camera world position
        std::array<float, 4>   vp{};    ///< native viewport: xscale, xoffset, yscale, yoffset
        std::array<float, 2>   zmap{1.0f, 0.0f}; ///< zscale, zoffset
        std::array<float, 2>   proj_z{};         ///< P[2][2], P[2][3]
        float                  vfov = 0.7854f;
        bool                   valid = false;
    };

    struct TrackedDepth {
        VideoCore::ImageId id{};
        u64 uid = 0;
    };

    bool EnsurePipelines();
    void EnsureImages(u32 rw, u32 rh, u32 ow, u32 oh);
    vk::ImageView AttachmentViewFor(vk::Image image, vk::Format format);
    void CollectProfile(u32 slice);

    const Instance& instance;
    Scheduler& scheduler;
    vk::Device device;

    int env_override = -1; ///< -1: follow DcpSettings::upscaler live; 0: forced off; 1: forced on
    bool failed = false;
    bool pipelines_ok = false;
    u32 debug_mode = 0;
    bool profile = false;
    bool jitter_allowed = true;
    float jitter_sign = 1.0f;
    float reject_tol = 0.04f;
    float reset_dist = 2.0f;
    bool history_catmull_rom = true;

    Camera curr_cam{}, prev_cam{};
    TrackedDepth scene_depth{};
    bool jitter_on = false;
    std::array<float, 2> jitter{}, prev_jitter{};
    u32 jitter_index = 0, jitter_phases = 0;
    u64 frame_seq = 0;
    u64 last_upscaled_seq = 0;
    bool prev_depth_valid = false;
    bool prev_debug_valid = false;

    // Pipelines & samplers
    vk::UniqueSampler nearest, linear;
    vk::UniqueDescriptorSetLayout motion_set_layout, convert_set_layout, upscale_set_layout, debug_set_layout;
    vk::UniquePipelineLayout motion_layout, convert_layout, upscale_layout, debug_layout;
    vk::UniquePipeline motion_pipeline, convert_pipeline, upscale_pipeline, debug_pipeline;

    // Render-size intermediates (motion, prev/curr depth, mdc, ycocg, debug prev) & display-size history[2]
    VideoCore::UniqueImage motion_image, depth_hist[2], mdc_image, ycocg_image, debug_prev_image;
    vk::UniqueImageView motion_view, depth_hist_view[2], mdc_view, ycocg_view, debug_prev_view;
    VideoCore::UniqueImage history_image[2];
    vk::UniqueImageView history_view[2];
    std::array<vk::ImageLayout, 2> history_layout{vk::ImageLayout::eUndefined, vk::ImageLayout::eUndefined};
    u32 rw_alloc = 0, rh_alloc = 0, ow_alloc = 0, oh_alloc = 0;
    u32 hist_idx = 0;
    u32 depth_idx = 0;
    bool fresh = true;

    struct CachedAttachView {
        vk::Image image{};
        vk::Format format{};
        vk::UniqueImageView view;
    };
    std::vector<CachedAttachView> attach_views;

    // GPU timestamp profiler (DCP_GSR2_PROFILE=1)
    static constexpr u32 kSlices = 4;
    static constexpr u32 kQueries = 4; // start, after motion, after convert, after upscale
    vk::UniqueQueryPool query_pool;
    double period_ns = 1.0;
    u64 prof_frames = 0;
    std::array<bool, kSlices> prof_recorded{};
    double sum_motion = 0.0, sum_convert = 0.0, sum_upscale = 0.0;
    u32 prof_samples = 0;
    std::chrono::steady_clock::time_point prof_window = std::chrono::steady_clock::now();
};

} // namespace Vulkan
