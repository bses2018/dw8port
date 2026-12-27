// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: camera motion vectors for temporal upscaling (docs/upscaler.md). The scene constants
// give the camera of each frame; the previous one is kept here. UC_DEBUG_MOTION=1 blends the
// motion vectors as colors into the frame before it is copied to the display.

#pragma once

#include <array>
#include <vector>

#include "common/types.h"
#include "ucport_settings.h"
#include "video_core/renderer_vulkan/ui_labels.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/texture_cache/image.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;
class ObjectMotion;

class CameraMotion {
public:
    CameraMotion(const Instance& instance, Scheduler& scheduler,
                 VideoCore::TextureCache& texture_cache, Runtime& runtime);
    ~CameraMotion();
    void InvalidateHistory() { current.valid = previous.valid = false; }
    void SetObjectMotion(ObjectMotion* motion) noexcept {
        object_motion = motion;
    }
    /// This frame's object motion image (after RecordMotion), for the debug view; or null.
    vk::ImageView ObjectMotionView() const noexcept;
    vk::Image ObjectMotionImage(u32 width, u32 height) const noexcept;

    void SetJitter(std::array<float, 2> value) noexcept {
        previous_jitter = jitter;
        jitter = value;
    }

    /// Camera tracking costs CPU on every draw (constant scans, a GPU copy, the motion pass):
    /// only while an upscaler is selected (or the debug overlay is on).
    [[nodiscard]] bool Enabled() const noexcept {
        const auto& settings = UcSettings::Get();
        return debug_overlay ||
               (for_upscaler && (settings.upscaler != UcSettings::UpscalerOff ||
                                 settings.frame_gen != UcSettings::FrameGenOff));
    }

    /// Both cameras and the scene depth of the current frame are known; in VelocityMode the
    /// velocity pass's camera and the scene depth.
    [[nodiscard]] bool Ready() const noexcept {
        return velocity_mode ? velocity_camera.valid && depth_id
                             : current.valid && previous.valid && depth_id;
    }
    /// ucport (from Supermedo's uncharted_pc): UC_VELOCITY_PS=<pixel shader hash,...>: the
    /// game's camera velocity pass (for its motion blur). Its constants give this frame's view
    /// from depth and the previous frame's projection (OnVelocityConstants): the motion vectors
    /// come from the game's own previous camera instead of two captured ones. Its first target
    /// holds distortion (heat haze, shockwaves), the second the camera motion scaled by the
    /// motion blur setting, zero with the default ("Object"): neither is read.
    [[nodiscard]] bool VelocityMode() const noexcept {
        return velocity_mode;
    }
    [[nodiscard]] bool IsVelocityShader(u64 ps_hash) const noexcept;
    /// The velocity pass's constant buffer (`dwords` of it).
    void OnVelocityConstants(const float* data, u32 dwords);
    [[nodiscard]] VideoCore::ImageId Depth() const noexcept {
        return depth_id;
    }
    /// The render size in the scene constants (the game's viewport; its targets may be
    /// allocated larger, e.g. 1916x1080 for a 1916x1078 scene), or zero before the first camera.
    [[nodiscard]] std::array<u32, 2> RenderSize() const noexcept {
        return render_size;
    }
    /// Vertical field of view and near/far planes of the current camera.
    [[nodiscard]] float VerticalFov() const noexcept;
    [[nodiscard]] float Near() const noexcept;
    /// dw8port (frame generation): the far plane (depth 1), or 0 when it is not known.
    [[nodiscard]] float Far() const noexcept;
    // Current projection, previous projection, and row Z of previous-view * inverse-view.
    [[nodiscard]] std::array<std::array<float, 4>, 3> TaaDepthParameters() const noexcept;
    /// dw8port: this frame's and the last one's camera, for the names over the enemies
    /// (ui_labels.h).
    [[nodiscard]] UiLabels::Cameras LabelCameras() const noexcept;

    /// Records the motion vector pass: `depth_view` (depth aspect, General layout) into
    /// `motion_view` (RG16F storage, General), pixels, previous minus current. dw8port:
    /// `hair_view` (R8 storage, General) receives the strand hair mask (0 without one).
    void RecordMotion(vk::CommandBuffer cmdbuf, vk::ImageView depth_view, vk::ImageView motion_view,
                      vk::ImageView hair_view, u32 width, u32 height, bool objects = false);
    /// dw8port: the strand hair mask is produced this session (ObjectMotion::MaskEnabled).
    [[nodiscard]] bool HairMaskEnabled() const noexcept;

