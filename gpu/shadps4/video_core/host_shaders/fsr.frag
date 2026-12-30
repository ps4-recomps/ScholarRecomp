// SPDX-FileCopyrightText: Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
// SPDX-License-Identifier: MIT

// Fragment-shader AMD FSR 1.0 (FP16 EASU, RCAS with denoise, and single-pass Linear + RCAS stretch).
// Rendering into a color attachment keeps Adreno UBWC tiled compression and avoids storage-image
// bandwidth overhead while matching the linear color space expected by post_process.frag.

#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_ARB_separate_shader_objects: enable
#extension GL_ARB_shading_language_420pack: enable

layout (push_constant) uniform const_buffer
{
    uvec4 Const0;
    uvec4 Const1;
    uvec4 Const2;
    uvec4 Const3;
    uvec4 Sample; // x: hdr, y: output_w, z: output_h
};

#define A_GPU 1
#define A_GLSL 1
#define A_HALF
#include "fsr/ffx_a.h"

layout (set = 0, binding = 0) uniform texture2D InputTexture;
layout (set = 0, binding = 2) uniform sampler InputSampler;

layout (location = 0) out vec4 OutputColor;

#if SAMPLE_EASU
#define FSR_EASU_H 1
AH4 FsrEasuRH(AF2 p) { return AH4(textureGather(sampler2D(InputTexture, InputSampler), p, 0)); }
AH4 FsrEasuGH(AF2 p) { return AH4(textureGather(sampler2D(InputTexture, InputSampler), p, 1)); }
AH4 FsrEasuBH(AF2 p) { return AH4(textureGather(sampler2D(InputTexture, InputSampler), p, 2)); }
#endif

#if SAMPLE_RCAS
#define FSR_RCAS_H 1
#if RCAS_DENOISE
#define FSR_RCAS_DENOISE 1
#endif
AH4 FsrRcasLoadH(ASW2 p) {
#if RCAS_STRETCH
    const vec2 uv = (vec2(p) + vec2(0.5)) / vec2(Sample.yz);
    return AH4(textureLod(sampler2D(InputTexture, InputSampler), uv, 0.0));
#else
    const ivec2 max_p = textureSize(sampler2D(InputTexture, InputSampler), 0) - ivec2(1);
    return AH4(texelFetch(sampler2D(InputTexture, InputSampler), clamp(ivec2(p), ivec2(0), max_p), 0));
#endif
}
void FsrRcasInputH(inout AH1 r, inout AH1 g, inout AH1 b) { }
#endif

#include "fsr/ffx_fsr1.h"

void main()
{
    const AU2 pos = AU2(gl_FragCoord.xy);
#if SAMPLE_EASU
    AH3 c;
    FsrEasuH(c, pos, Const0, Const1, Const2, Const3);
    if (Sample.x == 1u) {
        c *= c;
    }
    OutputColor = vec4(vec3(c), 1.0);
#endif
#if SAMPLE_RCAS
    AH3 c;
    FsrRcasH(c.r, c.g, c.b, pos, Const0);
    if (Sample.x == 1u) {
        c *= c;
    }
    OutputColor = vec4(vec3(c), 1.0);
#endif
}
