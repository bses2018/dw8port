// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// ucport: from dw8xl-pc-port f4dfa33 ("Shared guest memory", SANCTUARY_SHARED_BUFFERS, and its
// fallback "hot buffer readbacks"; github.com/worrycloud23/dw8xl-pc-port, GPL-2.0), adapted to
// this tree. SharedBinding, MakeShared, DropShared, WriteBdaEntries and the request bookkeeping
// follow the reference; what differs, and why:
//  - Requests are raised in ReadMemory for every guest write that hit GPU data: here those
//    writes are served by the offloaded readbacks and never reach the reference's hook (the
//    GPU thread's synchronous download). Reads that hit GPU data are counted for the log, and
//    count as hits only with UC_SHARED_READS=1 (sharing a buffer the CPU reads back removes the
//    wait for the GPU that made the read correct).
//  - Regions are checked at every fence point against the guest mapping (CheckSharedBacking):
//    place() with MAP_FIXED replaces a live mapping without an unmap notification.
//  - UC_SHARED_BUFFERS=2 adds a second request source: large read-only vertex ranges whose
//    memory keeps taking write faults. Our fire cost is mostly the 2.6 MB particle vertex ring
//    (21-37k write faults/s): CPU-written, bound read-only, so it never is a "GPU-written
//    binding the CPU writes" and the reference's rule shares it only if a region grows over it.
//  - BufferCache::IsRegionGpuModified answers true inside a shared region the GPU writes, so the
//    callers' CPU shortcuts (stage A constant ring, CPU fills/copies) cannot read that memory
//    ahead of GPU work that is recorded but has not run.
//  - Import checks: minImportedHostPointerAlignment for the pointer and the size.
//  - A region dropped because a binding crossed it is not shared again for RefuseMs (the
//    reference refuses its start address for good, and can re-share and drop the same memory
//    again and again from another start); an unmapped region is not refused at all.
//  - Hot readbacks use this tree's offloaded readback jobs (RecordReadback / FinishReadback,
//    pending windows and the GPU-write veto): the reference's deferred texture readback queue
//    does not exist here.
// Threads: everything here runs on the GPU side (the command thread with the draw pipe drained,
// or the draw recording thread; never both at once) except NoteHotCpuWrite (any guest thread),
// OverlapsShared (also stage A while stage B records) and the hot readback helper thread.

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "core/memory.h"
#include "ucport_toggles.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/buffer_cache_readback.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace VideoCore {

namespace {
/// GPU-written bindings up to this size are remembered (the reference's limit).
constexpr u64 MaxNotedWrite = 4_MB;
constexpr size_t MaxNotedWrites = 8192;
/// A hot range stays hot this long after a CPU write that hit GPU data (the reference's 5 s).
constexpr u64 HotMs = 5000;
/// A range that was dropped or could not be imported is not shared again for this long.
constexpr u64 RefuseMs = 20000;
/// Vertex candidates (UC_SHARED_BUFFERS=2): the pinned pool's test, which
/// found the ring: faulting in VertexHits windows at least VertexHitMs apart.
constexpr u32 VertexHits = 6;
constexpr u64 VertexHitMs = 80;
constexpr u64 VertexMaxRange = 8_MB;

u64 EnvNumber(const char* name, u64 fallback) {
    const char* env = std::getenv(name);
    return env && env[0] ? std::strtoull(env, nullptr, 10) : fallback;
}

unsigned long long Ull(u64 value) {
    return static_cast<unsigned long long>(value);
}

/// dw8port (UC_SHARED_CHECK): change detection only, over memory another thread may write.
u64 CheckHash(const u8* data, u32 size) {
    u64 hash = 0x9E3779B97F4A7C15ull ^ size;
    u32 at = 0;
    for (; at + 8 <= size; at += 8) {
        u64 word;
        std::memcpy(&word, data + at, 8);
        hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
        hash ^= hash >> 32;
    }
    if (at < size) {
        u64 word = 0;
        std::memcpy(&word, data + at, size - at);
        hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
        hash ^= hash >> 32;
    }
    return hash;
}
} // namespace

// dw8port (UC_SHARED_CHECK=1): does the game rewrite shared memory before the GPU has finished
// the submission that reads it? Read-only bindings of shared memory are sampled when they are
// recorded (the bytes the draw reads, hashed through the backing view: no faults). A thread
// hashes them again every ~0.5 ms until the GPU timeline has reached their tick:
//  - changed, and afterwards the tick is still not reached: rewritten in flight (counted as
//    "before the GPU finished"; "before it was submitted" when the tick was not even with the
//    GPU when the look began);
//  - changed when the tick is already reached: rewritten after (allowed);
//  - changes overlapping a recent GPU-written binding or a write of the port itself (fence
//    labels, DMA, WriteData) are counted apart: the game is not the writer.
// Works with the fence hold off or on: off shows the race, on has to show none.
struct BufferCache::SharedCheck {
    using Clock = std::chrono::steady_clock;
    struct Sample {
        const u8* host;
        VAddr address;
        u32 size;   ///< of the range the draw reads
        u32 hashed; ///< bytes hashed (its start)
        u64 hash;
        u64 tick;
        u64 shader;
        Clock::time_point at;
        char kind;
    };
    struct Offender {
        VAddr address;
        u32 size;
        u64 shader;
        float ms;
        char kind;
        bool unsubmitted;
    };
    static constexpr u32 MaxHashed = 64u << 10;
    static constexpr size_t MaxPending = 16384;

    explicit SharedCheck(Vulkan::Semaphore* timeline_) : timeline{timeline_} {
        thread = std::thread([this] { Run(); });
    }
    ~SharedCheck() {
        stop.store(true, std::memory_order_release);
        thread.join();
    }

