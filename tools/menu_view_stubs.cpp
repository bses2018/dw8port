// SPDX-License-Identifier: GPL-2.0-or-later
// Stand-ins for the parts of the port the menu asks (menu_view.cpp): default settings, a 120 Hz
// display, nothing running.
#include <atomic>
#include <cstdlib>
#include <string>
#include <SDL3/SDL.h>
#include "ucport_cheats.h"
#include "ucport_extras.h"
#include "ucport_frame_gen.h"
#include "ucport_hdr.h"
#include "ucport_passes.h"
#include "ucport_settings.h"

extern "C" bool SDLCALL SDL_PushEvent(SDL_Event*) { return true; }
namespace UcCheats {
std::atomic<int>& AuraModeSetting() { static std::atomic<int> v{1}; return v; }
std::atomic<int>& AuraColourSetting() { static std::atomic<int> v{0}; return v; }
std::atomic<bool>& Enabled(Cheat c) { static std::atomic<bool> v[CheatCount]; return v[c]; }
std::atomic<int>& Factor(Multiplier m) { static std::atomic<int> v[MultiplierCount] = {1, 1, 1}; return v[m]; }
bool HooksAvailable() { return true; }
bool InBattle() { return false; }
static const bool save = !std::getenv("NO_SAVE"); // NO_SAVE=1: as before a save is loaded
bool GetResource(Resource, int& v) { v = 1000; return save; }
void SetResource(Resource, int) {}
int OfficerTarget() { return 0; }
void SetOfficerTarget(int) {}
int LastPlayedOfficer() { return 0; }
int OfficerCount() { return 82; }
const char* OfficerName(int) { return "Zhao Yun"; }
bool GetOfficer(Officer& o) { o.level = 50; return save; }
void SetOfficerLevel(int) {}
void SetOfficerLeadership(int) {}
void SetOfficerStat(Stat, int) {}
void SetOfficerSkill(int, int) {}
void MaxAllOfficers() {}
int MountCount() { return 17; }
static int start_mount = -1;
int StartMount() { return save ? start_mount : -2; }
void SetStartMount(int k) { start_mount = k; }
const char* MountName(int k) { return k == RedHareKind ? "Red Hare" : "Horse"; }
int MountAbilityCount() { return 1; }
const char* MountAbilityName(int a) { return a < 0 ? "None" : "Dash"; }
const char* MountAbilityHelp(int) { return "An empty slot."; }
bool GetMount(int, Mount& m) { m = {200, 200, {-1, -1, -1, -1}, true}; return save; }
void SetMount(int, const Mount&) {}
void MatchHorsesToRedHare() {}
} // namespace UcCheats
namespace UcExtras {
decltype(Get()) Get() { static std::remove_reference_t<decltype(Get())> v; return v; }
} // namespace UcExtras
namespace UcSettings {
decltype(Get()) Get() {
    static std::remove_reference_t<decltype(Get())> v;
    static const bool once = [] {
        v.frame_rate = 2;
        v.dlss_supported = true;
        v.aa_mode = AaTaa;
        return true;
    }();
    (void)once;
    return v;
}
bool ResolutionNeedsRestart() { return true; }
void Save() {}
bool UpscalingAvailable() { return Get().aa_mode == AaFsr3 || Get().aa_mode == AaDlaa; }
const char* PresetName(int p) {
    static const char* const n[] = {"Native AA", "Ultra Quality", "Quality", "Balanced", "Performance", "Ultra Performance"};
    return n[p];
}
} // namespace UcSettings
namespace UcHdr {
decltype(Active()) Active() { return true; }
decltype(DisplayPeakNits()) DisplayPeakNits() { return {}; }
} // namespace UcHdr
namespace UcPasses {
void SetUserList(const std::string&) {}
std::string UserList() { return {}; }
} // namespace UcPasses
namespace UcFrameGen {
unsigned DisplayHz() { return 119; }
unsigned SessionGameHz() { return 117; }
unsigned SelectedGameHz() {
    const auto& v = UcSettings::Get();
    const int fps = UcSettings::FrameRates[v.frame_rate.load()];
    return unsigned(v.vrr && fps > 30 ? fps - UcSettings::VrrMargin : fps);
}
const char* RateProblem(unsigned hz) { return hz * 2 <= 119 + 119 / 20 + 1 ? nullptr : "too fast"; }
} // namespace UcFrameGen
