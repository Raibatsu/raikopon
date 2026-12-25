// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <fmt/format.h>

#include "common/assert.h"
#include "common/ingame_overlay.h"
#include "common/loading_icon.h"
#include "common/logging/log.h"
#include "common/memory_detect.h"
#include "common/microprofile.h"
#include "common/settings.h"
#include "common/shader_compile_stats.h"
#include "core/core.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/framebuffer_layout.h"
#include "video_core/gpu.h"
#include "video_core/overlay.h"
#include "video_core/pica/pica_core.h"
#include "video_core/renderer_vulkan/renderer_vulkan.h"
#include "video_core/renderer_vulkan/vk_memory_util.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

#include "video_core/host_shaders/vulkan_present_anaglyph_frag.h"
#include "video_core/host_shaders/vulkan_present_frag.h"
#include "video_core/host_shaders/vulkan_present_fsr_frag.h"
#include "video_core/host_shaders/vulkan_present_interlaced_frag.h"
#include "video_core/host_shaders/vulkan_present_vert.h"

#include "video_core/host_shaders/vulkan_cursor_frag.h"
#include "video_core/host_shaders/vulkan_cursor_vert.h"
#include "video_core/host_shaders/vulkan_overlay_frag.h"
#include "video_core/host_shaders/vulkan_overlay_vert.h"
#include "video_core/renderer_vulkan/overlay_font.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include <vk_mem_alloc.h>
#if defined(__APPLE__) && !defined(HAVE_LIBRETRO)
#include "common/apple_utils.h"
#endif

#ifdef ENABLE_SDL2
#include <SDL.h>
#endif

MICROPROFILE_DEFINE(Vulkan_RenderFrame, "Vulkan", "Render Frame", MP_RGB(128, 128, 64));

namespace Vulkan {

struct ScreenRectVertex {
    ScreenRectVertex() = default;
    ScreenRectVertex(float x, float y, float u, float v)
        : position{Common::MakeVec(x, y)}, tex_coord{Common::MakeVec(u, v)} {}

    Common::Vec2f position;
    Common::Vec2f tex_coord;
};

constexpr u32 VERTEX_BUFFER_SIZE = sizeof(ScreenRectVertex) * 8192;

// The on-screen overlay gets its own ring, kept separate from the present vertex_buffer above.
// Sharing a ring causes memory exhaustion and thus the menu to overwrite its own tail,
// causing a crash.
constexpr u32 OVERLAY_VERTEX_BUFFER_SIZE = sizeof(float) * 4 * 32768;
constexpr u64 OVERLAY_GLYPH_BUFFER_SIZE = 2 * 1024 * 1024;

constexpr std::array<f32, 4 * 4> MakeOrthographicMatrix(u32 width, u32 height) {
    // clang-format off
    return { 2.f / width, 0.f,         0.f, -1.f,
            0.f,         2.f / height, 0.f, -1.f,
            0.f,         0.f,          1.f,  0.f,
            0.f,         0.f,          0.f,  1.f};
    // clang-format on
}

constexpr static std::array<vk::DescriptorSetLayoutBinding, 1> PRESENT_BINDINGS = {{
    {0, vk::DescriptorType::eCombinedImageSampler, 3, vk::ShaderStageFlagBits::eFragment},
}};

namespace {
static bool IsLowRefreshRate() {
#if (defined(__APPLE__) || defined(ENABLE_SDL2)) && !defined(HAVE_LIBRETRO)
    if (!Settings::values.use_display_refresh_rate_detection) {
        LOG_INFO(Render_Vulkan, "Refresh rate detection is currently disabled via settings");
        return false;
    }
#ifdef __APPLE__
    // Apple's low power mode sometimes limits applications to 30fps without changing the refresh
    // rate, meaning the above code doesn't catch it.
    if (AppleUtils::IsLowPowerModeEnabled()) {
        LOG_WARNING(Render_Vulkan, "Apple's low power mode is enabled, assuming low application "
                                   "framerate. FIFO will be disabled");
        return true;
    }

    const auto cur_refresh_rate = AppleUtils::GetRefreshRate();
#elif defined(ENABLE_SDL2)
    if (SDL_WasInit(SDL_INIT_VIDEO) == 0) {
        LOG_ERROR(Render_Vulkan, "Attempted to check refresh rate via SDL, but failed because "
                                 "SDL_INIT_VIDEO wasn't initialized");
        return false;
    }

    SDL_DisplayMode cur_display_mode;
    SDL_GetCurrentDisplayMode(0, &cur_display_mode); // TODO: Multimonitor handling. -OS

    const auto cur_refresh_rate = cur_display_mode.refresh_rate;
#endif // ENABLE_SDL2

    if (cur_refresh_rate < SCREEN_REFRESH_RATE) {
        LOG_WARNING(Render_Vulkan,
                    "Detected refresh rate lower than the emulated 3DS screen: {}hz. FIFO will "
                    "be disabled",
                    cur_refresh_rate);
        return true;
    } else {
        LOG_INFO(Render_Vulkan, "Refresh rate is above emulated 3DS screen: {}hz. Good.",
                 cur_refresh_rate);
    }
#endif // (defined(__APPLE__) || defined(ENABLE_SDL2)) && !defined(HAVE_LIBRETRO)

    // We have no available method of checking refresh rate. Just assume that everything is fine :)
    return false;
}
} // Anonymous namespace

RendererVulkan::RendererVulkan(Core::System& system, Pica::PicaCore& pica_,
                               Frontend::EmuWindow& window, Frontend::EmuWindow* secondary_window)
    : RendererBase{system, window, secondary_window}, memory{system.Memory()}, pica{pica_},
      instance{window, Settings::values.physical_device.GetValue()}, scheduler{instance},
      renderpass_cache{instance, scheduler},
      main_present_window{window, instance, scheduler, IsLowRefreshRate()},
      vertex_buffer{instance, scheduler, vk::BufferUsageFlagBits::eVertexBuffer,
                    VERTEX_BUFFER_SIZE},
      overlay_vertex_buffer{instance, scheduler, vk::BufferUsageFlagBits::eVertexBuffer,
                            OVERLAY_VERTEX_BUFFER_SIZE},
      overlay_glyph_buffer{instance, scheduler, vk::BufferUsageFlagBits::eTransferSrc,
                           OVERLAY_GLYPH_BUFFER_SIZE},
      update_queue{instance}, rasterizer{memory,
                                         pica,
                                         system.CustomTexManager(),
                                         *this,
                                         render_window,
                                         instance,
                                         scheduler,
                                         renderpass_cache,
                                         update_queue,
                                         main_present_window.ImageCount()},
      present_heap{instance, scheduler.GetMasterSemaphore(), PRESENT_BINDINGS, 32} {
    CompileShaders();
    CreateOverlayFont();
    CreateLoadingIcon();
    BuildLayouts();
    BuildPipelines();
    if (secondary_window) {
        secondary_present_window_ptr = std::make_unique<PresentWindow>(
            *secondary_window, instance, scheduler, IsLowRefreshRate());
    }
}

RendererVulkan::~RendererVulkan() {
    vk::Device device = instance.GetDevice();
    scheduler.Finish();
    main_present_window.WaitPresent();
    device.waitIdle();

    device.destroyShaderModule(present_vertex_shader);
    for (u32 i = 0; i < PRESENT_PIPELINES; i++) {
        device.destroyPipeline(present_pipelines[i]);
        device.destroyShaderModule(present_shaders[i]);
    }

    for (auto& sampler : present_samplers) {
        device.destroySampler(sampler);
    }

    for (auto& info : screen_infos) {
        device.destroyImageView(info.texture.image_view);
        vmaDestroyImage(instance.GetAllocator(), info.texture.image, info.texture.allocation);
    }

    for (auto& target : upscale_targets) {
        device.destroyImageView(target.image_view);
        vmaDestroyImage(instance.GetAllocator(), target.image, target.allocation);
    }

    device.destroyPipeline(cursor_pipeline);
    device.destroyShaderModule(cursor_vertex_shader);
    device.destroyShaderModule(cursor_fragment_shader);

    device.destroyPipeline(overlay_pipeline);
    device.destroyShaderModule(overlay_vertex_shader);
    device.destroyShaderModule(overlay_fragment_shader);
    device.destroySampler(overlay_font_sampler);
    device.destroyImageView(overlay_font_view);
    vmaDestroyImage(instance.GetAllocator(), overlay_font_image, overlay_font_allocation);

    if (loading_icon_available) {
        device.destroySampler(loading_icon_sampler);
        device.destroyImageView(loading_icon_view);
        vmaDestroyImage(instance.GetAllocator(), loading_icon_image, loading_icon_allocation);
    }
}

void RendererVulkan::PrepareRendertarget() {
    const auto& framebuffer_config = pica.regs.framebuffer_config;
    const auto& regs_lcd = pica.regs_lcd;
    for (u32 i = 0; i < 3; i++) {
        const u32 fb_id = i == 2 ? 1 : 0;
        const auto& framebuffer = framebuffer_config[fb_id];
        auto& texture = screen_infos[i].texture;

        const auto color_fill = fb_id == 0 ? regs_lcd.color_fill_top : regs_lcd.color_fill_bottom;
        if (color_fill.is_enabled) {
            screen_infos[i].image_view = texture.image_view;
            FillScreen(color_fill.AsVector(), texture);
            continue;
        }

        if (texture.width != framebuffer.width || texture.height != framebuffer.height ||
            texture.format != framebuffer.color_format) {
            ConfigureFramebufferTexture(texture, framebuffer);
        }

        LoadFBToScreenInfo(framebuffer, screen_infos[i], i == 1);
    }
}

bool RendererVulkan::ResizeUpscaleTarget(UpscaleTarget& target, u32 width, u32 height) {
    if (target.image_view && target.width == width && target.height == height) {
        return true;
    }

    const vk::Device device = instance.GetDevice();
    if (target.image) {
        main_present_window.WaitPresent();
        scheduler.Finish();
        device.destroyImageView(target.image_view);
        vmaDestroyImage(instance.GetAllocator(), target.image, target.allocation);
    }
    target = {};

    const vk::Format format = instance.GetTraits(VideoCore::PixelFormat::RGBA8).native;
    const VkImageCreateInfo image_info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eColorAttachment,
    });
    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    VkImage image{};
    if (vmaCreateImage(instance.GetAllocator(), &image_info, &alloc_info, &image,
                       &target.allocation, nullptr) != VK_SUCCESS) [[unlikely]] {
        LOG_ERROR(Render_Vulkan, "Failed allocating {}x{} upscaling target", width, height);
        target = {};
        return false;
    }
    target.image = vk::Image{image};

    const vk::ImageViewCreateInfo view_info = {
        .image = target.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    if (device.createImageView(&view_info, nullptr, &target.image_view) != vk::Result::eSuccess)
        [[unlikely]] {
        LOG_ERROR(Render_Vulkan, "Failed creating {}x{} upscaling target view", width, height);
        vmaDestroyImage(instance.GetAllocator(), target.image, target.allocation);
        target = {};
        return false;
    }
    target.width = width;
    target.height = height;
    return true;
}

void RendererVulkan::UpscaleScreen(u32 screen_id, const Common::Rectangle<u32>& rect,
                                   Layout::DisplayOrientation orientation) {
    const ScreenInfo& screen_info = screen_infos[screen_id];
    if (!screen_info.image_view) [[unlikely]] {
        return;
    }

    const bool is_portrait = orientation == Layout::DisplayOrientation::Portrait ||
                             orientation == Layout::DisplayOrientation::PortraitFlipped;
    const u32 width = is_portrait ? rect.GetWidth() : rect.GetHeight();
    const u32 height = is_portrait ? rect.GetHeight() : rect.GetWidth();
    const u32 scale_factor = GetResolutionScaleFactor();
    if (width <= screen_info.texture.width * scale_factor &&
        height <= screen_info.texture.height * scale_factor) {
        return;
    }

    UpscaleTarget& target = upscale_targets[screen_id];
    if (!ResizeUpscaleTarget(target, width, height)) {
        return;
    }
    rasterizer.GetBlitHelper().UpscaleScreen(screen_info.image_view, screen_info.texcoords,
                                             target.image, target.image_view, {width, height});
    target.active = true;
}

void RendererVulkan::PrepareUpscaling(const Layout::FramebufferLayout& layout) {
    for (auto& target : upscale_targets) {
        target.active = false;
    }
    use_fsr = Settings::values.texture_filter.GetValue() == Settings::TextureFilter::FSR &&
              layout.render_3d_mode == Settings::StereoRenderOption::Off && current_pipeline == 0;
    draw_info.sharpness = static_cast<f32>(Settings::values.fsr_sharpness.GetValue()) / 100.0f;
    if (!use_fsr || !instance.IsDynamicRenderingSupported()) {
        return;
    }

    const bool custom_layout =
        Settings::values.layout_option.GetValue() == Settings::LayoutOption::CustomLayout;
    const auto upscale = [&](u32 screen_id, const Common::Rectangle<u32>& screen, int rotation) {
        UpscaleScreen(screen_id, Layout::RotatedScreenRect(screen, rotation),
                      Layout::OrientationForRotation(rotation, layout.GetOrientation()));
    };
    if (layout.top_screen_enabled) {
        upscale(static_cast<u32>(Settings::values.mono_render_option.GetValue()),
                layout.top_screen,
                custom_layout ? Settings::values.custom_top_rotation.GetValue() : 0);
    }
    if (layout.bottom_screen_enabled) {
        upscale(2, layout.bottom_screen,
                custom_layout ? Settings::values.custom_bottom_rotation.GetValue() : 0);
    }
}

void RendererVulkan::PrepareDraw(Frame* frame, const Layout::FramebufferLayout& layout) {
    const auto sampler = present_samplers[!use_fsr && !Settings::values.filter_mode.GetValue()];
    const auto present_set = present_heap.Commit();
    for (u32 index = 0; index < screen_infos.size(); index++) {
        if (!screen_infos[index].image_view) [[unlikely]] {
            // Screen texture failed to (re)allocate - writing a null view into the descriptor
            // set is invalid, and DrawSingleScreen()/DrawSingleScreenStereo() already skip
            // sampling from this index, so just leave its descriptor slot unwritten.
            continue;
        }
        const UpscaleTarget& target = upscale_targets[index];
        update_queue.AddImageSampler(
            present_set, 0, index,
            target.active ? target.image_view : screen_infos[index].image_view, sampler);
    }

    renderpass_cache.EndRendering();
    scheduler.Record([this, layout, frame, present_set,
                      renderpass = main_present_window.Renderpass(),
                      index = use_fsr ? FSR_PIPELINE : current_pipeline](
                         vk::CommandBuffer cmdbuf) {
        const vk::Viewport viewport = {
            .x = 0.0f,
            .y = 0.0f,
            .width = static_cast<float>(layout.width),
            .height = static_cast<float>(layout.height),
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };

        const vk::Rect2D scissor = {
            .offset = {0, 0},
            .extent = {layout.width, layout.height},
        };

        cmdbuf.setViewport(0, viewport);
        cmdbuf.setScissor(0, scissor);

        const vk::ClearValue clear{.color = clear_color};
        const vk::PipelineLayout layout{*present_pipeline_layout};
        const vk::RenderPassBeginInfo renderpass_begin_info = {
            .renderPass = renderpass,
            .framebuffer = frame->framebuffer,
            .renderArea =
                vk::Rect2D{
                    .offset = {0, 0},
                    .extent = {frame->width, frame->height},
                },
            .clearValueCount = 1,
            .pClearValues = &clear,
        };

        cmdbuf.beginRenderPass(renderpass_begin_info, vk::SubpassContents::eInline);
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, present_pipelines[index]);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0, present_set, {});
    });
}

