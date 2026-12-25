// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// Copyright(c) 2026: Raibatsu (hello@raibatsu.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>

#include <fmt/format.h>

#include "citra_switch/config.h"
#include "citra_switch/gametdb.h"
#include "citra_switch/input.h"
#include "citra_switch/menu_data.h"
#include "citra_switch/ui_strings.h"
#include "common/file_derived.h"
#include "common/file_util.h"
#include "common/shader_compile_stats.h"
#include "common/string_util.h"
#include "common/settings.h"
#include "common/zstd_compression.h"
#include "core/core.h"
#include "core/file_sys/cia_container.h"
#include "core/file_sys/title_metadata.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/cfg/cfg.h"
#include "core/hle/service/fs/archive.h"
#include "core/loader/loader.h"
#include "core/loader/smdh.h"

namespace SwitchFrontend {

namespace {

constexpr std::uint64_t kTidHighMask = 0xFFFFFFFF00000000ULL;
constexpr std::uint64_t kTidHighApplication = 0x0004000000000000ULL;
constexpr std::uint64_t kTidHighDemo = 0x0004000200000000ULL;
constexpr std::uint64_t kTidHighUpdate = 0x0004000E00000000ULL;
constexpr std::uint64_t kTidHighDlc = 0x0004008C00000000ULL;

constexpr std::array<std::uint64_t, 2> kLibraryTidHighs{kTidHighApplication, kTidHighDemo};

bool IsHiddenEntry(const std::string& virtual_name) {
    return !virtual_name.empty() && virtual_name.front() == '.';
}

std::uint32_t Rgb565ToRgba8888(std::uint16_t c) {
    const std::uint32_t r5 = (c >> 11) & 0x1F;
    const std::uint32_t g6 = (c >> 5) & 0x3F;
    const std::uint32_t b5 = c & 0x1F;
    const std::uint32_t r = (r5 << 3) | (r5 >> 2);
    const std::uint32_t g = (g6 << 2) | (g6 >> 4);
    const std::uint32_t b = (b5 << 3) | (b5 >> 2);
    return 0xFF000000u | (b << 16) | (g << 8) | r;
}

std::string CleanTitle(const std::array<char16_t, 0x80>& raw) {
    std::u16string u16{raw.data(),
                       std::char_traits<char16_t>::length(raw.data()) > raw.size()
                           ? raw.size()
                           : std::char_traits<char16_t>::length(raw.data())};
    std::string out = Common::UTF16ToUTF8(u16);
    for (char& ch : out) {
        if (ch == '\n' || ch == '\r' || ch == '\t') {
            ch = ' ';
        }
    }
    std::string collapsed;
    collapsed.reserve(out.size());
    bool prev_space = false;
    for (char ch : out) {
        const bool space = ch == ' ';
        if (space && prev_space) {
            continue;
        }
        collapsed.push_back(ch);
        prev_space = space;
    }
    while (!collapsed.empty() && collapsed.back() == ' ') {
        collapsed.pop_back();
    }
    return collapsed;
}

void FillFromSmdh(GameEntry& entry, const Loader::SMDH& smdh) {
    using Language = Loader::SMDH::TitleLanguage;
    const auto title = CleanTitle(smdh.GetLongTitle(Language::English));
    if (!title.empty()) {
        entry.title = title;
    }
    const auto& pub = smdh.titles[static_cast<std::size_t>(Language::English)].publisher;
    entry.publisher = Common::UTF16ToUTF8(
        std::u16string{pub.data(), std::char_traits<char16_t>::length(pub.data())});

    const std::vector<u16> icon = smdh.GetIcon(true);
    if (icon.size() == 48 * 48) {
        entry.icon_size = 48;
        entry.icon.resize(icon.size());
        std::transform(icon.begin(), icon.end(), entry.icon.begin(), Rgb565ToRgba8888);
    }
}

} // namespace

std::string GameTdbGameId(const std::string& product_code) {
    const std::size_t dash = product_code.rfind('-');
    if (dash == std::string::npos || dash + 1 >= product_code.size()) {
        return {};
    }
    return product_code.substr(dash + 1);
}

namespace {

bool TryLoad(const std::string& path, const std::string& fallback_title, GameEntry& entry) {
    std::unique_ptr<Loader::AppLoader> loader = Loader::GetLoader(path);
    if (!loader) {
        return false;
    }
    bool is_executable = false;
    if (loader->IsExecutable(is_executable) != Loader::ResultStatus::Success || !is_executable) {
        return false;
    }

    entry.path = path;
    entry.title = fallback_title;
    entry.file_type = Loader::GetFileTypeString(loader->GetFileType(), loader->IsFileCompressed());
    entry.insertable = loader->GetFileType() == Loader::FileType::CCI;
    loader->ReadProgramId(entry.program_id);
    loader->ReadProductCode(entry.product_code);

    std::vector<u8> smdh_buffer;
    const Loader::ResultStatus icon_result = loader->ReadIcon(smdh_buffer);
    if (icon_result == Loader::ResultStatus::ErrorEncrypted) {
        entry.encrypted = true;
    } else if (icon_result == Loader::ResultStatus::Success &&
               Loader::IsValidSMDH(smdh_buffer)) {
        Loader::SMDH smdh;
        std::memcpy(&smdh, smdh_buffer.data(), sizeof(Loader::SMDH));
        FillFromSmdh(entry, smdh);
    }
    return true;
}

void DeleteMatchingFiles(const std::string& directory, const std::string& needle, int& count) {
    FileUtil::ForeachDirectoryEntry(
        nullptr, directory,
        [&needle, &count](u64*, const std::string& dir, const std::string& virtual_name) {
            const std::string path = dir + virtual_name;
            if (FileUtil::IsDirectory(path)) {
                DeleteMatchingFiles(path + '/', needle, count);
                return true;
            }
            if (virtual_name.find(needle) != std::string::npos && FileUtil::Delete(path)) {
                ++count;
            }
            return true;
        });
}

void ScanDirectory(const std::string& directory, std::vector<GameEntry>& out, int depth,
                   bool recursive) {
    if (depth > 4) {
        return;
    }
    FileUtil::ForeachDirectoryEntry(
        nullptr, directory,
        [&out, depth, recursive](u64*, const std::string& dir, const std::string& virtual_name) {
            if (IsHiddenEntry(virtual_name)) {
                return true;
            }
            const std::string path = dir + virtual_name;
            if (FileUtil::IsDirectory(path)) {
                if (recursive) {
                    ScanDirectory(path + '/', out, depth + 1, recursive);
                }
                return true;
            }
            GameEntry entry;
            if (TryLoad(path, std::string{FileUtil::GetFilename(path)}, entry)) {
                out.push_back(std::move(entry));
            }
            return true;
        });
}

bool ParseTidLow(const std::string& name, std::uint32_t& out) {
    if (name.size() != 8) {
        return false;
    }
    std::uint32_t value = 0;
    for (const char c : name) {
        int digit;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            return false;
        }
        value = (value << 4) | static_cast<std::uint32_t>(digit);
    }
    out = value;
    return true;
}

void ScanInstalled(std::vector<GameEntry>& out) {
    const std::string title_root = Service::AM::GetMediaTitlePath(Service::FS::MediaType::SDMC);
    for (const std::uint64_t high : kLibraryTidHighs) {
        const std::string dir = fmt::format("{}{:08x}/", title_root, high >> 32);
        FileUtil::ForeachDirectoryEntry(
            nullptr, dir,
            [&out, high](u64*, const std::string& parent, const std::string& virtual_name) {
                if (!FileUtil::IsDirectory(parent + virtual_name)) {
                    return true;
                }
                std::uint32_t low = 0;
                if (!ParseTidLow(virtual_name, low)) {
                    return true;
                }
                const std::uint64_t tid = high | low;
                const std::string content =
                    Service::AM::GetTitleContentPath(Service::FS::MediaType::SDMC, tid);
                if (content.empty() || !FileUtil::Exists(content)) {
                    return true;
                }
                GameEntry entry;
                if (!TryLoad(content, fmt::format("{:016X}", tid), entry)) {
                    return true;
                }
                entry.installed = true;
                if (entry.program_id == 0) {
                    entry.program_id = tid;
                }
                out.push_back(std::move(entry));
                return true;
            });
    }
}

bool ReadCiaEntry(const std::string& path, CiaEntry& entry) {
    std::unique_ptr<FileUtil::IOFileBase> file = std::make_unique<FileUtil::IOFile>(path, "rb");
    if (!file->IsOpen()) {
        return false;
    }
    entry.compressed = FileUtil::Z3DSReadIOFile::GetUnderlyingFileMagic(file.get()) != std::nullopt;
    if (entry.compressed) {
        file = std::make_unique<FileUtil::Z3DSReadIOFile>(std::move(file));
    }

    std::vector<u8> header(FileSys::CIA_HEADER_SIZE);
    if (file->ReadBytes(header.data(), header.size()) != header.size()) {
        return false;
    }
    FileSys::CIAContainer container;
    if (container.LoadHeader(header) != Loader::ResultStatus::Success) {
        return false;
    }

    std::vector<u8> tmd(container.GetTitleMetadataSize());
    if (file->ReadAtBytes(tmd.data(), tmd.size(), container.GetTitleMetadataOffset()) !=
            tmd.size() ||
        container.LoadTitleMetadata(tmd) != Loader::ResultStatus::Success) {
        return false;
    }

    entry.program_id = container.GetTitleMetadata().GetTitleID();
    entry.kind = ClassifyTitle(entry.program_id);
    entry.version = container.GetTitleMetadata().GetTitleVersion();
    return true;
}

struct InstalledTmd {
    std::uint16_t version{};
    int content_count{};
};

std::optional<InstalledTmd> ReadInstalledTmd(std::uint64_t tid) {
    FileSys::TitleMetadata tmd;
    const std::string path =
        Service::AM::GetTitleMetadataPath(Service::AM::GetTitleMediaType(tid), tid);
    if (tmd.Load(path) != Loader::ResultStatus::Success) {
        return std::nullopt;
    }
    return InstalledTmd{tmd.GetTitleVersion(), static_cast<int>(tmd.GetContentCount())};
}

} // namespace

