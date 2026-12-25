// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <memory>

#include "common/overlay_glyphs.h"

namespace SwitchFrontend {

class FontFaces {
public:
    FontFaces();
    ~FontFaces();

    FontFaces(const FontFaces&) = delete;
    FontFaces& operator=(const FontFaces&) = delete;

    bool Init();
    void Shutdown();
    void SetLanguage(int cfg_language);
    bool Rasterize(char32_t codepoint, std::uint32_t pixel_size,
                   Common::OverlayGlyphs::Glyph& glyph);
    void GetLineMetrics(float pixel_height, float& line_height, float& ascender);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace SwitchFrontend
