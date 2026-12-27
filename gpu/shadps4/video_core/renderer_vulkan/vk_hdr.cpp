// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_hdr.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "ucport_hdr.h"
#include "video_core/host_shaders/fs_tri_vert.h"
#include "video_core/host_shaders/hdr_compose_frag.h"
#include "video_core/host_shaders/hdr_output_frag.h"
#include "video_core/host_shaders/hdr_scene_1d_comp.h"
#include "video_core/host_shaders/hdr_scene_comp.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {

constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

/// Everything written so far is visible to everything after (a few times per frame).
void FullBarrier(vk::CommandBuffer cmdbuf) {
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

void LayoutBarrier(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageLayout from,
                   vk::ImageLayout to) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

vk::UniqueSampler LinearSampler(vk::Device device) {
    return Check<"create HDR sampler">(device.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxLod = 0.0f,
    }));
}

/// A full-screen-triangle pipeline (fs_tri.vert + `fragment`) with `samplers` combined image
/// samplers pushed per draw and `push_size` bytes of fragment push constants.
void MakeScreenPipeline(vk::Device device, std::span<const u32> fragment, u32 samplers,
                        u32 push_size, vk::Format target, vk::UniqueDescriptorSetLayout& desc,
                        vk::UniquePipelineLayout& layout, vk::UniquePipeline& pipeline) {
    std::vector<vk::DescriptorSetLayoutBinding> bindings(samplers);
    for (u32 i = 0; i < samplers; ++i) {
        bindings[i] = {.binding = i,
                       .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                       .descriptorCount = 1,
                       .stageFlags = vk::ShaderStageFlagBits::eFragment};
    }
    desc = Check<"create HDR descriptor set layout">(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = samplers,
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eFragment,
                                     .offset = 0,
                                     .size = push_size};
    layout = Check<"create HDR pipeline layout">(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*desc,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push,
    }));
    const auto vs_module = CompileSPV(FS_TRI_VERT, device);
    const auto fs_module = CompileSPV(fragment, device);
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex,
                                          .module = vs_module,
                                          .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment,
                                          .module = fs_module,
                                          .pName = "main"},
    };
    const vk::PipelineRenderingCreateInfo rendering{.colorAttachmentCount = 1,
                                                    .pColorAttachmentFormats = &target};
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = vk::PrimitiveTopology::eTriangleList};
    const vk::PipelineViewportStateCreateInfo viewport{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo raster{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eClockwise,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo multisample{
        .rasterizationSamples = vk::SampleCountFlagBits::e1};
    const vk::PipelineColorBlendAttachmentState attachment{
        .blendEnable = false,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo blend{.attachmentCount = 1,
                                                      .pAttachments = &attachment};
    const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dynamic{
        .dynamicStateCount = u32(dynamic_states.size()), .pDynamicStates = dynamic_states.data()};
    pipeline = Check<"create HDR pipeline">(device.createGraphicsPipelineUnique(
        {}, vk::GraphicsPipelineCreateInfo{
                .pNext = &rendering,
                .stageCount = u32(stages.size()),
                .pStages = stages.data(),
                .pVertexInputState = &vertex_input,
                .pInputAssemblyState = &input_assembly,
                .pViewportState = &viewport,
                .pRasterizationState = &raster,
                .pMultisampleState = &multisample,
                .pColorBlendState = &blend,
                .pDynamicState = &dynamic,
                .layout = *layout,
            }));
    device.destroyShaderModule(vs_module);
    device.destroyShaderModule(fs_module);
}

void SetFullViewport(vk::CommandBuffer cmdbuf, u32 width, u32 height) {
    cmdbuf.setViewport(0, vk::Viewport{.width = float(width),
                                       .height = float(height),
                                       .minDepth = 0.0f,
                                       .maxDepth = 1.0f});
    cmdbuf.setScissor(0, vk::Rect2D{.extent = {width, height}});
}

} // namespace

// ---- HdrLayer ------------------------------------------------------------------------------

HdrLayer::HdrLayer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                   VideoCore::TextureCache& texture_cache_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      texture_cache{texture_cache_} {
    if (const char* env = std::getenv("UC_HDR_PS"); env && env[0]) {
        composite_hash = std::strtoull(env, nullptr, 16);
    }
}

HdrLayer::~HdrLayer() {
    if (exposure_view) {
        instance.GetDevice().destroyImageView(exposure_view);
    }
}

bool HdrLayer::EnsurePipeline(bool one_d) {
    if (failed) {
        return false;
    }
    const auto device = instance.GetDevice();
    if (!pipeline_layout) {
        // 16 vec4 of push constants (hdr_scene.comp).
        if (instance.GetPhysicalDevice().getProperties().limits.maxPushConstantsSize < 256) {
            failed = true;
            std::printf("HDR: highlight layer unavailable (push constants below 256 bytes); "
                        "the picture stays at SDR levels\n");
            return false;
        }
        std::array<vk::DescriptorSetLayoutBinding, 1 + 2 * NumTextures> bindings;
        bindings[0] = {.binding = 0,
                       .descriptorType = vk::DescriptorType::eStorageImage,
                       .descriptorCount = 1,
                       .stageFlags = vk::ShaderStageFlagBits::eCompute};
        for (u32 i = 0; i < NumTextures; ++i) {
            bindings[1 + i] = {.binding = 1 + i,
                               .descriptorType = vk::DescriptorType::eSampledImage,
                               .descriptorCount = 1,
                               .stageFlags = vk::ShaderStageFlagBits::eCompute};
            bindings[1 + NumTextures + i] = {.binding = 1 + NumTextures + i,
                                             .descriptorType = vk::DescriptorType::eSampler,
                                             .descriptorCount = 1,
                                             .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        desc_layout = Check<"create HDR layer set layout">(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                         .offset = 0,
                                         .size = 256};
        pipeline_layout = Check<"create HDR layer layout">(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*desc_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push,
        }));
    }
    auto& pipeline = pipelines[one_d ? 1 : 0];
    if (!pipeline) {
        const auto module = CompileSPV(
            one_d ? std::span<const u32>{HDR_SCENE_1D_COMP}
                  : std::span<const u32>{HDR_SCENE_COMP},
            device);
        pipeline = Check<"create HDR layer pipeline">(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *pipeline_layout,
                }));
        device.destroyShaderModule(module);
    }
    return true;
}

