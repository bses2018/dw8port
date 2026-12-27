// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: frame generation (UcSettings::frame_gen, UC_FRAME_GEN). From two finished frames of
// the game (UI included) it makes the frames in between; the Presenter shows them before the
// game's frame, evenly paced. The depth and motion vectors are taken where the temporal
// upscaler runs, before the game's post-processing (BeginCapture), from the scene depth and
// the camera of the game's velocity pass (Uncharted, CameraMotion::VelocityMode).
//  - FSR 3.1 frame interpolation (FireBurn/FSR-Vulkan, native Vulkan): any GPU, 2x.
//  - DLSS Frame Generation (ucport_dlss.dll with nvngx_dlssg.dll): GeForce RTX 40 2x,
//    RTX 50 up to 4x.
// dw8port: Dynasty Warriors 8 (ucport_frame_gen.h has the setting and the display rate rule).
// The inputs are taken at the anti-aliasing trigger (the first post pass, bloom downsample ps
// 1cab45a130f56891): the G-buffer depth and the camera motion vectors, with the camera's own
// near / far planes and field of view. The picture before the HUD is the display buffer right
// after the composite pass 479d972ec0dcacc6 (HDR output: the HDR layer's snapshot). HDR frames
// (RGBA16F, 1.0 = paper white) are interpolated by FSR 3.1 as scRGB. A provider that fails stays
// off until the setting changes; the setting itself is never rewritten.

#pragma once

#include <array>
#include <chrono>
#include <deque>
#include <memory>
#include <span>
#include <vector>

#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/ui_labels.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

struct FfxVkFsr3_3_1_6FrameGenerationContext;

namespace Vulkan {

class Instance;
class Scheduler;

class FrameGenerator {
public:
    /// Frames generated per game frame at most (DLSS 4x).
    static constexpr u32 MaxGenerated = 3;
    /// The format of the frames read and written (the Presenter's frame images). dw8port: HDR
    /// output composes in R16G16B16A16Sfloat instead (Generate's `format`).
    static constexpr vk::Format ColorFormat = vk::Format::eR8G8B8A8Unorm;
    struct Output {
        vk::Image image;
        vk::ImageView view;
    };

    FrameGenerator(const Instance& instance, Scheduler& scheduler);
    ~FrameGenerator();

    /// Switched on in the settings (UcSettings::frame_gen), with a provider that can run.
    [[nodiscard]] bool Wanted() const;

    /// At the upscaler's trigger, render size `w` x `h`: records the copy of the scene depth
    /// (depth aspect view, sampled in General layout) and returns the motion vector image to
    /// write next (RG16F storage, General: pixels, previous minus current), or null when off.
    vk::ImageView BeginCapture(vk::CommandBuffer cmdbuf, vk::ImageView depth, u32 w, u32 h);
    /// After the motion vectors are written. `motion_valid` false: they are zero this frame
    /// (no camera: nothing is generated for it). dw8port: the camera's near and far planes
    /// (depth 0 at near) and vertical field of view in radians; zero keeps the placeholders.
    void EndCapture(vk::CommandBuffer cmdbuf, std::array<float, 2> jitter, bool motion_valid,
                    float camera_near = 0.0f, float camera_far = 0.0f, float camera_fov = 0.0f);

    /// The game's picture before its UI (`source`, TransferSrcOptimal layout): copied.
    void CaptureHudless(vk::CommandBuffer cmdbuf, vk::Image source, vk::Format format, u32 w,
                        u32 h);
    /// This frame's copy without UI, sampled (ShaderReadOnlyOptimal) through a view in `format`
    /// with alpha one, like the presenter reads the display buffer; null when there is none.
    vk::ImageView Hudless(vk::Format format, vk::Extent2D& size);

    /// dw8port: the names and health bars over the enemies (ui_labels.h): where the HUD's draws
    /// after CaptureHudless go, or null when nothing needs them.
    [[nodiscard]] UiLabels::Tracker* Labels();
    /// Pixels of the composed frame per pixel of the display buffer.
    [[nodiscard]] std::array<float, 2> LabelScale() const noexcept {
        return {float(label_width) / float(hudless_width),
                float(label_height) / float(hudless_height)};
    }
    /// What became of the HUD's draws, for the log (ReportLabels).
    enum LabelDraw : u32 { Used, NoShape, NoStride, NoConstants, NoIndices, NoVertices, Results };
    void NoteLabelDraw(LabelDraw result) noexcept {
        ++label_draws[result];
    }
    void SetLabelCameras(const UiLabels::Cameras& cameras) noexcept {
        label_cameras = cameras;
    }
    /// dw8port: a frame Generate was not called for: what was captured for it is not used.
    void Skip();

    /// The frame was composed into `color` (ColorFormat, General layout, `width` x `height`):
    /// records the generated frames into `outputs` (storage and transfer source, oldest first,
    /// left in General layout) and returns how many. Zero when off, and for frames without a
    /// Capture (menus, movies). `hudless`: the same frame composed from Hudless() (General),
    /// or null: FSR 3.1 then interpolates it and draws this frame's UI over the result; DLSS
    /// gets it as its HUD-less input. dw8port: `format` of all these images (ColorFormat, or
    /// R16G16B16A16Sfloat for HDR output: linear, FSR 3.1 only); `max_luminance`: for the
    /// float format, the brightest value as scRGB nits (80 per 1.0).
    u32 Generate(vk::CommandBuffer cmdbuf, vk::Image color, vk::ImageView color_view,
                 vk::ImageUsageFlags color_usage, vk::Image hudless, vk::ImageView hudless_view,
                 u32 width, u32 height, std::span<const Output> outputs,
                 vk::Format format = ColorFormat, float max_luminance = 1.0f);

