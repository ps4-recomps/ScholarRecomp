// SPDX-License-Identifier: GPL-2.0-or-later
// dcp: FSR 3.1 temporal anti-aliasing for Diablo III (vk_temporal.h). The FSR context set-up and dispatch follow
// Supermedo's bloodborne_pc (vk_temporal_upscaler.cpp, GPL-2.0-or-later); the camera motion pass follows its
// camera_motion.comp, with full view-projection matrices instead of Bloodborne's split view and projection.

#include "video_core/renderer_vulkan/vk_temporal.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <ffx_vk_portable.h>
#include <vk_mem_alloc.h>

#include "video_core/amdgpu/regs_primitive.h"
#include "video_core/host_shaders/temporal_merge_comp.h"
#include "video_core/host_shaders/temporal_motion_comp.h"
#include "video_core/host_shaders/temporal_motion_debug_comp.h"
#include "video_core/host_shaders/temporal_motion_debug_ms_comp.h"
#include "video_core/host_shaders/temporal_motion_ms_comp.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

using Matrix = std::array<double, 16>; // rows

Matrix Multiply(const Matrix& a, const Matrix& b) {
    Matrix out{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double sum = 0.0;
            for (int k = 0; k < 4; ++k) {
                sum += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = sum;
        }
    }
    return out;
}

// Gauss-Jordan with partial pivoting; false for a singular matrix.
bool Invert(const Matrix& m, Matrix& out) {
    double a[4][8];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            a[r][c] = m[r * 4 + c];
            a[r][c + 4] = r == c ? 1.0 : 0.0;
        }
    }
    for (int col = 0; col < 4; ++col) {
        int pivot = col;
        for (int r = col + 1; r < 4; ++r) {
            if (std::fabs(a[r][col]) > std::fabs(a[pivot][col])) {
                pivot = r;
            }
        }
        if (std::fabs(a[pivot][col]) < 1e-12) {
            return false;
        }
        if (pivot != col) {
            for (int c = 0; c < 8; ++c) {
                std::swap(a[pivot][c], a[col][c]);
            }
        }
        const double inv = 1.0 / a[col][col];
        for (int c = 0; c < 8; ++c) {
            a[col][c] *= inv;
        }
        for (int r = 0; r < 4; ++r) {
            if (r != col && a[r][col] != 0.0) {
                const double f = a[r][col];
                for (int c = 0; c < 8; ++c) {
                    a[r][c] -= f * a[col][c];
                }
            }
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] = a[r][c + 4];
        }
    }
    return true;
}

float Halton(u32 index, u32 base) {
    float f = 1.0f, result = 0.0f;
    for (u32 i = index; i > 0; i /= base) {
        f /= float(base);
        result += f * float(i % base);
    }
    return result;
}

struct MotionConstants {
    float reproject[16]; ///< column-major (GLSL mat4)
    float viewport[4];
    float depth_map[2];
    float jitter[2];
    float size[2];
    u32 mode;
};
static_assert(sizeof(MotionConstants) <= 128);

FfxVkPortableImage Describe(vk::Image image, vk::Format format, u32 width, u32 height, vk::ImageUsageFlags usage,
                            vk::ImageAspectFlags aspect, FfxVkPortableResourceState state) {
    FfxVkPortableImage out{};
    out.structSize = sizeof(out);
    out.image = image;
    out.format = static_cast<VkFormat>(format);
    out.extent = {width, height};
    out.mipCount = 1;
    out.arrayLayers = 1;
    out.usage = static_cast<VkImageUsageFlags>(usage);
    out.aspect = static_cast<VkImageAspectFlags>(aspect);
    out.state = state;
    return out;
}

void ImageBarrier(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout old_layout, vk::ImageLayout new_layout,
                  vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
                  vk::AccessFlags2 dst_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .image = image,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

} // namespace

TemporalAa::TemporalAa(const Instance& instance_, Scheduler& scheduler_, VideoCore::TextureCache& texture_cache_,
                       Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_}, runtime{runtime_} {
    const char* mode = std::getenv("DCP_TEMPORAL");
    // "none": no FSR and no jitter, only DCP_TEMPORAL_DUMP (the same frame without temporal AA, to compare).
    // "fsr3": FSR upscales the rendered rectangle to the full frame in place of the game's display copy;
    // "fsr3-inplace": FSR anti-aliases the rectangle and the game's copy scales it as before.
    // "dlss": NVIDIA DLSS in FSR's place (the d3_dlss.dll bridge, vk_dlss.h), FSR 3.1 when DLSS is unavailable.
    use_dlss = mode && std::strcmp(mode, "dlss") == 0;
    fsr = use_dlss || (mode && (std::strcmp(mode, "fsr3") == 0 || std::strcmp(mode, "fsr3-inplace") == 0));
    upscale = use_dlss || (mode && std::strcmp(mode, "fsr3") == 0);
    enabled = fsr || (mode && std::strcmp(mode, "none") == 0);
    if (const char* dir = std::getenv("DCP_TEMPORAL_DUMP")) {
        dump_dir = dir;
        const char* at = std::getenv("DCP_TEMPORAL_DUMP_AT");
        dump_at_ms = u64((at ? std::strtod(at, nullptr) : 120.0) * 1000.0);
        started = std::chrono::steady_clock::now();
    }
    if (const char* debug = std::getenv("DCP_TEMPORAL_DEBUG")) {
        debug_mode = u32(std::strtoul(debug, nullptr, 10));
    }
    if (enabled && !fsr) {
        std::printf("Temporal AA: off (DCP_TEMPORAL=none: dumps only)\n");
    } else if (enabled) {
        std::printf("Temporal AA: %s on world draws%s%s\n", use_dlss ? "DLSS" : "FSR 3.1",
                    upscale ? ", upscaling in place of the display copy" : "",
                    debug_mode == 1   ? ", debug view: motion vectors"
                    : debug_mode == 2 ? ", debug view: reprojection error"
                                      : "");
    }
}

