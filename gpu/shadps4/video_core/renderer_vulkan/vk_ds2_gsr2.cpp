// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_ds2_gsr2.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>

#include "dcp_graphics.h"
#include "dcp_settings.h"
#include "video_core/amdgpu/regs_primitive.h"
#include "video_core/host_shaders/ds2_motion_comp.h"
#include "video_core/host_shaders/ds2_motion_debug_frag.h"
#include "video_core/host_shaders/fs_tri_vert.h"
#include "video_core/host_shaders/gsr2_convert_comp.h"
#include "video_core/host_shaders/gsr2_upscale_frag.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

namespace Vulkan {

namespace {

using Mat4 = std::array<double, 16>; // row-major

Mat4 Multiply(const Mat4& a, const Mat4& b) {
    Mat4 out{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            double s = 0.0;
            for (int k = 0; k < 4; ++k) {
                s += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = s;
        }
    }
    return out;
}

bool Invert(const Mat4& m, Mat4& out) {
    double a[4][8];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            a[r][c] = m[r * 4 + c];
            a[r][c + 4] = (r == c) ? 1.0 : 0.0;
        }
    }
    for (int col = 0; col < 4; ++col) {
        int piv = col;
        for (int r = col + 1; r < 4; ++r) {
            if (std::fabs(a[r][col]) > std::fabs(a[piv][col])) {
                piv = r;
            }
        }
        if (std::fabs(a[piv][col]) < 1e-18) {
            return false;
        }
        if (piv != col) {
            for (int c = 0; c < 8; ++c) {
                std::swap(a[piv][c], a[col][c]);
            }
        }
        const double inv = 1.0 / a[col][col];
        for (int c = 0; c < 8; ++c) {
            a[col][c] *= inv;
        }
        for (int r = 0; r < 4; ++r) {
            if (r == col || a[r][col] == 0.0) {
                continue;
            }
            const double f = a[r][col];
            for (int c = 0; c < 8; ++c) {
                a[r][c] -= f * a[col][c];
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
    float f = 1.0f, res = 0.0f;
    for (u32 i = index; i > 0; i /= base) {
        f /= float(base);
        res += f * float(i % base);
    }
    return res;
}

u32 JitterPhasesFor(u32 render_w, u32 display_w) {
    if (!render_w) return 8;
    const double ratio = double(display_w) / double(render_w);
    return std::clamp<u32>(u32(std::ceil(8.0 * ratio * ratio)), 8u, 64u);
}

struct MotionPush {
    std::array<float, 16> reproject;
    std::array<float, 4> viewport;
    std::array<float, 2> depth_map, jitter;
    std::array<float, 2> previous_jitter, prev_linear;
    std::array<u32, 2> size;
    u32 flags;
    float tolerance;
};
static_assert(sizeof(MotionPush) == 128);

struct DebugPush {
    std::array<float, 2> size;
    std::array<float, 2> out_size_rcp;
    std::array<float, 2> jitter;
    std::array<float, 2> previous_jitter;
    u32 mode;
    u32 have_previous;
};
static_assert(sizeof(DebugPush) == 40);

struct GsrParams {
    u32 render_size[2];
    u32 display_size[2];
    float render_size_rcp[2];
    float display_size_rcp[2];
    float jitter[2];
    float pre_exposure;
    float camera_fov_horizontal;
    float min_lerp_contribution;
    u32 same_camera;
    u32 reset;
    u32 history_filter;
};
static_assert(sizeof(GsrParams) == 64);

vk::UniquePipeline CreateCheckedCompute(vk::Device device, std::span<const u32> code,
                                        vk::PipelineLayout layout, const char* name) {
    auto mod = device.createShaderModuleUnique({.codeSize = code.size_bytes(), .pCode = code.data()});
    if (mod.result != vk::Result::eSuccess) {
        std::printf("DS2 GSR2: shader module %s failed (%s)\n", name, vk::to_string(mod.result).c_str());
        return {};
    }
    auto pipe = device.createComputePipelineUnique(
        {}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = *mod.value, .pName = "main"},
             .layout = layout});
    if (pipe.result != vk::Result::eSuccess) {
        std::printf("DS2 GSR2: compute pipeline %s failed (%s)\n", name, vk::to_string(pipe.result).c_str());
        return {};
    }
    return std::move(pipe.value);
}

} // namespace

