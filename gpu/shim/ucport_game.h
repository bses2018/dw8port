// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Not in the menu: forcing these off changed nothing visible in gameplay (2026-10-10); kept for
// the ini (game_*=0) and as the map to the developer menu flags.
// Uncharted 1 (CUSA02320 1.02) render options: the flags behind Naughty Dog's developer
// "Rendering" menu, found from its menu items (the item constructor at 0xe31c0 takes a pointer to
// the flag). The game's code runs natively, so they are written directly, once per frame.
namespace UcGame {

enum Option { DepthOfField, CameraMotionBlur, ObjectMotionBlur, OptionCount };

struct OptionInfo {
    const char* key;   ///< ini key: game_<key>=0 forces the option off, 1 leaves the game's value
    const char* label; ///< overlay
    const char* hint;
};
extern const OptionInfo Options[OptionCount];

/// Once per frame: writes the options the user turned off, restores the game's value otherwise.
void Apply();
/// The game's own value of an option (-1 before the image is up).
int GameValue(Option option);

} // namespace UcGame
