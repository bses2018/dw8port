// ucport: optimizations that can be switched off while the game runs (UC_TOGGLE_FILE,
// see runtime_memory.c), to find which one changes rendering without restarting.
#pragma once
#include <atomic>
#include <csetjmp>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
// ucport (Windows): no signals. The loader's exception handler resumes the faulting thread
// in uc_longjmp (src/compat_win.c: no unwinding through the faulting frames).
typedef unsigned long long sigjmp_buf[32];
extern "C" __attribute__((returns_twice)) int uc_setjmp(sigjmp_buf buffer);
#define sigsetjmp(buffer, save) uc_setjmp(buffer)
#endif

extern "C" std::uint64_t runtime_disabled_optimizations;
/// Recovery point for speculative guest memory reads on this thread (runtime_memory.c).
extern "C" __thread sigjmp_buf* runtime_fault_recover;

namespace UcToggle {
/// UC_PAGE_FIX=1 (flicker): uploads never overwrite GPU-written bytes with the stale guest copy,
/// and a page holding GPU data stays inaccessible until it is downloaded, even when the CPU
/// modified the rest of it (a guest write then faults and downloads first).
inline bool PageFix() {
    static const bool enabled = [] {
        const char* env = std::getenv("UC_PAGE_FIX");
        return env && env[0] == '1';
    }();
    return enabled;
}

enum : std::uint64_t {
    RegionCache = 1,
    FetchShaderCache = 2,
    PageTrackingEarlyExit = 4,
    PendingPollLimit = 8,
    ThreadedRecording = 16,
    ImageDescCache = 32,
    LockFreeUploadCheck = 64,
    FindImageCache = 128,
    DeferredUploads = 256,
    AccessMemo = 512,
    TextureBindingMemo = 1024,
    CoarseReadTracking = 2048,
    PreparedResources = 4096,
    DrawPreparation = 8192,
    DeferredStreamCopies = 16384,
    HotPages = 32768,
    FaultWindow = 65536,
    ParallelCopies = 131072,
    AsyncFences = 262144,
    PoolSmallCopies = 524288,
    /// The resource table walker on the GPU command thread does not wait for readbacks of
    /// GPU-written values: it reads the CPU copy, and the draw patches the GPU's value into the
    /// constant ring copy of its tables (ucport_walker_patch.h).
    WalkerGpuPatch = 1ull << 20,
    /// dw8port: large per-vertex streams synchronize only the vertices a draw uses
    /// (Rasterizer::DrawVertexRange); off: the whole bound range, as before.
    VertexRangeSync = 1ull << 21,
    /// dw8port: large read-only vertex ranges in recently faulted memory are uploaded per draw
    /// (the used vertices only) and never re-protected (BufferCache::ObtainBuffer): the fire's
    /// particle pool stops faulting on every page every frame. Needs VertexRangeSync.
    StreamingVertexRanges = 1ull << 22,
    /// dw8port (UC_PINNED_POOL=1): the particle vertex pool's pages stay
    /// writable and CPU modified and its draws copy their vertices into the stream buffer
    /// (BufferCache::ServePinned). Bit set: off (pinned pages return to the tracked path).
    PinnedVertexPool = 1ull << 31,
    /// dw8port (UC_SHARED_ORDER): bit set = the fence hold is off while the game runs (live
    /// before/after). All 64 bits are taken: this shares bit 31 with the pinned pool, which
    /// only reads it when UC_PINNED_POOL=1 (an old experiment, never on by default).
    SharedOrderOff = 1ull << 31,
    RecordPrefetch = 1ull << 32,
    TextureViewMemo = 1ull << 33,
    TextureBindHelper = 1ull << 34,
    EarlyDrawInputs = 1ull << 35,
    ConstantRing = 1ull << 36,
    DrawPipeline = 1ull << 37,
    PipelinedTasks = 1ull << 38,
    PendingFenceWaits = 1ull << 39,
    PipelinedDispatch = 1ull << 40,
    RecorderFences = 1ull << 41,
    PipelinedMemoryWrites = 1ull << 42,
    MultiCopyShader = 1ull << 43,
    RenderStateMemo = 1ull << 44,
    TextureSetMemo = 1ull << 45,
    PipelinedIndirectDraws = 1ull << 46,
    SceneAttachmentsOnly = 1ull << 47,
    SampleSceneProxies = 1ull << 48,
    OrderedGuestWrites = 1ull << 49,
    SceneHalfRes = 1ull << 50, ///< live scaling also reduces the 960x540 post targets
    UpdateImageFastPath = 1u << 30,
    // TAA A/B in one run: optional techniques, off by default (no measured gain, 2026-10-02).
    TaaTonemapBlend = 1ull << 51,
    TaaClip = 1ull << 52,
    TaaVariance = 1ull << 53,
    TaaFilter = 1ull << 54,
    // On by default (bit set: off): history of a thin feature this jitter phase missed is kept
    // when nothing moves. Static-camera flicker of railings/window bars p99.9 -45% (2026-10-03).
    TaaKeepNearerHistory = 1ull << 55,
    /// Async compute queues stall the draw pipe only for packets that touch memory or fences;
    /// register writes and dispatches go through the pipe (dispatches snapshot their registers).
    PipelinedAsyncCompute = 1ull << 56,
    SceneMipBias = 1ull << 57, ///< negative LOD bias of G-buffer samplers at reduced scene sizes
    /// Uncharted: GPU copy (DmaData) sources trust the page tracking; off = re-read from guest.
    TrustCopySources = 1ull << 58,
    /// With TrustCopySources off: GPU-written sources keep their GPU data; off = refreshed too.
    CopySourceGpuData = 1ull << 59,
    /// Uncharted: resource tables walked again on the recording thread (stale DMA constants).
    RewalkTables = 1ull << 60,
    /// Hair investigation (debug, bit set = muted): highlight colours / ambient of hair draws.
    HairSpecular = 1ull << 61,
    /// dw8port: bit set = empty stream-out jobs and their draws of no vertices run as before
    /// (live before/after). Shares bit 61 with the hair debug, which needs UC_HAIR_DEBUG=1.
    EmptyStreamOutOff = 1ull << 61,
    HairAmbient = 1ull << 62,
    /// dw8port (UC_LATE_VBLANK): bit set = late flips do not count as vblanks (live
    /// before/after). Shares bit 62 with the hair debug, which needs UC_HAIR_DEBUG=1.
    LateVblankOff = 1ull << 62,
    HairKeyLight = 1ull << 63, ///< key light colour (words 148-150)
    /// dw8port (UC_SHARED_ORDER=3): bit set = no copies of shared ranges after the scene (live
    /// before/after). Shares bit 63 with the hair debug, which needs UC_HAIR_DEBUG=1.
    LateCopiesOff = 1ull << 63,
    /// dw8port: bit set = the pass ends after every heat haze draw, as before (live before/after).
    /// Shares bit 28 with the frame generation HUD test.
    HazePassOff = 1ull << 28,
    // Bits 20-29 are used as raw debug toggles by the camera/object motion and the upscaler.
};
inline bool Disabled(std::uint64_t bit) {
    return (__atomic_load_n(&runtime_disabled_optimizations, __ATOMIC_RELAXED) & bit) != 0;
}
} // namespace UcToggle

