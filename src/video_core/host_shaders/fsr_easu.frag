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

//? #version 430 core
precision highp float;
precision highp int;

layout(location = 0) in vec2 tex_coord;
layout(location = 0) out vec4 frag_color;

layout(binding = 0) uniform sampler2D tex;

#ifdef VULKAN
layout(push_constant, std140) uniform EasuInfo {
    vec2 tex_scale;
    vec2 tex_offset;
};
#else
layout(location = 2) uniform vec2 tex_scale;
layout(location = 3) uniform vec2 tex_offset;
#endif

const float EPSILON = 1.0 / 32768.0;

vec3 Load(ivec2 pos, ivec2 low, ivec2 high) {
    return texelFetch(tex, clamp(pos, low, high), 0).rgb;
}

float Luma(vec3 color) {
    return dot(color, vec3(0.5, 1.0, 0.5));
}

void EasuTap(inout vec3 color, inout float weight, vec2 offset, vec2 dir, vec2 len, float lobe,
             float clip, vec3 tap) {
    vec2 v = vec2(dot(offset, dir), dot(offset, vec2(-dir.y, dir.x))) * len;
    float d2 = min(dot(v, v), clip);
    float base = 0.4 * d2 - 1.0;
    float window = lobe * d2 - 1.0;
    base = 25.0 / 16.0 * base * base - (25.0 / 16.0 - 1.0);
    float w = base * window * window;
    color += tap * w;
    weight += w;
}

void EasuSet(inout vec2 dir, inout float len, float w, float a, float b, float c, float d,
             float e) {
    vec2 diff = vec2(d - b, e - a);
    vec2 peak = max(abs(vec2(d - c, e - c)), abs(vec2(c - b, c - a)));
    vec2 edge = clamp(abs(diff) / max(peak, vec2(EPSILON)), 0.0, 1.0);
    dir += diff * w;
    len += dot(edge, edge) * w;
}

void main() {
    vec2 size = vec2(textureSize(tex, 0));
    vec2 corner0 = tex_offset * size;
    vec2 corner1 = (tex_offset + tex_scale) * size;
    ivec2 low_pos = ivec2(floor(min(corner0, corner1) + 1.0 / 1024.0));
    ivec2 high_pos = max(ivec2(ceil(max(corner0, corner1) - 1.0 / 1024.0)) - 1, low_pos);

    vec2 pos = tex_coord * size - 0.5;
    vec2 base = floor(pos + 1.0 / 1024.0);
    vec2 pp = pos - base;
    ivec2 f_pos = ivec2(base);

    vec3 b = Load(f_pos + ivec2(0, -1), low_pos, high_pos);
    vec3 c = Load(f_pos + ivec2(1, -1), low_pos, high_pos);
    vec3 e = Load(f_pos + ivec2(-1, 0), low_pos, high_pos);
    vec3 f = Load(f_pos, low_pos, high_pos);
    vec3 g = Load(f_pos + ivec2(1, 0), low_pos, high_pos);
    vec3 h = Load(f_pos + ivec2(2, 0), low_pos, high_pos);
    vec3 i = Load(f_pos + ivec2(-1, 1), low_pos, high_pos);
    vec3 j = Load(f_pos + ivec2(0, 1), low_pos, high_pos);
    vec3 k = Load(f_pos + ivec2(1, 1), low_pos, high_pos);
    vec3 l = Load(f_pos + ivec2(2, 1), low_pos, high_pos);
    vec3 n = Load(f_pos + ivec2(0, 2), low_pos, high_pos);
    vec3 o = Load(f_pos + ivec2(1, 2), low_pos, high_pos);

    float bL = Luma(b);
    float cL = Luma(c);
    float eL = Luma(e);
    float fL = Luma(f);
    float gL = Luma(g);
    float hL = Luma(h);
    float iL = Luma(i);
    float jL = Luma(j);
    float kL = Luma(k);
    float lL = Luma(l);
    float nL = Luma(n);
    float oL = Luma(o);

    vec2 dir = vec2(0.0);
    float len = 0.0;
    EasuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    EasuSet(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);
    EasuSet(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);
    EasuSet(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);

    float dir_sq = dot(dir, dir);
    dir = dir_sq < EPSILON ? vec2(1.0, 0.0) : dir * inversesqrt(dir_sq);
    len *= 0.5;
    len *= len;
    float stretch = 1.0 / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lobe = 0.5 + (0.25 - 0.04 - 0.5) * len;
    float clip = 1.0 / lobe;

    vec3 color = vec3(0.0);
    float weight = 0.0;
    EasuTap(color, weight, vec2(0.0, -1.0) - pp, dir, len2, lobe, clip, b);
    EasuTap(color, weight, vec2(1.0, -1.0) - pp, dir, len2, lobe, clip, c);
    EasuTap(color, weight, vec2(-1.0, 1.0) - pp, dir, len2, lobe, clip, i);
    EasuTap(color, weight, vec2(0.0, 1.0) - pp, dir, len2, lobe, clip, j);
    EasuTap(color, weight, vec2(0.0, 0.0) - pp, dir, len2, lobe, clip, f);
    EasuTap(color, weight, vec2(-1.0, 0.0) - pp, dir, len2, lobe, clip, e);
    EasuTap(color, weight, vec2(1.0, 1.0) - pp, dir, len2, lobe, clip, k);
    EasuTap(color, weight, vec2(2.0, 1.0) - pp, dir, len2, lobe, clip, l);
    EasuTap(color, weight, vec2(2.0, 0.0) - pp, dir, len2, lobe, clip, h);
    EasuTap(color, weight, vec2(1.0, 0.0) - pp, dir, len2, lobe, clip, g);
    EasuTap(color, weight, vec2(1.0, 2.0) - pp, dir, len2, lobe, clip, o);
    EasuTap(color, weight, vec2(0.0, 2.0) - pp, dir, len2, lobe, clip, n);

    vec3 low = min(min(f, g), min(j, k));
    vec3 high = max(max(f, g), max(j, k));
    frag_color = vec4(clamp(color / weight, low, high), 1.0);
}
