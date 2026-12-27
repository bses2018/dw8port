// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: temporal upscaling of the game's HDR scene color (docs/upscaler.md). UC_UPSCALER=fsr3
// runs FSR 3.1 (FireBurn/FSR-Vulkan, native Vulkan) on the scene color right before the
// post-processing combine pass, with the scene depth and camera motion vectors, and writes the
// result back so the game's own post, tonemap and UI continue unchanged (Native AA preset).
//
// Guest targets stay at 1920x1080. Host scene targets use output/preset dimensions,
// resized at frame boundaries. At 1080p HDR reconstruction precedes post; other outputs
// reconstruct tonemapped scene proxies before output-size UI/display composition.
// UC_RENDER_RES retains the older startup-patched guest-resolution path.

#pragma once

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/vk_dlss.h"
#include "video_core/renderer_vulkan/vk_fsr4.h"
#include "video_core/texture_cache/image.h"

struct FfxVkPortableUpscaleContext;

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;
class CameraMotion;
class SceneTargets;
class FrameGenerator;

class TemporalUpscaler {
public:
    TemporalUpscaler(const Instance& instance, Scheduler& scheduler,
                     VideoCore::TextureCache& texture_cache, Runtime& runtime,
                     CameraMotion& camera_motion, SceneTargets& scene_targets);
    ~TemporalUpscaler();

    [[nodiscard]] bool Enabled() const noexcept {
        return enabled;
    }

    /// A draw into a full-size RGBA16F target with the scene depth: the scene color.
    void OnSceneColor(VideoCore::ImageId color);

    /// A blended (transparent) draw into the scene color that is not a full-screen pass: the
    /// first one of a frame snapshots the opaque scene for the reactive mask.
    void OnBlendedSceneDraw();

    /// A full-screen pass into the scene color: after a snapshot, the reactive mask is taken
    /// before it (the fog composite rewrites every pixel).
    void OnSceneComposite(u32 indices);
    /// dw8port: TAA with its effects mask (every blended draw counts, quads too).
    [[nodiscard]] bool TaaEffects() const;

    /// Before a compute dispatch: the post-processing combine shader triggers the upscale.
    void OnDispatch(u64 cs_hash);

    /// ucport: frame generation takes its depth and motion vectors at the same point.
    void SetFrameGenerator(FrameGenerator* generator) noexcept {
        frame_generator = generator;
    }
    [[nodiscard]] FrameGenerator* GetFrameGenerator() const noexcept {
        return frame_generator;
    }
    /// ucport: UC_HUDLESS_PS=<pixel shader hash>: the draw that writes the game's finished
    /// picture into the display buffer before the UI (Uncharted). After it, frame generation
    /// copies that target: the frame without UI.
    void OnDrawRecorded(u64 ps_hash, u64 vs_hash, VideoCore::ImageId color);
    /// dw8port: whether this draw is the game's composite pass (the finished scene into the display
    /// buffer, before the HUD), in any of its variants.
    bool IsComposite(u64 ps_hash, u64 vs_hash, VideoCore::ImageId color);

    /// Start of a frame in the command stream (display pass).
    bool OnFrameStart();
    /// False for a later display pass of the same frame (Uncharted draws to the display buffer
    /// twice a frame): the per-frame work (camera, jitter, upscaler history) runs once.
    [[nodiscard]] bool NewFrame() const noexcept {
        return !started_this_frame || done_this_frame;
    }

    /// ucport (Uncharted): UC_DISPLAY_UPSCALE=<WxH>. A split resolution patch draws the scene
    /// below the display size and the game's final pass scales the tonemapped frame up to the
    /// display buffer; the upscaler reconstructs that frame at the display size instead, and
    /// the final pass reads the result in its place.
    [[nodiscard]] bool DisplayMode() const noexcept {
        return display_mode;
    }
    /// A post pass's target: the tonemap pass's (scene-size RGBA8) is the frame upscaled.
    void OnPostTarget(u64 ps_hash, VideoCore::ImageId color);
    /// The first display pass of a frame, before CameraMotion::OnDisplayPass (the scene depth
    /// is still known): records the upscale.
    void OnDisplayPass();
    /// UC_PRESET_FILE (tests): once per frame; OnFrameStart does it while the camera is tracked.
    void PollPresetFile();
    bool RasterScaling() const;
    /// ucport: LOD bias for scene materials, log2(render / output) while a reduced scene is
    /// upscaled (0 at native size, for TAA and without an upscaler).
    [[nodiscard]] float SceneMipBias() const;
    /// ucport: the state RedirectColor/RedirectDepth/RasterScaling depend on, for memoizing a
    /// draw's render state (Rasterizer::BeginRendering).
    [[nodiscard]] u64 RedirectState() const noexcept {
        return u64(ui_phase) | u64(display_redirect) << 1 | u64(done_this_frame) << 2 |
               u64(display_upscaled) << 3 | u64(ui_color.index) << 8 |
               u64(ui_depth.index) << 36;
    }


