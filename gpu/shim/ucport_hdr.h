// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: HDR output. Dynasty Warriors 8 has no HDR mode: it renders the scene in float and
// tone maps it into an 8-bit display buffer (pixel shader 479d972ec0dcacc6), the HUD is drawn
// after that. With "HDR" on (ucport.ini hdr=1, menu DISPLAY > HDR, applied at start) the port
// presents HDR10 (BT.2020 PQ): the game's finished frame at "paper white", unchanged, plus the
// highlights its tone curve had to clip, recomputed in float (vk_hdr.h). Off by default; with it
// off, or without an HDR display, nothing in the SDR path changes.
#pragma once

namespace UcHdr {

/// The setting as the game started (ini hdr / UC_HDR_OUTPUT).
bool Wanted();

/// Decided once, when the swapchain is created: `window` is the native window (HWND),
/// `surface_has_hdr10` whether the Vulkan surface lists A2B10G10R10 + HDR10 ST.2084. Logs the
/// result. HDR is used when the setting is on, the surface has the format and Windows HDR is on
/// for the window's monitor (UC_HDR_FORCE=1 skips that check).
void Configure(void* window, bool surface_has_hdr10);

/// HDR output is in use this session (false before Configure).
bool Active();

/// The display's peak luminance in nits as Windows reports it (HDR calibration), 0 when unknown.
float DisplayPeakNits();

struct Params {
    float paper_white; ///< nits of SDR white (HUD, menus, 1.0 of the game's frame)
    float peak;        ///< nits, the brightest value sent to the display
    float knee;        ///< SDR output level (0.5..1) where the extended curve leaves the game's
    bool gamma_22;     ///< show the SDR part as a 2.2 gamma display does (else piecewise sRGB)
    int view;          ///< test view: 0 none, 1 split, 2 brightness map, 3 highlight layer
};
/// The live settings, clamped (peak >= paper white).
Params Current();

/// The game's tone curve from the composite pass's constants (Hable, see vk_hdr.cpp), and the
/// extension parameters for the shader. False when the constants are not a usable curve.
struct Curve {
    float xk, yk, slope, peak; ///< hdr_scene.comp `curve`
};
bool MakeCurve(const float* ps_constants, const Params& params, Curve& out);

/// The game's curve itself and the extended one (tests, logs): output for an exposed scene
/// value `x`, in units of paper white, before the game's gamma constant.
float GameCurve(const float* ps_constants, float x);
float ExtendedCurve(const float* ps_constants, const Curve& curve, float x);

} // namespace UcHdr