TemporalAa::~TemporalAa() {
    if (context) {
        ffxVkPortableUpscaleContextDestroy(context);
    }
}

void TemporalAa::OnConstants(const float* d) {
    // The model-view's last row is (0, 0, 0, 1) and the model-view-projection's last row its negated third row
    // (w = -z in view space); full-screen passes have an identity projection, shadow passes an orthographic light.
    if (d[20] != 0.0f || d[21] != 0.0f || d[22] != 0.0f || d[23] != 1.0f) {
        return;
    }
    if (d[52] != 0.0f || d[53] != 0.0f || d[54] != 0.0f || d[55] != 1.0f) {
        return;
    }
    if (d[48] == 0.0f && d[49] == 0.0f && d[50] == 0.0f) {
        return;
    }
    for (int i = 0; i < 4; ++i) {
        if (std::fabs(d[68 + i] + d[48 + i]) > 1e-3f * std::max(1.0f, std::fabs(d[48 + i]))) {
            return;
        }
    }
    draw_camera = true;
    // Floats 40-55 and 56-71 are the object's model-view and model-view-projection, floats 8-23 its world matrix:
    // the camera's are those times the world matrix's inverse. A few objects' world matrices are not the transform
    // their model-view holds (about one frame in ten started with one: the camera 100 pixels off), so the camera
    // most of the frame's first draws agree on is taken (TakeCamera).
    if (candidates_checked >= MaxCandidateDraws) {
        return;
    }
    ++candidates_checked;
    Matrix world{}, model_view{}, model_view_projection{}, inverse_world{};
    for (int i = 0; i < 16; ++i) {
        world[i] = d[8 + i];
        model_view[i] = d[40 + i];
        model_view_projection[i] = d[56 + i];
    }
    if (!Invert(world, inverse_world)) {
        return;
    }
    const Matrix view_projection = Multiply(model_view_projection, inverse_world);
    for (auto& candidate : candidates) {
        bool same = true;
        for (int i = 0; i < 16 && same; ++i) {
            same = std::fabs(candidate.camera.view_projection[i] - view_projection[i]) <=
                   1e-3 * std::max(1.0, std::fabs(view_projection[i]));
        }
        if (same) {
            ++candidate.votes;
            return;
        }
    }
    candidates.push_back({{view_projection, Multiply(model_view, inverse_world), true}, 1});
}

bool TemporalAa::TakeCamera() {
    const Candidate* best = nullptr;
    for (const auto& candidate : candidates) {
        if (!best || candidate.votes > best->votes) {
            best = &candidate;
        }
    }
    const bool found = best != nullptr;
    if (found) {
        current = best->camera;
    }
    candidates.clear();
    candidates_checked = 0;
    return found;
}

void TemporalAa::OnWorldDraw(VideoCore::ImageId depth, const AmdGpu::ViewportBounds& vp,
                             const AmdGpu::ViewportControl& control) {
    static const bool log_frames = [] {
        const char* env = std::getenv("DCP_TEMPORAL_LOG");
        return env && env[0] == '1';
    }();
    if (log_frames) {
        // A second, smaller world pass alternates with the scene each frame, so a viewport is new only when it
        // differs from both of the last two seen (otherwise the 200 lines are spent in the first seconds).
        static float last_x[2] = {}, last_y[2] = {};
        static u32 changes = 0;
        const bool seen = (vp.xscale == last_x[0] && vp.yscale == last_y[0]) ||
                          (vp.xscale == last_x[1] && vp.yscale == last_y[1]);
        if (!seen) {
            last_x[1] = last_x[0];
            last_y[1] = last_y[0];
            last_x[0] = vp.xscale;
            last_y[0] = vp.yscale;
        } else if (vp.xscale != last_x[0] || vp.yscale != last_y[0]) {
            std::swap(last_x[0], last_x[1]);
            std::swap(last_y[0], last_y[1]);
        }
        if (!seen && changes < 200) {
            ++changes;
            std::printf("Temporal AA: world viewport %.1f %.1f %.1f %.1f at world frame %llu\n", vp.xscale,
                        vp.yscale, vp.xoffset, vp.yoffset, static_cast<unsigned long long>(world_frames));
        }
    }
    if (!frame_camera) {
        frame_camera = true;
        frame_jitter = jitter;
        viewport = {};
    }
    // The scene is the frame's largest world viewport: Diablo III's dynamic resolution draws it into the top-left
    // part of its full-size targets (on the 760M 70% in the Act V town), and other world passes draw smaller.
    const float xscale = control.xscale_enable ? vp.xscale : 1.0f;
    if (std::fabs(xscale) <= std::fabs(viewport[0])) {
        return;
    }
    if (depth) {
        const auto& image = texture_cache.GetImage(depth);
        scene_depth = {depth, image.image_uid};
    } else {
        scene_depth = {};
    }
    viewport = {xscale, control.yscale_enable ? vp.yscale : 1.0f, control.xoffset_enable ? vp.xoffset : 0.0f,
                control.yoffset_enable ? vp.yoffset : 0.0f};
    depth_map = {control.zscale_enable ? vp.zscale : 1.0f, control.zoffset_enable ? vp.zoffset : 0.0f};
}

void TemporalAa::OnColorTarget(VideoCore::ImageId color) {
    if (!frame_camera || !color) {
        return;
    }
    const auto& image = texture_cache.GetImage(color);
    if (image.info.num_samples == 1) {
        frame_target = {color, image.image_uid};
    }
}

VideoCore::Image* TemporalAa::Get(const TrackedImage& tracked) {
    return tracked.id ? texture_cache.TryGetImage(tracked.id, tracked.uid) : nullptr;
}

