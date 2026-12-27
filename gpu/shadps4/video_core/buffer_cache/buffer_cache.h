// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>

#include "ucport_copy.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "common/interval_set.h"
#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/fault_manager.h"
#include "video_core/buffer_cache/range_set.h"
#include "video_core/renderer_vulkan/vk_semaphore.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {
class GraphicsPipeline;
struct SubmitInfo;
class Runtime;
class StagingBufferPool;
} // namespace Vulkan

namespace VideoCore {

class TextureCache;
class MemoryTracker;
class PageManager;

class BufferCache {
    static constexpr u64 ADDRESS_SPACE_BITS = 40;
    // ucport: arena pages are 4 GiB unless the driver's buffer size limit is lower (AMD's
    // Windows driver: 2 GiB); an arena spans up to two pages, so they shrink to half the limit.
    static constexpr u64 MAX_ARENA_PAGE_BITS = 32;
    static constexpr u64 MIN_ARENA_PAGE_BITS = 30;
    static constexpr u64 MAX_ARENA_PAGES = u64{1} << (ADDRESS_SPACE_BITS - MIN_ARENA_PAGE_BITS);
    static constexpr u64 MIN_BLOCK_SIZE = 16_KB;

public:
    /// Read-only bindings up to this size are copied into a stream buffer (ucport: public for
    /// the draw pipeline's constant ring).
    static constexpr u64 STREAM_THRESHOLD = 16_KB;

    explicit BufferCache(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
                         Vulkan::Runtime& runtime, AmdGpu::Liverpool* liverpool,
                         TextureCache& texture_cache, PageManager& tracker);
    ~BufferCache();

    /// Returns a pointer to GDS device local buffer.
    [[nodiscard]] const Buffer* GetGdsBuffer() const noexcept {
        return &gds_buffer;
    }

    /// Retrieves the device local DBA page table buffer.
    [[nodiscard]] Buffer* GetBdaPageTableBuffer() noexcept {
        return bda_pagetable_buffer.get();
    }

    /// Retrieves the fault buffer.
    [[nodiscard]] Buffer* GetFaultBuffer() noexcept {
        return fault_manager->GetFaultBuffer();
    }

    /// Retrieves the stream buffer.
    StreamBuffer& GetStreamBuffer() noexcept {
        return stream_buffer;
    }

    /// Returns minimum granularity of a sparse memory bind.
    u32 GetSparsePageShift() const noexcept {
        return block_shift;
    }

    /// Invalidates any buffer in the logical page range.
    void InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks = false);

    /// ucport: a guest write fault at `device_addr` was handled; unprotect its neighbourhood.
    void ExtendWriteFault(VAddr device_addr);

    /// Flushes any GPU modified buffer in the logical page range back to CPU memory.
    void ReadMemory(VAddr device_addr, u64 size, bool is_write = false, bool assume_locks = false);

    /// Finds a buffer for the specified region.
    /// dw8port: sync_size != 0 synchronizes (uploads, re-protects) only [sync_addr, +sync_size),
    /// inside the range, which is still the one returned (vertex buffers: the vertices a draw
    /// uses; Rasterizer::ResolveVertexBuffers).
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBuffer(VAddr device_addr, u32 size,
                                                             bool is_written,
                                                             bool is_texel_buffer = false,
                                                             VAddr sync_addr = 0,
                                                             u64 sync_size = 0);

    /// Attempts to obtain a buffer without modifying the cache contents.
    [[nodiscard]] std::pair<const Buffer*, u64> ObtainBufferForImage(VAddr device_addr, u32 size);

    /// Return true when a region is modified from the CPU
    [[nodiscard]] bool IsRegionCpuModified(VAddr addr, size_t size);

    /// dw8port (UC_LAZY_VERTEX_RANGE): whether the whole range lies inside one region shared
    /// with the GPU (UC_SHARED_BUFFERS): ObtainBuffer then returns the shared binding and
    /// synchronizes nothing. GPU command thread / draw recording thread.
    [[nodiscard]] bool IsInsideShared(VAddr addr, u64 size) {
        return has_shared.load(std::memory_order_relaxed) && InsideSharedSlow(addr, size);
    }