TitleKind ClassifyTitle(std::uint64_t program_id) {
    switch (program_id & kTidHighMask) {
    case kTidHighApplication:
        return TitleKind::Application;
    case kTidHighDemo:
        return TitleKind::Demo;
    case kTidHighUpdate:
        return TitleKind::Update;
    case kTidHighDlc:
        return TitleKind::AddOnContent;
    default:
        break;
    }
    return Service::AM::GetTitleMediaType(program_id) == Service::FS::MediaType::NAND
               ? TitleKind::System
               : TitleKind::Other;
}

std::string TitleKindName(TitleKind kind) {
    switch (kind) {
    case TitleKind::Application:
        return Tr("titlekind.game");
    case TitleKind::Demo:
        return Tr("titlekind.demo");
    case TitleKind::Update:
        return Tr("titlekind.update");
    case TitleKind::AddOnContent:
        return Tr("titlekind.dlc");
    case TitleKind::System:
        return Tr("titlekind.system");
    default:
        return Tr("titlekind.other");
    }
}

std::string FormatTitleVersion(std::uint16_t version) {
    return fmt::format("v{}.{}.{} ({})", (version >> 10) & 0x3F, (version >> 4) & 0x3F,
                       version & 0xF, version);
}

TitleDetails GetTitleDetails(const GameEntry& entry) {
    TitleDetails details;
    details.program_id = entry.program_id;
    details.kind = ClassifyTitle(entry.program_id);
    if (entry.program_id == 0) {
        return details;
    }

    if (entry.installed) {
        if (const std::optional<InstalledTmd> tmd = ReadInstalledTmd(entry.program_id)) {
            details.has_base_version = true;
            details.base_version = tmd->version;
        }
    }
    if (details.kind != TitleKind::Application && details.kind != TitleKind::Demo) {
        return details;
    }

    const std::uint64_t low = entry.program_id & 0xFFFFFFFFULL;
    if (const std::optional<InstalledTmd> tmd = ReadInstalledTmd(kTidHighUpdate | low)) {
        details.has_update = true;
        details.update_version = tmd->version;
    }
    if (const std::optional<InstalledTmd> tmd = ReadInstalledTmd(kTidHighDlc | low)) {
        details.has_dlc = true;
        details.dlc_contents = tmd->content_count;
    }
    return details;
}

