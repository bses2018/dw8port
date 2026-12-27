// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: HDR output (ucport_hdr.h, vk_hdr.h): what the rasterizer hands to the highlight
// layer after the game's composite / tone map draw. Only runs with HDR output in use.
#include <cstdio>

#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_hdr.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

namespace {
void ReportOnce(bool& reported, const char* why) {
    if (!reported) {
        reported = true;
        std::printf("HDR: the composite pass is not as expected (%s); the picture stays at SDR "
                    "levels\n", why);
    }
}
} // namespace

void Rasterizer::HdrComposite(const GraphicsPipeline* pipeline, const AmdGpu::Regs& regs) {
    static bool bad_target, bad_textures, bad_constants;
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const auto* vs = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
    if (!ps || !vs || !cb_descs[0].first || !regs.color_buffers[0]) {
        return;
    }
    const VAddr address = regs.color_buffers[0].Address();
    if (!FrameCapture::IsDisplayBuffer(address) || target_scale[0] != 1.0f ||
        target_scale[1] != 1.0f) {
        ReportOnce(bad_target, "it does not draw into a display buffer");
        return;
    }

    HdrLayer::CompositeDraw draw{};
    draw.target = cb_descs[0].first;
    draw.target_address = address;

    // The descriptors of the draw just recorded: the vertex shader has buffers only, the pixel
    // shader its textures and then its samplers, in the order of the shader's slots.
    u32 num_textures = 0, num_samplers = 0;
    for (const auto& write : set_writes) {
        if (write.descriptorCount != 1 || !write.pImageInfo) {
            continue;
        }
        if (write.descriptorType == vk::DescriptorType::eSampledImage) {
            if (num_textures < HdrLayer::NumTextures) {
                draw.textures[num_textures] = *write.pImageInfo;
            }
            ++num_textures;
        } else if (write.descriptorType == vk::DescriptorType::eSampler) {
            if (num_samplers < HdrLayer::NumTextures) {
                draw.samplers[num_samplers] = write.pImageInfo->sampler;
            }
            ++num_samplers;
        }
    }
    bool complete = num_textures == HdrLayer::NumTextures && num_samplers == HdrLayer::NumTextures;
    for (u32 i = 0; complete && i < HdrLayer::NumTextures; ++i) {
        complete = draw.textures[i].imageView && draw.samplers[i];
    }
    if (!complete) {
        ReportOnce(bad_textures, "not six textures and six samplers");
        return;
    }
    // The 1x1 auto-exposure image: the game samples it as a 1D texture.
    for (const auto image_id : bound_images) {
        if (!image_id || image_id == draw.target) {
            continue;
        }
        const auto& image = texture_cache.GetImage(image_id);
        if (image.info.size.width == 1 && image.info.size.height == 1 &&
            image.info.pixel_format == vk::Format::eR32Sfloat) {
            draw.exposure = image_id;
            break;
        }
    }

    // Constants, read from guest memory like the draw's own uniform buffers were.
    const auto constants = [&](const Shader::Info& stage, u32 floats) -> const float* {
        const PreparedStage* prepared = FindPreparedStage(stage);
        for (u32 i = 0; i < stage.buffers.size(); ++i) {
            if (stage.buffers[i].IsSpecial()) {
                continue;
            }
            const auto sharp = prepared && prepared->num_buffers == stage.buffers.size()
                                   ? prepared->buffer_sharps[i]
                                   : stage.buffers[i].GetSharp(stage);
            const u32 bytes = sharp.GetSize();
            if (sharp.base_address && bytes >= floats * sizeof(float) &&
                memory->IsValidGpuMapping(sharp.base_address, bytes)) {
                return reinterpret_cast<const float*>(sharp.base_address);
            }
        }
        return nullptr;
    };
    draw.ps_constants = constants(*ps, 36);
    draw.vs_constants = constants(*vs, 72);
    if (!draw.ps_constants || !draw.vs_constants) {
        ReportOnce(bad_constants, "its constant buffers were not found");
        return;
    }

    const auto& control = regs.viewport_control;
    const auto& viewport = regs.viewports[0];
    draw.xscale = control.xscale_enable ? viewport.xscale : 1.0f;
    draw.yscale = control.yscale_enable ? viewport.yscale : 1.0f;
    draw.xoffset = control.xoffset_enable ? viewport.xoffset : 0.0f;
    draw.yoffset = control.yoffset_enable ? viewport.yoffset : 0.0f;
    hdr_layer->OnComposite(draw);
}

} // namespace Vulkan
