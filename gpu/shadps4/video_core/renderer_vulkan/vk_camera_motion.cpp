// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_camera_motion.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ucport_toggles.h"

#include "video_core/host_shaders/camera_motion_comp.h"
#include "video_core/host_shaders/camera_motion_debug_comp.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_object_motion.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

struct PushConstants {
    std::array<float, 12> reproject;
    std::array<float, 4> proj;
    std::array<float, 4> prev_proj;
    std::array<float, 2> size;
    std::array<float, 2> jitter;
    std::array<float, 2> previous_jitter;
    u32 mode;
    u32 gpu_camera; ///< bit 0: camera from the GPU camera buffer, bit 1: current slot
    float hair_strength; ///< dw8port: the hair mask value written for strand hair pixels
};

/// a * b for 3x4 affine matrices (rows [R | t]).
std::array<float, 12> Multiply(const std::array<float, 12>& a, const std::array<float, 12>& b) {
    std::array<float, 12> out{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            float v = c == 3 ? a[r * 4 + 3] : 0.0f;
            for (int k = 0; k < 3; ++k) {
                v += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = v;
        }
    }
    return out;
}

} // namespace

CameraMotion::CameraMotion(const Instance& instance_, Scheduler& scheduler_,
                           VideoCore::TextureCache& texture_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_}, runtime{runtime_} {
    const char* env = std::getenv("UC_DEBUG_MOTION");
    debug_overlay = env && env[0] == '1';
    // Uncharted: the scene size of the resolution patch (UC_SCENE_RES for a scene below the
    // display, UC_GAME_RES for a native one; the game's own 1920x1080 without). Scene depth
    // passes are recognised by it.
    for (const char* name : {"UC_SCENE_RES", "UC_GAME_RES"}) {
        u32 w = 0, h = 0;
        const char* res = std::getenv(name);
        if (res && std::sscanf(res, "%ux%u", &w, &h) == 2 && w && h) {
            render_size = {w, h};
            break;
        }
    }
    if (!render_size[0]) {
        render_size = {1920, 1080};
    }
    const char* upscaler = std::getenv("UC_UPSCALER");
    // The upscaler can be switched on from the menu at any time: the camera is always tracked
    // unless UC_UPSCALER=none.
    for_upscaler = !(upscaler && std::strcmp(upscaler, "none") == 0);
    for (const char* list = std::getenv("UC_VELOCITY_PS"); list && *list;) {
        char* end = nullptr;
        const u64 hash = std::strtoull(list, &end, 16);
        if (end == list) {
            break;
        }
        velocity_shaders.push_back(u64(u32(hash)));
        list = *end == ',' ? end + 1 : end;
    }
    velocity_mode = for_upscaler && !velocity_shaders.empty();
    if (velocity_mode) {
        std::printf("Camera motion: from the game's velocity pass (%zu shaders)\n",
                    velocity_shaders.size());
    }
    const auto device = instance.GetDevice();
    gpu_camera_buffer = std::make_unique<VideoCore::Buffer>(instance, 0, 256,
                                                            VideoCore::MemoryType::DeviceLocal);
    if (for_upscaler) {
        const std::array<vk::DescriptorSetLayoutBinding, 5> motion_bindings = {{
            {.binding = 0,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 2,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 4,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 5, // dw8port: the strand hair mask (R8)
             .descriptorType = vk::DescriptorType::eStorageImage,
             .descriptorCount = 1,
             .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        motion_desc_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(motion_bindings.size()),
            .pBindings = motion_bindings.data(),
        }));
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                          .offset = 0,
                                          .size = sizeof(PushConstants)};
        motion_pipeline_layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*motion_desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto motion_module = CompileSPV(CAMERA_MOTION_COMP, device);
        motion_pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = motion_module,
                              .pName = "main"},
                    .layout = *motion_pipeline_layout,
                }));
        device.destroyShaderModule(motion_module);
    }
    if (!debug_overlay) {
        return;
    }
    const std::array<vk::DescriptorSetLayoutBinding, 5> bindings = {{
        {.binding = 0,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 2,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 3,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 4,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .descriptorCount = 1,
         .stageFlags = vk::ShaderStageFlagBits::eCompute},
    }};
    desc_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange push_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(PushConstants),
    };
    pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    }));
    const auto module = CompileSPV(CAMERA_MOTION_DEBUG_COMP, device);
    overlay_pipeline = Check(device.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = module,
                          .pName = "main"},
                .layout = *pipeline_layout,
            }));
    device.destroyShaderModule(module);
    for (auto& frame : frames) {
        frame = std::make_unique<VideoCore::Buffer>(instance, 0, 3840ull * 2160 * 4,
                                                    VideoCore::MemoryType::DeviceLocal);
    }
    std::printf("GPU: camera motion debug overlay on\n");
}

