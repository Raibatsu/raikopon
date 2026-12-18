// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf (palindromicbreadloaf@tuta.com) & Raibatsu (hello@raibatsu.com) (added my name since its an original file but I'm not sure about the legality thingy. im a dev, not a lawyer)
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>

namespace SwitchFrontend {

std::optional<std::string> PromptKeyboard(const std::string& header, const std::string& guide,
                            const std::string& initial, int max_len);

} // namespace SwitchFrontend
