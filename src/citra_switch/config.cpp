// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <ctime>
#include <memory>
#include <sstream>
#include <string>
#include <INIReader.h>
#include "common/file_util.h"
#include "common/logging/backend.h"
#include "common/logging/filter.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "citra_switch/config.h"
#include "citra_switch/default_ini.h"
#include "citra_switch/input.h"
#include "core/hle/service/service.h"
#include "core/system_titles.h"

namespace {

constexpr const char* kDefaultUserDir = "sdmc:/switch/azahar/";

constexpr const char* kUserDirPointer = "sdmc:/switch/azahar/user_dir.txt";

constexpr const char* kDefaultRomsDir = "sdmc:/switch/azahar/roms/";

std::string WithTrailingSlash(std::string path) {
    if (!path.empty() && path.back() != '/') {
        path.push_back('/');
    }
    return path;
}

// Reads the pointer file or returns "" to use default.
std::string ReadUserDirPointer() {
    std::string contents;
    FileUtil::ReadFileToString(true, kUserDirPointer, contents);
    std::string path = WithTrailingSlash(Common::StripSpaces(contents));
    if (path == kDefaultUserDir) {
        return "";
    }
    return path;
}

void WriteUserDirPointer(const std::string& user_dir) {
    // Removing the stub rather than writing the default back keeps a default install clean.
    if (user_dir.empty() || user_dir == kDefaultUserDir) {
        FileUtil::Delete(kUserDirPointer);
        return;
    }
    FileUtil::CreateFullPath(kUserDirPointer);
    FileUtil::WriteStringToFile(true, kUserDirPointer, user_dir);
}

SwitchFrontend::SwitchPaths s_paths;
std::string s_active_user_dir;
std::string s_inserted_cartridge;
std::string s_artic_base_address;
SwitchFrontend::UpdateChannel s_update_channel = SwitchFrontend::UpdateChannel::Stable;
std::time_t s_last_auto_update_check = 0;

// Reads/Writes the SD-card config file
class Config {
public:
    Config() {
        config_loc = FileUtil::GetUserPath(FileUtil::UserPath::ConfigDir) + "config.ini";
        std::string ini_buffer;
        FileUtil::ReadFileToString(true, config_loc, ini_buffer);
        if (!ini_buffer.empty()) {
            config = std::make_unique<INIReader>(ini_buffer.c_str(), ini_buffer.size());
        }
        Reload();
    }

    void Reload() {
        LoadINI(DefaultINI::sConfigFile);
        ReadValues();
    }

    void Save() {
        FileUtil::CreateFullPath(config_loc);
        FileUtil::WriteStringToFile(true, config_loc, BuildINI());
        LOG_INFO(Config, "Saved config to {}", config_loc);
    }

    int LaunchCount() const {
        return launch_count;
    }

private:
    std::unique_ptr<INIReader> config;
    std::string config_loc;
    int launch_count = 0;

    bool LoadINI(const std::string& default_contents, bool retry = true) {
        if (config == nullptr || config->ParseError() < 0) {
            if (retry) {
                LOG_WARNING(Config, "Failed to load {}. Creating file from defaults...", config_loc);
                FileUtil::CreateFullPath(config_loc);
                FileUtil::WriteStringToFile(true, config_loc, default_contents);
                std::string ini_buffer;
                FileUtil::ReadFileToString(true, config_loc, ini_buffer);
                config = std::make_unique<INIReader>(ini_buffer.c_str(), ini_buffer.size());
                return LoadINI(default_contents, false);
            }
            LOG_ERROR(Config, "Failed to load config from {}", config_loc);
            return false;
        }
        LOG_INFO(Config, "Successfully loaded {}", config_loc);
        return true;
    }

