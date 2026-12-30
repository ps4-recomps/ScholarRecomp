// SPDX-License-Identifier: GPL-2.0-or-later
// dcp: temporal upscaling and anti-aliasing with AMD FSR 3.1 (FireBurn/FSR-Vulkan, MIT, gpu/third_party/fsr-vulkan)
// for Diablo III, after Supermedo's Bloodborne port (vk_temporal_upscaler, vk_camera_motion). DCP_TEMPORAL=fsr3: FSR
// upscales what the game rendered to the full frame in place of the game's display copy; DCP_TEMPORAL=fsr3-inplace:
// FSR anti-aliases the rendered rectangle and the game's copy scales it as before; DCP_TEMPORAL=dlss: NVIDIA DLSS
// in FSR's place (vk_dlss.h), FSR when DLSS is unavailable.
//
// Diablo III's frame (docs/01-research.md "Temporal anti-aliasing"): shadow maps, a depth prepass and the 2x MSAA
// scene, post-processing into a 1-sample colour target, then a full-screen copy of that target into the display
// buffer, then the interface drawn straight into the display buffer. The scene's vertex constants (2384 bytes) hold
// the object's world matrix at floats 8-23, its model-view at 40-55 and model-view-projection at 56-71, rows;
// full-screen passes carry the same layout with an identity projection. So:
//   - world draws are those whose vertex constants hold a camera (the projection's last row is minus the view's
//     third row): the frame's camera, and the largest one's depth target the scene depth. Every draw into a depth
//     target of the scene's size but full-screen passes is drawn through a viewport shifted by a sub-pixel jitter
//     (Halton 2,3);
//   - at the display copy (the first draw into a display buffer after world draws) FSR runs on the last 1-sample
//     colour target of the scene's size, with camera motion vectors made from the scene depth and the current and
//     previous view-projection. The interface is drawn later and stays out of the history. The game's dynamic
//     resolution renders the scene into the top-left part of its targets (the scene viewport), and its copy
//     (CopyShaderHash) scales that rectangle to the display buffer with a light sharpen and a red/blue swap.
//     Upscaling, FSR's full-size output (swapped, sRGB-decoded for the blit) goes into the display buffer and the
//     copy draw is skipped; in place, FSR's output goes back into the rectangle before the copy reads it.
// DCP_TEMPORAL_DEBUG=1 shows the motion vectors over the frame instead, =2 |frame - reprojected previous frame| x 4
// (static geometry should be dark while the camera moves; no jitter in either). DCP_TEMPORAL_LOG=1 logs each
// frame's camera and the world viewports. DCP_TEMPORAL_DUMP=<folder> saves the first world frame
// DCP_TEMPORAL_DUMP_AT seconds after start (default 120) at full size as a PPM (DCP_TEMPORAL_DUMP_INPUT=1: FSR's
// input too); DCP_TEMPORAL=none only dumps (no FSR, no jitter), for the same frame without temporal AA.
// DCP_TEMPORAL_RESET=1 resets FSR's history every frame (a check of its inputs). DCP_TEMPORAL_TIMING=1 logs the GPU
// time of the motion pass, FSR and the merge every 300 frames.

#pragma once

#include <array>
#include <chrono>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/texture_cache/image.h"

struct FfxVkPortableUpscaleContext;

namespace AmdGpu {
struct ViewportBounds;
struct ViewportControl;
} // namespace AmdGpu

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;

class TemporalAa {
public:
    TemporalAa(const Instance& instance, Scheduler& scheduler, VideoCore::TextureCache& texture_cache,
               Runtime& runtime);
    ~TemporalAa();

    [[nodiscard]] bool Enabled() const noexcept {
        return enabled;
    }

    /// Size in bytes of the vertex constants worth checking (Diablo III's scene constants).
    static constexpr u64 SceneConstantsSize = 2384;

    /// Before a draw binds its resources.
    void BeginDraw() noexcept {
        draw_camera = false;
    }
    /// A vertex-stage constant buffer of SceneConstantsSize bytes: a camera makes this a world draw.
    void OnConstants(const float* data);
    /// After a draw bound its resources: whether it is a world draw (jittered).
    [[nodiscard]] bool DrawCamera() const noexcept {
        return draw_camera;
    }
    /// A world draw's depth target and viewport (the first of a frame gives the scene depth).
    void OnWorldDraw(VideoCore::ImageId depth, const AmdGpu::ViewportBounds& viewport,
                     const AmdGpu::ViewportControl& control);
    /// A draw's first colour target (not a display buffer).
    void OnColorTarget(VideoCore::ImageId color);
    /// The first draw into a display buffer: runs FSR on the frame when world draws came before it. `copy_draw`: the
    /// draw is the game's display copy (CopyShaderHash), which FSR then replaces when upscaling (PresentPending).
    void OnDisplayDraw(bool copy_draw);
    /// FSR's full-size picture waits for the display buffer: Present writes it there, and the game's copy is skipped.
    [[nodiscard]] bool PresentPending() const noexcept {
        return present_pending;
    }
    void Present(VideoCore::ImageId display);
    /// A display-buffer draw's target, before the draw: the dump of what the copy (or FSR) put on screen is taken at
    /// the first draw after the copy (the interface's), so before any of the interface.
    void OnDisplayTarget(VideoCore::ImageId display, bool copy_draw);
    /// The display copy's pixel shader (CUSA00434 1.47): a bilinear sample of the rendered rectangle, a 5-tap sharpen
    /// (1.3 centre, -0.075 each neighbour) and a red/blue swap.
    static constexpr u64 CopyShaderHash = 0xb31e8374;