    /// This frame's sub-pixel jitter in pixels (screen x right, y down); zero when off and after
    /// the upscale (post and UI are not jittered).
    [[nodiscard]] std::array<float, 2> Jitter() const noexcept {
        return done_this_frame ? std::array<float, 2>{} : jitter;
    }

    // Scaled presets.

    /// After identifying this draw's targets, before drawing any UI pixels. Menus use
    /// spatial background copy and native UI, without needing scene depth or FSR history.
    void OnDraw(u64 vs_hash, VideoCore::ImageId color, VideoCore::ImageId depth,
                bool native_viewport);

    /// A pass's first color target: the last render-size RGBA8 target before the UI is the
    /// game's finished frame.
    void OnColorTarget(VideoCore::ImageId color);

    struct Target {
        vk::ImageView view;
        vk::ImageLayout layout;
        u32 width, height;
        bool native_ui = false;
    };
    /// Render target redirection (UI passes, display pass): false when not redirected.
    /// `view` is the game's view of the image: redirected views mirror its format (sRGB) and,
    /// for sampling, its channel swizzle.
    bool RedirectColor(VideoCore::ImageId color, const VideoCore::ImageViewInfo& view,
                       Target& target);
    bool RedirectDepth(VideoCore::ImageId depth, Target& target);
    /// A sampled image replaced by the upscaled frame (the display pass).
    bool RedirectSampled(VideoCore::ImageId image, const VideoCore::ImageViewInfo& info,
                         vk::ImageView& view, vk::ImageLayout& layout);
    /// Whether RedirectSampled would replace `image` (it may record a barrier then).
    [[nodiscard]] bool RedirectsSampled(VideoCore::ImageId image) const {
        return (display_redirect && image == ui_color) ||
               (display_upscaled && image == display_source);
    }

    /// Presenter: the output-size display buffer standing in for the guest one at `address`.
    struct Display {
        vk::Image image;
        vk::Format format;
        u32 width, height;
    };
    bool DisplayOverride(VAddr address, Display& display);

private:
    /// ucport: views of guest images the upscaler reads, kept across frames: FSR 4 registers
    /// images by view in a registry of eight (a new view per frame filled it at Native AA).
    vk::ImageView CachedView(const VideoCore::Image& image, vk::Format format,
                             vk::ImageAspectFlags aspect);
    struct ViewEntry {
        vk::Image image;
        u64 uid = 0;
        vk::Format format{};
        vk::ImageAspectFlags aspect{};
        vk::ImageView view;
        u64 last_use = 0;
    };
    std::array<ViewEntry, 6> view_cache{};
    u64 view_uses = 0;

