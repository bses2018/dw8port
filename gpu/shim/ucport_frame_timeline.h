// dw8port: UC_DRAW_PROFILE=1 - the frame timeline: who waits for whom between the game's
// graphics submissions, our GPU command thread and the flip.
//
// A frame runs from the game's first sceGnmSubmit* call after a sceGnmSubmitDone to the next
// such call. Each event below is stamped where it happens; when the next frame starts, the
// stamps are turned into offsets from the frame's start and summed. Printed every 5 s (from the
// present thread, with the other frame statistics):
//
//   Frame timeline (N frames): period P ms (worst W) | game: submit calls S ms (blocked for the
//   GPU thread B ms, command copy for the preparation workers C ms), SubmitDone +D | GPU thread:
//   starts +H, last end-of-pipe label +E, done +I (flip prepare F ms) | flip: requested +R,
//   shown +X | game after 'done': G ms (worst Gw) | the game requests the flip Q ms after the
//   later of label and previous flip shown (the label was the later one in L% of frames)
//
// Dynasty Warriors 8's render thread: wait for the frame's GPU label -> sceVideoOutSubmitFlip ->
// submit the next frame -> SubmitDone -> wait for the flip event. So "requested" is at the end
// of the frame (just before the next submit) and "shown" is the previous frame's flip.
// "done" is the GPU command thread having decoded, recorded and retired everything submitted
// (the GpuIdle interrupt). G = period - I is the time in which our command processing has
// nothing left to do. Q is the decisive number: near 0 with the label last = the game waits for
// our GPU thread (per-draw savings count 1:1); near 0 with the flip last = it waits for the
// flip/pacing; large = the game's own threads are not ready (their time, not ours).
//
// Also: "Threads" - CPU time per second of the busiest threads of the process (a game thread
// near 1000 ms/s is the limit whatever we do), from a low-priority thread.
//
// Off (the default): every hook is one predictable branch on a static bool.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace UcTimeline {

enum Event : unsigned {
    SubmitEnter, ///< game thread: entry of a sceGnmSubmit* call
    SubmitDone,  ///< game thread: sceGnmSubmitDone returned
    HostWake,    ///< GPU command thread: woke up with work
    Eop,         ///< draw recording thread: an end-of-pipe event (its label/fence) processed
    HostDone,    ///< GPU command thread: submissions decoded, recorded and retired (GpuIdle)
    FlipRequest, ///< game thread: sceVideoOutSubmitFlip
    FlipShown,   ///< present thread: the flip happened (flip event sent to the game)
    VblankCount, ///< present thread: the vblank count the game's limiter polls advanced
    LabelRecorded, ///< draw recording thread: a held end-of-pipe label recorded (UC_SHARED_ORDER)
    NumEvents
};

enum Span : unsigned {
    SubmitCalls,  ///< time inside sceGnmSubmit* / sceGnmSubmitDone
    SubmitBlocked, ///< of it: blocked until the GPU command thread was idle
    PrepCopy,     ///< of it: DrawPreparation::Build (command buffer copy, per-draw slots)
    FlipPrepare,  ///< GPU command thread: Presenter::PrepareFrame for a flip (incl. tick wait)
    NumSpans
};

inline bool Enabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("UC_DRAW_PROFILE");
        return env && env[0] == '1';
    }();
    return enabled;
}

inline std::uint64_t Now() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

struct Stamp {
    std::atomic<std::uint64_t> first{0}, last{0};
};
inline Stamp stamps[NumEvents];
inline std::atomic<std::uint64_t> spans[NumSpans];
inline std::atomic<bool> frame_closed{true}; ///< a SubmitDone since the last frame start

void StartFrame(std::uint64_t now); // ucport_frame_timeline.cpp
/// Present thread: prints the window when 5 s have passed.
void MaybePrint();

inline void Mark(Event event) {
    if (!Enabled()) {
        return;
    }
    const std::uint64_t now = Now();
    if (event == SubmitEnter) {
        if (frame_closed.exchange(false, std::memory_order_acq_rel)) {
            StartFrame(now);
        }
        return;
    }
    stamps[event].last.store(now, std::memory_order_relaxed);
    std::uint64_t expected = 0;
    stamps[event].first.compare_exchange_strong(expected, now, std::memory_order_relaxed);
    if (event == SubmitDone) {
        frame_closed.store(true, std::memory_order_release);
    }
}

/// Adds the time it lives to a span.
struct Timed {
    Span span;
    std::uint64_t start;
    explicit Timed(Span s) : span{s}, start{Enabled() ? Now() : 0} {}
    ~Timed() {
        if (start) {
            spans[span].fetch_add(Now() - start, std::memory_order_relaxed);
        }
    }
};

// Counters of per-draw work the existing lines do not split (printed with the timeline).
enum Counter : unsigned {
    // Render state memo misses by cause (Rasterizer::BeginRendering).
    MemoNotRendering, ///< the render pass had been ended since the previous draw
    MemoClear,        ///< the draw clears depth/stencil
    MemoSignature,    ///< other targets, views or depth state
    MemoImageBound,   ///< a target is bound as a texture or needs a rebind
    MemoInvalid,      ///< no memo (the previous draw cleared or fed back)
    // Draws whose prepared state was not used (Rasterizer::Draw).
    PrepPending,     ///< the worker had not reached the draw
    PrepUnavailable, ///< the worker could not prepare it
    PrepChecksum,    ///< register checksum differs
    PrepRejected,    ///< ready and same registers, rejected (user data / tables differ)
    // Vertex range narrowing (Rasterizer::DrawVertexRange).
    RangeScans,   ///< index buffers scanned
    RangeIndices, ///< indices read
    RangeCycles,  ///< TSC cycles spent
    RangeSkipped, ///< scans skipped: the stream had nothing to upload (UC_LAZY_VERTEX_RANGE)
    VblankTicks,  ///< emulated vblank ticks (the game's frame limiter counts them)
    EmptyTicks,   ///< vblank ticks that had no flip request to show
    LateFlips,    ///< flips shown between ticks (Variable frame pacing)
    LimiterPolls, ///< sceVideoOutGetVblankStatus calls (many: the game's limiter waits)
    // Neighbouring draws that could be one (Rasterizer::DrawRecord): same pipeline as the draw
    // before; also the same textures; also the same vertex buffers. Blended ones counted apart.
    DrawsRecorded,
    DrawsBlended,
    SamePipeline,
    SameTextures,
    SameVertices,
    SameVerticesBlended,
    NumCounters
};
inline std::atomic<std::uint64_t> counters[NumCounters];
inline void Add(Counter counter, std::uint64_t n = 1) {
    if (Enabled()) {
        counters[counter].fetch_add(n, std::memory_order_relaxed);
    }
}

} // namespace UcTimeline
