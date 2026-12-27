// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: HDR output (ucport_hdr.h has the overview and the settings).
//
//   HdrLayer    GPU thread, rasterizer. After the game's composite / tone map draw it runs
//               hdr_scene.comp (the highlight layer, float) and snapshots the display buffer
//               (the picture before the HUD).
//   HdrCompose  GPU thread, Presenter::PrepareFrame. Display buffer + layer -> the frame, linear
//               float with 1.0 = paper white (hdr_compose.frag).
//   HdrOutput   present thread, Presenter::PresentImage. Frame + the port's overlay -> the HDR10
//               swapchain image (hdr_output.frag).
//
// None of these objects exist unless UcHdr::Active().
#pragma once

#include <array>
#include <deque>
#include <optional>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"
#include "video_core/texture_cache/types.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;
struct Frame;

/// The format of presentation frames in HDR mode.
inline constexpr vk::Format HdrFrameFormat = vk::Format::eR16G16B16A16Sfloat;

class HdrLayer {
public:
    HdrLayer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
             VideoCore::TextureCache& texture_cache);
    ~HdrLayer();

    /// The game's composite pass (pixel shader 479d972ec0dcacc6; UC_HDR_PS overrides).
    [[nodiscard]] bool IsComposite(u64 ps_hash) const noexcept {
        return ps_hash == composite_hash;
    }

    /// Number of textures and samplers of the composite's pixel shader.
    static constexpr u32 NumTextures = 6;

    struct CompositeDraw {
        VideoCore::ImageId target; ///< the display buffer it drew into
        VAddr target_address;
        /// The pixel shader's image views and layouts as bound for the draw, and its samplers.
        std::array<vk::DescriptorImageInfo, NumTextures> textures;
        std::array<vk::Sampler, NumTextures> samplers;
        VideoCore::ImageId exposure; ///< the 1x1 auto-exposure image (texture 1), if found
        const float* ps_constants;   ///< 36 floats
        const float* vs_constants;   ///< 72 floats
        float xscale, yscale, xoffset, yoffset; ///< the draw's viewport
    };
    /// Right after the composite draw was recorded.
    void OnComposite(const CompositeDraw& draw);

    /// Every draw into a display buffer: the first one after that buffer was presented starts
    /// a new picture, for which the layer is not valid until its composite pass ran.
    void OnDisplayDraw(VAddr address) noexcept {
        if (presented && address == layer_address) {
            presented = false;
            valid = false;
        }
    }

    struct Layer {
        vk::ImageView delta;    ///< RGBA16F, General layout
        vk::ImageView snapshot; ///< the display buffer before the HUD, in `view_format`
    };
    /// For the frame being composed from the display buffer at `address` (`width` x `height`,
    /// shown through `view_format`): the layer if this picture has one.
    std::optional<Layer> Take(VAddr address, u32 width, u32 height, vk::Format view_format);

private:
    bool EnsurePipeline(bool exposure_1d);
    bool EnsureImages(u32 width, u32 height);

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::TextureCache& texture_cache;

    u64 composite_hash = 0x479d972ec0dcacc6ULL;
    bool failed = false;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout pipeline_layout;
    std::array<vk::UniquePipeline, 2> pipelines; ///< [exposure is a 1D image]

    VideoCore::UniqueImage delta_image;
    vk::UniqueImageView delta_view;
    VideoCore::UniqueImage snapshot_image;
    vk::UniqueImageView snapshot_view;
    vk::Format snapshot_view_format = vk::Format::eUndefined;
    u32 width = 0, height = 0;
    bool images_fresh = false; ///< still in the Undefined layout

    /// Our own view of the exposure image (the game binds it as a 1D texture).
    vk::Image exposure_image{};
    u64 exposure_uid = 0;
    vk::ImageView exposure_view{};
    bool exposure_1d = false;

    VAddr layer_address = 0;
    bool valid = false;     ///< the layer belongs to the picture now in `layer_address`
    bool presented = false; ///< that picture was shown
    u64 composites = 0;
};

class HdrCompose {
public:
    void Create(const Instance& instance);
    /// Draws the frame (cleared, left in the General layout like the SDR path does).
    void Render(vk::CommandBuffer cmdbuf, vk::ImageView display, Frame& frame,
                const std::optional<HdrLayer::Layer>& layer);

private:
    vk::UniquePipeline pipeline;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniqueSampler sampler;
};

class HdrOutput {
public:
    /// `overlay_format`: the SDR surface format the port's overlay (ImGui) renders in.
    void Create(const Instance& instance, vk::Format overlay_format, vk::Format swapchain_format);
    ~HdrOutput();

    /// The overlay's image for this output size (recreated when the size changes), cleared to
    /// transparent and ready as a colour attachment. Call only when the overlay is drawn.
    vk::ImageView BeginOverlay(vk::CommandBuffer cmdbuf, vk::Extent2D extent);

    /// Encodes `frame_view` (General layout), letterboxed into `rect`, into the swapchain image
    /// view (ColorAttachmentOptimal layout, undefined contents). `overlay`: BeginOverlay was
    /// called for this image and the overlay was drawn into it.
    void Render(vk::CommandBuffer cmdbuf, vk::ImageView frame_view, vk::Rect2D rect,
                vk::ImageView swapchain_view, vk::Extent2D extent, bool overlay);

private:
    const Instance* instance = nullptr;
    vk::Format overlay_format{};
    vk::UniquePipeline pipeline;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniqueSampler sampler;
    VideoCore::UniqueImage overlay_image;
    vk::UniqueImageView overlay_view;
    vk::Extent2D overlay_extent{};
    struct Retired {
        VideoCore::UniqueImage image;
        vk::UniqueImageView view;
        u32 age;
    };
    std::deque<Retired> retired; ///< overlay images of earlier output sizes
};

} // namespace Vulkan
