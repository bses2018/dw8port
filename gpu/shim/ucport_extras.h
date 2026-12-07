// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port extras (work/agents/extras.md): achievement notices over the game (the PS4's trophies,
// recorded by src/runtime_achievements.c), Discord Rich Presence over Discord's local IPC pipe,
// and the save-backup count the runtime reads at start (src/runtime_savebackup.c). Every one is
// off by default; dw8port.ini keys (menu: GAME tab):
//   achievement_toasts=0|1      notice in the top-right corner when a trophy unlocks
//   save_backups=0|3|5|10       copies of user/savedata kept, one made per launch (0 = off)
//   discord_presence=0|1        "Dynasty Warriors 8 XL" status in Discord (local pipe only)
//   discord_app_id=<digits>     the Discord application shown (default: the game's own entry)
// The keys are written only when they differ from the default, so an untouched dw8port.ini stays
// byte-for-byte the same.

#pragma once

#include <atomic>
#include <cstdio>
#include <string>

struct ImFont;

namespace UcExtras {

struct Settings {
    std::atomic<bool> achievement_toasts{false};
    std::atomic<int> save_backups{0};
    std::atomic<bool> discord_presence{false};
};
Settings& Get();
/// The Discord application id (discord_app_id), or the default.
std::string DiscordAppId();

/// ucport_settings.cpp Set(): true when `key` is one of these (then it is applied).
bool SetSetting(const std::string& key, const std::string& value);
/// ucport_settings.cpp Save(): appends the non-default keys.
void SaveSettings(std::FILE* file);

/// Present thread, every presented frame (ucport_overlay NotePresent): Discord presence,
/// the startup timing's first-present mark.
void OnPresent();

/// An achievement notice is showing (the overlay must draw this frame).
bool ToastVisible();
/// Present thread, inside the overlay's ImGui frame (imgui_mutex held).
void DrawToasts(float scale, ImFont* title_font, ImFont* text_font);

} // namespace UcExtras