bool HdrLayer::EnsureImages(u32 w, u32 h) {
    if (delta_view && snapshot_image && w == width && h == height) {
        return true;
    }
    const auto device = instance.GetDevice();
    // Retired command buffers may still use the old images. The open one stays open.
    scheduler.WaitSubmitted();
    delta_view.reset();
    snapshot_view.reset();
    snapshot_view_format = vk::Format::eUndefined;
    delta_image = VideoCore::UniqueImage(device, instance.GetAllocator());
    delta_image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                 vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    delta_view = Check<"create HDR layer view">(device.createImageViewUnique({
        .image = vk::Image(delta_image),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR16G16B16A16Sfloat,
        .subresourceRange = ColorRange,
    }));
    snapshot_image = VideoCore::UniqueImage(device, instance.GetAllocator());
    snapshot_image.Create(vk::ImageCreateInfo{
        .flags = vk::ImageCreateFlagBits::eMutableFormat,
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8G8B8A8Unorm,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    width = w;
    height = h;
    images_fresh = true;
    valid = false;
    return true;
}

void HdrLayer::OnComposite(const CompositeDraw& draw) {
    if (failed || !draw.target) {
        return;
    }
    auto& target = texture_cache.GetImage(draw.target);
    const auto format = target.info.pixel_format;
    const u32 w = target.info.size.width, h = target.info.size.height;
    if ((format != vk::Format::eR8G8B8A8Srgb && format != vk::Format::eR8G8B8A8Unorm) || w < 16 ||
        h < 16) {
        return;
    }
    if (!std::isfinite(draw.xscale) || !std::isfinite(draw.yscale) || draw.xscale == 0.0f ||
        draw.yscale == 0.0f) {
        return;
    }
    const UcHdr::Params params = UcHdr::Current();
    UcHdr::Curve curve{};
    if (!UcHdr::MakeCurve(draw.ps_constants, params, curve)) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::printf("HDR: the composite pass's tone curve constants are not usable; the "
                        "picture stays at SDR levels\n");
        }
        return;
    }
    // The rectangle the draw covers (its viewport; one per player in split screen).
    const float ax = std::abs(draw.xscale), ay = std::abs(draw.yscale);
    const s32 x0 = std::clamp(s32(std::floor(draw.xoffset - ax)), 0, s32(w));
    const s32 y0 = std::clamp(s32(std::floor(draw.yoffset - ay)), 0, s32(h));
    const s32 x1 = std::clamp(s32(std::ceil(draw.xoffset + ax)), 0, s32(w));
    const s32 y1 = std::clamp(s32(std::ceil(draw.yoffset + ay)), 0, s32(h));
    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    // The exposure texture: our own view of it, of the image's own dimensionality.
    bool one_d = true; // the game's shader declares a 1D texture
    vk::ImageView exposure = draw.textures[1].imageView;
    if (draw.exposure) {
        const auto& image = texture_cache.GetImage(draw.exposure);
        one_d = image.info.type == AmdGpu::ImageType::Color1D;
        if (image.GetImage() != exposure_image || image.image_uid != exposure_uid ||
            one_d != exposure_1d || !exposure_view) {
            const auto device = instance.GetDevice();
            if (exposure_view) {
                scheduler.DeferOperation(
                    [device, view = exposure_view] { device.destroyImageView(view); });
            }
            exposure_view = Check<"create exposure view">(device.createImageView({
                .image = image.GetImage(),
                .viewType = one_d ? vk::ImageViewType::e1D : vk::ImageViewType::e2D,
                .format = image.info.pixel_format,
                .subresourceRange = ColorRange,
            }));
            exposure_image = image.GetImage();
            exposure_uid = image.image_uid;
            exposure_1d = one_d;
        }
        exposure = exposure_view;
    }
    if (!EnsureImages(w, h) || !EnsurePipeline(one_d)) {
        return;
    }

    // A new picture in this display buffer (or another buffer): the layer starts empty.
    const bool new_picture = !valid || layer_address != draw.target_address;
    layer_address = draw.target_address;
    valid = true;
    presented = false;

    float pc[64]{};
    std::memcpy(pc, draw.ps_constants, 36 * sizeof(float));
    const float* c = draw.vs_constants;
    const float sx = c[68], sy = c[69], ox = c[70], oy = c[71];
    const float uv[12] = {sx, sy, sx * c[12] + ox, sy * c[13] + oy,           // uv_scale
                          sx * c[4] + ox, sy * c[5] + oy, sx * c[6] + ox, sy * c[7] + oy,
                          sx * c[8] + ox, sy * c[9] + oy, sx * c[10] + ox, sy * c[11] + oy};
    std::memcpy(pc + 36, uv, sizeof(uv));
    const float tail[16] = {draw.xscale, draw.yscale, draw.xoffset, draw.yoffset, // vp
                            c[0], c[1], float(x0), float(y0),                    // pos
                            curve.xk, curve.yk, curve.slope, curve.peak,         // curve
                            float(x1), float(y1), params.gamma_22 ? 1.0f : 0.0f, 0.0f}; // misc
    std::memcpy(pc + 48, tail, sizeof(tail));

    scheduler.EndRendering();
    runtime.Transit(&target, vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    runtime.FlushBarriers();
    const auto cmdbuf = scheduler.CommandBuffer();
    if (images_fresh) {
        images_fresh = false;
        LayoutBarrier(cmdbuf, vk::Image(delta_image), vk::ImageLayout::eUndefined,
                      vk::ImageLayout::eGeneral);
        LayoutBarrier(cmdbuf, vk::Image(snapshot_image), vk::ImageLayout::eUndefined,
                      vk::ImageLayout::eGeneral);
    }
    // The game's textures were made ready for its fragment shader; this pass reads them from a
    // compute shader, and our two images were last used by the previous frame's passes.
    FullBarrier(cmdbuf);
    if (new_picture) {
        cmdbuf.clearColorImage(vk::Image(delta_image), vk::ImageLayout::eGeneral,
                               vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}},
                               ColorRange);
        FullBarrier(cmdbuf);
    }

    std::array<vk::DescriptorImageInfo, 1 + 2 * NumTextures> infos;
    std::array<vk::WriteDescriptorSet, 1 + 2 * NumTextures> writes;
    infos[0] = {.imageView = *delta_view, .imageLayout = vk::ImageLayout::eGeneral};
    writes[0] = {.dstBinding = 0,
                 .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage,
                 .pImageInfo = &infos[0]};
    for (u32 i = 0; i < NumTextures; ++i) {
        infos[1 + i] = {.imageView = i == 1 ? exposure : draw.textures[i].imageView,
                        .imageLayout = draw.textures[i].imageLayout};
        writes[1 + i] = {.dstBinding = 1 + i,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eSampledImage,
                         .pImageInfo = &infos[1 + i]};
        infos[1 + NumTextures + i] = {.sampler = draw.samplers[i]};
        writes[1 + NumTextures + i] = {.dstBinding = 1 + NumTextures + i,
                                       .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eSampler,
                                       .pImageInfo = &infos[1 + NumTextures + i]};
    }
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipelines[one_d ? 1 : 0]);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), pc);
    cmdbuf.dispatch(u32(x1 - x0 + 7) / 8, u32(y1 - y0 + 7) / 8, 1);

    // The picture before the HUD: the same rectangle of the display buffer, raw bits.
    cmdbuf.copyImage(target.GetImage(), vk::ImageLayout::eTransferSrcOptimal,
                     vk::Image(snapshot_image), vk::ImageLayout::eGeneral,
                     vk::ImageCopy{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                   .srcOffset = {x0, y0, 0},
                                   .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                   .dstOffset = {x0, y0, 0},
                                   .extent = {u32(x1 - x0), u32(y1 - y0), 1}});
    FullBarrier(cmdbuf);

    if (composites++ == 0) {
        std::printf("HDR: highlight layer on the %ux%u %s display buffer, rectangle %d,%d-%d,%d; "
                    "exposure image %s; game curve A %.3g B %.3g C*B %.3g D*E %.3g D*F %.3g "
                    "E/F %.3g scale %.4g gamma %.3g (white at x = %.2f); extension from x = %.3f "
                    "(%.0f %% of SDR white), slope %.3f, to %.2f x paper white\n",
                    w, h, vk::to_string(format).c_str(), x0, y0, x1, y1,
                    draw.exposure ? (one_d ? "1D" : "2D") : "not found (the game's view)",
                    draw.ps_constants[17], draw.ps_constants[20], draw.ps_constants[18],
                    draw.ps_constants[19], draw.ps_constants[21], draw.ps_constants[22],
                    draw.ps_constants[23], draw.ps_constants[35], draw.ps_constants[25], curve.xk,
                    curve.yk * 100.0f, curve.slope, curve.peak);
    }
}