bool GetInstalledVersion(std::uint64_t program_id, std::uint16_t& version) {
    const std::optional<InstalledTmd> tmd = ReadInstalledTmd(program_id);
    if (!tmd) {
        return false;
    }
    version = tmd->version;
    return true;
}

std::vector<CiaEntry> ListCiaFiles(const std::string& directory) {
    std::vector<CiaEntry> out;
    FileUtil::ForeachDirectoryEntry(
        nullptr, directory,
        [&out](u64*, const std::string& dir, const std::string& virtual_name) {
            if (IsHiddenEntry(virtual_name)) {
                return true;
            }
            const std::string path = dir + virtual_name;
            if (FileUtil::IsDirectory(path)) {
                return true;
            }
            std::string extension;
            Common::SplitPath(path, nullptr, nullptr, &extension);
            extension = Common::ToLower(extension);
            if (extension != ".cia" && extension != ".zcia") {
                return true;
            }
            CiaEntry entry;
            entry.name = virtual_name;
            entry.path = path;
            entry.size = FileUtil::GetSize(path);
            entry.readable = ReadCiaEntry(path, entry);
            out.push_back(std::move(entry));
            return true;
        });
    std::sort(out.begin(), out.end(), [](const CiaEntry& a, const CiaEntry& b) {
        return Common::ToLower(a.name) < Common::ToLower(b.name);
    });
    return out;
}

