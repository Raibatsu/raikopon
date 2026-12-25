// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <string_view>
#include <array>
#include <chrono>
#include <vector>

#include "common/common_types.h"
#include "common/math_util.h"
#include "video_core/renderer_base.h"
#ifdef HAVE_LIBRETRO
#include "citra_libretro/libretro_vk.h"
#else
#include "video_core/renderer_vulkan/overlay_text.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_present_window.h"
#endif
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Core {
class System;
}

namespace Memory {
class MemorySystem;
}

namespace Pica {
class PicaCore;
}

namespace Layout {
struct FramebufferLayout;
}

namespace VideoCore {
class GPU;
}

namespace Vulkan {

struct TextureInfo {
    u32 width;
    u32 height;
    Pica::PixelFormat format;
    vk::Image image;
    vk::ImageView image_view;
    VmaAllocation allocation;
};

struct ScreenInfo {
    TextureInfo texture;
    Common::Rectangle<f32> texcoords;
    vk::ImageView image_view;
};

struct UpscaleTarget {
    u32 width;
    u32 height;
    vk::Image image;
    vk::ImageView image_view;
    VmaAllocation allocation;
    bool active;
};

struct PresentUniformData {
    std::array<f32, 4 * 4> modelview;
    Common::Vec4f i_resolution;
    Common::Vec4f o_resolution;
    int screen_id_l = 0;
    int screen_id_r = 0;
    int layer = 0;
    int reverse_interlaced = 0;
    f32 sharpness = 0.0f;
};
static_assert(sizeof(PresentUniformData) == 116,
              "PresentUniformData does not structure in shader!");

class RendererVulkan : public VideoCore::RendererBase {
    static constexpr std::size_t PRESENT_PIPELINES = 4;
    static constexpr u32 FSR_PIPELINE = 3;

public:
    explicit RendererVulkan(Core::System& system, Pica::PicaCore& pica, Frontend::EmuWindow& window,
                            Frontend::EmuWindow* secondary_window);
    ~RendererVulkan() override;

    [[nodiscard]] VideoCore::RasterizerInterface* Rasterizer() override {
        return &rasterizer;
    }

    void NotifySurfaceChanged(bool second) override;

    bool SuspendPresentation() override {
        return main_present_window.SuspendPresentation();
    }

    void ResumePresentation() override {
        main_present_window.ResumePresentation();
    }

    void SwapBuffers() override;
    void TryPresent(int timeout_ms, bool is_secondary) override {}

    void SetLoadingProgress(VideoCore::LoadCallbackStage stage, std::size_t current,
                            std::size_t total, std::string_view object);

private:
    void UpdateLoadingScreen();
    [[nodiscard]] bool GuestScreenHasContent(u32 screen);
    void ReloadPipeline(Settings::StereoRenderOption render_3d);
    void CompileShaders();
    void CreateOverlayFont();
    void UploadOverlayGlyphs();
    // Uploads Common::LoadingIcon::Get() (set by the frontend just before booting) into its own
    // texture/descriptor set, reusing overlay_descriptor_layout/overlay_pipeline - see the .cpp.
    // A no-op leaving loading_icon_available false if nothing was set (e.g. booted a title the
    // frontend never scanned, straight from a CLI path).
    void CreateLoadingIcon();
    void BuildLayouts();
    void BuildPipelines();
    void ConfigureFramebufferTexture(TextureInfo& texture,
                                     const Pica::FramebufferConfig& framebuffer);
    void ConfigureRenderPipeline();
    void PrepareRendertarget();
    void RenderScreenshot();
    void RenderScreenshotWithStagingCopy();
    bool TryRenderScreenshotWithHostMemory();
    void PrepareUpscaling(const Layout::FramebufferLayout& layout);
    void UpscaleScreen(u32 screen_id, const Common::Rectangle<u32>& rect,
                       Layout::DisplayOrientation orientation);
    bool ResizeUpscaleTarget(UpscaleTarget& target, u32 width, u32 height);
    void PrepareDraw(Frame* frame, const Layout::FramebufferLayout& layout);
    void RenderToWindow(PresentWindow& window, const Layout::FramebufferLayout& layout,
                        bool flipped);

    void DrawScreens(Frame* frame, const Layout::FramebufferLayout& layout, bool flipped);
    void DrawBottomScreen(const Layout::FramebufferLayout& layout,
                          const Common::Rectangle<u32>& bottom_screen);

    void DrawTopScreen(const Layout::FramebufferLayout& layout,
                       const Common::Rectangle<u32>& top_screen);
    void DrawSingleScreen(u32 screen_id, float x, float y, float w, float h,
                          Layout::DisplayOrientation orientation);
    void DrawSingleScreenStereo(u32 screen_id_l, u32 screen_id_r, float x, float y, float w,
                                float h, Layout::DisplayOrientation orientation);

    void ApplySecondLayerOpacity(float alpha);

    void DrawCursor(const Layout::FramebufferLayout& layout);

    // On-screen overlay geometry.
    struct OverlayDraw {
        struct Batch {
            std::array<float, 4> color;
            u32 first; // Vertex offset from base_vertex.
            u32 count;
            // Left default (null handle) for the overwhelming majority of batches, which all
            // share overlay_descriptor_set - RecordOverlay substitutes it in when this is null.
            // Only the loading screen's icon background sets this explicitly, to a different set.
            vk::DescriptorSet descriptor_set{};
            // See vulkan_overlay.frag's PushConstants.mode.
            s32 mode = 0;
        };
        std::vector<Batch> batches;
        u32 base_vertex{};
    };