Ds2Gsr2::Ds2Gsr2(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_}, device{instance_.GetDevice()} {
    if (const char* env = std::getenv("DCP_GSR2"); env && env[0]) {
        env_override = (env[0] == '1') ? 1 : 0;
    }
    if (const char* d = std::getenv("DCP_GSR2_DEBUG"); d && d[0] >= '1' && d[0] <= '4') {
        debug_mode = u32(d[0] - '0');
    }
    if (const char* p = std::getenv("DCP_GSR2_PROFILE"); p && p[0] == '1') {
        profile = true;
    }
    if (const char* j = std::getenv("DCP_GSR2_JITTER"); j && j[0] == '0') {
        jitter_allowed = false;
    }
    if (const char* js = std::getenv("DCP_GSR2_JITTER_SIGN"); js && std::strcmp(js, "-1") == 0) {
        jitter_sign = -1.0f;
    }
    if (const char* r = std::getenv("DCP_GSR2_REJECT"); r && r[0]) {
        reject_tol = std::clamp(float(std::atof(r)), 0.0f, 10.0f);
    }
    if (const char* h = std::getenv("DCP_GSR2_HISTORY");
        h && (std::strcmp(h, "bilinear") == 0 || std::strcmp(h, "0") == 0)) {
        history_catmull_rom = false;
    }
    if (Enabled()) {
        std::printf("DS2 GSR2: active (fragment MRT UBWC path, reject=%.3f, jitter=%s, history=%s%s)\n",
                    double(reject_tol), jitter_allowed ? "auto" : "off",
                    history_catmull_rom ? "catmull-rom" : "bilinear",
                    debug_mode ? ", DEBUG VIEW" : "");
    }
}

bool Ds2Gsr2::Enabled() const noexcept {
    if (failed) return false;
    if (env_override >= 0) return env_override != 0;
    return DcpSettings::Get().upscaler.load(std::memory_order_relaxed) == DcpGraphics::UpscalerGsr2;
}

Ds2Gsr2::~Ds2Gsr2() {
    if (motion_image || history_image[0]) {
        scheduler.Finish();
    }
}

void Ds2Gsr2::OnVertexConstants(const float* d) {
    if (curr_cam.valid || !d) {
        return;
    }
    // DS2 320-byte G-buffer vertex CB:
    //   [ 0..15] Projection (row-major, Forward-Z, left-handed +Z forward: P[3] = (0,0,1,0))
    //   [28..31] Camera world position (x, y, z, 1)
    //   [32..43] 3x4 World-to-View (row-major orthonormal basis + translation)
    if (!(d[0] > 0.1f && d[0] < 50.0f && d[5] > 0.1f && d[5] < 50.0f)) {
        return;
    }
    if (d[1] != 0.0f || d[2] != 0.0f || d[3] != 0.0f || d[4] != 0.0f || d[6] != 0.0f ||
        d[7] != 0.0f || d[8] != 0.0f || d[9] != 0.0f) {
        return;
    }
    if (d[12] != 0.0f || d[13] != 0.0f || std::fabs(d[14] - 1.0f) > 1e-4f || d[15] != 0.0f) {
        return;
    }
    if (std::fabs(d[31] - 1.0f) > 1e-4f) {
        return;
    }
    for (int row = 0; row < 3; ++row) {
        const float x = d[32 + row * 4 + 0];
        const float y = d[32 + row * 4 + 1];
        const float z = d[32 + row * 4 + 2];
        const float len2 = x * x + y * y + z * z;
        if (!(len2 > 0.95f && len2 < 1.05f)) {
            return;
        }
    }
    for (int i = 0; i < 16; ++i) {
        curr_cam.proj[i] = double(d[i]);
    }
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            curr_cam.vrot[r * 3 + c] = double(d[32 + r * 4 + c]);
        }
    }
    curr_cam.pos = {double(d[28]), double(d[29]), double(d[30])};
    curr_cam.proj_z = {d[10], d[11]};
    curr_cam.vfov = 2.0f * std::atan(1.0f / d[5]);
    curr_cam.valid = true;

    static bool logged_once = false;
    if (!logged_once) {
        logged_once = true;
        std::printf("DS2 GSR2: camera locked (fx=%.3f fy=%.3f vfov=%.1f deg near=%.3f pos=(%.1f,%.1f,%.1f))\n",
                    double(d[0]), double(d[5]), double(curr_cam.vfov) * 180.0 / 3.14159265,
                    double(-d[11] / d[10]), curr_cam.pos[0], curr_cam.pos[1], curr_cam.pos[2]);
    }
}

void Ds2Gsr2::NoteSceneDepth(VideoCore::ImageId depth_id, u64 depth_uid,
                             const AmdGpu::ViewportBounds& vp, const AmdGpu::ViewportControl& ctrl) {
    scene_depth = {depth_id, depth_uid};
    curr_cam.vp = {ctrl.xscale_enable ? vp.xscale : 960.0f,
                   ctrl.xoffset_enable ? vp.xoffset : 960.0f,
                   ctrl.yscale_enable ? vp.yscale : -540.0f,
                   ctrl.yoffset_enable ? vp.yoffset : 540.0f};
    curr_cam.zmap = {ctrl.zscale_enable ? vp.zscale : 1.0f,
                     ctrl.zoffset_enable ? vp.zoffset : 0.0f};
}

