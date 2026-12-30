// SPDX-License-Identifier: GPL-2.0-or-later
// Dark Souls II: SotFS temporal upscaling (Snapdragon GSR 2 fragment MRT UBWC + AMD FSR 3.1)
// sharing DS2's camera motion vectors, Halton sub-pixel jitter, depth-reprojection rejection,
// neighborhood-clamped color-reprojection reactive mask, and pre-UI FXAA hook.
//
// Controls:
//   DCP_UPSCALER=gsr2|fsr3  select temporal upscaler when SceneTargets is reduced
//   DCP_GSR2=1 / DCP_FSR3=1 shortcut overrides for GSR 2 / AMD FSR 3.1
//   DCP_REACTIVE=<f>        color-box reactive mask scale (default 1.0; 0 = off)
//   DCP_GSR2_DEBUG=1..4     show motion vectors (1), reprojected prev (2), error x4 (3), rejection/reactive (4)
//   DCP_GSR2_PROFILE=1      log GPU pass timings every 5 s (also DCP_FSR3_PROFILE=1)
//   DCP_GSR2_JITTER=0       disable Halton sub-pixel viewport jitter (A/B test)
//   DCP_GSR2_JITTER_SIGN=-1 invert jitter sign passed to upscaler (A/B test)
//   DCP_GSR2_REJECT=<f>     depth-rejection relative threshold (default 0.04; 0 = off)
//   DCP_GSR2_HISTORY=bilinear use bilinear history instead of 5-tap Catmull-Rom (GSR 2)

#pragma once

#include <array>
#include <chrono>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

