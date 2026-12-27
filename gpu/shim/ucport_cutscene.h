// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
// Not <windows.h>: its macros do not go with the files this is included in.
extern "C" __declspec(dllimport) int __stdcall ReadProcessMemory(void* process, const void* from,
                                                                 void* to, std::size_t size,
                                                                 std::size_t* got);
#endif

extern "C" void* runtime_image_base(void);
extern "C" void* runtime_patch_variable(std::uint64_t offset, std::uint64_t length);

// dw8port: cutscenes run at the PS4's 60 FPS and with the game's own field of view.
//
// In-engine scenes: the game's scene manager [0x1342e40], state +0x22468 (3 loaded, 4 start, 5
// playing, 6 paused, 7 end, 8-9 hand-over to the battle); it is only run while byte [0x1195b49] & 0xa.
// Movies: a frame was fetched from the AvPlayer in the last 250 ms.
//
// Above 60 FPS the present thread slows the emulated vblank to 60 Hz while one of them plays, and
// the game patches (tools/dw8_patches.py evcap, CAP_FLAG) switch the logic to one full 60 Hz tick a
// frame at the same time. At 60 FPS and below (the 30 FPS setting too) the rate is left as it is.
// The other way round at 30 FPS with frame generation: menus and movies have no 3D scene to make
// frames from, so the game itself runs them at 60 (no_scene, set by the presenter), and goes back
// with the first 3D picture or when the PC cannot hold 60. UC_MENU_60=0 turns it off.
// Patch files without evcap: no cap. UC_CUTSCENE_CAP=0 / UC_CUTSCENE_FOV=0 turn the parts off.
namespace UcCutscene {

inline constexpr unsigned CapFps = 60;

inline std::atomic<bool> scene_active{false};
inline std::atomic<long long> last_movie_ns{0};
inline std::atomic<bool> no_scene{false}; ///< presenter: nothing to generate frames from
inline std::atomic<bool> raised{false};   ///< the game runs at 60 instead of its lower rate

inline long long NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

inline bool Enabled(const char* name) {
    const char* env = std::getenv(name);
    return !(env && env[0] == '0');
}

/// sceAvPlayerGetVideoData(Ex) handed out a frame.
inline void NoteMovieFrame() {
    last_movie_ns.store(NowNs(), std::memory_order_relaxed);
}

inline bool MoviePlaying() {
    const long long last = last_movie_ns.load(std::memory_order_relaxed);
    return last && NowNs() - last < 250'000'000;
}

/// Copies game memory; false when it is not readable (the scene manager is freed with its stage).
inline bool Read(const void* from, void* to, std::size_t size) {
#ifdef _WIN32
    std::size_t got = 0;
    void* const this_process = reinterpret_cast<void*>(std::intptr_t(-1)); // GetCurrentProcess()
    return ReadProcessMemory(this_process, from, to, size, &got) && got == size;
#else
    std::memcpy(to, from, size);
    return true;
#endif
}

/// The scene manager's state, or 0 when no scene can be running.
inline int SceneState() {
    const auto* image = static_cast<const unsigned char*>(runtime_image_base());
    unsigned char flags = 0;
    const unsigned char* manager = nullptr;
    int state = 0;
    if (!image || !Read(image + 0x1195B49, &flags, 1) || !(flags & 0x0A) ||
        !Read(image + 0x1342E40, &manager, sizeof(manager)) || !manager ||
        !Read(manager + 0x22468, &state, sizeof(state))) {
        return 0;
    }
    return state;
}

/// The game patches' switch, or nullptr when the patch file does not have it.
inline std::atomic<std::uint32_t>* CapFlag() {
    static std::atomic<std::uint32_t>* flag = nullptr;
    static bool looked = false;
    if (!looked) {
        auto* found =
            static_cast<std::atomic<std::uint32_t>*>(runtime_patch_variable(0x112203C, 4));
        if (!found) {
            return nullptr; // the patches are not applied yet (or there are none)
        }
        looked = true;
        if (found->load(std::memory_order_relaxed) == 4) {
            flag = found;
        }
        std::printf("Cutscenes: 60 FPS cap %s\n",
                    flag ? "available" : "not in this patch file (evcap)");
    }
    return flag;
}

/// Called once per vblank by the present thread, the only caller. Returns the vblank rate to use.
inline unsigned Update(unsigned vblank_hz) {
    static const bool cap_enabled = Enabled("UC_CUTSCENE_CAP");
    static int last_state = 0;
    static const bool raise_enabled = Enabled("UC_MENU_60");
    static bool capped = false;
    const int state = SceneState();
    const bool scene = state >= 3 && state <= 9;
    const bool movie = MoviePlaying();
    scene_active.store(scene, std::memory_order_relaxed);
    if (state != last_state) {
        std::printf("Cutscenes: scene state %d -> %d\n", last_state, state);
        last_state = state;
    }
    const bool raise = raise_enabled && vblank_hz <= 45 && !scene &&
                       no_scene.load(std::memory_order_relaxed);
    const bool cap = (cap_enabled && vblank_hz > CapFps && (scene || movie)) || raise;
    if (cap != capped) {
        std::atomic<std::uint32_t>* flag = CapFlag();
        if (!flag) {
            return vblank_hz;
        }
        flag->store(cap ? 1 : 2, std::memory_order_release);
        capped = cap;
        raised.store(raise, std::memory_order_relaxed);
        if (vblank_hz < CapFps) {
            std::printf("Menus: %s\n", cap ? "no 3D scene, 60 FPS" : "3D scene, frame rate restored");
            return capped ? CapFps : vblank_hz;
        }
        std::printf("Cutscenes: %s\n", !cap    ? "over, frame rate restored"
                                       : scene ? "scene playing, 60 FPS"
                                               : "movie playing, 60 FPS");
    }
    return capped ? CapFps : vblank_hz;
}

/// The menu's field of view (1.0 = the game's), or the game's own while a scene plays.
inline float Fov(float menu) {
    static const bool enabled = Enabled("UC_CUTSCENE_FOV");
    return enabled && scene_active.load(std::memory_order_relaxed) ? 1.0f : menu;
}

} // namespace UcCutscene