    template <typename Type, bool ranged>
    void ReadSetting(const std::string& group, Settings::Setting<Type, ranged>& setting) {
        Type default_value = setting.GetDefault();
        if constexpr (std::is_integral_v<Type> && !std::is_same_v<Type, bool>) {
            if (group == "Renderer" &&
                setting.GetLabel() == Settings::values.factor_3d.GetLabel()) {
                default_value = static_cast<Type>(60);
            } else if (group == "Layout" &&
                       setting.GetLabel() == Settings::values.cardboard_x_shift.GetLabel()) {
                default_value = static_cast<Type>(35);
            } else if (group == "Layout" &&
                       setting.GetLabel() == Settings::values.cardboard_y_shift.GetLabel()) {
                default_value = static_cast<Type>(0);
            }
        }

        if constexpr (std::is_same_v<Type, std::string>) {
            std::string value = config->Get(group, setting.GetLabel(), default_value);
            setting = value.empty() ? default_value : std::move(value);
        } else if constexpr (std::is_same_v<Type, bool>) {
            setting = config->GetBoolean(group, setting.GetLabel(), default_value);
        } else if constexpr (std::is_floating_point_v<Type>) {
            setting = static_cast<Type>(config->GetReal(group, setting.GetLabel(), default_value));
        } else {
            setting = static_cast<Type>(config->GetInteger(
                group, setting.GetLabel(), static_cast<long>(default_value)));
        }
    }