    void Run();
    void RunDisplay();
    void EnsureDisplayImage(u32 width, u32 height);
    void RunScaled();
    void RunUiOnly(VideoCore::ImageId color, VideoCore::ImageId depth);
    void EnsureUiResources(u32 width, u32 height, vk::Format color, vk::Format depth);
    void PrepareUiDepth(VideoCore::ImageId depth);
    /// Render size below the scaled-preset output size (the resolution patch is on).
    [[nodiscard]] bool Scaled() const;
    /// A target of the patched render size: the game allocates it with aligned dimensions
    /// (a 1916x1078 scene in 1916x1080 targets).
    [[nodiscard]] bool RenderTarget(u32 w, u32 h) const {
        if (!scaled_session) return w == 1920 && h == 1080;
        return w >= render_width && h >= render_height && w < render_width + 8 &&
               h < render_height + 8;
    }
    /// The scene's size inside a `w` x `h` render target: the game's viewport.
    [[nodiscard]] std::array<u32, 2> SceneSize(u32 w, u32 h) const;
    // The scene color is drawn into a reduced SceneTargets proxy (live presets).
    [[nodiscard]] bool ReducedScene(const VideoCore::Image& color) const;
    /// Available and switched on (menu setting, toggle 1 << 24).
    [[nodiscard]] bool Active() const;
    /// dw8port: the method this frame uses. The menu changes the setting at any moment; reading it
    /// again within a frame prepared one method and ran another ("dispatch failed").
    [[nodiscard]] int FrameUpscaler() const noexcept;
    [[nodiscard]] bool ReactiveOn() const;
    /// dw8port: the strand hair mask is produced (hair_aa with the mask pipelines of this
    /// session): TAA reactivity, FSR 3.1 transparency mask, DLSS bias mask.
    [[nodiscard]] bool HairMaskActive() const;
    /// dw8port: the R8 hair mask at the render size (written by the camera motion pass).
    void EnsureHairImage(u32 w, u32 h);
    bool EnsureResources(u32 width, u32 height, u32 out_width, u32 out_height, bool hdr);
    void CreatePipelines();
    /// Records the reactive mask pass; false when there is no snapshot this frame.
    bool RecordReactive(vk::ImageView color_view);
    /// FSR 4 is selected, possible in this session (not UC_RENDER_RES) and has not failed.
    [[nodiscard]] bool UseFsr4() const;
    /// ucport: DLSS selected and the bridge is ready (NVIDIA RTX, ucport_dlss.dll).
    [[nodiscard]] bool UseDlss() const;
    /// Records DLSS into `cmdbuf` (output in General). `hdr`: linear scene color input.
    bool RecordDlss(vk::CommandBuffer cmdbuf, const Dlss::Resource& color,
                    const Dlss::Resource& depth, u32 w, u32 h, u32 ow, u32 oh, float frame_ms,
                    bool hdr);
    /// Records FSR 4 into output_image; on a permanent failure FSR 3 takes over.
    bool RecordFsr4(vk::CommandBuffer cmdbuf, Fsr4Upscaler::Image color, Fsr4Upscaler::Image depth,
                    u32 w, u32 h, u32 ow, u32 oh, float frame_ms);
    void RecordTaa(vk::CommandBuffer cmdbuf, vk::ImageView color, vk::ImageView depth);
    /// Sharpness above 1 for FSR 3/4 (their RCAS stops at 1): one more RCAS pass over the target
    /// (output_image, or the 8-bit UI image with ldr) in General layout after the upscaler.
    void ExtraSharpen(vk::CommandBuffer cmdbuf, vk::Image target, bool ldr, u32 w, u32 h);
    /// dw8port: FXAA 3.11 on the display buffer after the game's composite pass (before the HUD).
    bool EnsureFxaa(u32 w, u32 h);
    void RunFxaa(VideoCore::ImageId color);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    CameraMotion& camera_motion;
    SceneTargets& scene_targets;
    FrameGenerator* frame_generator = nullptr;
    bool frame_gen_captured = false; ///< this frame's inputs are taken
    u64 hudless_hash = 0;
    /// The scene depth and the motion vectors for frame generation.
    void CaptureFrameGen();
    int applied_preset = -1;
    int applied_upscaler = -1;
    bool dispatched_last_frame = false;
    bool last_active = false, last_jitter = false;
    /// dw8port: the scene is drawn below the output size only while the upscale runs: after
    /// ReduceAfter frames in a row, until two in a row did not (no camera: split screen; a failed
    /// upscaler). Otherwise the small scene would reach the screen by a plain copy.
    static constexpr u32 ReduceAfter = 30;
    void NoteUpscale(bool ran);
    bool may_reduce = false;
    u32 upscaled_frames = 0, missed_frames = 0, collect_frames = 0;


    bool enabled = false;
    bool failed = false;
    /// dw8port: the first pass after the HDR scene is complete: the bloom downsample (pixel
    /// shader 1cab45a130f56891, frame capture 2026-10-17); UC_UPSCALE_BEFORE_CS overrides.
    u64 trigger_hash = 0x1cab45a130f56891ULL;
    VideoCore::ImageId scene_color{};
    bool done_this_frame = false;
    bool started_this_frame = false;
    // Display mode (UC_DISPLAY_UPSCALE).
    bool display_mode = false;
    bool display_ran = false;      ///< this frame's first display pass was handled
    bool display_upscaled = false; ///< display_source reads the upscaled frame
    VideoCore::ImageId display_source{};
    VideoCore::UniqueImage display_image; ///< display-size RGBA8 copy of the upscaler output
    u32 display_image_width = 0, display_image_height = 0;
    u32 preset_file_frames = 0; ///< UC_PRESET_FILE polling
    int applied_output = -1;
    bool snapshot_taken = false;
    u32 blended_draws = 0; ///< dw8port: since the snapshot
    bool opaque_valid = false;
    bool mask_ready = false;
    std::array<float, 2> jitter{};
    u32 jitter_index = 0;
    bool reset = true;
    u64 frame_id = 0;
    std::chrono::steady_clock::time_point last_frame{};