void RendererVulkan::RenderToWindow(PresentWindow& window, const Layout::FramebufferLayout& layout,
                                    bool flipped) {
    // The in-game quick settings overlay and layout editor both pause emulation while open, so the
    // game itself stops flagging game_frames_updated - without these extra checks the
    // skip-duplicate-frames optimization would stop presenting anything at all, freezing the whole
    // screen (overlay included) until the game resumes. The layout editor's own state (rotation
    // mode, aspect lock, which screen is selected) only reaches the screen through this gate -
    // toggling one of those without also triggering a relayout (nothing else in the frame changed)
    // used to just sit unpresented until some other action happened to also call
    // RequestFramebufferRelayout().
    const bool overlay_redraw = Common::IngameOverlay::ConsumeRedrawRequest();
    if (!Settings::values.use_skip_duplicate_frames.GetValue() ||
        Core::PerfStats::game_frames_updated || overlay_redraw ||
        Common::IngameOverlay::IsOpen() || VideoCore::IsLayoutEditorVisible() ||
        loading_active) {
        Frame* frame = window.GetRenderFrame();

        if (layout.width != frame->width || layout.height != frame->height) {
            window.WaitPresent();
            scheduler.Finish();
            window.RecreateFrame(frame, layout.width, layout.height);
        }

        clear_color.float32[0] = Settings::values.bg_red.GetValue();
        clear_color.float32[1] = Settings::values.bg_green.GetValue();
        clear_color.float32[2] = Settings::values.bg_blue.GetValue();
        clear_color.float32[3] = 1.0f;

        DrawScreens(frame, layout, flipped);
        scheduler.Flush(frame->render_ready);
        window.Present(frame);
        if ((secondaryWindowEnabled && isSecondaryWindow) || (!secondaryWindowEnabled)) {
            Core::PerfStats::game_frames_updated = false;
            screenRendered = true;
        }
    }
}

void RendererVulkan::LoadFBToScreenInfo(const Pica::FramebufferConfig& framebuffer,
                                        ScreenInfo& screen_info, bool right_eye) {

    if (framebuffer.address_right1 == 0 || framebuffer.address_right2 == 0) {
        right_eye = false;
    }

    const PAddr framebuffer_addr =
        framebuffer.active_fb == 0
            ? (right_eye ? framebuffer.address_right1 : framebuffer.address_left1)
            : (right_eye ? framebuffer.address_right2 : framebuffer.address_left2);

    LOG_TRACE(Render_Vulkan, "0x{:08x} bytes from 0x{:08x}({}x{}), fmt {:x}",
              framebuffer.stride * framebuffer.height, framebuffer_addr, framebuffer.width.Value(),
              framebuffer.height.Value(), framebuffer.format);

    const u32 bpp = Pica::BytesPerPixel(framebuffer.color_format);
    const std::size_t pixel_stride = framebuffer.stride / bpp;

    ASSERT(pixel_stride * bpp == framebuffer.stride);
    ASSERT(pixel_stride % 4 == 0);

    if (!rasterizer.AccelerateDisplay(framebuffer, framebuffer_addr, static_cast<u32>(pixel_stride),
                                      screen_info)) {
        // Reset the screen info's display texture to its own permanent texture
        screen_info.image_view = screen_info.texture.image_view;
        screen_info.texcoords = {0.f, 0.f, 1.f, 1.f};

        ASSERT(false);
    }
}

void RendererVulkan::CompileShaders() {
    const vk::Device device = instance.GetDevice();
    const std::string_view preamble =
        instance.IsImageArrayDynamicIndexSupported() ? "#define ARRAY_DYNAMIC_INDEX" : "";
    present_vertex_shader =
        Compile(HostShaders::VULKAN_PRESENT_VERT, vk::ShaderStageFlagBits::eVertex, device);
    present_shaders[0] = Compile(HostShaders::VULKAN_PRESENT_FRAG,
                                 vk::ShaderStageFlagBits::eFragment, device, preamble);
    present_shaders[1] = Compile(HostShaders::VULKAN_PRESENT_ANAGLYPH_FRAG,
                                 vk::ShaderStageFlagBits::eFragment, device, preamble);
    present_shaders[2] = Compile(HostShaders::VULKAN_PRESENT_INTERLACED_FRAG,
                                 vk::ShaderStageFlagBits::eFragment, device, preamble);
    present_shaders[FSR_PIPELINE] = Compile(HostShaders::VULKAN_PRESENT_FSR_FRAG,
                                            vk::ShaderStageFlagBits::eFragment, device, preamble);

    cursor_vertex_shader =
        Compile(HostShaders::VULKAN_CURSOR_VERT, vk::ShaderStageFlagBits::eVertex, device);
    cursor_fragment_shader =
        Compile(HostShaders::VULKAN_CURSOR_FRAG, vk::ShaderStageFlagBits::eFragment, device);

    overlay_vertex_shader =
        Compile(HostShaders::VULKAN_OVERLAY_VERT, vk::ShaderStageFlagBits::eVertex, device);
    overlay_fragment_shader =
        Compile(HostShaders::VULKAN_OVERLAY_FRAG, vk::ShaderStageFlagBits::eFragment, device);

    auto properties = instance.GetPhysicalDevice().getProperties();
    for (std::size_t i = 0; i < present_samplers.size(); i++) {
        const vk::Filter filter_mode = i == 0 ? vk::Filter::eLinear : vk::Filter::eNearest;
        const vk::SamplerCreateInfo sampler_info = {
            .magFilter = filter_mode,
            .minFilter = filter_mode,
            .mipmapMode = vk::SamplerMipmapMode::eLinear,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .anisotropyEnable = instance.IsAnisotropicFilteringSupported(),
            .maxAnisotropy = properties.limits.maxSamplerAnisotropy,
            .compareEnable = false,
            .compareOp = vk::CompareOp::eAlways,
            .borderColor = vk::BorderColor::eIntOpaqueBlack,
            .unnormalizedCoordinates = false,
        };

        present_samplers[i] = device.createSampler(sampler_info);
    }
}

void RendererVulkan::CreateOverlayFont() {
    vk::Device device = instance.GetDevice();

    // R8 coverage atlas holding the glyphs.
    const vk::ImageCreateInfo image_info = {
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8Unorm,
        .extent = {OverlayText::ATLAS_SIZE, OverlayText::ATLAS_SIZE, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
    };
    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);
    VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info,
                                     &unsafe_image, &overlay_font_allocation, nullptr);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating overlay font atlas with error {}", result);
        UNREACHABLE();
    }
    overlay_font_image = vk::Image{unsafe_image};

    const vk::ImageViewCreateInfo view_info = {
        .image = overlay_font_image,
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8Unorm,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    overlay_font_view = device.createImageView(view_info);

    const vk::SamplerCreateInfo sampler_info = {
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .anisotropyEnable = false,
        .compareEnable = false,
        .borderColor = vk::BorderColor::eFloatTransparentBlack,
        .unnormalizedCoordinates = false,
    };
    overlay_font_sampler = device.createSampler(sampler_info);

    const vk::DeviceSize atlas_size = overlay_text.Pixels().size();
    const vk::BufferCreateInfo staging_info = {
        .size = atlas_size,
        .usage = vk::BufferUsageFlagBits::eTransferSrc,
    };
    const VmaAllocationCreateInfo staging_alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                 VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
    };
    VkBuffer unsafe_staging{};
    VmaAllocation staging_allocation{};
    VmaAllocationInfo staging_mapped{};
    VkBufferCreateInfo unsafe_staging_info = static_cast<VkBufferCreateInfo>(staging_info);
    result = vmaCreateBuffer(instance.GetAllocator(), &unsafe_staging_info, &staging_alloc_info,
                             &unsafe_staging, &staging_allocation, &staging_mapped);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating overlay font staging buffer with error {}",
                     result);
        UNREACHABLE();
    }
    std::memcpy(staging_mapped.pMappedData, overlay_text.Pixels().data(), atlas_size);
    overlay_text.TakeDirtyRegion();
    vk::Buffer staging_buffer{unsafe_staging};

    renderpass_cache.EndRendering();
    scheduler.Record([image = overlay_font_image, staging_buffer,
                      width = OverlayText::ATLAS_SIZE, height = OverlayText::ATLAS_SIZE](
                         vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange range = {
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        const vk::ImageMemoryBarrier to_transfer = {
            .srcAccessMask = vk::AccessFlagBits::eNone,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                               vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, to_transfer);

        const vk::BufferImageCopy copy = {
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, 1},
        };
        cmdbuf.copyBufferToImage(staging_buffer, image, vk::ImageLayout::eTransferDstOptimal, copy);

        const vk::ImageMemoryBarrier to_shader = {
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eFragmentShader, {}, {}, {}, to_shader);
    });
    scheduler.Finish();
    vmaDestroyBuffer(instance.GetAllocator(), staging_buffer, staging_allocation);

    // A persistent descriptor set bound to the atlas.
    const vk::DescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = 1,
        .stageFlags = vk::ShaderStageFlagBits::eFragment,
    };
    overlay_descriptor_layout = device.createDescriptorSetLayoutUnique({
        .bindingCount = 1,
        .pBindings = &binding,
    });
    const vk::DescriptorPoolSize pool_size = {
        .type = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = 1,
    };
    overlay_descriptor_pool = device.createDescriptorPoolUnique({
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    });
    const vk::DescriptorSetLayout set_layout = *overlay_descriptor_layout;
    overlay_descriptor_set = device.allocateDescriptorSets({
        .descriptorPool = *overlay_descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &set_layout,
    })[0];

    const vk::DescriptorImageInfo image_desc = {
        .sampler = overlay_font_sampler,
        .imageView = overlay_font_view,
        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
    };
    const vk::WriteDescriptorSet write = {
        .dstSet = overlay_descriptor_set,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
        .pImageInfo = &image_desc,
    };
    device.updateDescriptorSets(write, {});
}

void RendererVulkan::UploadOverlayGlyphs() {
    const auto region = overlay_text.TakeDirtyRegion();
    if (!region) {
        return;
    }
    const u32 width = region->x1 - region->x0;
    const u32 height = region->y1 - region->y0;
    const u32 size = width * height;
    auto [data, offset, invalidate] = overlay_glyph_buffer.Map(size, 16);
    for (u32 row = 0; row < height; ++row) {
        std::memcpy(data + static_cast<std::size_t>(row) * width,
                    overlay_text.Pixels().data() +
                        static_cast<std::size_t>(region->y0 + row) * OverlayText::ATLAS_SIZE +
                        region->x0,
                    width);
    }
    overlay_glyph_buffer.Commit(size);

    scheduler.Record([image = overlay_font_image, buffer = overlay_glyph_buffer.Handle(),
                      buffer_offset = offset, width, height,
                      region = *region](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange range = {
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        const vk::ImageMemoryBarrier to_transfer = {
            .srcAccessMask = vk::AccessFlagBits::eShaderRead,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eFragmentShader,
                               vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, to_transfer);
        const vk::BufferImageCopy copy = {
            .bufferOffset = buffer_offset,
            .bufferRowLength = width,
            .bufferImageHeight = height,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {static_cast<s32>(region.x0), static_cast<s32>(region.y0), 0},
            .imageExtent = {width, height, 1},
        };
        cmdbuf.copyBufferToImage(buffer, image, vk::ImageLayout::eTransferDstOptimal, copy);
        const vk::ImageMemoryBarrier to_shader = {
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eFragmentShader, {}, {}, {}, to_shader);
    });
}

void RendererVulkan::CreateLoadingIcon() {
    const Common::LoadingIcon::Icon icon = Common::LoadingIcon::Get();
    if (icon.size == 0 ||
        icon.pixels.size() != static_cast<std::size_t>(icon.size) * static_cast<std::size_t>(icon.size)) {
        loading_icon_available = false;
        return;
    }

    vk::Device device = instance.GetDevice();

    const vk::ImageCreateInfo image_info = {
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {icon.size, icon.size, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
    };
    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);
    VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info,
                                     &unsafe_image, &loading_icon_allocation, nullptr);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_ERROR(Render_Vulkan, "Failed allocating loading-icon texture with error {}", result);
        loading_icon_available = false;
        return;
    }
    loading_icon_image = vk::Image{unsafe_image};

    const vk::ImageViewCreateInfo view_info = {
        .image = loading_icon_image,
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    loading_icon_view = device.createImageView(view_info);

    const vk::SamplerCreateInfo sampler_info = {
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .anisotropyEnable = false,
        .compareEnable = false,
        .borderColor = vk::BorderColor::eFloatTransparentBlack,
        .unnormalizedCoordinates = false,
    };
    loading_icon_sampler = device.createSampler(sampler_info);

    const vk::DeviceSize icon_bytes =
        static_cast<vk::DeviceSize>(icon.pixels.size()) * sizeof(std::uint32_t);
    const vk::BufferCreateInfo staging_info = {
        .size = icon_bytes,
        .usage = vk::BufferUsageFlagBits::eTransferSrc,
    };
    const VmaAllocationCreateInfo staging_alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                 VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
    };
    VkBuffer unsafe_staging{};
    VmaAllocation staging_allocation{};
    VmaAllocationInfo staging_mapped{};
    VkBufferCreateInfo unsafe_staging_info = static_cast<VkBufferCreateInfo>(staging_info);
    result = vmaCreateBuffer(instance.GetAllocator(), &unsafe_staging_info, &staging_alloc_info,
                             &unsafe_staging, &staging_allocation, &staging_mapped);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_ERROR(Render_Vulkan, "Failed allocating loading-icon staging buffer with error {}",
                  result);
        device.destroySampler(loading_icon_sampler);
        device.destroyImageView(loading_icon_view);
        vmaDestroyImage(instance.GetAllocator(), loading_icon_image, loading_icon_allocation);
        loading_icon_available = false;
        return;
    }
    std::memcpy(staging_mapped.pMappedData, icon.pixels.data(), icon_bytes);
    vk::Buffer staging_buffer{unsafe_staging};

    renderpass_cache.EndRendering();
    scheduler.Record([image = loading_icon_image, staging_buffer, size = icon.size](
                         vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange range = {
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        const vk::ImageMemoryBarrier to_transfer = {
            .srcAccessMask = vk::AccessFlagBits::eNone,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                               vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, to_transfer);

        const vk::BufferImageCopy copy = {
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {size, size, 1},
        };
        cmdbuf.copyBufferToImage(staging_buffer, image, vk::ImageLayout::eTransferDstOptimal, copy);

        const vk::ImageMemoryBarrier to_shader = {
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eFragmentShader, {}, {}, {}, to_shader);
    });
    scheduler.Finish();
    vmaDestroyBuffer(instance.GetAllocator(), staging_buffer, staging_allocation);

    // Its own tiny pool/set rather than growing overlay_descriptor_pool - CreateOverlayFont()
    // already sized that one for exactly 1 set, and this keeps the two lifecycles independent
    // (this one only exists loading_icon_available is true).
    const vk::DescriptorPoolSize pool_size = {
        .type = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = 1,
    };
    loading_icon_descriptor_pool = device.createDescriptorPoolUnique({
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    });
    const vk::DescriptorSetLayout set_layout = *overlay_descriptor_layout;
    loading_icon_descriptor_set = device.allocateDescriptorSets({
        .descriptorPool = *loading_icon_descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &set_layout,
    })[0];

    const vk::DescriptorImageInfo image_desc = {
        .sampler = loading_icon_sampler,
        .imageView = loading_icon_view,
        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
    };
    const vk::WriteDescriptorSet write = {
        .dstSet = loading_icon_descriptor_set,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
        .pImageInfo = &image_desc,
    };
    device.updateDescriptorSets(write, {});

    loading_icon_available = true;
}

void RendererVulkan::BuildLayouts() {
    const vk::PushConstantRange push_range = {
        .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
        .offset = 0,
        .size = sizeof(PresentUniformData),
    };

    const auto descriptor_set_layout = present_heap.Layout();
    const vk::PipelineLayoutCreateInfo layout_info = {
        .setLayoutCount = 1,
        .pSetLayouts = &descriptor_set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    };
    present_pipeline_layout = instance.GetDevice().createPipelineLayoutUnique(layout_info);

    const vk::PipelineLayoutCreateInfo cursor_layout_info = {};
    cursor_pipeline_layout = instance.GetDevice().createPipelineLayoutUnique(cursor_layout_info);

    // The overlay samples its bound texture (font atlas, or the loading-icon texture) and takes
    // a per-batch tint + mode via push constant - see vulkan_overlay.frag's PushConstants.
    const vk::PushConstantRange overlay_push_range = {
        .stageFlags = vk::ShaderStageFlagBits::eFragment,
        .offset = 0,
        // vec4 color + int mode, matching vulkan_overlay.frag's PushConstants exactly (see the
        // OverlayPushConstants struct RecordOverlay uses to push it).
        .size = sizeof(float) * 4 + sizeof(s32),
    };
    const vk::DescriptorSetLayout overlay_set_layout = *overlay_descriptor_layout;
    const vk::PipelineLayoutCreateInfo overlay_layout_info = {
        .setLayoutCount = 1,
        .pSetLayouts = &overlay_set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &overlay_push_range,
    };
    overlay_pipeline_layout =
        instance.GetDevice().createPipelineLayoutUnique(overlay_layout_info);
}