    /// Return true when a region is modified from the GPU
    [[nodiscard]] bool IsRegionGpuModified(VAddr addr, size_t size);
    /// ucport: whether a GPU write (a written buffer binding) covered any byte of the range
    /// (byte ranges, unlike the page-granular IsRegionGpuModified). GPU command thread.
    [[nodiscard]] bool IsGpuWritten(VAddr addr, size_t size) const {
        return gpu_modified_ranges.Intersects(addr, size);
    }

    /// ucport: writes the image that starts at `addr` (its current GPU contents, tiled as in
    /// guest memory) into the buffer of that range, before a shader copies the range as plain
    /// memory. False when no image starts there.
    bool SyncImageToBuffer(VAddr addr, u32 size);

    /// Uncharted: marks a range the GPU did not write as CPU modified, so its next use uploads
    /// it from guest memory whatever the page tracking saw (GPU copy sources, DmaData).
    /// force: also when the range is marked GPU modified (debug).
    void RefreshFromGuest(VAddr addr, size_t size, bool force = false);

    /// Processes the fault buffer.
    void ProcessFaultBuffer();

    /// Synchronizes all buffers needed for DMA.
    void SynchronizeDmaBuffers();

    /// dw8port (PinnedVertexPool): guest memory was unmapped; pinned ranges in it are released.
    void UnpinMemory(VAddr addr, u64 size);

    /// ucport (UC_SHARED_BUFFERS / UC_HOT_READBACK, buffer_cache_shared.cpp; from dw8xl-pc-port
    /// f4dfa33): runs where the guest can see a fence and at the end of a submission, on the
    /// GPU side (command thread with the draw pipe drained, or the draw recording thread):
    /// shares the ranges requested since, and records the hot ranges' readbacks. No-op (one
    /// bool) when neither feature is on.
    void ProcessShareRequests() {
        if (share_tracking) {
            ProcessShareRequestsSlow();
        }
    }

    /// ucport: the guest unmaps [device_addr, device_addr + size): shared regions there end
    /// (after the GPU work that uses them). GPU side.
    void UnmapShared(VAddr device_addr, u64 size);

    /// dw8port (UC_SHARED_ORDER): the scheduler tick of the last binding of shared memory (0:
    /// none yet): what a guest fence recorded after it has to wait for. The thread that records.
    [[nodiscard]] u64 SharedBoundTick() const noexcept {
        return shared_bound_tick;
    }
    /// dw8port (UC_SHARED_ORDER=3): the thread that records, after a draw or dispatch: shared
    /// memory bound since the last call is read by the submission that is open now (the work
    /// may have been submitted between the binding and the command).
    void CommitSharedUse() {
        if (shared_use_open) {
            NoteSharedUse();
            shared_use_open = false;
        }
    }
    /// The tick a fence recorded now waits for. A use not followed by a draw yet (buffer copies,
    /// image uploads) counts as part of the open submission.
    [[nodiscard]] u64 SharedFenceTick() {
        if (shared_use_open) {
            NoteSharedUse(); // stays open: the command may still come
        }
        return shared_bound_tick;
    }
    /// dw8port (UC_SHARED_ORDER): a shader that reaches guest memory through the BDA page
    /// table may read shared memory without a binding of its own.
    void NoteSharedUse();
    /// As NoteSharedUse, for the page table's binding: shaders only read through it (ReadConst).
    void NoteSharedTableUse();
    /// dw8port: guest memory holds the range's current contents: the GPU has not written it, or
    /// has finished writing it into memory shared with the guest. The thread that records.
    [[nodiscard]] bool GuestIsCurrent(VAddr device_addr, u64 size);
    /// True when CommitSharedUse has something to note.
    [[nodiscard]] bool SharedUseOpen() const noexcept {
        return shared_use_open;
    }
    /// dw8port (UC_SHARED_ORDER=3): the draw being recorded: its place in the command stream,
    /// counted at every packet that may order guest writes against draws (0: not known). Copies
    /// of larger ranges are reused by the draws with the same number.
    void SetLateEpoch(u64 epoch) noexcept {
        late_epoch = epoch;
    }

