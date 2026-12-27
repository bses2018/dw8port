// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: from dw8xl-pc-port 247cfb5 / de32d35 / de41c12 (sanctuary_host.cpp there).
#include "ucport_host.h"
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#endif

namespace UcHost {
namespace {
/// -1 unset, 0 or 1 when the variable starts with that digit.
int EnvSwitch(const char* name) {
    const char* env = std::getenv(name);
    if (!env || (env[0] != '0' && env[0] != '1')) {
        return -1;
    }
    return env[0] - '0';
}
} // namespace

bool RtssRunning() {
#ifdef _WIN32
    // The shared memory RTSS publishes while it runs (what monitoring tools look for).
    if (HANDLE memory = OpenFileMappingA(FILE_MAP_READ, FALSE, "RTSSSharedMemoryV2")) {
        CloseHandle(memory);
        return true;
    }
#endif
    return false;
}

bool ReshadeLoaded() {
#ifdef _WIN32
    return GetModuleHandleW(L"ReShade64.dll") != nullptr ||
           GetModuleHandleW(L"ReShade.dll") != nullptr;
#else
    return false;
#endif
}

bool PresentQueueWanted() {
    static const bool wanted = EnvSwitch("UC_PRESENT_QUEUE") == 1;
    return wanted;
}

bool NoExclusiveFullscreen() {
    static const bool off = EnvSwitch("UC_NO_EXCLUSIVE_FULLSCREEN") == 1;
    return off;
}

bool AcquireEarly() {
    static const bool early = [] {
        const bool on = EnvSwitch("UC_ACQUIRE_EARLY") == 1;
        if (on) {
            std::printf("Swapchain: UC_ACQUIRE_EARLY: the next image is acquired right after a "
                        "present\n");
        }
        return on;
    }();
    return early;
}

bool AcquireFence() {
    static const bool fence = [] {
        // The early acquire needs the fence: it is how a pending early acquire is settled
        // before the swapchain is destroyed, and how its fence is free for the next one.
        const bool env = EnvSwitch("UC_ACQUIRE_FENCE") == 1;
        const bool on = env || AcquireEarly();
        if (on) {
            std::printf("Swapchain: acquired images are waited for on the CPU before the blit "
                        "(%s)\n",
                        env ? "UC_ACQUIRE_FENCE=1" : "implied by UC_ACQUIRE_EARLY");
        }
        return on;
    }();
    return fence;
}
} // namespace UcHost