void RendererVulkan::BuildPipelines() {
    const vk::VertexInputBindingDescription binding = {
        .binding = 0,
        .stride = sizeof(ScreenRectVertex),
        .inputRate = vk::VertexInputRate::eVertex,
    };

    const std::array attributes = {
        vk::VertexInputAttributeDescription{
            .location = 0,
            .binding = 0,
            .format = vk::Format::eR32G32Sfloat,
            .offset = offsetof(ScreenRectVertex, position),
        },
        vk::VertexInputAttributeDescription{
            .location = 1,
            .binding = 0,
            .format = vk::Format::eR32G32Sfloat,
            .offset = offsetof(ScreenRectVertex, tex_coord),
        },
    };

    const vk::PipelineVertexInputStateCreateInfo vertex_input_info = {
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = static_cast<u32>(attributes.size()),
        .pVertexAttributeDescriptions = attributes.data(),
    };

    const vk::PipelineInputAssemblyStateCreateInfo input_assembly = {
        .topology = vk::PrimitiveTopology::eTriangleStrip,
        .primitiveRestartEnable = false,
    };

    const vk::PipelineRasterizationStateCreateInfo raster_state = {
        .depthClampEnable = false,
        .rasterizerDiscardEnable = false,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eClockwise,
        .depthBiasEnable = false,
        .lineWidth = 1.0f,
    };

    const vk::PipelineMultisampleStateCreateInfo multisampling = {
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
        .sampleShadingEnable = false,
    };

    const vk::PipelineColorBlendAttachmentState colorblend_attachment = {
        .blendEnable = true,
        .srcColorBlendFactor = vk::BlendFactor::eConstantAlpha,
        .dstColorBlendFactor = vk::BlendFactor::eOneMinusConstantAlpha,
        .colorBlendOp = vk::BlendOp::eAdd,
        .srcAlphaBlendFactor = vk::BlendFactor::eConstantAlpha,
        .dstAlphaBlendFactor = vk::BlendFactor::eOneMinusConstantAlpha,
        .alphaBlendOp = vk::BlendOp::eAdd,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };

    const vk::PipelineColorBlendStateCreateInfo color_blending = {
        .logicOpEnable = false,
        .attachmentCount = 1,
        .pAttachments = &colorblend_attachment,
    };

    const vk::Viewport placeholder_viewport = vk::Viewport{0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
    const vk::Rect2D placeholder_scissor = vk::Rect2D{{0, 0}, {1, 1}};
    const vk::PipelineViewportStateCreateInfo viewport_info = {
        .viewportCount = 1,
        .pViewports = &placeholder_viewport,
        .scissorCount = 1,
        .pScissors = &placeholder_scissor,
    };

    const std::array dynamic_states = {
        vk::DynamicState::eBlendConstants,
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    };

    const vk::PipelineDynamicStateCreateInfo dynamic_info = {
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    const vk::PipelineDepthStencilStateCreateInfo depth_info = {
        .depthTestEnable = false,
        .depthWriteEnable = false,
        .depthCompareOp = vk::CompareOp::eAlways,
        .depthBoundsTestEnable = false,
        .stencilTestEnable = false,
    };

    for (u32 i = 0; i < PRESENT_PIPELINES; i++) {
        const std::array shader_stages = {
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex,
                .module = present_vertex_shader,
                .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment,
                .module = present_shaders[i],
                .pName = "main",
            },
        };

        const vk::GraphicsPipelineCreateInfo pipeline_info = {
            .stageCount = static_cast<u32>(shader_stages.size()),
            .pStages = shader_stages.data(),
            .pVertexInputState = &vertex_input_info,
            .pInputAssemblyState = &input_assembly,
            .pViewportState = &viewport_info,
            .pRasterizationState = &raster_state,
            .pMultisampleState = &multisampling,
            .pDepthStencilState = &depth_info,
            .pColorBlendState = &color_blending,
            .pDynamicState = &dynamic_info,
            .layout = *present_pipeline_layout,
            .renderPass = main_present_window.Renderpass(),
        };

        const auto [result, pipeline] =
            instance.GetDevice().createGraphicsPipeline({}, pipeline_info);
        ASSERT_MSG(result == vk::Result::eSuccess, "Unable to build present pipelines");
        present_pipelines[i] = pipeline;
    }

    // Build cursor pipeline (simple position-only, inverted color blending)
    {
        const vk::VertexInputBindingDescription cursor_binding = {
            .binding = 0,
            .stride = sizeof(float) * 2,
            .inputRate = vk::VertexInputRate::eVertex,
        };

        const vk::VertexInputAttributeDescription cursor_attribute = {
            .location = 0,
            .binding = 0,
            .format = vk::Format::eR32G32Sfloat,
            .offset = 0,
        };

        const vk::PipelineVertexInputStateCreateInfo cursor_vertex_input = {
            .vertexBindingDescriptionCount = 1,
            .pVertexBindingDescriptions = &cursor_binding,
            .vertexAttributeDescriptionCount = 1,
            .pVertexAttributeDescriptions = &cursor_attribute,
        };

        const vk::PipelineInputAssemblyStateCreateInfo cursor_input_assembly = {
            .topology = vk::PrimitiveTopology::eTriangleList,
            .primitiveRestartEnable = false,
        };

        const vk::PipelineRasterizationStateCreateInfo cursor_raster = {
            .depthClampEnable = false,
            .rasterizerDiscardEnable = false,
            .cullMode = vk::CullModeFlagBits::eNone,
            .frontFace = vk::FrontFace::eClockwise,
            .depthBiasEnable = false,
            .lineWidth = 1.0f,
        };

        const vk::PipelineMultisampleStateCreateInfo cursor_multisample = {
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
            .sampleShadingEnable = false,
        };

        const vk::PipelineColorBlendAttachmentState cursor_blend_attachment = {
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eOneMinusDstColor,
            .dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcColor,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eOne,
            .dstAlphaBlendFactor = vk::BlendFactor::eZero,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
        };

        const vk::PipelineColorBlendStateCreateInfo cursor_color_blending = {
            .logicOpEnable = false,
            .attachmentCount = 1,
            .pAttachments = &cursor_blend_attachment,
        };

        const vk::Viewport placeholder_vp = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        const vk::Rect2D placeholder_sc = {{0, 0}, {1, 1}};
        const vk::PipelineViewportStateCreateInfo cursor_viewport = {
            .viewportCount = 1,
            .pViewports = &placeholder_vp,
            .scissorCount = 1,
            .pScissors = &placeholder_sc,
        };

        const std::array cursor_dynamic_states = {
            vk::DynamicState::eViewport,
            vk::DynamicState::eScissor,
        };

        const vk::PipelineDynamicStateCreateInfo cursor_dynamic = {
            .dynamicStateCount = static_cast<u32>(cursor_dynamic_states.size()),
            .pDynamicStates = cursor_dynamic_states.data(),
        };

        const vk::PipelineDepthStencilStateCreateInfo cursor_depth = {
            .depthTestEnable = false,
            .depthWriteEnable = false,
            .depthCompareOp = vk::CompareOp::eAlways,
            .depthBoundsTestEnable = false,
            .stencilTestEnable = false,
        };

        const std::array cursor_shader_stages = {
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex,
                .module = cursor_vertex_shader,
                .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment,
                .module = cursor_fragment_shader,
                .pName = "main",
            },
        };

        const vk::GraphicsPipelineCreateInfo cursor_pipeline_info = {
            .stageCount = static_cast<u32>(cursor_shader_stages.size()),
            .pStages = cursor_shader_stages.data(),
            .pVertexInputState = &cursor_vertex_input,
            .pInputAssemblyState = &cursor_input_assembly,
            .pViewportState = &cursor_viewport,
            .pRasterizationState = &cursor_raster,
            .pMultisampleState = &cursor_multisample,
            .pDepthStencilState = &cursor_depth,
            .pColorBlendState = &cursor_color_blending,
            .pDynamicState = &cursor_dynamic,
            .layout = *cursor_pipeline_layout,
            .renderPass = main_present_window.Renderpass(),
        };

        const auto [result, pipeline] =
            instance.GetDevice().createGraphicsPipeline({}, cursor_pipeline_info);
        ASSERT_MSG(result == vk::Result::eSuccess, "Unable to build cursor pipeline");
        cursor_pipeline = pipeline;
    }

    // Build the FPS overlay pipeline.
    {
        const vk::VertexInputBindingDescription overlay_binding = {
            .binding = 0,
            .stride = sizeof(float) * 4,
            .inputRate = vk::VertexInputRate::eVertex,
        };

        const std::array overlay_attributes = {
            vk::VertexInputAttributeDescription{
                .location = 0,
                .binding = 0,
                .format = vk::Format::eR32G32Sfloat,
                .offset = 0,
            },
            vk::VertexInputAttributeDescription{
                .location = 1,
                .binding = 0,
                .format = vk::Format::eR32G32Sfloat,
                .offset = sizeof(float) * 2,
            },
        };

        const vk::PipelineVertexInputStateCreateInfo overlay_vertex_input = {
            .vertexBindingDescriptionCount = 1,
            .pVertexBindingDescriptions = &overlay_binding,
            .vertexAttributeDescriptionCount = static_cast<u32>(overlay_attributes.size()),
            .pVertexAttributeDescriptions = overlay_attributes.data(),
        };

        const vk::PipelineInputAssemblyStateCreateInfo overlay_input_assembly = {
            .topology = vk::PrimitiveTopology::eTriangleList,
            .primitiveRestartEnable = false,
        };

        const vk::PipelineRasterizationStateCreateInfo overlay_raster = {
            .depthClampEnable = false,
            .rasterizerDiscardEnable = false,
            .cullMode = vk::CullModeFlagBits::eNone,
            .frontFace = vk::FrontFace::eClockwise,
            .depthBiasEnable = false,
            .lineWidth = 1.0f,
        };

        const vk::PipelineMultisampleStateCreateInfo overlay_multisample = {
            .rasterizationSamples = vk::SampleCountFlagBits::e1,
            .sampleShadingEnable = false,
        };

        const vk::PipelineColorBlendAttachmentState overlay_blend_attachment = {
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eSrcAlpha,
            .dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eOne,
            .dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
        };

        const vk::PipelineColorBlendStateCreateInfo overlay_color_blending = {
            .logicOpEnable = false,
            .attachmentCount = 1,
            .pAttachments = &overlay_blend_attachment,
        };

        const vk::Viewport overlay_placeholder_vp = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        const vk::Rect2D overlay_placeholder_sc = {{0, 0}, {1, 1}};
        const vk::PipelineViewportStateCreateInfo overlay_viewport = {
            .viewportCount = 1,
            .pViewports = &overlay_placeholder_vp,
            .scissorCount = 1,
            .pScissors = &overlay_placeholder_sc,
        };

        const std::array overlay_dynamic_states = {
            vk::DynamicState::eViewport,
            vk::DynamicState::eScissor,
        };

        const vk::PipelineDynamicStateCreateInfo overlay_dynamic = {
            .dynamicStateCount = static_cast<u32>(overlay_dynamic_states.size()),
            .pDynamicStates = overlay_dynamic_states.data(),
        };

        const vk::PipelineDepthStencilStateCreateInfo overlay_depth = {
            .depthTestEnable = false,
            .depthWriteEnable = false,
            .depthCompareOp = vk::CompareOp::eAlways,
            .depthBoundsTestEnable = false,
            .stencilTestEnable = false,
        };

        const std::array overlay_shader_stages = {
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eVertex,
                .module = overlay_vertex_shader,
                .pName = "main",
            },
            vk::PipelineShaderStageCreateInfo{
                .stage = vk::ShaderStageFlagBits::eFragment,
                .module = overlay_fragment_shader,
                .pName = "main",
            },
        };

        const vk::GraphicsPipelineCreateInfo overlay_pipeline_info = {
            .stageCount = static_cast<u32>(overlay_shader_stages.size()),
            .pStages = overlay_shader_stages.data(),
            .pVertexInputState = &overlay_vertex_input,
            .pInputAssemblyState = &overlay_input_assembly,
            .pViewportState = &overlay_viewport,
            .pRasterizationState = &overlay_raster,
            .pMultisampleState = &overlay_multisample,
            .pDepthStencilState = &overlay_depth,
            .pColorBlendState = &overlay_color_blending,
            .pDynamicState = &overlay_dynamic,
            .layout = *overlay_pipeline_layout,
            .renderPass = main_present_window.Renderpass(),
        };

        const auto [result, pipeline] =
            instance.GetDevice().createGraphicsPipeline({}, overlay_pipeline_info);
        ASSERT_MSG(result == vk::Result::eSuccess, "Unable to build overlay pipeline");
        overlay_pipeline = pipeline;
    }
}

void RendererVulkan::ConfigureFramebufferTexture(TextureInfo& texture,
                                                 const Pica::FramebufferConfig& framebuffer) {
    vk::Device device = instance.GetDevice();
    if (texture.image || texture.image_view) {
        // Queued frames still sample the old texture, so it cannot be freed until they are off the
        // GPU. PresentWindow::RecreateFrame does the same for the same reason.
        main_present_window.WaitPresent();
        scheduler.Finish();
    }
    if (texture.image_view) {
        device.destroyImageView(texture.image_view);
    }
    if (texture.image) {
        vmaDestroyImage(instance.GetAllocator(), texture.image, texture.allocation);
    }

    const VideoCore::PixelFormat pixel_format =
        VideoCore::PixelFormatFromGPUPixelFormat(framebuffer.color_format);
    const vk::Format format = instance.GetTraits(pixel_format).native;
    const vk::ImageCreateInfo image_info = {
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {framebuffer.width, framebuffer.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
    };

    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    VkImage unsafe_image{};
    VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);

    VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info,
                                     &unsafe_image, &texture.allocation, nullptr);
    if (result != VK_SUCCESS) [[unlikely]] {
        // Same reasoning as vk_texture_runtime.cpp's Handle::Create - genuinely reachable under
        // memory pressure, and FillScreen()/screen draw already treat a null texture.image as
        // "not ready yet", so leave this Handle without a real image rather than crashing.
        LOG_CRITICAL(Render_Vulkan, "Failed allocating {}x{} screen texture with error {}, skipping",
                    image_info.extent.width, image_info.extent.height, result);
        texture.allocation = VK_NULL_HANDLE;
        texture.image = vk::Image{};
        texture.image_view = vk::ImageView{};
        texture.width = 0;
        texture.height = 0;
        return;
    }
    texture.image = vk::Image{unsafe_image};

    const vk::ImageViewCreateInfo view_info = {
        .image = texture.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange{
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
    };
    const vk::Result view_result = device.createImageView(&view_info, nullptr, &texture.image_view);
    if (view_result != vk::Result::eSuccess) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed creating screen texture view with error {}, skipping",
                    vk::to_string(view_result));
        vmaDestroyImage(instance.GetAllocator(), texture.image, texture.allocation);
        texture.allocation = VK_NULL_HANDLE;
        texture.image = vk::Image{};
        texture.image_view = vk::ImageView{};
        texture.width = 0;
        texture.height = 0;
        return;
    }

    texture.width = framebuffer.width;
    texture.height = framebuffer.height;
    texture.format = framebuffer.color_format;
    FillScreen(Common::Vec3<u8>{0, 0, 0}, texture);
}