void TemporalAa::OnDisplayDraw(bool copy_draw) {
    present_pending = false;
    if (!enabled || !frame_camera) {
        return;
    }
    frame_camera = false;
    if (!TakeCamera()) {
        current.valid = false;
    }
    auto* frame = Get(frame_target);
    auto* depth = Get(scene_depth);
    const bool usable = !failed && frame && depth && frame->info.num_samples == 1 &&
                        frame->info.size.width == depth->info.size.width &&
                        frame->info.size.height == depth->info.size.height &&
                        (depth->info.pixel_format == vk::Format::eD32Sfloat ||
                         depth->info.pixel_format == vk::Format::eD32SfloatS8Uint);
    static bool reported = false;
    if (!reported && frame && depth) {
        reported = true;
        std::printf("Temporal AA: frame %#llx %s %ux%u, scene depth %#llx %s %ux%u x%u%s\n",
                    static_cast<unsigned long long>(frame->info.guest_address),
                    vk::to_string(frame->info.pixel_format).c_str(), frame->info.size.width,
                    frame->info.size.height, static_cast<unsigned long long>(depth->info.guest_address),
                    vk::to_string(depth->info.pixel_format).c_str(), depth->info.size.width,
                    depth->info.size.height, depth->info.num_samples, usable ? "" : " (not usable)");
    }
    scene_size = depth ? std::array<u32, 2>{depth->info.size.width, depth->info.size.height} : std::array<u32, 2>{};
    const bool dump_now = !dump_dir.empty() && !dumped &&
                          std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(dump_at_ms);
    if (usable && fsr) {
        // DCP_TEMPORAL_DUMP_INPUT=1: the same frame before FSR too.
        static const bool dump_input = std::getenv("DCP_TEMPORAL_DUMP_INPUT") != nullptr;
        if (dump_input && dump_now) {
            Dump(*frame, "_input");
        }
        Run(*frame, *depth, upscale && copy_draw && !debug_mode);
    } else {
        reset = true;
    }
    if (frame && dump_now) {
        dumped = true;
        dump_display = true;
        Dump(*frame, fsr ? "_fsr3" : "_none");
    }
    ++world_frames;
    previous = current;
    frame_target = {};
    NextJitter();
}

void TemporalAa::Dump(VideoCore::Image& frame, const char* suffix) {
    const u32 w = frame.info.size.width, h = frame.info.size.height;
    const auto format = frame.info.pixel_format;
    const bool a2b10 = format == vk::Format::eA2B10G10R10UnormPack32;
    const bool rgba8 = format == vk::Format::eR8G8B8A8Unorm || format == vk::Format::eR8G8B8A8Srgb;
    if (!a2b10 && !rgba8) {
        std::printf("Temporal AA: dump: format %s is not saved\n", vk::to_string(format).c_str());
        return;
    }
    const VmaAllocator allocator = instance.GetAllocator();
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                       .size = VkDeviceSize(w) * h * 4,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(allocator, &buffer_ci, &alloc_ci, &buffer, &allocation, &info) != VK_SUCCESS) {
        return;
    }
    scheduler.EndRendering();
    runtime.Transit(&frame, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                    vk::AccessFlagBits2::eTransferRead);
    runtime.FlushBarriers();
    const vk::Image image = frame.GetImage();
    scheduler.Record([image, buffer, w, h](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, vk::Buffer{buffer},
                                 vk::BufferImageCopy{
                                     .imageSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor,
                                                       .layerCount = 1},
                                     .imageExtent = {w, h, 1},
                                 });
    });
    scheduler.Finish();
    vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
    const std::string path = dump_dir + "/temporal_" + std::to_string(world_frames) + suffix + ".ppm";
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
        std::vector<u8> row(size_t(w) * 3);
        const auto* words = static_cast<const u32*>(info.pMappedData);
        for (u32 y = 0; y < h; ++y) {
            for (u32 x = 0; x < w; ++x) {
                const u32 v = words[size_t(y) * w + x];
                u8* out = &row[size_t(x) * 3];
                if (a2b10) {
                    out[0] = u8(((v >> 0) & 1023) * 255 / 1023);
                    out[1] = u8(((v >> 10) & 1023) * 255 / 1023);
                    out[2] = u8(((v >> 20) & 1023) * 255 / 1023);
                } else {
                    out[0] = u8(v);
                    out[1] = u8(v >> 8);
                    out[2] = u8(v >> 16);
                }
            }
            std::fwrite(row.data(), 1, row.size(), f);
        }
        std::fclose(f);
        std::printf("Temporal AA: frame %llu saved to %s\n", static_cast<unsigned long long>(world_frames),
                    path.c_str());
    }
    vmaDestroyBuffer(allocator, buffer, allocation);
}

void TemporalAa::OnDisplayTarget(VideoCore::ImageId display, bool copy_draw) {
    if (dump_display && !copy_draw && display) {
        dump_display = false;
        Dump(texture_cache.GetImage(display), fsr ? (upscale ? "_display_fsr3" : "_display_fsr3_inplace")
                                                   : "_display_none");
    }
}

void TemporalAa::Present(VideoCore::ImageId display_id) {
    present_pending = false;
    if (!display_id) {
        return;
    }
    auto& display = texture_cache.GetImage(display_id);
    const u32 dw = display.info.size.width, dh = display.info.size.height;
    // The merge pass decoded sRGB for an sRGB display buffer (the blit encodes again); a change of format is
    // followed from the next frame.
    const auto format = display.info.pixel_format;
    const bool srgb = format == vk::Format::eR8G8B8A8Srgb || format == vk::Format::eB8G8R8A8Srgb ||
                      format == vk::Format::eA8B8G8R8SrgbPack32;
    if (srgb != display_srgb) {
        display_srgb = srgb;
        std::printf("Temporal AA: display buffer %s\n", vk::to_string(display.info.pixel_format).c_str());
    }
    scheduler.EndRendering();
    runtime.Transit(&display, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eBlit,
                    vk::AccessFlagBits2::eTransferWrite);
    runtime.FlushBarriers();
    const vk::Image output = vk::Image(output_image), target = display.GetImage();
    const u32 sw = present_width, sh = present_height;
    scheduler.Record([output, target, sw, sh, dw, dh](vk::CommandBuffer cmdbuf) {
        const vk::ImageBlit region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(sw), s32(sh), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(dw), s32(dh), 1}},
        };
        cmdbuf.blitImage(output, vk::ImageLayout::eTransferSrcOptimal, target, vk::ImageLayout::eTransferDstOptimal,
                         region, vk::Filter::eLinear);
    });
}