    u32 width = 0, height = 0;             ///< render size
    u32 out_width = 0, out_height = 0;     ///< output size of the context
    bool context_hdr = true;
    u32 target_width = 1920, target_height = 1080; ///< output size of scaled presets
    u64 ui_trigger_vs = 0x34e8a281;
    VideoCore::ImageId ldr_target{};
    VideoCore::ImageId ui_color{}, ui_depth{};
    bool ui_phase = false;         ///< from the upscale to the next display pass
    bool display_redirect = false; ///< the display pass of an upscaled frame
    bool ui_read_barrier = false;
    VideoCore::UniqueImage ui_image;
    VideoCore::UniqueImage ui_depth_image;
    vk::UniqueImageView ui_view;
    vk::UniqueImageView ui_depth_view;
    bool depth_blit = false;
    bool scaled_session = false;
    u32 ui_width = 0, ui_height = 0;
    u32 render_width = 0, render_height = 0;
    vk::Format ui_format = vk::Format::eUndefined;
    vk::Format ui_depth_format = vk::Format::eUndefined;
    /// Views of the port's images in the formats/swizzles the game's views use.
    struct MirrorView {
        vk::Format format;
        vk::ComponentMapping mapping;
        vk::UniqueImageView view;
    };
    vk::ImageView Mirror(vk::Image image, std::vector<MirrorView>& views, vk::Format format,
                         vk::ComponentMapping mapping);
    std::vector<MirrorView> ui_views;
    std::vector<MirrorView> display_views; ///< views of display_image (display mode)
    struct DisplayImage {
        VideoCore::UniqueImage image;
        std::vector<MirrorView> views;
        vk::Format format{};
        u32 width = 0, height = 0;
        bool valid = false;
    };
    std::mutex display_mutex;
    std::unordered_map<VAddr, DisplayImage> displays;
    FfxVkPortableUpscaleContext* context = nullptr;
    bool resources_ready = false; ///< images below match width/height/out size
    bool resources_fsr4 = false;  ///< made for FSR 4 (no FSR 3 context)
    bool resources_taa = false;
    std::unique_ptr<Fsr4Upscaler> fsr4;
    bool fsr4_failed = false;
    bool dlss_failed = false;
    VideoCore::UniqueImage motion_image;
    VideoCore::UniqueImage output_image;
    vk::UniqueImageView motion_view;
    vk::UniqueImageView output_view;
    VideoCore::UniqueImage opaque_image;   ///< scene color before the blended draws
    VideoCore::UniqueImage reactive_image; ///< R8 reactive mask
    vk::UniqueImageView opaque_view;
    vk::UniqueImageView reactive_view;
    VideoCore::UniqueImage hair_image;     ///< dw8port: R8 strand hair mask (render size)
    vk::UniqueImageView hair_view;
    u32 hair_width = 0, hair_height = 0;
    vk::UniqueDescriptorSetLayout reactive_desc_layout;
    vk::UniquePipelineLayout reactive_pipeline_layout;
    vk::UniquePipeline reactive_pipeline;
    vk::UniqueDescriptorSetLayout merge_desc_layout;
    vk::UniquePipelineLayout merge_pipeline_layout;
    vk::UniquePipeline merge_pipeline;
    std::array<VideoCore::UniqueImage, 2> taa_history;
    std::array<vk::UniqueImageView, 2> taa_history_views;
    u32 taa_next = 0;
    vk::UniqueSampler taa_sampler;
    vk::UniqueDescriptorSetLayout taa_desc_layout;
    vk::UniquePipelineLayout taa_pipeline_layout;
    vk::UniquePipeline taa_pipeline;
    vk::UniqueDescriptorSetLayout taa_sharpen_desc_layout;
    vk::UniquePipelineLayout taa_sharpen_pipeline_layout;
    vk::UniquePipeline taa_sharpen_pipeline;
    vk::UniquePipeline taa_sharpen_ldr_pipeline;
    // ExtraSharpen: a copy of the upscaled frame (RCAS reads neighbours) and the target views.
    VideoCore::UniqueImage extra_sharpen_image;
    vk::UniqueImageView extra_sharpen_view;
    u32 extra_sharpen_width = 0, extra_sharpen_height = 0;
    vk::UniqueImageView ui_storage_view;
    // dw8port FXAA: a sampled copy of the frame, the compute pipeline, sampler.
    VideoCore::UniqueImage fxaa_image;
    vk::UniqueImageView fxaa_view;
    u32 fxaa_width = 0, fxaa_height = 0;
    vk::UniqueSampler fxaa_sampler;
    vk::UniqueDescriptorSetLayout fxaa_desc_layout;
    vk::UniquePipelineLayout fxaa_pipeline_layout;
    vk::UniquePipeline fxaa_pipeline;
    bool fxaa_failed = false;
};

} // namespace Vulkan
