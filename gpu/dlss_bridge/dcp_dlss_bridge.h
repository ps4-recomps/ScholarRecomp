// SPDX-FileCopyrightText: Copyright 2026 IFreemz (shadps4_dlss bridge), bbport contributors, d3 contributors
// SPDX-License-Identifier: MIT
//
// C interface between the port and d3_dlss.dll, the only part that uses the NVIDIA DLSS (NGX) SDK. The port loads
// the bridge at run time when it is present next to d3-loader.exe with NVIDIA's nvngx_dlss.dll, and contains no
// NVIDIA code itself. Adapted from Supermedo's bloodborne_pc (gpu/dlss_bridge, bbport_dlss_bridge.h), itself from
// IFreemz/shadPS4-Bloodborne-DLSS-FSR; DLSS Super Resolution only, with the render size given per frame (Diablo
// III's dynamic resolution).

#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DCP_DLSS_BRIDGE_ABI 1

typedef void (*DcpDlssLogFn)(int warning, const char* message);

typedef struct DcpDlssImage {
    VkImage image;
    VkImageView view;
    VkImageSubresourceRange range;
    VkFormat format;
    uint32_t width; // the image's size
    uint32_t height;
} DcpDlssImage;

typedef struct DcpDlssFeature {
    uint32_t input_width; // the largest render size the feature takes
    uint32_t input_height;
    uint32_t output_width;
    uint32_t output_height;
    int32_t quality; // 0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance
    int32_t depth_inverted;
    uint32_t preset; // NVSDK_NGX_DLSS_Hint_Render_Preset value, 0 = driver default
    int32_t hdr;     // 1: linear HDR colour with automatic exposure, 0: tonemapped colour
} DcpDlssFeature;

typedef struct DcpDlssEvaluate {
    DcpDlssImage color;  // sampled, general layout
    DcpDlssImage depth;  // sampled, depth values (a depth or R32F image), general layout
    DcpDlssImage motion; // sampled, render-resolution pixels, current to previous, general layout
    DcpDlssImage output; // storage, general layout
    uint32_t render_width; // this frame's rendered rectangle (top-left), at most the feature's input size
    uint32_t render_height;
    float jitter_x; // render pixels
    float jitter_y;
    int32_t reset;
    float frame_ms;
    float sharpness; // 0..1; 0 leaves the output unsharpened
} DcpDlssEvaluate;

typedef struct DcpDlssApi {
    uint32_t abi;
    // UTF-16 paths: the directory with nvngx_dlss.dll, and a writable data directory.
    int32_t (*Configure)(const wchar_t* dll_directory, const wchar_t* data_directory, DcpDlssLogFn log);
    // Vulkan extensions NGX needs. The arrays stay valid until Shutdown.
    int32_t (*InstanceExtensions)(uint32_t* count, const VkExtensionProperties** extensions);
    int32_t (*DeviceExtensions)(VkInstance instance, VkPhysicalDevice physical, uint32_t* count,
                                const VkExtensionProperties** extensions);
    int32_t (*Initialize)(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                          PFN_vkGetInstanceProcAddr get_instance_proc, PFN_vkGetDeviceProcAddr get_device_proc);
    int32_t (*CreateFeature)(VkCommandBuffer command, const DcpDlssFeature* feature);
    int32_t (*Evaluate)(VkCommandBuffer command, const DcpDlssEvaluate* evaluate);
    // The caller must have waited for the GPU work that used the feature.
    void (*ReleaseFeature)(void);
    void (*Shutdown)(void);
} DcpDlssApi;

typedef const DcpDlssApi* (*DcpDlssGetApiFn)(void);

#ifdef __cplusplus
}
#endif
