// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: from dw8xl-pc-port daa76bf (their GitHub #19): the FragCoord dither switch, read once.
// UC_FRAGCOORD_DITHER=1 lets fract() dither/parity maths on FragCoord use the raw raster
// coordinate (ir/passes/fragcoord_dither_pass.cpp). Off by default. Both the shader Profile
// (vk_pipeline_cache.cpp) and the cache folder (cache_storage.cpp, "-dither") follow it, so
// shaders translated with the other setting are never reused.
#pragma once

#include <cstdlib>

namespace Shader {

inline bool UcFragCoordDither() {
    static const bool on = [] {
        const char* v = std::getenv("UC_FRAGCOORD_DITHER");
        return v && v[0] == '1';
    }();
    return on;
}

} // namespace Shader