InstallResult InstallCia(const std::string& path,
                         const std::function<void(std::size_t, std::size_t)>& progress) {
    const Common::ShaderCompileStats::ScopedCpuBoost boost;
    const Service::AM::InstallStatus status = Service::AM::InstallCIA(
        path, [&progress](std::size_t written, std::size_t total) {
            if (progress) {
                progress(written, total);
            }
        });
    switch (status) {
    case Service::AM::InstallStatus::Success:
        return InstallResult::Success;
    case Service::AM::InstallStatus::ErrorFileNotFound:
        return InstallResult::FileNotFound;
    case Service::AM::InstallStatus::ErrorFailedToOpenFile:
        return InstallResult::FailedToOpen;
    case Service::AM::InstallStatus::ErrorAborted:
        return InstallResult::Aborted;
    case Service::AM::InstallStatus::ErrorEncrypted:
        return InstallResult::Encrypted;
    default:
        return InstallResult::Invalid;
    }
}

std::string InstallResultText(InstallResult result) {
    switch (result) {
    case InstallResult::Success:
        return Tr("install.result.installed");
    case InstallResult::FileNotFound:
        return Tr("install.result.file_not_found");
    case InstallResult::FailedToOpen:
        return Tr("install.result.cant_open");
    case InstallResult::Aborted:
        return Tr("install.result.aborted");
    case InstallResult::Encrypted:
        return Tr("install.result.encrypted");
    default:
        return Tr("install.result.invalid_cia");
    }
}

int ClearShaderCache(std::uint64_t program_id) {
    const std::string needle = fmt::format("{:016X}", program_id);
    const std::string shader_dir = FileUtil::GetUserPath(FileUtil::UserPath::ShaderDir);
    int count = 0;
    DeleteMatchingFiles(shader_dir, needle, count);
    return count;
}