/// dw8port (UC_SHARED_ORDER): guest fences wait for the GPU when memory shared with it
/// (UC_SHARED_BUFFERS) was bound before them (Vulkan::FenceHoldQueue).
///   0  off: a fence is written when it is recorded (fire effects can flash white).
///   1  a fence waits for the work submitted to the GPU before it (no extra submissions).
///   2  a fence waits for the GPU to finish the shared-memory work recorded before it, and
///      recorded work is submitted every SplitDraws() draws so that this wait stays short.
///   3  as 2, but a fence waits only for the submission with the last recorded command that uses
///      shared memory (BufferCache::SharedFenceTick), not for the passes after it (upscaler,
///      post, HUD from private copies): the game goes on while the GPU finishes those. The default.
namespace UcSharedOrder {
inline int EnvMode() {
    static const int mode = [] {
        const char* env = std::getenv("UC_SHARED_ORDER");
        const long value = env && env[0] ? std::strtol(env, nullptr, 10) : 3;
        return static_cast<int>(value < 0 ? 0 : value > 3 ? 3 : value);
    }();
    return mode;
}
inline int Mode() {
    if (UcToggle::Disabled(UcToggle::SharedOrderOff)) {
        return 0;
    }
    const int mode = EnvMode();
    return mode;
}
/// UC_SHARED_ORDER_SPLIT: draws per submission in mode 2 (50..100000; default 250).
inline unsigned SplitDraws() {
    static const unsigned draws = [] {
        const char* env = std::getenv("UC_SHARED_ORDER_SPLIT");
        const long value = env && env[0] ? std::strtol(env, nullptr, 10) : 250;
        return static_cast<unsigned>(value < 50 ? 50 : value > 100000 ? 100000 : value);
    }();
    return draws;
}
/// UC_SHARED_ORDER_TIMEOUT_MS: a held fence is written after this long whatever the GPU did
/// (10..2000; default 100).
inline unsigned long long TimeoutNs() {
    static const unsigned long long ns = [] {
        const char* env = std::getenv("UC_SHARED_ORDER_TIMEOUT_MS");
        const long value = env && env[0] ? std::strtol(env, nullptr, 10) : 100;
        return static_cast<unsigned long long>(value < 10 ? 10 : value > 2000 ? 2000 : value) *
               1000000ull;
    }();
    return ns;
}
/// UC_SHARED_ORDER_IDLE=0: GPU idle is signalled without waiting for held fences.
inline bool IdleDrain() {
    static const bool drain = [] {
        const char* env = std::getenv("UC_SHARED_ORDER_IDLE");
        return !(env && env[0] == '0');
    }();
    return drain;
}
/// Shared regions exist (set by the buffer cache): mode 2 splits submissions only then.
inline std::atomic<bool> regions{false};
/// Mode 3, the recording thread: the scene's draws were submitted on their own before the
/// upscaler (TemporalUpscaler::OnDispatch), so a fence after them does not wait for the upscaler
/// and the HUD, unless those use shared memory: small ranges are copied from then on
/// (BufferCache::ObtainBuffer), as they were before sharing. Ends with the next scene.
inline bool scene_submitted = false;
/// Per 5 s: scenes submitted, late ranges copied, late ranges still shared and the largest.
inline std::atomic<std::uint64_t> scene_submits{0}, late_copied{0}, late_shared{0},
    late_shared_max{0};
/// Why late ranges stayed shared: written by the draw, a GPU write to them still to finish, or
/// larger than a copy may be. And submissions made after such a use (at most two per scene).
inline std::atomic<std::uint64_t> late_written{0}, late_pending{0}, late_big{0}, late_flushes{0};
/// Of late_pending: marked GPU-written by the page tracking / owned by an image. And draws after
/// the scene whose shader reads guest memory through the page table (no copy can replace that).
inline std::atomic<std::uint64_t> late_tracked{0}, late_image{0}, late_table{0};
inline unsigned scene_late_flushes = 0; ///< recording thread
/// UC_LATE_COPIES=1: draws after the scene get copies of shared ranges (default off: no gain
/// was measured).
inline bool LateCopies() {
    static const bool on = [] {
        const char* env = std::getenv("UC_LATE_COPIES");
        return env && env[0] == '1';
    }();
    return on && !UcToggle::Disabled(UcToggle::LateCopiesOff);
}
} // namespace UcSharedOrder

