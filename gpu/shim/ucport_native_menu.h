// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: the game's own menus reach the port (graphics_tab agent, 2026-11-06).
//  - Options > GRAPHICS (the PS4's NETWORK entry, relabelled) opens the settings menu (Insert).
//  - Main menu > QUIT GAME (the Complete Edition's hidden eighth entry) closes the game.
// The game patch (tools/dw8_patches.py graphicstab, tools/dw8_native_menu.py) makes the entries
// write a request byte into a cave; Tick, called for every presented frame, acts on it. Without
// the patch (setting off) nothing happens. Text and banners: tools/graphics_tab.py, work/boot.sh.
#pragma once

namespace UcNativeMenu {

/// The patch is in (the request byte exists).
bool Available();

/// Every presented frame: open the menu or quit when the game asked.
void Tick();
/// The game's own menu sound, played on its thread: 1 cursor, 2 decide, 3 cancel (the GRAPHICS page).
void PlaySound(int kind);

} // namespace UcNativeMenu
