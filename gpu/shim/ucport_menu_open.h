// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: which drop-downs of the in-game menu are open. Only the ones the player opened or
// closed are kept: menu_open_<name>=0/1 in the settings file.
#pragma once

#include <cctype>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>

namespace UcMenuOpen {

inline std::mutex lock; // the menu draws on one thread, the game's own menu may save on another
inline std::map<std::string, bool> changed;

/// "Frame rate" -> "menu_open_frame_rate".
inline std::string Key(const std::string& name) {
    std::string key = "menu_open_";
    for (const char c : name) {
        const auto u = static_cast<unsigned char>(c);
        key += std::isalnum(u) ? char(std::tolower(u)) : '_';
    }
    return key;
}

inline bool Get(const std::string& name, bool starts_open) {
    const std::scoped_lock guard{lock};
    const auto it = changed.find(Key(name));
    return it == changed.end() ? starts_open : it->second;
}

inline void Set(const std::string& name, bool open) {
    const std::scoped_lock guard{lock};
    changed[Key(name)] = open;
}

/// A line of the settings file; false when it is not one of these.
inline bool Read(const std::string& key, const std::string& value) {
    if (!key.starts_with("menu_open_")) {
        return false;
    }
    const std::scoped_lock guard{lock};
    changed[key] = value == "1";
    return true;
}

inline void Write(std::FILE* file) {
    const std::scoped_lock guard{lock};
    for (const auto& [key, open] : changed) {
        std::fprintf(file, "%s=%d\n", key.c_str(), int(open));
    }
}

} // namespace UcMenuOpen