    OverlayDraw PrepareFpsOverlay(const Layout::FramebufferLayout& layout);

    OverlayDraw PrepareShaderCompileOverlay(const Layout::FramebufferLayout& layout);

    OverlayDraw PrepareLoadingOverlay(const Layout::FramebufferLayout& layout);

    OverlayDraw PrepareIngameSettingsOverlay(const Layout::FramebufferLayout& layout);

    OverlayDraw PrepareHoldProgressRing(const Layout::FramebufferLayout& layout);

    OverlayDraw PrepareLayoutEditor(const Layout::FramebufferLayout& layout);

    void RecordOverlay(OverlayDraw overlay);

    void LoadFBToScreenInfo(const Pica::FramebufferConfig& framebuffer, ScreenInfo& screen_info,
                            bool right_eye);
    void FillScreen(Common::Vec3<u8> color, const TextureInfo& texture);

private:
    Memory::MemorySystem& memory;
    Pica::PicaCore& pica;

#ifdef HAVE_LIBRETRO
    LibRetroVKInstance instance;
#else
    Instance instance;
#endif
    Scheduler scheduler;
    RenderManager renderpass_cache;
    PresentWindow main_present_window;
    StreamBuffer vertex_buffer;
    // Dedicated ring for overlay geometry.
    // This is imperitive to having the menu work and definitely didn't take me
    // multiple hours of debugging to figure out the menu was eating itself.
    // See the note in renderer_vulkan.cpp regarding why.
    StreamBuffer overlay_vertex_buffer;
    StreamBuffer overlay_glyph_buffer;
    // Tracks how long the in-game quick settings overlay has been continuously open, purely for
    // PrepareIngameSettingsOverlay's own open-animation - render-thread-local, never touched
    // cross-thread (Common::IngameOverlay::State has no animation fields of its own).
    std::chrono::steady_clock::time_point overlay_open_since{};
    bool overlay_was_open_last_frame = false;
    // Same idea for the hold-progress ring's own quick pop-in, independent of the ~1s hold
    // duration itself - starts the instant hold progress leaves 0.
    std::chrono::steady_clock::time_point hold_ring_pop_since{};
    bool hold_ring_was_active_last_frame = false;
    DescriptorUpdateQueue update_queue;
    RasterizerVulkan rasterizer;
    std::unique_ptr<PresentWindow> secondary_present_window_ptr;
    DescriptorHeap present_heap;
    vk::UniquePipelineLayout present_pipeline_layout;
    std::array<vk::Pipeline, PRESENT_PIPELINES> present_pipelines;
    std::array<vk::ShaderModule, PRESENT_PIPELINES> present_shaders;
    std::array<vk::Sampler, 2> present_samplers;
    vk::ShaderModule present_vertex_shader;
    u32 current_pipeline = 0;

    std::array<ScreenInfo, 3> screen_infos{};
    std::array<UpscaleTarget, 3> upscale_targets{};
    bool use_fsr = false;
    PresentUniformData draw_info{};
    vk::ClearColorValue clear_color{};

    vk::ShaderModule cursor_vertex_shader{};
    vk::ShaderModule cursor_fragment_shader{};
    vk::Pipeline cursor_pipeline{};
    vk::UniquePipelineLayout cursor_pipeline_layout{};

    OverlayText overlay_text;
    vk::ShaderModule overlay_vertex_shader{};
    vk::ShaderModule overlay_fragment_shader{};
    vk::Pipeline overlay_pipeline{};
    vk::UniquePipelineLayout overlay_pipeline_layout{};
    vk::Image overlay_font_image{};
    VmaAllocation overlay_font_allocation{};
    vk::ImageView overlay_font_view{};
    vk::Sampler overlay_font_sampler{};
    vk::UniqueDescriptorSetLayout overlay_descriptor_layout{};
    vk::UniqueDescriptorPool overlay_descriptor_pool{};
    vk::DescriptorSet overlay_descriptor_set{};

    // The loading screen's background - the launched title's icon, uploaded once at construction
    // time from Common::LoadingIcon::Get(). Reuses overlay_descriptor_layout/overlay_pipeline
    // (see CreateLoadingIcon), so no separate shader or pipeline exists for it. Only valid (and
    // only destroyed in ~RendererVulkan) when loading_icon_available is true.
    vk::Image loading_icon_image{};
    VmaAllocation loading_icon_allocation{};
    vk::ImageView loading_icon_view{};
    vk::Sampler loading_icon_sampler{};
    vk::UniqueDescriptorPool loading_icon_descriptor_pool{};
    vk::DescriptorSet loading_icon_descriptor_set{};
    bool loading_icon_available = false;

    float overlay_game_fps = 0.0f;
    std::chrono::steady_clock::time_point overlay_last_update{};

    using LoadingClock = std::chrono::steady_clock;
    bool loading_active = false;
    bool loading_waiting_for_game = false;
    bool loading_fading_out = false;
    bool loading_frame_pending = false;
    LoadingClock::time_point loading_last_probe{};
    float loading_progress = 0.0f;
    LoadingClock::time_point loading_shown_since{};
    LoadingClock::time_point loading_wait_since{};
    LoadingClock::time_point loading_fade_since{};
    LoadingClock::time_point loading_last_present{};
    VideoCore::LoadCallbackStage loading_stage{};

    bool isSecondaryWindow;
    bool secondaryWindowEnabled;
    bool screenRendered;
};

} // namespace Vulkan
