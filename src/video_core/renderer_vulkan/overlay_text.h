// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Vulkan {

class OverlayText {
public:
    static constexpr u32 ATLAS_SIZE = 1024;
    static constexpr float WHITE_UV = 2.0f / static_cast<float>(ATLAS_SIZE);

    struct Glyph {
        float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;
        float width = 0.0f, height = 0.0f;
        float bearing_x = 0.0f, bearing_y = 0.0f;
        float advance = 0.0f;
    };

    struct Region {
        u32 x0, y0, x1, y1;
    };

    OverlayText();

    void BeginFrame();
    const Glyph& GetGlyph(char32_t codepoint, float scale);
    float Measure(std::string_view text, float scale);
    std::pair<float, float> InkBounds(std::string_view text, float scale);
    std::vector<std::string> Wrap(std::string_view text, float scale, float max_width);
    std::optional<Region> TakeDirtyRegion();

    const std::vector<u8>& Pixels() const {
        return pixels;
    }

    static char32_t DecodeUtf8(std::string_view text, std::size_t& index);
    static float Baseline(float scale);

private:
    void Reset();
    bool Store(const std::vector<u8>& coverage, u32 width, u32 height, Glyph& glyph);

    std::vector<u8> pixels;
    std::unordered_map<u64, Glyph> glyphs;
    std::optional<Region> dirty;
    u32 pen_x = 0;
    u32 pen_y = 0;
    u32 row_height = 0;
    bool full = false;
};

} // namespace Vulkan
