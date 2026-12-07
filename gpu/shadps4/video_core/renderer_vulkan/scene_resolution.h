// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace Vulkan::SceneResolution {
/// ucport: the game's own scene size, fixed at boot by the resolution patch (UC_SCENE_RES for a
/// scene under a larger display, UC_GAME_RES for a native one; 1920x1080 without a patch).
/// Reduced scene targets (live upscaler presets) are fractions of it.
inline std::pair<uint32_t, uint32_t> NativeScene() {
    static const std::pair<uint32_t, uint32_t> size = [] {
        for (const char* name : {"UC_SCENE_RES", "UC_GAME_RES"}) {
            unsigned w = 0, h = 0;
            const char* res = std::getenv(name);
            if (res && std::sscanf(res, "%ux%u", &w, &h) == 2 && w && h) {
                return std::pair<uint32_t, uint32_t>{w, h};
            }
        }
        return std::pair<uint32_t, uint32_t>{1920u, 1080u};
    }();
    return size;
}
struct Size {
    uint32_t width = NativeScene().first, height = NativeScene().second;
    bool operator==(const Size&) const = default;
};
inline Size ForPreset(int preset, Size output = {}) {
    // Even dimensions for half-resolution effects; match the preset labels exactly.
    constexpr std::array<double, 5> scales{1.0, 1.5, 1.7, 2.0, 3.0};
    const double scale = scales[std::clamp(preset, 0, 4)];
    return {uint32_t(std::max(1l, std::lround(output.width / scale / 2)) * 2),
            uint32_t(std::max(1l, std::lround(output.height / scale / 2)) * 2)};
}
constexpr uint32_t Pack(Size size) { return size.width | (size.height << 16); }
inline Size Unpack(uint32_t packed) {
    return packed ? Size{packed & 65535u, packed >> 16} : Size{};
}
// A proxy and the guest-size image hold the same logical surface. Native shader reads
// need a resolve after proxy writes; native writes invalidate the cached proxy.
struct Coherence {
    bool valid = false, dirty = false;
    void ProxyWrite() { valid = dirty = true; }
    void CopiedToProxy() { valid = true; dirty = false; }
    void Resolved() { dirty = false; }
    void NativeWrite() { valid = dirty = false; }
};
} // namespace Vulkan::SceneResolution
