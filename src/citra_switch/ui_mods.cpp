// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "citra_switch/ui_mods.h"

#include <algorithm>
#include <cstddef>
#include <string>

#include "citra_switch/library_mods.h"
#include "citra_switch/ui_input_bindings.h"
#include "citra_switch/ui_scroll.h"
#include "citra_switch/ui_strings.h"
#include "citra_switch/ui_theme.h"
#include "common/settings.h"

namespace SwitchFrontend {

namespace {

constexpr float kRowHeight = 48.0f;
constexpr float kRowPadding = 6.0f;

} // namespace

void UpdateModsScreen(UiModel& model, const MenuInput& input, GpuCanvas& canvas, GlyphAtlas& atlas,
                      float dt) {
    (void)dt;
    const UiPalette& palette = CurrentPalette();
    const float screen_w = static_cast<float>(canvas.Width());
    const float screen_h = static_cast<float>(canvas.Height());
    canvas.DrawQuad(0.0f, 0.0f, screen_w, screen_h, palette.bg);

    const float content_x = kContentPadding;
    const float row_w = screen_w - kContentPadding * 2.0f;
    float y = kContentPadding;

    const std::string title =
        model.mods_title.empty() ? Tr("gamedetails.action.mods") : model.mods_title;
    DrawText(canvas, atlas, content_x, y, title, palette.text);
    y += atlas.LineHeight() + kContentPadding * 0.5f;

    const int row_count = ModCount();

    if (row_count > 0) {
        model.hint_chips[0] = {PrimaryButtonLabel(MenuAction::Confirm), Tr("mods.toggle")};
        model.hint_chips[1] = {PrimaryButtonLabel(MenuAction::Cancel), Tr("hint.back")};
        model.hint_chip_count = 2;
    } else {
        model.hint_chips[0] = {PrimaryButtonLabel(MenuAction::Cancel), Tr("hint.back")};
        model.hint_chip_count = 1;
    }

    if (input.cancel) {
        PersistTitleMods();
        model.mods_open = false;
        return;
    }

    if (row_count == 0) {
        for (const std::string& line : WrapText(canvas, atlas, Tr("mods.empty"), row_w)) {
            DrawText(canvas, atlas, content_x, y, line, palette.text_dim);
            y += atlas.LineHeight();
        }
        return;
    }

    if (model.mods_row >= row_count) {
        model.mods_row = row_count - 1;
    }

    if (input.up && model.mods_row > 0) {
        --model.mods_row;
    }
    if (input.down && model.mods_row + 1 < row_count) {
        ++model.mods_row;
    }
    if (input.confirm) {
        ToggleMod(model.mods_row);
    }

    const float viewport_bottom = screen_h - kHintBarHeight - kContentPadding;
    const float viewport_h = viewport_bottom - y;
    const float row_step = kRowHeight + kRowPadding;
    const float selected_h = kRowHeight * kSelectedGrowth;
    const float content_h =
        static_cast<float>(row_count) * row_step - kRowPadding + selected_h - kRowHeight;
    UpdateScroll(model.mods_scroll, input, model.mods_row,
                 y + static_cast<float>(model.mods_row) * row_step, selected_h, content_x, y, row_w,
                 viewport_h, content_h - viewport_h);

    int tapped_row = -1;
    canvas.SetClipRect(content_x, y, row_w, viewport_h);
    float row_y = y - model.mods_scroll.offset;
    for (int i = 0; i < row_count; ++i) {
        const bool selected = i == model.mods_row;
        const float row_h = selected ? kRowHeight * kSelectedGrowth : kRowHeight;
        if (row_y + row_h >= y && row_y <= viewport_bottom) {
            if (input.touch_tap && input.touch_x >= content_x && input.touch_x < content_x + row_w &&
                input.touch_y >= std::max(y, row_y) &&
                input.touch_y < std::min(viewport_bottom, row_y + row_h)) {
                tapped_row = i;
            }
            if (selected) {
                canvas.DrawQuad(content_x, row_y, row_w, row_h, palette.surface_warm);
            }
            const float label_y = row_y + (row_h - atlas.LineHeight()) * 0.5f;
            DrawText(canvas, atlas, content_x + kContentPadding, label_y, ModName(i),
                    selected ? palette.text : palette.text_dim);
            std::string value = ModEnabled(i) ? Tr("common.on") : Tr("common.off");
            if (ModIsPlugin(i) && ModEnabled(i) &&
                !Settings::values.plugin_loader_enabled.GetValue()) {
                value = Tr("mods.plugin_loader_off");
            }
            const float value_width = MeasureText(atlas, canvas, value);
            DrawText(canvas, atlas, content_x + row_w - kContentPadding - value_width, label_y,
                    value, selected ? palette.accent : palette.text_dim);
        }
        row_y += row_h + kRowPadding;
    }
    canvas.ClearClipRect();

    if (tapped_row >= 0) {
        model.mods_row = tapped_row;
        ToggleMod(tapped_row);
    }
}

} // namespace SwitchFrontend
