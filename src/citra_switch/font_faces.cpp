// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <switch.h>

#include "citra_switch/config.h"
#include "citra_switch/font_faces.h"

namespace SwitchFrontend {

struct FontFaces::Impl {
    FT_Library library = nullptr;
    FT_Face face = nullptr;
    std::vector<FT_Face> fallback_faces;
    bool pl_initialized = false;
    int current_language = -1;
};

FontFaces::FontFaces() : impl(std::make_unique<Impl>()) {}

FontFaces::~FontFaces() {
    Shutdown();
}

bool FontFaces::Init() {
    if (FT_Init_FreeType(&impl->library) != 0) {
        return false;
    }

    if (FT_New_Face(impl->library, "romfs:/GoogleSansFlex_24pt-Regular.ttf", 0, &impl->face) != 0) {
        impl->face = nullptr;
    }

    if (R_SUCCEEDED(plInitialize(PlServiceType_User))) {
        impl->pl_initialized = true;
        SetLanguage(1);
    }

    return impl->face != nullptr || !impl->fallback_faces.empty();
}

void FontFaces::SetLanguage(int cfg_language) {
    if (!impl->pl_initialized || impl->current_language == cfg_language) {
        return;
    }
    impl->current_language = cfg_language;

    for (FT_Face face : impl->fallback_faces) {
        FT_Done_Face(face);
    }
    impl->fallback_faces.clear();

    const auto load_font_data = [&](const PlFontData& font_data) {
        FT_Face fallback_face = nullptr;
        if (FT_New_Memory_Face(impl->library, static_cast<const FT_Byte*>(font_data.address),
                               static_cast<FT_Long>(font_data.size), 0, &fallback_face) == 0) {
            impl->fallback_faces.push_back(fallback_face);
        }
    };

    PlFontData standard{};
    if (R_SUCCEEDED(plGetSharedFontByType(&standard, PlSharedFontType_Standard))) {
        load_font_data(standard);
    }

    int set_language = cfg_language;
    if (set_language < 0 || set_language > static_cast<int>(::SetLanguage_ZHTW)) {
        set_language = static_cast<int>(::SetLanguage_ENUS);
    }
    u64 language_code = 0;
    Result make_code_result = setInitialize();
    if (R_SUCCEEDED(make_code_result)) {
        make_code_result =
            setMakeLanguageCode(static_cast<::SetLanguage>(set_language), &language_code);
        setExit();
    }
    if (R_FAILED(make_code_result)) {
        ProbeLog(("setMakeLanguageCode(" + std::to_string(set_language) +
                 ") failed: 0x" + std::to_string(make_code_result))
                     .c_str());
        return;
    }

    std::array<PlFontData, PlSharedFontType_Total> fonts{};
    s32 total_fonts = 0;
    const Result get_font_result = plGetSharedFont(
        language_code, fonts.data(), static_cast<s32>(fonts.size()), &total_fonts);
    if (R_FAILED(get_font_result)) {
        ProbeLog(("plGetSharedFont(0x" + std::to_string(language_code) +
                 ") failed: 0x" + std::to_string(get_font_result))
                     .c_str());
        return;
    }
    for (s32 i = 0; i < total_fonts; ++i) {
        const PlFontData& font_data = fonts[static_cast<std::size_t>(i)];
        if (font_data.type == static_cast<u32>(PlSharedFontType_Standard)) {
            continue;
        }
        load_font_data(font_data);
    }
}

void FontFaces::Shutdown() {
    if (impl->face != nullptr) {
        FT_Done_Face(impl->face);
        impl->face = nullptr;
    }
    for (FT_Face face : impl->fallback_faces) {
        FT_Done_Face(face);
    }
    impl->fallback_faces.clear();
    if (impl->library != nullptr) {
        FT_Done_FreeType(impl->library);
        impl->library = nullptr;
    }
    if (impl->pl_initialized) {
        plExit();
        impl->pl_initialized = false;
    }
    impl->current_language = -1;
}

bool FontFaces::Rasterize(char32_t codepoint, std::uint32_t pixel_size,
                          Common::OverlayGlyphs::Glyph& glyph) {
    FT_Face active_face = nullptr;
    FT_UInt glyph_index = 0;
    if (impl->face != nullptr) {
        glyph_index = FT_Get_Char_Index(impl->face, static_cast<FT_ULong>(codepoint));
        if (glyph_index != 0) {
            active_face = impl->face;
        }
    }
    for (std::size_t i = 0; active_face == nullptr && i < impl->fallback_faces.size(); ++i) {
        glyph_index = FT_Get_Char_Index(impl->fallback_faces[i], static_cast<FT_ULong>(codepoint));
        if (glyph_index != 0) {
            active_face = impl->fallback_faces[i];
        }
    }

    if (active_face == nullptr) {
        glyph.width = glyph.height = std::max(2u, pixel_size * 3 / 5);
        glyph.bearing_x = 1.0f;
        glyph.bearing_y = static_cast<float>(glyph.height);
        glyph.advance = static_cast<float>(glyph.width) + 2.0f;
        glyph.coverage.assign(static_cast<std::size_t>(glyph.width) * glyph.height, 0);
        for (std::uint32_t row = 0; row < glyph.height; ++row) {
            for (std::uint32_t col = 0; col < glyph.width; ++col) {
                if (row == 0 || col == 0 || row + 1 == glyph.height || col + 1 == glyph.width) {
                    glyph.coverage[static_cast<std::size_t>(row) * glyph.width + col] = 255;
                }
            }
        }
    } else {
        if (FT_Set_Pixel_Sizes(active_face, 0, pixel_size) != 0 ||
            FT_Load_Glyph(active_face, glyph_index, FT_LOAD_RENDER) != 0) {
            return false;
        }
        const FT_GlyphSlot slot = active_face->glyph;
        const FT_Bitmap& bitmap = slot->bitmap;
        glyph.width = bitmap.width;
        glyph.height = bitmap.rows;
        glyph.bearing_x = static_cast<float>(slot->bitmap_left);
        glyph.bearing_y = static_cast<float>(slot->bitmap_top);
        glyph.advance = static_cast<float>(slot->advance.x) / 64.0f;
        const std::size_t pitch = static_cast<std::size_t>(std::abs(bitmap.pitch));
        glyph.coverage.resize(static_cast<std::size_t>(glyph.width) * glyph.height);
        for (std::uint32_t row = 0; row < glyph.height; ++row) {
            std::memcpy(glyph.coverage.data() + static_cast<std::size_t>(row) * glyph.width,
                        bitmap.buffer + row * pitch, glyph.width);
        }
    }
    return true;
}

void FontFaces::GetLineMetrics(float pixel_height, float& line_height, float& ascender) {
    line_height = pixel_height;
    ascender = pixel_height;
    const FT_Face face =
        impl->face != nullptr ? impl->face
                              : (impl->fallback_faces.empty() ? nullptr : impl->fallback_faces[0]);
    if (face != nullptr && FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(pixel_height)) == 0) {
        line_height = static_cast<float>(face->size->metrics.height) / 64.0f;
        ascender = static_cast<float>(face->size->metrics.ascender) / 64.0f;
    }
}

} // namespace SwitchFrontend
