// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include "citra_switch/ingame_cheats.h"

#include <memory>
#include <optional>
#include <vector>

#include "citra_switch/cheat_prompt.h"
#include "core/cheats/cheat_base.h"
#include "core/cheats/cheats.h"
#include "core/cheats/gateway_cheat.h"
#include "core/core.h"
#include "core/loader/loader.h"

namespace SwitchFrontend {
namespace {

bool s_dirty = false;

Cheats::CheatEngine* GetCheatEngine() {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return nullptr;
    }
    return &system.CheatEngine();
}

} // namespace

int CheatCount() {
    auto* engine = GetCheatEngine();
    return engine ? static_cast<int>(engine->GetCheats().size()) : 0;
}

std::string CheatName(int index) {
    auto* engine = GetCheatEngine();
    if (!engine) {
        return "";
    }
    const auto cheats = engine->GetCheats();
    return index >= 0 && index < static_cast<int>(cheats.size()) ? cheats[index]->GetName() : "";
}

bool CheatEnabled(int index) {
    auto* engine = GetCheatEngine();
    if (!engine) {
        return false;
    }
    const auto cheats = engine->GetCheats();
    return index >= 0 && index < static_cast<int>(cheats.size()) && cheats[index]->IsEnabled();
}

void ToggleCheat(int index) {
    auto* engine = GetCheatEngine();
    if (!engine) {
        return;
    }
    const auto cheats = engine->GetCheats();
    if (index < 0 || index >= static_cast<int>(cheats.size())) {
        return;
    }
    cheats[index]->SetEnabled(!cheats[index]->IsEnabled());
    s_dirty = true;
    PersistCheats();
}

void PersistCheats() {
    if (!s_dirty) {
        return;
    }
    auto& system = Core::System::GetInstance();
    if (system.IsPoweredOn()) {
        u64 title_id = 0;
        system.GetAppLoader().ReadProgramId(title_id);
        system.CheatEngine().SaveCheatFile(title_id);
    }
    s_dirty = false;
}

int EditCheatFlow(int edit_index) {
    auto* engine = GetCheatEngine();
    if (!engine) {
        return -1;
    }

    std::shared_ptr<Cheats::CheatBase> original;
    if (edit_index >= 0) {
        const auto cheats = engine->GetCheats();
        if (edit_index >= static_cast<int>(cheats.size())) {
            return -1;
        }
        original = cheats[static_cast<std::size_t>(edit_index)];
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
        engine->UpdateCheat(static_cast<std::size_t>(edit_index), std::move(cheat));
    } else {
        result_index = CheatCount();
        engine->AddCheat(std::move(cheat));
    }
    s_dirty = true;
    PersistCheats();
    return result_index;
}

int DeleteCheatFlow(int index) {
    auto* engine = GetCheatEngine();
    if (!engine) {
        return index;
    }
    if (index < 0 || index >= CheatCount()) {
        return index;
    }
    engine->RemoveCheat(static_cast<std::size_t>(index));
    s_dirty = true;
    PersistCheats();
    return index;
}

} // namespace SwitchFrontend