s32 TemporalAa::TimingSlot() {
    static const bool wanted = std::getenv("DCP_TEMPORAL_TIMING") != nullptr;
    if (!wanted) {
        return -1;
    }
    const auto device = instance.GetDevice();
    if (!timing_pool) {
        timing_pool = Check<"temporal AA timing queries">(device.createQueryPoolUnique({
            .queryType = vk::QueryType::eTimestamp,
            .queryCount = TimingSlots * 4,
        }));
        device.resetQueryPool(*timing_pool, 0, TimingSlots * 4);
    }
    const u32 slot = u32(frame_id % TimingSlots);
    if (timing_used[slot]) {
        if (!scheduler.IsFree(timing_ticks[slot])) {
            return -1;
        }
        std::array<u64, 4> stamps{};
        if (device.getQueryPoolResults(*timing_pool, slot * 4, 4, sizeof(stamps), stamps.data(), sizeof(u64),
                                       vk::QueryResultFlagBits::e64) == vk::Result::eSuccess) {
            const double period = instance.GetPhysicalDevice().getProperties().limits.timestampPeriod / 1e6;
            for (int i = 0; i < 3; ++i) {
                timing_ms[i] += double(stamps[i + 1] - stamps[i]) * period;
            }
            if (++timing_frames == 300) {
                std::printf("Temporal AA: GPU time a frame: motion vectors %.2f ms, FSR %.2f ms, merge %.2f ms "
                            "(%u frames)\n",
                            timing_ms[0] / timing_frames, timing_ms[1] / timing_frames, timing_ms[2] / timing_frames,
                            timing_frames);
                timing_ms[0] = timing_ms[1] = timing_ms[2] = 0.0;
                timing_frames = 0;
            }
        }
        device.resetQueryPool(*timing_pool, slot * 4, 4);
    }
    timing_used[slot] = true;
    timing_ticks[slot] = scheduler.CurrentTick();
    return s32(slot);
}

void TemporalAa::NextJitter() {
    if (!fsr) {
        jitter = {};
        return;
    }
    if (debug_mode) {
        return; // the debug views compare frames pixel for pixel
    }
    // Halton(2, 3) over FSR's phase count (8 x the squared upscaling ratio).
    jitter_index = jitter_index % jitter_phases + 1;
    jitter = {Halton(jitter_index, 2) - 0.5f, Halton(jitter_index, 3) - 0.5f};
}

vk::ImageView TemporalAa::ViewOf(const VideoCore::Image& image, vk::Format format, vk::ImageAspectFlags aspect) {
    const vk::Image handle = image.GetImage();
    for (auto& cached : views) {
        if (cached.image == handle && cached.format == format) {
            cached.tick = scheduler.CurrentTick();
            return *cached.view;
        }
    }
    // Views of images that may be gone: dropped once the GPU passed their last use.
    if (views.size() > 8) {
        std::erase_if(views, [&](const CachedView& cached) { return scheduler.IsFree(cached.tick); });
    }
    auto view = Check<"temporal AA image view">(instance.GetDevice().createImageViewUnique({
        .image = handle,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = {aspect, 0, 1, 0, 1},
    }));
    const vk::ImageView result = *view;
    views.push_back({handle, format, std::move(view), scheduler.CurrentTick()});
    return result;
}

void TemporalAa::CreatePipelines() {
    if (pipelines[0]) {
        return;
    }
    const auto device = instance.GetDevice();
    const auto make = [&](u32 index, std::span<const u32> code, bool debug) {
        std::array<vk::DescriptorSetLayoutBinding, 4> bindings{};
        u32 count = 0;
        bindings[count++] = {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute};
        if (debug) {
            bindings[count++] = {1, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute};
            bindings[count++] = {2, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute};
            bindings[count++] = {3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute};
        } else {
            bindings[count++] = {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute};
            bindings[count++] = {2, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute};
        }
        layouts[index] = Check<"temporal AA set layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = count,
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(MotionConstants),
        };
        pipeline_layouts[index] = Check<"temporal AA pipeline layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*layouts[index],
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        }));
        const auto module = CompileSPV(code, device);
        pipelines[index] = Check<"temporal AA pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                    .layout = *pipeline_layouts[index],
                }));
        device.destroyShaderModule(module);
    };
    make(0, TEMPORAL_MOTION_COMP, false);
    make(1, TEMPORAL_MOTION_MS_COMP, false);
    make(2, TEMPORAL_MOTION_DEBUG_COMP, true);
    make(3, TEMPORAL_MOTION_DEBUG_MS_COMP, true);
    {
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
            {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        }};
        layouts[4] = Check<"temporal AA set layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{
            .stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = 6 * sizeof(u32)};
        pipeline_layouts[4] = Check<"temporal AA pipeline layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*layouts[4],
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        }));
        const auto module = CompileSPV(TEMPORAL_MERGE_COMP, device);
        pipelines[4] = Check<"temporal AA pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                    .layout = *pipeline_layouts[4],
                }));
        device.destroyShaderModule(module);
    }
}

