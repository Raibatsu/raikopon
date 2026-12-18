// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>

namespace SwitchFrontend {

struct CheatDraft {
    std::string name;
    std::string code;
};

std::optional<CheatDraft> PromptCheat(const std::string& initial_name,
                                      const std::string& initial_code);

} // namespace SwitchFrontend