namespace UcStats {
/// Guest writes caught by page protection, and pages currently left unprotected as hot.
inline std::atomic<std::uint64_t> tracker_faults{0};
/// Draws whose resource tables were walked again on the recording thread and differed.
inline std::atomic<std::uint64_t> rewalked_tables{0};
/// GPU-written table words the walker left to a GPU-side patch (ucport_walker_patch.h).
inline std::atomic<std::uint64_t> walker_patches{0};
inline std::atomic<std::int64_t> hot_pages{0};
/// Stall diagnostics (UC_FRAME_STATS): per-frame deltas printed for frames over 40 ms.
inline std::atomic<std::uint64_t> images_registered{0};
inline std::atomic<std::uint64_t> image_upload_bytes{0};
inline std::atomic<std::uint64_t> buffer_upload_bytes{0};
inline std::atomic<int> gpu_thread_clock{-1}; ///< clockid_t of the GPU command thread
inline std::atomic<std::uint64_t> draws{0}, dispatches{0}, submissions{0};
/// Frames the GPU command thread has started (display pass), for per-frame diagnostics.
inline std::atomic<std::uint64_t> gpu_frames{0};
/// Wall time spent in operations suspected of stalls (ns, all threads).
inline std::atomic<std::uint64_t> t_resident{0}, t_protect{0}, t_image_create{0}, t_refresh{0},
    t_staging{0}, t_host_wait{0}, t_copy{0}, copy_bytes{0}, t_read_faults{0}, read_faults{0},
    t_write_faults{0}, t_copy_cpu{0}, copy_sys_us{0}, copy_minflt{0};
/// Read faults (readbacks) of the GPU command thread: count and wall time (ns).
inline std::atomic<std::uint64_t> read_faults_cmd{0}, t_read_faults_cmd{0};
/// dw8port: UC_READBACK_LOG=2 samples (every 200th read fault): stored by the fault handler,
/// printed with the frame stats (printing on the faulting thread crashed a guest thread with a
/// small stack).
struct ReadbackSample {
    std::uint64_t addr, rip;
    std::uint8_t code[8];
    char tag;
};
inline ReadbackSample readback_samples[64];
/// dw8port diagnostics: what the current thread's write fault touched (bits: 1 an image's pages,
/// 2 GPU-modified buffer pages (read back first), 4 CPU-tracked buffer pages).
inline thread_local std::uint8_t fault_touch = 0;
/// dw8port: vertex range counters (frame stats "Vertex ranges"): draws whose large vertex streams
/// were narrowed to the used vertices, whose range was unknown (by reason: 0 no fetch shader or
/// count, 1 index buffer too big or GPU-modified, 2 index read failed), and streamed uploads.
inline std::atomic<std::uint64_t> vertex_ranges_narrowed{0}, streaming_uploads{0},
    streaming_bytes{0};
inline std::atomic<std::uint64_t> vertex_range_unknown[3]{};
/// dw8port (UC_PINNED_POOL, frame stats "Pinned pool"): pinned ranges and pages, draws served by
/// a stream copy (count, bytes), pinned bindings without a used range (tracked upload), pinned
/// pages a tracked upload copied, and pinned pages marked CPU modified again (fault, copy hook).
inline std::atomic<std::uint64_t> pinned_ranges{0}, pinned_pages{0}, pinned_copies{0},
    pinned_copy_bytes{0}, pinned_full_uploads{0}, pinned_upload_pages{0}, pinned_invalidations{0};
/// dw8port: set while the write-fault handler runs on this thread; pages marked CPU modified
/// outside it (the guest copy hook, readback write-backs) are counted in "write faults/s" too
/// but cost no protection fault: `marks_without_fault` tells them apart (frame stats).
inline thread_local bool in_write_fault = false;
inline std::atomic<std::uint64_t> marks_without_fault{0};
/// dw8port: guest flips performed (videoout Flip): the frame key of the pinned pool's mirrors.
inline std::atomic<std::uint64_t> guest_flips{0};
/// dw8port (write window, UC_WRITE_WINDOW; frame stats "Write window"): windows opened by a
/// guest write fault, pages unprotected ahead of the writer, window pages an upload re-protected
/// (and those re-protected within 2 ms of the window opening: the uploads interleave with the
/// writer), and faults on pages that a window had opened and an upload re-protected (the window
/// was undone: each is a fault the window should have saved).
inline std::atomic<std::uint64_t> write_window_opens{0}, write_window_pages{0},
    write_window_reprotected{0}, write_window_early{0}, write_window_refaults{0};
/// dw8port (pinned pool): mirrors started (one per pinned range per frame) and per-draw private
/// copies (bindings that only partly overlap a pinned range).
inline std::atomic<std::uint64_t> pinned_mirrors{0}, pinned_private{0};
inline std::atomic<std::uint32_t> readback_sample_count{0};
/// Offloaded readbacks by the state of their window's last GPU write (buffer bindings): done on
/// the GPU already, submitted and running, in the command buffer being recorded, or unknown.
inline std::atomic<std::uint64_t> readback_done{0}, readback_running{0}, readback_recording{0},
    readback_unknown{0}, readback_fast{0}, download_fast{0}, download_drain{0},
    t_fast_wait{0}, ///< ns waiting on readback queue copies
    readback_direct{0}, ///< guest readbacks done on their own thread (UC_DIRECT_READBACK)
    /// UC_PAGE_FIX diagnostics: GPU-written bytes left out of uploads (stale guest copies), and
    /// pages marked CPU modified while GPU modified (both bits: the page was fully accessible).
    upload_gpu_bytes_skipped{0}, cpu_gpu_both_pages{0},
    depth_equal_draws{0}, ///< draws with an EQUAL depth test (UC_DEPTH_EQUAL diagnostic)
    /// Submission lag: time from the game's graphics submit to the GPU command thread starting
    /// on it (the window in which the game may overwrite data the draws reference).
    submit_lag_ns{0}, submit_lag_max_ns{0}, submit_lag_count{0},
    early_tables{0}, ///< draws that adopted a preparation worker's earlier table walk
    /// DmaData copies with a memory source: CPU data, GPU-written bytes, or only page-marked GPU
    /// (the bytes themselves were not written by the GPU: another write on the page marked it).
    dma_src_cpu{0}, dma_src_gpu{0}, dma_src_page_only{0}, dma_src_image{0},
    patch_batches{0}, ///< walker patch batches applied (each ends a render pass)
    /// GPU-written words the table walker met: in a resource descriptor, or plain data.
    walker_gpu_sharp_words{0}, walker_gpu_data_words{0},
    walker_dma_words{0}; ///< GPU-written data words left to the shader (UC_DMA_TABLES)
/// Diagnostics are collected only with UC_FRAME_STATS=1.
inline const bool enabled = [] {
    const char* env = std::getenv("UC_FRAME_STATS");
    return env && env[0] == '1';
}();
struct Timer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start =
        enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ~Timer() {
        if (!enabled) {
            return;
        }
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count(),
                        std::memory_order_relaxed);
    }
};
/// Wall time the GPU command thread waited for guest submissions (ns).
inline std::atomic<std::uint64_t> gpu_idle_ns{0};
/// Draws recorded into the reduced scene targets, and draws after the scene started.
inline std::atomic<std::uint64_t> reduced_draws{0}, scene_draws{0};
/// Wall time spent blocked in the scheduler (ns): waiting for the recording thread to drain,
/// for host copies before a submission or fence, and for GPU ticks.
inline std::atomic<std::uint64_t> sync_recording_ns{0}, host_copies_wait_ns{0}, tick_wait_ns{0},
    copy_threads_wait_ns{0}, host_copy_waits{0};
struct WaitTimer {
    std::atomic<std::uint64_t>& total;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~WaitTimer() {
        total.fetch_add(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start).count(),
                        std::memory_order_relaxed);
    }
};
/// GPU thread rusage, refreshed after each graphics submission.
inline std::atomic<std::uint64_t> gpu_sys_us{0}, gpu_user_us{0}, gpu_invol_switches{0},
    gpu_vol_switches{0}, gpu_minor_faults{0};
/// Protection faults (signals) taken by the GPU thread itself.
inline std::atomic<std::uint64_t> gpu_signal_faults{0};
/// Protection changes: calls and pages, those removing write access (TLB shootdowns) apart.
inline std::atomic<std::uint64_t> protect_calls{0}, protect_pages{0}, protect_revoke_calls{0},
    protect_revoke_pages{0};
} // namespace UcStats
