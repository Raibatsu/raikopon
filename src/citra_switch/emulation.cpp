// SPDX-FileCopyrightText: Azahar Emulator Project
// Copyright(c) 2026: PalindromicBreadLoaf (palindromicbreadloaf@tuta.com)
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <string>
#include <thread>

#include "citra_switch/applets/swkbd.h"
#include "citra_switch/config.h"
#include "citra_switch/emu_window.h"
#include "citra_switch/game_settings.h"
#include "common/file_util.h"
#include "common/horizon_thread.h"
#include "common/logging/backend.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/shader_compile_stats.h"
#include "core/cheats/cheats.h"
#include "core/core.h"
#include "core/frontend/applets/default_applets.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/thread.h"
#include "core/hle/kernel/wait_object.h"
#include "core/loader/loader.h"
#include "core/perf_stats.h"
#include "video_core/gpu.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"

namespace SwitchFrontend {

namespace {

const char* ThreadStatusName(Kernel::ThreadStatus status) {
    switch (status) {
    case Kernel::ThreadStatus::Running:
        return "Running";
    case Kernel::ThreadStatus::Ready:
        return "Ready";
    case Kernel::ThreadStatus::WaitArb:
        return "WaitArb";
    case Kernel::ThreadStatus::WaitSleep:
        return "WaitSleep";
    case Kernel::ThreadStatus::WaitIPC:
        return "WaitIPC";
    case Kernel::ThreadStatus::WaitSynchAny:
        return "WaitSynchAny";
    case Kernel::ThreadStatus::WaitSynchAll:
        return "WaitSynchAll";
    case Kernel::ThreadStatus::WaitHleEvent:
        return "WaitHleEvent";
    case Kernel::ThreadStatus::Dormant:
        return "Dormant";
    case Kernel::ThreadStatus::Dead:
        return "Dead";
    }
    return "Unknown";
}

void LogGuestThreads(Core::System& system) {
    for (u32 core = 0; core < system.GetNumCores(); ++core) {
        for (const auto& thread : system.Kernel().GetThreadManager(core).GetThreadList()) {
            std::string waits;
            for (const auto& object : thread->wait_objects) {
                if (object) {
                    waits += fmt::format(" [{} '{}']", object->GetTypeName(), object->GetName());
                }
            }
            LOG_WARNING(Frontend,
                        "Stall: core={} thread={} '{}' prio={} status={} pc={:08X} lr={:08X} "
                        "sp={:08X} arb={:08X} waits={}",
                        core, thread->GetThreadId(), thread->GetName(), thread->GetPriority(),
                        ThreadStatusName(thread->status), thread->context.GetProgramCounter(),
                        thread->context.GetLinkRegister(), thread->context.GetStackPointer(),
                        thread->wait_address, waits);
        }
    }
}

void LogTelemetry(Core::System& system, int& idle_reports) {
    constexpr double MiB = 1024.0 * 1024.0;
    const auto stats = system.GetLastPerfStats();
    LOG_INFO(Frontend,
             "Telemetry: mem_used={:.0f}MiB mem_total={:.0f}MiB speed={:.0f}% game_fps={:.1f} "
             "sys_fps={:.1f} frame={:.2f}ms gpu={:.2f}ms swap={:.2f}ms svc={:.2f}ms ipc={:.2f}ms "
             "heap={:.1f}MiB",
             static_cast<double>(Common::Horizon::GetUsedMemorySize()) / MiB,
             static_cast<double>(Common::Horizon::GetTotalMemorySize()) / MiB,
             stats.emulation_speed * 100.0, stats.game_fps, stats.system_fps,
             stats.time_vblank_interval * 1000.0, stats.time_gpu * 1000.0,
             stats.time_swap * 1000.0, stats.time_hle_svc * 1000.0,
             stats.time_hle_ipc * 1000.0,
             static_cast<double>(Common::Horizon::GetHeapInUseSize()) / MiB);

    if (stats.game_fps > 0.0) {
        idle_reports = 0;
    } else if (++idle_reports == 2) {
        LOG_WARNING(Frontend, "Stall: no new game frame for about 10 seconds");
        LogGuestThreads(system);
    }
}

std::thread s_emu_thread;
std::atomic<bool> s_stop{true};
// Set true once system.Load succeeds.
// This lets the menu tell a crash/bad ROM apart from a clean exit.
std::atomic<bool> s_load_ok{false};
std::atomic<bool> s_artic_disconnected{false};
// Layout requests originate on the frontend thread and are consumed by the sole GPU producer.
std::atomic<bool> s_layout_update_pending{false};

// Guards the pause-wait handshake below — closes the lost-wakeup window between a waiter
// checking the predicate and actually going to sleep. Does not "protect" s_paused's value
// (that's atomic); it exists purely for the wait/notify pairing.
std::mutex s_pause_mutex;
std::condition_variable s_pause_cv;
// True while EmuThread should stop calling RunLoop() and block instead.
std::atomic<bool> s_paused{false};
bool s_auto_muted = false;

constexpr s32 kMovieThrottleClockMin = 10;
constexpr s32 kMovieThrottleClockMax = 100;
// Percentage the Core Clock is throttled to while a movie-library CRO reports playback is
// active (see RegisterMovieCpuThrottle). Adjustable from the quick menu — see
// Get/SetMovieThrottleClockPercentage below.
std::atomic<s32> s_movie_throttle_clock_percentage{45};
// Whether the throttle hack is applied at all. Adjustable from the quick menu — see
// Get/SetMovieThrottleEnabled below.
std::atomic<bool> s_movie_throttle_enabled{true};
// True while a throttle this hack applied is still in effect, i.e. Core Clock has actually been
// overridden and is waiting to be restored. Tracked separately from s_movie_throttle_enabled so
// toggling the hack off mid-playback doesn't skip restoring a clock override already in place.
std::atomic<bool> s_movie_throttle_active{false};
// The player's own Core Clock setting, captured when a video starts so it can be restored
// exactly (rather than hardcoding 100%) once the video ends.
s32 s_saved_cpu_clock_percentage = 100;

// MVD (the 3DS's real video-decode service) is unimplemented — see
// core/hle/service/mvd/mvd_std.cpp — and at least some titles' movie sequences never call it at
// all, so this instead reacts to core/hle/service/ldr_ro/ldr_ro.cpp loading/unloading a CRO named
// "MovieLib".
// Directly drives the same "Core Clock" Settings-page value the player can already set by hand
// (menu.cpp's "CPU Clock" row), so it reads correctly if checked mid-playback, then restores
// whatever it was set to before.
void RegisterMovieCpuThrottle(Core::System& system) {
    system.RegisterMoviePlaybackStateChanged([&system](bool playing) {
        if (playing) {
            if (!s_movie_throttle_enabled.load(std::memory_order_relaxed)) {
                return;
            }
            const s32 throttle_percentage =
                s_movie_throttle_clock_percentage.load(std::memory_order_relaxed);
            s_saved_cpu_clock_percentage = Settings::values.cpu_clock_percentage.GetValue();
            Settings::values.cpu_clock_percentage = throttle_percentage;
            system.ApplySettings();
            s_movie_throttle_active.store(true, std::memory_order_relaxed);
            LOG_INFO(Frontend, "Movie playback started: throttling Core Clock to {}%",
                     throttle_percentage);
        } else {
            if (!s_movie_throttle_active.exchange(false, std::memory_order_relaxed)) {
                return;
            }
            Settings::values.cpu_clock_percentage = s_saved_cpu_clock_percentage;
            system.ApplySettings();
            LOG_INFO(Frontend, "Movie playback ended: restoring Core Clock to {}%",
                     s_saved_cpu_clock_percentage);
        }
    });
}

// The screen arrangements R3 cycles through.
struct ScreenLayoutPreset {
    Settings::LayoutOption layout;
    bool swap_screen;
    bool upright_screen;
    bool upright_flipped;
    Settings::SmallScreenPosition small_screen_position;
    const char* name;
};

constexpr std::array<ScreenLayoutPreset, 10> s_layout_presets{{
    {Settings::LayoutOption::Default, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Vertical stack"},
    {Settings::LayoutOption::SideScreen, false, false, false,
     Settings::SmallScreenPosition::MiddleRight, "Side by side"},
    {Settings::LayoutOption::LargeScreen, false, false, false,
     Settings::SmallScreenPosition::MiddleRight, "Large top, small bottom"},
    {Settings::LayoutOption::LargeScreen, true, false, false,
     Settings::SmallScreenPosition::MiddleRight, "Large bottom, small top"},
    {Settings::LayoutOption::TopScreenOnly, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Top screen only"},
    {Settings::LayoutOption::BottomScreenOnly, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Bottom screen only"},
    {Settings::LayoutOption::Default, false, true, false,
     Settings::SmallScreenPosition::BottomRight, "Vertical stack (rotate console)"},
    {Settings::LayoutOption::HybridScreen, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Hybrid screen"},
    {Settings::LayoutOption::Default, false, true, true,
     Settings::SmallScreenPosition::BottomRight, "Vertical stack (rotate console other way)"},
    // Free-form rects from custom_top_*/custom_bottom_*, arranged by the touch layout editor.
    {Settings::LayoutOption::CustomLayout, false, false, false,
     Settings::SmallScreenPosition::BottomRight, "Custom"},
}};

// Kept consistent with Settings so the first press advances past the boot default.
std::size_t s_layout_index = 0;

// Bitmask of presets R3 cycles through. Bit i set means preset i is in the rotation.
std::atomic<std::uint32_t> s_layout_cycle_mask{(1u << s_layout_presets.size()) - 1};

// Applies the preset at s_layout_index and requests a framebuffer relayout.
void ApplyCurrentLayout() {
    const ScreenLayoutPreset& preset = s_layout_presets[s_layout_index];
    Settings::values.layout_option = preset.layout;
    Settings::values.swap_screen = preset.swap_screen;
    Settings::values.upright_screen = preset.upright_screen;
    Settings::values.upright_screen_flipped = preset.upright_flipped;
    Settings::values.small_screen_position = preset.small_screen_position;
    s_layout_update_pending.store(true, std::memory_order_release);
    LOG_INFO(Frontend, "Screen layout: {}", preset.name);
}

// Points s_layout_index at whichever preset matches the live settings, so the name the menus
// report stays truthful after a swap lands on another preset's arrangement.
void SyncLayoutIndex() {
    const auto& v = Settings::values;
    for (std::size_t i = 0; i < s_layout_presets.size(); ++i) {
        const ScreenLayoutPreset& preset = s_layout_presets[i];
        if (preset.layout == v.layout_option.GetValue() &&
            preset.swap_screen == v.swap_screen.GetValue() &&
            preset.upright_screen == v.upright_screen.GetValue() &&
            preset.upright_flipped == v.upright_screen_flipped.GetValue() &&
            preset.small_screen_position == v.small_screen_position.GetValue()) {
            s_layout_index = i;
            return;
        }
    }
    const auto same_layout =
        std::find_if(s_layout_presets.begin(), s_layout_presets.end(), [&](const auto& preset) {
            return preset.layout == v.layout_option.GetValue();
        });
    if (same_layout != s_layout_presets.end()) {
        s_layout_index = static_cast<std::size_t>(same_layout - s_layout_presets.begin());
    }
}

/// Returns true if `path` is a 3DS title.
bool IsLoadableRom(const std::string& path) {
    try {
        auto loader = Loader::GetLoader(path);
        if (!loader) {
            return false;
        }
        bool executable = false;
        return loader->IsExecutable(executable) == Loader::ResultStatus::Success && executable;
    } catch (const std::exception& e) {
        LOG_WARNING(Frontend, "Exception probing '{}' for loadability: {}", path, e.what());
        return false;
    }
}

/// Picks a ROM to boot
std::string ResolveRomPath(const std::string& rom_arg) {
    if (!rom_arg.empty()) {
        if (IsLoadableRom(rom_arg)) {
            return rom_arg;
        }
        LOG_WARNING(Frontend, "ROM argument '{}' is not a loadable 3DS title", rom_arg);
    }

    const std::string roms_dir = FileUtil::GetUserPath(FileUtil::UserPath::UserDir) + "roms/";
    FileUtil::CreateFullPath(roms_dir);

    std::string found;
    FileUtil::ForeachDirectoryEntry(
        nullptr, roms_dir,
        [&found](u64*, const std::string& directory, const std::string& virtual_name) {
            if (!found.empty() || (!virtual_name.empty() && virtual_name.front() == '.')) {
                return true;
            }
            const std::string path = directory + virtual_name;
            if (!FileUtil::IsDirectory(path) && IsLoadableRom(path)) {
                found = path;
            }
            return true;
        });
    return found;
}

void EmuThread(std::string path) {
    if (!Common::Horizon::PinCurrentThread(2)) {
        LOG_WARNING(Frontend, "Failed to pin emulation thread to core 2");
    }

    auto& system = Core::System::GetInstance();
    system.RegisterCoreLoopThreadId();
    EmuWindow_Switch* window = GetEmuWindow();
    if (!window) {
        LOG_CRITICAL(Frontend, "No EmuWindow available");
        s_stop = true;
        return;
    }

    // Mesa's Switch driver cannot reliably present renderbuffers across shared contexts
    window->MakeCurrent();

    u64 program_id = 0;
    try {
        {
            const Common::ShaderCompileStats::ScopedCpuBoost boost;

            system.EjectCartridge();
            if (!GetInsertedCartridge().empty()) {
                system.InsertCartridge(GetInsertedCartridge());
            }

            system.CheatEngine().UnloadCheatFile();
            const Core::System::ResultStatus load_result = system.Load(*window, path);
            if (load_result != Core::System::ResultStatus::Success) {
                s_artic_disconnected =
                    load_result == Core::System::ResultStatus::ErrorArticDisconnected;
                LOG_CRITICAL(Frontend, "Failed to load ROM '{}' (error {})", path,
                             static_cast<int>(load_result));
                window->DoneCurrent();
                s_stop = true;
                return;
            }

            s_load_ok = true;

            system.GetAppLoader().ReadProgramId(program_id);
            // Applies any per-game overrides for the quick-menu-editable settings before
            // anything below reads them, so the game boots with the right values from frame 1.
            BeginGameOverrides(program_id);
            system.GPU().ApplyPerProgramSettings(program_id);

            // Load any cached disk shaders
            system.GPU().Renderer().Rasterizer()->LoadDefaultDiskResources(
                s_stop,
                [](VideoCore::LoadCallbackStage, std::size_t, std::size_t, const std::string&) {});
        }

        LOG_INFO(Frontend, "Emulation started (program id {:016X})", program_id);
        auto next_telemetry = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        int idle_reports = 0;
        while (!s_stop) {
            if (const auto now = std::chrono::steady_clock::now(); now >= next_telemetry) {
                next_telemetry = now + std::chrono::seconds(5);
                if (!s_paused.load(std::memory_order_relaxed)) {
#ifdef SWITCH_ENABLE_LOGGING
                    LogTelemetry(system, idle_reports);
#endif
                }
            }
            if (s_layout_update_pending.exchange(false, std::memory_order_acq_rel)) {
                system.GPU().UpdateCurrentFramebufferLayout();
                Core::PerfStats::game_frames_updated = true;
            }
            if (s_paused.load(std::memory_order_relaxed)) {
                {
                    std::unique_lock<std::mutex> lock(s_pause_mutex);
                    s_pause_cv.wait_for(lock, std::chrono::milliseconds(16), [] {
                        return !s_paused.load(std::memory_order_relaxed) ||
                               s_stop.load(std::memory_order_relaxed);
                    });
                }
                if (s_paused.load(std::memory_order_relaxed) &&
                    !s_stop.load(std::memory_order_relaxed)) {
                    system.GPU().SwapBuffers();
                }
                continue;
            }
            const Core::System::ResultStatus result = system.RunLoop();
            if (result == Core::System::ResultStatus::Success) {
                continue;
            }
            if (result == Core::System::ResultStatus::ShutdownRequested) {
                LOG_INFO(Frontend, "Guest requested shutdown");
            } else {
                s_artic_disconnected =
                    result == Core::System::ResultStatus::ErrorArticDisconnected;
                LOG_CRITICAL(Frontend, "Emulation halted: {} (error {})", system.GetStatusDetails(),
                             static_cast<int>(result));
            }
            break;
        }
    } catch (const std::exception& e) {
        // A malformed/encrypted ROM can drive the loader into an oversized allocation or
        // similar; without this, that exception would propagate out of the thread entry
        // point and call std::terminate(), hard-crashing the whole app instead of just
        // failing this one launch. s_load_ok is left as-is: if this fired before it was
        // set, LoadFailed() still correctly reports the launch as failed.
        LOG_CRITICAL(Frontend, "Emulation thread threw an exception loading/running '{}': {}", path,
                     e.what());
    }

    window->DoneCurrent();
    s_stop = true;
}

} // namespace

bool BootRom(const std::string& rom_arg) {
    const std::string path = ResolveRomPath(rom_arg);
    if (path.empty()) {
        LOG_CRITICAL(Frontend, "No loadable ROM found. Place a .3ds/.cci/.cxi/.3dsx in {}roms/",
                     FileUtil::GetUserPath(FileUtil::UserPath::UserDir));
        return false;
    }

    LOG_INFO(Frontend, "Booting ROM {}", path);

    s_load_ok = false;
    s_artic_disconnected = false;
    s_paused = false;
    auto& system = Core::System::GetInstance();
    FileUtil::SetCurrentRomPath(path);

    // Register the loader early so the core reuses it during Load.
    std::unique_ptr<Loader::AppLoader> app_loader;
    try {
        app_loader = Loader::GetLoader(path);
    } catch (const std::exception& e) {
        LOG_WARNING(Frontend, "Exception creating loader for '{}': {}", path, e.what());
    }
    if (app_loader) {
        system.RegisterAppLoaderEarly(app_loader);
    }

    system.ApplySettings();
    Settings::LogSettings();

    // Hand text input to Horizon's swkbd.
    Frontend::RegisterDefaultApplets(system);
    RegisterKeyboard(system);
    RegisterMovieCpuThrottle(system);

    // Transfer ownership of the window context from the main thread to the emulation thread.
    auto* window = GetEmuWindow();
    if (!window) {
        LOG_CRITICAL(Frontend, "No EmuWindow available");
        return false;
    }
    window->DoneCurrent();

    s_stop = false;
    s_emu_thread = std::thread(EmuThread, path);
    return true;
}

bool IsRunning() {
    return !s_stop;
}

void PauseEmulation() {
    if (s_stop || s_paused.load(std::memory_order_relaxed)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_pause_mutex);
        s_paused.store(true, std::memory_order_relaxed);
    }
    if (!Settings::values.audio_muted) {
        Settings::values.audio_muted = true;
        s_auto_muted = true;
    }
}

void ResumeEmulation() {
    if (!s_paused.load(std::memory_order_relaxed)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_pause_mutex);
        s_paused.store(false, std::memory_order_relaxed);
    }
    s_pause_cv.notify_all();
    if (s_auto_muted) {
        Settings::values.audio_muted = false;
        s_auto_muted = false;
    }
}

bool IsPaused() {
    return s_paused.load(std::memory_order_relaxed);
}

// Split from the libnx side of the probe because <switch.h> and core's headers can't coexist in
// one TU (Result/u128/Service all collide) - the framebuffer half lives in citra_switch.cpp.
// TEMPORARY diagnostic. Common::Log is asynchronous, so a hard crash right after a log call can
// kill the process before that line reaches disk. Common::Log::Stop() looked like the fix but is
// NOT a flush - it Close()s every backend (FileBackend::Close() sets enabled=false permanently)
// and Start() never reopens it, so the previous attempt's first "flush" silently blackholed every
// log call for the rest of the run - what looked like an instant crash was actually just the
// logger going dark. FileBackend::Write() already does a real file->Flush() for entries at
// Level::Error or above, with no Close() involved, so these checkpoints use LOG_ERROR
// specifically for that side effect; the sleep gives the async backend thread time to actually
// dequeue and process the entry before we move on, since the level only affects what Write() does
// once it runs, not when.
void FlushLogSync() {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
}

bool ReleaseWindowForMenu() {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        LOG_ERROR(Frontend, "nwindow handoff: no game running");
        FlushLogSync();
        return false;
    }
    LOG_ERROR(Frontend, "nwindow handoff: pausing emulation");
    FlushLogSync();
    PauseEmulation();
    // With async_gpu_emulation on, SwapBuffers() (still called every 16ms by EmuThread's pause
    // loop below, for the touch layout editor's overlay case) only enqueues work for the GPU
    // thread instead of presenting synchronously. PauseEmulation() alone doesn't guarantee that
    // thread has finished any command queued right before the pause took effect, so without this
    // wait SuspendPresentation() below can destroy the swapchain out from under a command the GPU
    // thread is still mid-flight on - corrupting its fence/image-index tracking so frames never
    // present again after ResumePresentation() recreates it (stuck black screen on menu close).
    system.GPU().WaitIdle();
    LOG_ERROR(Frontend, "nwindow handoff: suspending presentation");
    FlushLogSync();
    if (!system.GPU().Renderer().SuspendPresentation()) {
        LOG_CRITICAL(Frontend, "nwindow handoff: failed to suspend presentation, aborting menu");
        FlushLogSync();
        ResumeEmulation();
        return false;
    }
    LOG_ERROR(Frontend, "nwindow handoff: window released");
    FlushLogSync();
    return true;
}

void ReclaimWindowFromMenu() {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }
    LOG_ERROR(Frontend, "nwindow handoff: reclaiming window");
    FlushLogSync();
    system.GPU().Renderer().ResumePresentation();
    LOG_ERROR(Frontend, "nwindow handoff: resuming emulation");
    FlushLogSync();
    ResumeEmulation();
    LOG_ERROR(Frontend, "nwindow handoff: complete");
    FlushLogSync();
}

void ProbeLog(const char* message) {
    LOG_ERROR(Frontend, "{}", message);
    FlushLogSync();
}

void SyncScreenLayoutIndex() {
    SyncLayoutIndex();
}

void RequestFramebufferRelayout() {
    s_layout_update_pending.store(true, std::memory_order_release);
}

void StepScreenLayout(int delta) {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    const int count = static_cast<int>(s_layout_presets.size());
    s_layout_index = static_cast<std::size_t>(((static_cast<int>(s_layout_index) + delta) % count +
                                               count) %
                                              count);
    BeginFieldOverride(OverrideField::ScreenLayout);
    ApplyCurrentLayout();
}

void CycleScreenLayout() {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    const std::uint32_t mask = s_layout_cycle_mask.load(std::memory_order_relaxed);
    const int count = static_cast<int>(s_layout_presets.size());
    // Advance to the next preset that is enabled in R3's rotation.
    for (int step = 1; step <= count; ++step) {
        const int idx = (static_cast<int>(s_layout_index) + step) % count;
        if ((mask & (1u << idx)) != 0) {
            BeginFieldOverride(OverrideField::ScreenLayout);
            s_layout_index = static_cast<std::size_t>(idx);
            ApplyCurrentLayout();
            return;
        }
    }
}

void MirrorScreenSides() {
    auto& system = Core::System::GetInstance();
    if (!system.IsPoweredOn()) {
        return;
    }

    BeginFieldOverride(OverrideField::ScreenLayout);
    using Settings::SmallScreenPosition;
    const auto layout = Settings::values.layout_option.GetValue();
    const bool uses_small_screen_position = layout == Settings::LayoutOption::LargeScreen ||
                                            layout == Settings::LayoutOption::SideScreen;
    const bool is_single_screen = layout == Settings::LayoutOption::TopScreenOnly ||
                                  layout == Settings::LayoutOption::BottomScreenOnly;

    if (is_single_screen) {
        // TopScreenOnly/BottomScreenOnly pick their screen purely from layout_option
        // (see framebuffer_layout.cpp) and ignore swap_screen entirely, so mirroring
        // has to flip the layout itself rather than the swap_screen flag.
        Settings::values.layout_option = layout == Settings::LayoutOption::TopScreenOnly
                                             ? Settings::LayoutOption::BottomScreenOnly
                                             : Settings::LayoutOption::TopScreenOnly;
        LOG_INFO(Frontend, "Swapped single screen");
    } else if (uses_small_screen_position) {
        SmallScreenPosition pos = Settings::values.small_screen_position.GetValue();
        switch (pos) {
        case SmallScreenPosition::TopRight:
            pos = SmallScreenPosition::TopLeft;
            break;
        case SmallScreenPosition::MiddleRight:
            pos = SmallScreenPosition::MiddleLeft;
            break;
        case SmallScreenPosition::BottomRight:
            pos = SmallScreenPosition::BottomLeft;
            break;
        case SmallScreenPosition::TopLeft:
            pos = SmallScreenPosition::TopRight;
            break;
        case SmallScreenPosition::MiddleLeft:
            pos = SmallScreenPosition::MiddleRight;
            break;
        case SmallScreenPosition::BottomLeft:
            pos = SmallScreenPosition::BottomRight;
            break;
        case SmallScreenPosition::AboveLarge:
            pos = SmallScreenPosition::BelowLarge;
            break;
        case SmallScreenPosition::BelowLarge:
            pos = SmallScreenPosition::AboveLarge;
            break;
        }
        Settings::values.small_screen_position = pos;
        LOG_INFO(Frontend, "Mirrored small screen position");
    } else {
        Settings::values.swap_screen = !Settings::values.swap_screen.GetValue();
        LOG_INFO(Frontend, "Swapped screen sides");
    }

    // Keeps R3's cycle position (and its reported preset name) truthful after a mirror lands on
    // a different preset's arrangement — a no-op if the new state doesn't match any preset.
    SyncLayoutIndex();
    s_layout_update_pending.store(true, std::memory_order_release);
}

const char* CurrentScreenLayoutName() {
    return s_layout_presets[s_layout_index].name;
}

int GetScreenLayoutIndex() {
    return static_cast<int>(s_layout_index);
}

void SetScreenLayoutPreset(int index) {
    const int count = static_cast<int>(s_layout_presets.size());
    s_layout_index = static_cast<std::size_t>(std::clamp(index, 0, count - 1));
    ApplyCurrentLayout();
}

int GetScreenLayoutCount() {
    return static_cast<int>(s_layout_presets.size());
}

const char* GetScreenLayoutName(int index) {
    if (index < 0 || index >= static_cast<int>(s_layout_presets.size())) {
        return "";
    }
    return s_layout_presets[index].name;
}

std::uint32_t GetLayoutCycleMask() {
    return s_layout_cycle_mask.load(std::memory_order_relaxed);
}

void SetLayoutCycleMask(std::uint32_t mask) {
    const std::uint32_t all = (1u << s_layout_presets.size()) - 1;
    s_layout_cycle_mask.store(mask & all, std::memory_order_relaxed);
}

s32 GetMovieThrottleClockPercentage() {
    return s_movie_throttle_clock_percentage.load(std::memory_order_relaxed);
}

void SetMovieThrottleClockPercentage(s32 percentage) {
    s_movie_throttle_clock_percentage.store(
        std::clamp(percentage, kMovieThrottleClockMin, kMovieThrottleClockMax),
        std::memory_order_relaxed);
}

bool GetMovieThrottleEnabled() {
    return s_movie_throttle_enabled.load(std::memory_order_relaxed);
}

void SetMovieThrottleEnabled(bool enabled) {
    s_movie_throttle_enabled.store(enabled, std::memory_order_relaxed);
}

bool LoadFailed() {
    return !s_load_ok;
}

bool ArticDisconnected() {
    return s_artic_disconnected;
}

void StopRom() {
    s_stop = true;
    s_pause_cv.notify_all(); // wake EmuThread if it's parked waiting for resume
    CancelKeyboard();
    if (s_emu_thread.joinable()) {
        s_emu_thread.join();
    }
    // Tear the core down after the window context current.
    auto* window = GetEmuWindow();
    if (window) {
        window->MakeCurrent();
    }
    auto& system = Core::System::GetInstance();
    // In case the game was exited mid-video: SetMoviePlaying() no-ops if called with the same
    // value it already holds, so if this is left set, a video starting right at the next boot
    // (before any matching CRO-unload call) wouldn't trigger the throttle callback at all.
    system.SetMoviePlaying(false);
    if (system.IsPoweredOn()) {
        system.Shutdown();
    }
    // Reverts any per-game overrides BeginGameOverrides applied, back to the global config.
    EndGameOverrides();
    SaveConfig();
    s_paused = false;
    if (s_auto_muted) {
        Settings::values.audio_muted = false;
        s_auto_muted = false;
    }
    system.EjectCartridge();
}

} // namespace SwitchFrontend