void RendererVulkan::FillScreen(Common::Vec3<u8> color, const TextureInfo& texture) {
    // When loading some 3GX extensions, FillScreen may be called before texture image is available
    if (!texture.image) {
        return;
    }

    const vk::ClearColorValue clear_color = {
        .float32 =
            std::array{
                color.r() / 255.0f,
                color.g() / 255.0f,
                color.b() / 255.0f,
                1.0f,
            },
    };

    renderpass_cache.EndRendering();
    scheduler.Record([image = texture.image, clear_color](vk::CommandBuffer cmdbuf) {
        const vk::ImageSubresourceRange range = {
            .aspectMask = vk::ImageAspectFlagBits::eColor,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };

        const vk::ImageMemoryBarrier pre_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };

        const vk::ImageMemoryBarrier post_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eFragmentShader,
                               vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, pre_barrier);

        cmdbuf.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal, clear_color, range);

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                               vk::PipelineStageFlagBits::eFragmentShader,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barrier);
    });
}

void RendererVulkan::ReloadPipeline(Settings::StereoRenderOption render_3d) {
    switch (render_3d) {
    case Settings::StereoRenderOption::Anaglyph:
        current_pipeline = 1;
        break;
    case Settings::StereoRenderOption::Interlaced:
    case Settings::StereoRenderOption::ReverseInterlaced:
        current_pipeline = 2;
        draw_info.reverse_interlaced = render_3d == Settings::StereoRenderOption::ReverseInterlaced;
        break;
    default:
        current_pipeline = 0;
        break;
    }
}

void RendererVulkan::DrawSingleScreen(u32 screen_id, float x, float y, float w, float h,
                                      Layout::DisplayOrientation orientation) {
    const ScreenInfo& screen_info = screen_infos[screen_id];
    if (!screen_info.image_view) [[unlikely]] {
        // The screen texture failed to (re)allocate (e.g. out of device memory during a
        // resolution change) - skip drawing this screen for now rather than binding a null view.
        return;
    }
    const Common::Rectangle<f32> texcoords = upscale_targets[screen_id].active
                                                 ? Common::Rectangle<f32>{0.f, 0.f, 1.f, 1.f}
                                                 : screen_info.texcoords;

    std::array<ScreenRectVertex, 4> vertices;
    switch (orientation) {
    case Layout::DisplayOrientation::Landscape:
        vertices = {{
            ScreenRectVertex(x, y, texcoords.bottom, texcoords.left),
            ScreenRectVertex(x + w, y, texcoords.bottom, texcoords.right),
            ScreenRectVertex(x, y + h, texcoords.top, texcoords.left),
            ScreenRectVertex(x + w, y + h, texcoords.top, texcoords.right),
        }};
        break;
    case Layout::DisplayOrientation::Portrait:
        vertices = {{
            ScreenRectVertex(x, y, texcoords.bottom, texcoords.right),
            ScreenRectVertex(x + w, y, texcoords.top, texcoords.right),
            ScreenRectVertex(x, y + h, texcoords.bottom, texcoords.left),
            ScreenRectVertex(x + w, y + h, texcoords.top, texcoords.left),
        }};
        std::swap(h, w);
        break;
    case Layout::DisplayOrientation::LandscapeFlipped:
        vertices = {{
            ScreenRectVertex(x, y, texcoords.top, texcoords.right),
            ScreenRectVertex(x + w, y, texcoords.top, texcoords.left),
            ScreenRectVertex(x, y + h, texcoords.bottom, texcoords.right),
            ScreenRectVertex(x + w, y + h, texcoords.bottom, texcoords.left),
        }};
        break;
    case Layout::DisplayOrientation::PortraitFlipped:
        vertices = {{
            ScreenRectVertex(x, y, texcoords.top, texcoords.left),
            ScreenRectVertex(x + w, y, texcoords.bottom, texcoords.left),
            ScreenRectVertex(x, y + h, texcoords.top, texcoords.right),
            ScreenRectVertex(x + w, y + h, texcoords.bottom, texcoords.right),
        }};
        std::swap(h, w);
        break;
    default:
        LOG_ERROR(Render_Vulkan, "Unknown DisplayOrientation: {}", orientation);
        break;
    }

    const u64 size = sizeof(ScreenRectVertex) * vertices.size();
    auto [data, offset, invalidate] = vertex_buffer.Map(size, 16);
    std::memcpy(data, vertices.data(), size);
    vertex_buffer.Commit(size);

    const u32 scale_factor = GetResolutionScaleFactor();
    draw_info.i_resolution =
        Common::MakeVec(static_cast<f32>(screen_info.texture.width * scale_factor),
                        static_cast<f32>(screen_info.texture.height * scale_factor),
                        1.0f / static_cast<f32>(screen_info.texture.width * scale_factor),
                        1.0f / static_cast<f32>(screen_info.texture.height * scale_factor));
    draw_info.o_resolution = Common::MakeVec(h, w, 1.0f / h, 1.0f / w);
    draw_info.screen_id_l = screen_id;

    scheduler.Record([this, offset = offset, info = draw_info](vk::CommandBuffer cmdbuf) {
        const u32 first_vertex = static_cast<u32>(offset) / sizeof(ScreenRectVertex);
        cmdbuf.pushConstants(*present_pipeline_layout,
                             vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eVertex,
                             0, sizeof(info), &info);

        cmdbuf.bindVertexBuffers(0, vertex_buffer.Handle(), {0});
        cmdbuf.draw(4, 1, first_vertex, 0);
    });
}

void RendererVulkan::DrawSingleScreenStereo(u32 screen_id_l, u32 screen_id_r, float x, float y,
                                            float w, float h,
                                            Layout::DisplayOrientation orientation) {
    const ScreenInfo& screen_info_l = screen_infos[screen_id_l];
    const ScreenInfo& screen_info_r = screen_infos[screen_id_r];
    if (!screen_info_l.image_view || !screen_info_r.image_view) [[unlikely]] {
        return;
    }
    const auto& texcoords = screen_info_l.texcoords;

    std::array<ScreenRectVertex, 4> vertices;
    switch (orientation) {
    case Layout::DisplayOrientation::Landscape:
        vertices = {{
            ScreenRectVertex(x, y, texcoords.bottom, texcoords.left),
            ScreenRectVertex(x + w, y, texcoords.bottom, texcoords.right),
            ScreenRectVertex(x, y + h, texcoords.top, texcoords.left),
            ScreenRectVertex(x + w, y + h, texcoords.top, texcoords.right),
        }};
        break;
    case Layout::DisplayOrientation::Portrait:
        vertices = {{
            ScreenRectVertex(x, y, texcoords.bottom, texcoords.right),
            ScreenRectVertex(x + w, y, texcoords.top, texcoords.right),
            ScreenRectVertex(x, y + h, texcoords.bottom, texcoords.left),
            ScreenRectVertex(x + w, y + h, texcoords.top, texcoords.left),
        }};
        std::swap(h, w);
        break;
    case Layout::DisplayOrientation::LandscapeFlipped:
        vertices = {{
            ScreenRectVertex(x, y, texcoords.top, texcoords.right),
            ScreenRectVertex(x + w, y, texcoords.top, texcoords.left),
            ScreenRectVertex(x, y + h, texcoords.bottom, texcoords.right),
            ScreenRectVertex(x + w, y + h, texcoords.bottom, texcoords.left),
        }};
        break;
    case Layout::DisplayOrientation::PortraitFlipped:
        vertices = {{
            ScreenRectVertex(x, y, texcoords.top, texcoords.left),
            ScreenRectVertex(x + w, y, texcoords.bottom, texcoords.left),
            ScreenRectVertex(x, y + h, texcoords.top, texcoords.right),
            ScreenRectVertex(x + w, y + h, texcoords.bottom, texcoords.right),
        }};
        std::swap(h, w);
        break;
    default:
        LOG_ERROR(Render_Vulkan, "Unknown DisplayOrientation: {}", orientation);
        break;
    }

    const u64 size = sizeof(ScreenRectVertex) * vertices.size();
    auto [data, offset, invalidate] = vertex_buffer.Map(size, 16);
    std::memcpy(data, vertices.data(), size);
    vertex_buffer.Commit(size);

    const u32 scale_factor = GetResolutionScaleFactor();
    draw_info.i_resolution =
        Common::MakeVec(static_cast<f32>(screen_info_l.texture.width * scale_factor),
                        static_cast<f32>(screen_info_l.texture.height * scale_factor),
                        1.0f / static_cast<f32>(screen_info_l.texture.width * scale_factor),
                        1.0f / static_cast<f32>(screen_info_l.texture.height * scale_factor));
    draw_info.o_resolution = Common::MakeVec(h, w, 1.0f / h, 1.0f / w);
    draw_info.screen_id_l = screen_id_l;
    draw_info.screen_id_r = screen_id_r;

    scheduler.Record([this, offset = offset, info = draw_info](vk::CommandBuffer cmdbuf) {
        const u32 first_vertex = static_cast<u32>(offset) / sizeof(ScreenRectVertex);
        cmdbuf.pushConstants(*present_pipeline_layout,
                             vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eVertex,
                             0, sizeof(info), &info);

        cmdbuf.bindVertexBuffers(0, vertex_buffer.Handle(), {0});
        cmdbuf.draw(4, 1, first_vertex, 0);
    });
}

void RendererVulkan::ApplySecondLayerOpacity(float alpha) {
    scheduler.Record([alpha](vk::CommandBuffer cmdbuf) {
        const std::array<float, 4> blend_constants = {0.0f, 0.0f, 0.0f, alpha};
        cmdbuf.setBlendConstants(blend_constants.data());
    });
}

void RendererVulkan::DrawTopScreen(const Layout::FramebufferLayout& layout,
                                   const Common::Rectangle<u32>& top_screen) {
    if (!layout.top_screen_enabled) {
        return;
    }
    int leftside, rightside;
    leftside = Settings::values.swap_eyes_3d.GetValue() ? 1 : 0;
    rightside = Settings::values.swap_eyes_3d.GetValue() ? 0 : 1;

    const bool custom_layout =
        Settings::values.layout_option.GetValue() == Settings::LayoutOption::CustomLayout;
    const int top_rotation = custom_layout ? Settings::values.custom_top_rotation.GetValue() : 0;
    const Common::Rectangle<u32> effective_top_screen =
        Layout::RotatedScreenRect(top_screen, top_rotation);
    const float top_screen_left = static_cast<float>(effective_top_screen.left);
    const float top_screen_top = static_cast<float>(effective_top_screen.top);
    const float top_screen_width = static_cast<float>(effective_top_screen.GetWidth());
    const float top_screen_height = static_cast<float>(effective_top_screen.GetHeight());

    const auto orientation = Layout::OrientationForRotation(top_rotation, layout.GetOrientation());
    switch (layout.render_3d_mode) {
    case Settings::StereoRenderOption::Off: {
        const int eye = static_cast<int>(Settings::values.mono_render_option.GetValue());
        DrawSingleScreen(eye, top_screen_left, top_screen_top, top_screen_width, top_screen_height,
                         orientation);
        break;
    }
    case Settings::StereoRenderOption::SideBySide: {
        DrawSingleScreen(leftside, top_screen_left / 2, top_screen_top, top_screen_width / 2,
                         top_screen_height, orientation);
        draw_info.layer = 1;
        DrawSingleScreen(rightside, static_cast<float>((top_screen_left / 2) + (layout.width / 2)),
                         top_screen_top, top_screen_width / 2, top_screen_height, orientation);
        break;
    }
    case Settings::StereoRenderOption::SideBySideFull: {
        DrawSingleScreen(leftside, top_screen_left, top_screen_top, top_screen_width,
                         top_screen_height, orientation);
        draw_info.layer = 1;
        DrawSingleScreen(rightside, top_screen_left + layout.width / 2, top_screen_top,
                         top_screen_width, top_screen_height, orientation);
        break;
    }
    case Settings::StereoRenderOption::CardboardVR: {
        DrawSingleScreen(leftside, top_screen_left, top_screen_top, top_screen_width,
                         top_screen_height, orientation);
        draw_info.layer = 1;
        DrawSingleScreen(
            rightside, top_screen_left - 2.0f * layout.cardboard.user_x_shift + (layout.width / 2),
            top_screen_top, top_screen_width, top_screen_height, orientation);
        break;
    }
    case Settings::StereoRenderOption::Anaglyph:
    case Settings::StereoRenderOption::Interlaced:
    case Settings::StereoRenderOption::ReverseInterlaced: {
        DrawSingleScreenStereo(leftside, rightside, top_screen_left, top_screen_top,
                               top_screen_width, top_screen_height, orientation);
        break;
    }
    }
}

void RendererVulkan::DrawBottomScreen(const Layout::FramebufferLayout& layout,
                                      const Common::Rectangle<u32>& bottom_screen) {
    if (!layout.bottom_screen_enabled) {
        return;
    }

    const bool custom_layout =
        Settings::values.layout_option.GetValue() == Settings::LayoutOption::CustomLayout;
    const int bottom_rotation =
        custom_layout ? Settings::values.custom_bottom_rotation.GetValue() : 0;
    const Common::Rectangle<u32> effective_bottom_screen =
        Layout::RotatedScreenRect(bottom_screen, bottom_rotation);
    const float bottom_screen_left = static_cast<float>(effective_bottom_screen.left);
    const float bottom_screen_top = static_cast<float>(effective_bottom_screen.top);
    const float bottom_screen_width = static_cast<float>(effective_bottom_screen.GetWidth());
    const float bottom_screen_height = static_cast<float>(effective_bottom_screen.GetHeight());

    const auto orientation =
        Layout::OrientationForRotation(bottom_rotation, layout.GetOrientation());

    switch (layout.render_3d_mode) {
    case Settings::StereoRenderOption::Off: {
        DrawSingleScreen(2, bottom_screen_left, bottom_screen_top, bottom_screen_width,
                         bottom_screen_height, orientation);

        break;
    }
    case Settings::StereoRenderOption::SideBySide: // Bottom screen is identical on both sides
    {
        DrawSingleScreen(2, bottom_screen_left / 2, bottom_screen_top, bottom_screen_width / 2,
                         bottom_screen_height, orientation);
        draw_info.layer = 1;
        DrawSingleScreen(2, static_cast<float>((bottom_screen_left / 2) + (layout.width / 2)),
                         bottom_screen_top, bottom_screen_width / 2, bottom_screen_height,
                         orientation);
        break;
    }
    case Settings::StereoRenderOption::SideBySideFull: {
        DrawSingleScreen(2, bottom_screen_left, bottom_screen_top, bottom_screen_width,
                         bottom_screen_height, orientation);
        draw_info.layer = 1;
        DrawSingleScreen(2, bottom_screen_left + layout.width / 2, bottom_screen_top,
                         bottom_screen_width, bottom_screen_height, orientation);
        break;
    }
    case Settings::StereoRenderOption::CardboardVR: {
        DrawSingleScreen(2, bottom_screen_left, bottom_screen_top, bottom_screen_width,
                         bottom_screen_height, orientation);
        draw_info.layer = 1;
        DrawSingleScreen(
            2, bottom_screen_left - 2.0f * layout.cardboard.user_x_shift + (layout.width / 2),
            bottom_screen_top, bottom_screen_width, bottom_screen_height, orientation);
        break;
    }
    case Settings::StereoRenderOption::Anaglyph:
    case Settings::StereoRenderOption::Interlaced:
    case Settings::StereoRenderOption::ReverseInterlaced: {
        DrawSingleScreenStereo(2, 2, bottom_screen_left, bottom_screen_top, bottom_screen_width,
                               bottom_screen_height, orientation);
        break;
    }
    }
}