std::vector<GameEntry> ScanGames() {
    const SwitchPaths& paths = GetPaths();
    FileUtil::CreateFullPath(paths.roms_dir);

    std::vector<GameEntry> games;
    ScanDirectory(paths.roms_dir, games, 0, paths.scan_recursive);
    ScanInstalled(games);

    std::sort(games.begin(), games.end(), [](const GameEntry& a, const GameEntry& b) {
        return Common::ToLower(a.title) < Common::ToLower(b.title);
    });
    return games;
}

std::vector<DirEntry> ListSubdirectories(const std::string& directory) {
    std::vector<DirEntry> out;
    FileUtil::ForeachDirectoryEntry(
        nullptr, directory,
        [&out](u64*, const std::string& dir, const std::string& virtual_name) {
            if (IsHiddenEntry(virtual_name)) {
                return true;
            }
            const std::string path = dir + virtual_name;
            if (FileUtil::IsDirectory(path)) {
                out.push_back(DirEntry{virtual_name, path + '/'});
            }
            return true;
        });
    std::sort(out.begin(), out.end(), [](const DirEntry& a, const DirEntry& b) {
        return Common::ToLower(a.name) < Common::ToLower(b.name);
    });
    return out;
}

std::string ParentDirectory(const std::string& directory) {
    if (directory.size() <= 1) {
        return "";
    }
    const std::size_t sep = directory.find_last_of('/', directory.size() - 2);
    if (sep == std::string::npos) {
        return "";
    }
    return directory.substr(0, sep + 1);
}

bool EnsureDirectory(const std::string& directory) {
    return FileUtil::CreateFullPath(directory) && FileUtil::IsDirectory(directory);
}

namespace {
int s_cached_language = -1;

// Service::CFG::Module::GetSystemLanguage() silently re-adjusts the stored language to match
// whatever title is currently loaded whenever the Region setting is Auto (see
// UpdatePreferredRegionCode() in core/hle/service/cfg/cfg.cpp) - correct for what a real game
// boot needs, but wrong for "what language did the user pick for the launcher's own menus and
// GameTDB text", which must stay exactly what was picked regardless of which title happens to be
// on screen. Seeded once from the real CFG value, then only ever updated by SetMenuSettings()
// below - never re-derived from the (possibly auto-adjusted) CFG state again.
int CachedLanguage() {
    if (s_cached_language < 0) {
        s_cached_language = static_cast<int>(
            Service::CFG::GetModule(Core::System::GetInstance())->GetSystemLanguage());
    }
    return s_cached_language;
}
} // namespace

