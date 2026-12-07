// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// dw8port (ultrawide agent, 2026-11-06): the output's aspect ratio. The game's own layout is 16:9;
// another aspect (Display > Resolution: 21:9, 32:9, 16:10) is a game patch at start
// (tools/dw8_ultrawide.py through boot.sh: Hor+ projection, the HUD centred or stretched). The
// one live part is the field of view: a narrower output keeps 16:9's horizontal view by scaling
// the vertical FOV (the FOV cave the menu writes every frame), see FovFactor.

#include <algorithm>
#include <cmath>

#include "ucport_settings.h"

namespace UcAspect {

inline int OutputIndex() {
    return std::clamp(UcSettings::Get().output_res.load(), 0, UcSettings::OutputCount - 1);
}

inline int OutputWidth() {
    return UcSettings::OutputWidths[OutputIndex()];
}

inline int OutputHeight() {
    return UcSettings::OutputHeights[OutputIndex()];
}

/// Width over height of the chosen output (1.777.. for the game's own sizes).
inline float OutputAspect() {
    return float(OutputWidth()) / float(OutputHeight());
}

/// Whether the output is one of the 16:9 sizes (no aspect patch at all).
inline bool IsSixteenNine() {
    return OutputWidth() * 9 == OutputHeight() * 16;
}

/// The FOV scale that keeps 16:9's horizontal field of view on a narrower output, for the game's
/// 60 degree vertical FOV (tools/dw8_ultrawide.py fov_factor): 1.0 at 16:9 and wider (Hor+ there
/// comes from the projection's aspect, the vertical FOV stays the game's).
inline float FovFactor() {
    const float aspect = OutputAspect();
    if (aspect >= 16.0f / 9.0f - 1e-4f) {
        return 1.0f;
    }
    constexpr float fov = 60.0f;
    const float half = fov * 0.5f * 3.14159265f / 180.0f;
    const float wider = 2.0f * std::atan(std::tan(half) * (16.0f / 9.0f) / aspect) * 180.0f / 3.14159265f;
    return wider / fov;
}

} // namespace UcAspect
