// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "citra_switch/cheat_prompt.h"

#include <algorithm>
#include <cstddef>
#include <vector>

#include "citra_switch/keyboard_prompt.h"
#include "citra_switch/ui_strings.h"
#include "common/string_util.h"
#include "core/cheats/gateway_cheat.h"

namespace SwitchFrontend {

namespace {

constexpr int kMaxNameLength = 64;
constexpr int kMaxLineLength = 32;

} // namespace

std::optional<CheatDraft> PromptCheat(const std::string& initial_name,
                                      const std::string& initial_code) {
    const std::optional<std::string> typed_name =
        PromptKeyboard(Tr("cheats.name_title"), Tr("cheats.name_guide"), initial_name,
                       std::max(kMaxNameLength, static_cast<int>(initial_name.size())));
    if (!typed_name) {
        return std::nullopt;
    }
    CheatDraft draft;
    draft.name = Common::StripSpaces(*typed_name);
    if (draft.name.empty()) {
        return std::nullopt;
    }

    std::vector<std::string> existing_lines = Common::SplitString(initial_code, '\n');
    std::erase_if(existing_lines, [](const std::string& line) { return line.empty(); });

    int line_number = 1;
    for (std::size_t i = 0;; ++i) {
        const bool is_existing = i < existing_lines.size();
        std::string text = is_existing ? existing_lines[i] : std::string{};
        std::string guide = Tr(is_existing ? "cheats.guide_clear" : "cheats.guide_finish");
        std::optional<std::string> line;
        while (true) {
            const std::optional<std::string> typed =
                PromptKeyboard(Tr("cheats.code_line_prefix") + std::to_string(line_number), guide,
                               text, std::max(kMaxLineLength, static_cast<int>(text.size())));
            if (!typed) {
                return std::nullopt;
            }
            text = Common::StripSpaces(*typed);
            if (text.empty()) {
                break;
            }
            line = Cheats::GatewayCheat::NormalizeLine(text);
            if (line) {
                break;
            }
            guide = Tr("cheats.guide_invalid");
        }
        if (line) {
            draft.code += *line + '\n';
            ++line_number;
        } else if (!is_existing) {
            break;
        }
    }
    if (draft.code.empty()) {
        return std::nullopt;
    }
    return draft;
}

} // namespace SwitchFrontend
