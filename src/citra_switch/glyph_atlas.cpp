// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "citra_switch/font_faces.h"
#include "citra_switch/glyph_atlas.h"

namespace SwitchFrontend {

namespace {

char32_t DecodeUtf8(std::string_view text, std::size_t& index) {
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    char32_t codepoint = 0;
    std::size_t extra = 0;

    if ((lead & 0x80) == 0x00) {
        codepoint = lead;
        extra = 0;
    } else if ((lead & 0xE0) == 0xC0) {
        codepoint = lead & 0x1F;
        extra = 1;
    } else if ((lead & 0xF0) == 0xE0) {
        codepoint = lead & 0x0F;
        extra = 2;
    } else if ((lead & 0xF8) == 0xF0) {
        codepoint = lead & 0x07;
        extra = 3;
    } else {
        ++index;
        return U'?';
    }

    ++index;
    for (std::size_t i = 0; i < extra && index < text.size(); ++i, ++index) {
        const unsigned char cont = static_cast<unsigned char>(text[index]);
        if ((cont & 0xC0) != 0x80) {
            break;
        }
        codepoint = (codepoint << 6) | (cont & 0x3F);
    }
    return codepoint;
}

constexpr std::uint32_t kGlyphPadding = 1;
constexpr std::uint32_t kGlyphReservedRows = 512;
constexpr float kMinGlyphPixels = 6.0f;
constexpr float kMaxGlyphPixels = 128.0f;

} // namespace

struct GlyphAtlas::Impl {
    FontFaces fonts;
    float pixel_height = 0.0f;
    std::uint32_t pen_x = 4;
    std::uint32_t pen_y = 0;
    std::uint32_t row_height = 4;
    float line_height = 0.0f;
    float ascender = 0.0f;
    std::unordered_map<std::uint64_t, GlyphMetrics> glyphs;
};

GlyphAtlas::GlyphAtlas() : impl(std::make_unique<Impl>()) {}

GlyphAtlas::~GlyphAtlas() {
    Shutdown();
}

bool GlyphAtlas::Init(GpuCanvas& canvas, float pixel_height) {
    (void)canvas;
    impl->pixel_height = pixel_height;
    const bool loaded = impl->fonts.Init();
    RefreshFontMetrics();
    return loaded;
}

void GlyphAtlas::SetLanguage(int cfg_language) {
    impl->fonts.SetLanguage(cfg_language);
    RefreshFontMetrics();
}

void GlyphAtlas::Shutdown() {
    impl->glyphs.clear();
    impl->fonts.Shutdown();
    impl->pen_x = 4;
    impl->pen_y = 0;
    impl->row_height = 4;
}

bool GlyphAtlas::UploadGlyph(GpuCanvas& canvas, const std::vector<std::uint8_t>& coverage,
                             std::uint32_t width, std::uint32_t height, GlyphMetrics& metrics) {
    const std::uint32_t padded_w = width + kGlyphPadding * 2;
    const std::uint32_t padded_h = height + kGlyphPadding * 2;
    const AtlasRegion region = ReserveRows(canvas, padded_w, padded_h, canvas.AtlasHeight());
    if (region.u1 <= region.u0) {
        return false;
    }

    std::vector<std::uint8_t> packed(static_cast<std::size_t>(padded_w) * padded_h * 4, 0);
    for (std::uint32_t row = 0; row < height; ++row) {
        for (std::uint32_t col = 0; col < width; ++col) {
            const std::size_t texel =
                (static_cast<std::size_t>(row + kGlyphPadding) * padded_w + col + kGlyphPadding) * 4;
            std::memset(packed.data() + texel,
                        coverage[static_cast<std::size_t>(row) * width + col], 4);
        }
    }
    if (!canvas.UpdateAtlasRegion(region.x, region.y, padded_w, padded_h, packed.data())) {
        return false;
    }

    const float atlas_w = static_cast<float>(canvas.AtlasWidth());
    const float atlas_h = static_cast<float>(canvas.AtlasHeight());
    metrics.u0 = static_cast<float>(region.x + kGlyphPadding) / atlas_w;
    metrics.v0 = static_cast<float>(region.y + kGlyphPadding) / atlas_h;
    metrics.u1 = static_cast<float>(region.x + kGlyphPadding + width) / atlas_w;
    metrics.v1 = static_cast<float>(region.y + kGlyphPadding + height) / atlas_h;
    return true;
}

const GlyphMetrics* GlyphAtlas::GetGlyph(GpuCanvas& canvas, char32_t codepoint, float scale) {
    const auto pixel_size = static_cast<std::uint32_t>(std::lround(
        std::clamp(impl->pixel_height * scale, kMinGlyphPixels, kMaxGlyphPixels)));
    const std::uint64_t key = (static_cast<std::uint64_t>(pixel_size) << 32) | codepoint;
    const auto it = impl->glyphs.find(key);
    if (it != impl->glyphs.end()) {
        return &it->second;
    }

    Common::OverlayGlyphs::Glyph bitmap;
    if (!impl->fonts.Rasterize(codepoint, pixel_size, bitmap)) {
        return nullptr;
    }
    GlyphMetrics metrics{};
    metrics.bearing_x = bitmap.bearing_x;
    metrics.bearing_y = bitmap.bearing_y;
    metrics.advance = bitmap.advance;
    metrics.width = static_cast<float>(bitmap.width);
    metrics.height = static_cast<float>(bitmap.height);
    if (bitmap.width > 0 && bitmap.height > 0 &&
        !UploadGlyph(canvas, bitmap.coverage, bitmap.width, bitmap.height, metrics)) {
        metrics.width = 0.0f;
        metrics.height = 0.0f;
    }
    return &impl->glyphs.emplace(key, metrics).first->second;
}

AtlasRegion GlyphAtlas::ReserveAtlasRegion(GpuCanvas& canvas, std::uint32_t width,
                                           std::uint32_t height) {
    const std::uint32_t atlas_h = canvas.AtlasHeight();
    return ReserveRows(canvas, width, height,
                       atlas_h > kGlyphReservedRows ? atlas_h - kGlyphReservedRows : atlas_h);
}

AtlasRegion GlyphAtlas::ReserveRows(GpuCanvas& canvas, std::uint32_t width, std::uint32_t height,
                                    std::uint32_t row_limit) {
    if (width == 0 || height == 0 || width > canvas.AtlasWidth()) {
        return {};
    }
    std::uint32_t x = impl->pen_x;
    std::uint32_t y = impl->pen_y;
    std::uint32_t row_height = impl->row_height;
    if (x + width > canvas.AtlasWidth()) {
        x = 0;
        y += row_height + 1;
        row_height = 0;
    }
    if (y + height > row_limit) {
        return {};
    }
    impl->pen_x = x + width + 1;
    impl->pen_y = y;
    impl->row_height = std::max(row_height, height);

    const float atlas_w = static_cast<float>(canvas.AtlasWidth());
    const float atlas_h = static_cast<float>(canvas.AtlasHeight());
    return AtlasRegion{
        .x = x,
        .y = y,
        .u0 = static_cast<float>(x) / atlas_w,
        .v0 = static_cast<float>(y) / atlas_h,
        .u1 = static_cast<float>(x + width) / atlas_w,
        .v1 = static_cast<float>(y + height) / atlas_h,
    };
}

void GlyphAtlas::RefreshFontMetrics() {
    impl->fonts.GetLineMetrics(impl->pixel_height, impl->line_height, impl->ascender);
}

float GlyphAtlas::LineHeight() const {
    return impl->line_height;
}

float GlyphAtlas::Ascender() const {
    return impl->ascender;
}

float MeasureText(GlyphAtlas& atlas, GpuCanvas& canvas, std::string_view utf8, float scale) {
    float width = 0.0f;
    std::size_t index = 0;
    while (index < utf8.size()) {
        const char32_t codepoint = DecodeUtf8(utf8, index);
        const GlyphMetrics* glyph = atlas.GetGlyph(canvas, codepoint, scale);
        if (glyph != nullptr) {
            width += glyph->advance;
        }
    }
    return width;
}

float DrawText(GpuCanvas& canvas, GlyphAtlas& atlas, float x, float y, std::string_view utf8,
              CanvasColor color, float scale) {
    const float start_x = std::round(x);
    float pen_x = start_x;
    const float baseline = std::round(y + atlas.Ascender() * scale);
    std::size_t index = 0;
    while (index < utf8.size()) {
        const char32_t codepoint = DecodeUtf8(utf8, index);
        const GlyphMetrics* glyph = atlas.GetGlyph(canvas, codepoint, scale);
        if (glyph == nullptr) {
            continue;
        }
        if (glyph->width > 0.0f && glyph->height > 0.0f) {
            canvas.DrawTexturedQuad(std::round(pen_x) + glyph->bearing_x,
                                    baseline - glyph->bearing_y, glyph->width, glyph->height,
                                    glyph->u0, glyph->v0, glyph->u1, glyph->v1, color);
        }
        pen_x += glyph->advance;
    }
    return pen_x - start_x;
}

std::vector<std::string> WrapText(GpuCanvas& canvas, GlyphAtlas& atlas, std::string_view text,
                                  float max_width) {
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t newline = text.find('\n', pos);
        const std::string_view paragraph =
            text.substr(pos, newline == std::string_view::npos ? std::string_view::npos
                                                                : newline - pos);
        pos = newline == std::string_view::npos ? text.size() + 1 : newline + 1;

        if (paragraph.empty()) {
            lines.emplace_back();
            continue;
        }
        std::size_t word_start = 0;
        std::string current_line;
        while (word_start < paragraph.size()) {
            const std::size_t word_end = paragraph.find(' ', word_start);
            const std::string_view word = paragraph.substr(
                word_start, word_end == std::string_view::npos ? std::string_view::npos
                                                                : word_end - word_start);
            std::string candidate = current_line.empty()
                                        ? std::string(word)
                                        : current_line + " " + std::string(word);
            if (current_line.empty() || MeasureText(atlas, canvas, candidate) <= max_width) {
                current_line = std::move(candidate);
            } else {
                lines.push_back(std::move(current_line));
                current_line = std::string(word);
            }
            word_start = word_end == std::string_view::npos ? paragraph.size() : word_end + 1;
        }
        lines.push_back(std::move(current_line));
    }
    return lines;
}

} // namespace SwitchFrontend
