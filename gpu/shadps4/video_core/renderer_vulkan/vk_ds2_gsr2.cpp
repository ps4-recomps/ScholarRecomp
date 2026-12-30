// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_ds2_gsr2.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>

#include <ffx_vk_portable.h>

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
        std::printf("DS2 Temporal: shader module %s failed (%s)\n", name, vk::to_string(mod.result).c_str());
        return {};
    }
    auto pipe = device.createComputePipelineUnique(
        {}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = *mod.value, .pName = "main"},
             .layout = layout});
    if (pipe.result != vk::Result::eSuccess) {
        std::printf("DS2 Temporal: compute pipeline %s failed (%s)\n", name, vk::to_string(pipe.result).c_str());
        return {};
    }
    return std::move(pipe.value);
}

FfxVkPortableImage DescribeFfxImage(vk::Image image, vk::Format format, u32 width, u32 height,
                                    vk::ImageUsageFlags usage, vk::ImageAspectFlags aspect,
                                    FfxVkPortableResourceState state) {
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

} // namespace

Ds2Gsr2::Ds2Gsr2(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_}, device{instance_.GetDevice()} {
    const char* d = std::getenv("DCP_GSR2_DEBUG");
    if (!d || !d[0]) d = std::getenv("DCP_FSR3_DEBUG");
    if (d && d[0] >= '1' && d[0] <= '4') {
        debug_mode = u32(d[0] - '0');
    }
    const char* p = std::getenv("DCP_GSR2_PROFILE");
    if (!p || !p[0]) p = std::getenv("DCP_FSR3_PROFILE");
    if (p && p[0] == '1') {
        profile = true;
    }
    if (const char* dg = std::getenv("DCP_GSR2_DIAG"); dg && dg[0] == '1') {
        diag = true;
    }
    if (const char* sc = std::getenv("DCP_GSR2_SCAN_CB"); sc && sc[0] == '1') {
        scan_cb = true;
    }
    if (const char* j = std::getenv("DCP_GSR2_JITTER"); j && j[0] == '0') {
        jitter_allowed = false;
    }
    if (const char* ss = std::getenv("DCP_GSR2_STILL_SETTLE"); ss && ss[0] == '0') {
        still_settle = false;
    }
    if (const char* pd = std::getenv("DCP_GSR2_PATCH_DEFERRED"); pd && pd[0]) {
        patch_deferred_mode = std::atoi(pd);
    }
    if (const char* js = std::getenv("DCP_GSR2_JITTER_SIGN"); js && js[0]) {
        float sx = 1.0f, sy = 1.0f;
        const int n = std::sscanf(js, "%f,%f", &sx, &sy);
        if (n == 1) {
            jitter_sign_x = sx;
            jitter_sign_y = sx;
        } else if (n == 2) {
            jitter_sign_x = sx;
            jitter_sign_y = sy;
        }
    }
    if (const char* r = std::getenv("DCP_GSR2_REJECT"); r && r[0]) {
        reject_tol = std::clamp(float(std::atof(r)), 0.0f, 10.0f);
    }
    if (const char* rc = std::getenv("DCP_REACTIVE"); rc && rc[0]) {
        reactive_scale = std::clamp(float(std::atof(rc)), 0.0f, 2.0f);
    }
    if (const char* h = std::getenv("DCP_GSR2_HISTORY");
        h && (std::strcmp(h, "bilinear") == 0 || std::strcmp(h, "0") == 0)) {
        history_catmull_rom = false;
    }
    const Mode m = ActiveMode();
    if (m != Mode::Off) {
        std::printf("DS2 Temporal: %s active (reject=%.3f, reactive=%.2f, jitter=%s%s)\n",
                    m == Mode::Fsr3 ? "AMD FSR 3.1" : "Snapdragon GSR 2",
                    double(reject_tol), double(reactive_scale),
                    jitter_allowed ? "auto" : "off",
                    debug_mode ? ", DEBUG VIEW" : "");
    }
}

Ds2Gsr2::Mode Ds2Gsr2::ActiveMode() const noexcept {
    if (failed) return Mode::Off;
    const int u = DcpSettings::Get().upscaler.load(std::memory_order_relaxed);
    if (u == DcpGraphics::UpscalerGsr2) return Mode::Gsr2;
    if (u == DcpGraphics::UpscalerFsr3) return fsr3_failed ? Mode::Off : Mode::Fsr3;
    return Mode::Off;
}

Ds2Gsr2::~Ds2Gsr2() {
    if (motion_image || history_image[0] || fsr3_ctx) {
        scheduler.Finish();
    }
    if (fsr3_ctx) {
        ffxVkPortableUpscaleContextDestroy(fsr3_ctx);
        fsr3_ctx = nullptr;
    }
}