    /// A bound constant buffer of 864 bytes: checks the scene constant signature.
    void OnConstants(const float* data);

    /// Uncharted: a GPU copy source (DmaData, CPU-written per-draw constants) of `count` floats:
    /// finds the view and perspective projection of the main camera.
    void OnUnchartedConstants(const float* data, u32 count, u32 width, u32 height);
    /// dw8port: a G-buffer vertex shader's constant buffer (`dwords` of it): floats 4..19 hold
    /// the world to clip matrix (column major). `viewport`: the draw's x scale, y scale, z scale
    /// and z offset (window = offset + scale * ndc). The first valid one of a frame is the camera.
    void OnDw8Constants(const float* data, u32 dwords, const std::array<float, 4>& viewport);
    /// dw8port: no camera yet in this frame.
    [[nodiscard]] bool WantsDw8Camera() const noexcept {
        return Enabled() && !frame_has_camera;
    }
    /// Uncharted: no CPU-visible camera yet in this frame (the first scene draw records a copy).
    [[nodiscard]] bool WantsGpuCamera() const noexcept;
    /// Uncharted: records a copy of the scene camera block (view 3x4, 0 0 0 1, projection; 128
    /// bytes at `offset` of `source`, written by the game's compute work) into the next slot.
    void CaptureGpuCamera(vk::CommandBuffer cmdbuf, vk::Buffer source, u64 offset);
    /// The G-buffer pass (5+ color targets): its depth is the scene depth.
    void OnGBufferPass(VideoCore::ImageId depth);

    /// The pass copying the finished frame (`frame`, the last target drawn) to the display: the
    /// frame's depth and camera are complete. Records the debug overlay, starts a new frame.
    void OnDisplayPass(VideoCore::ImageId frame);

private:
    struct Camera {
        std::array<float, 12> view{};     ///< world to view, 3x4 rows
        std::array<float, 12> inv_view{}; ///< view to world, 3x4 rows
        std::array<float, 4> proj{};      ///< x scale, y scale, z scale, z offset
        bool valid = false;
    };

    void Overlay(VideoCore::ImageId frame);
    [[nodiscard]] u32 GpuCameraBits() const noexcept;
    [[nodiscard]] vk::DescriptorBufferInfo CameraBufferInfo() const noexcept;
    /// Uncharted: two camera slots of 128 bytes, filled on the GPU (CaptureGpuCamera).
    std::unique_ptr<VideoCore::Buffer> gpu_camera_buffer;
    u32 gpu_slot = 0;
    bool gpu_camera = false;

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    bool debug_overlay = false;
    bool for_upscaler = false;
    vk::UniqueDescriptorSetLayout motion_desc_layout;
    vk::UniquePipelineLayout motion_pipeline_layout;
    vk::UniquePipeline motion_pipeline;

    ObjectMotion* object_motion = nullptr;
    Camera current, previous;
    bool frame_has_camera = false;
    std::array<float, 2> jitter{}, previous_jitter{};
    std::array<u32, 2> render_size{};
    VideoCore::ImageId depth_id{};
    bool velocity_mode = false;
    std::vector<u64> velocity_shaders;
    /// The velocity pass's camera this frame: view position from depth and uv, and the 3x4
    /// view to previous clip (x, y, w rows).
    struct VelocityCamera {
        std::array<float, 12> to_previous_clip{};
        std::array<float, 4> uv_to_view{}; ///< view x = z (a u + c), view y = z (b v + d)
        std::array<float, 2> depth_to_z{}; ///< z = y / (depth - x)
        bool valid = false;
    } velocity_camera;

    vk::UniqueDescriptorSetLayout desc_layout;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniquePipeline overlay_pipeline;
    /// Debug: the last two finished frames (RGBA8 packed), for the reprojection check.
    std::unique_ptr<VideoCore::Buffer> frames[2];
    u32 frame_index = 0;
};

} // namespace Vulkan