CameraMotion::~CameraMotion() = default;

float CameraMotion::VerticalFov() const noexcept {
    if (current.proj[1] == 0.0f) {
        return 1.0f; // no camera constants (velocity mode): a typical 57 degrees
    }
    return 2.0f * std::atan(1.0f / current.proj[1]);
}

float CameraMotion::Near() const noexcept {
    if (current.proj[2] == 0.0f) {
        return 0.1f;
    }
    // depth = zs + zo / z is 0 at the near plane.
    return -current.proj[3] / current.proj[2];
}

float CameraMotion::Far() const noexcept {
    // depth = zs + zo / z is 1 at the far plane.
    const float denominator = 1.0f - current.proj[2];
    if (current.proj[2] == 0.0f || denominator == 0.0f) {
        return 0.0f;
    }
    const float far_plane = current.proj[3] / denominator;
    return far_plane > Near() ? far_plane : 0.0f;
}

bool CameraMotion::IsVelocityShader(u64 ps_hash) const noexcept {
    return std::find(velocity_shaders.begin(), velocity_shaders.end(), u64(u32(ps_hash))) !=
           velocity_shaders.end();
}

// ucport: the heading (degrees) of the camera the game last rendered with, and when (seconds,
// steady clock); for the mouse controls (runtime_pad.c: which game camera is on screen).
static std::atomic<float> shown_camera_yaw{0.0f};
static std::atomic<double> shown_camera_time{0.0};

extern "C" int ucgpu_camera_yaw(float* yaw_degrees, double* age_seconds) {
    const double t = shown_camera_time.load(std::memory_order_acquire);
    if (t == 0.0) {
        return 0;
    }
    *yaw_degrees = shown_camera_yaw.load(std::memory_order_relaxed);
    *age_seconds = std::chrono::duration<double>(
                       std::chrono::steady_clock::now().time_since_epoch()).count() - t;
    return 1;
}

void CameraMotion::OnVelocityConstants(const float* c, u32 dwords) {
    // Uncharted's camera velocity pass (its pixel shader, read from the shader dump):
    //   z = c9 / (depth - c8), view = (z (c0 u + c2), z (c1 v + c3), z)
    //   p = M view + t (M, t: rows c12..c23; pixels with stencil bits 0xc0 add c56..c58)
    //   previous clip x, y, w = rows c40..c43, c44..c47, c52..c55 applied to (p, 1)
    //   previous uv = (0.5 x / w + 0.5, 0.5 - 0.5 y / w)
    if (dwords < 60) {
        return;
    }
    auto& camera = velocity_camera;
    const float* rows[3] = {c + 40, c + 44, c + 52};
    for (int r = 0; r < 3; ++r) {
        for (int col = 0; col < 4; ++col) {
            float v = col == 3 ? rows[r][3] : 0.0f;
            for (int k = 0; k < 3; ++k) {
                v += rows[r][k] * c[12 + k * 4 + col];
            }
            camera.to_previous_clip[r * 4 + col] = v;
        }
    }
    camera.uv_to_view = {c[0], c[1], c[2], c[3]};
    camera.depth_to_z = {c[8], c[9]};
    camera.valid = c[9] != 0.0f &&
                   std::all_of(camera.to_previous_clip.begin(), camera.to_previous_clip.end(),
                               [](float v) { return std::isfinite(v); });
    if (camera.valid) {
        frame_has_camera = true;
    }
    // The shown camera's heading for the mouse controls, and with UC_CAMERA_LOG=1 its direction
    // every frame (measuring how the game turns the camera from the right stick).
    const float fx = c[14], fy = c[18], fz = c[22];
    const double t = std::chrono::duration<double>(
                         std::chrono::steady_clock::now().time_since_epoch()).count();
    if (std::isfinite(fx) && std::isfinite(fz) && (fx != 0.0f || fz != 0.0f)) {
        shown_camera_yaw.store(std::atan2(fx, fz) * 57.29578f, std::memory_order_relaxed);
        shown_camera_time.store(t, std::memory_order_release);
    }
    static const bool camera_log = std::getenv("UC_CAMERA_LOG") != nullptr;
    if (camera_log) {
        std::printf("Camera: t=%.4f yaw=%.3f pitch=%.3f\n", t, std::atan2(fx, fz) * 57.29578f,
                    std::asin(std::clamp(fy / std::sqrt(fx * fx + fy * fy + fz * fz), -1.0f,
                                         1.0f)) * 57.29578f);
    }
    // The extra motion of stencil-marked pixels is not reproduced: say when it is used.
    static bool reported = false;
    if (!reported && (c[56] != 0.0f || c[57] != 0.0f || c[58] != 0.0f)) {
        reported = true;
        std::printf("Camera motion: the velocity pass moves stencil-marked pixels by "
                    "(%g, %g, %g); not reproduced\n", c[56], c[57], c[58]);
    }
}

