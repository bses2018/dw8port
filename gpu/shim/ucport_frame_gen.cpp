// SPDX-License-Identifier: GPL-2.0-or-later
#include "ucport_frame_gen.h"
#include "ucport_settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#endif

namespace UcFrameGen {

namespace {

std::atomic<void*> window{nullptr};
std::atomic<unsigned> cached_hz{0};
std::atomic<long long> cached_at_ms{-100000};

long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

unsigned QueryDisplayHz() {
    // UC_FRAME_GEN_DISPLAY_HZ=<rate>: the display rate to assume (tests).
    if (const char* env = std::getenv("UC_FRAME_GEN_DISPLAY_HZ"); env && env[0]) {
        return unsigned(std::max(0L, std::atol(env)));
    }
#ifdef _WIN32
    const HWND hwnd = static_cast<HWND>(window.load());
    const HMONITOR monitor = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                                  : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (monitor && GetMonitorInfoW(monitor, &info) &&
        EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
        mode.dmDisplayFrequency > 1) { // 0 and 1 mean "the hardware default"
        return unsigned(mode.dmDisplayFrequency);
    }
#endif
    return 0;
}

} // namespace

void SetWindow(void* native_window) {
    window = native_window;
    cached_at_ms = -100000;
}

unsigned DisplayHz() {
    const long long now = NowMs();
    if (now - cached_at_ms.load(std::memory_order_relaxed) > 2000) {
        cached_hz.store(QueryDisplayHz(), std::memory_order_relaxed);
        cached_at_ms.store(now, std::memory_order_relaxed);
    }
    return cached_hz.load(std::memory_order_relaxed);
}

unsigned SessionGameHz() {
    return UcSettings::StartupVblankHz();
}

unsigned SelectedGameHz() {
    const auto& v = UcSettings::Get();
    const int fps = UcSettings::FrameRates[v.frame_rate.load()];
    if (fps <= 0) {
        return 0;
    }
    // 30 has no VRR margin (boot.sh, the launcher): it is below most variable-refresh ranges.
    return unsigned(v.vrr && fps > 30 ? fps - UcSettings::VrrMargin : fps);
}

const char* RateProblem(unsigned game_hz) {
    static const bool any_rate = [] {
        const char* env = std::getenv("UC_FRAME_GEN_ANY_RATE");
        return env && env[0] == '1';
    }();
    const unsigned display = DisplayHz();
    if (any_rate || !display || !game_hz) {
        return nullptr; // unknown display: no rule
    }
    // A 59.94 Hz mode reports 59 and a 119.88 Hz one 119: allow 5 % and one more.
    if (game_hz * 2 <= display + display / 20 + 1) {
        return nullptr;
    }
    return "the display refreshes less than twice per game frame";
}

} // namespace UcFrameGen