    void ReadValues() {
        // Core
        ReadSetting("Core", Settings::values.use_cpu_jit);
        ReadSetting("Core", Settings::values.fastmem);
        ReadSetting("Core", Settings::values.cpu_clock_percentage);
        Settings::values.is_new_3ds =
            config->GetBoolean("Core", Settings::values.is_new_3ds.GetLabel(), false);
        ReadSetting("Core", Settings::values.plugin_loader_enabled);
        ReadSetting("Core", Settings::values.allow_plugin_loader);

        // Renderer
        ReadSetting("Renderer", Settings::values.graphics_api);
        ReadSetting("Renderer", Settings::values.use_gles);
        ReadSetting("Renderer", Settings::values.resolution_factor);
        ReadSetting("Renderer", Settings::values.use_vsync);
        ReadSetting("Renderer", Settings::values.async_gpu_emulation);
        ReadSetting("Renderer", Settings::values.strict_gpu_sync);
        ReadSetting("Renderer", Settings::values.async_shader_compilation);
        ReadSetting("Renderer", Settings::values.use_disk_shader_cache);
        ReadSetting("Renderer", Settings::values.use_hw_shader);
        ReadSetting("Renderer", Settings::values.use_ubershaders);
        // Deliberately not read from config.ini (unlike the other Renderer settings above/below) -
        // the row is hidden from the Settings UI and this setting is pinned off, since testing
        // found toggling it made no measurable difference (see docs/FORK_OVERVIEW.md). This also
        // resets anyone who had it on from earlier testing back to off.
        Settings::values.disable_pipeline_fast_path = false;
        ReadSetting("Renderer", Settings::values.skip_slow_draw);
        ReadSetting("Renderer", Settings::values.skip_texture_copy);
        ReadSetting("Renderer", Settings::values.skip_cpu_write);
        ReadSetting("Renderer", Settings::values.enable_compile_boost);
        ReadSetting("Renderer", Settings::values.enable_gpu_frame_log);
        ReadSetting("Renderer", Settings::values.show_fps);
        ReadSetting("Renderer", Settings::values.show_shader_compile_progress);
        ReadSetting("Renderer", Settings::values.use_shader_jit);
        ReadSetting("Renderer", Settings::values.texture_filter);
        ReadSetting("Renderer", Settings::values.fsr_sharpness);
        ReadSetting("Renderer", Settings::values.use_integer_scaling);
        ReadSetting("Renderer", Settings::values.filter_mode);
        ReadSetting("Renderer", Settings::values.render_3d);
        ReadSetting("Renderer", Settings::values.factor_3d);
        ReadSetting("Renderer", Settings::values.swap_eyes_3d);
        ReadSetting("Renderer", Settings::values.mono_render_option);
        ReadSetting("Renderer", Settings::values.cardboard_screen_size);
        ReadSetting("Renderer", Settings::values.cardboard_x_shift);
        ReadSetting("Renderer", Settings::values.cardboard_y_shift);
        ReadSetting("Renderer", Settings::values.disable_right_eye_render);
        ReadSetting("Renderer", Settings::values.top_screen_opacity);
        ReadSetting("Renderer", Settings::values.bottom_screen_opacity);

        ReadSetting("Layout", Settings::values.layout_option);
        ReadSetting("Layout", Settings::values.swap_screen);
        ReadSetting("Layout", Settings::values.upright_screen);
        ReadSetting("Layout", Settings::values.upright_screen_flipped);
        ReadSetting("Layout", Settings::values.small_screen_position);
        Settings::values.custom_top_x = 340;
        Settings::values.custom_top_y = 0;
        Settings::values.custom_top_width = 600;
        Settings::values.custom_top_height = 360;
        Settings::values.custom_bottom_x = 400;
        Settings::values.custom_bottom_y = 360;
        Settings::values.custom_bottom_width = 480;
        Settings::values.custom_bottom_height = 360;
        SwitchFrontend::SyncScreenLayoutIndex();

        // Utility
        ReadSetting("Utility", Settings::values.custom_textures);
        ReadSetting("Utility", Settings::values.preload_textures);
        ReadSetting("Utility", Settings::values.dump_textures);

        // System
        ReadSetting("System", Settings::values.region_value);

        // Miscellaneous
        ReadSetting("Miscellaneous", Settings::values.log_filter);
        ReadSetting("Miscellaneous", Settings::values.instant_debug_log);

        // The core expects every known service module to have an explicit setting and crashes if not.
        for (const auto& service_module : Service::service_module_map) {
            Settings::values.lle_modules.emplace(service_module.name, false);
        }

        s_paths.roms_dir =
            WithTrailingSlash(Common::StripSpaces(config->Get("Switch", "roms_dir", "")));
        if (s_paths.roms_dir.empty()) {
            s_paths.roms_dir = SwitchFrontend::GetDefaultRomsDir();
        }
        s_paths.scan_recursive = config->GetBoolean("Switch", "scan_recursive", true);
        s_inserted_cartridge =
            Common::StripSpaces(config->Get("Switch", "inserted_cartridge", ""));
        if (!s_inserted_cartridge.empty() && !FileUtil::Exists(s_inserted_cartridge)) {
            s_inserted_cartridge.clear();
        }
        s_artic_base_address =
            Common::StripSpaces(config->Get("Switch", "last_artic_base_addr", ""));
        s_update_channel = config->GetInteger("Switch", "update_channel", 0) == 1
                               ? SwitchFrontend::UpdateChannel::Experimental
                               : SwitchFrontend::UpdateChannel::Stable;
        s_last_auto_update_check =
            static_cast<std::time_t>(config->GetInteger("Switch", "last_auto_update_check", 0));
        Settings::values.use_artic_base_controller = config->GetBoolean(
            "Controls", Settings::values.use_artic_base_controller.GetLabel(), false);

        SwitchFrontend::SetPointerSource(static_cast<SwitchFrontend::PointerSource>(
            std::clamp<long>(config->GetInteger("Switch", "pointer_source", 0), 0,
                             SwitchFrontend::NumPointerSources - 1)));
        SwitchFrontend::SetGyroSensitivity(
            config->GetInteger("Switch", "gyro_sensitivity_x", 100),
            config->GetInteger("Switch", "gyro_sensitivity_y", 100));

        const long all_layouts = (1L << SwitchFrontend::GetScreenLayoutCount()) - 1;
        SwitchFrontend::SetLayoutCycleMask(static_cast<std::uint32_t>(
            config->GetInteger("Switch", "layout_cycle_mask", all_layouts)));

        SwitchFrontend::SetMovieThrottleClockPercentage(
            config->GetInteger("Switch", "movie_throttle_clock_percentage", 45));
        SwitchFrontend::SetMovieThrottleEnabled(
            config->GetBoolean("Switch", "movie_throttle_enabled", true));

        // Each control stores the index of the physical Switch button it drives.
        for (int i = 0; i < SwitchFrontend::NumMappableControls; ++i) {
            const auto control = static_cast<SwitchFrontend::MappableControl>(i);
            const int def = static_cast<int>(SwitchFrontend::DefaultMapping(control));
            const int raw =
                config->GetInteger("Controls", SwitchFrontend::ControlConfigKey(control), def);
            const int clamped = std::clamp(raw, 0, SwitchFrontend::NumBindingChoices - 1);
            SwitchFrontend::SetMapping(control,
                                       static_cast<SwitchFrontend::InputButton>(clamped));
        }
        SwitchFrontend::ApplyButtonMappings();

        launch_count = config->GetInteger("Switch", "launch_count", 0) + 1;
    }