MenuSettings GetMenuSettings() {
    const auto& v = Settings::values;
    return MenuSettings{
        .resolution_factor = static_cast<int>(v.resolution_factor.GetValue()),
        .layout_preset = GetScreenLayoutIndex(),
        .use_vsync = v.use_vsync.GetValue(),
        .async_gpu_emulation = v.async_gpu_emulation.GetValue(),
        .strict_gpu_sync = v.strict_gpu_sync.GetValue(),
        .async_shader_compilation = v.async_shader_compilation.GetValue(),
        .use_disk_shader_cache = v.use_disk_shader_cache.GetValue(),
        .use_hw_shader = v.use_hw_shader.GetValue(),
        .use_ubershaders = v.use_ubershaders.GetValue(),
        .disable_pipeline_fast_path = v.disable_pipeline_fast_path.GetValue(),
        .skip_slow_draw = v.skip_slow_draw.GetValue(),
        .skip_texture_copy = v.skip_texture_copy.GetValue(),
        .skip_cpu_write = v.skip_cpu_write.GetValue(),
        .enable_compile_boost = v.enable_compile_boost.GetValue(),
        .enable_gpu_frame_log = v.enable_gpu_frame_log.GetValue(),
        .disable_right_eye_render = v.disable_right_eye_render.GetValue(),
        .texture_filter = static_cast<int>(v.texture_filter.GetValue()),
        .fsr_sharpness = v.fsr_sharpness.GetValue(),
        .use_integer_scaling = v.use_integer_scaling.GetValue(),
        .filter_mode = v.filter_mode.GetValue(),
        .show_fps = v.show_fps.GetValue(),
        .show_shader_compile_progress = v.show_shader_compile_progress.GetValue(),
        .custom_textures = v.custom_textures.GetValue(),
        .preload_textures = v.preload_textures.GetValue(),
        .dump_textures = v.dump_textures.GetValue(),
        .cpu_clock_percentage = static_cast<int>(v.cpu_clock_percentage.GetValue()),
        .movie_throttle_clock_percentage = GetMovieThrottleClockPercentage(),
        .movie_throttle_enabled = GetMovieThrottleEnabled(),
        .gametdb_enabled = GetGameTdbEnabled(),
        .is_new_3ds = v.is_new_3ds.GetValue(),
        .plugin_loader_enabled = v.plugin_loader_enabled.GetValue(),
        .allow_plugin_loader = v.allow_plugin_loader.GetValue(),
        .use_cpu_jit = v.use_cpu_jit.GetValue(),
        .fastmem = v.fastmem.GetValue(),
        .region_value = static_cast<int>(v.region_value.GetValue()),
        .language = CachedLanguage(),
        .graphics_api = static_cast<int>(Settings::GetWorkingGraphicsAPI()),
        .pointer_source = static_cast<int>(GetPointerSource()),
        .gyro_sensitivity_x = GetGyroSensitivityX(),
        .gyro_sensitivity_y = GetGyroSensitivityY(),
        .layout_cycle_mask = GetLayoutCycleMask(),
    };
}

MenuSettings DefaultMenuSettings() {
    const auto& v = Settings::values;
    const int layout_count = GetScreenLayoutCount();
    const std::uint32_t all_layouts = layout_count >= 32 ? 0xFFFFFFFFu : (1u << layout_count) - 1;
    return MenuSettings{
        .resolution_factor = static_cast<int>(v.resolution_factor.GetDefault()),
        .layout_preset = 0,
        .use_vsync = v.use_vsync.GetDefault(),
        // Switch-tuned defaults below - deliberately not v.X.GetDefault() (the shared
        // common/settings.h compile-time default every frontend, including desktop, would get).
        // Only affects the "Reset to Default" target and the off-default row highlighting; a
        // fresh config.ini's actual boot values still come from default_ini.h (PalindromicBreadLoaf's
        // file - untouched, would need a full rewrite per this project's copyright rule to change).
        .async_gpu_emulation = false,
        .strict_gpu_sync = v.strict_gpu_sync.GetDefault(),
        .async_shader_compilation = true,
        .use_disk_shader_cache = true,
        .use_hw_shader = true,
        .use_ubershaders = false,
        .disable_pipeline_fast_path = v.disable_pipeline_fast_path.GetDefault(),
        .skip_slow_draw = false,
        .skip_texture_copy = false,
        .skip_cpu_write = false,
        .enable_compile_boost = false,
        .enable_gpu_frame_log = v.enable_gpu_frame_log.GetDefault(),
        .disable_right_eye_render = true,
        .texture_filter = static_cast<int>(v.texture_filter.GetDefault()),
        .fsr_sharpness = v.fsr_sharpness.GetDefault(),
        .use_integer_scaling = v.use_integer_scaling.GetDefault(),
        .filter_mode = v.filter_mode.GetDefault(),
        .show_fps = v.show_fps.GetDefault(),
        .show_shader_compile_progress = v.show_shader_compile_progress.GetDefault(),
        .custom_textures = v.custom_textures.GetDefault(),
        .preload_textures = v.preload_textures.GetDefault(),
        .dump_textures = v.dump_textures.GetDefault(),
        .cpu_clock_percentage = static_cast<int>(v.cpu_clock_percentage.GetDefault()),
        .movie_throttle_clock_percentage = 45,
        .movie_throttle_enabled = true,
        .gametdb_enabled = false,
        .is_new_3ds = false,
        .plugin_loader_enabled = false,
        .allow_plugin_loader = true,
        .use_cpu_jit = true,
        .fastmem = true,
        .region_value = static_cast<int>(v.region_value.GetDefault()),
        .language = CachedLanguage(),
        .graphics_api = static_cast<int>(Settings::GetWorkingGraphicsAPI()),
        .pointer_source = 0,
        .gyro_sensitivity_x = 100,
        .gyro_sensitivity_y = 100,
        .layout_cycle_mask = all_layouts,
    };
}