    /// Diagnosis: with the presenter's frame dump pending (UC_FRAME_DUMP_TRIGGER), writes
    /// `image` (General layout, 4 bytes per pixel) to UC_DUMP_DIR as fg_<name>_*.raw.
    void DumpIfRequested(vk::CommandBuffer cmdbuf, vk::Image image, u32 w, u32 h,
                         const char* name);

private:
    void EnsureInputs(u32 w, u32 h);
    void CreatePipeline();
    u32 GenerateFsr3(vk::CommandBuffer cmdbuf, vk::Image color, vk::ImageUsageFlags color_usage,
                     u32 width, u32 height, const Output& output, float frame_ms,
                     vk::Format format, float max_luminance);
    /// The provider that runs: the setting, without one that failed or cannot run here.
    [[nodiscard]] int Provider() const;
    u32 GenerateDlss(vk::CommandBuffer cmdbuf, vk::Image color, vk::ImageView color_view,
                     vk::Image hudless, vk::ImageView hudless_view, u32 width, u32 height,
                     std::span<const Output> outputs, u32 count, float frame_ms, bool own_ui);
    /// Where `color` and `hudless` differ (the UI), `color` replaces the generated pixels.
    /// dw8port: the labels over the enemies at their place in a frame `back` (0..1) of the way
    /// from this frame to the last one.
    void ComposeUi(vk::CommandBuffer cmdbuf, vk::ImageView color, vk::ImageView hudless,
                   const Output& output, u32 width, u32 height, float threshold, float back);
    void ReportLabels();
    void DestroyFsr3();
    /// A provider failed for good: DLSS hands over to FSR 3.1, FSR 3.1 switches it off.
    void Fail(int provider, const char* reason);

    const Instance& instance;
    Scheduler& scheduler;

    // Inputs at render size, rewritten every captured frame.
    VideoCore::UniqueImage depth_image;  ///< R32F hardware depth
    VideoCore::UniqueImage motion_image; ///< RG16F pixels, previous - current
    vk::UniqueImageView depth_view, motion_view;
    u32 input_width = 0, input_height = 0;
    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline pipeline;
    vk::UniqueDescriptorSetLayout ui_desc_layout;
    vk::UniquePipelineLayout ui_pipeline_layout;
    vk::UniquePipeline ui_pipeline;

    // The picture before the UI, as the game drew it (display buffer format).
    VideoCore::UniqueImage hudless_image;
    vk::Format hudless_format{};
    u32 hudless_width = 0, hudless_height = 0;
    struct HudlessView {
        vk::Format format;
        vk::UniqueImageView view;
    };
    std::vector<HudlessView> hudless_views;
    bool hudless_captured = false; ///< this frame's

    // dw8port: the labels over the enemies: this frame's and the last one's, in pixels of the
    // composed frame, and what the UI pass reads (its Labels buffer: 256 shifts, the tiles).
    static constexpr u32 LabelShifts = 256;
    static constexpr u32 LabelTiles = 61440; ///< with the shifts within one updateBuffer (64 KB)
    struct LabelData {
        std::array<std::array<float, 2>, LabelShifts> shifts;
        std::array<u8, LabelTiles> tiles;
    };
    UiLabels::Tracker labels;
    UiLabels::Cameras label_cameras{};
    std::unique_ptr<LabelData> label_data;
    std::unique_ptr<VideoCore::Buffer> label_buffer;
    u32 label_width = 0, label_height = 0;
    std::chrono::steady_clock::time_point label_report{};
    std::array<u32, Results> label_draws{};

    bool captured = false; ///< BeginCapture ran since the last Generate
    std::array<float, 2> capture_jitter{};
    // dw8port: this capture's camera, and whether its motion vectors are real.
    bool capture_motion_valid = false;
    float camera_near = 0.1f, camera_far = 10000.0f, camera_fov = 1.0f;
    // dw8port: a provider that failed, until the setting changes (Provider()).
    mutable int seen_setting = 0;
    mutable bool fsr3_failed = false, dlss_failed = false;
    bool reset = true;
    int last_provider = 0;
    bool last_hudless = false;
    bool last_own_ui = false;
    bool depth_inverted = false;
    std::chrono::steady_clock::time_point last_generate{};

    // FSR 3.1: the context and the frames it still holds views for until the GPU is done.
    FfxVkFsr3_3_1_6FrameGenerationContext* fsr3 = nullptr;
    u32 fsr3_width = 0, fsr3_height = 0, fsr3_render_width = 0, fsr3_render_height = 0;
    vk::Format fsr3_format = ColorFormat;
    u64 fsr3_frame_id = 0;
    struct Pending {
        u64 frame_id;
        u64 tick;
    };
    std::deque<Pending> fsr3_pending;
};

} // namespace Vulkan