std::optional<HdrLayer::Layer> HdrLayer::Take(VAddr address, u32 w, u32 h,
                                              vk::Format view_format) {
    if (!valid || address != layer_address || w != width || h != height || !delta_view ||
        images_fresh) {
        return std::nullopt;
    }
    presented = true;
    if (!snapshot_view || snapshot_view_format != view_format) {
        const auto device = instance.GetDevice();
        if (snapshot_view) {
            scheduler.DeferOperation(
                [device, view = snapshot_view.release()] { device.destroyImageView(view); });
        }
        snapshot_view = Check<"create HDR snapshot view">(device.createImageViewUnique({
            .image = vk::Image(snapshot_image),
            .viewType = vk::ImageViewType::e2D,
            .format = view_format,
            .components = {vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eIdentity,
                           vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eOne},
            .subresourceRange = ColorRange,
        }));
        snapshot_view_format = view_format;
    }
    return Layer{*delta_view, *snapshot_view};
}

// ---- HdrCompose ----------------------------------------------------------------------------

namespace {
struct ComposeParams {
    u32 has_layer;
    u32 gamma_22;
    u32 view;
    float protect;
};
struct OutputParams {
    float rect[4];
    float paper;
    float peak;
    u32 has_overlay;
    u32 view;
};
} // namespace

