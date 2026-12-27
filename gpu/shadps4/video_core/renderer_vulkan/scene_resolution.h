// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <utility>

namespace Vulkan::SceneResolution {
/// ucport: the game's own scene size, fixed at boot by the resolution patch (UC_SCENE_RES for a
/// scene under a larger display, UC_GAME_RES for a native one; 1920x1080 without a patch).
/// Reduced scene targets (live upscaler presets) are fractions of it.
/// dw8port: without either variable the size comes from the menu's resolution (SetNativeScene,
/// before the scene targets are made): setting UC_GAME_RES would also change the movie paths.
inline std::pair<uint32_t, uint32_t>& NativeSceneStorage() {
    static std::pair<uint32_t, uint32_t> size = [] {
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
inline std::pair<uint32_t, uint32_t> NativeScene() {
    return NativeSceneStorage();
}
inline void SetNativeScene(uint32_t width, uint32_t height) {
    if (width && height && !std::getenv("UC_SCENE_RES") && !std::getenv("UC_GAME_RES")) {
        NativeSceneStorage() = {width, height};
    }
}
/// dw8port: the native size the compiled shaders assume (FragCoord). Constant: it is part of the
/// cached SPIR-V, and the cache does not know the output resolution. PackForShaders converts.
inline constexpr uint32_t ShaderWidth = 1920, ShaderHeight = 1080;
struct Size {
    uint32_t width = NativeScene().first, height = NativeScene().second;
    bool operator==(const Size&) const = default;
};
inline Size ForPreset(int preset, Size output = {}) {
    // Even dimensions for half-resolution effects; match the preset labels exactly.
    constexpr std::array<double, 6> scales{1.0, 1.3, 1.5, 1.7, 2.0, 3.0};
    const double scale = scales[std::clamp(preset, 0, 5)];
    // dw8port: also a multiple that PackForShaders converts without rounding.
    const auto fit = [scale](uint32_t native, uint32_t reference) {
        const uint32_t step = std::lcm(native / std::gcd(native, reference), 2u);
        const uint32_t size = uint32_t(std::max(1l, std::lround(native / scale / step))) * step;
        return std::min(size, native);
    };
    return preset <= 0 ? output
                       : Size{fit(output.width, ShaderWidth), fit(output.height, ShaderHeight)};
}
constexpr uint32_t Pack(Size size) { return size.width | (size.height << 16); }
/// dw8port: the push constant for a scene of `size`: the shaders scale FragCoord by
/// 1920 / width and 1080 / height, which has to be native / size for any native size.
inline uint32_t PackForShaders(Size size, Size native = {}) {
    return Pack({size.width * ShaderWidth / native.width,
                 size.height * ShaderHeight / native.height});
}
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
