// SPDX-License-Identifier: GPL-2.0-or-later
// Debug visualization fragment shader for DS2 camera motion vectors and history rejection (DCP_GSR2_DEBUG=1..4).
#version 450
#extension GL_EXT_samplerless_texture_functions : require

layout(location = 0) out vec4 frag_color;

layout(binding = 0) uniform sampler2D color_tex;  // current LDR scene (nearest)
layout(binding = 1) uniform sampler2D motion_tex; // xy: motion px, z: rejection weight (nearest)
layout(binding = 2) uniform sampler2D prev_tex;   // previous LDR scene (linear)

layout(push_constant) uniform Constants {
    vec2 size;
    vec2 out_size_rcp;
    vec2 jitter;
    vec2 previous_jitter;
    uint mode;          // 1: vectors, 2: reprojected prev, 3: |reproj - curr| * 4, 4: rejection
    uint have_previous;
} pc;

void main() {
    const vec2 uv = gl_FragCoord.xy * pc.out_size_rcp;
    const ivec2 pixel = clamp(ivec2(uv * pc.size), ivec2(0), ivec2(pc.size) - 1);
    const vec4 current = texelFetch(color_tex, pixel, 0);
    const vec3 vectors = texelFetch(motion_tex, pixel, 0).xyz;
    const vec2 motion = vectors.xy;
    vec3 result;
    if (pc.mode == 1u) {
        result = mix(current.rgb, vec3(clamp(vec2(0.5) + motion / 128.0, 0.0, 1.0), 0.0), 0.75);
    } else if (pc.mode == 4u) {
        result = mix(current.rgb, vec3(1.0, 0.0, 0.0), clamp(vectors.z, 0.0, 1.0) * 0.8);
    } else {
        const vec2 previous = vec2(pixel) + 0.5 - pc.jitter + motion + pc.previous_jitter;
        vec3 prev = vec3(0.0);
        if (pc.have_previous != 0u && all(greaterThanEqual(previous, vec2(0.0))) &&
            all(lessThan(previous, pc.size))) {
            prev = textureLod(prev_tex, previous / pc.size, 0.0).rgb;
        }
        result = pc.mode == 2u ? prev : min(abs(prev - current.rgb) * 4.0, vec3(1.0));
    }
    frag_color = vec4(result, current.a);
}
