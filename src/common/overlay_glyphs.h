// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace Common::OverlayGlyphs {

struct Glyph {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    float bearing_x = 0.0f;
    float bearing_y = 0.0f;
    float advance = 0.0f;
    std::vector<std::uint8_t> coverage;
};

using Source = std::function<bool(char32_t codepoint, std::uint32_t pixel_size, Glyph& glyph)>;

void SetSource(Source source);
bool Rasterize(char32_t codepoint, std::uint32_t pixel_size, Glyph& glyph);

} // namespace Common::OverlayGlyphs
