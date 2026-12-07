// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdlib>
#include "video_core/amdgpu/resource.h"

namespace Shader {

// dw8port: the sampler's force_degamma bit converts 8-bit unorm texels (the hardware's de-gamma
// is an 8-bit table). Applied to every non-sRGB image, as before, it also ran sRGB-to-linear on
// float render targets: Dynasty Warriors 8 sets the bit on samplers that read its RGBA16F light
// and scene buffers, so values below 1 were crushed (dark scenes) and HDR highlights raised to
// the power 2.4 (a red of 10 became ~220: the red glow blobs on skin, hands and weapons).
// UC_FORCE_DEGAMMA_ALL=1 restores the old behaviour for comparison.
inline bool ForceDegammaApplies(const AmdGpu::Image& image) {
    static const bool all = [] {
        const char* env = std::getenv("UC_FORCE_DEGAMMA_ALL");
        return env && env[0] == '1';
    }();
    if (image.GetNumberFmt() == AmdGpu::NumberFormat::Srgb) {
        return false; // already converted by the format
    }
    if (all) {
        return true;
    }
    if (image.GetNumberFmt() != AmdGpu::NumberFormat::Unorm) {
        return false;
    }
    switch (image.GetDataFmt()) {
    case AmdGpu::DataFormat::Format8:
    case AmdGpu::DataFormat::Format8_8:
    case AmdGpu::DataFormat::Format8_8_8_8:
    case AmdGpu::DataFormat::Format5_6_5:
    case AmdGpu::DataFormat::Format1_5_5_5:
    case AmdGpu::DataFormat::Format5_5_5_1:
    case AmdGpu::DataFormat::Format4_4_4_4:
    case AmdGpu::DataFormat::Format4_4:
    case AmdGpu::DataFormat::Format6_5_5:
    case AmdGpu::DataFormat::FormatBc1:
    case AmdGpu::DataFormat::FormatBc2:
    case AmdGpu::DataFormat::FormatBc3:
    case AmdGpu::DataFormat::FormatBc7:
        return true;
    default:
        return false;
    }
}

} // namespace Shader
