// ucport: UC_DRAW_PROFILE=1 - where a draw's CPU time goes, per phase, on the GPU command thread
// (stage A: pipeline selection, handing the draw to the pipe) and the draw recording thread
// (stage B: render state, binding, recording). Printed every 5 s as microseconds per draw and
// share of the thread's wall time.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <x86intrin.h>

namespace UcDrawProfile {

enum Phase : unsigned {
    // Stage A (GPU command thread).
    ASelect,  ///< pipeline selection: register hash, shader lookup, resource table walk
    APost,    ///< constant ring copies, register and user data snapshot into the pipe
    // Stage B (draw recording thread).
    BPacket,      ///< RunDrawPacket total (registers applied, then the draw recorded)
    BRenderState, ///< PrepareRenderState: render targets, depth
    BBind,        ///< BindResources total
    BBuffers,     ///< BindBuffers
    BTextures,    ///< BindTextures
    BBegin,       ///< BeginRendering
    BInputs,      ///< vertex and index buffers
    BRecord,      ///< descriptor push, dynamic state, draw command
    BApply,       ///< RunDrawPacket before the draw: registers, snapshots, table checks
    BPreBind,     ///< DrawRecord before the render state (frame/pass bookkeeping)
    BDescriptors, ///< pipeline->BindResources (descriptor push, push constants)
    BDynamic,     ///< UpdateDynamicState
    BCommand,     ///< pass marks, BeginRendering, the draw command, kick
    Count
};

inline const char* Name(unsigned phase) {
    static constexpr const char* names[Count] = {
        "select", "post", "packet", "render-state", "bind", "buffers", "textures",
        "begin", "inputs", "record", "apply", "pre-bind", "descriptors", "dynamic", "command"};
    return names[phase];
}

inline bool Enabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("UC_DRAW_PROFILE");
        return env && env[0] == '1';
    }();
    return enabled;
}

/// One cache line per thread side, so the two threads do not share counters.
struct alignas(64) Side {
    std::atomic<std::uint64_t> cycles[Count]{};
    std::atomic<std::uint64_t> draws{0};
};
inline Side side_a, side_b;

inline Side& SideOf(unsigned phase) {
    return phase < BPacket ? side_a : side_b;
}

struct Scope {
    unsigned phase;
    std::uint64_t start;
    explicit Scope(unsigned p) : phase{p}, start{Enabled() ? __rdtsc() : 0} {}
    ~Scope() {
        Stop();
    }
    /// Ends the phase early.
    void Stop() {
        if (start) {
            SideOf(phase).cycles[phase].fetch_add(__rdtsc() - start, std::memory_order_relaxed);
            start = 0;
        }
    }
};

/// Stage A, once per draw handed over: prints every 5 s.
inline void Tick() {
    if (!Enabled()) {
        return;
    }
    side_a.draws.fetch_add(1, std::memory_order_relaxed);
    static auto window = std::chrono::steady_clock::now();
    static std::uint64_t window_tsc = __rdtsc();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - window).count();
    if (seconds < 5.0) {
        return;
    }
    const std::uint64_t tsc = __rdtsc();
    const double tsc_per_us = double(tsc - window_tsc) / (seconds * 1e6);
    window = now;
    window_tsc = tsc;
    for (int s = 0; s < 2; ++s) {
        Side& side = s == 0 ? side_a : side_b;
        const unsigned first = s == 0 ? ASelect : BPacket, last = s == 0 ? APost : BCommand;
        const double draws = double(std::max<std::uint64_t>(side.draws.exchange(0), 1));
        char line[1024];
        int n = std::snprintf(line, sizeof(line), "Draw profile %s (%.0f draws/s):",
                              s == 0 ? "A" : "B", draws / seconds);
        for (unsigned p = first; p <= last; ++p) {
            const double us = double(side.cycles[p].exchange(0)) / tsc_per_us;
            n += std::snprintf(line + n, sizeof(line) - n, " %s %.2fus %.1f%%", Name(p),
                               us / draws, 100.0 * us / (seconds * 1e6));
        }
        std::printf("%s\n", line);
    }
}

/// Stage B, once per draw recorded.
inline void CountB() {
    if (Enabled()) {
        side_b.draws.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace UcDrawProfile
