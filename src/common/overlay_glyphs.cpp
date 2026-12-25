// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include <utility>

#include "common/overlay_glyphs.h"

namespace Common::OverlayGlyphs {

namespace {
std::mutex s_mutex;
Source s_source;
} // namespace

void SetSource(Source source) {
    std::scoped_lock lock{s_mutex};
    s_source = std::move(source);
}

bool Rasterize(char32_t codepoint, std::uint32_t pixel_size, Glyph& glyph) {
    std::scoped_lock lock{s_mutex};
    return s_source && s_source(codepoint, pixel_size, glyph);
}

} // namespace Common::OverlayGlyphs