bool Ds2Gsr2::EnsurePipelines() {
    if (pipelines_ok) return true;
    if (failed) return false;

    for (const vk::Format fmt : {vk::Format::eR16G16B16A16Sfloat, vk::Format::eR32Sfloat, vk::Format::eR32Uint}) {
        if (!instance.IsFormatSupported(fmt, vk::FormatFeatureFlagBits2::eStorageImage |
                                                 vk::FormatFeatureFlagBits2::eSampledImage)) {
            std::printf("DS2 GSR2: unsupported storage format %s, disabling\n", vk::to_string(fmt).c_str());
            failed = true;
            return false;
        }
    }

    const auto make_sampler = [&](vk::Filter filter) {
        return Check(device.createSamplerUnique({
            .magFilter = filter, .minFilter = filter,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        }));
    };
    nearest = make_sampler(vk::Filter::eNearest);
    linear = make_sampler(vk::Filter::eLinear);

    // 1. ds2_motion.comp (bindings 0..3: texture2D, image2D, texture2D, image2D)
    {
        const std::array bindings{
            vk::DescriptorSetLayoutBinding{0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{2, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        motion_set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()), .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eCompute, 0, sizeof(MotionPush)};
        motion_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1, .pSetLayouts = &*motion_set_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
        }));
        motion_pipeline = CreateCheckedCompute(device, DS2_MOTION_COMP, *motion_layout, "ds2_motion.comp");
    }

    // 2. gsr2_convert.comp (bindings 0..2: combined sampler, 3..4: storage image)
    {
        const std::array bindings{
            vk::DescriptorSetLayoutBinding{0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{4, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        convert_set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()), .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eCompute, 0, sizeof(GsrParams)};
        convert_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1, .pSetLayouts = &*convert_set_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
        }));
        convert_pipeline = CreateCheckedCompute(device, GSR2_CONVERT_COMP, *convert_layout, "gsr2_convert.comp");
    }

    // 3. gsr2_upscale.frag (fs_tri.vert + 2 MRT attachments: RGBA8Unorm + RGBA16F)
    {
        const std::array bindings{
            vk::DescriptorSetLayoutBinding{0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
            vk::DescriptorSetLayoutBinding{1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
            vk::DescriptorSetLayoutBinding{2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
            vk::DescriptorSetLayoutBinding{5, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
        };
        upscale_set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()), .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eFragment, 0, sizeof(GsrParams)};
        upscale_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1, .pSetLayouts = &*upscale_set_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
        }));
        const std::span<const u32> vcode(FS_TRI_VERT);
        const std::span<const u32> fcode(GSR2_UPSCALE_FRAG);
        auto vmod = Check(device.createShaderModuleUnique({.codeSize = vcode.size_bytes(), .pCode = vcode.data()}));
        auto fmod = Check(device.createShaderModuleUnique({.codeSize = fcode.size_bytes(), .pCode = fcode.data()}));
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = *vmod, .pName = "main"},
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = *fmod, .pName = "main"},
        };
        const std::array formats{vk::Format::eR8G8B8A8Unorm, vk::Format::eR16G16B16A16Sfloat};
        const vk::PipelineRenderingCreateInfo rendering{
            .colorAttachmentCount = u32(formats.size()), .pColorAttachmentFormats = formats.data(),
        };
        const vk::PipelineVertexInputStateCreateInfo vi{};
        const vk::PipelineInputAssemblyStateCreateInfo ia{.topology = vk::PrimitiveTopology::eTriangleList};
        const vk::PipelineViewportStateCreateInfo vp{};
        const vk::PipelineRasterizationStateCreateInfo rs{.polygonMode = vk::PolygonMode::eFill,
                                                          .cullMode = vk::CullModeFlagBits::eNone,
                                                          .lineWidth = 1.0f};
        const vk::PipelineMultisampleStateCreateInfo ms{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const std::array blend_att{
            vk::PipelineColorBlendAttachmentState{.colorWriteMask = vk::ColorComponentFlagBits::eR |
                                                                    vk::ColorComponentFlagBits::eG |
                                                                    vk::ColorComponentFlagBits::eB |
                                                                    vk::ColorComponentFlagBits::eA},
            vk::PipelineColorBlendAttachmentState{.colorWriteMask = vk::ColorComponentFlagBits::eR |
                                                                    vk::ColorComponentFlagBits::eG |
                                                                    vk::ColorComponentFlagBits::eB |
                                                                    vk::ColorComponentFlagBits::eA},
        };
        const vk::PipelineColorBlendStateCreateInfo cb{.attachmentCount = u32(blend_att.size()),
                                                       .pAttachments = blend_att.data()};
        const std::array dyn{vk::DynamicState::eViewportWithCount, vk::DynamicState::eScissorWithCount};
        const vk::PipelineDynamicStateCreateInfo ds{.dynamicStateCount = u32(dyn.size()), .pDynamicStates = dyn.data()};
        auto pipe = device.createGraphicsPipelineUnique(VK_NULL_HANDLE, {
            .pNext = &rendering, .stageCount = u32(stages.size()), .pStages = stages.data(),
            .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp,
            .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
            .pDynamicState = &ds, .layout = *upscale_layout,
        });
        if (pipe.result == vk::Result::eSuccess) {
            upscale_pipeline = std::move(pipe.value);
        } else {
            std::printf("DS2 GSR2: fragment upscale pipeline failed (%s)\n", vk::to_string(pipe.result).c_str());
        }
    }

    // 4. Optional debug fragment pipeline
    if (debug_mode) {
        const std::array bindings{
            vk::DescriptorSetLayoutBinding{0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
            vk::DescriptorSetLayoutBinding{1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
            vk::DescriptorSetLayoutBinding{2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
        };
        debug_set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()), .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{vk::ShaderStageFlagBits::eFragment, 0, sizeof(DebugPush)};
        debug_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1, .pSetLayouts = &*debug_set_layout,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &push,
        }));
        const std::span<const u32> vcode(FS_TRI_VERT);
        const std::span<const u32> fcode(DS2_MOTION_DEBUG_FRAG);
        auto vmod = Check(device.createShaderModuleUnique({.codeSize = vcode.size_bytes(), .pCode = vcode.data()}));
        auto fmod = Check(device.createShaderModuleUnique({.codeSize = fcode.size_bytes(), .pCode = fcode.data()}));
        const std::array stages{
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = *vmod, .pName = "main"},
            vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = *fmod, .pName = "main"},
        };
        const vk::Format fmt = vk::Format::eR8G8B8A8Unorm;
        const vk::PipelineRenderingCreateInfo rendering{.colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt};
        const vk::PipelineVertexInputStateCreateInfo vi{};
        const vk::PipelineInputAssemblyStateCreateInfo ia{.topology = vk::PrimitiveTopology::eTriangleList};
        const vk::PipelineViewportStateCreateInfo vp{};
        const vk::PipelineRasterizationStateCreateInfo rs{.polygonMode = vk::PolygonMode::eFill,
                                                          .cullMode = vk::CullModeFlagBits::eNone,
                                                          .lineWidth = 1.0f};
        const vk::PipelineMultisampleStateCreateInfo ms{.rasterizationSamples = vk::SampleCountFlagBits::e1};
        const vk::PipelineColorBlendAttachmentState blend_att{
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
        };
        const vk::PipelineColorBlendStateCreateInfo cb{.attachmentCount = 1, .pAttachments = &blend_att};
        const std::array dyn{vk::DynamicState::eViewportWithCount, vk::DynamicState::eScissorWithCount};
        const vk::PipelineDynamicStateCreateInfo ds{.dynamicStateCount = u32(dyn.size()), .pDynamicStates = dyn.data()};
        auto pipe = device.createGraphicsPipelineUnique(VK_NULL_HANDLE, {
            .pNext = &rendering, .stageCount = u32(stages.size()), .pStages = stages.data(),
            .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp,
            .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
            .pDynamicState = &ds, .layout = *debug_layout,
        });
        if (pipe.result == vk::Result::eSuccess) {
            debug_pipeline = std::move(pipe.value);
        }
    }

    if (!motion_pipeline || !convert_pipeline || !upscale_pipeline) {
        failed = true;
        return false;
    }

    if (profile) {
        query_pool = Check(device.createQueryPoolUnique({
            .queryType = vk::QueryType::eTimestamp, .queryCount = kSlices * kQueries,
        }));
        period_ns = instance.GetPhysicalDevice().getProperties().limits.timestampPeriod;
    }

    pipelines_ok = true;
    return true;
}

