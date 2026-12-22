// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

namespace Common::ModMerge {

bool IsModContentFolder(const std::string& name);

std::vector<std::string> ListNamedMods(const std::string& title_mods_dir);

std::vector<std::string> ListPlugins(const std::string& title_plugins_dir);

void SetDisabledPlugins(std::vector<std::string> names);

bool IsPluginDisabled(const std::string& name);

bool BuildStaging(const std::string& title_mods_dir, const std::vector<std::string>& enabled_mods,
                  const std::string& staging_dir);

} // namespace Common::ModMerge