void HdrCompose::Create(const Instance& instance) {
    const auto device = instance.GetDevice();
    MakeScreenPipeline(device, HDR_COMPOSE_FRAG, 3, sizeof(ComposeParams),
                       HdrFrameFormat, desc_layout, pipeline_layout, pipeline);
    sampler = LinearSampler(device);
}

void HdrCompose::Render(vk::CommandBuffer cmdbuf, vk::ImageView display, Frame& frame,
                        const std::optional<HdrLayer::Layer>& layer) {
    static const float protect = [] {
        const char* env = std::getenv("UC_HDR_PROTECT");
        const float value = env && env[0] ? float(std::atof(env)) : 4.0f;
        return std::clamp(value, 1.0f, 64.0f);
    }();
    const UcHdr::Params params = UcHdr::Current();
    const ComposeParams pc{
        .has_layer = layer ? 1u : 0u,
        .gamma_22 = params.gamma_22 ? 1u : 0u,
        .view = u32(params.view),
        .protect = protect,
    };
    const std::array<vk::DescriptorImageInfo, 3> infos{{
        {.sampler = *sampler,
         .imageView = display,
         .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        {.sampler = *sampler,
         .imageView = layer ? layer->snapshot : display,
         .imageLayout = layer ? vk::ImageLayout::eGeneral
                              : vk::ImageLayout::eShaderReadOnlyOptimal},
        {.sampler = *sampler,
         .imageView = layer ? layer->delta : display,
         .imageLayout = layer ? vk::ImageLayout::eGeneral
                              : vk::ImageLayout::eShaderReadOnlyOptimal},
    }};
    std::array<vk::WriteDescriptorSet, 3> writes;
    for (u32 i = 0; i < 3; ++i) {
        writes[i] = {.dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                     .pImageInfo = &infos[i]};
    }
    FullBarrier(cmdbuf);
    const vk::RenderingAttachmentInfo attachment{
        .imageView = frame.image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
    SetFullViewport(cmdbuf, frame.width, frame.height);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(pc), &pc);
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {.extent = {frame.width, frame.height}},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    cmdbuf.draw(3, 1, 0, 0);
    cmdbuf.endRendering();
    const vk::ImageMemoryBarrier2 done{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = frame.image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &done});
}