void RendererVulkan::DrawScreens(Frame* frame, const Layout::FramebufferLayout& layout,
                                 bool flipped) {
    if (settings.bg_color_update_requested.exchange(false)) {
        clear_color.float32[0] = Settings::values.bg_red.GetValue();
        clear_color.float32[1] = Settings::values.bg_green.GetValue();
        clear_color.float32[2] = Settings::values.bg_blue.GetValue();
    }
    if (settings.shader_update_requested.exchange(false)) {
        ReloadPipeline(layout.render_3d_mode);
    }

    // Build overlay geometry before the present render pass opens otherwise a flush
    // can happen mid build causing a crash.
    renderpass_cache.EndRendering();
    overlay_text.BeginFrame();
    const bool loading_covers_screen = loading_active && !loading_fading_out;
    OverlayDraw fps_overlay = loading_covers_screen ? OverlayDraw{} : PrepareFpsOverlay(layout);
    OverlayDraw shader_compile_overlay =
        loading_covers_screen ? OverlayDraw{} : PrepareShaderCompileOverlay(layout);
    OverlayDraw loading_overlay = PrepareLoadingOverlay(layout);
    OverlayDraw ingame_settings_overlay = PrepareIngameSettingsOverlay(layout);
    OverlayDraw hold_progress_ring = PrepareHoldProgressRing(layout);
    OverlayDraw layout_editor = PrepareLayoutEditor(layout);
    UploadOverlayGlyphs();

    PrepareUpscaling(layout);
    PrepareDraw(frame, layout);

    const auto& top_screen = layout.top_screen;
    const auto& bottom_screen = layout.bottom_screen;
    draw_info.modelview = MakeOrthographicMatrix(layout.width, layout.height);

    draw_info.layer = 0;

    // Apply the initial default opacity value; Needed to avoid flickering
    ApplySecondLayerOpacity(1.0f);

    // For CustomLayout the two rects can actually overlap, so which one is drawn last (and
    // therefore visible on top) is its own setting rather than swap_screen, which just controls
    // draw order for layouts where the screens never overlap in the first place.
    const bool top_drawn_last =
        Settings::values.layout_option.GetValue() == Settings::LayoutOption::CustomLayout
            ? Settings::values.custom_top_screen_on_top.GetValue()
            : Settings::values.swap_screen.GetValue();

    if (!top_drawn_last) {
        DrawTopScreen(layout, top_screen);
        draw_info.layer = 0;
        if (layout.bottom_opacity < 1) {
            ApplySecondLayerOpacity(layout.bottom_opacity);
        }
        DrawBottomScreen(layout, bottom_screen);
    } else {
        DrawBottomScreen(layout, bottom_screen);
        draw_info.layer = 0;
        if (layout.top_opacity < 1) {
            ApplySecondLayerOpacity(layout.top_opacity);
        }
        DrawTopScreen(layout, top_screen);
    }

    if (layout.additional_screen_enabled) {
        const auto& additional_screen = layout.additional_screen;
        if (!layout.additional_screen_is_bottom) {
            DrawTopScreen(layout, additional_screen);
        } else {
            DrawBottomScreen(layout, additional_screen);
        }
    }

    DrawCursor(layout);

    RecordOverlay(std::move(fps_overlay));
    RecordOverlay(std::move(shader_compile_overlay));
    RecordOverlay(std::move(loading_overlay));
    RecordOverlay(std::move(ingame_settings_overlay));
    RecordOverlay(std::move(hold_progress_ring));
    RecordOverlay(std::move(layout_editor));

    scheduler.Record([](vk::CommandBuffer cmdbuf) { cmdbuf.endRenderPass(); });
}

void RendererVulkan::DrawCursor(const Layout::FramebufferLayout& layout) {
    const auto cursor = render_window.GetCursorInfo();
    if (!cursor.visible) {
        return;
    }

    const float buf_w = static_cast<float>(layout.width);
    const float buf_h = static_cast<float>(layout.height);

    const float abs_y = layout.bottom_screen.top + cursor.projected_y;
    const float cy = (abs_y / buf_h) * 2.0f - 1.0f;
    const float ratio = static_cast<float>(layout.bottom_screen.GetHeight()) / 30.0f;
    const float rw = ratio / buf_w;
    const float rh = ratio / buf_h;
    const float bt = (layout.bottom_screen.top / buf_h) * 2.0f - 1.0f;
    const float bb = (layout.bottom_screen.bottom / buf_h) * 2.0f - 1.0f;

    // One crosshair is 12 vertices. Labo VR gets a matching crosshair in the
    // right-eye copy so the pointer sits at a comfortable binocular depth.
    std::array<float, 48> vertices{};
    std::size_t vertex_data_size = 0;
    const auto append_crosshair = [&](float horizontal_offset) {
        const float abs_x = layout.bottom_screen.left + cursor.projected_x + horizontal_offset;
        const float cx = (abs_x / buf_w) * 2.0f - 1.0f;
        const float bl = ((layout.bottom_screen.left + horizontal_offset) / buf_w) * 2.0f - 1.0f;
        const float br = ((layout.bottom_screen.right + horizontal_offset) / buf_w) * 2.0f - 1.0f;

        const float vl = std::fmax(cx - rw / 5.0f, bl);
        const float vr = std::fmin(cx + rw / 5.0f, br);
        const float vt = std::fmax(cy - rh, bt);
        const float vb = std::fmin(cy + rh, bb);
        const float hl = std::fmax(cx - rw, bl);
        const float hr = std::fmin(cx + rw, br);
        const float ht = std::fmax(cy - rh / 5.0f, bt);
        const float hb = std::fmin(cy + rh / 5.0f, bb);

        const std::array<float, 24> crosshair{
            vl, vt, vr, vt, vr, vb, vl, vt, vr, vb, vl, vb,
            hl, ht, hr, ht, hr, hb, hl, ht, hr, hb, hl, hb,
        };
        std::copy(crosshair.begin(), crosshair.end(), vertices.begin() + vertex_data_size);
        vertex_data_size += crosshair.size();
    };

    append_crosshair(0.0f);
    if (layout.render_3d_mode == Settings::StereoRenderOption::CardboardVR) {
        append_crosshair(layout.width / 2.0f - 2.0f * layout.cardboard.user_x_shift);
    }

    const u64 size = vertex_data_size * sizeof(float);
    auto [data, offset, invalidate] = vertex_buffer.Map(size, 16);
    std::memcpy(data, vertices.data(), size);
    vertex_buffer.Commit(size);

    scheduler.Record([this, offset = offset, vertex_count = static_cast<u32>(vertex_data_size / 2),
                      pipeline = cursor_pipeline](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
        cmdbuf.bindVertexBuffers(0, vertex_buffer.Handle(), {0});
        const u32 first_vertex = static_cast<u32>(offset) / (sizeof(float) * 2);
        cmdbuf.draw(vertex_count, 1, first_vertex, 0);
    });
}

namespace {
// Builds overlay geometry in output-pixel coordinates, emitting position + atlas-UV vertices.
class OverlayBuilder {
public:
    OverlayBuilder(std::vector<float>& verts, OverlayText& text, float width, float height)
        : verts{verts}, overlay_text{text}, inv_w{2.0f / width}, inv_h{2.0f / height} {}

    u32 VertexCount() const {
        return static_cast<u32>(verts.size() / kFloatsPerVertex);
    }

    void AddRect(float x0, float y0, float x1, float y1) {
        PushQuad(x0, y0, x1, y1, OverlayText::WHITE_UV, OverlayText::WHITE_UV,
                 OverlayText::WHITE_UV, OverlayText::WHITE_UV);
    }

    // A rect of size (w, h) centered at (cx, cy), rotated about its own center - same corner-
    // rotation math as GpuCanvas::EmitQuad (gpu_canvas.cpp), ported here since OverlayBuilder has
    // no rotation support of its own and this is the only overlay pass that needs it (the
    // hold-progress ring's spokes).
    void AddRotatedRect(float cx, float cy, float w, float h, float rotation_radians) {
        const float hx = w * 0.5f, hy = h * 0.5f;
        const float cos_r = std::cos(rotation_radians), sin_r = std::sin(rotation_radians);
        const auto rotate = [&](float dx, float dy) {
            return std::pair<float, float>{cx + dx * cos_r - dy * sin_r,
                                           cy + dx * sin_r + dy * cos_r};
        };
        const auto [x0, y0] = rotate(-hx, -hy);
        const auto [x1, y1] = rotate(hx, -hy);
        const auto [x2, y2] = rotate(-hx, hy);
        const auto [x3, y3] = rotate(hx, hy);
        const float l0 = x0 * inv_w - 1.0f, t0 = y0 * inv_h - 1.0f;
        const float l1 = x1 * inv_w - 1.0f, t1 = y1 * inv_h - 1.0f;
        const float l2 = x2 * inv_w - 1.0f, t2 = y2 * inv_h - 1.0f;
        const float l3 = x3 * inv_w - 1.0f, t3 = y3 * inv_h - 1.0f;
        const float u = OverlayText::WHITE_UV, v = OverlayText::WHITE_UV;
        verts.insert(verts.end(), {
                                      l0, t0, u, v, l1, t1, u, v, l2, t2, u, v,
                                      l1, t1, u, v, l3, t3, u, v, l2, t2, u, v,
                                  });
    }

    // Unlike AddRect (which pins every corner to one atlas texel for flat fills), this spans real
    // UVs across the quad - for sampling an actual image (the loading screen's icon background).
    void AddTexturedRect(float x0, float y0, float x1, float y1, float u0, float v0, float u1,
                         float v1) {
        PushQuad(x0, y0, x1, y1, u0, v0, u1, v1);
    }

    void AddText(float ox, float oy, std::string_view text, float scale) {
        float pen = std::round(ox);
        const float baseline = std::round(oy) + OverlayText::Baseline(scale);
        for (std::size_t index = 0; index < text.size();) {
            const OverlayText::Glyph& glyph =
                overlay_text.GetGlyph(OverlayText::DecodeUtf8(text, index), scale);
            if (glyph.width > 0.0f && glyph.height > 0.0f) {
                const float x = std::round(pen) + glyph.bearing_x;
                const float y = baseline - glyph.bearing_y;
                PushQuad(x, y, x + glyph.width, y + glyph.height, glyph.u0, glyph.v0, glyph.u1,
                         glyph.v1);
            }
            pen += glyph.advance;
        }
    }

private:
    static constexpr int kFloatsPerVertex = 4;

    void PushQuad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1) {
        const float l = x0 * inv_w - 1.0f;
        const float r = x1 * inv_w - 1.0f;
        const float t = y0 * inv_h - 1.0f;
        const float b = y1 * inv_h - 1.0f;
        verts.insert(verts.end(), {
                                      l, t, u0, v0, r, t, u1, v0, r, b, u1, v1,
                                      l, t, u0, v0, r, b, u1, v1, l, b, u0, v1,
                                  });
    }

    std::vector<float>& verts;
    OverlayText& overlay_text;
    float inv_w;
    float inv_h;
};

// Matches vulkan_overlay.frag's PushConstants layout exactly (vec4 + int, tightly packed).
struct OverlayPushConstants {
    std::array<float, 4> color;
    s32 mode;
};

// Mirrors citra_switch/ui_theme.cpp's DarkPalette() exactly (CurrentPalette() always returns it -
// there's no light/dark toggle exposed today). Duplicated rather than shared because this file
// can't depend on the citra_switch frontend target - kept in sync by hand if DarkPalette() changes.
namespace UiColor {
constexpr std::array<float, 4> kBg = {0x17 / 255.0f, 0x18 / 255.0f, 0x1B / 255.0f, 1.0f};
constexpr std::array<float, 4> kSurface = {0x24 / 255.0f, 0x26 / 255.0f, 0x2B / 255.0f, 1.0f};
constexpr std::array<float, 4> kSurfaceWarm = {0x39 / 255.0f, 0x36 / 255.0f, 0x2D / 255.0f, 1.0f};
constexpr std::array<float, 4> kAccent = {0xFA / 255.0f, 0xAA / 255.0f, 0x49 / 255.0f, 1.0f};
constexpr std::array<float, 4> kAccentDim = {0x8C / 255.0f, 0x5F / 255.0f, 0x29 / 255.0f, 1.0f};
constexpr std::array<float, 4> kText = {0xF1 / 255.0f, 0xF2 / 255.0f, 0xF4 / 255.0f, 1.0f};
constexpr std::array<float, 4> kTextDim = {0x9B / 255.0f, 0xA0 / 255.0f, 0xA6 / 255.0f, 1.0f};
} // namespace UiColor
} // namespace

RendererVulkan::OverlayDraw RendererVulkan::PrepareFpsOverlay(
    const Layout::FramebufferLayout& layout) {
    if (!Settings::values.show_fps.GetValue()) {
        return {};
    }

    // Refresh the frame rate a couple of times a second so the reading stays legible.
    const auto now = std::chrono::steady_clock::now();
    if (overlay_last_update.time_since_epoch().count() == 0 ||
        now - overlay_last_update >= std::chrono::milliseconds(500)) {
#ifdef __SWITCH__
        overlay_game_fps = static_cast<float>(system.GetLastPerfStats().game_fps);
#else
        overlay_game_fps = static_cast<float>(system.GetAndResetPerfStats().game_fps);
#endif
        overlay_last_update = now;
    }

    char text[16];
    const int fps = std::clamp(static_cast<int>(std::lround(overlay_game_fps)), 0, 999);
    std::snprintf(text, sizeof(text), "FPS %d", fps);

    const float w = static_cast<float>(layout.width);
    const float h = static_cast<float>(layout.height);
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    // Font em size scaled to the output so the counter stays a consistent size everywhere.
    const float em = std::max(14.0f, std::round(h / 32.0f));
    const float scale = em / OverlayFont::kBakePixelHeight;
    const float margin = std::round(em * 0.6f);
    const float pad = std::round(em * 0.35f);

    // A *tasteful* box around the menu.
    const auto [ink_top, ink_bottom] = overlay_text.InkBounds(text, scale);

    std::vector<float> verts;
    verts.reserve(256);
    OverlayBuilder builder{verts, overlay_text, w, h};

    const float text_w = overlay_text.Measure(text, scale);

    builder.AddRect(margin - pad, margin + ink_top - pad, margin + text_w + pad,
                    margin + ink_bottom + pad);
    const u32 box_vertices = builder.VertexCount();

    builder.AddText(margin, margin, text, scale);
    const u32 glyph_vertices = builder.VertexCount() - box_vertices;

    const u64 size = verts.size() * sizeof(float);
    auto [data, offset, invalidate] = overlay_vertex_buffer.Map(size, 16);
    std::memcpy(data, verts.data(), size);
    overlay_vertex_buffer.Commit(size);

    constexpr std::array<float, 4> box_color = {0.0f, 0.0f, 0.0f, 0.55f};
    constexpr std::array<float, 4> text_color = {0.53f, 1.0f, 0.53f, 1.0f};

    OverlayDraw overlay;
    overlay.base_vertex = static_cast<u32>(offset) / (sizeof(float) * 4);
    overlay.batches.push_back({box_color, 0, box_vertices});
    if (glyph_vertices > 0) {
        overlay.batches.push_back({text_color, box_vertices, glyph_vertices});
    }
    return overlay;
}

