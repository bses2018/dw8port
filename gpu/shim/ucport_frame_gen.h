// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: frame generation, the parts outside the renderer (vk_frame_generation.h has the
// overview): the display rate rule, the state the menu and the FPS readout show.
//
// Setting: ini frame_gen=off|fsr3|dlss (0|1 are read too), env UC_FRAME_GEN, menu DISPLAY >
// Frame generation. Off by default; applied live.
//
// Rule: a generated frame is shown between every two of the game's frames, so the display has
// to refresh at least twice as fast as the game runs (30 -> 60, 60 -> 120). Above that the
// generated frames could not be shown (and with V-Sync they would queue up and slow the game
// down), so none are made: RateProblem() names the reason for the menu and the log.
// UC_FRAME_GEN_ANY_RATE=1 lifts the rule (tests).
#pragma once

namespace UcFrameGen {

/// The game window (HWND on Windows); its monitor gives the refresh rate. Presenter, at start.
void SetWindow(void* native_window);
/// Refresh rate of the window's display in Hz, 0 when unknown. Any thread (cached ~2 s).
unsigned DisplayHz();
/// The rate the game runs at in this session (UC_VBLANK_HZ; the frame rate setting at start).
unsigned SessionGameHz();
/// The rate the menu's Frame rate and G-Sync / VRR choices stand for (after a restart).
unsigned SelectedGameHz();
/// Null when a display of DisplayHz() can show generated frames for a game at `game_hz`,
/// else a short reason (static text).
const char* RateProblem(unsigned game_hz);

} // namespace UcFrameGen
