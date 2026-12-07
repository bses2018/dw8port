// SPDX-License-Identifier: GPL-2.0-or-later
#include "ucport_passes.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "ucport_game.h"
#include "ucport_settings.h"

namespace UcPasses {

namespace {
std::mutex mutex;
std::vector<Pass> current, last;
std::vector<uint64_t> user_disabled;
// The full-screen pass that dims and softens the scene (jungle test 2026-10-10: skipped = sunlit,
// crisp foliage). Setting no_dof.
constexpr uint64_t dof_hash = 0xf614041e;
std::atomic<bool> any_user{false};
} // namespace

void EndFrame() {
    UcSettings::PollFixes();
    UcGame::Apply();
}

void Note(uint64_t hash, uint32_t width, uint32_t height, uint32_t format, uint32_t targets) {
    // The list is every pass seen in the last two seconds (frame boundaries are ambiguous: the
    // game's own display buffer is also an FXAA target), in order of first appearance.
    static auto window_start = std::chrono::steady_clock::now();
    std::scoped_lock lock{mutex};
    const auto now = std::chrono::steady_clock::now();
    if (now - window_start > std::chrono::seconds(2)) {
        last.swap(current);
        current.clear();
        window_start = now;
    }
    for (auto& pass : current) {
        if (pass.hash == hash) {
            ++pass.count;
            return;
        }
    }
    if (current.size() < 128) {
        current.push_back({hash, width, height, format, targets, 1});
    }
}

std::vector<Pass> LastFrame() {
    std::scoped_lock lock{mutex};
    return last;
}

bool Disabled(uint64_t hash) {
    if (UcSettings::Get().no_dof && hash == dof_hash) {
        return true;
    }
    return any_user.load(std::memory_order_relaxed) && UserDisabled(hash);
}

bool UserDisabled(uint64_t hash) {
    std::scoped_lock lock{mutex};
    return std::find(user_disabled.begin(), user_disabled.end(), hash) != user_disabled.end();
}

void SetUserDisabled(uint64_t hash, bool disabled) {
    std::scoped_lock lock{mutex};
    const auto it = std::find(user_disabled.begin(), user_disabled.end(), hash);
    if (disabled && it == user_disabled.end()) {
        user_disabled.push_back(hash);
    } else if (!disabled && it != user_disabled.end()) {
        user_disabled.erase(it);
    }
    any_user = !user_disabled.empty();
}

std::string UserList() {
    std::scoped_lock lock{mutex};
    std::string list;
    for (const uint64_t hash : user_disabled) {
        char text[24];
        std::snprintf(text, sizeof(text), "%s%#" PRIx64, list.empty() ? "" : ",", hash);
        list += text;
    }
    return list;
}

void SetUserList(const std::string& list) {
    std::scoped_lock lock{mutex};
    user_disabled.clear();
    for (size_t at = 0; at < list.size();) {
        size_t end = list.find(',', at);
        if (end == std::string::npos) {
            end = list.size();
        }
        const uint64_t hash = std::strtoull(list.substr(at, end - at).c_str(), nullptr, 16);
        if (hash) {
            user_disabled.push_back(hash);
        }
        at = end + 1;
    }
    any_user = !user_disabled.empty();
}

uint64_t DofHash() {
    return dof_hash;
}

float DofStrength() {
    return std::clamp(UcSettings::Get().dof_strength.load(std::memory_order_relaxed), 0, 100) /
           100.0f;
}

const char* FormatName(uint32_t format) {
    // vk::Format values of the targets the game's post-processing uses.
    switch (format) {
    case 9: return "R8";
    case 37: return "RGBA8";
    case 43: return "RGBA8 sRGB";
    case 44: return "BGRA8";
    case 83: return "RG16F";
    case 97: return "RGBA16F";
    case 100: return "R32F";
    case 13: return "R8 uint";
    default: return "other";
    }
}

} // namespace UcPasses