    std::string BuildINI() const {
        std::ostringstream ss;
        const auto& v = Settings::values;

        ss << "[Core]\n";
        ss << "use_cpu_jit = " << (v.use_cpu_jit.GetValue() ? "true" : "false") << '\n';
        ss << "fastmem = " << (v.fastmem.GetValue() ? "true" : "false") << '\n';
        ss << "cpu_clock_percentage = " << v.cpu_clock_percentage.GetValue(true) << '\n';
        ss << "is_new_3ds = " << (v.is_new_3ds.GetValue(true) ? "true" : "false") << '\n';
        ss << v.plugin_loader_enabled.GetLabel() << " = "
           << (v.plugin_loader_enabled.GetValue() ? "true" : "false") << '\n';
        ss << v.allow_plugin_loader.GetLabel() << " = "
           << (v.allow_plugin_loader.GetValue() ? "true" : "false") << "\n\n";

        ss << "[Renderer]\n";
        ss << "graphics_api = " << static_cast<int>(v.graphics_api.GetValue(true)) << '\n';
        ss << "use_gles = " << (v.use_gles.GetValue() ? "true" : "false") << '\n';
        ss << "resolution_factor = " << v.resolution_factor.GetValue(true) << '\n';
        ss << "use_vsync = " << (v.use_vsync.GetValue(true) ? "true" : "false") << '\n';
        ss << "async_gpu_emulation = " << (v.async_gpu_emulation.GetValue(true) ? "true" : "false")
           << '\n';
        ss << "strict_gpu_sync = " << (v.strict_gpu_sync.GetValue(true) ? "true" : "false") << '\n';
        ss << "async_shader_compilation = "
           << (v.async_shader_compilation.GetValue(true) ? "true" : "false") << '\n';
        ss << "use_disk_shader_cache = " << (v.use_disk_shader_cache.GetValue(true) ? "true" : "false")
           << '\n';
        ss << "use_hw_shader = " << (v.use_hw_shader.GetValue(true) ? "true" : "false") << '\n';
        ss << "use_ubershaders = " << (v.use_ubershaders.GetValue(true) ? "true" : "false") << '\n';
        ss << "disable_pipeline_fast_path = "
           << (v.disable_pipeline_fast_path.GetValue(true) ? "true" : "false") << '\n';
        ss << "skip_slow_draw = " << (v.skip_slow_draw.GetValue(true) ? "true" : "false") << '\n';
        ss << "skip_texture_copy = " << (v.skip_texture_copy.GetValue(true) ? "true" : "false")
           << '\n';
        ss << "skip_cpu_write = " << (v.skip_cpu_write.GetValue(true) ? "true" : "false") << '\n';
        ss << "enable_compile_boost = " << (v.enable_compile_boost.GetValue(true) ? "true" : "false")
           << '\n';
        ss << "enable_gpu_frame_log = "
           << (v.enable_gpu_frame_log.GetValue() ? "true" : "false") << '\n';
        ss << "show_fps = " << (v.show_fps.GetValue(true) ? "true" : "false") << '\n';
        ss << "show_shader_compile_progress = "
           << (v.show_shader_compile_progress.GetValue() ? "true" : "false") << '\n';
        ss << "use_shader_jit = " << (v.use_shader_jit.GetValue() ? "true" : "false") << '\n';
        ss << "texture_filter = " << static_cast<int>(v.texture_filter.GetValue(true)) << '\n';
        ss << "fsr_sharpness = " << v.fsr_sharpness.GetValue(true) << '\n';
        ss << "use_integer_scaling = " << (v.use_integer_scaling.GetValue(true) ? "true" : "false")
           << '\n';
        ss << "filter_mode = " << (v.filter_mode.GetValue(true) ? "true" : "false") << '\n';
        ss << "render_3d = " << static_cast<int>(v.render_3d.GetValue(true)) << '\n';
        ss << "factor_3d = " << v.factor_3d.GetValue(true) << '\n';
        ss << "swap_eyes_3d = " << (v.swap_eyes_3d.GetValue(true) ? "true" : "false") << '\n';
        ss << "mono_render_option = " << static_cast<int>(v.mono_render_option.GetValue(true)) << '\n';
        ss << "cardboard_screen_size = " << v.cardboard_screen_size.GetValue() << '\n';
        ss << "cardboard_x_shift = " << v.cardboard_x_shift.GetValue() << '\n';
        ss << "cardboard_y_shift = " << v.cardboard_y_shift.GetValue() << '\n';
        ss << "disable_right_eye_render = "
           << (v.disable_right_eye_render.GetValue(true) ? "true" : "false") << '\n';
        ss << "top_screen_opacity = " << v.top_screen_opacity.GetValue(true) << '\n';
        ss << "bottom_screen_opacity = " << v.bottom_screen_opacity.GetValue(true) << "\n\n";

        ss << "[Layout]\n";
        ss << v.layout_option.GetLabel() << " = "
           << static_cast<int>(v.layout_option.GetValue(true)) << '\n';
        ss << v.swap_screen.GetLabel() << " = "
           << (v.swap_screen.GetValue(true) ? "true" : "false") << '\n';
        ss << v.upright_screen.GetLabel() << " = "
           << (v.upright_screen.GetValue(true) ? "true" : "false") << '\n';
        ss << v.upright_screen_flipped.GetLabel() << " = "
           << (v.upright_screen_flipped.GetValue(true) ? "true" : "false") << '\n';
        ss << v.small_screen_position.GetLabel() << " = "
           << static_cast<int>(v.small_screen_position.GetValue(true)) << "\n\n";

        ss << "[Utility]\n";
        ss << "custom_textures = " << (v.custom_textures.GetValue(true) ? "true" : "false") << '\n';
        ss << "preload_textures = " << (v.preload_textures.GetValue(true) ? "true" : "false") << '\n';
        ss << "dump_textures = " << (v.dump_textures.GetValue(true) ? "true" : "false") << "\n\n";

        ss << "[System]\n";
        ss << "region_value = " << v.region_value.GetValue(true) << "\n\n";

        ss << "[Miscellaneous]\n";
        ss << "log_filter = " << v.log_filter.GetValue() << '\n';
        ss << v.instant_debug_log.GetLabel() << " = "
           << (v.instant_debug_log.GetValue() ? "true" : "false") << "\n\n";

        ss << "[Switch]\n";
        ss << "roms_dir = " << s_paths.roms_dir << '\n';
        ss << "scan_recursive = " << (s_paths.scan_recursive ? "true" : "false") << '\n';
        ss << "inserted_cartridge = " << s_inserted_cartridge << '\n';
        ss << "last_artic_base_addr = " << s_artic_base_address << '\n';
        ss << "update_channel = "
           << (s_update_channel == SwitchFrontend::UpdateChannel::Experimental ? 1 : 0) << '\n';
        ss << "last_auto_update_check = " << static_cast<long long>(s_last_auto_update_check)
           << '\n';
        ss << "pointer_source = " << static_cast<int>(SwitchFrontend::GetPointerSource()) << '\n';
        ss << "gyro_sensitivity_x = " << SwitchFrontend::GetGyroSensitivityX() << '\n';
        ss << "gyro_sensitivity_y = " << SwitchFrontend::GetGyroSensitivityY() << '\n';
        ss << "layout_cycle_mask = " << SwitchFrontend::GetLayoutCycleMask() << '\n';
        ss << "movie_throttle_clock_percentage = "
           << SwitchFrontend::GetMovieThrottleClockPercentage() << '\n';
        ss << "movie_throttle_enabled = "
           << (SwitchFrontend::GetMovieThrottleEnabled() ? "true" : "false") << '\n';
        ss << "launch_count = " << launch_count << "\n\n";

        ss << "[Controls]\n";
        ss << "use_artic_base_controller = "
           << (Settings::values.use_artic_base_controller.GetValue() ? "true" : "false") << '\n';
        for (int i = 0; i < SwitchFrontend::NumMappableControls; ++i) {
            const auto control = static_cast<SwitchFrontend::MappableControl>(i);
            ss << SwitchFrontend::ControlConfigKey(control) << " = "
               << static_cast<int>(SwitchFrontend::GetMapping(control)) << '\n';
        }

        return ss.str();
    }
};

// Kept alive past Bootstrap() so the menu can re-save settings while preserving launch_count.
std::unique_ptr<Config> s_config;

} // namespace

