// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and / or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#version 450 core
#extension GL_ARB_separate_shader_objects : enable

layout (location = 0) in vec2 frag_tex_coord;
layout (location = 0) out vec4 color;

layout (push_constant, std140) uniform DrawInfo {
    mat4 modelview_matrix;
    vec4 i_resolution;
    vec4 o_resolution;
    int screen_id_l;
    int screen_id_r;
    int layer;
    int reverse_interlaced;
    float sharpness;
};

layout (set = 0, binding = 0) uniform sampler2D screen_textures[3];

const float RCAS_LIMIT = 0.25 - 1.0 / 16.0;
const float EPSILON = 1.0 / 32768.0;

vec3 GetScreen(vec2 tex_coord) {
#ifdef ARRAY_DYNAMIC_INDEX
    return textureLod(screen_textures[screen_id_l], tex_coord, 0.0).rgb;
#else
    switch (screen_id_l) {
    case 0:
        return textureLod(screen_textures[0], tex_coord, 0.0).rgb;
    case 1:
        return textureLod(screen_textures[1], tex_coord, 0.0).rgb;
    default:
        return textureLod(screen_textures[2], tex_coord, 0.0).rgb;
    }
#endif
}

void main() {
    vec2 texel = fwidth(frag_tex_coord);
    vec3 e = GetScreen(frag_tex_coord);
    vec3 b = GetScreen(frag_tex_coord - vec2(0.0, texel.y));
    vec3 d = GetScreen(frag_tex_coord - vec2(texel.x, 0.0));
    vec3 f = GetScreen(frag_tex_coord + vec2(texel.x, 0.0));
    vec3 h = GetScreen(frag_tex_coord + vec2(0.0, texel.y));

    vec3 ring_min = min(min(b, d), min(f, h));
    vec3 ring_max = max(max(b, d), max(f, h));
    vec3 hit_min = min(ring_min, e) / max(4.0 * ring_max, vec3(EPSILON));
    vec3 hit_max = (1.0 - max(ring_max, e)) / min(4.0 * ring_min - 4.0, vec3(-EPSILON));
    vec3 lobes = max(-hit_min, hit_max);
    float lobe = clamp(max(lobes.r, max(lobes.g, lobes.b)), -RCAS_LIMIT, 0.0) * sharpness;

    color = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 1.0);
}