bool TemporalAa::EnsureResources(u32 w, u32 h) {
    if ((context || debug_mode || use_dlss) && w == width && h == height) {
        return true;
    }
    scheduler.Finish();
    if (context) {
        ffxVkPortableUpscaleContextDestroy(context);
        context = nullptr;
    }
    width = w;
    height = h;
    const auto device = instance.GetDevice();
    if (!debug_mode && !use_dlss) {
        FfxVkPortableDeviceInfo device_info{};
        device_info.structSize = sizeof(device_info);
        device_info.instance = instance.GetInstance();
        device_info.physicalDevice = instance.GetPhysicalDevice();
        device_info.device = device;
        device_info.getDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
        device_info.queue = instance.GetGraphicsQueue();
        device_info.queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex();
        device_info.shaderFloat16Enabled = instance.IsShaderFloat16Supported();
        // Lets FSR choose its wave64 shader variants (faster on AMD); the device enables the feature when supported.
        device_info.subgroupSizeControlEnabled = instance.IsSubgroupSize64Supported() ? VK_TRUE : VK_FALSE;
        device_info.synchronization2Enabled = VK_TRUE;
        device_info.shaderStorageImageWriteWithoutFormatEnabled = VK_TRUE;
        FfxVkPortableUpscaleCreateInfo create_info{};
        create_info.structSize = sizeof(create_info);
        // The game's tonemapped frame; depth 0 near, 1 far (finite); the game's dynamic resolution changes the size.
        create_info.flags = FFX_VK_PORTABLE_CONTEXT_DYNAMIC_RESOLUTION;
        create_info.maxRenderSize = {w, h};
        create_info.maxOutputSize = {w, h};
        if (const u64 issues = ffxVkPortableValidateUpscaleCreateInfo(&create_info)) {
            std::printf("Temporal AA: FSR create info rejected (%#llx)\n", static_cast<unsigned long long>(issues));
            return false;
        }
        if (ffxVkPortableUpscaleContextCreate(&device_info, &create_info, &context) != FFX_VK_PORTABLE_OK) {
            std::printf("Temporal AA: FSR 3 context creation failed\n");
            context = nullptr;
            return false;
        }
        FfxVkPortableMemoryUsage usage{};
        usage.structSize = sizeof(usage);
        ffxVkPortableUpscaleContextGetMemoryUsage(context, &usage);
        std::printf("Temporal AA: FSR 3 context %ux%u, %.1f MB\n", w, h, double(usage.totalUsageInBytes) / 1e6);
    }
    const auto allocator = instance.GetAllocator();
    const auto make = [&](VideoCore::UniqueImage& image, vk::UniqueImageView& view, vk::Format format,
                          vk::ImageUsageFlags usage) {
        view.reset();
        image = VideoCore::UniqueImage(device, allocator);
        image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = format,
            .extent = {w, h, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = usage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check<"temporal AA view">(device.createImageViewUnique({
            .image = vk::Image(image),
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    };
    using U = vk::ImageUsageFlagBits;
    make(motion_image, motion_view, vk::Format::eR16G16Sfloat, U::eStorage | U::eSampled);
    make(depth_image, depth_view, vk::Format::eR32Sfloat, U::eStorage | U::eSampled);
    make(output_image, output_view, vk::Format::eR16G16B16A16Sfloat, U::eStorage | U::eSampled | U::eTransferSrc);
    make(previous_image, previous_view, vk::Format::eR16G16B16A16Sfloat, U::eSampled | U::eTransferDst);
    previous_valid = false;
    CreatePipelines();
    reset = true;
    return true;
}

void TemporalAa::Run(VideoCore::Image& frame, VideoCore::Image& depth, bool upscaling) {
    const u32 full_w = frame.info.size.width, full_h = frame.info.size.height;
    // The rendered rectangle: the scene's viewport, from the top-left corner (the game's dynamic resolution).
    const u32 w = u32(std::lround(2.0 * std::fabs(viewport[0])));
    const u32 h = u32(std::lround(2.0 * std::fabs(viewport[1])));
    if (w == 0 || h == 0 || w > full_w || h > full_h ||
        std::fabs(viewport[2] - std::fabs(viewport[0])) > 0.5f || std::fabs(viewport[3] - std::fabs(viewport[1])) > 0.5f) {
        reset = true;
        return;
    }
    if (use_dlss) {
        Dlss* dlss = Dlss::Get();
        if (!dlss || !dlss->Available()) {
            std::printf("Temporal AA: DLSS unavailable (%s), FSR 3.1 instead\n",
                        !dlss ? "no d3_dlss.dll and nvngx_dlss.dll next to d3-loader.exe, or DCP_DLSS=0"
                        : dlss->Problem().empty() ? "it failed"
                                                  : dlss->Problem().c_str());
            use_dlss = false;
            dlss_desc = {};
        }
    }
    if (!EnsureResources(full_w, full_h)) {
        failed = true;
        return;
    }
    // Upscaling: FSR's output is the full frame (the game's copy is skipped); else the rectangle in place.
    const u32 out_w = upscaling ? full_w : w, out_h = upscaling ? full_h : h;
    // FSR's jitter phase count: 8 x (output / render)^2.
    const double ratio = double(out_w) / double(w);
    jitter_phases = std::clamp(u32(std::ceil(8.0 * ratio * ratio)), 8u, 64u);
    if (w != render_width || h != render_height || upscaling != last_upscaling) {
        render_width = w;
        render_height = h;
        last_upscaling = upscaling;
        reset = true;
        static u32 changes = 0;
        if (++changes <= 20) {
            std::printf("Temporal AA: render size %ux%u of %ux%u\n", w, h, full_w, full_h);
        }
    }
    // Reprojection: previous clip space from this frame's NDC.
    Matrix inverse{};
    const bool have_previous = previous.valid && Invert(current.view_projection, inverse);
    Matrix reproject{};
    if (have_previous) {
        reproject = Multiply(previous.view_projection, inverse);
    } else {
        for (int i = 0; i < 4; ++i) {
            reproject[i * 5] = 1.0;
        }
        reset = true;
    }
    // DCP_TEMPORAL_LOG=1: the camera of each frame (its position) and where the screen centre at mid depth was in
    // the previous frame, pixels.
    static const bool log_frames = [] {
        const char* env = std::getenv("DCP_TEMPORAL_LOG");
        return env && env[0] == '1';
    }();
    if (log_frames) {
        Matrix inverse_view{};
        Invert(current.view, inverse_view);
        double p[4];
        for (int r = 0; r < 4; ++r) {
            p[r] = reproject[r * 4 + 2] * 0.99 + reproject[r * 4 + 3];
        }
        std::printf("Temporal AA: frame %llu camera at (%.2f, %.2f, %.2f), centre moved (%.2f, %.2f) px%s\n",
                    static_cast<unsigned long long>(frame_id), inverse_view[3], inverse_view[7], inverse_view[11],
                    p[3] != 0.0 ? p[0] / p[3] * viewport[0] : 0.0, p[3] != 0.0 ? p[1] / p[3] * viewport[1] : 0.0,
                    have_previous ? "" : " (no previous)");
    }
    MotionConstants push{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            push.reproject[c * 4 + r] = float(reproject[r * 4 + c]);
        }
    }
    std::memcpy(push.viewport, viewport.data(), sizeof(push.viewport));
    push.depth_map[0] = depth_map[0];
    push.depth_map[1] = depth_map[1];
    push.jitter[0] = frame_jitter[0];
    push.jitter[1] = frame_jitter[1];
    push.size[0] = float(w);
    push.size[1] = float(h);
    push.mode = debug_mode;

    // Camera for FSR: projection = view-projection x inverse view; depth = -a - b / z for z_clip = a z + b.
    float near_plane = 1.0f, far_plane = 6000.0f, fov = 0.6f;
    if (Matrix inverse_view{}; Invert(current.view, inverse_view)) {
        const Matrix projection = Multiply(current.view_projection, inverse_view);
        const double a = projection[10], b = projection[11], y = projection[5];
        if (a != 0.0 && 1.0 + a != 0.0 && b / a > 0.0 && b / (1.0 + a) > b / a) {
            near_plane = float(b / a);
            far_plane = float(b / (1.0 + a));
        }
        if (std::fabs(y) > 1e-6) {
            fov = float(2.0 * std::atan(1.0 / std::fabs(y)));
        }
    }
    static u32 logged = 0;
    if (logged < 3 || (logged < 1000 && ++logged % 300 == 0)) {
        if (logged < 3) {
            ++logged;
        }
        std::printf("Temporal AA: camera near %.3f far %.1f fov %.3f rad, viewport %.1f %.1f %.1f %.1f, depth map "
                    "%.3f %.3f, jitter %.3f %.3f%s\n",
                    near_plane, far_plane, fov, viewport[0], viewport[1], viewport[2], viewport[3], depth_map[0],
                    depth_map[1], frame_jitter[0], frame_jitter[1], have_previous ? "" : ", no previous camera");
    }

    const auto now = std::chrono::steady_clock::now();
    float frame_ms = std::chrono::duration<float, std::milli>(now - last_frame).count();
    if (frame_ms <= 0.0f || frame_ms > 200.0f) {
        frame_ms = 16.7f;
    }
    last_frame = now;

    const bool msaa = depth.info.num_samples > 1;
    const vk::ImageView depth_input = ViewOf(depth, depth.info.pixel_format, vk::ImageAspectFlagBits::eDepth);
    const vk::ImageView frame_view = ViewOf(frame, frame.info.pixel_format, vk::ImageAspectFlagBits::eColor);

    scheduler.EndRendering();
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    // Read-only layouts, which compressed depth and colour may keep (no measurable change on the 760M); the debug
    // views blit from the frame, so General there.
    const bool has_stencil = depth.info.pixel_format == vk::Format::eD32SfloatS8Uint;
    const vk::ImageLayout depth_layout =
        has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal : vk::ImageLayout::eDepthReadOnlyOptimal;
    const vk::ImageLayout frame_layout = debug_mode || use_dlss ? vk::ImageLayout::eGeneral
                                                                 : vk::ImageLayout::eShaderReadOnlyOptimal;
    runtime.Transit(&depth, depth_layout, all, vk::AccessFlagBits2::eShaderRead);
    runtime.Transit(&frame, frame_layout, all, vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eTransferRead);
    runtime.FlushBarriers();

    FfxVkPortableUpscaleDispatchInfo info{};
    info.structSize = sizeof(info);
    info.color = Describe(frame.GetImage(), frame.info.pixel_format, full_w, full_h, frame.usage_flags,
                          vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_COMPUTE_READ);
    info.depth = Describe(vk::Image(depth_image), vk::Format::eR32Sfloat, full_w, full_h,
                          vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
                          vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    info.motionVectors = Describe(vk::Image(motion_image), vk::Format::eR16G16Sfloat, full_w, full_h,
                                  vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
                                  vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    info.output = Describe(vk::Image(output_image), vk::Format::eR16G16B16A16Sfloat, full_w, full_h,
                           vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                               vk::ImageUsageFlagBits::eTransferSrc,
                           vk::ImageAspectFlagBits::eColor, FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
    info.exposure.structSize = sizeof(info.exposure);
    info.reactiveMask.structSize = sizeof(info.reactiveMask);
    info.transparencyAndCompositionMask.structSize = sizeof(info.transparencyAndCompositionMask);
    info.jitterOffset = {frame_jitter[0], frame_jitter[1]};
    info.motionVectorScale = {1.0f, 1.0f};
    info.renderSize = {w, h};
    info.outputSize = {out_w, out_h};
    info.frameTimeMilliseconds = frame_ms;
    info.preExposure = 1.0f;
    info.cameraNear = near_plane;
    info.cameraFar = far_plane;
    info.cameraVerticalFovRadians = fov;
    info.viewSpaceToMeters = 1.0f;
    info.sharpness = 0.0f;
    info.enableSharpening = VK_FALSE; // the presenter's RCAS sharpens the final picture
    // DCP_TEMPORAL_RESET=1: no history (FSR's output should then match its input, a check of the inputs).
    static const bool always_reset = std::getenv("DCP_TEMPORAL_RESET") != nullptr;
    info.reset = reset || always_reset ? VK_TRUE : VK_FALSE;
    info.frameId = frame_id++;
    // DLSS: a feature for this render size, output size and quality; a new one (after the GPU finished with the
    // old) when the game's dynamic resolution changes them.
    bool dlss_create = false;
    Dlss::FeatureDesc dlss_feature{};
    Dlss::Frame dlss_frame{};
    if (use_dlss && !debug_mode) {
        dlss_feature = {w, h, out_w, out_h, Dlss::QualityForScale(float(out_w) / float(w))};
        if (!(dlss_feature == dlss_desc)) {
            scheduler.Finish();
            Dlss::Get()->ReleaseFeature();
            dlss_desc = dlss_feature;
            dlss_create = true;
            reset = true;
            info.reset = VK_TRUE;
        }
        dlss_frame = {
            .color = {frame.GetImage(), frame_view, frame.info.pixel_format, vk::ImageAspectFlagBits::eColor, full_w,
                      full_h},
            .depth = {vk::Image(depth_image), *depth_view, vk::Format::eR32Sfloat, vk::ImageAspectFlagBits::eColor,
                      full_w, full_h},
            .motion = {vk::Image(motion_image), *motion_view, vk::Format::eR16G16Sfloat,
                       vk::ImageAspectFlagBits::eColor, full_w, full_h},
            .output = {vk::Image(output_image), *output_view, vk::Format::eR16G16B16A16Sfloat,
                       vk::ImageAspectFlagBits::eColor, full_w, full_h},
            .render_width = w,
            .render_height = h,
            .jitter_x = frame_jitter[0],
            .jitter_y = frame_jitter[1],
            .reset = info.reset != VK_FALSE,
            .frame_ms = frame_ms,
            .sharpness = 0.0f, // the presenter's RCAS sharpens the final picture
        };
    }
    if (context && !use_dlss) {
        FfxVkPortableUpscaleCreateInfo create_info{};
        create_info.structSize = sizeof(create_info);
        create_info.maxRenderSize = {full_w, full_h};
        create_info.maxOutputSize = {full_w, full_h};
        // The command buffer is known only on the recording thread: a placeholder for the check.
        info.commandBuffer = reinterpret_cast<VkCommandBuffer>(uintptr_t(1));
        const u64 issues = ffxVkPortableValidateUpscaleDispatchInfo(&create_info, &info);
        info.commandBuffer = VK_NULL_HANDLE;
        if (issues) {
            std::printf("Temporal AA: FSR dispatch rejected (%#llx), off\n", static_cast<unsigned long long>(issues));
            for (u32 bit = 0; bit < 64; ++bit) {
                if (issues & (1ull << bit)) {
                    std::printf("  %s\n", ffxVkPortableValidationIssueName(1ull << bit));
                }
            }
            failed = true;
            return;
        }
    }
    reset = false;

    const vk::Image motion = vk::Image(motion_image), depth_out = vk::Image(depth_image);
    const vk::Image output = vk::Image(output_image), previous_copy = vk::Image(previous_image);
    const vk::ImageView motion_v = *motion_view, depth_out_v = *depth_view, output_v = *output_view,
                        previous_v = *previous_view;
    const vk::Pipeline motion_pipeline = *pipelines[msaa ? 1 : 0];
    const vk::PipelineLayout motion_layout = *pipeline_layouts[msaa ? 1 : 0];
    const vk::Pipeline debug_pipeline = *pipelines[msaa ? 3 : 2];
    const vk::PipelineLayout debug_layout = *pipeline_layouts[msaa ? 3 : 2];
    const vk::Pipeline merge_pipeline = *pipelines[4];
    const vk::PipelineLayout merge_layout = *pipeline_layouts[4];
    const vk::Image frame_image = frame.GetImage();
    const u32 debug = debug_mode;
    const bool had_previous = previous_valid;
    FfxVkPortableUpscaleContext* ctx = context;
    Dlss* const dlss = use_dlss ? Dlss::Get() : nullptr;
    const u32 groups_x = (w + 7) / 8, groups_y = (h + 7) / 8;
    const u32 out_groups_x = (out_w + 7) / 8, out_groups_y = (out_h + 7) / 8;
    struct MergeConstants {
        u32 size[2];
        float alpha_scale[2];
        u32 swap_rb;
        u32 linearize;
    };
    const MergeConstants merge{{out_w, out_h}, {float(w) / float(out_w), float(h) / float(out_h)}, upscaling ? 1u : 0u,
                               upscaling && display_srgb ? 1u : 0u};
    const s32 timing = debug_mode ? -1 : TimingSlot();
    const vk::QueryPool timing_queries = timing >= 0 ? *timing_pool : vk::QueryPool{};
    const auto stamp = [timing, timing_queries](vk::CommandBuffer cmdbuf, u32 index) {
        if (timing >= 0) {
            cmdbuf.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, timing_queries, u32(timing) * 4 + index);
        }
    };
    scheduler.Record([=](vk::CommandBuffer cmdbuf) mutable {
        using S = vk::PipelineStageFlagBits2;
        using A = vk::AccessFlagBits2;
        using L = vk::ImageLayout;
        stamp(cmdbuf, 0);
        ImageBarrier(cmdbuf, motion, L::eUndefined, L::eGeneral, S::eAllCommands, A::eNone, S::eComputeShader,
                     A::eShaderWrite);
        ImageBarrier(cmdbuf, depth_out, L::eUndefined, L::eGeneral, S::eAllCommands, A::eNone, S::eComputeShader,
                     A::eShaderWrite);
        ImageBarrier(cmdbuf, output, L::eUndefined, L::eGeneral, S::eAllCommands, A::eNone, S::eAllCommands,
                     A::eShaderRead | A::eShaderWrite);
        const vk::DescriptorImageInfo depth_info{.imageView = depth_input, .imageLayout = depth_layout};
        if (debug) {
            if (!had_previous) {
                ImageBarrier(cmdbuf, previous_copy, L::eUndefined, L::eGeneral, S::eAllCommands, A::eNone,
                             S::eComputeShader, A::eShaderRead);
            }
            const vk::DescriptorImageInfo frame_info{.imageView = frame_view, .imageLayout = frame_layout};
            const vk::DescriptorImageInfo previous_info{.imageView = previous_v, .imageLayout = L::eGeneral};
            const vk::DescriptorImageInfo output_info{.imageView = output_v, .imageLayout = L::eGeneral};
            const std::array<vk::WriteDescriptorSet, 4> writes{{
                {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &depth_info},
                {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &frame_info},
                {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &previous_info},
                {.dstBinding = 3, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &output_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, debug_pipeline);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, debug_layout, 0, writes);
            cmdbuf.pushConstants(debug_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
            cmdbuf.dispatch(groups_x, groups_y, 1);
            // Keep this frame (before the debug view replaces it) for the next frame's comparison.
            ImageBarrier(cmdbuf, previous_copy, L::eGeneral, L::eGeneral, S::eComputeShader, A::eShaderRead,
                         S::eBlit, A::eTransferWrite);
            const vk::ImageBlit region{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(push.size[0]), s32(push.size[1]), 1}},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(push.size[0]), s32(push.size[1]), 1}},
            };
            cmdbuf.blitImage(frame_image, L::eGeneral, previous_copy, L::eGeneral, region, vk::Filter::eNearest);
            ImageBarrier(cmdbuf, previous_copy, L::eGeneral, L::eGeneral, S::eBlit, A::eTransferWrite,
                         S::eComputeShader, A::eShaderRead);
        } else {
            const vk::DescriptorImageInfo motion_info{.imageView = motion_v, .imageLayout = L::eGeneral};
            const vk::DescriptorImageInfo depth_out_info{.imageView = depth_out_v, .imageLayout = L::eGeneral};
            const std::array<vk::WriteDescriptorSet, 3> writes{{
                {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &depth_info},
                {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &motion_info},
                {.dstBinding = 2, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &depth_out_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, motion_pipeline);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, motion_layout, 0, writes);
            cmdbuf.pushConstants(motion_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
            cmdbuf.dispatch(groups_x, groups_y, 1);
            ImageBarrier(cmdbuf, motion, L::eGeneral, L::eGeneral, S::eComputeShader, A::eShaderWrite,
                         S::eAllCommands, A::eShaderRead);
            ImageBarrier(cmdbuf, depth_out, L::eGeneral, L::eGeneral, S::eComputeShader, A::eShaderWrite,
                         S::eAllCommands, A::eShaderRead);
            info.commandBuffer = cmdbuf;
            stamp(cmdbuf, 1);
            if (dlss) {
                // A failure leaves DLSS unavailable: the next frame uses FSR.
                if ((dlss_create && !dlss->CreateFeature(cmdbuf, dlss_feature)) ||
                    !dlss->Evaluate(cmdbuf, dlss_frame)) {
                    std::printf("Temporal AA: DLSS failed\n");
                }
            } else if (ffxVkPortableUpscaleContextRecordDispatch(ctx, &info) != FFX_VK_PORTABLE_OK) {
                std::printf("Temporal AA: FSR dispatch failed\n");
            }
            stamp(cmdbuf, 2);
            // The frame's alpha (data the display copy reads) goes back with FSR's colour.
            ImageBarrier(cmdbuf, output, L::eGeneral, L::eGeneral, S::eAllCommands, A::eShaderWrite,
                         S::eComputeShader, A::eShaderRead | A::eShaderWrite);
            const vk::DescriptorImageInfo frame_info{.imageView = frame_view, .imageLayout = frame_layout};
            const vk::DescriptorImageInfo output_info{.imageView = output_v, .imageLayout = L::eGeneral};
            const std::array<vk::WriteDescriptorSet, 2> merge_writes{{
                {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage,
                 .pImageInfo = &frame_info},
                {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &output_info},
            }};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, merge_pipeline);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, merge_layout, 0, merge_writes);
            cmdbuf.pushConstants(merge_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(merge), &merge);
            cmdbuf.dispatch(out_groups_x, out_groups_y, 1);
        }
        stamp(cmdbuf, 3);
        ImageBarrier(cmdbuf, output, L::eGeneral, L::eTransferSrcOptimal, S::eAllCommands,
                     A::eShaderWrite, S::eBlit, A::eTransferRead);
    });
    if (debug) {
        previous_valid = true;
    }
    if (upscaling) {
        // The display buffer is known once the copy's targets are bound (Present).
        present_pending = true;
        present_width = out_w;
        present_height = out_h;
        return;
    }

    // The result replaces the frame before the display copy reads it.
    runtime.Transit(&frame, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eBlit,
                    vk::AccessFlagBits2::eTransferWrite);
    runtime.FlushBarriers();
    scheduler.Record([output, frame_image, w, h](vk::CommandBuffer cmdbuf) {
        const vk::ImageBlit region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}},
        };
        cmdbuf.blitImage(output, vk::ImageLayout::eTransferSrcOptimal, frame_image,
                         vk::ImageLayout::eTransferDstOptimal, region, vk::Filter::eNearest);
    });
}

} // namespace Vulkan
