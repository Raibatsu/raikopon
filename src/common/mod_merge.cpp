// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <sys/stat.h>
#include <fmt/format.h>

#include "common/file_util.h"
#include "common/logging/log.h"
#include "common/mod_merge.h"
#include "common/string_util.h"

namespace Common::ModMerge {

namespace {

std::mutex s_plugins_mutex;
std::vector<std::string> s_disabled_plugins;

constexpr int kMaxDepth = 32;
constexpr std::string_view kMarkerName = ".merged_mods";

struct SourceFile {
    std::string source;
    std::string relative;
    u64 size;
    s64 modified;
};

bool IsHidden(const std::string& name) {
    return name.empty() || name.front() == '.';
}

void CollectFiles(const std::string& dir, const std::string& relative, int depth,
                  std::vector<SourceFile>& out) {
    FileUtil::ForeachDirectoryEntry(
        nullptr, dir, [&](u64*, const std::string& parent, const std::string& name) {
            if (IsHidden(name)) {
                return true;
            }
            const std::string path = parent + name;
            if (FileUtil::IsDirectory(path)) {
                if (depth < kMaxDepth) {
                    CollectFiles(path + "/", relative + name + "/", depth + 1, out);
                }
                return true;
            }
            struct stat info {};
            const bool has_info = stat(path.c_str(), &info) == 0;
            out.push_back({path, relative + name, has_info ? static_cast<u64>(info.st_size) : 0,
                           has_info ? static_cast<s64>(info.st_mtime) : 0});
            return true;
        });
}

void CollectLooseContent(const std::string& title_mods_dir, std::vector<SourceFile>& out) {
    FileUtil::ForeachDirectoryEntry(
        nullptr, title_mods_dir, [&](u64*, const std::string& parent, const std::string& name) {
            if (IsHidden(name)) {
                return true;
            }
            const std::string path = parent + name;
            if (FileUtil::IsDirectory(path)) {
                if (IsModContentFolder(name)) {
                    CollectFiles(path + "/", name + "/", 1, out);
                }
                return true;
            }
            struct stat info {};
            const bool has_info = stat(path.c_str(), &info) == 0;
            out.push_back({path, name, has_info ? static_cast<u64>(info.st_size) : 0,
                           has_info ? static_cast<s64>(info.st_mtime) : 0});
            return true;
        });
}

} // namespace

bool IsModContentFolder(const std::string& name) {
    const std::string lower = Common::ToLower(name);
    return lower == "romfs" || lower == "romfs_ext" || lower == "exefs";
}

std::vector<std::string> ListNamedMods(const std::string& title_mods_dir) {
    std::vector<std::string> names;
    FileUtil::ForeachDirectoryEntry(
        nullptr, title_mods_dir, [&](u64*, const std::string& parent, const std::string& name) {
            if (!IsHidden(name) && !IsModContentFolder(name) &&
                FileUtil::IsDirectory(parent + name)) {
                names.push_back(name);
            }
            return true;
        });
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
        return Common::ToLower(a) < Common::ToLower(b);
    });
    return names;
}

std::vector<std::string> ListPlugins(const std::string& title_plugins_dir) {
    std::vector<std::string> names;
    FileUtil::ForeachDirectoryEntry(
        nullptr, title_plugins_dir, [&](u64*, const std::string& parent, const std::string& name) {
            if (!IsHidden(name) && Common::ToLower(name).ends_with(".3gx") &&
                !FileUtil::IsDirectory(parent + name)) {
                names.push_back(name);
            }
            return true;
        });
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
        return Common::ToLower(a) < Common::ToLower(b);
    });
    return names;
}

void SetDisabledPlugins(std::vector<std::string> names) {
    std::scoped_lock lock{s_plugins_mutex};
    s_disabled_plugins = std::move(names);
}

bool IsPluginDisabled(const std::string& name) {
    std::scoped_lock lock{s_plugins_mutex};
    return std::find(s_disabled_plugins.begin(), s_disabled_plugins.end(), name) !=
           s_disabled_plugins.end();
}

bool BuildStaging(const std::string& title_mods_dir, const std::vector<std::string>& enabled_mods,
                  const std::string& staging_dir) {
    std::vector<SourceFile> files;
    for (const std::string& name : enabled_mods) {
        CollectFiles(title_mods_dir + name + "/", "", 0, files);
    }
    CollectLooseContent(title_mods_dir, files);

    std::unordered_set<std::string> seen;
    std::erase_if(files, [&seen](const SourceFile& file) {
        return !seen.insert(Common::ToLower(file.relative)).second;
    });

    std::string signature = "v2\n";
    for (const SourceFile& file : files) {
        signature += fmt::format("{}|{}|{}\n", file.source, file.size, file.modified);
    }

    const std::string marker_path = staging_dir + std::string(kMarkerName);
    std::string existing;
    if (FileUtil::Exists(marker_path) && FileUtil::ReadFileToString(false, marker_path, existing) &&
        existing == signature) {
        return true;
    }

    if (FileUtil::IsDirectory(staging_dir)) {
        FileUtil::DeleteDirRecursively(staging_dir.substr(0, staging_dir.size() - 1));
    }
    FileUtil::CreateFullPath(staging_dir);

    bool complete = true;
    std::unordered_set<std::string> created;
    for (const SourceFile& file : files) {
        const std::string dest = staging_dir + file.relative;
        const std::string parent = dest.substr(0, dest.find_last_of('/') + 1);
        if (created.insert(parent).second) {
            FileUtil::CreateFullPath(parent);
        }
        if (!FileUtil::Copy(file.source, dest)) {
            LOG_ERROR(Common_Filesystem, "Failed to stage mod file {}", file.source);
            complete = false;
        }
    }
    if (complete) {
        FileUtil::WriteStringToFile(false, marker_path, signature);
    }
    LOG_INFO(Common_Filesystem, "Staged {} mod files from {} named mods into {}", files.size(),
             enabled_mods.size(), staging_dir);
    return complete;
}

} // namespace Common::ModMerge