RendererVulkan::OverlayDraw RendererVulkan::PrepareShaderCompileOverlay(
    const Layout::FramebufferLayout& layout) {
    if (!Settings::values.show_shader_compile_progress.GetValue()) {
        return {};
    }
    const auto progress = Common::ShaderCompileStats::GetProgress();
    if (!progress) {
        return {};
    }

    char text[48];
    std::snprintf(text, sizeof(text), "Compiling shaders: %u/%u", progress->done,
                 progress->total);

    const float w = static_cast<float>(layout.width);
    const float h = static_cast<float>(layout.height);
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    const float em = std::max(14.0f, std::round(h / 32.0f));
    const float scale = em / OverlayFont::kBakePixelHeight;
    const float margin = std::round(em * 0.6f);
    const float pad = std::round(em * 0.6f);
    const float line_h = OverlayFont::kLineHeight * scale;

    const float top = Settings::values.show_fps.GetValue() ? margin + line_h + pad * 2.0f : margin;

    const auto [ink_top, ink_bottom] = overlay_text.InkBounds(text, scale);

    std::vector<float> verts;
    verts.reserve(256);
    OverlayBuilder builder{verts, overlay_text, w, h};

    const float text_w = overlay_text.Measure(text, scale);

    constexpr float kOutlineWidth = 2.0f;
    constexpr float kAccentHeight = 3.0f;
    const float box_x0 = margin - pad;
    const float box_y0 = top + ink_top - pad;
    const float box_x1 = margin + text_w + pad;
    const float box_y1 = top + ink_bottom + pad;

    constexpr std::array<float, 4> c_outline = {0.0f, 0.0f, 0.0f, 1.0f};
    const std::array<float, 4>& c_panel = UiColor::kSurface;
    const std::array<float, 4>& c_accent = UiColor::kAccent;
    const std::array<float, 4>& c_text = UiColor::kText;

    std::vector<OverlayDraw::Batch> batches;
    const auto emit = [&](const std::array<float, 4>& color, u32 start) {
        const u32 count = builder.VertexCount() - start;
        if (count > 0) {
            batches.push_back({color, start, count});
        }
    };

    {
        const u32 s = builder.VertexCount();
        builder.AddRect(box_x0 - kOutlineWidth, box_y0 - kOutlineWidth, box_x1 + kOutlineWidth,
                        box_y1 + kOutlineWidth);
        emit(c_outline, s);
    }
    {
        const u32 s = builder.VertexCount();
        builder.AddRect(box_x0, box_y0, box_x1, box_y1);
        emit(c_panel, s);
    }
    {
        const u32 s = builder.VertexCount();
        builder.AddRect(box_x0, box_y0, box_x1, box_y0 + kAccentHeight);
        emit(c_accent, s);
    }
    {
        const u32 s = builder.VertexCount();
        builder.AddText(margin, top, text, scale);
        emit(c_text, s);
    }

    const u64 size = verts.size() * sizeof(float);
    auto [data, offset, invalidate] = overlay_vertex_buffer.Map(size, 16);
    std::memcpy(data, verts.data(), size);
    overlay_vertex_buffer.Commit(size);

    OverlayDraw overlay;
    overlay.base_vertex = static_cast<u32>(offset) / (sizeof(float) * 4);
    overlay.batches = std::move(batches);
    return overlay;
}

void RendererVulkan::SetLoadingProgress(VideoCore::LoadCallbackStage stage, std::size_t current,
                                        std::size_t total, std::string_view object) {
    constexpr auto kPresentInterval = std::chrono::milliseconds(33);
    const auto now = LoadingClock::now();
    const bool stage_changed = !loading_active || loading_stage != stage;

    if (!loading_active) {
        loading_active = true;
        loading_shown_since = now;
        loading_progress = 0.0f;
    }
    loading_stage = stage;

    const float fraction =
        total > 0 ? std::min(static_cast<float>(current) / static_cast<float>(total), 1.0f) : 0.0f;
    struct ProgressSpan {
        std::string_view object;
        float start;
        float end;
    };
    constexpr std::array<ProgressSpan, 4> kProgressSpans{{
        {"Vertex Shader", 0.0f, 0.25f},
        {"Fragment Shader", 0.25f, 0.9f},
        {"Geometry Shader", 0.9f, 0.92f},
        {"Pipeline", 0.92f, 1.0f},
    }};
    float progress = stage == VideoCore::LoadCallbackStage::Complete ? 1.0f : 0.0f;
    for (const ProgressSpan& span : kProgressSpans) {
        if (stage == VideoCore::LoadCallbackStage::Build && object == span.object) {
            progress = span.start + (span.end - span.start) * fraction;
        }
    }
    loading_progress = std::max(loading_progress, progress);

    loading_fading_out = false;
    loading_waiting_for_game = stage == VideoCore::LoadCallbackStage::Complete;
    if (loading_waiting_for_game) {
        loading_wait_since = now;
        loading_frame_pending = false;
        loading_last_probe = now;
        Core::PerfStats::game_frames_updated = false;
    } else if (!stage_changed && now - loading_last_present < kPresentInterval) {
        return;
    }

    loading_last_present = now;
    SwapBuffers();
}

bool RendererVulkan::GuestScreenHasContent(u32 screen) {
    const auto& framebuffer = pica.regs.framebuffer_config[screen];
    const auto& color_fill =
        screen == 0 ? pica.regs_lcd.color_fill_top : pica.regs_lcd.color_fill_bottom;
    if (color_fill.is_enabled) {
        return false;
    }
    const PAddr address =
        framebuffer.active_fb == 0 ? framebuffer.address_left1 : framebuffer.address_left2;
    const u32 size = framebuffer.stride * framebuffer.height;
    if (address == 0 || size == 0) {
        return false;
    }
    const MemoryRef ref = memory.GetPhysicalRef(address);
    if (!ref || ref.GetSize() < size) {
        return false;
    }
    rasterizer.FlushRegion(address, size);

    const u32 bpp = Pica::BytesPerPixel(framebuffer.color_format);
    u32 color_mask = 0xFFFFFF;
    switch (framebuffer.color_format) {
    case Pica::PixelFormat::RGBA8:
        color_mask = 0xFFFFFF00;
        break;
    case Pica::PixelFormat::RGB565:
        color_mask = 0xFFFF;
        break;
    case Pica::PixelFormat::RGB5A1:
        color_mask = 0xFFFE;
        break;
    case Pica::PixelFormat::RGBA4:
        color_mask = 0xFFF0;
        break;
    default:
        break;
    }

    constexpr u32 kSamples = 512;
    constexpr u32 kMinLitSamples = 8;
    const u32 pixels = size / bpp;
    const u32 step = std::max(1u, pixels / kSamples) | 1;
    const u8* data = ref.GetPtr();
    u32 lit = 0;
    for (u32 i = 0; i < pixels; i += step) {
        u32 value = 0;
        std::memcpy(&value, data + static_cast<std::size_t>(i) * bpp, bpp);
        lit += (value & color_mask) != 0 ? 1 : 0;
    }
    return lit >= kMinLitSamples;
}

void RendererVulkan::UpdateLoadingScreen() {
    if (!loading_active || !loading_waiting_for_game) {
        return;
    }
    constexpr auto kFadeOutTime = std::chrono::milliseconds(350);
    constexpr auto kMaxWait = std::chrono::seconds(30);
    constexpr auto kProbeInterval = std::chrono::milliseconds(100);

    const auto now = LoadingClock::now();
    if (loading_fading_out) {
        if (now - loading_fade_since >= kFadeOutTime) {
            loading_active = false;
            loading_waiting_for_game = false;
            loading_fading_out = false;
        }
        return;
    }

    loading_frame_pending |= Core::PerfStats::game_frames_updated;
    bool game_visible = false;
    if (loading_frame_pending && now - loading_last_probe >= kProbeInterval) {
        loading_frame_pending = false;
        loading_last_probe = now;
        game_visible = GuestScreenHasContent(0) || GuestScreenHasContent(1);
    }
    if (game_visible || now - loading_wait_since >= kMaxWait) {
        loading_fading_out = true;
        loading_fade_since = now;
    }
}

RendererVulkan::OverlayDraw RendererVulkan::PrepareLoadingOverlay(
    const Layout::FramebufferLayout& layout) {
    if (!loading_active) {
        return {};
    }

    const float w = static_cast<float>(layout.width);
    const float h = static_cast<float>(layout.height);
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    const char* const title = loading_stage == VideoCore::LoadCallbackStage::Complete
                                  ? "Starting game..."
                                  : "Loading shaders...";

    constexpr float kFadeInSeconds = 0.25f;
    constexpr float kFadeOutSeconds = 0.35f;
    const auto now = LoadingClock::now();
    const auto seconds_since = [now](LoadingClock::time_point since) {
        return std::chrono::duration<float>(now - since).count();
    };
    const float cover_alpha =
        loading_fading_out
            ? std::clamp(1.0f - seconds_since(loading_fade_since) / kFadeOutSeconds, 0.0f, 1.0f)
            : 1.0f;
    const float content_alpha =
        cover_alpha * std::clamp(seconds_since(loading_shown_since) / kFadeInSeconds, 0.0f, 1.0f);

    const float title_em = std::max(18.0f, std::round(h / 32.0f));
    const float title_scale = title_em / OverlayFont::kBakePixelHeight;
    const float title_line_h = OverlayFont::kLineHeight * title_scale;
    const float title_w = overlay_text.Measure(title, title_scale);

    const float icon_size = loading_icon_available ? std::round(h * 0.2f) : 0.0f;
    const float bar_w = std::round(w * 0.26f);
    const float bar_h = std::max(4.0f, std::round(h / 144.0f));
    const float gap = std::round(h * 0.035f);
    const float content_h = (icon_size > 0.0f ? icon_size + gap : 0.0f) + bar_h + gap * 0.5f +
                            title_line_h;
    const float center_x = std::round(w * 0.5f);
    float y = std::round((h - content_h) * 0.5f);

    std::vector<float> verts;
    verts.reserve(512);
    OverlayBuilder builder{verts, overlay_text, w, h};
    std::vector<OverlayDraw::Batch> batches;
    const auto emit = [&](std::array<float, 4> color, float alpha, u32 start) {
        color[3] *= alpha;
        const u32 count = builder.VertexCount() - start;
        if (count > 0) {
            batches.push_back({color, start, count});
        }
    };

    {
        const u32 s = builder.VertexCount();
        builder.AddRect(0.0f, 0.0f, w, h);
        emit({0.0f, 0.0f, 0.0f, 1.0f}, cover_alpha, s);
    }

    if (icon_size > 0.0f) {
        const u32 s = builder.VertexCount();
        const float x = std::round(center_x - icon_size * 0.5f);
        builder.AddTexturedRect(x, y, x + icon_size, y + icon_size, 0.0f, 0.0f, 1.0f, 1.0f);
        batches.push_back({{1.0f, 1.0f, 1.0f, content_alpha},
                           s,
                           builder.VertexCount() - s,
                           loading_icon_descriptor_set,
                           1});
        y += icon_size + gap;
    }

    const float bar_x = std::round(center_x - bar_w * 0.5f);
    {
        const u32 s = builder.VertexCount();
        builder.AddRect(bar_x, y, bar_x + bar_w, y + bar_h);
        emit(UiColor::kSurfaceWarm, content_alpha, s);
    }
    if (loading_progress > 0.0f) {
        const u32 s = builder.VertexCount();
        builder.AddRect(bar_x, y, bar_x + bar_w * loading_progress, y + bar_h);
        emit(UiColor::kAccent, content_alpha, s);
    }
    y += bar_h + std::round(gap * 0.5f);

    {
        const u32 s = builder.VertexCount();
        builder.AddText(std::round(center_x - title_w * 0.5f), y, title, title_scale);
        emit(UiColor::kTextDim, content_alpha, s);
    }

    const u64 size = verts.size() * sizeof(float);
    auto [data, offset, invalidate] = overlay_vertex_buffer.Map(size, 16);
    std::memcpy(data, verts.data(), size);
    overlay_vertex_buffer.Commit(size);

    OverlayDraw overlay;
    overlay.base_vertex = static_cast<u32>(offset) / (sizeof(float) * 4);
    overlay.batches = std::move(batches);
    return overlay;
}

// Driven entirely by Common::IngameOverlay::GetState() - citra_switch.cpp's RunGame() owns all
// navigation/settings logic (it's the only side with access to settings_model.h/game_settings.h)
// and just publishes the resulting rows/selection/hints here every frame; this function only
// draws them. Windowed rather than scrolled (only kVisibleRows around the selection are ever
// emitted) since the overlay pipeline has no per-region scissor to clip a scrolling list against.
RendererVulkan::OverlayDraw RendererVulkan::PrepareIngameSettingsOverlay(
    const Layout::FramebufferLayout& layout) {
    if (!Common::IngameOverlay::IsOpen()) {
        overlay_was_open_last_frame = false;
        return {};
    }
    const Common::IngameOverlay::State state = Common::IngameOverlay::GetState();
    if (!state.open) {
        overlay_was_open_last_frame = false;
        return {};
    }

    constexpr double kOpenAnimSeconds = 0.18;
    constexpr float kOpenSlideDistance = 30.0f;
    const auto now = std::chrono::steady_clock::now();
    if (!overlay_was_open_last_frame) {
        overlay_open_since = now;
    }
    overlay_was_open_last_frame = true;
    const double open_elapsed = std::chrono::duration<double>(now - overlay_open_since).count();
    const float open_t = static_cast<float>(std::clamp(open_elapsed / kOpenAnimSeconds, 0.0, 1.0));
    const float open_f = open_t - 1.0f;
    const float open_eased = open_f * open_f * open_f + 1.0f; // ease-out cubic
    const float open_offset = (1.0f - open_eased) * kOpenSlideDistance;

    const float w = static_cast<float>(layout.width);
    const float h = static_cast<float>(layout.height);
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    const float title_em = std::max(20.0f, std::round(h / 26.0f));
    const float row_em = std::max(16.0f, std::round(h / 34.0f));
    const float hint_em = std::max(13.0f, std::round(h / 42.0f));
    const float title_scale = title_em / OverlayFont::kBakePixelHeight;
    const float row_scale = row_em / OverlayFont::kBakePixelHeight;
    const float hint_scale = hint_em / OverlayFont::kBakePixelHeight;
    const float title_line_h = OverlayFont::kLineHeight * title_scale;
    const float row_line_h = OverlayFont::kLineHeight * row_scale;
    const float hint_line_h = OverlayFont::kLineHeight * hint_scale;

    constexpr int kVisibleRows = 8;
    const int total_rows = static_cast<int>(state.rows.size());
    const int window_size = std::min(kVisibleRows, total_rows);
    int scroll_start = state.selected - window_size / 2;
    scroll_start = std::clamp(scroll_start, 0, std::max(0, total_rows - window_size));

    const float pad = std::round(title_em * 0.9f);
    const float row_h = std::round(row_line_h * 1.9f);
    const float slider_w = std::round(row_em * 5.0f);
    const float slider_value_w = overlay_text.Measure("100%", row_scale);
    float content_w = 0.0f;
    for (const Common::IngameOverlay::Row& row : state.rows) {
        float row_w = overlay_text.Measure(row.label, row_scale);
        if (row.slider >= 0.0f) {
            row_w += pad * 1.5f + slider_w + slider_value_w;
        } else if (!row.value.empty()) {
            row_w += pad + overlay_text.Measure(row.value, row_scale);
        }
        content_w = std::max(content_w, row_w);
    }
    const float panel_w = std::round(
        std::clamp(content_w + pad * 2.0f, std::round(w * 0.42f), std::round(w * 0.9f)));
    const float rows_h = static_cast<float>(window_size) * row_h;
    const std::vector<std::string> desc_lines =
        state.description.empty()
            ? std::vector<std::string>{}
            : overlay_text.Wrap(state.description, hint_scale, panel_w - pad * 2.0f);
    const float desc_h = desc_lines.empty()
                            ? 0.0f
                            : static_cast<float>(desc_lines.size()) * hint_line_h + pad * 0.5f;
    const float panel_h = pad + title_line_h + pad * 0.5f + rows_h + desc_h + pad;
    const float panel_x0 = std::round((w - panel_w) * 0.5f);
    const float panel_y0 = std::round((h - panel_h) * 0.5f + open_offset);

    std::vector<float> verts;
    verts.reserve(2048);
    OverlayBuilder builder{verts, overlay_text, w, h};

    constexpr std::array<float, 4> c_dim = {0.0f, 0.0f, 0.0f, 0.65f};
    const std::array<float, 4>& c_panel = UiColor::kSurface;
    const std::array<float, 4>& c_accent = UiColor::kAccent;
    const std::array<float, 4>& c_title = UiColor::kText;
    const std::array<float, 4>& c_row_selected = UiColor::kSurfaceWarm;
    const std::array<float, 4>& c_row_armed = UiColor::kAccentDim;
    const std::array<float, 4>& c_text = UiColor::kText;
    const std::array<float, 4>& c_text_dim = UiColor::kTextDim;
    constexpr std::array<float, 4> c_outline = {0.0f, 0.0f, 0.0f, 1.0f};
    constexpr float kAccentHeight = 3.0f;
    constexpr float kHeaderUnderlineHeight = 2.0f;
    constexpr float kOutlineWidth = 2.0f;

    std::vector<OverlayDraw::Batch> batches;
    const auto emit = [&](const std::array<float, 4>& color, u32 start) {
        const u32 count = builder.VertexCount() - start;
        if (count > 0) {
            batches.push_back({color, start, count});
        }
    };

    {
        const u32 s = builder.VertexCount();
        builder.AddRect(0.0f, 0.0f, w, h);
        emit(c_dim, s);
    }
    {
        const u32 s = builder.VertexCount();
        builder.AddRect(panel_x0 - kOutlineWidth, panel_y0 - kOutlineWidth,
                        panel_x0 + panel_w + kOutlineWidth, panel_y0 + panel_h + kOutlineWidth);
        emit(c_outline, s);
    }
    {
        const u32 s = builder.VertexCount();
        builder.AddRect(panel_x0, panel_y0, panel_x0 + panel_w, panel_y0 + panel_h);
        emit(c_panel, s);
    }
    {
        const u32 s = builder.VertexCount();
        builder.AddRect(panel_x0, panel_y0, panel_x0 + panel_w, panel_y0 + kAccentHeight);
        emit(c_accent, s);
    }

    float y = panel_y0 + pad;
    {
        const u32 s = builder.VertexCount();
        builder.AddText(panel_x0 + pad, y, state.title, title_scale);
        emit(c_title, s);
    }
    y += title_line_h + pad * 0.5f;

    for (int i = scroll_start; i < scroll_start + window_size; ++i) {
        const Common::IngameOverlay::Row& row = state.rows[static_cast<std::size_t>(i)];
        if (row.is_header) {
            const float text_y = y + (row_h - row_line_h) * 0.5f;
            {
                const u32 s = builder.VertexCount();
                builder.AddText(panel_x0 + pad, text_y, row.label, row_scale);
                emit(c_accent, s);
            }
            const u32 s = builder.VertexCount();
            builder.AddRect(panel_x0 + pad, y + row_h - kHeaderUnderlineHeight,
                            panel_x0 + panel_w - pad, y + row_h);
            emit(c_accent, s);
            y += row_h;
            continue;
        }
        const bool selected = i == state.selected;
        const bool armed = selected && state.armed;
        if (selected) {
            const u32 s = builder.VertexCount();
            builder.AddRect(panel_x0 + pad * 0.5f, y, panel_x0 + panel_w - pad * 0.5f, y + row_h);
            emit(armed ? c_row_armed : c_row_selected, s);
        }
        const float text_y = y + (row_h - row_line_h) * 0.5f;
        {
            const u32 s = builder.VertexCount();
            builder.AddText(panel_x0 + pad, text_y, row.label, row_scale);
            emit(selected ? c_text : c_text_dim, s);
        }
        if (!row.value.empty()) {
            const float value_w = overlay_text.Measure(row.value, row_scale);
            if (row.slider >= 0.0f) {
                const float bar_h = std::max(4.0f, std::round(row_em * 0.35f));
                const float bar_x = std::round(panel_x0 + panel_w - pad - slider_value_w -
                                               pad * 0.5f - slider_w);
                const float bar_y = std::round(y + (row_h - bar_h) * 0.5f);
                const u32 track = builder.VertexCount();
                builder.AddRect(bar_x, bar_y, bar_x + slider_w, bar_y + bar_h);
                emit(UiColor::kBg, track);
                if (row.slider > 0.0f) {
                    const u32 fill = builder.VertexCount();
                    builder.AddRect(bar_x, bar_y,
                                    bar_x + std::round(slider_w * std::min(row.slider, 1.0f)),
                                    bar_y + bar_h);
                    emit(c_accent, fill);
                }
            }
            const u32 s = builder.VertexCount();
            builder.AddText(panel_x0 + panel_w - pad - value_w, text_y, row.value, row_scale);
            emit(selected ? c_text : c_text_dim, s);
        }
        y += row_h;
    }

    if (!desc_lines.empty()) {
        y += pad * 0.5f;
        for (const std::string& line : desc_lines) {
            const u32 s = builder.VertexCount();
            builder.AddText(panel_x0 + pad, y, line, hint_scale);
            emit(c_text_dim, s);
            y += hint_line_h;
        }
    }

    if (!state.hints.empty()) {
        float hx = panel_x0 + pad;
        const float hint_y = h - hint_line_h - pad * 0.5f;
        for (const auto& hint : state.hints) {
            const std::string text = hint.button + ": " + hint.label;
            const u32 s = builder.VertexCount();
            builder.AddText(hx, hint_y, text, hint_scale);
            emit(c_text_dim, s);
            hx += overlay_text.Measure(text, hint_scale) + pad;
        }
    }

    const u64 size = verts.size() * sizeof(float);
    auto [data, offset, invalidate] = overlay_vertex_buffer.Map(size, 16);
    std::memcpy(data, verts.data(), size);
    overlay_vertex_buffer.Commit(size);

    OverlayDraw overlay;
    overlay.base_vertex = static_cast<u32>(offset) / (sizeof(float) * 4);
    overlay.batches = std::move(batches);
    return overlay;
}