std::array<std::array<float, 4>, 3> CameraMotion::TaaDepthParameters() const noexcept {
    const auto transform = Multiply(previous.view, current.inv_view);
    return {current.proj, previous.proj,
            {transform[8], transform[9], transform[10], transform[11]}};
}

UiLabels::Cameras CameraMotion::LabelCameras() const noexcept {
    return {
        .reproject = Multiply(previous.view, current.inv_view),
        .proj = current.proj,
        .prev_proj = previous.proj,
        .valid = !velocity_mode && current.valid && previous.valid,
    };
}

vk::ImageView CameraMotion::ObjectMotionView() const noexcept {
    return object_motion && object_motion->AttachmentEnabled() ? object_motion->View()
                                                               : vk::ImageView{};
}

vk::Image CameraMotion::ObjectMotionImage(u32 width, u32 height) const noexcept {
    return object_motion && object_motion->AttachmentEnabled()
               ? object_motion->Image(width, height)
               : vk::Image{};
}

bool CameraMotion::HairMaskEnabled() const noexcept {
    return object_motion && object_motion->MaskEnabled();
}

void CameraMotion::RecordMotion(vk::CommandBuffer cmdbuf, vk::ImageView depth_view,
                                vk::ImageView motion_view, vk::ImageView hair_view, u32 width,
                                u32 height, bool objects) {
    // dw8port: `objects`: the characters' own motion too (frame generation asks for it). The
    // anti-aliasing only with object_motion=1 or, live, UC_TOGGLE_FILE bit 54.
    objects = objects || UcSettings::Get().object_motion || HairMaskEnabled() ||
              UcToggle::Disabled(UcToggle::TaaFilter);
    bool object_valid = false;
    const vk::ImageView object_view =
        objects && object_motion && object_motion->AttachmentEnabled() && !velocity_mode
            ? object_motion->PrepareRead(cmdbuf, width, height, object_valid)
            : depth_view;
    const float hair_strength =
        HairMaskEnabled() ? std::clamp(UcSettings::Get().hair_aa_strength.load(), 0.0f, 1.0f)
                          : 0.0f;
    // Velocity mode (camera_motion.comp mode 2): reproject holds the view to previous clip x, y,
    // w rows; proj the view from uv; prev_proj.xy the view z from depth. Mode 3: no camera this
    // frame, zero motion.
    const PushConstants push = velocity_mode
        ? PushConstants{
              .reproject = velocity_camera.to_previous_clip,
              .proj = velocity_camera.uv_to_view,
              .prev_proj = {velocity_camera.depth_to_z[0], velocity_camera.depth_to_z[1], 0.0f,
                            0.0f},
              .size = {float(width), float(height)},
              .jitter = jitter,
              .previous_jitter = previous_jitter,
              .mode = velocity_camera.valid ? 2u : 3u,
              .gpu_camera = 0u,
              .hair_strength = hair_strength,
          }
        : PushConstants{
              .reproject = Multiply(previous.view, current.inv_view),
              .proj = current.proj,
              .prev_proj = previous.proj,
              .size = {float(width), float(height)},
              .jitter = jitter,
              .previous_jitter = previous_jitter,
              .mode = object_valid ? 1u : 0u,
              // Bit 2: no guard on the objects' vectors (test: toggle bit 23, with the old
              // matching, vk_object_motion.cpp).
              .gpu_camera = GpuCameraBits() | (UcToggle::Disabled(1u << 23) ? 4u : 0u),
              .hair_strength = hair_strength,
          };
    const vk::DescriptorImageInfo depth_info{.imageView = depth_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo motion_info{.imageView = motion_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo object_info{.imageView = object_view,
                                              .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo hair_info{.imageView = hair_view,
                                            .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorBufferInfo camera_info = CameraBufferInfo();
    const std::array<vk::WriteDescriptorSet, 5> writes = {{
        {.dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &depth_info},
        {.dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .pImageInfo = &motion_info},
        {.dstBinding = 2,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &object_info},
        {.dstBinding = 4,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .pBufferInfo = &camera_info},
        {.dstBinding = 5,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .pImageInfo = &hair_info},
    }};
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *motion_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *motion_pipeline_layout, 0,
                                writes);
    cmdbuf.pushConstants(*motion_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), &push);
    cmdbuf.dispatch((width + 7) / 8, (height + 7) / 8, 1);
}

void CameraMotion::OnConstants(const float* data) {
    // Scene constants: far plane 3000, 1/far, and the render size.
    if (data[0] != 3000.0f || data[4] < 64.0f || data[5] < 64.0f ||
        std::abs(data[1] * data[0] - 1.0f) > 1e-3f) {
        return;
    }
    if (frame_has_camera) {
        return; // the first one of a frame is the main camera
    }
    previous = current;
    std::memcpy(current.view.data(), data + 8, 12 * sizeof(float));
    std::memcpy(current.inv_view.data(), data + 180, 12 * sizeof(float));
    current.proj = {data[52], data[57], data[62], data[63]};
    current.valid = current.proj[0] != 0.0f && current.proj[1] != 0.0f;
    const std::array<u32, 2> size{u32(data[4]), u32(data[5])};
    if (size != render_size) {
        std::printf("Camera motion: scene render size %ux%u\n", size[0], size[1]);
        render_size = size;
    }
    frame_has_camera = true;
}

void CameraMotion::OnUnchartedConstants(const float* f, u32 count, u32 width, u32 height) {
    // Uncharted's per-draw blocks: ... view (3x4 rows), (0 0 0 1), then a perspective projection
    // [x 0 0 0][0 y 0 0][0 0 z o][0 0 1 0] (shadow cameras are orthographic: last row 0 0 0 1).
    if (frame_has_camera) {
        return; // the first one of a frame is the main camera
    }
    static const bool cam_log = [] {
        const char* env = std::getenv("UC_CAM_LOG");
        return env && env[0] == '1';
    }();
    if (cam_log) {
        static std::atomic<u32> calls{0}, dumps{0};
        if (++calls % 5000 == 1) {
            std::printf("Cam scan: %u blocks scanned\n", calls.load());
        }
        for (u32 k = 0; k + 16 <= count && dumps < 12; ++k) {
            if (f[k + 14] == 1.0f && f[k + 15] == 0.0f && f[k + 12] == 0.0f &&
                f[k + 13] == 0.0f && f[k + 10] > 0.9f && f[k + 10] < 1.1f && f[k + 11] < 0.0f &&
                std::abs(f[k]) > 0.1f && std::abs(f[k + 5]) > 0.1f) {
                ++dumps;
                std::printf("Cam scan: candidate at float %u of %u: %g %g %g %g | %g %g %g %g | "
                            "%g %g %g %g | w-row %g %g %g %g\n",
                            k, count, f[k], f[k + 1], f[k + 2], f[k + 3], f[k + 4], f[k + 5],
                            f[k + 6], f[k + 7], f[k + 8], f[k + 9], f[k + 10], f[k + 11],
                            k >= 4 ? f[k - 4] : -9.0f, k >= 4 ? f[k - 3] : -9.0f,
                            k >= 4 ? f[k - 2] : -9.0f, k >= 4 ? f[k - 1] : -9.0f);
            }
        }
    }
    for (u32 k = 16; k + 16 <= count; k += 4) {
        const float* p = f + k;
        if (p[14] != 1.0f || p[15] != 0.0f || p[12] != 0.0f || p[13] != 0.0f ||
            p[1] != 0.0f || p[2] != 0.0f || p[3] != 0.0f || p[4] != 0.0f || p[6] != 0.0f ||
            p[7] != 0.0f || p[8] != 0.0f || p[9] != 0.0f) {
            continue;
        }
        const float aspect = std::abs(p[5] / p[0]);
        if (std::abs(p[0]) < 0.1f || std::abs(p[5]) < 0.1f || aspect < 1.2f || aspect > 3.6f || // 32:9 = 3.56 (ultrawide)
            p[10] < 0.9f || p[10] > 1.1f || p[11] >= 0.0f) {
            continue;
        }
        const float* w = f + k - 4; // (0 0 0 1) closing the view matrix
        if (w[0] != 0.0f || w[1] != 0.0f || w[2] != 0.0f || w[3] != 1.0f) {
            continue;
        }
        previous = current;
        std::memcpy(current.view.data(), f + k - 16, 12 * sizeof(float));
        // Inverse of a rigid 3x4 [R | t]: [R^T | -R^T t].
        const auto& v = current.view;
        for (u32 r = 0; r < 3; ++r) {
            for (u32 c = 0; c < 3; ++c) {
                current.inv_view[r * 4 + c] = v[c * 4 + r];
            }
            current.inv_view[r * 4 + 3] =
                -(v[0 * 4 + r] * v[3] + v[1 * 4 + r] * v[7] + v[2 * 4 + r] * v[11]);
        }
        current.proj = {p[0], p[5], p[10], p[11]};
        current.valid = true;
        const std::array<u32, 2> size{width, height};
        if (size != render_size) {
            std::printf("Camera motion: Uncharted camera found (projection %.3f %.3f %.5f %.4f), "
                        "scene %ux%u\n",
                        p[0], p[5], p[10], p[11], width, height);
            render_size = size;
        }
        frame_has_camera = true;
        return;
    }
}

void CameraMotion::OnDw8Constants(const float* f, u32 count,
                                  const std::array<float, 4>& viewport) {
    // DW8's G-buffer vertex constants (frame capture 2026-10-17, slot 1 of 128 or 192 bytes):
    // floats 4..19 = world to clip, four columns. Its rows: x = xs view x, y = ys view y,
    // w = forward distance (the view looks down -z: w = -view z), z = a w + b. Shadow cameras
    // are orthographic (w row 0 0 0 1) and fail the checks below.
    if (frame_has_camera || count < 20) {
        return;
    }
    const float* m = f + 4;
    const auto row = [m](int r) { return std::array<float, 4>{m[r], m[4 + r], m[8 + r], m[12 + r]}; };
    const auto dot3 = [](const std::array<float, 4>& a, const std::array<float, 4>& b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    auto x = row(0), y = row(1), z = row(2), w = row(3);
    const float xs = std::sqrt(dot3(x, x)), ys = std::sqrt(dot3(y, y)), wl = std::sqrt(dot3(w, w));
    if (!(xs > 0.1f && ys > 0.1f && std::abs(wl - 1.0f) < 0.01f)) {
        return;
    }
    for (auto& v : x) v /= xs;
    for (auto& v : y) v /= ys;
    const float aspect = ys / xs;
    if (aspect < 1.0f || aspect > 3.6f || std::abs(dot3(x, y)) > 0.01f || // 32:9 = 3.56 (ultrawide)
        std::abs(dot3(x, w)) > 0.01f || std::abs(dot3(y, w)) > 0.01f) {
        return;
    }
    // Clip z = a w + b: a from the rotation part, b the rest of the translation.
    const float a = dot3(z, w);
    const float b = z[3] - a * w[3];
    if (a < 0.9f || a > 1.1f || b >= 0.0f) {
        return;
    }
    // Screen orientation: the port's convention is ndc x right, y up. A negative viewport x
    // scale mirrors x; a positive y scale puts ndc y down (Vulkan's own convention).
    if (viewport[0] < 0.0f) {
        for (auto& v : x) v = -v;
    }
    if (viewport[1] > 0.0f) {
        for (auto& v : y) v = -v;
    }
    Camera camera;
    for (int c = 0; c < 4; ++c) {
        camera.view[c] = x[c];
        camera.view[4 + c] = y[c];
        camera.view[8 + c] = w[c];
    }
    const auto& v = camera.view;
    for (u32 r = 0; r < 3; ++r) {
        for (u32 c = 0; c < 3; ++c) {
            camera.inv_view[r * 4 + c] = v[c * 4 + r];
        }
        camera.inv_view[r * 4 + 3] =
            -(v[0 * 4 + r] * v[3] + v[1 * 4 + r] * v[7] + v[2 * 4 + r] * v[11]);
    }
    // Window depth = offset + scale * (a + b / w).
    camera.proj = {xs, ys, viewport[3] + viewport[2] * a, viewport[2] * b};
    camera.valid = true;
    // A cut (event camera, respawn, menu): no motion vectors across it, the history restarts.
    bool cut = !current.valid;
    if (current.valid) {
        const float turn = current.view[8] * v[8] + current.view[9] * v[9] + current.view[10] * v[10];
        const std::array<float, 3> p0{current.inv_view[3], current.inv_view[7], current.inv_view[11]};
        const std::array<float, 3> p1{camera.inv_view[3], camera.inv_view[7], camera.inv_view[11]};
        const float dx = p1[0] - p0[0], dy = p1[1] - p0[1], dz = p1[2] - p0[2];
        cut = turn < 0.94f || dx * dx + dy * dy + dz * dz > 1000.0f * 1000.0f;
    }
    previous = cut ? Camera{} : current;
    current = camera;
    static bool reported = false;
    if (!reported) {
        reported = true;
        std::printf("Camera motion: DW8 camera found (projection %.4f %.4f %.6f %.4f, viewport "
                    "%g %g %g %g, position %.1f %.1f %.1f)\n",
                    camera.proj[0], camera.proj[1], camera.proj[2], camera.proj[3], viewport[0],
                    viewport[1], viewport[2], viewport[3], camera.inv_view[3], camera.inv_view[7],
                    camera.inv_view[11]);
    }
    frame_has_camera = true;
}

u32 CameraMotion::GpuCameraBits() const noexcept {
    return gpu_camera ? 1u | (gpu_slot << 1) : 0u;
}

vk::DescriptorBufferInfo CameraMotion::CameraBufferInfo() const noexcept {
    return {.buffer = gpu_camera_buffer->Handle(), .offset = 0, .range = 256};
}

bool CameraMotion::WantsGpuCamera() const noexcept {
    return Enabled() && !frame_has_camera;
}

void CameraMotion::CaptureGpuCamera(vk::CommandBuffer cmdbuf, vk::Buffer source, u64 offset) {
    // The block was written by the game's compute work: shader writes before the copy, and the
    // copy before the motion pass reads it.
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    gpu_slot ^= 1u;
    const vk::BufferCopy copy{.srcOffset = offset, .dstOffset = gpu_slot * 128u, .size = 128};
    cmdbuf.copyBuffer(source, gpu_camera_buffer->Handle(), copy);
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
    previous = current;
    // The CPU side keeps a typical projection (field of view / near plane for the upscalers)
    // until the real one is read from CPU-visible constants.
    if (!current.valid) {
        current.proj = {-2.41421f, 4.29193f, 1.00005f, -0.24002f};
        current.view = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        current.inv_view = current.view;
    }
    current.valid = true;
    if (!gpu_camera) {
        std::printf("Camera motion: camera from the GPU-written scene constants (Uncharted)\n");
    }
    gpu_camera = true;
    frame_has_camera = true;
}

void CameraMotion::OnGBufferPass(VideoCore::ImageId depth) {
    depth_id = depth;
}

void CameraMotion::OnDisplayPass(VideoCore::ImageId frame) {
    // Uncharted writes its display buffer more than once a frame (composite, FXAA, HUD): a display
    // pass without a new camera is another pass of the same frame.
    if (!frame_has_camera) {
        return;
    }
    if (debug_overlay && frame && depth_id && current.valid && previous.valid) {
        Overlay(frame);
    }
    frame_has_camera = false;
    depth_id = {};
    velocity_camera.valid = false;
}

void CameraMotion::Overlay(VideoCore::ImageId frame) {
    auto& depth = texture_cache.GetImage(depth_id);
    auto& color = texture_cache.GetImage(frame);
    const auto depth_format = depth.info.pixel_format;
    if ((depth_format != vk::Format::eD32Sfloat && depth_format != vk::Format::eD32SfloatS8Uint) ||
        color.info.pixel_format != vk::Format::eR8G8B8A8Unorm ||
        !(color.usage_flags & vk::ImageUsageFlagBits::eStorage) ||
        color.info.size.width != depth.info.size.width ||
        color.info.size.height != depth.info.size.height) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::printf("Camera motion: overlay skipped (depth %s, frame %s %ux%u)\n",
                        vk::to_string(depth_format).c_str(),
                        vk::to_string(color.info.pixel_format).c_str(), color.info.size.width,
                        color.info.size.height);
        }
        return;
    }
    const auto device = instance.GetDevice();
    const auto depth_view = Check(device.createImageView({
        .image = vk::Image(depth.backing->image),
        .viewType = vk::ImageViewType::e2D,
        .format = depth_format,
        .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1},
    }));
    const auto color_view = Check(device.createImageView({
        .image = vk::Image(color.backing->image),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));

    scheduler.EndRendering();
    runtime.Transit(&depth, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.Transit(&color, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
    runtime.FlushBarriers();

    const PushConstants push{
        .reproject = Multiply(previous.view, current.inv_view),
        .proj = current.proj,
        .prev_proj = previous.proj,
        .size = {float(color.info.size.width), float(color.info.size.height)},
        .jitter = jitter,
        .previous_jitter = previous_jitter,
        .mode = UcToggle::Disabled(1u << 20)   ? 1u
                : UcToggle::Disabled(1u << 21) ? 2u
                : UcToggle::Disabled(1u << 22) ? 3u
                : UcToggle::Disabled(1u << 23) ? 4u
                                               : 0u,
        .gpu_camera = GpuCameraBits(),
    };
    static u32 log_counter = 0;
    if (++log_counter % 200 == 0) {
        const auto& m = push.reproject;
        std::printf("Camera motion: proj %g %g %g %g prev %g %g %g %g\n"
                    "  view  %8.4f %8.4f %8.4f %9.3f | %8.4f %8.4f %8.4f %9.3f | %8.4f %8.4f %8.4f %9.3f\n"
                    "  reproj %8.4f %8.4f %8.4f %9.4f | %8.4f %8.4f %8.4f %9.4f | %8.4f %8.4f %8.4f %9.4f\n"
                    "  depth %s %ux%u, frame %ux%u\n",
                    push.proj[0], push.proj[1], push.proj[2], push.proj[3], push.prev_proj[0],
                    push.prev_proj[1], push.prev_proj[2], push.prev_proj[3], current.view[0],
                    current.view[1], current.view[2], current.view[3], current.view[4],
                    current.view[5], current.view[6], current.view[7], current.view[8],
                    current.view[9], current.view[10], current.view[11], m[0], m[1], m[2], m[3],
                    m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11],
                    vk::to_string(depth_format).c_str(), depth.info.size.width,
                    depth.info.size.height, color.info.size.width, color.info.size.height);
    }
    const vk::DescriptorImageInfo depth_info{.imageView = depth_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo color_info{.imageView = color_view,
                                             .imageLayout = vk::ImageLayout::eGeneral};
    const auto& prev_frame = *frames[frame_index ^ 1];
    const auto& next_frame = *frames[frame_index];
    frame_index ^= 1;
    const vk::DescriptorBufferInfo prev_info{prev_frame.Handle(), 0, prev_frame.SizeBytes()};
    const vk::DescriptorBufferInfo next_info{next_frame.Handle(), 0, next_frame.SizeBytes()};
    const vk::DescriptorBufferInfo camera_info = CameraBufferInfo();
    const std::array<vk::WriteDescriptorSet, 5> writes = {{
        {.dstBinding = 0,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eSampledImage,
         .pImageInfo = &depth_info},
        {.dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageImage,
         .pImageInfo = &color_info},
        {.dstBinding = 2,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .pBufferInfo = &prev_info},
        {.dstBinding = 3,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .pBufferInfo = &next_info},
        {.dstBinding = 4,
         .descriptorCount = 1,
         .descriptorType = vk::DescriptorType::eStorageBuffer,
         .pBufferInfo = &camera_info},
    }};
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *overlay_pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push),
                         &push);
    // The previous frame buffer was written by the last dispatch.
    const vk::MemoryBarrier2 frame_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &frame_barrier});
    cmdbuf.dispatch((color.info.size.width + 7) / 8, (color.info.size.height + 7) / 8, 1);

    scheduler.DeferOperation([device, depth_view, color_view] {
        device.destroyImageView(depth_view);
        device.destroyImageView(color_view);
    });
}

} // namespace Vulkan