    /// dw8port (UC_SHARED_CHECK=1): samples read-only bindings of shared memory when they are
    /// recorded and looks again while the GPU works: was the memory rewritten before the GPU
    /// had finished the submission that reads it? Counted in the 5 s "Shared check" line.
    [[nodiscard]] bool SharedCheckOn() const noexcept {
        return shared_check_on;
    }
    /// A write to guest memory that is not the game's (fence label, DMA, WriteData). Any thread.
    void NoteSharedCheckWrite(VAddr address, u64 size) {
        if (shared_check_on) {
            SharedCheckGpuWrite(address, size);
        }
    }
    /// The shader and kind ('B' buffer, 'V' vertices, 'I' indices) of the next binding.
    void SetSharedCheckContext(u64 shader, char kind) noexcept {
        check_shader = shader;
        check_kind = kind;
    }
    /// True for the draws whose vertex range is to be worked out although it lies in shared
    /// memory (the sample then covers what the draw reads, not the whole ring).
    [[nodiscard]] bool SharedCheckWantsRange() noexcept {
        if (!shared_check_on || ++check_range_count % check_every != 0) {
            return false;
        }
        check_forced = 8;
        return true;
    }

    /// Commits pending sparse buffer memory binds. Must be called before every scheduler submit.
    void SubmitPendingArenaBinds(Vulkan::SubmitInfo& info);

private:
    struct ArenaBinds {
        const Buffer* arena;
        boost::container::small_vector<vk::SparseMemoryBind, 32> binds;
    };

    ArenaBinds* BindsForArena(const Buffer* arena) {
        auto it = std::ranges::find(pending_binds, arena, &ArenaBinds::arena);
        if (it != pending_binds.end()) {
            return std::addressof(*it);
        }
        return &pending_binds.emplace_back(arena);
    }

    const Buffer* GetArena(u64 first_block, u64 last_block);

    void EnsureResident(const Buffer* arena, u64 first_block, u64 last_block);

    void DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size);

    /// Offloaded readbacks (from GR2fork's "precise (offloaded)"): the GPU thread only records
    /// and submits a readback window's download; the faulting thread waits for it and writes
    /// it to guest memory, so readbacks do not stall the GPU thread on a full GPU wait.
    static constexpr u64 READBACK_WINDOW_SIZE = 512_KB;
    struct Readback;
    using DownloadCopies = boost::container::small_vector<vk::BufferCopy, 1>;
    /// Moves the GPU modified ranges of a span out of gpu_modified_ranges into copies from the
    /// arena. Runs on the GPU thread.
    u64 CollectDownloads(const Buffer* arena, VAddr device_addr, u64 size, DownloadCopies& copies);
    /// Downloads a request inside one readback window while the GPU thread keeps running.
    bool OffloadReadback(VAddr device_addr, u64 size, bool is_write);
    /// Records and submits the download of a readback window. Runs on the GPU thread.
    void RecordReadback(Readback& job);
    /// Writes a finished readback to guest memory and unmarks its window unless the GPU wrote
    /// to it meanwhile. Runs on the faulting thread.
    void FinishReadback(const Readback& job);
    /// True when a pending readback window overlaps the range. Requires readback_mutex.
    bool IsReadbackPending(VAddr addr, u64 size) const;
    /// Merges vetoed readback ranges back into gpu_modified_ranges. Requires readback_mutex.
    void MergeReadbackReturns();

    bool SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size, bool is_written,
                           bool is_texel_buffer);

    /// ucport: batched small copies on the copy threads (UcCopy::QueueCopy).
    static void RunGuestCopy(const UcCopy::Item& item);
    void SmallGuestCopy(const UcCopy::Item& item);

    const Buffer* UploadCopies(const Buffer* arena, std::span<vk::BufferCopy> copies,
                               size_t total_size_bytes);

    bool SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size);


    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    // ucport: texel buffer ranges known not to alias an image, per image registry generation.
    struct ImageMiss {
        VAddr address = 0;
        u32 size = 0;
        u64 generation = ~0ULL;
    };
    std::array<ImageMiss, 256> image_miss_cache{};
    Vulkan::Runtime& runtime;
    Vulkan::StagingBufferPool& staging_pool;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    TextureCache& texture_cache;
    std::unique_ptr<MemoryTracker> memory_tracker;

    StreamBuffer stream_buffer;
    Buffer gds_buffer;
    /// ucport: readbacks of windows whose last GPU write is done copy on the readback queue
    /// (UC_FAST_READBACK=1): no flush of the frame being recorded, no wait behind it.
    struct FastReadbackSlot {
        vk::CommandBuffer cmdbuf;
        vk::UniqueFence fence;
        std::atomic<bool> busy{false};
    };
    vk::UniqueCommandPool fast_pool;
    std::array<FastReadbackSlot, 8> fast_slots;
    bool fast_readback = false;
    /// dw8port (write window): UC_WRITE_WINDOW=<KiB> unprotects the
    /// aligned window around every guest write fault regardless of toggle bit 65536 (which the
    /// DW8 default mask keeps off). 0 = the Uncharted behaviour (UC_FAULT_WINDOW + the toggle).
    /// While the file `write_window_off` exists (polled every 250 ms from the fault handler)
    /// the window is off: a live A/B in one run.
    u64 write_window_bytes = 0;
    bool write_window_forced = false;
    std::string write_window_off_file;
    std::atomic<u64> write_window_poll_ms{0};
    std::atomic<bool> write_window_off{false};
    bool WriteWindowOff();
    /// ucport (UC_DIRECT_READBACK=1, with the readback queue): a guest thread reads a window
    /// whose last GPU write is done itself, on the readback queue, without a GPU thread command
    /// (those queue behind the draw recording). Needs the draw pipe idle (write ticks current).
    struct DirectSlot {
        vk::CommandBuffer cmdbuf;
        vk::UniqueFence fence;
        std::unique_ptr<Buffer> staging;
    };
    std::mutex readback_queue_mutex; ///< the readback queue and its command pools
    vk::UniqueCommandPool direct_pool;
    std::array<DirectSlot, 8> direct_slots;
    std::array<std::atomic<bool>, 8> direct_busy{};
    bool direct_readback = false;
    bool TryDirectReadback(VAddr window);