void Ds2Gsr2::OnVertexConstants(const float* d, bool from_ring, bool is_scene_depth,
                                u32 mrt_count, u32 num_indices) {
    if (!d) {
        return;
    }
    if (curr_cam.valid && (!diag || diag_frames >= 25)) {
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
    // Reject skybox / infinite-Z projections where P[2][3] == 0 (near == 0): rows 2 and 3 of P
    // are both (0, 0, 1, 0), making P*V singular and triggering a history reset every frame.
    if (!(d[10] > 0.5f && d[10] < 2.0f && d[11] < -1e-3f)) {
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
    if (diag && diag_frames < 25) {
        const bool same_as_curr = curr_cam.valid &&
            std::fabs(curr_cam.proj[0] - double(d[0])) < 1e-4 &&
            std::fabs(curr_cam.proj[5] - double(d[5])) < 1e-4 &&
            std::fabs(curr_cam.proj[10] - double(d[10])) < 1e-4 &&
            std::fabs(curr_cam.proj[11] - double(d[11])) < 1e-4 &&
            std::fabs(curr_cam.pos[0] - double(d[28])) < 1e-3 &&
            std::fabs(curr_cam.pos[1] - double(d[29])) < 1e-3 &&
            std::fabs(curr_cam.pos[2] - double(d[30])) < 1e-3;
        if (!same_as_curr && diag_cams_this_frame < 12) {
            ++diag_cams_this_frame;
            const double near_p = -double(d[11]) / double(d[10]);
            const double far_p = (double(d[10]) > 1.00001) ? -double(d[11]) / (double(d[10]) - 1.0) : 99999.0;
            std::printf("DS2 DIAG f=%llu cam#%u ring=%d sd=%d mrt=%u idx=%u fx=%.3f fy=%.3f near=%.3f far=%.1f pos=(%.2f,%.2f,%.2f)\n",
                        static_cast<unsigned long long>(frame_seq), diag_cams_this_frame,
                        int(from_ring), int(is_scene_depth), mrt_count, num_indices,
                        double(d[0]), double(d[5]), near_p, far_p,
                        double(d[28]), double(d[29]), double(d[30]));
        }
    }
    if (curr_cam.valid) {
        return;
    }
    // Only lock onto draws targeting the main scene depth buffer (avoiding reflection,
    // cubemap, shadow, or character-preview cameras that share the 320-byte CB layout).
    if (!is_scene_depth) {
        return;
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

bool Ds2Gsr2::PatchFragmentConstants(float* d, u64 size_bytes, u32 render_w, u32 render_h) {
    if (patch_deferred_mode == 0 || !JitterOn() || !curr_cam.valid || !d || size_bytes != 1024 ||
        !render_w || !render_h) {
        return false;
    }
    // Viewport jitter (+jx right, +jy down in render pixels) shifts NDC by:
    //   dx_ndc = +2 * jx / render_w   (vp.xscale > 0)
    //   dy_ndc = -2 * jy / render_h   (vp.yscale < 0)
    // Un-jittering NDC before inv(P) / inv(VP) multiplies on the right by inv(J):
    //   M' = M * inv(J)  =>  row-major col 3: M[r*4+3] -= dx*M[r*4+0] + dy*M[r*4+1]
    //                        col-major row 3: M[12+c]  -= dx*M[0+c]   + dy*M[4+c]
    const float sx = float(render_w) / 1920.0f;
    const float sy = float(render_h) / 1080.0f;
    const float xscale = curr_cam.vp[0] * sx;
    const float yscale = curr_cam.vp[2] * sy;
    if (std::fabs(xscale) < 1.0f || std::fabs(yscale) < 1.0f) {
        return false;
    }
    float dx = jitter[0] / xscale;
    float dy = jitter[1] / yscale;
    if (patch_deferred_mode == -1) {
        dx = -dx;
        dy = -dy;
    } else if (patch_deferred_mode == 2) {
        dy = -dy;
    } else if (patch_deferred_mode == -2) {
        dx = -dx;
    }
    if (dx == 0.0f && dy == 0.0f) {
        return false;
    }

    const float inv_fx = float(1.0 / curr_cam.proj[0]);
    const float inv_fy = float(1.0 / curr_cam.proj[5]);
    const auto near_f = [](float a, float b, float eps = 1e-3f) {
        return std::fabs(a - b) <= eps * std::max(1.0f, std::fabs(b));
    };
    const auto patch_row_major = [&](float* m) {
        for (int r = 0; r < 4; ++r) {
            m[r * 4 + 3] -= dx * m[r * 4 + 0] + dy * m[r * 4 + 1];
        }
    };
    const auto patch_col_major = [&](float* m) {
        for (int c = 0; c < 4; ++c) {
            m[12 + c] -= dx * m[0 + c] + dy * m[4 + c];
        }
    };

    bool patched = false;
    // 1. Check invProj at byte offset 304 (float index 76) and byte offset 0 (float index 0).
    for (const u32 base : {76u, 0u}) {
        float* m = d + base;
        if (near_f(m[0], inv_fx) && near_f(m[5], inv_fy)) {
            if (std::fabs(m[11] - 1.0f) < 0.05f) {
                patch_row_major(m);
                patched = true;
            } else if (std::fabs(m[14] - 1.0f) < 0.05f) {
                patch_col_major(m);
                patched = true;
            }
        }
    }
    // 2. Check invVP at byte offset 0 (float index 0) if offset 0 was not invProj.
    if (!patched || !(near_f(d[0], inv_fx) && near_f(d[5], inv_fy))) {
        Mat4 v_rot{};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                v_rot[r * 4 + c] = curr_cam.vrot[r * 3 + c];
            }
        }
        v_rot[15] = 1.0;
        Mat4 inv_vp{};
        if (Invert(Multiply(curr_cam.proj, v_rot), inv_vp)) {
            if (near_f(d[0], float(inv_vp[0]), 2e-3f) && near_f(d[1], float(inv_vp[1]), 2e-3f) &&
                near_f(d[4], float(inv_vp[4]), 2e-3f) && near_f(d[5], float(inv_vp[5]), 2e-3f)) {
                patch_row_major(d);
                patched = true;
            } else if (near_f(d[0], float(inv_vp[0]), 2e-3f) && near_f(d[1], float(inv_vp[4]), 2e-3f) &&
                       near_f(d[4], float(inv_vp[1]), 2e-3f) && near_f(d[5], float(inv_vp[5]), 2e-3f)) {
                patch_col_major(d);
                patched = true;
            }
        }
    }

    if (patched) {
        static bool logged_patch = false;
        if (!logged_patch) {
            logged_patch = true;
            std::printf("DS2 Temporal: deferred invProj/invVP jitter patch active (dx=%.5f dy=%.5f)\n",
                        double(dx), double(dy));
        }
    }
    return patched;
}

void Ds2Gsr2::ScanFragmentConstants(u64 ps_hash, u32 buf_idx, const float* d, u64 size_bytes) {
    if (!scan_cb || scan_cb_done || !curr_cam.valid || !d || size_bytes < 16 || size_bytes > 4096) {
        return;
    }
    const u32 n = u32(size_bytes / 4);
    const float fx = float(curr_cam.proj[0]);
    const float fy = float(curr_cam.proj[5]);
    const float inv_fx = 1.0f / fx;
    const float inv_fy = 1.0f / fy;
    const float px = float(curr_cam.pos[0]);
    const float py = float(curr_cam.pos[1]);
    const float pz = float(curr_cam.pos[2]);

    // Compute world-space View (with translation -R*pos) and inv(Proj * View)
    Mat4 v_world{};
    for (int r = 0; r < 3; ++r) {
        double t = 0.0;
        for (int c = 0; c < 3; ++c) {
            v_world[r * 4 + c] = curr_cam.vrot[r * 3 + c];
            t -= curr_cam.vrot[r * 3 + c] * curr_cam.pos[c];
        }
        v_world[r * 4 + 3] = t;
    }
    v_world[15] = 1.0;
    const Mat4 vp = Multiply(curr_cam.proj, v_world);
    Mat4 inv_vp{};
    const bool has_inv_vp = Invert(vp, inv_vp);

    static u32 logged_hits = 0;
    if (logged_hits >= 120) return;

    const auto near_f = [](float a, float b, float eps = 1e-3f) {
        return std::fabs(a - b) <= eps * std::max(1.0f, std::fabs(b));
    };

    for (u32 i = 0; i + 3 < n; ++i) {
        // 1. Check invProj diagonal (1/fx at i, 1/fy at i+5) or compact (1/fx, 1/fy)
        if (i + 5 < n && near_f(d[i], inv_fx) && near_f(d[i + 5], inv_fy)) {
            ++logged_hits;
            std::printf("DS2 SCAN ps=%#llx cb=%u sz=%llu off=%u INV_PROJ (%.4f, %.4f)\n",
                        static_cast<unsigned long long>(ps_hash), buf_idx,
                        static_cast<unsigned long long>(size_bytes), i * 4, double(d[i]), double(d[i + 5]));
        } else if (near_f(std::fabs(d[i]), inv_fx) && near_f(std::fabs(d[i + 1]), inv_fy)) {
            ++logged_hits;
            std::printf("DS2 SCAN ps=%#llx cb=%u sz=%llu off=%u INV_FXY_VEC (%.4f, %.4f, %.4f, %.4f)\n",
                        static_cast<unsigned long long>(ps_hash), buf_idx,
                        static_cast<unsigned long long>(size_bytes), i * 4,
                        double(d[i]), double(d[i + 1]), double(d[i + 2]), double(d[i + 3]));
        }
        // 2. Check Proj diagonal (fx at i, fy at i+5)
        if (i + 5 < n && near_f(d[i], fx) && near_f(d[i + 5], fy)) {
            ++logged_hits;
            std::printf("DS2 SCAN ps=%#llx cb=%u sz=%llu off=%u PROJ (%.4f, %.4f)\n",
                        static_cast<unsigned long long>(ps_hash), buf_idx,
                        static_cast<unsigned long long>(size_bytes), i * 4, double(d[i]), double(d[i + 5]));
        }
        // 3. Check invVP (row-major or col-major)
        if (has_inv_vp && i + 15 < n) {
            if (near_f(d[i + 0], float(inv_vp[0]), 2e-3f) && near_f(d[i + 1], float(inv_vp[1]), 2e-3f) &&
                near_f(d[i + 4], float(inv_vp[4]), 2e-3f) && near_f(d[i + 5], float(inv_vp[5]), 2e-3f)) {
                ++logged_hits;
                std::printf("DS2 SCAN ps=%#llx cb=%u sz=%llu off=%u INV_VP_ROW (t=%.2f,%.2f,%.2f)\n",
                            static_cast<unsigned long long>(ps_hash), buf_idx,
                            static_cast<unsigned long long>(size_bytes), i * 4,
                            double(d[i + 3]), double(d[i + 7]), double(d[i + 11]));
            } else if (near_f(d[i + 0], float(inv_vp[0]), 2e-3f) && near_f(d[i + 1], float(inv_vp[4]), 2e-3f) &&
                       near_f(d[i + 4], float(inv_vp[1]), 2e-3f) && near_f(d[i + 5], float(inv_vp[5]), 2e-3f)) {
                ++logged_hits;
                std::printf("DS2 SCAN ps=%#llx cb=%u sz=%llu off=%u INV_VP_COL (t=%.2f,%.2f,%.2f)\n",
                            static_cast<unsigned long long>(ps_hash), buf_idx,
                            static_cast<unsigned long long>(size_bytes), i * 4,
                            double(d[i + 12]), double(d[i + 13]), double(d[i + 14]));
            }
        }
        // 4. Check camera position
        if (near_f(d[i], px, 1e-2f) && near_f(d[i + 1], py, 1e-2f) && near_f(d[i + 2], pz, 1e-2f)) {
            ++logged_hits;
            std::printf("DS2 SCAN ps=%#llx cb=%u sz=%llu off=%u CAM_POS (%.2f,%.2f,%.2f)\n",
                        static_cast<unsigned long long>(ps_hash), buf_idx,
                        static_cast<unsigned long long>(size_bytes), i * 4,
                        double(d[i]), double(d[i + 1]), double(d[i + 2]));
        }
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

    for (const vk::Format fmt : {vk::Format::eR16G16B16A16Sfloat, vk::Format::eR32Sfloat,
                                 vk::Format::eR32Uint, vk::Format::eR8G8B8A8Unorm, vk::Format::eR8Unorm}) {
        if (!instance.IsFormatSupported(fmt, vk::FormatFeatureFlagBits2::eStorageImage |
                                                 vk::FormatFeatureFlagBits2::eSampledImage)) {
            std::printf("DS2 Temporal: unsupported storage format %s, disabling\n", vk::to_string(fmt).c_str());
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

    // 1. ds2_motion.comp (bindings 0..7: depth, motion, prev_depth, depth_out, color, prev_color, color_out, reactive)
    {
        const std::array bindings{
            vk::DescriptorSetLayoutBinding{0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{2, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{3, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{4, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{5, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{6, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            vk::DescriptorSetLayoutBinding{7, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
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

bool Ds2Gsr2::EnsureFsr3(u32 ow, u32 oh) {
    if (fsr3_ctx && ow <= fsr3_max_w && oh <= fsr3_max_h) {
        return true;
    }
    if (fsr3_failed) {
        return false;
    }
    if (!instance.GetPhysicalDevice().getFeatures().shaderStorageImageWriteWithoutFormat) {
        std::printf("DS2 FSR3: device lacks shaderStorageImageWriteWithoutFormat, disabling FSR 3.1\n");
        fsr3_failed = true;
        return false;
    }
    if (fsr3_ctx) {
        scheduler.Finish();
        ffxVkPortableUpscaleContextDestroy(fsr3_ctx);
        fsr3_ctx = nullptr;
    }
    FfxVkPortableDeviceInfo device_info{};
    device_info.structSize = sizeof(device_info);
    device_info.instance = instance.GetInstance();
    device_info.physicalDevice = instance.GetPhysicalDevice();
    device_info.device = device;
    device_info.getDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    device_info.queue = instance.GetGraphicsQueue();
    device_info.queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex();
    device_info.shaderFloat16Enabled = instance.IsShaderFloat16Supported() ? VK_TRUE : VK_FALSE;
    device_info.subgroupSizeControlEnabled = instance.IsSubgroupSize64Supported() ? VK_TRUE : VK_FALSE;
    device_info.synchronization2Enabled = VK_TRUE;
    device_info.shaderStorageImageWriteWithoutFormatEnabled = VK_TRUE;

    FfxVkPortableUpscaleCreateInfo create_info{};
    create_info.structSize = sizeof(create_info);
    // DS2 LDR tonemapped color, Forward-Z finite depth (0 near, 1 far), live dynamic resolution.
    create_info.flags = FFX_VK_PORTABLE_CONTEXT_DYNAMIC_RESOLUTION;
    create_info.maxRenderSize = {ow, oh};
    create_info.maxOutputSize = {ow, oh};
    if (const u64 issues = ffxVkPortableValidateUpscaleCreateInfo(&create_info)) {
        std::printf("DS2 FSR3: create info rejected (%#llx), disabling FSR 3.1\n",
                    static_cast<unsigned long long>(issues));
        fsr3_failed = true;
        return false;
    }
    auto res = ffxVkPortableUpscaleContextCreate(&device_info, &create_info, &fsr3_ctx);
    if (res != FFX_VK_PORTABLE_OK || !fsr3_ctx) {
        std::printf("DS2 FSR3: context creation failed (%d) with fp16=%d wave64=%d, retrying safe fallback...\n",
                    int(res), int(device_info.shaderFloat16Enabled), int(device_info.subgroupSizeControlEnabled));
        device_info.shaderFloat16Enabled = VK_FALSE;
        device_info.subgroupSizeControlEnabled = VK_FALSE;
        create_info.flags |= FFX_VK_PORTABLE_CONTEXT_DEBUG_CHECKING;
        res = ffxVkPortableUpscaleContextCreate(&device_info, &create_info, &fsr3_ctx);
    }
    if (res != FFX_VK_PORTABLE_OK || !fsr3_ctx) {
        std::printf("DS2 FSR3: context creation failed (%d), disabling FSR 3.1\n", int(res));
        fsr3_ctx = nullptr;
        fsr3_failed = true;
        return false;
    }
    fsr3_max_w = ow;
    fsr3_max_h = oh;
    FfxVkPortableMemoryUsage usage{};
    usage.structSize = sizeof(usage);
    ffxVkPortableUpscaleContextGetMemoryUsage(fsr3_ctx, &usage);
    std::printf("DS2 FSR3: context ready %ux%u (%.1f MB, fp16=%d, wave64=%d, reactive=%.2f)\n",
                ow, oh, double(usage.totalUsageInBytes) / 1e6,
                int(device_info.shaderFloat16Enabled), int(device_info.subgroupSizeControlEnabled),
                double(reactive_scale));
    return true;
}

void Ds2Gsr2::EnsureImages(u32 rw, u32 rh, u32 ow, u32 oh, bool need_fsr3) {
    const bool size_match = motion_image && rw == rw_alloc && rh == rh_alloc && ow == ow_alloc && oh == oh_alloc;
    if (size_match && (!need_fsr3 || fsr3_output_image)) {
        return;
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
    if (size_match && need_fsr3 && !fsr3_output_image) {
        make_img(fsr3_output_image, fsr3_output_view, vk::Format::eR8G8B8A8Unorm, ow, oh,
                 vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferSrc);
        return;
    }
    if (motion_image) {
        scheduler.Finish();
        motion_view.reset(); motion_image.Destroy();
        reactive_view.reset(); reactive_image.Destroy();
        for (int i = 0; i < 2; ++i) {
            depth_hist_view[i].reset(); depth_hist[i].Destroy();
            color_hist_view[i].reset(); color_hist[i].Destroy();
            history_view[i].reset(); history_image[i].Destroy();
        }
        mdc_view.reset(); mdc_image.Destroy();
        ycocg_view.reset(); ycocg_image.Destroy();
        fsr3_output_view.reset(); fsr3_output_image.Destroy();
    }
    const auto ss = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
    make_img(motion_image, motion_view, vk::Format::eR16G16B16A16Sfloat, rw, rh, ss);
    make_img(reactive_image, reactive_view, vk::Format::eR8Unorm, rw, rh, ss);
    make_img(mdc_image, mdc_view, vk::Format::eR16G16B16A16Sfloat, rw, rh, ss);
    make_img(ycocg_image, ycocg_view, vk::Format::eR32Uint, rw, rh, ss);
    for (int i = 0; i < 2; ++i) {
        make_img(depth_hist[i], depth_hist_view[i], vk::Format::eR32Sfloat, rw, rh, ss);
        make_img(color_hist[i], color_hist_view[i], vk::Format::eR8G8B8A8Unorm, rw, rh, ss);
        make_img(history_image[i], history_view[i], vk::Format::eR16G16B16A16Sfloat, ow, oh,
                 vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferDst);
        history_layout[i] = vk::ImageLayout::eUndefined;
    }
    if (need_fsr3) {
        make_img(fsr3_output_image, fsr3_output_view, vk::Format::eR8G8B8A8Unorm, ow, oh,
                 vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferSrc);
    }
    rw_alloc = rw; rh_alloc = rh; ow_alloc = ow; oh_alloc = oh;
    hist_idx = 0; depth_idx = 0;
    fresh = true; prev_depth_valid = false; prev_color_valid = false;
    std::printf("DS2 Temporal: allocated %ux%u -> %ux%u (%s)\n", rw, rh, ow, oh,
                need_fsr3 ? "FSR 3.1 + reactive" : "GSR 2 MRT UBWC + reactive");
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
        const bool is_fsr3 = (last_mode == Mode::Fsr3);
        std::printf("DS2 %s GPU: motion %.3f ms, %s %.3f ms, %s %.3f ms, total %.3f ms "
                    "(%u frames, %ux%u -> %ux%u)\n",
                    is_fsr3 ? "FSR3" : "GSR2", m,
                    is_fsr3 ? "fsr3" : "convert", c,
                    is_fsr3 ? "copy" : "upscale", u, m + c + u,
                    prof_samples, rw_alloc, rh_alloc, ow_alloc, oh_alloc);
        sum_motion = sum_convert = sum_upscale = 0.0;
        prof_samples = 0;
        prof_window = now;
    }
}

bool Ds2Gsr2::RecordUpscale(vk::Image color_image, vk::ImageView color_view, vk::ImageUsageFlags color_usage,
                            vk::ImageView depth_view, vk::Image native_ldr_image, vk::Format native_ldr_format,
                            u32 rw, u32 rh, u32 ow, u32 oh) {
    const Mode mode = ActiveMode();
    if (mode == Mode::Off || !curr_cam.valid || !color_view || !depth_view || !native_ldr_image) {
        return false;
    }
    if (!EnsurePipelines()) {
        return false;
    }
    const bool use_fsr3 = (mode == Mode::Fsr3);
    if (use_fsr3 && !EnsureFsr3(ow, oh)) {
        return false;
    }
    EnsureImages(rw, rh, ow, oh, use_fsr3);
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
    const u32 reactive_q = u32(std::lround(std::clamp(reactive_scale, 0.0f, 2.0f) * 127.0f)) & 0xFFu;

    const bool seq_gap = (last_upscaled_seq + 1 != frame_seq);
    const bool mode_chg = (last_mode != mode);
    bool reset = fresh || !prev_cam.valid || seq_gap || mode_chg;
    const char* reset_why = fresh ? "fresh" : !prev_cam.valid ? "no_prev" : seq_gap ? "seq_gap" : mode_chg ? "mode" : "";
    bool camera_still = false;
    double dbg_jump = 0.0;
    if (!reset) {
        const double dx = curr_cam.pos[0] - prev_cam.pos[0];
        const double dy = curr_cam.pos[1] - prev_cam.pos[1];
        const double dz = curr_cam.pos[2] - prev_cam.pos[2];
        const double jump = std::sqrt(dx * dx + dy * dy + dz * dz);
        dbg_jump = jump;
        const bool fov_changed = std::fabs(curr_cam.vfov - prev_cam.vfov) > 0.01f;
        const bool vp_changed = curr_cam.vp != prev_cam.vp || curr_cam.zmap != prev_cam.zmap;
        if (jump > double(reset_dist) || fov_changed || vp_changed) {
            reset = true;
            reset_why = (jump > double(reset_dist)) ? "jump" : fov_changed ? "fov" : "vp";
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
                mpush.flags = 1u |
                              (prev_depth_valid && reject_tol > 0.0f ? 2u : 0u) |
                              (prev_color_valid && reactive_q > 0u ? 4u : 0u) |
                              (reactive_q << 8u);
                double max_rot_diff = 0.0;
                for (int i = 0; i < 9; ++i) {
                    max_rot_diff = std::max(max_rot_diff, std::fabs(curr_cam.vrot[i] - prev_cam.vrot[i]));
                }
                camera_still = (jump < 1e-3) && (max_rot_diff < 1e-4);
            } else {
                reset = true;
                reset_why = "invert";
            }
        }
    }
    if (reset) {
        ++diag_resets;
        diag_last_reset_why = reset_why;
        if (diag) {
            static u64 reset_count = 0;
            ++reset_count;
            if (reset_count <= 10 || (reset_count % 30) == 0) {
                std::printf("DS2 Temporal RESET #%llu (%s): f=%llu last=%llu jump=%.3f vfov=%.2f/%.2f vp=(%.1f,%.1f,%.1f,%.1f) z=(%.2f,%.2f)\n",
                            static_cast<unsigned long long>(reset_count), reset_why,
                            static_cast<unsigned long long>(frame_seq),
                            static_cast<unsigned long long>(last_upscaled_seq),
                            dbg_jump, double(curr_cam.vfov), double(prev_cam.vfov),
                            double(curr_cam.vp[0]), double(curr_cam.vp[1]),
                            double(curr_cam.vp[2]), double(curr_cam.vp[3]),
                            double(curr_cam.zmap[0]), double(curr_cam.zmap[1]));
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
    gparams.jitter[0] = jitter_sign_x * jitter[0];
    gparams.jitter[1] = jitter_sign_y * jitter[1];
    gparams.pre_exposure = 1.0f;
    gparams.camera_fov_horizontal = std::tan(curr_cam.vfov * 0.5f) * float(rw) / float(rh);
    gparams.min_lerp_contribution = 0.25f;
    gparams.same_camera = 1u; // always 9-tap kernel (sharper during camera pan)
    gparams.reset = clear_hist ? 1u : 0u;
    gparams.history_filter = history_catmull_rom ? 1u : 0u;
    last_camera_still = camera_still && !reset;

    // Prepare AMD FSR 3.1 dispatch description when Mode::Fsr3 is active.
    FfxVkPortableUpscaleDispatchInfo fsr_info{};
    if (use_fsr3 && !debug_mode) {
        const auto now = std::chrono::steady_clock::now();
        float frame_ms = std::chrono::duration<float, std::milli>(now - last_fsr3_time).count();
        if (frame_ms <= 0.0f || frame_ms > 200.0f) frame_ms = 16.67f;
        last_fsr3_time = now;

        const double p22 = curr_cam.proj[10];
        const double p23 = curr_cam.proj[11];
        float near_plane = (p22 > 1e-6 && p23 < 0.0) ? float(-p23 / p22) : 0.1f;
        float far_plane = (p22 > 1.00001 && p23 < 0.0) ? float(-p23 / (p22 - 1.0)) : 10000.0f;
        near_plane = std::max(near_plane, 0.01f);
        far_plane = std::max(far_plane, near_plane + 1.0f);
        const float vfov = std::clamp(curr_cam.vfov, 0.05f, 3.0f);

        const auto ss = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
        fsr_info.structSize = sizeof(fsr_info);
        fsr_info.color = DescribeFfxImage(color_image, native_ldr_format, rw, rh,
                                          color_usage | vk::ImageUsageFlagBits::eSampled,
                                          vk::ImageAspectFlagBits::eColor,
                                          FFX_VK_PORTABLE_RESOURCE_STATE_COMPUTE_READ);
        fsr_info.depth = DescribeFfxImage(vk::Image(depth_hist[curr_d]), vk::Format::eR32Sfloat, rw, rh, ss,
                                          vk::ImageAspectFlagBits::eColor,
                                          FFX_VK_PORTABLE_RESOURCE_STATE_COMPUTE_READ);
        fsr_info.motionVectors = DescribeFfxImage(vk::Image(motion_image), vk::Format::eR16G16B16A16Sfloat,
                                                  rw, rh, ss, vk::ImageAspectFlagBits::eColor,
                                                  FFX_VK_PORTABLE_RESOURCE_STATE_COMPUTE_READ);
        fsr_info.exposure.structSize = sizeof(fsr_info.exposure);
        fsr_info.reactiveMask.structSize = sizeof(fsr_info.reactiveMask);
        if (reactive_q > 0u || reject_tol > 0.0f) {
            fsr_info.reactiveMask = DescribeFfxImage(vk::Image(reactive_image), vk::Format::eR8Unorm,
                                                     rw, rh, ss, vk::ImageAspectFlagBits::eColor,
                                                     FFX_VK_PORTABLE_RESOURCE_STATE_COMPUTE_READ);
        }
        fsr_info.transparencyAndCompositionMask.structSize = sizeof(fsr_info.transparencyAndCompositionMask);
        fsr_info.output = DescribeFfxImage(vk::Image(fsr3_output_image), vk::Format::eR8G8B8A8Unorm, ow, oh,
                                           ss | vk::ImageUsageFlagBits::eTransferSrc,
                                           vk::ImageAspectFlagBits::eColor,
                                           FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
        fsr_info.jitterOffset = {jitter_sign_x * jitter[0], jitter_sign_y * jitter[1]};
        fsr_info.motionVectorScale = {1.0f, 1.0f};
        fsr_info.renderSize = {rw, rh};
        fsr_info.outputSize = {ow, oh};
        fsr_info.frameTimeMilliseconds = frame_ms;
        fsr_info.preExposure = 1.0f;
        fsr_info.cameraNear = near_plane;
        fsr_info.cameraFar = far_plane;
        fsr_info.cameraVerticalFovRadians = vfov;
        fsr_info.viewSpaceToMeters = 1.0f;
        fsr_info.sharpness = 0.0f;
        fsr_info.enableSharpening = VK_FALSE; // Presenter RCAS handles sharpening
        fsr_info.reset = clear_hist ? VK_TRUE : VK_FALSE;
        fsr_info.frameId = fsr3_frame_id++;

        FfxVkPortableUpscaleCreateInfo vci{};
        vci.structSize = sizeof(vci);
        vci.flags = FFX_VK_PORTABLE_CONTEXT_DYNAMIC_RESOLUTION;
        vci.maxRenderSize = {fsr3_max_w, fsr3_max_h};
        vci.maxOutputSize = {fsr3_max_w, fsr3_max_h};
        fsr_info.commandBuffer = reinterpret_cast<VkCommandBuffer>(uintptr_t(1));
        const u64 issues = ffxVkPortableValidateUpscaleDispatchInfo(&vci, &fsr_info);
        fsr_info.commandBuffer = VK_NULL_HANDLE;
        if (issues) {
            std::printf("DS2 FSR3: dispatch rejected (%#llx), disabling FSR 3.1\n",
                        static_cast<unsigned long long>(issues));
            for (u32 bit = 0; bit < 64; ++bit) {
                if (issues & (1ull << bit)) {
                    std::printf("  %s\n", ffxVkPortableValidationIssueName(1ull << bit));
                }
            }
            fsr3_failed = true;
            return false;
        }
    }

    const u32 slice = u32(prof_frames % kSlices);
    if (profile) {
        CollectProfile(slice);
        prof_recorded[slice] = true;
        ++prof_frames;
    }

    const u32 gx = (rw + 7) / 8;
    const u32 gy = (rh + 7) / 8;

    scheduler.Record([this, color_image, color_view, depth_view, native_ldr_image, out_view,
                      rw, rh, ow, oh, gx, gy, mpush, gparams, fsr_info, use_fsr3,
                      curr_d, prev_d, curr_h, prev_h, clear_hist, curr_h_old, prev_h_old, slice,
                      had_prev_depth = prev_depth_valid,
                      had_prev_color = prev_color_valid](vk::CommandBuffer cmd) mutable {
        const auto range = vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
        const auto compute = vk::PipelineStageFlagBits2::eComputeShader;
        const auto frag = vk::PipelineStageFlagBits2::eFragmentShader;
        const auto color_out = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
        const auto transfer = vk::PipelineStageFlagBits2::eTransfer;

        if (profile) {
            cmd.resetQueryPool(*query_pool, slice * kQueries, kQueries);
            cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, *query_pool, slice * kQueries + 0);
        }

        // --- Pass 1: ds2_motion.comp (camera motion + depth rejection + color-box reactive mask) ---
        {
            std::array<vk::ImageMemoryBarrier2, 6> b{};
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
                       .image = vk::Image(reactive_image), .subresourceRange = range};
            b[nb++] = {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                       .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                       .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                       .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                       .image = vk::Image(depth_hist[curr_d]), .subresourceRange = range};
            b[nb++] = {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                       .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                       .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                       .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                       .image = vk::Image(color_hist[curr_d]), .subresourceRange = range};
            b[nb++] = {.srcStageMask = had_prev_depth ? compute : vk::PipelineStageFlagBits2::eTopOfPipe,
                       .srcAccessMask = had_prev_depth ? vk::AccessFlagBits2::eShaderStorageWrite : vk::AccessFlagBits2{},
                       .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                       .oldLayout = had_prev_depth ? vk::ImageLayout::eGeneral : vk::ImageLayout::eUndefined,
                       .newLayout = vk::ImageLayout::eGeneral,
                       .image = vk::Image(depth_hist[prev_d]), .subresourceRange = range};
            b[nb++] = {.srcStageMask = had_prev_color ? compute : vk::PipelineStageFlagBits2::eTopOfPipe,
                       .srcAccessMask = had_prev_color ? vk::AccessFlagBits2::eShaderStorageWrite : vk::AccessFlagBits2{},
                       .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                       .oldLayout = had_prev_color ? vk::ImageLayout::eGeneral : vk::ImageLayout::eUndefined,
                       .newLayout = vk::ImageLayout::eGeneral,
                       .image = vk::Image(color_hist[prev_d]), .subresourceRange = range};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = nb, .pImageMemoryBarriers = b.data()});

            const std::array infos{
                vk::DescriptorImageInfo{{}, depth_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *motion_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *depth_hist_view[prev_d], vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *depth_hist_view[curr_d], vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, color_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *color_hist_view[prev_d], vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *color_hist_view[curr_d], vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{{}, *reactive_view, vk::ImageLayout::eGeneral},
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
                vk::WriteDescriptorSet{.dstBinding = 4, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &infos[4]},
                vk::WriteDescriptorSet{.dstBinding = 5, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &infos[5]},
                vk::WriteDescriptorSet{.dstBinding = 6, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[6]},
                vk::WriteDescriptorSet{.dstBinding = 7, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &infos[7]},
            };
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *motion_pipeline);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *motion_layout, 0, writes);
            cmd.pushConstants(*motion_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(MotionPush), &mpush);
            cmd.dispatch(gx, gy, 1);
        }

        if (profile) {
            cmd.writeTimestamp2(compute, *query_pool, slice * kQueries + 1);
        }

        // Optional Debug View bypass (DCP_GSR2_DEBUG=1..4 / DCP_FSR3_DEBUG=1..4)
        if (debug_mode && debug_pipeline) {
            const vk::ImageMemoryBarrier2 mb{
                .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = frag, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eGeneral,
                .image = vk::Image(motion_image), .subresourceRange = range,
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &mb});
            const vk::RenderingAttachmentInfo att{
                .imageView = out_view, .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .loadOp = vk::AttachmentLoadOp::eDontCare, .storeOp = vk::AttachmentStoreOp::eStore,
            };
            cmd.beginRendering({.renderArea = {{0, 0}, {ow, oh}}, .layerCount = 1,
                                .colorAttachmentCount = 1, .pColorAttachments = &att});
            const std::array dinfos{
                vk::DescriptorImageInfo{*nearest, color_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{*nearest, *motion_view, vk::ImageLayout::eGeneral},
                vk::DescriptorImageInfo{*linear, *color_hist_view[prev_d], vk::ImageLayout::eGeneral},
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
                            mpush.jitter, mpush.previous_jitter, debug_mode, had_prev_color ? 1u : 0u};
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, *debug_pipeline);
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *debug_layout, 0, dwrites);
            cmd.pushConstants(*debug_layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(DebugPush), &dpush);
            cmd.setViewportWithCount(vk::Viewport{0.f, 0.f, float(ow), float(oh), 0.f, 1.f});
            cmd.setScissorWithCount(vk::Rect2D{{0, 0}, {ow, oh}});
            cmd.draw(3, 1, 0, 0);
            cmd.endRendering();
            return;
        }

        // --- Branch A: AMD FSR 3.1 (Temporal) ---
        if (use_fsr3) {
            const std::array pre_b{
                vk::ImageMemoryBarrier2{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = color_image, .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = vk::Image(depth_hist[curr_d]), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = vk::Image(motion_image), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = vk::Image(reactive_image), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                    .image = vk::Image(fsr3_output_image), .subresourceRange = range},
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = u32(pre_b.size()), .pImageMemoryBarriers = pre_b.data()});

            fsr_info.commandBuffer = cmd;
            if (const auto res = ffxVkPortableUpscaleContextRecordDispatch(fsr3_ctx, &fsr_info);
                res != FFX_VK_PORTABLE_OK) {
                std::printf("DS2 FSR3: dispatch failed (%d)\n", int(res));
            }

            if (profile) {
                cmd.writeTimestamp2(compute, *query_pool, slice * kQueries + 2);
            }

            // Restore color_image & depth_hist[curr_d] back to eGeneral, and copy fsr3_output -> native_ldr_image.
            const std::array copy_pre{
                vk::ImageMemoryBarrier2{
                    .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                    .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal, .newLayout = vk::ImageLayout::eGeneral,
                    .image = color_image, .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = compute, .srcAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .dstStageMask = compute, .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal, .newLayout = vk::ImageLayout::eGeneral,
                    .image = vk::Image(depth_hist[curr_d]), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                    .dstStageMask = transfer, .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                    .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                    .image = vk::Image(fsr3_output_image), .subresourceRange = range},
                vk::ImageMemoryBarrier2{
                    .srcStageMask = color_out, .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
                    .dstStageMask = transfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
                    .newLayout = vk::ImageLayout::eTransferDstOptimal,
                    .image = native_ldr_image, .subresourceRange = range},
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = u32(copy_pre.size()), .pImageMemoryBarriers = copy_pre.data()});

            const vk::ImageCopy region{
                .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                .extent = {ow, oh, 1},
            };
            cmd.copyImage(vk::Image(fsr3_output_image), vk::ImageLayout::eTransferSrcOptimal,
                          native_ldr_image, vk::ImageLayout::eTransferDstOptimal, region);

            const vk::ImageMemoryBarrier2 copy_post{
                .srcStageMask = transfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = color_out,
                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentRead |
                                 vk::AccessFlagBits2::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
                .image = native_ldr_image, .subresourceRange = range,
            };
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &copy_post});

            if (profile) {
                cmd.writeTimestamp2(transfer, *query_pool, slice * kQueries + 3);
            }
            return;
        }

        // --- Branch B: Snapdragon GSR 2 (Temporal) ---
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

    if (!use_fsr3 && !debug_mode) {
        history_layout[curr_h] = vk::ImageLayout::eColorAttachmentOptimal;
        history_layout[prev_h] = vk::ImageLayout::eShaderReadOnlyOptimal;
        hist_idx = prev_h;
    }
    depth_idx = prev_d;
    prev_depth_valid = true;
    prev_color_valid = true;
    fresh = false;
    last_mode = mode;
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
        prev_color_valid = false;
    }
    if (diag && upscaled) {
        ++diag_frames;
        if (diag_frames <= 5 || (diag_frames % 30) == 0) {
            std::printf("DS2 DIAG f=%llu up=%d resets=%u(%s) jit_draws=%u unjit_sd=%u cams=%u pos=(%.2f,%.2f,%.2f) vfov=%.1f jit=(%.3f,%.3f)\n",
                        static_cast<unsigned long long>(frame_seq), int(upscaled),
                        diag_resets, diag_last_reset_why, diag_jit_draws, diag_unjit_sd_draws,
                        diag_cams_this_frame, prev_cam.pos[0], prev_cam.pos[1], prev_cam.pos[2],
                        double(prev_cam.vfov) * 180.0 / 3.14159265,
                        double(jitter[0]), double(jitter[1]));
            diag_resets = 0;
        }
    }
    if (scan_cb && upscaled && !scan_cb_done) {
        scan_cb_done = true;
        std::printf("DS2 SCAN: completed 1-frame fragment CB scan\n");
    }
    diag_cams_this_frame = 0;
    diag_jit_draws = 0;
    diag_unjit_sd_draws = 0;
    curr_cam = {};

    prev_jitter = jitter;
    if (upscaled && last_camera_still) {
        if (still_frames < 1000u) ++still_frames;
    } else {
        still_frames = 0;
    }
    last_camera_still = false;
    const bool want_jitter = Enabled() && jitter_allowed && upscaled && !debug_mode;
    const u32 phases = JitterPhasesFor(render_width, 1920);
    if (want_jitter) {
        if (!jitter_on || phases != jitter_phases) {
            jitter_index = 0;
        }
        jitter_index = (jitter_index % phases) + 1;
        // After the camera has been completely still long enough to converge all Halton phases
        // (24 frames), smoothly ramp jitter down to 0 over 16 frames so animated grazing specular
        // surfaces (e.g. Majula ocean water) stop shimmering while standing still.
        float scale = 1.0f;
        if (still_settle && still_frames > 24u) {
            scale = std::max(0.0f, 1.0f - float(still_frames - 24u) / 16.0f);
        }
        jitter = {(Halton(jitter_index, 2) - 0.5f) * scale,
                  (Halton(jitter_index, 3) - 0.5f) * scale};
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
