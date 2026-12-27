// dw8port (fps_audit 2026-12-21): DW8_FPS_PROBE=1 prints one line a second to the log:
//   FPS probe: 117.0 logic frames/s, battle counter +60/s (c=12345), AI pre 60 run / 57 skipped,
//              AI post 60 run / 57 skipped
// and with DW8_FPS_PROBE=<officer id> (15 = Diaochan) one more line per living AI object of that
// officer: its action id, the frames since the action began, flags and position (the Luoyang gate
// test: compare a 60 FPS run with a 117 FPS run).
// Reads only. Game layout (tools/dw8_patches.py): battle AI state
// [0x1191540] (counter +0x60f98, 200 AI objects of 0x100 at +0x25bc0: +0x40/+0x48 x/z, +0x84 unit
// index, +0x94 action, +0xc4 action start, +0xcc/+0xd4 countdowns, +0xe4 flags, bit 0 = active),
// units [0x1191580]+0xa5f20 (0x30 each, +0x20 officer id, +0x2c flags).
#include "ucport_fps_probe.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include <windows.h>
#endif

extern "C" void* runtime_patch_variable(std::uint64_t offset, std::uint64_t length);
extern "C" void* runtime_image_base(void);

namespace UcFpsProbe {
namespace {

constexpr std::uint64_t PacingFrames = 0x1122014; // FPS_DATA + 0x14: logic frames (the fps patch)
constexpr std::uint64_t AiData = 0x1122A00;       // AI_DATA: 4 x u32 (fpsx=probe)
constexpr std::uint64_t AiState = 0x1191540, UnitState = 0x1191580;

template <typename T>
T Load(const unsigned char* at) {
    T value;
    std::memcpy(&value, at, sizeof(T));
    return value;
}

// Whether [at, at + size) is committed, readable memory (the battle state comes and goes).
bool Readable(const unsigned char* at, std::size_t size) {
#ifdef _WIN32
    while (size) {
        MEMORY_BASIC_INFORMATION info;
        if (!at || !VirtualQuery(at, &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(info.Protect & 0xEE)) {
            return false;
        }
        const std::size_t span =
            static_cast<const unsigned char*>(info.BaseAddress) + info.RegionSize - at;
        if (span >= size) {
            return true;
        }
        at += span;
        size -= span;
    }
    return true;
#else
    return at != nullptr;
#endif
}

} // namespace

void Tick() {
    static const int mode = [] {
        const char* value = std::getenv("DW8_FPS_PROBE");
        return value && *value ? std::atoi(value) : 0;
    }();
    if (mode <= 0) {
        return;
    }
    static auto last = std::chrono::steady_clock::now();
    static std::uint32_t last_frames = 0, last_counter = 0, last_ai[4] = {};
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last).count();
    if (seconds < 1.0) {
        return;
    }
    last = now;
    const unsigned char* image = static_cast<const unsigned char*>(runtime_image_base());
    if (!image) {
        return;
    }
    char line[512];
    int n = std::snprintf(line, sizeof(line), "FPS probe:");
    if (const void* frames_at = runtime_patch_variable(PacingFrames, 4)) {
        const std::uint32_t frames = Load<std::uint32_t>(static_cast<const unsigned char*>(frames_at));
        n += std::snprintf(line + n, sizeof(line) - n, " %.1f logic frames/s,",
                           (frames - last_frames) / seconds);
        last_frames = frames;
    }
    const unsigned char* ai = Load<const unsigned char*>(image + AiState);
    const unsigned char* units = Load<const unsigned char*>(image + UnitState);
    const bool battle = Readable(ai, 0x60FA0) && Readable(units, 0xA5F20 + 200 * 0x30);
    if (battle) {
        const std::uint32_t counter = Load<std::uint32_t>(ai + 0x60F98);
        n += std::snprintf(line + n, sizeof(line) - n, " battle counter %+.1f/s (c=%u),",
                           double(std::int32_t(counter - last_counter)) / seconds, counter);
        last_counter = counter;
    } else {
        n += std::snprintf(line + n, sizeof(line) - n, " no battle,");
    }
    if (const void* data = runtime_patch_variable(AiData, 16)) {
        std::uint32_t v[4];
        std::memcpy(v, data, sizeof(v));
        n += std::snprintf(line + n, sizeof(line) - n,
                           " AI pre %u run / %u on step 0, AI post %u run / %u on step 0",
                           v[0] - last_ai[0], v[1] - last_ai[1], v[2] - last_ai[2], v[3] - last_ai[3]);
        std::memcpy(last_ai, v, sizeof(v));
    }
    std::printf("%s\n", line);
    if (battle && mode > 1) {
        const std::uint32_t counter = Load<std::uint32_t>(ai + 0x60F98);
        for (int k = 0; k < 200; ++k) {
            const unsigned char* o = ai + 0x25BC0 + k * 0x100;
            const std::uint32_t flags = Load<std::uint32_t>(o + 0xE4);
            const std::uint32_t unit = Load<std::uint32_t>(o + 0x84);
            if (!(flags & 1) || unit >= 200) {
                continue;
            }
            const unsigned char* u = units + 0xA5F20 + unit * 0x30;
            if (Load<std::uint32_t>(u + 0x20) != std::uint32_t(mode)) {
                continue;
            }
            std::printf("FPS probe: officer %d ai %d unit %u action 0x%x for %d frames, flags %08x "
                        "unit flags %02x, wait %u/%u, heading %.2f, pos %.0f %.0f\n",
                        mode, k, unit, Load<std::uint32_t>(o + 0x94),
                        std::int32_t(counter - Load<std::uint32_t>(o + 0xC4)), flags,
                        unsigned(u[0x2C]), Load<std::uint32_t>(o + 0xCC), Load<std::uint32_t>(o + 0xD4),
                        double(Load<float>(o + 0xD8)), double(Load<float>(o + 0x40)),
                        double(Load<float>(o + 0x48)));
        }
    }
    std::fflush(stdout);
}

} // namespace UcFpsProbe