public:
    /// Set by the rasterizer: whether the draw pipe has run every queued packet.
    std::function<bool()> pipe_idle;

private:
    /// GPU command thread: records and submits the job's copies; the slot, or -1 (none free).
    int RecordFastReadback(struct Readback& job, const Buffer* arena, u64 written_tick);
    RangeSet gpu_modified_ranges;
    /// ucport: the tick of the last GPU write (written buffer binding) per readback window.
    std::unique_ptr<std::atomic<u64>[]> window_write_ticks{
        new std::atomic<u64>[1ull << (ADDRESS_SPACE_BITS - 19)]{}};

    bool readback_offload{};
    std::mutex readback_mutex;
    std::condition_variable readback_cv;
    /// Readback windows with a submitted download that the faulting thread has yet to finish.
    std::vector<VAddr> pending_readbacks;
    /// Ranges of vetoed readbacks, merged back into gpu_modified_ranges on the GPU thread.
    std::vector<std::pair<VAddr, u64>> readback_returns;

    std::unique_ptr<FaultManager> fault_manager;
    std::unique_ptr<Buffer> bda_pagetable_buffer;

    std::array<const Buffer*, MAX_ARENA_PAGES> address_space{};
    u64 arena_page_bits{MAX_ARENA_PAGE_BITS};
    u64 arena_page_size{u64{1} << MAX_ARENA_PAGE_BITS};
    u64 num_arena_pages{u64{1} << (ADDRESS_SPACE_BITS - MAX_ARENA_PAGE_BITS)};
    std::deque<Buffer> arenas;
    std::vector<ArenaBinds> pending_binds;
    Vulkan::Semaphore memory_semaphore;

    struct Backing : public Interval {
        vk::DeviceMemory memory;
        u64 offset;
        constexpr bool CanMergeWith(const Backing& other) const noexcept {
            return memory == other.memory && offset + (end - start) == other.offset;
        }
        constexpr Backing SubRange(u64 a, u64 b) const noexcept {
            return {{a, b}, memory, offset + (a - start)};
        }
    };
    IntervalList<Backing> resident_ranges;

    /// dw8port (PinnedVertexPool, UC_PINNED_POOL=1): large read-only vertex
    /// ranges the guest rewrites every frame (the particle vertex pool). Pinned pages stay
    /// writable and CPU modified (MemoryTracker::PinRegion); every read-only binding that
    /// overlaps a pinned range (any base or size) is served by a stream copy of the bytes the
    /// draw reads (ServePinned), never by the tracked path (which would upload every pinned
    /// page in range on each draw). A candidate is pinned after faulting in PIN_HITS windows at
    /// least 80 ms apart (a mesh written once at load faults in one window only); candidates
    /// and pinned ranges merge with overlapping bindings (the ring is bound from shifting bases).
    struct PinnedRange {
        VAddr base;
        u64 size;
        u64 last_hit_ms;
        u32 hits;
        bool pinned;
        /// The frame's mirror of the range in the stream buffer: its offset, and the window
        /// [mirror_lo, mirror_hi) of guest bytes copied into it so far (grows with the draws).
        u64 mirror_frame = ~0ull;
        u64 mirror_offset = 0;
        VAddr mirror_lo = 0;
        VAddr mirror_hi = 0;
    };
    static constexpr u64 PIN_MIN_SIZE = 2_MB;  ///< binding size from which a range is a candidate
    static constexpr u64 PIN_MAX_COPY = 4_MB;  ///< largest private per-draw copy (else tracked)
    static constexpr u64 PIN_MAX_RANGE = 8_MB; ///< a candidate or pinned range grows up to this
    static constexpr u64 PIN_SAME_END = 64_KB; ///< bindings of one ring end within this of each other
    static constexpr u32 PIN_HITS = 6;
    static constexpr size_t MAX_PINNED = 8;
    boost::container::small_vector<PinnedRange, 8> pinned_ranges;
    bool pinned_pool_enabled = false;
    /// True when `out` holds the binding (a stream copy of the draw's vertices).
    bool ServePinned(VAddr device_addr, u32 size, bool narrowed, VAddr sync_addr, u64 sync_size,
                     std::pair<const Buffer*, u64>& out);

    u32 arena_memory_type_index{};
    u32 block_size{};
    u32 block_shift{};
    u32 blocks_per_arena_page{};
    u32 blocks_per_arena_page_shift{};

    // ---- ucport: shared guest memory and hot buffer readbacks (buffer_cache_shared.cpp), from
    // dw8xl-pc-port f4dfa33 (SANCTUARY_SHARED_BUFFERS / hot buffer readbacks), adapted to this
    // tree's offloaded readbacks and two-stage draw pipe.
    //
    // UC_SHARED_BUFFERS=1: GPU-written buffer bindings the CPU keeps writing (the Chang Shan
    // fire's particle buffers) become "shared regions": their blocks are guest memory imported
    // for the GPU (VK_EXT_external_memory_host, through the untracked second view of guest
    // memory), as the PS4's unified memory. Bindings inside a region use that buffer and the BDA
    // page table points there; the pages stay unprotected (CPU modified), so CPU writes neither
    // fault nor wait and nothing is uploaded or downloaded. Ordering is the game's own (its
    // fences), as on the PS4. A binding over a region's edge makes the region grow over it, or
    // ends it (back to the arena). UC_SHARED_BUFFERS=2 also shares large read-only vertex
    // ranges whose memory keeps taking write faults (the 2.6 MB particle vertex ring).
    struct SharedRegion {
        VAddr end{};
        std::unique_ptr<Buffer> buffer;
        bool gpu_written{}; ///< a GPU-written binding used it (see IsRegionGpuModified)
        u8* host{};         ///< the imported address (checked at fence points: CheckSharedBacking)
    };
    struct NotedWrite {
        u64 size{};
        u32 hits{}; ///< CPU writes (with UC_SHARED_READS=1: and reads) that hit it while GPU modified
    };
    struct ShareRequest {
        VAddr address{};
        u64 size{};
        bool vertex{};
    };
    /// UC_HOT_READBACK=1 (the reference's fallback): a GPU-written binding the CPU keeps writing
    /// that is not shared is "hot" for 5 s after each such write; whenever a shader wrote it
    /// again, the next fence point records its readback (one flush for all of them) and a
    /// helper thread publishes it: the CPU's write then finds the pages already read back, or
    /// waits for that copy only.
    struct HotRange {
        u64 size{};
        u64 until_ms{};
        bool written{};
    };
    struct VertexCandidate {
        VAddr begin{};
        VAddr end{};
        u64 last_hit_ms{};
        u32 hits{};
    };
    struct RefusedRange {
        VAddr begin{};
        VAddr end{};
        u64 until_ms{};
    };
    int shared_mode = 0;         ///< UC_SHARED_BUFFERS: 0 off, 1 GPU-written buffers, 2 + vertex rings
    int shared_sync = 0;         ///< UC_SHARED_SYNC: 0 none, 1 flush, 2 finish at fence points
    bool hot_readbacks = false;  ///< UC_HOT_READBACK=1
    bool shared_reads = false;   ///< UC_SHARED_READS=1: CPU reads of GPU data count as hits too
    bool share_tracking = false; ///< shared_mode != 0 || hot_readbacks
    u32 share_hits = 3;          ///< UC_SHARED_HITS: CPU writes on a GPU-written binding before sharing
    u64 shared_max_bytes = 32_MB;  ///< UC_SHARED_MAX_MB: a region grows up to this
    u64 shared_vertex_min = 2_MB;  ///< UC_SHARED_VERTEX_KB: binding size of a vertex candidate
    /// UC_FAULT_DOWNLOAD_KB (their SANCTUARY_FAULT_DOWNLOAD_KB): when set, guest write faults on
    /// GPU-modified pages take the GPU thread's download with this window instead of the
    /// offloaded 512 KiB one (one wide download instead of a readback per buffer). 0: unset.
    u64 fault_download_bytes = 0;

    std::mutex hot_mutex; ///< recent_gpu_writes, share_requests, hot_ranges
    std::map<VAddr, NotedWrite> recent_gpu_writes; ///< GPU-written bindings (<= 4 MiB), by start
    std::array<ShareRequest, 64> share_requests{};
    u32 num_share_requests = 0;
    std::atomic<bool> has_share_requests{false};
    std::map<VAddr, HotRange> hot_ranges;
    std::atomic<bool> has_hot_ranges{false};

    std::mutex shared_mutex; ///< shared_regions, share_refused
    std::map<VAddr, SharedRegion> shared_regions; ///< by start, block-aligned
    std::vector<RefusedRange> share_refused;      ///< ranges not to share again for a while
    std::atomic<bool> has_shared{false};
    std::atomic<bool> has_shared_gpu{false}; ///< a region with gpu_written exists
    std::atomic<VAddr> shared_lo{~VAddr{0}}; ///< bounds of all regions (fast rejection)
    std::atomic<VAddr> shared_hi{0};
    u64 shared_bytes = 0;
    bool shared_bound = false; ///< a binding used a region since the last sync (UC_SHARED_SYNC)
    // dw8port (UC_SHARED_ORDER=3): GPU writes to shared memory that may still have to run, and
    // this submission's copies of larger ranges read after the scene.
    struct PendingSharedWrite {
        VAddr begin, end;
        u64 tick;
    };
    struct LateCopy {
        VAddr address;
        u64 size, offset, epoch, tick;
    };
    static constexpr u64 LATE_COPY_MAX = 512_KB;    ///< largest range copied after the scene
    static constexpr u64 LATE_COPY_BUDGET = 4_MB;   ///< copies of ranges over 16 KB per submission
    void NotePendingSharedWrite(VAddr begin, VAddr end);
    bool SharedWritePending(VAddr begin, VAddr end);
    std::optional<std::pair<const Buffer*, u64>> LateSharedCopy(VAddr device_addr, u32 size,
                                                                bool is_texel_buffer);
    std::vector<PendingSharedWrite> pending_shared_writes;
    std::vector<LateCopy> late_copies;
    u64 late_epoch = 0, late_copy_tick = 0, late_copy_bytes = 0;
    bool shared_use_open = false; ///< dw8port: bound, its command not known to be recorded
    u64 shared_bound_tick = 0; ///< dw8port (UC_SHARED_ORDER): see SharedBoundTick()
    const u8* shared_bound_host = nullptr; ///< host address of the last shared binding
    // dw8port (UC_SHARED_CHECK)
    struct SharedCheck;
    std::shared_ptr<SharedCheck> shared_check;
    bool shared_check_on = false;
    u32 check_every = 4;       ///< UC_SHARED_CHECK_EVERY: one binding in this many is sampled
    u32 check_count = 0;
    u32 check_range_count = 0;
    u32 check_forced = 0;      ///< narrowed vertex bindings to sample next
    u64 check_shader = 0;
    char check_kind = '?';
    void SharedCheckSample(VAddr device_addr, u32 size, VAddr sync_addr, u64 sync_size);
    void SharedCheckGpuWrite(VAddr device_addr, u64 size);
    void PrintSharedCheck();
    boost::container::small_vector<VertexCandidate, 16> vertex_candidates;

    struct ShareStats {
        u64 bindings = 0, written = 0, requests_hot = 0, requests_vertex = 0, made = 0,
            refused = 0, dropped = 0, readbacks = 0, readback_bytes = 0, syncs = 0;
        u64 printed_ms = 0;
        u64 last_bindings = 0, last_written = 0, last_readbacks = 0, last_readback_bytes = 0;
        u64 last_write_hits = 0, last_read_hits = 0, last_requests = 0;
        u32 refusal_prints = 0;
        // dw8port (UC_SHARED_ORDER): the fence hold's counters at the last print
        u64 last_held = 0, last_inline = 0, last_hold_ns = 0, last_timeouts = 0, last_lost = 0,
            last_flushes = 0, last_drains = 0;
    } share_stats;
    /// Guest accesses that hit GPU data inside a noted GPU-written binding (any thread): writes
    /// (what sharing is requested from) and reads (never shared from by default: the 5 s line
    /// shows how many readbacks mode 1 leaves).
    std::atomic<u64> share_write_hits{0};
    std::atomic<u64> share_read_hits{0};

    void InitSharedBuffers();
    void ProcessShareRequestsSlow();
    void NoteGpuWrite(VAddr address, u64 size);
    /// A guest thread wrote or read `address` while its page held GPU data (any thread).
    void NoteHotCpuAccess(VAddr address, u64 size, bool is_write);
    bool InsideSharedSlow(VAddr device_addr, u64 size);
    /// dw8port (UC_SHARED_RANGE_HITS=1): a guest write that hit GPU data
    /// counts for every GPU-written binding in the written range, not only for those on its
    /// first page (the guest copy hook reports whole memcpy ranges).
    bool share_range_hits = false;
    /// Ends the regions whose guest range no longer maps the imported storage (a fixed mapping
    /// placed over a live one changes it without an unmap notification).
    void CheckSharedBacking();
    void NoteVertexBinding(VAddr device_addr, u64 size);
    void QueueShareRequest(VAddr address, u64 size, bool vertex); ///< requires hot_mutex
    std::optional<std::pair<const Buffer*, u64>> SharedBinding(VAddr device_addr, u64 size,
                                                               bool is_written);
    bool OverlapsShared(VAddr device_addr, u64 size, bool gpu_written_only = false);
    /// A read-only texel binding there takes an image's contents (SynchronizeMemoryFromImage).
    bool SharedRangeIsImage(VAddr device_addr, u32 size);
    bool MakeShared(VAddr device_addr, u64 size, bool gpu_written);
    void DropShared(VAddr start, VAddr end, bool refuse);
    void UpdateSharedBounds(); ///< requires shared_mutex
    void DownloadForShare(const Buffer* arena, VAddr start, u64 size);
    void WriteBdaEntries(VAddr start, VAddr end, const Buffer* shared);
    /// SynchronizeMemory of a resident range, leaving the shared regions out.
    void SynchronizeOutsideShared(const Buffer* arena, VAddr device_addr, u64 size);
    void RecordHotReadbacks();
    void PrintShareStats();

    std::mutex hot_jobs_mutex;
    std::condition_variable_any hot_jobs_cv;
    std::deque<std::unique_ptr<Readback>> hot_jobs;
    std::jthread hot_thread; ///< last member: stops and joins first
};

} // namespace VideoCore