// Fill-up ring for the Plus+Minus hold-to-open gesture (see citra_switch.cpp's RunGame, which
// publishes Common::IngameOverlay::SetHoldProgress every frame the chord is held). Hollow-centered
// (Breath of the Wild style) - a ring of small tangential segments rather than radial spokes, so
// nothing is drawn near the center. Each segment gets its own thin black backing rect (drawn
// first, slightly larger) to fake a stroke outline, since OverlayBuilder has no fan/arc/outline
// primitive of its own (only rects - see AddRotatedRect above).
RendererVulkan::OverlayDraw RendererVulkan::PrepareHoldProgressRing(
    const Layout::FramebufferLayout& layout) {
    const float progress = Common::IngameOverlay::GetHoldProgress();
    if (progress <= 0.0f) {
        hold_ring_was_active_last_frame = false;
        return {};
    }
    const float w = static_cast<float>(layout.width);
    const float h = static_cast<float>(layout.height);
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    constexpr double kPopAnimSeconds = 0.15;
    const auto now = std::chrono::steady_clock::now();
    if (!hold_ring_was_active_last_frame) {
        hold_ring_pop_since = now;
    }
    hold_ring_was_active_last_frame = true;
    const double pop_elapsed = std::chrono::duration<double>(now - hold_ring_pop_since).count();
    const float pop_t = static_cast<float>(std::clamp(pop_elapsed / kPopAnimSeconds, 0.0, 1.0));
    const float pop_f = pop_t - 1.0f;
    const float pop_eased = pop_f * pop_f * pop_f + 1.0f; // ease-out cubic

    const float cx = w * 0.5f;
    // Rests in the upper-middle area rather than dead center - "pops up" from the top edge into
    // this resting spot as pop_eased ramps 0->1.
    const float rest_cy = h * 0.22f;
    const float start_cy = -h * 0.05f;
    const float cy = start_cy + (rest_cy - start_cy) * pop_eased;
    const float scale = 0.7f + 0.3f * pop_eased;

    constexpr int kSegmentCount = 40;
    constexpr float kOutlineMargin = 2.0f;
    const float radius = std::round(std::min(w, h) * 0.045f) * scale;
    const float thickness = std::max(3.0f, radius * 0.42f);
    // Chord length for one segment's arc slice, with a little overlap so segments visually touch.
    const float arc_len = 2.0f * radius * std::sin(3.14159265f / static_cast<float>(kSegmentCount)) * 1.35f;

    std::vector<float> verts;
    verts.reserve(static_cast<std::size_t>(kSegmentCount) * 24);
    OverlayBuilder builder{verts, overlay_text, w, h};

    constexpr std::array<float, 4> c_outline = {0.0f, 0.0f, 0.0f, 0.9f};
    const std::array<float, 4>& c_lit = UiColor::kAccent;
    const std::array<float, 4>& c_dim = UiColor::kSurfaceWarm;

    std::vector<OverlayDraw::Batch> batches;
    const auto emit = [&](const std::array<float, 4>& color, u32 start) {
        const u32 count = builder.VertexCount() - start;
        if (count > 0) {
            batches.push_back({color, start, count});
        }
    };

    const int lit_segments =
        static_cast<int>(std::round(progress * static_cast<float>(kSegmentCount)));

    // Outline pass first - every segment slot, slightly larger, in black.
    {
        const u32 s = builder.VertexCount();
        for (int i = 0; i < kSegmentCount; ++i) {
            const float angle = (static_cast<float>(i) / static_cast<float>(kSegmentCount)) *
                                    6.2831853f - 1.5707963f;
            const float seg_cx = cx + std::cos(angle) * radius;
            const float seg_cy = cy + std::sin(angle) * radius;
            builder.AddRotatedRect(seg_cx, seg_cy, thickness + kOutlineMargin * 2.0f,
                                   arc_len + kOutlineMargin * 2.0f, angle);
        }
        emit(c_outline, s);
    }

    // Fill pass - lit segments (progress so far) then dim ones, each its own batch by color.
    for (int i = 0; i < kSegmentCount; ++i) {
        const float angle =
            (static_cast<float>(i) / static_cast<float>(kSegmentCount)) * 6.2831853f - 1.5707963f;
        const float seg_cx = cx + std::cos(angle) * radius;
        const float seg_cy = cy + std::sin(angle) * radius;
        const u32 s = builder.VertexCount();
        // A rect's local +y axis points tangentially (not radially) once rotated by `angle`
        // directly - see AddRotatedRect's rotation convention.
        builder.AddRotatedRect(seg_cx, seg_cy, thickness, arc_len, angle);
        emit(i < lit_segments ? c_lit : c_dim, s);
    }

    const u64 size = verts.size() * sizeof(float);
    auto [data, offset, invalidate] = overlay_vertex_buffer.Map(size, 16);
    std::memcpy(data, verts.data(), size);
    overlay_vertex_buffer.Commit(size);

    OverlayDraw overlay;
    overlay.base_vertex = static_cast<u32>(offset) / (sizeof(float) * 4);
    overlay.batches = std::move(batches);
    return overlay;
}

// The CPU-canvas-as-texture approach was scaffolded here but never adopted — the in-game settings
// screen (citra_switch/ingame_settings.cpp) ended up using the nwindow-handoff native-framebuffer
// approach instead. CreateMenuCanvas/DestroyMenuCanvas/DrawMenuCanvas and the menu_* pipeline/
// image/buffer fields were dead code (DrawMenuCanvas's own IsMenuCanvasVisible() guard always
// returned false, since nothing ever called SetMenuCanvas) and have been removed.

// Outlines both screens while the touch layout editor is open, brightening whichever one is
// currently grabbed, and shows the control hint along the bottom. The screens themselves are
// already drawn by the normal custom-layout path, so this only adds the chrome.
RendererVulkan::OverlayDraw RendererVulkan::PrepareLayoutEditor(
    const Layout::FramebufferLayout& layout) {
    if (!VideoCore::IsLayoutEditorVisible()) {
        return {};
    }
    const VideoCore::LayoutEditorState state = VideoCore::GetLayoutEditorState();
    if (!state.visible || state.canvas_width <= 0 || state.canvas_height <= 0) {
        return {};
    }

    const float w = static_cast<float>(layout.width);
    const float h = static_cast<float>(layout.height);
    if (w <= 0.0f || h <= 0.0f) {
        return {};
    }

    // The editor works in canvas pixels; the output is normally the same 1280x720, but scale
    // anyway so this stays correct if the window size ever differs.
    const float sx = w / static_cast<float>(state.canvas_width);
    const float sy = h / static_cast<float>(state.canvas_height);

    std::vector<float> verts;
    verts.reserve(1024);
    OverlayBuilder builder{verts, overlay_text, w, h};

    constexpr std::array<float, 4> c_outline = {0.0f, 0.0f, 0.0f, 1.0f};
    const std::array<float, 4>& c_idle = UiColor::kTextDim;
    const std::array<float, 4>& c_active = UiColor::kAccent;
    const std::array<float, 4> c_active_fill = {UiColor::kAccent[0], UiColor::kAccent[1],
                                                UiColor::kAccent[2], 0.22f};
    const std::array<float, 4>& c_chip_bg = UiColor::kSurface;
    const std::array<float, 4>& c_chip_bg_active = UiColor::kAccentDim;
    const std::array<float, 4>& c_chip_text = UiColor::kText;
    const std::array<float, 4>& c_desc_text = UiColor::kTextDim;
    constexpr float kOutlineWidth = 2.0f;

    std::vector<OverlayDraw::Batch> batches;
    const auto emit = [&](const std::array<float, 4>& color, u32 start) {
        const u32 count = builder.VertexCount() - start;
        if (count > 0) {
            batches.push_back({color, start, count});
        }
    };

    const float em = std::max(14.0f, std::round(h / 32.0f));
    const float scale = em / OverlayFont::kBakePixelHeight;
    const float idle_thickness = std::max(2.0f, std::round(h / 240.0f));
    const float active_thickness = idle_thickness * 2.0f;

    const auto add_border = [&](float x0, float y0, float x1, float y1, float thickness) {
        builder.AddRect(x0, y0, x1, y0 + thickness);             // top
        builder.AddRect(x0, y1 - thickness, x1, y1);             // bottom
        builder.AddRect(x0, y0, x0 + thickness, y1);             // left
        builder.AddRect(x1 - thickness, y0, x1, y1);             // right
    };

    // Selected screen gets an obvious translucent accent wash over the whole rect plus a thick
    // accent border; unselected screens get a thin, muted border only - much harder to miss than
    // a colour-only outline swap when the actual 3D scene is competing for attention behind it.
    const auto draw_screen = [&](const VideoCore::LayoutEditorRect& r, int rotation,
                                 bool selected) {
        const auto visible = Layout::RotatedScreenRect(
            {static_cast<u32>(r.x), static_cast<u32>(r.y), static_cast<u32>(r.x + r.w),
             static_cast<u32>(r.y + r.h)},
            rotation);
        const float x0 = visible.left * sx;
        const float y0 = visible.top * sy;
        const float x1 = visible.right * sx;
        const float y1 = visible.bottom * sy;
        if (selected) {
            const u32 s = builder.VertexCount();
            builder.AddRect(x0, y0, x1, y1);
            emit(c_active_fill, s);
        }
        const u32 s = builder.VertexCount();
        add_border(x0, y0, x1, y1, selected ? active_thickness : idle_thickness);
        emit(selected ? c_active : c_idle, s);
    };
    draw_screen(state.top, state.top_rotation_degrees, state.selected_top);
    draw_screen(state.bottom, state.bottom_rotation_degrees, state.selected_bottom);

    // A single long sentence used to overflow the screen once controller hints were added
    // alongside the touch ones. Button chips (small badge + a one/two-word label, same idea as
    // canvas.h's DrawButtonChip/DrawHint the native-framebuffer screens use) pack the same
    // information into much less width, wrapped across two rows.
    struct ChipHint {
        const char* chip;
        std::string label;
        bool active = false;
    };
    const std::array<ChipHint, 5> row_common{{
        {"A", "Save", false},
        {"B", "Cancel", false},
        {"X", state.aspect_locked ? "Free stretch" : "Lock aspect", !state.aspect_locked},
        {"-", "Reset", false},
        {"Y", state.rotation_mode ? "Stop rotating" : "Rotate", state.rotation_mode},
    }};
    const std::array<ChipHint, 6> row_controller{{
        {"LS", "Move", false},
        {"RS", "Stretch", false},
        {"ZL/ZR", "Scale", false},
        {"L/R", "Select", false},
        {"D-Pad L/R", "Opacity", false},
        {"D-Pad U/D", "Layer", false},
    }};

    const float line_h = OverlayFont::kLineHeight * scale;
    const float chip_pad_x = std::round(em * 0.35f);
    const float chip_h = std::round(line_h + chip_pad_x);
    const float chip_label_gap = std::round(em * 0.3f);
    const float entry_gap = std::round(em * 0.7f);
    const float row_gap = std::round(em * 0.3f);
    const float bottom_margin = std::round(em * 0.6f);

    struct ChipDraw {
        float chip_x0, chip_y0, chip_x1, chip_y1;
        float chip_text_x, chip_text_y;
        const char* chip_text;
        float desc_text_x, desc_text_y;
        std::string desc_text;
        bool active;
    };
    std::vector<ChipDraw> draws;

    const auto chip_width = [&](const char* chip) {
        return std::max(chip_h, overlay_text.Measure(chip, scale) + 2.0f * chip_pad_x);
    };
    const auto row_width = [&](const auto& row) {
        float total = 0.0f;
        for (const auto& entry : row) {
            total += chip_width(entry.chip) + chip_label_gap +
                     overlay_text.Measure(entry.label, scale) + entry_gap;
        }
        return total - entry_gap;
    };
    const auto layout_row = [&](const auto& row, float row_top) {
        float x = std::round((w - row_width(row)) * 0.5f);
        for (const auto& entry : row) {
            const float cw = chip_width(entry.chip);
            const float chip_text_w = overlay_text.Measure(entry.chip, scale);
            ChipDraw d;
            d.chip_x0 = x;
            d.chip_y0 = row_top;
            d.chip_x1 = x + cw;
            d.chip_y1 = row_top + chip_h;
            d.chip_text_x = std::round(x + (cw - chip_text_w) * 0.5f);
            d.chip_text_y = std::round(row_top + (chip_h - line_h) * 0.5f);
            d.chip_text = entry.chip;
            d.desc_text_x = std::round(x + cw + chip_label_gap);
            d.desc_text_y = std::round(row_top + (chip_h - line_h) * 0.5f);
            d.desc_text = entry.label;
            d.active = entry.active;
            draws.push_back(d);
            x = std::round(x + cw + chip_label_gap + overlay_text.Measure(entry.label, scale) +
                           entry_gap);
        }
    };

    const float row1_top = std::round(h - bottom_margin - chip_h);
    const float row2_top = std::round(row1_top - row_gap - chip_h);
    layout_row(row_controller, row2_top);
    layout_row(row_common, row1_top);

    // Outline, then background (surface, or accent_dim while that chip's mode is active), per chip
    // so an active mode reads as an obvious colour change rather than just a word swap.
    for (const auto& d : draws) {
        const u32 s = builder.VertexCount();
        builder.AddRect(d.chip_x0 - kOutlineWidth, d.chip_y0 - kOutlineWidth,
                        d.chip_x1 + kOutlineWidth, d.chip_y1 + kOutlineWidth);
        emit(c_outline, s);
    }
    for (const auto& d : draws) {
        const u32 s = builder.VertexCount();
        builder.AddRect(d.chip_x0, d.chip_y0, d.chip_x1, d.chip_y1);
        emit(d.active ? c_chip_bg_active : c_chip_bg, s);
    }
    {
        const u32 s = builder.VertexCount();
        for (const auto& d : draws) {
            builder.AddText(d.chip_text_x, d.chip_text_y, d.chip_text, scale);
        }
        emit(c_chip_text, s);
    }
    for (const auto& d : draws) {
        const u32 s = builder.VertexCount();
        builder.AddText(d.desc_text_x, d.desc_text_y, d.desc_text, scale);
        emit(d.active ? c_active : c_desc_text, s);
    }

    const std::string rotation_line = fmt::format("Top {}deg   Bottom {}deg",
                                                  state.top_rotation_degrees,
                                                  state.bottom_rotation_degrees);
    const float rotation_line_w = overlay_text.Measure(rotation_line, scale);
    {
        const u32 s = builder.VertexCount();
        builder.AddText(std::round((w - rotation_line_w) * 0.5f),
                        std::round(row2_top - row_gap - line_h), rotation_line, scale);
        emit(state.rotation_mode ? c_active : c_desc_text, s);
    }

    const u64 size = verts.size() * sizeof(float);
    if (size == 0) {
        return {};
    }
    auto [data, offset, invalidate] = overlay_vertex_buffer.Map(size, 16);
    std::memcpy(data, verts.data(), size);
    overlay_vertex_buffer.Commit(size);

    OverlayDraw overlay;
    overlay.base_vertex = static_cast<u32>(offset) / (sizeof(float) * 4);
    overlay.batches = std::move(batches);
    return overlay;
}

