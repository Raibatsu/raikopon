// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstring>

#include "common/overlay_glyphs.h"
#include "video_core/renderer_vulkan/overlay_font.h"
#include "video_core/renderer_vulkan/overlay_text.h"

namespace Vulkan {

namespace {

constexpr u32 WHITE_BLOCK = 4;
constexpr u32 PADDING = 1;

u32 PixelSize(float scale) {
    return static_cast<u32>(
        std::clamp(std::lround(OverlayFont::kBakePixelHeight * scale), 6L, 128L));
}

float SampleBaked(const OverlayFont::Glyph& baked, float x, float y) {
    const int left = static_cast<int>(std::lround(baked.u0 * OverlayFont::kAtlasWidth));
    const int top = static_cast<int>(std::lround(baked.v0 * OverlayFont::kAtlasHeight));
    const auto texel = [&](int tx, int ty) {
        if (tx < 0 || ty < 0 || tx >= static_cast<int>(baked.w) ||
            ty >= static_cast<int>(baked.h)) {
            return 0.0f;
        }
        return static_cast<float>(
            OverlayFont::kAtlas[(top + ty) * OverlayFont::kAtlasWidth + left + tx]);
    };
    const float fx = std::floor(x - 0.5f);
    const float fy = std::floor(y - 0.5f);
    const float ax = x - 0.5f - fx;
    const float ay = y - 0.5f - fy;
    const int ix = static_cast<int>(fx);
    const int iy = static_cast<int>(fy);
    return std::lerp(std::lerp(texel(ix, iy), texel(ix + 1, iy), ax),
                     std::lerp(texel(ix, iy + 1), texel(ix + 1, iy + 1), ax), ay);
}

void RasterizeBaked(char32_t codepoint, u32 pixel_size, Common::OverlayGlyphs::Glyph& glyph) {
    constexpr int SAMPLES = 4;
    const OverlayFont::Glyph& baked =
        OverlayFont::GlyphFor(codepoint < 128 ? static_cast<char>(codepoint) : ' ');
    const float ratio = OverlayFont::kBakePixelHeight / static_cast<float>(pixel_size);
    glyph.advance = std::round(baked.xadvance / ratio);
    if (baked.w <= 0.0f || baked.h <= 0.0f) {
        return;
    }
    const float left = std::floor(baked.xoff / ratio);
    const float top = std::floor((baked.yoff - OverlayFont::kAscent) / ratio);
    glyph.width = static_cast<u32>(std::ceil((baked.xoff + baked.w) / ratio) - left);
    glyph.height = static_cast<u32>(
        std::ceil((baked.yoff - OverlayFont::kAscent + baked.h) / ratio) - top);
    glyph.bearing_x = left;
    glyph.bearing_y = -top;
    glyph.coverage.resize(static_cast<std::size_t>(glyph.width) * glyph.height);
    for (u32 row = 0; row < glyph.height; ++row) {
        for (u32 col = 0; col < glyph.width; ++col) {
            float sum = 0.0f;
            for (int i = 0; i < SAMPLES * SAMPLES; ++i) {
                const float dx = (static_cast<float>(i % SAMPLES) + 0.5f) / SAMPLES;
                const float dy = (static_cast<float>(i / SAMPLES) + 0.5f) / SAMPLES;
                sum += SampleBaked(
                    baked, (left + static_cast<float>(col) + dx) * ratio - baked.xoff,
                    (top + static_cast<float>(row) + dy) * ratio + OverlayFont::kAscent -
                        baked.yoff);
            }
            glyph.coverage[static_cast<std::size_t>(row) * glyph.width + col] =
                static_cast<u8>(std::lround(sum / (SAMPLES * SAMPLES)));
        }
    }
}

} // namespace

OverlayText::OverlayText() {
    Reset();
}

void OverlayText::Reset() {
    glyphs.clear();
    pixels.assign(static_cast<std::size_t>(ATLAS_SIZE) * ATLAS_SIZE, 0);
    for (u32 row = 0; row < WHITE_BLOCK; ++row) {
        std::memset(pixels.data() + static_cast<std::size_t>(row) * ATLAS_SIZE, 0xFF, WHITE_BLOCK);
    }
    pen_x = WHITE_BLOCK + PADDING;
    pen_y = 0;
    row_height = WHITE_BLOCK;
    full = false;
    dirty = Region{0, 0, ATLAS_SIZE, ATLAS_SIZE};
}

void OverlayText::BeginFrame() {
    if (full) {
        Reset();
    }
}

bool OverlayText::Store(const std::vector<u8>& coverage, u32 width, u32 height, Glyph& glyph) {
    const u32 padded_w = width + PADDING * 2;
    const u32 padded_h = height + PADDING * 2;
    if (pen_x + padded_w > ATLAS_SIZE) {
        pen_x = 0;
        pen_y += row_height;
        row_height = 0;
    }
    if (padded_w > ATLAS_SIZE || pen_y + padded_h > ATLAS_SIZE) {
        full = true;
        return false;
    }
    const u32 x = pen_x + PADDING;
    const u32 y = pen_y + PADDING;
    for (u32 row = 0; row < height; ++row) {
        std::memcpy(pixels.data() + static_cast<std::size_t>(y + row) * ATLAS_SIZE + x,
                    coverage.data() + static_cast<std::size_t>(row) * width, width);
    }
    const Region region{pen_x, pen_y, pen_x + padded_w, pen_y + padded_h};
    dirty = dirty ? Region{std::min(dirty->x0, region.x0), std::min(dirty->y0, region.y0),
                           std::max(dirty->x1, region.x1), std::max(dirty->y1, region.y1)}
                  : region;
    pen_x += padded_w;
    row_height = std::max(row_height, padded_h);

    constexpr float size = static_cast<float>(ATLAS_SIZE);
    glyph.u0 = static_cast<float>(x) / size;
    glyph.v0 = static_cast<float>(y) / size;
    glyph.u1 = static_cast<float>(x + width) / size;
    glyph.v1 = static_cast<float>(y + height) / size;
    glyph.width = static_cast<float>(width);
    glyph.height = static_cast<float>(height);
    return true;
}

const OverlayText::Glyph& OverlayText::GetGlyph(char32_t codepoint, float scale) {
    const u32 pixel_size = PixelSize(scale);
    const u64 key = (static_cast<u64>(pixel_size) << 32) | codepoint;
    if (const auto it = glyphs.find(key); it != glyphs.end()) {
        return it->second;
    }
    Common::OverlayGlyphs::Glyph bitmap;
    if (!Common::OverlayGlyphs::Rasterize(codepoint, pixel_size, bitmap)) {
        bitmap = {};
        RasterizeBaked(codepoint, pixel_size, bitmap);
    }
    Glyph glyph{
        .bearing_x = bitmap.bearing_x,
        .bearing_y = bitmap.bearing_y,
        .advance = bitmap.advance,
    };
    if (bitmap.width > 0 && bitmap.height > 0) {
        Store(bitmap.coverage, bitmap.width, bitmap.height, glyph);
    }
    return glyphs.emplace(key, glyph).first->second;
}

float OverlayText::Measure(std::string_view text, float scale) {
    float width = 0.0f;
    for (std::size_t index = 0; index < text.size();) {
        width += GetGlyph(DecodeUtf8(text, index), scale).advance;
    }
    return width;
}

std::pair<float, float> OverlayText::InkBounds(std::string_view text, float scale) {
    const float baseline = Baseline(scale);
    float top = baseline;
    float bottom = 0.0f;
    for (std::size_t index = 0; index < text.size();) {
        const Glyph& glyph = GetGlyph(DecodeUtf8(text, index), scale);
        if (glyph.height > 0.0f) {
            top = std::min(top, baseline - glyph.bearing_y);
            bottom = std::max(bottom, baseline - glyph.bearing_y + glyph.height);
        }
    }
    return {top, bottom};
}

std::vector<std::string> OverlayText::Wrap(std::string_view text, float scale, float max_width) {
    std::vector<std::string> lines;
    std::size_t line_start = 0;
    std::size_t last_space = std::string_view::npos;
    float width = 0.0f;
    for (std::size_t index = 0; index < text.size();) {
        const std::size_t start = index;
        const char32_t codepoint = DecodeUtf8(text, index);
        if (codepoint == U' ') {
            last_space = start;
        }
        width += GetGlyph(codepoint, scale).advance;
        if (width <= max_width || start == line_start || codepoint == U' ') {
            continue;
        }
        const bool at_space = last_space != std::string_view::npos && last_space > line_start;
        const std::size_t line_end = at_space ? last_space : start;
        lines.emplace_back(text.substr(line_start, line_end - line_start));
        line_start = at_space ? last_space + 1 : start;
        last_space = std::string_view::npos;
        width = Measure(text.substr(line_start, index - line_start), scale);
    }
    if (line_start < text.size()) {
        lines.emplace_back(text.substr(line_start));
    }
    return lines;
}

std::optional<OverlayText::Region> OverlayText::TakeDirtyRegion() {
    return std::exchange(dirty, std::nullopt);
}

char32_t OverlayText::DecodeUtf8(std::string_view text, std::size_t& index) {
    const u8 lead = static_cast<u8>(text[index++]);
    std::size_t extra = 0;
    char32_t codepoint = lead;
    if ((lead & 0xE0) == 0xC0) {
        codepoint = lead & 0x1F;
        extra = 1;
    } else if ((lead & 0xF0) == 0xE0) {
        codepoint = lead & 0x0F;
        extra = 2;
    } else if ((lead & 0xF8) == 0xF0) {
        codepoint = lead & 0x07;
        extra = 3;
    } else if (lead >= 0x80) {
        return U'?';
    }
    for (; extra > 0 && index < text.size(); --extra, ++index) {
        const u8 next = static_cast<u8>(text[index]);
        if ((next & 0xC0) != 0x80) {
            break;
        }
        codepoint = (codepoint << 6) | (next & 0x3F);
    }
    return codepoint;
}

float OverlayText::Baseline(float scale) {
    return std::round(OverlayFont::kAscent * scale);
}

} // namespace Vulkan