    void Run() {
        std::vector<Sample> work;
        std::vector<u64> seen;
        while (!stop.load(std::memory_order_acquire)) {
            // A short, exact pause: the tick of the next submission is not reached before it
            // is submitted (sleep_for is as coarse as the system timer on Windows).
            (void)timeline->WaitFor(timeline->CurrentTick(), 300'000);
            {
                std::scoped_lock lk{mutex};
                work.insert(work.end(), pending.begin(), pending.end());
                pending.clear();
            }
            if (work.empty()) {
                continue;
            }
            // The next submission signals this tick: samples at or above it are not with the
            // GPU yet.
            const u64 unsubmitted_from = timeline->CurrentTick();
            seen.resize(work.size());
            for (size_t i = 0; i < work.size(); ++i) {
                seen[i] = CheckHash(work[i].host, work[i].hashed);
            }
            const auto now = Clock::now();
            timeline->Refresh(); // after the look: "not reached" below holds for the whole look
            size_t kept = 0;
            for (size_t i = 0; i < work.size(); ++i) {
                const Sample& s = work[i];
                const bool reached = timeline->IsFree(s.tick);
                const bool differs = seen[i] != s.hash;
                if (!differs && !reached) {
                    work[kept++] = s;
                    continue;
                }
                if (!differs) {
                    same.fetch_add(1, std::memory_order_relaxed);
                } else if (Overlaps(s)) {
                    // The GPU or the port itself (fence labels, DMA, WriteData) writes here.
                    gpu_changed.fetch_add(1, std::memory_order_relaxed);
                } else if (reached) {
                    after.fetch_add(1, std::memory_order_relaxed);
                } else {
                    const bool unsubmitted = s.tick >= unsubmitted_from;
                    in_flight.fetch_add(1, std::memory_order_relaxed);
                    if (unsubmitted) {
                        in_flight_unsubmitted.fetch_add(1, std::memory_order_relaxed);
                    }
                    (s.kind == 'V' ? in_flight_vertex : s.kind == 'I' ? in_flight_index
                                                                      : in_flight_buffer)
                        .fetch_add(1, std::memory_order_relaxed);
                    std::scoped_lock lk{mutex};
                    if (num_offenders < offenders.size()) {
                        offenders[num_offenders++] = {
                            s.address, s.size, s.shader,
                            std::chrono::duration<float, std::milli>(now - s.at).count(), s.kind,
                            unsubmitted};
                    }
                }
            }
            work.resize(kept);
        }
    }

    [[nodiscard]] bool Overlaps(const Sample& s) {
        std::scoped_lock lk{mutex};
        for (const auto& [begin, end] : gpu_writes) {
            if (s.address < end && begin < s.address + s.hashed) {
                return true;
            }
        }
        return false;
    }

    Vulkan::Semaphore* timeline;
    std::mutex mutex; ///< pending, offenders, gpu_writes
    std::vector<Sample> pending;
    std::array<Offender, 6> offenders{};
    u32 num_offenders = 0;
    std::atomic<u64> sampled{0}, same{0}, after{0}, in_flight{0}, in_flight_unsubmitted{0},
        in_flight_vertex{0}, in_flight_index{0}, in_flight_buffer{0}, gpu_changed{0},
        overflow{0}, skipped_large{0};
    /// Recent writes that are not the game's: GPU-written bindings of shared memory, and the
    /// port's own writes in stream order (fence labels, DMA, WriteData).
    std::array<std::pair<VAddr, VAddr>, 2048> gpu_writes{};
    u32 gpu_write_at = 0;
    std::atomic<bool> stop{false};
    std::thread thread;
};

void BufferCache::SharedCheckGpuWrite(VAddr device_addr, u64 size) {
    if (!shared_check) {
        return;
    }
    auto& check = *shared_check;
    std::scoped_lock lk{check.mutex};
    check.gpu_writes[check.gpu_write_at++ % check.gpu_writes.size()] = {device_addr,
                                                                         device_addr + size};
}

void BufferCache::SharedCheckSample(VAddr device_addr, u32 size, VAddr sync_addr, u64 sync_size) {
    auto& check = *shared_check;
    const char kind = std::exchange(check_kind, '?');
    const u64 shader = std::exchange(check_shader, 0);
    const bool narrowed = sync_size != 0 && sync_addr >= device_addr &&
                          sync_addr + sync_size <= device_addr + size;
    if (narrowed && check_forced != 0) {
        --check_forced; // a draw chosen by SharedCheckWantsRange
    } else if (++check_count % check_every != 0) {
        return;
    }
    const VAddr address = narrowed ? sync_addr : device_addr;
    const u64 length = narrowed ? sync_size : size;
    if (!narrowed && length > SharedCheck::MaxHashed) {
        // A ring bound to its end: its tail is always being rewritten, which proves nothing.
        check.skipped_large.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    SharedCheck::Sample sample{};
    sample.host = shared_bound_host + (address - device_addr);
    sample.address = address;
    sample.size = static_cast<u32>(std::min<u64>(length, ~u32{0}));
    sample.hashed = static_cast<u32>(std::min<u64>(length, SharedCheck::MaxHashed));
    sample.tick = scheduler.CurrentTick();
    sample.shader = shader;
    sample.kind = kind;
    sample.hash = CheckHash(sample.host, sample.hashed);
    sample.at = SharedCheck::Clock::now();
    {
        std::scoped_lock lk{check.mutex};
        if (check.pending.size() >= SharedCheck::MaxPending) {
            check.overflow.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        check.pending.push_back(sample);
    }
    check.sampled.fetch_add(1, std::memory_order_relaxed);
}

void BufferCache::PrintSharedCheck() {
    auto& check = *shared_check;
    const auto take = [](std::atomic<u64>& counter) {
        return Ull(counter.exchange(0, std::memory_order_relaxed));
    };
    std::array<SharedCheck::Offender, 6> offenders;
    u32 num_offenders = 0;
    {
        std::scoped_lock lk{check.mutex};
        offenders = check.offenders;
        num_offenders = std::exchange(check.num_offenders, 0);
    }
    const auto sampled = take(check.sampled);
    if (sampled == 0) {
        return;
    }
    const auto in_flight = take(check.in_flight);
    std::printf("Shared check (fence order %d): %llu read-only shared ranges sampled (1 in %u); "
                "REWRITTEN BEFORE THE GPU FINISHED their submission: %llu (%llu before it was "
                "even submitted; vertices %llu, indices %llu, buffers %llu); rewritten after: "
                "%llu; unchanged: %llu; changed where the GPU or the port writes (not judged): "
                "%llu; not sampled: %llu large unnarrowed, %llu queue full\n",
                UcSharedOrder::Mode(), sampled, check_every, in_flight,
                take(check.in_flight_unsubmitted), take(check.in_flight_vertex),
                take(check.in_flight_index), take(check.in_flight_buffer), take(check.after),
                take(check.same), take(check.gpu_changed),
                take(check.skipped_large), take(check.overflow));
    for (u32 i = 0; i < num_offenders; ++i) {
        const auto& o = offenders[i];
        std::printf("  rewritten in flight: %#llx +%u, %s, shader %#llx, seen %.1f ms after the "
                    "binding%s\n",
                    Ull(o.address), o.size,
                    o.kind == 'V' ? "vertices" : o.kind == 'I' ? "indices"
                                             : o.kind == 'B' ? "buffer" : "other",
                    Ull(o.shader), o.ms, o.unsubmitted ? ", not yet submitted" : "");
    }
}

void BufferCache::NoteSharedUse() {
    if (has_shared.load(std::memory_order_relaxed)) {
        shared_bound_tick = scheduler.CurrentTick();
        shared_use_open = true;
    }
}

void BufferCache::NoteSharedTableUse() {
    NoteSharedUse();
    if (UcSharedOrder::scene_submitted) {
        UcSharedOrder::late_table.fetch_add(1, std::memory_order_relaxed);
    }
}

void BufferCache::InitSharedBuffers() {
    int mode = static_cast<int>(std::min<u64>(EnvNumber("UC_SHARED_BUFFERS", 2), 2));
    if (mode != 0) {
        const u64 align = instance.MinImportedHostPointerAlignment();
        if (!instance.IsExternalMemoryHostSupported()) {
            std::printf("Shared buffers: off (VK_EXT_external_memory_host unavailable)\n");
            mode = 0;
        } else if (align == 0 || !std::has_single_bit(align) || block_size % align != 0) {
            // Regions are whole blocks: the block size must be a multiple of the import alignment.
            std::printf("Shared buffers: off (import alignment %llu does not divide the %u byte "
                        "block)\n",
                        Ull(align), block_size);
            mode = 0;
        }
    }
    shared_mode = mode;
    shared_sync = static_cast<int>(std::min<u64>(EnvNumber("UC_SHARED_SYNC", 0), 2));
    share_hits = static_cast<u32>(std::clamp<u64>(EnvNumber("UC_SHARED_HITS", 3), 1, 1000));
    shared_max_bytes = std::clamp<u64>(EnvNumber("UC_SHARED_MAX_MB", 32), 1, 256) * 1_MB;
    shared_vertex_min =
        std::clamp<u64>(EnvNumber("UC_SHARED_VERTEX_KB", 2048), 64, 1024 * 1024) * 1_KB;
    if (const u64 kib = EnvNumber("UC_FAULT_DOWNLOAD_KB", 0); kib != 0) {
        fault_download_bytes = std::bit_ceil(std::clamp<u64>(kib, 64, 256 * 1024)) * 1024;
        std::printf("Fault downloads: guest writes on GPU data download a %llu KiB window on the "
                    "GPU thread (UC_FAULT_DOWNLOAD_KB)\n",
                    Ull(fault_download_bytes >> 10));
    }
    if (const char* hot = std::getenv("UC_HOT_READBACK"); hot && hot[0] == '1') {
        // The jobs are the offloaded readbacks' (pending windows, GPU-write veto).
        hot_readbacks = readback_offload;
        std::printf("Hot buffer readbacks: %s\n",
                    hot_readbacks ? "on (UC_HOT_READBACK=1)"
                                  : "off (they need precise, offloaded readbacks)");
    }
    if (const char* reads = std::getenv("UC_SHARED_READS"); reads && reads[0] == '1') {
        shared_reads = true;
    }
    // dw8port: on by default (fire test: no shared-buffer warm-up readback storm);
    // UC_SHARED_RANGE_HITS=0 restores the first-page-only hit count.
    if (const char* hits = std::getenv("UC_SHARED_RANGE_HITS"); hits && hits[0] == '0') {
        share_range_hits = false;
    } else {
        share_range_hits = true;
        if (shared_mode != 0) {
            std::printf("Shared buffers: guest writes count for every GPU-written binding in the "
                        "written range (UC_SHARED_RANGE_HITS=0 turns it off)\n");
        }
    }
    share_tracking = shared_mode != 0 || hot_readbacks;
    if (shared_mode != 0) {
        // dw8port (UC_SHARED_ORDER / UC_SHARED_CHECK)
        std::printf("Shared buffers: fence order UC_SHARED_ORDER=%d (0 fences written when "
                    "recorded; 1 after the work already submitted; 2 after the GPU finished the "
                    "shared-memory work before them, a submission every %u draws; 3 only after the "
                    "last shared use); watchdog %llu "
                    "ms; toggle bit 31 = off while running\n",
                    UcSharedOrder::EnvMode(), UcSharedOrder::SplitDraws(),
                    Ull(UcSharedOrder::TimeoutNs() / 1000000));
        if (const char* check = std::getenv("UC_SHARED_CHECK"); check && check[0] == '1') {
            check_every = static_cast<u32>(
                std::clamp<u64>(EnvNumber("UC_SHARED_CHECK_EVERY", 4), 1, 1024));
            shared_check = std::make_shared<SharedCheck>(scheduler.GetWorkSemaphore());
            shared_check_on = true;
            std::printf("Shared check: on (UC_SHARED_CHECK=1): 1 in %u read-only bindings of "
                        "shared memory is hashed when recorded and again until the GPU has "
                        "finished its submission\n",
                        check_every);
        }
        std::printf("Shared buffers: on (UC_SHARED_BUFFERS=%d: GPU-written buffers the CPU "
                    "%s%s; after %u hits; regions up to %llu MB; import alignment %llu, "
                    "block %u; UC_SHARED_SYNC=%d)\n",
                    shared_mode, shared_reads ? "writes or reads" : "writes",
                    shared_mode >= 2 ? " + faulting vertex ranges" : "", share_hits,
                    Ull(shared_max_bytes >> 20), Ull(instance.MinImportedHostPointerAlignment()),
                    block_size, shared_sync);
    }
    if (hot_readbacks) {
        hot_thread = std::jthread([this](std::stop_token stop) {
            for (;;) {
                std::unique_ptr<Readback> job;
                {
                    std::unique_lock lk{hot_jobs_mutex};
                    if (!hot_jobs_cv.wait(lk, stop, [this] { return !hot_jobs.empty(); })) {
                        return;
                    }
                    job = std::move(hot_jobs.front());
                    hot_jobs.pop_front();
                }
                scheduler.GetWorkSemaphore()->Wait(job->tick);
                FinishReadback(*job);
            }
        });
    }
    std::fflush(stdout);
}

void BufferCache::NoteGpuWrite(VAddr address, u64 size) {
    if (size > MaxNotedWrite) {
        return;
    }
    std::scoped_lock lock{hot_mutex};
    if (recent_gpu_writes.size() >= MaxNotedWrites) {
        recent_gpu_writes.clear();
    }
    auto& known = recent_gpu_writes[address];
    known.size = std::max(known.size, size);
    if (has_hot_ranges.load(std::memory_order_relaxed)) {
        if (const auto it = hot_ranges.find(address); it != hot_ranges.end()) {
            it->second.written = true;
            it->second.size = std::max(it->second.size, size);
        }
    }
}

void BufferCache::QueueShareRequest(VAddr address, u64 size, bool vertex) {
    for (u32 i = 0; i < num_share_requests; ++i) {
        if (share_requests[i].address == address) {
            share_requests[i].size = std::max(share_requests[i].size, size);
            return;
        }
    }
    if (num_share_requests == share_requests.size()) {
        return; // asked again by the next write
    }
    share_requests[num_share_requests++] = {address, size, vertex};
    has_share_requests.store(true, std::memory_order_relaxed);
}

void BufferCache::NoteHotCpuAccess(VAddr address, u64 size, bool is_write) {
    // Runs in a guest thread's fault handler: no allocation, no printing.
    std::scoped_lock lock{hot_mutex};
    bool counted = false;
    // Page granularity, as the tracking: the write often lands just before the binding.
    const VAddr page = address & ~VAddr{0xfff};
    // dw8port (UC_SHARED_RANGE_HITS): the pages of the whole written range (a guest memcpy
    // seen by the copy hook covers many bindings; only its first page was looked at, so a
    // ring the guest fills with large copies took up to a minute of readbacks to be shared).
    // Off: the first page, as before.
    const VAddr last_page = share_range_hits && is_write && size > 1
                                ? (address + std::min<u64>(size, MaxNotedWrite) - 1) & ~VAddr{0xfff}
                                : page;
    u32 visited = 0;
    auto it = recent_gpu_writes.upper_bound(last_page + 0xfff);
    while (it != recent_gpu_writes.begin()) {
        --it;
        if (it->first + MaxNotedWrite <= page || (share_range_hits && ++visited > 4096)) {
            break;
        }
        if (page >= it->first + it->second.size) {
            continue;
        }
        if (!counted) {
            counted = true;
            (is_write ? share_write_hits : share_read_hits)
                .fetch_add(1, std::memory_order_relaxed);
        }
        if (!is_write && !shared_reads) {
            continue;
        }
        if (const auto hot = hot_ranges.find(it->first); hot != hot_ranges.end()) {
            hot->second.until_ms = RegionManager::SteadyMs() + HotMs;
            continue;
        }
        if (++it->second.hits >= share_hits) {
            QueueShareRequest(it->first, it->second.size, false);
        }
    }
}

void BufferCache::NoteVertexBinding(VAddr device_addr, u64 size) {
    const VAddr end = device_addr + size;
    const u64 now = RegionManager::SteadyMs();
    auto it = std::ranges::find_if(vertex_candidates, [&](const VertexCandidate& c) {
        return device_addr < c.end && c.begin < end;
    });
    if (it == vertex_candidates.end()) {
        if (!memory_tracker->RecentlyFaulted(device_addr, size, 100)) {
            return;
        }
        if (vertex_candidates.size() >= 16) {
            it = std::ranges::min_element(vertex_candidates, {}, &VertexCandidate::last_hit_ms);
            *it = {device_addr, end, now, 1};
        } else {
            vertex_candidates.push_back({device_addr, end, now, 1});
        }
        return;
    }
    // The ring is bound from shifting bases: the candidate covers their union.
    const VAddr begin = std::min(it->begin, device_addr);
    const VAddr union_end = std::max(it->end, end);
    if (union_end - begin <= VertexMaxRange) {
        it->begin = begin;
        it->end = union_end;
    }
    if (!memory_tracker->RecentlyFaulted(it->begin, it->end - it->begin, 100)) {
        it->hits = 0; // written once (a load): not a candidate until it faults again
        return;
    }
    if (now - it->last_hit_ms < VertexHitMs) {
        return;
    }
    it->last_hit_ms = now;
    if (++it->hits < VertexHits) {
        return;
    }
    {
        std::scoped_lock lock{hot_mutex};
        QueueShareRequest(it->begin, it->end - it->begin, true);
    }
    vertex_candidates.erase(it);
}

void BufferCache::CheckSharedBacking() {
    boost::container::small_vector<std::pair<VAddr, VAddr>, 4> moved;
    {
        std::scoped_lock lock{shared_mutex};
        for (const auto& [start, region] : shared_regions) {
            if (memory->BackingPointer(start, region.end - start) != region.host) {
                moved.emplace_back(start, region.end);
            }
        }
    }
    for (const auto& [start, end] : moved) {
        std::printf("Shared buffers: guest memory %#llx +%#llx was mapped again elsewhere\n",
                    Ull(start), Ull(end - start));
        DropShared(start, end, false);
    }
}

void BufferCache::ProcessShareRequestsSlow() {
    if (has_shared.load(std::memory_order_relaxed)) {
        CheckSharedBacking();
    }
    if (has_share_requests.load(std::memory_order_relaxed)) {
        std::array<ShareRequest, 64> requests;
        u32 count = 0;
        {
            std::scoped_lock lock{hot_mutex};
            count = num_share_requests;
            std::copy_n(share_requests.begin(), count, requests.begin());
            num_share_requests = 0;
            has_share_requests.store(false, std::memory_order_relaxed);
        }
        for (u32 i = 0; i < count; ++i) {
            const auto& request = requests[i];
            ++(request.vertex ? share_stats.requests_vertex : share_stats.requests_hot);
            const bool shared =
                shared_mode != 0 && MakeShared(request.address, request.size, !request.vertex);
            if (!shared && hot_readbacks && !request.vertex) {
                std::scoped_lock lock{hot_mutex};
                auto& hot = hot_ranges[request.address];
                hot.size = std::max(hot.size, request.size);
                hot.until_ms = RegionManager::SteadyMs() + HotMs;
                hot.written = true;
                has_hot_ranges.store(true, std::memory_order_relaxed);
            }
        }
    }
    if (has_hot_ranges.load(std::memory_order_relaxed)) {
        RecordHotReadbacks();
    }
    if (shared_sync != 0 && shared_bound) {
        // UC_SHARED_SYNC: GPU work recorded on shared memory (reads and writes) since the last
        // fence point is submitted (1) or finished (2) before the guest sees this fence. 0 (the
        // reference): the game's own waits order it, as on the PS4.
        shared_bound = false;
        ++share_stats.syncs;
        if (shared_sync >= 2) {
            scheduler.Finish();
        } else {
            scheduler.Flush();
        }
    }
    PrintShareStats();
}

void BufferCache::PrintShareStats() {
    auto& st = share_stats;
    const u64 now = RegionManager::SteadyMs();
    if (now - st.printed_ms < 5000) {
        return;
    }
    const double seconds = st.printed_ms ? (now - st.printed_ms) / 1000.0 : 5.0;
    st.printed_ms = now;
    const u64 requests = st.requests_hot + st.requests_vertex;
    const u64 write_hits = share_write_hits.load(std::memory_order_relaxed);
    const u64 read_hits = share_read_hits.load(std::memory_order_relaxed);
    if (requests == st.last_requests && st.bindings == st.last_bindings &&
        st.readbacks == st.last_readbacks && write_hits == st.last_write_hits &&
        read_hits == st.last_read_hits) {
        return; // nothing happened in these 5 s
    }
    size_t regions = 0, written_regions = 0, hot = 0;
    u64 bytes = 0;
    {
        std::scoped_lock lock{shared_mutex};
        regions = shared_regions.size();
        bytes = shared_bytes;
        for (const auto& [start, region] : shared_regions) {
            written_regions += region.gpu_written;
        }
    }
    {
        std::scoped_lock lock{hot_mutex};
        hot = hot_ranges.size();
    }
    std::printf("Shared buffers: %zu regions (%zu GPU-written), %.1f MB; bindings %.0f/s (%.0f "
                "written/s); CPU accesses on GPU-written bindings not shared: %.0f writes/s, "
                "%.0f reads/s; requests %llu from those, %llu vertex; shared "
                "%llu, refused %llu, dropped %llu; fence syncs %llu; hot readbacks %.0f/s %.2f "
                "MB/s, %zu hot ranges",
                regions, written_regions, bytes / 1e6, (st.bindings - st.last_bindings) / seconds,
                (st.written - st.last_written) / seconds,
                (write_hits - st.last_write_hits) / seconds,
                (read_hits - st.last_read_hits) / seconds, Ull(st.requests_hot),
                Ull(st.requests_vertex), Ull(st.made), Ull(st.refused), Ull(st.dropped),
                Ull(st.syncs), (st.readbacks - st.last_readbacks) / seconds,
                (st.readback_bytes - st.last_readback_bytes) / seconds / 1e6, hot);
    {
        // dw8port (UC_SHARED_ORDER): the fence hold, in these 5 s.
        auto& hold = scheduler.GetFenceHold()->stats;
        const u64 held = hold.held.load(std::memory_order_relaxed);
        const u64 at_once = hold.inline_runs.load(std::memory_order_relaxed);
        const u64 hold_ns = hold.hold_ns.load(std::memory_order_relaxed);
        const u64 timeouts = hold.timeouts.load(std::memory_order_relaxed);
        const u64 lost = hold.lost.load(std::memory_order_relaxed) +
                         hold.late.load(std::memory_order_relaxed);
        const u64 flushes = hold.flushes.load(std::memory_order_relaxed);
        const u64 drains = hold.drains.load(std::memory_order_relaxed);
        const u64 max_ns = hold.max_hold_ns.exchange(0, std::memory_order_relaxed);
        if (UcSharedOrder::EnvMode() != 0 || held != st.last_held) {
            const u64 d_held = held - st.last_held;
            std::printf("; fence order %d: %llu fences held for the GPU, %llu written at once; "
                        "held %.1f ms in all, avg %.2f ms, max %.2f ms; %llu written by the "
                        "watchdog, %llu lost or late; %llu extra submissions, %llu drains; %llu "
                        "held after the last shared binding was done",
                        UcSharedOrder::Mode(), Ull(d_held), Ull(at_once - st.last_inline),
                        (hold_ns - st.last_hold_ns) / 1e6,
                        d_held ? (hold_ns - st.last_hold_ns) / 1e6 / d_held : 0.0, max_ns / 1e6,
                        Ull(timeouts - st.last_timeouts), Ull(lost - st.last_lost),
                        Ull(flushes - st.last_flushes), Ull(drains - st.last_drains),
                        Ull(hold.held_past_shared.exchange(0, std::memory_order_relaxed)));
            std::printf("; scene submitted alone %llu times, after it %llu shared ranges copied, "
                        "%llu still shared (largest %llu bytes; %llu written, %llu with a GPU write "
                        "pending, %llu too large, %llu marked GPU-written, %llu images; %llu page "
                        "table reads), %llu submissions after them",
                        Ull(UcSharedOrder::scene_submits.exchange(0)),
                        Ull(UcSharedOrder::late_copied.exchange(0)),
                        Ull(UcSharedOrder::late_shared.exchange(0)),
                        Ull(UcSharedOrder::late_shared_max.exchange(0)),
                        Ull(UcSharedOrder::late_written.exchange(0)),
                        Ull(UcSharedOrder::late_pending.exchange(0)),
                        Ull(UcSharedOrder::late_big.exchange(0)),
                        Ull(UcSharedOrder::late_tracked.exchange(0)),
                        Ull(UcSharedOrder::late_image.exchange(0)),
                        Ull(UcSharedOrder::late_table.exchange(0)),
                        Ull(UcSharedOrder::late_flushes.exchange(0)));
        }
        st.last_held = held;
        st.last_inline = at_once;
        st.last_hold_ns = hold_ns;
        st.last_timeouts = timeouts;
        st.last_lost = lost;
        st.last_flushes = flushes;
        st.last_drains = drains;
    }
    std::printf("\n");
    if (shared_check_on) {
        PrintSharedCheck();
    }
    std::fflush(stdout);
    st.last_requests = requests;
    st.last_write_hits = write_hits;
    st.last_read_hits = read_hits;
    st.last_bindings = st.bindings;
    st.last_written = st.written;
    st.last_readbacks = st.readbacks;
    st.last_readback_bytes = st.readback_bytes;
}

bool BufferCache::OverlapsShared(VAddr device_addr, u64 size, bool gpu_written_only) {
    if (device_addr >= shared_hi.load(std::memory_order_relaxed) ||
        device_addr + size <= shared_lo.load(std::memory_order_relaxed)) {
        return false;
    }
    std::scoped_lock lock{shared_mutex};
    auto it = shared_regions.upper_bound(device_addr);
    if (it != shared_regions.begin()) {
        const auto prev = std::prev(it);
        if (device_addr < prev->second.end && (!gpu_written_only || prev->second.gpu_written)) {
            return true;
        }
    }
    for (; it != shared_regions.end() && it->first < device_addr + size; ++it) {
        if (!gpu_written_only || it->second.gpu_written) {
            return true;
        }
    }
    return false;
}

bool BufferCache::InsideSharedSlow(VAddr device_addr, u64 size) {
    if (device_addr >= shared_hi.load(std::memory_order_relaxed) ||
        device_addr + size <= shared_lo.load(std::memory_order_relaxed)) {
        return false;
    }
    std::scoped_lock lock{shared_mutex};
    const auto it = shared_regions.upper_bound(device_addr);
    return it != shared_regions.begin() && device_addr + size <= std::prev(it)->second.end;
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::SharedBinding(VAddr device_addr,
                                                                       u64 size,
                                                                       bool is_written) {
    if (device_addr >= shared_hi.load(std::memory_order_relaxed) ||
        device_addr + size <= shared_lo.load(std::memory_order_relaxed)) {
        return std::nullopt;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        bool partial = false;
        {
            std::scoped_lock lock{shared_mutex};
            auto it = shared_regions.upper_bound(device_addr);
            if (it != shared_regions.begin()) {
                const auto prev = std::prev(it);
                if (device_addr < prev->second.end) {
                    if (device_addr + size <= prev->second.end) {
                        ++share_stats.bindings;
                        shared_bound = true;
                        shared_use_open = true;
                        // dw8port (UC_SHARED_ORDER / UC_SHARED_CHECK)
                        shared_bound_tick = scheduler.CurrentTick();
                        shared_bound_host = prev->second.host + (device_addr - prev->first);
                        if (is_written) {
                            ++share_stats.written;
                            NotePendingSharedWrite(device_addr, device_addr + size);
                            if (!prev->second.gpu_written) {
                                prev->second.gpu_written = true;
                                has_shared_gpu.store(true, std::memory_order_relaxed);
                            }
                        }
                        return std::pair<const Buffer*, u64>{prev->second.buffer.get(),
                                                             device_addr - prev->first};
                    }
                    partial = true;
                }
            }
            partial |= it != shared_regions.end() && it->first < device_addr + size;
        }
        if (!partial) {
            return std::nullopt;
        }
        // A binding over a shared region's edge: the region grows over it, or ends.
        if (attempt == 0 && MakeShared(device_addr, size, is_written)) {
            continue;
        }
        DropShared(device_addr, device_addr + size, true);
        return std::nullopt;
    }
    return std::nullopt;
}

bool BufferCache::SharedRangeIsImage(VAddr device_addr, u32 size) {
    if (texture_cache.IsMeta(device_addr)) {
        return true;
    }
    // The memo of SynchronizeMemoryFromImage: ranges known not to be an image until images change.
    const u64 generation = texture_cache.RegistryGeneration();
    auto& miss =
        image_miss_cache[((device_addr >> 6) ^ size * 0x9E3779B1u) % image_miss_cache.size()];
    if (miss.address == device_addr && miss.size == size && miss.generation == generation) {
        return false;
    }
    if (texture_cache.FindImageFromRange(device_addr, size)) {
        return true;
    }
    miss = {device_addr, size, generation};
    return false;
}

void BufferCache::UpdateSharedBounds() {
    VAddr lo = ~VAddr{0}, hi = 0;
    bool gpu = false;
    for (const auto& [start, region] : shared_regions) {
        lo = std::min(lo, start);
        hi = std::max(hi, region.end);
        gpu |= region.gpu_written;
    }
    shared_lo.store(lo, std::memory_order_relaxed);
    shared_hi.store(hi, std::memory_order_relaxed);
    has_shared_gpu.store(gpu, std::memory_order_relaxed);
    has_shared.store(!shared_regions.empty(), std::memory_order_relaxed);
    UcSharedOrder::regions.store(!shared_regions.empty(), std::memory_order_relaxed);
}

void BufferCache::DownloadForShare(const Buffer* arena, VAddr start, u64 size) {
    if (readback_offload) {
        // A pending offloaded (or hot) readback owns the GPU data of its window until done.
        std::unique_lock lk{readback_mutex};
        readback_cv.wait(lk, [&] { return !IsReadbackPending(start, size); });
        MergeReadbackReturns();
    }
    // Every byte the GPU wrote and guest memory does not have yet, whatever the page marks say
    // (a CPU-modified page can hold GPU-written bytes too: SynchronizeMemory keeps those).
    DownloadCopies copies;
    u64 total = 0;
    gpu_modified_ranges.ForEachInRange(start, size, [&](VAddr from, VAddr to) {
        copies.push_back(vk::BufferCopy{
            .srcOffset = from - arena->cpu_addr,
            .dstOffset = total,
            .size = to - from,
        });
        total += Common::AlignUp<u64>(to - from, 64);
    });
    if (total == 0) {
        return;
    }
    const auto download = staging_pool.Request(total, MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    UcStats::download_drain.fetch_add(1, std::memory_order_relaxed);
    runtime.CopyBuffer(arena, download.buffer, copies);
    scheduler.Finish();
    download.buffer->Invalidate(download.offset, download.size);
    for (const auto& copy : copies) {
        memory->TryWriteBacking(std::bit_cast<u8*>(arena->cpu_addr + copy.srcOffset),
                                download.mapped + (copy.dstOffset - download.offset), copy.size);
    }
}

bool BufferCache::MakeShared(VAddr device_addr, u64 size, bool gpu_written) {
    VAddr start = Common::AlignDown<u64>(device_addr, block_size);
    VAddr end = Common::AlignUp<u64>(device_addr + size, block_size);
    const u64 now = RegionManager::SteadyMs();
    boost::container::small_vector<VAddr, 8> merged;
    {
        std::scoped_lock lock{shared_mutex};
        // Overlapping regions join the new one.
        for (auto& [region_start, region] : shared_regions) {
            if (region_start < end && start < region.end) {
                if (region_start <= start && end <= region.end) {
                    // Already inside one region.
                    if (gpu_written && !region.gpu_written) {
                        region.gpu_written = true;
                        has_shared_gpu.store(true, std::memory_order_relaxed);
                    }
                    return true;
                }
                start = std::min(start, region_start);
                end = std::max(end, region.end);
                gpu_written |= region.gpu_written;
                merged.push_back(region_start);
            }
        }
        std::erase_if(share_refused, [now](const RefusedRange& r) { return now >= r.until_ms; });
        const bool refused = std::ranges::any_of(share_refused, [&](const RefusedRange& r) {
            return r.begin < end && start < r.end;
        });
        if (refused || end - start > shared_max_bytes) {
            ++share_stats.refused;
            if (!refused && share_stats.refusal_prints < 16) {
                ++share_stats.refusal_prints;
                std::printf("Shared buffers: %#llx +%#llx not shared: over %llu MB "
                            "(UC_SHARED_MAX_MB)\n",
                            Ull(start), Ull(end - start), Ull(shared_max_bytes >> 20));
            }
            return false;
        }
    }
    const u64 length = end - start;
    const auto refuse = [&](const char* why) {
        std::scoped_lock lock{shared_mutex};
        share_refused.push_back({start, end, now + RefuseMs});
        ++share_stats.refused;
        if (share_stats.refusal_prints < 16) {
            ++share_stats.refusal_prints;
            std::printf("Shared buffers: %#llx +%#llx not shared: %s\n", Ull(start), Ull(length),
                        why);
            std::fflush(stdout);
        }
        return false;
    };
    if (start >> ADDRESS_SPACE_BITS != 0 || (end - 1) >> ADDRESS_SPACE_BITS != 0) {
        return refuse("outside the GPU's address space");
    }
    u8* host = memory->BackingPointer(start, length);
    if (!host) {
        return refuse("not one contiguous mapping");
    }
    // minImportedHostPointerAlignment: pointer and size (InitSharedBuffers checked the block).
    const u64 align = instance.MinImportedHostPointerAlignment();
    if (((reinterpret_cast<uintptr_t>(host) | length) & (align - 1)) != 0) {
        return refuse("host pointer or size not aligned for the import");
    }
    auto buffer = std::make_unique<Buffer>(instance, start, length, host);
    if (!buffer->Handle()) {
        return refuse("import failed");
    }
    const u64 first_block = start >> block_shift;
    const u64 last_block = (end - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block); // the arena stays the fallback (DropShared)
    // The GPU's data in the range reaches guest memory once, before both use it directly. This
    // waits for the GPU when there is any (all work recorded so far through the arena is done).
    DownloadForShare(arena, start, length);
    gpu_modified_ranges.Subtract(start, length);
    memory_tracker->UnmarkRegionAsGpuModified(start, length);
    // The pages stay CPU-modified (unprotected): nothing uploads or downloads them from now on.
    memory_tracker->MarkRegionAsCpuModified(start, length);
    WriteBdaEntries(start, end, buffer.get());
    // Work recorded before through a merged region's buffer (the same memory under another
    // handle, which the barrier tracker cannot relate): done before work through the new one.
    scheduler.EndRendering();
    runtime.FullBarrier();
    size_t regions = 0;
    {
        std::scoped_lock lock{shared_mutex};
        for (const VAddr old : merged) {
            auto node = shared_regions.extract(old);
            shared_bytes -= node.mapped().end - old;
            scheduler.DeferOperation([old_buffer = std::move(node.mapped().buffer)] {});
        }
        shared_regions[start] = SharedRegion{end, std::move(buffer), gpu_written, host};
        shared_bytes += length;
        regions = shared_regions.size();
        UpdateSharedBounds();
    }
    {
        std::scoped_lock lock{hot_mutex};
        std::erase_if(hot_ranges, [&](const auto& hot) {
            return hot.first < end && start < hot.first + hot.second.size;
        });
        has_hot_ranges.store(!hot_ranges.empty(), std::memory_order_relaxed);
    }
    ++share_stats.made;
    std::printf("Shared buffers: guest memory %#llx +%#llx shared with the GPU (%s; %zu regions, "
                "%.1f MB)\n",
                Ull(start), Ull(length), gpu_written ? "GPU-written" : "read-only so far",
                regions, shared_bytes / 1e6);
    std::fflush(stdout);
    return true;
}

void BufferCache::DropShared(VAddr start, VAddr end, bool refuse) {
    boost::container::small_vector<std::pair<VAddr, SharedRegion>, 4> dropped;
    {
        std::scoped_lock lock{shared_mutex};
        const u64 until = RegionManager::SteadyMs() + RefuseMs;
        for (auto it = shared_regions.begin(); it != shared_regions.end();) {
            if (it->first < end && start < it->second.end) {
                shared_bytes -= it->second.end - it->first;
                if (refuse) {
                    share_refused.push_back({it->first, it->second.end, until});
                }
                dropped.emplace_back(it->first, std::move(it->second));
                it = shared_regions.erase(it);
            } else {
                ++it;
            }
        }
        if (!dropped.empty()) {
            UpdateSharedBounds();
        }
    }
    if (dropped.empty()) {
        return;
    }
    // GPU work recorded into (and from) the shared memory is done before the arena copies it
    // again, and before an unmapped range's storage can be given to something else.
    scheduler.Finish();
    for (auto& [region_start, region] : dropped) {
        ++share_stats.dropped;
        // Guest memory is current: the arena's copy is stale, every page uploads on next use.
        memory_tracker->MarkRegionAsCpuModified(region_start, region.end - region_start);
        WriteBdaEntries(region_start, region.end, nullptr);
        std::printf("Shared buffers: guest memory %#llx +%#llx no longer shared (%s)\n",
                    Ull(region_start), Ull(region.end - region_start),
                    refuse ? "a binding crosses it" : "unmapped");
        scheduler.DeferOperation([old_buffer = std::move(region.buffer)] {});
    }
    std::fflush(stdout);
}

void BufferCache::UnmapShared(VAddr device_addr, u64 size) {
    if (has_shared.load(std::memory_order_relaxed) && OverlapsShared(device_addr, size)) {
        DropShared(device_addr, device_addr + size, false);
    }
    if (shared_mode >= 2) {
        vertex_candidates.erase(
            std::remove_if(vertex_candidates.begin(), vertex_candidates.end(),
                           [&](const VertexCandidate& c) {
                               return c.begin < device_addr + size && device_addr < c.end;
                           }),
            vertex_candidates.end());
    }
    if (share_tracking) {
        // Bindings noted in the range are another allocation's from now on.
        std::scoped_lock lock{hot_mutex};
        auto it = recent_gpu_writes.lower_bound(device_addr > MaxNotedWrite
                                                    ? device_addr - MaxNotedWrite
                                                    : 0);
        while (it != recent_gpu_writes.end() && it->first < device_addr + size) {
            if (it->first + it->second.size > device_addr) {
                hot_ranges.erase(it->first);
                it = recent_gpu_writes.erase(it);
            } else {
                ++it;
            }
        }
        has_hot_ranges.store(!hot_ranges.empty(), std::memory_order_relaxed);
    }
}

// BDA page table entries of [start, end): the shared buffer's memory, or the arena's again.
void BufferCache::WriteBdaEntries(VAddr start, VAddr end, const Buffer* shared) {
    const u64 first = start >> block_shift;
    const u64 count = (end - start) >> block_shift;
    const auto staging =
        staging_pool.Request(count * sizeof(vk::DeviceAddress), MemoryType::HostUncached);
    auto* addresses = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    for (u64 i = 0; i < count; ++i) {
        const VAddr block_addr = (first + i) << block_shift;
        if (shared) {
            addresses[i] = shared->BufferDeviceAddress() + (block_addr - start);
        } else {
            const auto* arena = address_space[(first + i) >> blocks_per_arena_page_shift];
            addresses[i] = arena ? arena->BufferDeviceAddress() + (block_addr - arena->cpu_addr)
                                 : vk::DeviceAddress{0};
        }
    }
    staging.Flush();
    const vk::BufferCopy copy{
        .srcOffset = staging.offset,
        .dstOffset = first * sizeof(vk::DeviceAddress),
        .size = count * sizeof(vk::DeviceAddress),
    };
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), std::span{&copy, 1});
}

void BufferCache::SynchronizeOutsideShared(const Buffer* arena, VAddr device_addr, u64 size) {
    boost::container::small_vector<std::pair<VAddr, VAddr>, 8> shared;
    {
        std::scoped_lock lock{shared_mutex};
        for (const auto& [start, region] : shared_regions) {
            shared.emplace_back(start, region.end);
        }
    }
    VAddr at = device_addr;
    const VAddr end = device_addr + size;
    for (const auto& [start, stop] : shared) {
        if (stop <= at || start >= end) {
            continue;
        }
        if (start > at) {
            SynchronizeMemory(arena, at, start - at, false, false);
        }
        at = std::max(at, stop);
    }
    if (at < end) {
        SynchronizeMemory(arena, at, end - at, false, false);
    }
}

void BufferCache::RecordHotReadbacks() {
    boost::container::small_vector<std::pair<VAddr, u64>, 64> ranges;
    {
        std::scoped_lock lock{hot_mutex};
        const u64 now = RegionManager::SteadyMs();
        for (auto it = hot_ranges.begin(); it != hot_ranges.end();) {
            if (now > it->second.until_ms) {
                it = hot_ranges.erase(it);
                continue;
            }
            if (it->second.written) {
                it->second.written = false;
                ranges.emplace_back(it->first, it->second.size);
            }
            ++it;
        }
        has_hot_ranges.store(!hot_ranges.empty(), std::memory_order_relaxed);
    }
    boost::container::small_vector<std::unique_ptr<Readback>, 16> jobs;
    for (const auto& [address, size] : ranges) {
        for (VAddr window = Common::AlignDown<u64>(address, READBACK_WINDOW_SIZE);
             window < address + size; window += READBACK_WINDOW_SIZE) {
            if (std::ranges::any_of(jobs, [&](const auto& job) { return job->window == window; })) {
                continue;
            }
            {
                // The window is this job's from here on: a guest thread's readback of it waits
                // for this one (OffloadReadback / TryDirectReadback check under the same lock).
                std::scoped_lock lk{readback_mutex};
                if (IsReadbackPending(window, READBACK_WINDOW_SIZE)) {
                    continue;
                }
                MergeReadbackReturns();
                pending_readbacks.push_back(window);
            }
            auto job = std::make_unique<Readback>();
            job->window = window;
            const u64 block = window >> block_shift;
            const auto* arena = GetArena(block, block);
            const VAddr start = std::max<VAddr>(window, arena->cpu_addr);
            const VAddr end = std::min<VAddr>(window + READBACK_WINDOW_SIZE,
                                              arena->cpu_addr + arena->size_bytes);
            const u64 total =
                end > start ? CollectDownloads(arena, start, end - start, job->copies) : 0;
            if (total == 0) {
                {
                    std::scoped_lock lk{readback_mutex};
                    std::erase(pending_readbacks, window);
                }
                readback_cv.notify_all();
                continue;
            }
            // Held until FinishReadback frees it.
            job->staging = staging_pool.Request(total, MemoryType::HostCached, 0, true);
            for (auto& copy : job->copies) {
                copy.dstOffset += job->staging.offset;
            }
            job->arena_base = arena->cpu_addr;
            job->write_seq = memory_tracker->GpuWriteSeq(window, READBACK_WINDOW_SIZE);
            runtime.CopyBuffer(arena, job->staging.buffer, job->copies);
            ++share_stats.readbacks;
            share_stats.readback_bytes += total;
            jobs.push_back(std::move(job));
        }
    }
    if (jobs.empty()) {
        return;
    }
    // Submitted now, once for all of them: a copy completes with the work before it, not with
    // the rest of the frame recorded after it (the CPU's next write would wait for that).
    const u64 tick = scheduler.CurrentTick();
    scheduler.Flush();
    {
        std::scoped_lock lk{hot_jobs_mutex};
        for (auto& job : jobs) {
            job->tick = tick;
            hot_jobs.push_back(std::move(job));
        }
    }
    hot_jobs_cv.notify_one();
}

} // namespace VideoCore