void Ds2Gsr2::EnsureImages(u32 rw, u32 rh, u32 ow, u32 oh) {
    if (motion_image && rw == rw_alloc && rh == rh_alloc && ow == ow_alloc && oh == oh_alloc) {
        return;
    }
    if (motion_image) {
        scheduler.Finish();
        motion_view.reset(); motion_image.Destroy();
        for (int i = 0; i < 2; ++i) {
            depth_hist_view[i].reset(); depth_hist[i].Destroy();
            history_view[i].reset(); history_image[i].Destroy();
        }
        mdc_view.reset(); mdc_image.Destroy();
        ycocg_view.reset(); ycocg_image.Destroy();
        debug_prev_view.reset(); debug_prev_image.Destroy();
    }
    const auto make_img = [&](VideoCore::UniqueImage& img, vk::UniqueImageView& view,
                              vk::Format fmt, u32 w, u32 h, vk::ImageUsageFlags usage) {
        img = VideoCore::UniqueImage(device, instance.GetAllocator());
        img.Create({
            .imageType = vk::ImageType::e2D, .format = fmt, .extent = {w, h, 1},
            .mipLevels = 1, .arrayLayers = 1, .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal, .usage = usage,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        view = Check(device.createImageViewUnique({
            .image = vk::Image(img), .viewType = vk::ImageViewType::e2D, .format = fmt,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
        }));
    };
    const auto ss = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
    make_img(motion_image, motion_view, vk::Format::eR16G16B16A16Sfloat, rw, rh, ss);
    make_img(mdc_image, mdc_view, vk::Format::eR16G16B16A16Sfloat, rw, rh, ss);
    make_img(ycocg_image, ycocg_view, vk::Format::eR32Uint, rw, rh, ss);
    for (int i = 0; i < 2; ++i) {
        make_img(depth_hist[i], depth_hist_view[i], vk::Format::eR32Sfloat, rw, rh, ss);
        make_img(history_image[i], history_view[i], vk::Format::eR16G16B16A16Sfloat, ow, oh,
                 vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferDst);
        history_layout[i] = vk::ImageLayout::eUndefined;
    }
    if (debug_mode) {
        make_img(debug_prev_image, debug_prev_view, vk::Format::eR8G8B8A8Unorm, rw, rh,
                 vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
    }
    rw_alloc = rw; rh_alloc = rh; ow_alloc = ow; oh_alloc = oh;
    hist_idx = 0; depth_idx = 0;
    fresh = true; prev_depth_valid = false; prev_debug_valid = false;
    std::printf("DS2 GSR2: allocated %ux%u -> %ux%u (fragment MRT UBWC)\n", rw, rh, ow, oh);
}

vk::ImageView Ds2Gsr2::AttachmentViewFor(vk::Image image, vk::Format format) {
    for (const auto& entry : attach_views) {
        if (entry.image == image && entry.format == format) {
            return *entry.view;
        }
    }
    if (attach_views.size() >= 8) {
        scheduler.Finish();
        attach_views.clear();
    }
    auto view = Check(device.createImageViewUnique({
        .image = image, .viewType = vk::ImageViewType::e2D, .format = format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    const vk::ImageView handle = *view;
    attach_views.push_back({image, format, std::move(view)});
    return handle;
}

void Ds2Gsr2::CollectProfile(u32 slice) {
    if (!prof_recorded[slice]) return;
    std::array<u64, kQueries * 2> data{};
    const auto res = device.getQueryPoolResults(
        *query_pool, slice * kQueries, kQueries, sizeof(data), data.data(), 2 * sizeof(u64),
        vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
    if (res != vk::Result::eSuccess || !data[1] || !data[3] || !data[5] || !data[7]) {
        return;
    }
    prof_recorded[slice] = false;
    sum_motion += double(data[2] - data[0]) * period_ns * 1e-6;
    sum_convert += double(data[4] - data[2]) * period_ns * 1e-6;
    sum_upscale += double(data[6] - data[4]) * period_ns * 1e-6;
    ++prof_samples;
    const auto now = std::chrono::steady_clock::now();
    if (now - prof_window >= std::chrono::seconds(5) && prof_samples) {
        const double m = sum_motion / prof_samples;
        const double c = sum_convert / prof_samples;
        const double u = sum_upscale / prof_samples;
        std::printf("DS2 GSR2 GPU: motion %.3f ms, convert %.3f ms, upscale %.3f ms, total %.3f ms "
                    "(%u frames, %ux%u -> %ux%u)\n",
                    m, c, u, m + c + u, prof_samples, rw_alloc, rh_alloc, ow_alloc, oh_alloc);
        sum_motion = sum_convert = sum_upscale = 0.0;
        prof_samples = 0;
        prof_window = now;
    }
}

bool Ds2Gsr2::RecordUpscale(vk::Image color_image, vk::ImageView color_view, vk::ImageView depth_view,
                            vk::Image native_ldr_image, vk::Format native_ldr_format,
                            u32 rw, u32 rh, u32 ow, u32 oh) {
    if (!Enabled() || !curr_cam.valid || !color_view || !depth_view || !native_ldr_image) {
        return false;
    }
    if (!EnsurePipelines()) {
        return false;
    }
    EnsureImages(rw, rh, ow, oh);
    const vk::ImageView out_view = AttachmentViewFor(native_ldr_image, native_ldr_format);

    // Build relative-position double-precision reprojection matrix:
    //   clip_prev = P_prev * V_prev_rel * inv(P_curr * V_curr_rel) * ndc_curr
    MotionPush mpush{};
    const float sx = float(rw) / 1920.0f;
    const float sy = float(rh) / 1080.0f;
    mpush.viewport = {curr_cam.vp[0] * sx, curr_cam.vp[1] * sx,
                      curr_cam.vp[2] * sy, curr_cam.vp[3] * sy};
    mpush.depth_map = curr_cam.zmap;
    mpush.jitter = jitter;
    mpush.previous_jitter = prev_jitter;
    mpush.size = {rw, rh};
    mpush.tolerance = reject_tol;

    bool reset = fresh || !prev_cam.valid || (last_upscaled_seq + 1 != frame_seq);
    bool camera_still = false;
    if (!reset) {
        const double dx = curr_cam.pos[0] - prev_cam.pos[0];
        const double dy = curr_cam.pos[1] - prev_cam.pos[1];
        const double dz = curr_cam.pos[2] - prev_cam.pos[2];
        const double jump = std::sqrt(dx * dx + dy * dy + dz * dz);
        const bool fov_changed = std::fabs(curr_cam.vfov - prev_cam.vfov) > 0.01f;
        const bool vp_changed = curr_cam.vp != prev_cam.vp || curr_cam.zmap != prev_cam.zmap;
        if (jump > double(reset_dist) || fov_changed || vp_changed) {
            reset = true;
        } else {
            Mat4 v_curr{}, v_prev{};
            for (int r = 0; r < 3; ++r) {
                for (int c = 0; c < 3; ++c) {
                    v_curr[r * 4 + c] = curr_cam.vrot[r * 3 + c];
                    v_prev[r * 4 + c] = prev_cam.vrot[r * 3 + c];
                }
                v_prev[r * 4 + 3] = prev_cam.vrot[r * 3 + 0] * dx +
                                    prev_cam.vrot[r * 3 + 1] * dy +
                                    prev_cam.vrot[r * 3 + 2] * dz;
            }
            v_curr[15] = 1.0;
            v_prev[15] = 1.0;

            const Mat4 vp_curr = Multiply(curr_cam.proj, v_curr);
            const Mat4 vp_prev = Multiply(prev_cam.proj, v_prev);
            Mat4 inv_vp_curr{};
            if (Invert(vp_curr, inv_vp_curr)) {
                const Mat4 reproj = Multiply(vp_prev, inv_vp_curr);
                for (int i = 0; i < 16; ++i) {
                    mpush.reproject[i] = float(reproj[i]);
                }
                mpush.prev_linear = prev_cam.proj_z;
                mpush.flags = 1u | (prev_depth_valid && reject_tol > 0.0f ? 2u : 0u);
                camera_still = (jump < 1e-4) && (curr_cam.vrot == prev_cam.vrot);
            } else {
                reset = true;
            }
        }
    }

    const u32 curr_d = depth_idx;
    const u32 prev_d = 1 - depth_idx;
    const u32 curr_h = hist_idx;
    const u32 prev_h = 1 - hist_idx;
    const bool clear_hist = reset || fresh;
    const vk::ImageLayout curr_h_old = history_layout[curr_h];
    const vk::ImageLayout prev_h_old = history_layout[prev_h];

    GsrParams gparams{};
    gparams.render_size[0] = rw;
    gparams.render_size[1] = rh;
    gparams.display_size[0] = ow;
    gparams.display_size[1] = oh;
    gparams.render_size_rcp[0] = 1.0f / float(rw);
    gparams.render_size_rcp[1] = 1.0f / float(rh);
    gparams.display_size_rcp[0] = 1.0f / float(ow);
    gparams.display_size_rcp[1] = 1.0f / float(oh);
    gparams.jitter[0] = jitter_sign * jitter[0];
    gparams.jitter[1] = jitter_sign * jitter[1];
    gparams.pre_exposure = 1.0f;
    gparams.camera_fov_horizontal = std::tan(curr_cam.vfov * 0.5f) * float(rw) / float(rh);
    gparams.min_lerp_contribution = 0.25f;
    gparams.same_camera = 1u; // always 9-tap kernel (sharper during camera pan)
    gparams.reset = clear_hist ? 1u : 0u;
    gparams.history_filter = history_catmull_rom ? 1u : 0u;
    (void)camera_still;

    const u32 slice = u32(prof_frames % kSlices);
    if (profile) {
        CollectProfile(slice);
        prof_recorded[slice] = true;
        ++prof_frames;
    }

    const u32 gx = (rw + 7) / 8;
    const u32 gy = (rh + 7) / 8;

    scheduler.Record([this, color_image, color_view, depth_view, out_view, rw, rh, ow, oh, gx, gy,
                      mpush, gparams, curr_d, prev_d, curr_h, prev_h, clear_hist,
                      curr_h_old, prev_h_old, slice,
                      had_prev_depth = prev_depth_valid, had_prev_dbg = prev_debug_valid](vk::CommandBuffer cmd) {
        const auto range = vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
        const auto frag = vk::PipelineStageFlagBits2::eFragmentShader;
        const auto color_out = vk::PipelineStageFlagBits2::eColorAttachmentOutput;

        if (profile) {
            cmd.resetQueryPool(*query_pool, slice * kQueries, kQueries);
            cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *query_pool, slice * kQueries + 0);
        }

        // --- Pass 1: ds2_motion.comp ---
        {
            std::array<vk::ImageMemoryBarrier2, 3> b{};
            u32 nb = 0;
            b[nb++] = {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                       .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                       .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                       .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                       .image = vk::Image(motion_image), .subresourceRange = range};
            b[nb++] = {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                       .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                       .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                       .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                       .image = vk::Image(depth_hist[curr_d]), .subresourceRange = range};
            if (!had_prev_depth) {
                b[nb++] = {.srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                           .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                           .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                           .image = vk::Image(depth_hist[prev_d]), .subresourceRange = range};
            } else {
                b[nb++] = {.srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                           .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                           .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eGeneral,
                           .image = vk::Image(depth_hist[prev_d]), .subresourceRange = range};
            }
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = nb, .pImageMemoryBarriers = b.data()});

            const std::array infos{
                vk::DescriptorImageInfo{{}, depth_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *motion_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *depth_hist_view[prev_d], vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *depth_hist_view[curr_d], vk::ImageLayout::eGeneral},
            };
            const std::array writes{
                vk::WriteDescriptorSet{.dstBinding = 0, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &infos[0]},
                vk::WriteDescriptorSet{.dstBinding = 1, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[1]},
                vk::WriteDescriptorSet{.dstBinding = 2, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &infos[2]},
                vk::WriteDescriptorSet{.dstBinding = 3, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[3]},
            };
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *motion_pipeline);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *motion_layout, 0, writes);
            cmd.pushConstants(*motion_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(MotionPush), &mpush);
            cmd.dispatch(gx, gy, 1);
        }

        if (profile) {
            cmd.writeTimestamp2(compute, *query_pool, slice * kQueries + 1);
        }

        // Optional Debug View bypass (DCP_GSR2_DEBUG=1..4)
        if (debug_mode && debug_pipeline) {
            const vk::ImageMemoryBarrier2 mb{
                .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = frag, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eGeneral,
                .image = vk::Image(motion_image), .subresourceRange = range,
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &mb});
            if (!had_prev_dbg) {
                const vk::ImageMemoryBarrier2 pb{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                    .dstStageMask = frag, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = vk::Image(debug_prev_image), .subresourceRange = range,
                };
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &pb});
            }
            const vk::RenderingAttachmentInfo att{
                .imageView = out_view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .loadOp = vk::AttachmentLoadOp::eDontCare, .storeOp = vk::AttachmentStoreOp::eStore,
            };
            cmd.beginRendering({.renderArea = {{0, 0}, {ow, oh}}, .layerCount = 1,
                                .colorAttachmentCount = 1, .pColorAttachments = &att});
            const std::array dinfos{
                vk::DescriptorImageInfo{*nearest, color_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{*nearest, *motion_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{*linear, *debug_prev_view, vk::ImageLayout::eShaderReadOnlyOptimal},
            };
            const std::array dwrites{
                vk::WriteDescriptorSet{.dstBinding = 0, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &dinfos[0]},
                vk::WriteDescriptorSet{.dstBinding = 1, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &dinfos[1]},
                vk::WriteDescriptorSet{.dstBinding = 2, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &dinfos[2]},
            };
            DebugPush dpush{{float(rw), float(rh)}, {1.0f / float(ow), 1.0f / float(oh)},
                            mpush.jitter, mpush.previous_jitter, debug_mode, had_prev_dbg ? 1u : 0u};
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *debug_pipeline);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *debug_layout, 0, dwrites);
            cmd.pushConstants(*debug_layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(DebugPush), &dpush);
            cmd.setViewportWithCount(vk::Viewport{0.f, 0.f, float(ow), float(oh), 0.f, 1.f});
            cmd.setScissorWithCount(vk::Rect2D{{0, 0}, {ow, oh}});
            cmd.draw(3, 1, 0, 0);
            cmd.endRendering();

            // Copy current color_image into debug_prev_image for next frame's reprojection error view.
            const std::array cb_pre{
                vk::ImageMemoryBarrier2{
                    .srcStageMask = frag, .srcAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .newLayout = vk::ImageLayout::eTransferDstOptimal,
                    .image = vk::Image(debug_prev_image), .subresourceRange = range},
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = cb_pre.data()});
            const vk::ImageCopy region{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .extent = {rw, rh, 1},
            };
            cmd.copyImage(color_image, vk::ImageLayout::eGeneral, vk::Image(debug_prev_image),
                          vk::ImageLayout::eTransferDstOptimal, region);
            const vk::ImageMemoryBarrier2 cb_post{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = frag, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = vk::Image(debug_prev_image), .subresourceRange = range,
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &cb_post});
            return;
        }

        // --- Pass 2: gsr2_convert.comp ---
        {
            const std::array b{
                vk::ImageMemoryBarrier2{
                    .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eGeneral,
                    .image = vk::Image(motion_image), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                    .image = vk::Image(mdc_image), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                    .image = vk::Image(ycocg_image), .subresourceRange = range},
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = u32(b.size()), .pImageMemoryBarriers = b.data()});

            const std::array infos{
                vk::DescriptorImageInfo{*nearest, color_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{*nearest, depth_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{*nearest, *motion_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *mdc_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *ycocg_view, vk::ImageLayout::eGeneral},
            };
            const std::array writes{
                vk::WriteDescriptorSet{.dstBinding = 0, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[0]},
                vk::WriteDescriptorSet{.dstBinding = 1, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[1]},
                vk::WriteDescriptorSet{.dstBinding = 2, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[2]},
                vk::WriteDescriptorSet{.dstBinding = 3, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[3]},
                vk::WriteDescriptorSet{.dstBinding = 4, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[4]},
            };
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *convert_pipeline);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *convert_layout, 0, writes);
            cmd.pushConstants(*convert_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(GsrParams), &gparams);
            cmd.dispatch(gx, gy, 1);
        }

        if (profile) {
            cmd.writeTimestamp2(compute, *query_pool, slice * kQueries + 2);
        }

        // --- Pass 3: gsr2_upscale.frag (2 MRT attachments: native LDR + History[curr_h]) ---
        {
            if (clear_hist) {
                const std::array clr_b{
                    vk::ImageMemoryBarrier2{
                        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                        .dstStageMask = vk::PipelineStageFlagBits2::eClear,
                        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                        .oldLayout = vk::ImageLayout::eUndefined,
                        .newLayout = vk::ImageLayout::eTransferDstOptimal,
                        .image = vk::Image(history_image[0]), .subresourceRange = range},
                    vk::ImageMemoryBarrier2{
                        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                        .dstStageMask = vk::PipelineStageFlagBits2::eClear,
                        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                        .oldLayout = vk::ImageLayout::eUndefined,
                        .newLayout = vk::ImageLayout::eTransferDstOptimal,
                        .image = vk::Image(history_image[1]), .subresourceRange = range},
                };
                cmd.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = clr_b.data()});
                const vk::ClearColorValue zero{std::array<float, 4>{}};
                cmd.clearColorImage(vk::Image(history_image[0]), vk::ImageLayout::eTransferDstOptimal, zero, range);
                cmd.clearColorImage(vk::Image(history_image[1]), vk::ImageLayout::eTransferDstOptimal, zero, range);
            }

            const std::array b{
                vk::ImageMemoryBarrier2{
                    .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = frag, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = vk::Image(mdc_image), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = frag, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = vk::Image(ycocg_image), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = clear_hist ? vk::PipelineStageFlagBits2::eClear
                                               : vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = clear_hist ? vk::AccessFlagBits2::eTransferWrite
                                                : (vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite),
                    .dstStageMask = color_out, .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                    .oldLayout = clear_hist ? vk::ImageLayout::eTransferDstOptimal : curr_h_old,
                    .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                    .image = vk::Image(history_image[curr_h]), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = clear_hist ? vk::PipelineStageFlagBits2::eClear : color_out,
                    .srcAccessMask = clear_hist ? vk::AccessFlagBits2::eTransferWrite
                                                : vk::AccessFlagBits2::eColorAttachmentWrite,
                    .dstStageMask = frag, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = clear_hist ? vk::ImageLayout::eTransferDstOptimal : prev_h_old,
                    .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = vk::Image(history_image[prev_h]), .subresourceRange = range},
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = u32(b.size()), .pImageMemoryBarriers = b.data()});

            const std::array atts{
                vk::RenderingAttachmentInfo{
                    .imageView = out_view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                    .loadOp = vk::AttachmentLoadOp::eDontCare, .storeOp = vk::AttachmentStoreOp::eStore,
                },
                vk::RenderingAttachmentInfo{
                    .imageView = *history_view[curr_h], .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                    .loadOp = vk::AttachmentLoadOp::eDontCare, .storeOp = vk::AttachmentStoreOp::eStore,
                },
            };
            cmd.beginRendering({
                .renderArea = {{0, 0}, {ow, oh}}, .layerCount = 1,
                .colorAttachmentCount = u32(atts.size()), .pColorAttachments = atts.data(),
            });

            const std::array infos{
                vk::DescriptorImageInfo{*linear, *history_view[prev_h], vk::ImageLayout::eShaderReadOnlyOptimal},
                vk::DescriptorImageInfo{*linear, *mdc_view, vk::ImageLayout::eShaderReadOnlyOptimal},
                vk::DescriptorImageInfo{*nearest, *ycocg_view, vk::ImageLayout::eShaderReadOnlyOptimal},
                vk::DescriptorImageInfo{*linear, color_view, vk::ImageLayout::eGeneral},
            };
            const std::array writes{
                vk::WriteDescriptorSet{.dstBinding = 0, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[0]},
                vk::WriteDescriptorSet{.dstBinding = 1, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[1]},
                vk::WriteDescriptorSet{.dstBinding = 2, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[2]},
                vk::WriteDescriptorSet{.dstBinding = 5, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = &infos[3]},
            };
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *upscale_pipeline);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *upscale_layout, 0, writes);
            cmd.pushConstants(*upscale_layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(GsrParams), &gparams);
            cmd.setViewportWithCount(vk::Viewport{0.f, 0.f, float(ow), float(oh), 0.f, 1.f});
            cmd.setScissorWithCount(vk::Rect2D{{0, 0}, {ow, oh}});
            cmd.draw(3, 1, 0, 0);
            cmd.endRendering();
        }

        if (profile) {
            cmd.writeTimestamp2(color_out, *query_pool, slice * kQueries + 3);
        }
    });
    scheduler.GetDynamicState().Invalidate();

    history_layout[curr_h] = vk::ImageLayout::eColorAttachmentOptimal;
    history_layout[prev_h] = vk::ImageLayout::eShaderReadOnlyOptimal;
    hist_idx = prev_h;
    depth_idx = prev_d;
    prev_depth_valid = true;
    if (debug_mode) {
        prev_debug_valid = true;
    }
    fresh = false;
    last_upscaled_seq = frame_seq;
    return true;
}

void Ds2Gsr2::EndFrame(bool upscaled, u32 render_width) {
    ++frame_seq;
    if (curr_cam.valid) {
        prev_cam = curr_cam;
    } else {
        prev_cam.valid = false;
        prev_depth_valid = false;
    }
    curr_cam = {};

    prev_jitter = jitter;
    const bool want_jitter = Enabled() && jitter_allowed && upscaled && !debug_mode;
    const u32 phases = JitterPhasesFor(render_width, 1920);
    if (want_jitter) {
        if (!jitter_on || phases != jitter_phases) {
            jitter_index = 0;
        }
        jitter_index = (jitter_index % phases) + 1;
        jitter = {Halton(jitter_index, 2) - 0.5f, Halton(jitter_index, 3) - 0.5f};
    } else {
        jitter = {};
    }
    if (want_jitter != jitter_on) {
        std::printf("DS2 GSR2: jitter %s (%u phases for %u px)\n", want_jitter ? "ON" : "OFF",
                    phases, render_width);
    }
    jitter_on = want_jitter;
    jitter_phases = phases;
}

} // namespace Vulkan