namespace SwitchFrontend {

int Bootstrap() {
    // Resolve the Raika Azahar directory and create its standard subdirectories.
    FileUtil::SetUserPath(ReadUserDirPointer());
    s_active_user_dir = FileUtil::GetUserPath(FileUtil::UserPath::UserDir);
    s_paths.user_dir = s_active_user_dir;

#ifdef SWITCH_ENABLE_LOGGING
    Common::Log::Initialize();
    Common::Log::Start();
#else
    Common::Log::Disable();
#endif

    s_config = std::make_unique<Config>();

#ifdef SWITCH_ENABLE_LOGGING
    Common::Log::Filter log_filter;
    log_filter.ParseFilterString(Settings::values.log_filter.GetValue());
    Common::Log::SetGlobalFilter(log_filter);
#endif

    // Persist the bumped launch count and any defaulted settings for next time.
    s_config->Save();

    LOG_INFO(Frontend, "Raika Azahar launch #{}", s_config->LaunchCount());
    LOG_INFO(Frontend, "User directory: {}", s_active_user_dir);
    LOG_INFO(Frontend, "ROM directory: {} (recursive: {})", s_paths.roms_dir,
             s_paths.scan_recursive);
    LOG_INFO(Frontend, "Logging to: {}", FileUtil::GetUserPath(FileUtil::UserPath::LogDir));

    return s_config->LaunchCount();
}

const SwitchPaths& GetPaths() {
    return s_paths;
}

void SetPaths(const SwitchPaths& paths) {
    s_paths.roms_dir = WithTrailingSlash(paths.roms_dir);
    s_paths.scan_recursive = paths.scan_recursive;

    const std::string user_dir = WithTrailingSlash(paths.user_dir);
    if (user_dir != s_paths.user_dir) {
        s_paths.user_dir = user_dir;
        WriteUserDirPointer(user_dir);
        LOG_INFO(Frontend, "Raika Azahar directory set to {}, applies on the next launch",
                 user_dir);
    }
    SaveConfig();
}

const std::string& GetInsertedCartridge() {
    return s_inserted_cartridge;
}

void SetInsertedCartridge(const std::string& path) {
    s_inserted_cartridge = path;
    SaveConfig();
}

const std::string& GetArticBaseAddress() {
    return s_artic_base_address;
}

void SetArticBaseAddress(const std::string& address) {
    s_artic_base_address = Common::StripSpaces(address);
    SaveConfig();
}

UpdateChannel GetUpdateChannel() {
    return s_update_channel;
}

void SetUpdateChannel(UpdateChannel channel) {
    s_update_channel = channel;
    SaveConfig();
}

std::time_t GetLastAutoUpdateCheckTime() {
    return s_last_auto_update_check;
}

void SetLastAutoUpdateCheckTime(std::time_t time) {
    s_last_auto_update_check = time;
    SaveConfig();
}

SystemFileSetupState GetSystemFileSetupState() {
    const auto [old3ds, new3ds] = Core::AreSystemTitlesInstalled();
    return {.old3ds = old3ds, .new3ds = new3ds};
}

void PrepareSystemFileSetup(SystemFileSetupMode mode) {
    Core::UninstallSystemFiles(mode == SystemFileSetupMode::Old3ds
                                   ? Core::SystemTitleSet::Old3ds
                                   : Core::SystemTitleSet::New3ds);
}

bool GetUseArticBaseController() {
    return Settings::values.use_artic_base_controller.GetValue();
}

void SetUseArticBaseController(bool enabled) {
    Settings::values.use_artic_base_controller = enabled;
    SaveConfig();
}

const std::string& GetActiveUserDir() {
    return s_active_user_dir;
}

std::string GetDefaultUserDir() {
    return kDefaultUserDir;
}

std::string GetDefaultRomsDir() {
    return kDefaultRomsDir;
}

void SaveConfig() {
    if (s_config) {
        s_config->Save();
    }
}

void Shutdown() {
    s_config.reset();
    Common::Log::Stop();
}

} // namespace SwitchFrontend