// ---- HdrOutput -----------------------------------------------------------------------------

HdrOutput::~HdrOutput() = default;

void HdrOutput::Create(const Instance& instance_, vk::Format overlay_format_,
                       vk::Format swapchain_format) {
    instance = &instance_;
    overlay_format = overlay_format_;
    const auto device = instance->GetDevice();
    MakeScreenPipeline(device, HDR_OUTPUT_FRAG, 2, sizeof(OutputParams),
                       swapchain_format, desc_layout, pipeline_layout, pipeline);
    sampler = LinearSampler(device);
}

vk::ImageView HdrOutput::BeginOverlay(vk::CommandBuffer cmdbuf, vk::Extent2D extent) {
    const auto device = instance->GetDevice();
    for (auto& old : retired) {
        ++old.age;
    }
    while (!retired.empty() && retired.front().age > 32) {
        retired.pop_front();
    }
    if (!overlay_view || extent != overlay_extent) {
        // The previous image may be in a present still on its way (a window resize): it is
        // kept for some more presents.
        if (overlay_view) {
            retired.push_back({std::move(overlay_image), std::move(overlay_view), 0});
        }
        overlay_image = VideoCore::UniqueImage(device, instance->GetAllocator());
        overlay_image.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = overlay_format,
            .extent = {extent.width, extent.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                     vk::ImageUsageFlagBits::eTransferDst,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        overlay_view = Check<"create HDR overlay view">(device.createImageViewUnique({
            .image = vk::Image(overlay_image),
            .viewType = vk::ImageViewType::e2D,
            .format = overlay_format,
            .subresourceRange = ColorRange,
        }));
        overlay_extent = extent;
    }
    // Contents are replaced every time: the old layout does not matter.
    LayoutBarrier(cmdbuf, vk::Image(overlay_image), vk::ImageLayout::eUndefined,
                  vk::ImageLayout::eTransferDstOptimal);
    cmdbuf.clearColorImage(vk::Image(overlay_image), vk::ImageLayout::eTransferDstOptimal,
                           vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}},
                           ColorRange);
    LayoutBarrier(cmdbuf, vk::Image(overlay_image), vk::ImageLayout::eTransferDstOptimal,
                  vk::ImageLayout::eColorAttachmentOptimal);
    return *overlay_view;
}

void HdrOutput::Render(vk::CommandBuffer cmdbuf, vk::ImageView frame_view, vk::Rect2D rect,
                       vk::ImageView swapchain_view, vk::Extent2D extent, bool overlay) {
    const UcHdr::Params params = UcHdr::Current();
    const OutputParams pc{
        .rect = {float(rect.offset.x) / float(extent.width),
                 float(rect.offset.y) / float(extent.height),
                 float(std::max(rect.extent.width, 1u)) / float(extent.width),
                 float(std::max(rect.extent.height, 1u)) / float(extent.height)},
        .paper = params.paper_white,
        .peak = params.peak,
        .has_overlay = overlay ? 1u : 0u,
        .view = u32(params.view),
    };
    if (overlay) {
        LayoutBarrier(cmdbuf, vk::Image(overlay_image), vk::ImageLayout::eColorAttachmentOptimal,
                      vk::ImageLayout::eShaderReadOnlyOptimal);
    }
    const std::array<vk::DescriptorImageInfo, 2> infos{{
        {.sampler = *sampler, .imageView = frame_view, .imageLayout = vk::ImageLayout::eGeneral},
        {.sampler = *sampler,
         .imageView = overlay ? *overlay_view : frame_view,
         .imageLayout = overlay ? vk::ImageLayout::eShaderReadOnlyOptimal
                                : vk::ImageLayout::eGeneral},
    }};
    std::array<vk::WriteDescriptorSet, 2> writes;
    for (u32 i = 0; i < 2; ++i) {
        writes[i] = {.dstBinding = i,
                     .descriptorCount = 1,
                     .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                     .pImageInfo = &infos[i]};
    }
    const vk::RenderingAttachmentInfo attachment{
        .imageView = swapchain_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
    SetFullViewport(cmdbuf, extent.width, extent.height);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *pipeline_layout, 0, writes);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(pc), &pc);
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {.extent = extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    cmdbuf.draw(3, 1, 0, 0);
    cmdbuf.endRendering();
}

} // namespace Vulkan