void ApplyMenuSettings(const MenuSettings& s) {
    auto& v = Settings::values;
    v.resolution_factor = static_cast<u32>(std::clamp(s.resolution_factor, 0, 10));
    if (s.layout_preset != GetScreenLayoutIndex()) {
        SetScreenLayoutPreset(s.layout_preset);
    }
    v.use_vsync = s.use_vsync;
    v.async_gpu_emulation = s.async_gpu_emulation;
    v.strict_gpu_sync = s.strict_gpu_sync;
    v.async_shader_compilation = s.async_shader_compilation;
    v.use_disk_shader_cache = s.use_disk_shader_cache;
    v.use_hw_shader = s.use_hw_shader;
    v.use_ubershaders = s.use_ubershaders;
    v.disable_pipeline_fast_path = s.disable_pipeline_fast_path;
    v.skip_slow_draw = s.skip_slow_draw;
    v.skip_texture_copy = s.skip_texture_copy;
    v.skip_cpu_write = s.skip_cpu_write;
    v.enable_compile_boost = s.enable_compile_boost;
    v.enable_gpu_frame_log = s.enable_gpu_frame_log;
    v.disable_right_eye_render = s.disable_right_eye_render;
    v.texture_filter = static_cast<Settings::TextureFilter>(std::clamp(s.texture_filter, 0, 6));
    v.fsr_sharpness = s.fsr_sharpness;
    v.use_integer_scaling = s.use_integer_scaling;
    v.filter_mode = s.filter_mode;
    v.show_fps = s.show_fps;
    v.show_shader_compile_progress = s.show_shader_compile_progress;
    v.custom_textures = s.custom_textures;
    v.preload_textures = s.preload_textures;
    v.dump_textures = s.dump_textures;
    v.cpu_clock_percentage = std::clamp(s.cpu_clock_percentage, 5, 400);
    SetMovieThrottleClockPercentage(s.movie_throttle_clock_percentage);
    SetMovieThrottleEnabled(s.movie_throttle_enabled);
    SetGameTdbEnabled(s.gametdb_enabled);
    v.is_new_3ds = s.is_new_3ds;
    v.plugin_loader_enabled = s.plugin_loader_enabled;
    v.allow_plugin_loader = s.allow_plugin_loader;
    v.use_cpu_jit = s.use_cpu_jit;
    v.fastmem = s.fastmem;
    v.region_value = std::clamp(s.region_value, -1, 6);
    SetPointerSource(static_cast<PointerSource>(std::clamp(s.pointer_source, 0, NumPointerSources - 1)));
    SetGyroSensitivity(s.gyro_sensitivity_x, s.gyro_sensitivity_y);
    SetLayoutCycleMask(s.layout_cycle_mask);

    s_cached_language = std::clamp(s.language, 0, 11);

    auto cfg = Service::CFG::GetModule(Core::System::GetInstance());
    const auto language = static_cast<Service::CFG::SystemLanguage>(std::clamp(s.language, 0, 11));
    if (cfg->GetSystemLanguage() != language) {
        cfg->SetSystemLanguage(language);
        cfg->UpdateConfigNANDSavegame();
    }
}

void SetMenuSettings(const MenuSettings& s) {
    ApplyMenuSettings(s);
    SaveConfig();
}

} // namespace SwitchFrontend