void RendererVulkan::RecordOverlay(OverlayDraw overlay) {
    if (overlay.batches.empty()) {
        return;
    }
    scheduler.Record([this, base_vertex = overlay.base_vertex,
                      batches = std::move(overlay.batches)](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, overlay_pipeline);
        cmdbuf.bindVertexBuffers(0, overlay_vertex_buffer.Handle(), {0});
        for (const auto& b : batches) {
            const vk::DescriptorSet set = b.descriptor_set ? b.descriptor_set : overlay_descriptor_set;
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *overlay_pipeline_layout, 0,
                                      set, {});
            const OverlayPushConstants pc{b.color, b.mode};
            cmdbuf.pushConstants(*overlay_pipeline_layout, vk::ShaderStageFlagBits::eFragment, 0,
                                 static_cast<u32>(sizeof(OverlayPushConstants)), &pc);
            cmdbuf.draw(b.count, 1, base_vertex + b.first, 0);
        }
    });
}

void RendererVulkan::SwapBuffers() {
    // EmuThread's pause loop calls this every 16ms indefinitely regardless of pause state (see
    // emulation.cpp), so while the window has been handed to the menu this is pure wasted work -
    // Present()'s own gate is what actually prevents the crash, this is just avoiding the churn.
    if (main_present_window.IsPresentationSuspended()) {
        return;
    }
    system.perf_stats->StartSwap();
    screenRendered = false;
    UpdateLoadingScreen();
#ifndef ANDROID
    if (Settings::values.layout_option.GetValue() == Settings::LayoutOption::SeparateWindows) {
        ASSERT(secondary_window);
        secondaryWindowEnabled = true;
    } else {
        secondaryWindowEnabled = false;
    }
#endif

#ifdef ANDROID
    if (secondary_window) {
        secondaryWindowEnabled = true;
    } else {
        secondaryWindowEnabled = false;
    }
#endif

    const Layout::FramebufferLayout& layout = render_window.GetFramebufferLayout();
    PrepareRendertarget();
    RenderScreenshot();
    isSecondaryWindow = false;
    RenderToWindow(main_present_window, layout, false);
#ifndef ANDROID
    if (Settings::values.layout_option.GetValue() == Settings::LayoutOption::SeparateWindows) {
        ASSERT(secondary_window);
        const auto& secondary_layout = secondary_window->GetFramebufferLayout();
        if (!secondary_present_window_ptr) {
            secondary_present_window_ptr = std::make_unique<PresentWindow>(
                *secondary_window, instance, scheduler, IsLowRefreshRate());
        }
        isSecondaryWindow = true;
        RenderToWindow(*secondary_present_window_ptr, secondary_layout, false);
        secondary_window->PollEvents();
    }
#endif

#ifdef ANDROID
    if (secondary_window) {
        const auto& secondary_layout = secondary_window->GetFramebufferLayout();
        if (!secondary_present_window_ptr) {
            secondary_present_window_ptr = std::make_unique<PresentWindow>(
                *secondary_window, instance, scheduler, IsLowRefreshRate());
        }
        isSecondaryWindow = true;
        RenderToWindow(*secondary_present_window_ptr, secondary_layout, false);
        secondary_window->PollEvents();
    }
#endif
    // Submit the work of a skipped frame without waiting for the GPU.
    if (!screenRendered) {
        scheduler.Flush();
    }

    system.perf_stats->EndSwap();
    rasterizer.TickFrame();
    EndFrame();
}

void RendererVulkan::RenderScreenshot() {
    if (!settings.screenshot_requested.exchange(false)) {
        return;
    }

    if (!TryRenderScreenshotWithHostMemory()) {
        RenderScreenshotWithStagingCopy();
    }

    settings.screenshot_complete_callback(false);
}

void RendererVulkan::RenderScreenshotWithStagingCopy() {
    const vk::Device device = instance.GetDevice();

    const Layout::FramebufferLayout layout{settings.screenshot_framebuffer_layout};
    const u32 width = layout.width;
    const u32 height = layout.height;

    const vk::BufferCreateInfo staging_buffer_info = {
        .size = width * height * 4,
        .usage = vk::BufferUsageFlagBits::eTransferDst,
    };

    const VmaAllocationCreateInfo alloc_create_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT |
                 VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        .requiredFlags = 0,
        .preferredFlags = 0,
        .pool = VK_NULL_HANDLE,
        .pUserData = nullptr,
    };

    VkBuffer unsafe_buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo alloc_info;
    VkBufferCreateInfo unsafe_buffer_info = static_cast<VkBufferCreateInfo>(staging_buffer_info);

    VkResult result = vmaCreateBuffer(instance.GetAllocator(), &unsafe_buffer_info,
                                      &alloc_create_info, &unsafe_buffer, &allocation, &alloc_info);
    if (result != VK_SUCCESS) [[unlikely]] {
        LOG_CRITICAL(Render_Vulkan, "Failed allocating texture with error {}", result);
        UNREACHABLE();
    }

    vk::Buffer staging_buffer{unsafe_buffer};

    Frame frame{};
    main_present_window.RecreateFrame(&frame, width, height);

    DrawScreens(&frame, layout, false);

    scheduler.Record(
        [width, height, source_image = frame.image, staging_buffer](vk::CommandBuffer cmdbuf) {
            const vk::ImageMemoryBarrier read_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = source_image,
                .subresourceRange{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };
            const vk::ImageMemoryBarrier write_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = vk::AccessFlagBits::eMemoryWrite,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = source_image,
                .subresourceRange{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };
            static constexpr vk::MemoryBarrier memory_write_barrier = {
                .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
                .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
            };

            const vk::BufferImageCopy image_copy = {
                .bufferOffset = 0,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource =
                    {
                        .aspectMask = vk::ImageAspectFlagBits::eColor,
                        .mipLevel = 0,
                        .baseArrayLayer = 0,
                        .layerCount = 1,
                    },
                .imageOffset = {0, 0, 0},
                .imageExtent = {width, height, 1},
            };

            cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                                   vk::PipelineStageFlagBits::eTransfer,
                                   vk::DependencyFlagBits::eByRegion, {}, {}, read_barrier);
            cmdbuf.copyImageToBuffer(source_image, vk::ImageLayout::eTransferSrcOptimal,
                                     staging_buffer, image_copy);
            cmdbuf.pipelineBarrier(
                vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands,
                vk::DependencyFlagBits::eByRegion, memory_write_barrier, {}, write_barrier);
        });

    // Ensure the copy is fully completed before saving the screenshot
    scheduler.Finish();

    // Copy backing image data to the QImage screenshot buffer
    std::memcpy(settings.screenshot_bits, alloc_info.pMappedData, staging_buffer_info.size);

    // QImage::Format_RGB32 expects BGRA byte order. If the swapchain format is RGBA,
    // swap R and B channels so the screenshot colors are correct.
    if (main_present_window.GetSurfaceFormat() == vk::Format::eR8G8B8A8Unorm) {
        u8* pixels = static_cast<u8*>(settings.screenshot_bits);
        for (u32 i = 0; i < width * height; i++) {
            std::swap(pixels[i * 4 + 0], pixels[i * 4 + 2]);
        }
    }

    // Destroy allocated resources
    vmaDestroyBuffer(instance.GetAllocator(), staging_buffer, allocation);
    vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
    device.destroyFramebuffer(frame.framebuffer);
    device.destroyImageView(frame.image_view);
}

bool RendererVulkan::TryRenderScreenshotWithHostMemory() {
    // If the host-memory import alignment matches the allocation granularity of the platform, then
    // the entire span of memory can be trivially imported
    const bool trivial_import =
        instance.IsExternalMemoryHostSupported() &&
        instance.GetMinImportedHostPointerAlignment() == Common::GetPageSize();
    if (!trivial_import) {
        return false;
    }

    const vk::Device device = instance.GetDevice();

    const Layout::FramebufferLayout layout{settings.screenshot_framebuffer_layout};
    const u32 width = layout.width;
    const u32 height = layout.height;

    // For a span of memory [x, x + s], import [AlignDown(x, alignment), AlignUp(x + s, alignment)]
    // and maintain an offset to the start of the data
    const u64 import_alignment = instance.GetMinImportedHostPointerAlignment();
    const uintptr_t address = reinterpret_cast<uintptr_t>(settings.screenshot_bits);
    void* aligned_pointer = reinterpret_cast<void*>(Common::AlignDown(address, import_alignment));
    const u64 offset = address % import_alignment;
    const u64 aligned_size = Common::AlignUp(offset + width * height * 4ull, import_alignment);

    // Buffer<->Image mapping for the imported imported buffer
    const vk::BufferImageCopy buffer_image_copy = {
        .bufferOffset = offset,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource =
            {
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        .imageOffset = {0, 0, 0},
        .imageExtent = {width, height, 1},
    };

    const vk::MemoryHostPointerPropertiesEXT import_properties =
        device.getMemoryHostPointerPropertiesEXT(
            vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT, aligned_pointer);

    if (!import_properties.memoryTypeBits) {
        // Could not import memory
        return false;
    }

    const std::optional<u32> memory_type_index = FindMemoryType(
        instance.GetPhysicalDevice().getMemoryProperties(),
        vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent,
        import_properties.memoryTypeBits);

    if (!memory_type_index.has_value()) {
        // Could not find memory type index
        return false;
    }

    const vk::StructureChain<vk::MemoryAllocateInfo, vk::ImportMemoryHostPointerInfoEXT>
        allocation_chain = {
            vk::MemoryAllocateInfo{
                .allocationSize = aligned_size,
                .memoryTypeIndex = memory_type_index.value(),
            },
            vk::ImportMemoryHostPointerInfoEXT{
                .handleType = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
                .pHostPointer = aligned_pointer,
            },
        };

    // Import host memory
    const vk::UniqueDeviceMemory imported_memory =
        device.allocateMemoryUnique(allocation_chain.get());

    const vk::StructureChain<vk::BufferCreateInfo, vk::ExternalMemoryBufferCreateInfo> buffer_info =
        {
            vk::BufferCreateInfo{
                .size = aligned_size,
                .usage = vk::BufferUsageFlagBits::eTransferDst,
                .sharingMode = vk::SharingMode::eExclusive,
            },
            vk::ExternalMemoryBufferCreateInfo{
                .handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT,
            },
        };

    // Bind imported memory to buffer
    const vk::UniqueBuffer imported_buffer = device.createBufferUnique(buffer_info.get());
    device.bindBufferMemory(imported_buffer.get(), imported_memory.get(), 0);

    Frame frame{};
    main_present_window.RecreateFrame(&frame, width, height);

    DrawScreens(&frame, layout, false);

    scheduler.Record([buffer_image_copy, source_image = frame.image,
                      imported_buffer = imported_buffer.get()](vk::CommandBuffer cmdbuf) {
        const vk::ImageMemoryBarrier read_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = source_image,
            .subresourceRange{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        const vk::ImageMemoryBarrier write_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eTransferRead,
            .dstAccessMask = vk::AccessFlagBits::eMemoryWrite,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = source_image,
            .subresourceRange{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        static constexpr vk::MemoryBarrier memory_write_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
            .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
        };

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands,
                               vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, read_barrier);
        cmdbuf.copyImageToBuffer(source_image, vk::ImageLayout::eTransferSrcOptimal,
                                 imported_buffer, buffer_image_copy);
        cmdbuf.pipelineBarrier(
            vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands,
            vk::DependencyFlagBits::eByRegion, memory_write_barrier, {}, write_barrier);
    });

    // Ensure the copy is fully completed before saving the screenshot
    scheduler.Finish();

    // QImage::Format_RGB32 expects BGRA byte order. If the swapchain format is RGBA,
    // swap R and B channels so the screenshot colors are correct.
    if (main_present_window.GetSurfaceFormat() == vk::Format::eR8G8B8A8Unorm) {
        u8* pixels = static_cast<u8*>(settings.screenshot_bits);
        for (u32 i = 0; i < width * height; i++) {
            std::swap(pixels[i * 4 + 0], pixels[i * 4 + 2]);
        }
    }

    // Image data has been copied directly to host memory
    device.destroyFramebuffer(frame.framebuffer);
    device.destroyImageView(frame.image_view);

    return true;
}

void RendererVulkan::NotifySurfaceChanged(bool is_second_window) {
    if (is_second_window) {
        if (secondary_present_window_ptr) {
            secondary_present_window_ptr->NotifySurfaceChanged();
        }
    } else {
        main_present_window.NotifySurfaceChanged();
    }
}

} // namespace Vulkan