    /// A depth target of the scene's size (the last frame's scene depth): draws into it are jittered. The jitter
    /// cannot follow the camera check: the depth prepass carries other constants, and the scene's equal-depth test
    /// then fails wherever the prepass and the scene were shifted differently.
    [[nodiscard]] bool SceneDepth(const VideoCore::Image& depth) const noexcept {
        return scene_size[0] && depth.info.size.width == scene_size[0] && depth.info.size.height == scene_size[1];
    }
    /// The viewport shift of world draws, pixels (x right, y down).
    [[nodiscard]] std::array<float, 2> Jitter() const noexcept {
        return jitter;
    }

private:
    struct Camera {
        std::array<double, 16> view_projection{}; ///< rows
        std::array<double, 16> view{};            ///< rows
        bool valid = false;
    };
    struct TrackedImage {
        VideoCore::ImageId id{};
        u64 uid = 0;
    };

    struct Candidate {
        Camera camera;
        u32 votes;
    };
    static constexpr u32 MaxCandidateDraws = 32;

    VideoCore::Image* Get(const TrackedImage& tracked);
    /// The camera most of the frame's first world draws agree on becomes `current`; false without one.
    bool TakeCamera();
    bool EnsureResources(u32 width, u32 height);
    void CreatePipelines();
    vk::ImageView ViewOf(const VideoCore::Image& image, vk::Format format, vk::ImageAspectFlags aspect);
    void Run(VideoCore::Image& frame, VideoCore::Image& depth, bool upscaling);
    void NextJitter();
    void Dump(VideoCore::Image& frame, const char* suffix);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    bool enabled = false;
    bool fsr = false;     ///< DCP_TEMPORAL=fsr3 or fsr3-inplace (enabled without it: DCP_TEMPORAL=none, dumps only)
    bool upscale = false; ///< DCP_TEMPORAL=fsr3 or dlss: the upscaler replaces the game's display copy
    bool use_dlss = false; ///< DCP_TEMPORAL=dlss and DLSS still available
    Dlss::FeatureDesc dlss_desc{}; ///< the DLSS feature made
    bool present_pending = false;
    bool dump_display = false;
    bool display_srgb = true; ///< the display buffers' format (Diablo III: R8G8B8A8Srgb)
    u32 present_width = 0, present_height = 0;
    u32 jitter_phases = 8;
    std::string dump_dir;
    u64 dump_at_ms = 0;
    bool dumped = false;
    std::chrono::steady_clock::time_point started{};
    u64 world_frames = 0;
    u32 debug_mode = 0;
    bool failed = false;

    // Per draw and per frame (the rasterizer's recording thread).
    bool draw_camera = false;
    bool frame_camera = false; ///< a world draw came since the last display copy
    Camera current, previous;
    std::vector<Candidate> candidates;
    u32 candidates_checked = 0;
    TrackedImage scene_depth, frame_target;
    std::array<float, 4> viewport{}; ///< x scale, y scale, x offset, y offset
    std::array<float, 2> depth_map{1.0f, 0.0f};
    std::array<float, 2> jitter{}, frame_jitter{};
    std::array<u32, 2> scene_size{}; ///< the scene depth's (jittered draws)
    u32 jitter_index = 0;
    bool reset = true;
    u64 frame_id = 0;
    std::chrono::steady_clock::time_point last_frame{};

    // Resources.
    FfxVkPortableUpscaleContext* context = nullptr;
    u32 width = 0, height = 0;               ///< the frame's (the context's maximum)
    u32 render_width = 0, render_height = 0; ///< the rectangle the game rendered (dynamic resolution)
    bool last_upscaling = false;
    VideoCore::UniqueImage motion_image, depth_image, output_image, previous_image;
    vk::UniqueImageView motion_view, depth_view, output_view, previous_view;
    vk::UniqueDescriptorSetLayout layouts[5];
    vk::UniquePipelineLayout pipeline_layouts[5];
    vk::UniquePipeline pipelines[5]; ///< motion, motion from MSAA depth, debug, debug from MSAA depth, merge
    struct CachedView {
        vk::Image image;
        vk::Format format;
        vk::UniqueImageView view;
        u64 tick;
    };
    std::vector<CachedView> views;
    bool previous_valid = false;
    // DCP_TEMPORAL_TIMING=1: GPU time of the motion pass, FSR and the merge, from timestamps (a ring of frames, read
    // once the GPU passed them).
    static constexpr u32 TimingSlots = 16;
    vk::UniqueQueryPool timing_pool;
    std::array<u64, TimingSlots> timing_ticks{};
    std::array<bool, TimingSlots> timing_used{};
    double timing_ms[3]{};
    u32 timing_frames = 0;
    /// The ring slot this frame's timestamps go to (reading the slot's last results first), or -1.
    s32 TimingSlot();
};

} // namespace Vulkan
