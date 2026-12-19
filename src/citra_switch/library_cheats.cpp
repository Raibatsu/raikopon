// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "citra_switch/library_cheats.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

#include <fmt/format.h>

#include "citra_switch/cheat_prompt.h"
#include "citra_switch/ui_paths.h"
#include "common/file_util.h"
#include "core/cheats/cheat_base.h"
#include "core/cheats/gateway_cheat.h"

namespace SwitchFrontend {

namespace {

std::optional<std::uint64_t> s_loaded_title_id;
std::vector<std::shared_ptr<Cheats::CheatBase>> s_cheats;
bool s_dirty = false;

std::string CheatFilePath(std::uint64_t title_id) {
    const std::string cheat_dir = FileUtil::GetUserPath(FileUtil::UserPath::CheatsDir);
    return fmt::format("{}{:016X}.txt", cheat_dir, title_id);
}

} // namespace

void LoadLibraryCheats(std::uint64_t title_id) {
    if (s_loaded_title_id.has_value() && *s_loaded_title_id == title_id) {
        return;
    }
    s_loaded_title_id = title_id;
    s_cheats = Cheats::GatewayCheat::LoadFile(CheatFilePath(title_id));
    s_dirty = false;
}

int LibraryCheatCount() {
    return static_cast<int>(s_cheats.size());
}

std::string LibraryCheatName(int index) {
    return index >= 0 && index < static_cast<int>(s_cheats.size()) ? s_cheats[static_cast<std::size_t>(index)]->GetName()
                                                                    : "";
}

bool LibraryCheatEnabled(int index) {
    return index >= 0 && index < static_cast<int>(s_cheats.size()) &&
          s_cheats[static_cast<std::size_t>(index)]->IsEnabled();
}

void ToggleLibraryCheat(int index) {
    if (index < 0 || index >= static_cast<int>(s_cheats.size())) {
        return;
    }
    Cheats::CheatBase& cheat = *s_cheats[static_cast<std::size_t>(index)];
    cheat.SetEnabled(!cheat.IsEnabled());
    s_dirty = true;
    PersistLibraryCheats();
}

void PersistLibraryCheats() {
    if (!s_dirty || !s_loaded_title_id.has_value()) {
        return;
    }
    const std::string cheat_dir = FileUtil::GetUserPath(FileUtil::UserPath::CheatsDir);
    if (!FileUtil::IsDirectory(cheat_dir)) {
        FileUtil::CreateDir(cheat_dir);
    }
    const std::string filepath = CheatFilePath(*s_loaded_title_id);
    FileUtil::IOFile file(filepath, "w");
    for (const auto& cheat : s_cheats) {
        file.WriteString(cheat->ToString());
    }
    s_dirty = false;
}

int EditLibraryCheatFlow(int edit_index) {
    std::shared_ptr<Cheats::CheatBase> original;
    if (edit_index >= 0) {
        if (edit_index >= LibraryCheatCount()) {
            return -1;
        }
        original = s_cheats[static_cast<std::size_t>(edit_index)];
    }

    const std::optional<CheatDraft> draft = PromptCheat(original ? original->GetName() : "",
                                                        original ? original->GetCode() : "");
    if (!draft) {
        return -1;
    }

    auto cheat = std::make_shared<Cheats::GatewayCheat>(
        draft->name, draft->code, original ? original->GetComments() : std::string{});
    cheat->SetEnabled(original && original->IsEnabled());
    int result_index = edit_index;
    if (edit_index >= 0) {
        s_cheats[static_cast<std::size_t>(edit_index)] = std::move(cheat);
    } else {
        result_index = LibraryCheatCount();
        s_cheats.push_back(std::move(cheat));
    }
    s_dirty = true;
    PersistLibraryCheats();
    return result_index;
}

int DeleteLibraryCheatFlow(int index) {
    if (index < 0 || index >= LibraryCheatCount()) {
        return index;
    }
    s_cheats.erase(s_cheats.begin() + index);
    s_dirty = true;
    PersistLibraryCheats();
    return index;
}

} // namespace SwitchFrontend
