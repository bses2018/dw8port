// dw8port: per-draw cost reductions of the command processing. Every
// switch is read once from the environment and is OFF by default; UC_DRAW_COST=1 turns on the
// ones marked "in the group", and a switch set to 0 stays off even then (to bisect).
#pragma once
#include <cstdlib>

namespace UcDrawCost {

inline int Switch(const char* name, int on_value) {
    const char* env = std::getenv(name);
    if (env && env[0]) {
        return std::atoi(env);
    }
    const char* all = std::getenv("UC_DRAW_COST");
    return all && all[0] == '1' ? on_value : 0;
}

/// UC_LAZY_VERTEX_RANGE=1 (in the group): a draw's index buffer is scanned for the vertices it uses
/// (Rasterizer::DrawVertexRange, VertexRangeSync) only when the vertex stream has pages waiting
/// for an upload. A stream without them is in sync whatever part is asked for, so the scan
/// (a copy of the indices and a min/max pass, per draw) bought nothing.
inline bool LazyVertexRange() {
    static const bool on = Switch("UC_LAZY_VERTEX_RANGE", 1) != 0;
    return on;
}

/// UC_PREP_SEGMENT=<draws> (1 = 96): draw preparation splits a command buffer into segments of
/// this many draws, each prepared by its own worker, and a worker skips the draws the GPU
/// command thread has already passed. Dynasty Warriors 8 submits its whole frame as two
/// command buffers (Bloodborne: 65-80), so one worker prepared ~1,700 draws in a row while the
/// GPU thread ran ahead of it. 0: whole buffers, as before.
/// NOT in the UC_DRAW_COST group: the pipelines a worker selects depend on the register state
/// it reaches a segment with, which the GPU thread cannot check (its checksum covers the
/// packets). Run it with UC_PREP_SEGMENT_VERIFY=1 first and enable it for play only when that
/// line reports 0 mismatches.
inline unsigned PrepSegment() {
    static const unsigned draws = [] {
        const char* env = std::getenv("UC_PREP_SEGMENT");
        const int value = env && env[0] ? std::atoi(env) : 0;
        return value <= 0 ? 0u : value == 1 ? 96u : value < 16 ? 16u : unsigned(value);
    }();
    return draws;
}

/// UC_PREP_POOL=1 (in the group): the command copy and per-draw slots draw preparation makes for every
/// submitted buffer are reused instead of allocated, zeroed and freed (megabytes per frame on
/// the game's submit thread, freed on the GPU command thread).
inline bool PrepPool() {
    static const bool on = Switch("UC_PREP_POOL", 1) != 0;
    return on;
}

/// UC_FAST_INDEX_SCAN=1 (in the group): the index scan of DrawVertexRange reads 8 16-bit indices at a time
/// (vk_index_range.h; identical result, tests/test_index_range.cpp).
inline bool FastIndexScan() {
    static const bool on = Switch("UC_FAST_INDEX_SCAN", 1) != 0;
    return on;
}

} // namespace UcDrawCost