struct FfxVkPortableUpscaleContext;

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

    enum class Mode { Off, Gsr2, Fsr3 };

    [[nodiscard]] Mode ActiveMode() const noexcept;
    [[nodiscard]] bool Enabled() const noexcept { return ActiveMode() != Mode::Off; }
    [[nodiscard]] bool JitterOn() const noexcept { return Enabled() && jitter_on; }
    [[nodiscard]] std::array<float, 2> Jitter() const noexcept { return jitter; }

    /// DS2 G-buffer vertex shader camera constant buffer size (bytes).
    static constexpr u64 CameraCbSize = 320;
    /// DS2 post-process FXAA pass 1 (pre-UI boundary) and pass 2 pixel shader hashes.
    static constexpr u64 FxaaPass1PsHash = 0xa3de0b68ULL;
    static constexpr u64 FxaaPass2PsHash = 0xdd66c6adULL;

    /// Inspect a 320-byte vertex constant buffer for DS2's camera (Projection + View + Position).
    void OnVertexConstants(const float* data, bool from_ring = true, bool is_scene_depth = true,
                           u32 mrt_count = 0, u32 num_indices = 0);

    /// Patch DS2's 1024-byte deferred lighting fragment CBs (invProj at +0/+304, invVP at +0)
    /// with inv(J) so deferred shadows, lighting, fog, and water reconstruct exact jittered positions.
    /// Returns true if `data` was modified in place.
    bool PatchFragmentConstants(float* data, u64 size_bytes, u32 render_w, u32 render_h);

    /// Diagnostic scanner (DCP_GSR2_SCAN_CB=1): inspect fragment CBs for invProj/invVP/Proj/camPos.
    void ScanFragmentConstants(u64 ps_hash, u32 buf_idx, const float* data, u64 size_bytes);

    /// Record the scene depth buffer and native viewport from a G-buffer draw.
    void NoteSceneDepth(VideoCore::ImageId depth_id, u64 depth_uid,
                        const AmdGpu::ViewportBounds& vp, const AmdGpu::ViewportControl& ctrl);

    [[nodiscard]] bool IsSceneDepth(VideoCore::ImageId id, u64 uid) const noexcept {
        return scene_depth.id && id == scene_depth.id && uid == scene_depth.uid;
    }
    [[nodiscard]] VideoCore::ImageId SceneDepthId() const noexcept { return scene_depth.id; }
    [[nodiscard]] u64 SceneDepthUid() const noexcept { return scene_depth.uid; }

    void NoteJitteredDraw(bool jittered) noexcept {
        if (jittered) ++diag_jit_draws;
        else ++diag_unjit_sd_draws;
    }

    /// Record motion + reactive mask + temporal upscale (GSR 2 or AMD FSR 3.1) into native_ldr_image.
    /// `color_view` and `depth_view` must be in eGeneral layout (from SceneTargets::Read).
    /// `native_ldr_image` must already be transitioned to eColorAttachmentOptimal.
    bool RecordUpscale(vk::Image color_image, vk::ImageView color_view, vk::ImageUsageFlags color_usage,
                       vk::ImageView depth_view, vk::Image native_ldr_image, vk::Format native_ldr_format,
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
    bool EnsureFsr3(u32 ow, u32 oh);
    void EnsureImages(u32 rw, u32 rh, u32 ow, u32 oh, bool need_fsr3);
    vk::ImageView AttachmentViewFor(vk::Image image, vk::Format format);
    void CollectProfile(u32 slice);

    const Instance& instance;
    Scheduler& scheduler;
    vk::Device device;

    bool failed = false;
    bool fsr3_failed = false;
    bool pipelines_ok = false;
    u32 debug_mode = 0;
    bool profile = false;
    bool diag = false;
    bool scan_cb = false;
    bool scan_cb_done = false;
    u32 diag_frames = 0;
    u32 diag_cams_this_frame = 0;
    u32 diag_resets = 0;
    u32 diag_jit_draws = 0;
    u32 diag_unjit_sd_draws = 0;
    const char* diag_last_reset_why = "none";
    bool jitter_allowed = true;
    bool still_settle = true;
    int patch_deferred_mode = 1; // 0=off, 1=(-dx,-dy), -1=(+dx,+dy), 2=(-dx,+dy), -2=(+dx,-dy)
    float jitter_sign_x = 1.0f;
    float jitter_sign_y = 1.0f;
    float reject_tol = 0.04f;
    float reactive_scale = 1.0f;
    float reset_dist = 2.0f;
    bool history_catmull_rom = true;

    Camera curr_cam{}, prev_cam{};
    TrackedDepth scene_depth{};
    bool jitter_on = false;
    std::array<float, 2> jitter{}, prev_jitter{};
    u32 jitter_index = 0, jitter_phases = 0;
    u32 still_frames = 0;
    bool last_camera_still = false;
    u64 frame_seq = 0;
    u64 last_upscaled_seq = 0;
    Mode last_mode = Mode::Off;
    bool prev_depth_valid = false;
    bool prev_color_valid = false;

    // Pipelines & samplers
    vk::UniqueSampler nearest, linear;
    vk::UniqueDescriptorSetLayout motion_set_layout, convert_set_layout, upscale_set_layout, debug_set_layout;
    vk::UniquePipelineLayout motion_layout, convert_layout, upscale_layout, debug_layout;
    vk::UniquePipeline motion_pipeline, convert_pipeline, upscale_pipeline, debug_pipeline;

    // Render-size intermediates (motion, reactive, prev/curr depth & color, GSR2 mdc/ycocg)
    VideoCore::UniqueImage motion_image, reactive_image, depth_hist[2], color_hist[2], mdc_image, ycocg_image;
    vk::UniqueImageView motion_view, reactive_view, depth_hist_view[2], color_hist_view[2], mdc_view, ycocg_view;
    // Display-size GSR2 history[2] and FSR 3.1 output
    VideoCore::UniqueImage history_image[2], fsr3_output_image;
    vk::UniqueImageView history_view[2], fsr3_output_view;
    std::array<vk::ImageLayout, 2> history_layout{vk::ImageLayout::eUndefined, vk::ImageLayout::eUndefined};
    u32 rw_alloc = 0, rh_alloc = 0, ow_alloc = 0, oh_alloc = 0;
    u32 hist_idx = 0;
    u32 depth_idx = 0;
    bool fresh = true;

    // AMD FSR 3.1 portable Vulkan context (lazily created when Mode::Fsr3 is active)
    FfxVkPortableUpscaleContext* fsr3_ctx = nullptr;
    u32 fsr3_max_w = 0, fsr3_max_h = 0;
    u64 fsr3_frame_id = 0;
    std::chrono::steady_clock::time_point last_fsr3_time = std::chrono::steady_clock::now();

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
