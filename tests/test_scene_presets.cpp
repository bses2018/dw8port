// SPDX-License-Identifier: GPL-2.0-or-later
// The scene sizes of the upscaling presets and their conversion for the shaders, for every output
// size of the menu. No Vulkan device, no game.
#include <cassert>
#include <cmath>
#include <cstdio>
#include "gpu/shadps4/video_core/renderer_vulkan/scene_resolution.h"

int main() {
    using namespace Vulkan::SceneResolution;
    constexpr uint32_t widths[] = {1920, 2560, 3840, 2560, 3440, 5120, 5120, 1920, 2560};
    constexpr uint32_t heights[] = {1080, 1440, 2160, 1080, 1440, 2160, 1440, 1200, 1600};
    constexpr double scales[] = {1.0, 1.3, 1.5, 1.7, 2.0, 3.0};
    assert(NativeScene().first == 1920 && NativeScene().second == 1080);
    for (int o = 0; o < 9; ++o) {
        SetNativeScene(widths[o], heights[o]);
        const Size native{};
        assert(native.width == widths[o] && native.height == heights[o]);
        assert(ForPreset(0) == native && ForPreset(0, native) == native);
        for (int p = 1; p < 6; ++p) {
            const Size size = ForPreset(p);
            assert(size.width < native.width && size.height < native.height);
            assert(size.width % 2 == 0 && size.height % 2 == 0);
            const double x = double(native.width) / size.width, y = double(native.height) / size.height;
            assert(std::abs(x / scales[p] - 1) < 0.04 && std::abs(y / scales[p] - 1) < 0.04);
            // What the shaders do with the push constant: exactly native / size.
            const uint32_t packed = PackForShaders(size);
            assert(packed && (packed & 65535u) && packed >> 16);
            assert(std::abs(double(ShaderWidth) / (packed & 65535u) - x) < 1e-12);
            assert(std::abs(double(ShaderHeight) / (packed >> 16) - y) < 1e-12);
        }
    }
    // The original sizes at 1080p.
    SetNativeScene(1920, 1080);
    assert((ForPreset(2) == Size{1280, 720}) && (ForPreset(4) == Size{960, 540}));
    SetNativeScene(3840, 2160);
    assert((ForPreset(1) == Size{2954, 1662}) && (ForPreset(2) == Size{2560, 1440}));
    std::puts("scene presets: ok");
}
