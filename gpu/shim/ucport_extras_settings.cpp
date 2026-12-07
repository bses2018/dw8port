// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port extras: the dw8port.ini keys of ucport_extras.h (no ImGui / Vulkan here: the settings
// unit test links this file with ucport_settings.cpp alone).
#include "ucport_extras.h"

#include <algorithm>
#include <cstdlib>
#include <mutex>

namespace UcExtras {

namespace {
// "Dynasty Warriors 8: Xtreme Legends Complete Edition" in Discord's list of games
// (discord.com/api/v9/applications/detectable, 2026-11-06): Discord shows its name and art.
constexpr const char* kDefaultDiscordAppId = "1124353877735657583";
std::mutex app_id_mutex;
std::string app_id; // empty: the default
} // namespace

Settings& Get() {
    static Settings settings;
    return settings;
}

std::string DiscordAppId() {
    std::scoped_lock lock{app_id_mutex};
    return app_id.empty() ? std::string(kDefaultDiscordAppId) : app_id;
}

bool SetSetting(const std::string& key, const std::string& value) {
    auto& s = Get();
    const int i = std::atoi(value.c_str());
    if (key == "achievement_toasts") {
        s.achievement_toasts = i != 0;
    } else if (key == "save_backups") {
        s.save_backups = std::clamp(i, 0, 50);
    } else if (key == "discord_presence") {
        s.discord_presence = i != 0;
    } else if (key == "discord_app_id") {
        std::scoped_lock lock{app_id_mutex};
        app_id = value.find_first_not_of("0123456789") == std::string::npos ? value : std::string();
        if (app_id == kDefaultDiscordAppId) {
            app_id.clear();
        }
    } else {
        return false;
    }
    return true;
}

void SaveSettings(std::FILE* file) {
    const auto& s = Get();
    if (s.achievement_toasts) {
        std::fprintf(file, "achievement_toasts=1\n");
    }
    if (s.save_backups > 0) {
        std::fprintf(file, "save_backups=%d\n", s.save_backups.load());
    }
    if (s.discord_presence) {
        std::fprintf(file, "discord_presence=1\n");
    }
    std::scoped_lock lock{app_id_mutex};
    if (!app_id.empty()) {
        std::fprintf(file, "discord_app_id=%s\n", app_id.c_str());
    }
}

} // namespace UcExtras
