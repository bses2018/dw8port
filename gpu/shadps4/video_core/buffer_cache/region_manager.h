// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstdlib>

#include "ucport_toggles.h"
#include "common/div_ceil.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"

#ifdef __unix__
#include "common/adaptive_mutex.h"
#else
#include "common/spin_lock.h"
#endif
#include "common/debug.h"
#include "common/types.h"
#include "video_core/buffer_cache/region_definitions.h"
#include "video_core/page_manager.h"

namespace VideoCore {

#ifdef PTHREAD_ADAPTIVE_MUTEX_INITIALIZER_NP
using LockType = Common::AdaptiveMutex;
#else
using LockType = Common::SpinLock;
#endif

/**
 * Allows tracking CPU and GPU modification of pages in a contigious 16MB virtual address region.
 * Information is stored in bitsets for spacial locality and fast update of single pages.
 */
class RegionManager {
public:
    explicit RegionManager(PageManager* tracker_, VAddr cpu_addr_)
        : tracker{tracker_}, cpu_addr{cpu_addr_} {
        cpu.Fill();
        gpu.Clear();
        writeable.Fill();
        readable.Fill();
    }
    explicit RegionManager() = default;

    void SetCpuAddress(VAddr new_cpu_addr) {
        cpu_addr = new_cpu_addr;
    }

    VAddr GetCpuAddr() const {
        return cpu_addr;
    }

    static constexpr size_t SanitizeAddress(size_t address) {
        return static_cast<size_t>(std::max<s64>(static_cast<s64>(address), 0LL));
    }

    template <Type type>
    RegionBits& GetRegionBits() noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    template <Type type>
    const RegionBits& GetRegionBits() const noexcept {
        if constexpr (type == Type::CPU) {
            return cpu;
        } else if constexpr (type == Type::GPU) {
            return gpu;
        }
    }

    /**
     * Change the state of a range of pages
     *
     * @param dirty_addr    Base address to mark or unmark as modified
     * @param size          Size in bytes to mark or unmark as modified
     */
    template <Type type, bool enable>
    void ChangeRegionState(u64 dirty_addr, u64 size) noexcept(type == Type::GPU) {
        RENDERER_TRACE;
        const size_t offset = dirty_addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }

        RegionBits& bits = GetRegionBits<type>();
        if constexpr (type == Type::CPU && enable) {
            CountWriteFaults(start_page, end_page);
        }
        if constexpr (type == Type::GPU && enable) {
            // Offloaded readbacks: a GPU write during one vetoes its unmark (GpuWriteSeq).
            ++gpu_write_seq;
        }
        if constexpr (enable) {
            bits.SetRange(start_page, end_page);
        } else {
            bits.UnsetRange(start_page, end_page);
        }
        if constexpr (type == Type::CPU && enable) {
            // ucport diagnostics: pages that are GPU modified too (see PageManager Perms).
            u64 both = 0;
            for (const auto& [s, e] : RegionBits(gpu, start_page, end_page)) {
                both += e - s;
            }
            if (both) {
                UcStats::cpu_gpu_both_pages.fetch_add(both, std::memory_order_relaxed);
            }
        }
        if constexpr (type == Type::CPU) {
            UpdateProtection<!enable, false>();
        } else if (EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise) {
            UpdateProtection<enable, true>();
        }
    }

    /// ucport: after a guest write fault, also unprotects the other pages of the window that
    /// are protected for CPU writes and hold no GPU-modified data (see MarkFaultWindow).
    /// dw8port (write window, agents/parallel_gpu.md): the pages opened ahead are remembered in
    /// `window` so the frame stats can tell whether an upload re-protects them before the
    /// writer reaches them (the window is then undone: see ForEachModifiedRange and
    /// CountWriteFaults). Caller holds `lock`.
    void ExtendWriteFault(VAddr window_addr, u64 size) {
        const size_t offset = window_addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }
        RegionBits add(~(gpu | writeable), start_page, end_page);
        if (add.None()) {
            return;
        }
        u64 pages = 0;
        for (const auto& [s, e] : add) {
            pages += e - s;
        }
        if (num_window_done != 0) {
            // Opened ahead again before the writer reached them: no longer "re-protected".
            const RegionBits again = window_done & add;
            if (!again.None()) {
                u64 n = 0;
                for (const auto& [s, e] : again) {
                    n += e - s;
                }
                window_done &= ~again;
                num_window_done -= static_cast<u32>(std::min<u64>(n, num_window_done));
            }
        }
        window |= add;
        num_window += static_cast<u32>(pages);
        window_open_ms = SteadyMs();
        window_flip = UcStats::guest_flips.load(std::memory_order_relaxed);
        UcStats::write_window_opens.fetch_add(1, std::memory_order_relaxed);
        UcStats::write_window_pages.fetch_add(pages, std::memory_order_relaxed);
        cpu |= add;
        UpdateProtection<false, false>();
    }

    /// dw8port (PinnedVertexPool, agents/fire_cost.md): the pages inside [addr, addr + size)
    /// that the guest rewrites every frame while the renderer reads them through stream copies
    /// (BufferCache::ServePinned). They become and stay CPU modified and writable: an upload
    /// does not clear them (KeepPinnedModified), so nothing re-protects them and the writer
    /// takes no faults. Whole pages only; GPU-modified pages are left alone (a page both CPU
    /// and GPU modified has no valid protection). Caller holds `lock`.
    void Pin(VAddr addr, u64 size) {
        const size_t offset = addr - cpu_addr;
        const size_t start_page =
            Common::DivCeil(SanitizeAddress(offset), TRACKER_BYTES_PER_PAGE);
        const size_t end_page = SanitizeAddress(offset + size) / TRACKER_BYTES_PER_PAGE;
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }
        const RegionBits add(~(pinned | gpu), start_page, end_page);
        if (add.None()) {
            return;
        }
        u64 pages = 0;
        for (const auto& [s, e] : add) {
            pages += e - s;
        }
        pinned |= add;
        num_pinned += static_cast<u32>(pages);
        cpu |= add;
        UcStats::pinned_pages.fetch_add(pages, std::memory_order_relaxed);
        UpdateProtection<false, false>();
    }

    /// Releases pinned pages (toggle off, memory unmapped): they stay CPU modified, so their
    /// next tracked upload copies and re-protects them. Caller holds `lock`.
    void Unpin(VAddr addr, u64 size) {
        const size_t offset = addr - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }
        const RegionBits remove(pinned, start_page, end_page);
        if (remove.None()) {
            return;
        }
        u64 pages = 0;
        for (const auto& [s, e] : remove) {
            pages += e - s;
        }
        pinned &= ~remove;
        num_pinned -= static_cast<u32>(pages);
        UcStats::pinned_pages.fetch_sub(pages, std::memory_order_relaxed);
    }

    /**
     * Loop over each page in the given range, turn off those bits and notify the tracker if
     * needed. Call the given function on each turned off range.
     *
     * @param query_cpu_range Base CPU address to loop over
     * @param size            Size in bytes of the CPU range to loop over
     * @param func            Function to call for each turned off region
     */
    template <Type type, bool clear>
    void ForEachModifiedRange(VAddr query_cpu_range, s64 size, auto&& func) {
        RENDERER_TRACE;
        const size_t offset = query_cpu_range - cpu_addr;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return;
        }

        RegionBits& bits = GetRegionBits<type>();
        // ucport: nothing modified in the range means nothing to clear or re-protect (CPU bits
        // always match `writeable` after a change); this runs for every buffer binding, so
        // it is checked before building the range mask.
        if (type == Type::CPU && !bits.AnyInRange(start_page, end_page) &&
            !UcToggle::Disabled(UcToggle::PageTrackingEarlyExit)) {
            return;
        }
        RegionBits mask(bits, start_page, end_page);

        if constexpr (clear) {
            bits.UnsetRange(start_page, end_page);
            if constexpr (type == Type::CPU) {
                if (num_window != 0) {
                    NoteWindowReprotect(mask, start_page, end_page);
                }
                KeepHotPagesModified(start_page, end_page);
                KeepPinnedModified(start_page, end_page);
                UpdateProtection<true, false>();
            } else if (EmulatorSettings.GetReadbacksMode() != GpuReadbacksMode::Disabled) {
                UpdateProtection<false, true>();
            }
        }

        for (const auto& [start, end] : mask) {
            func(cpu_addr + start * TRACKER_BYTES_PER_PAGE, (end - start) * TRACKER_BYTES_PER_PAGE);
        }
    }

    /**
     * Returns true when a region has been modified
     *
     * @param offset Offset in bytes from the start of the buffer
     * @param size   Size in bytes of the region to query for modifications
     */
    template <Type type>
    [[nodiscard]] bool IsRegionModified(u64 offset, u64 size) noexcept {
        RENDERER_TRACE;
        const size_t start_page = SanitizeAddress(offset) / TRACKER_BYTES_PER_PAGE;
        const size_t end_page =
            Common::DivCeil(SanitizeAddress(offset + size), TRACKER_BYTES_PER_PAGE);
        if (start_page >= NUM_PAGES_PER_REGION || end_page <= start_page) {
            return false;
        }

        const RegionBits& bits = GetRegionBits<type>();
        return bits.AnyInRange(start_page, end_page);
    }

    LockType lock;

private:
    /**
     * Notify tracker about changes in the CPU tracking state of a word in the buffer
     *
     * @param word_index   Index to the word to notify to the tracker
     * @param current_bits Current state of the word
     * @param new_bits     New state of the word
     *
     * @tparam track True when the tracker should start tracking the new pages
     */
    template <bool track, bool is_read>
    void UpdateProtection() {
        RENDERER_TRACE;
        RegionBits mask = is_read ? (~gpu ^ readable) : (cpu ^ writeable);
        if (mask.None()) {
            return;
        }
        if constexpr (is_read) {
            readable = ~gpu;
        } else {
            writeable = cpu;
        }
        tracker->UpdatePageWatchersForRegion<track, is_read>(cpu_addr, mask);
    }

    // ucport: pages the guest writes again and again (per-frame constants, skinning output)
    // cost a protection fault in the writing thread plus an mprotect with TLB shootdowns on
    // every upload. After HotFaults faults a page stays writable and counts as always CPU
    // modified, so it is uploaded on every use instead. The set is rebuilt every HotPeriod.
    // Opt-in (UC_HOT_PAGES=1): in Hunter's Nightmare the set grew to ~14k pages (56 MB), each
    // re-uploaded on every binding, which cost far more than the faults (33 FPS) and preceded
    // a GPU ring timeout.
    static bool HotPagesEnabled() {
        static const bool enabled = [] {
            const char* env = std::getenv("UC_HOT_PAGES");
            return env && env[0] == '1';
        }();
        return enabled && !UcToggle::Disabled(UcToggle::HotPages);
    }
    // A short period re-protects thousands of pages at once and each faults again before it is
    // hot, a fault storm (a 2 s period gave ~20k faults/s and frame spikes).
    static constexpr u8 HotFaults = 2;
    static constexpr auto HotPeriod = std::chrono::seconds(20);

    void CountWriteFaults(size_t start_page, size_t end_page) {
        const bool hot_enabled = HotPagesEnabled();
        for (size_t page = start_page; page < end_page; ++page) {
            if (writeable.Get(page)) {
                if (num_pinned != 0 && pinned.Get(page)) {
                    // dw8port: a pinned page marked again (guest copy hook, or a fault another
                    // watcher caused): nothing to do here, counted for the frame stats.
                    UcStats::pinned_invalidations.fetch_add(1, std::memory_order_relaxed);
                }
                continue; // not protected: no fault
            }
            UcStats::tracker_faults.fetch_add(1, std::memory_order_relaxed);
            if (!UcStats::in_write_fault) {
                UcStats::marks_without_fault.fetch_add(1, std::memory_order_relaxed);
            }
            if (num_window_done != 0 && window_done.Get(page)) {
                // dw8port (write window): a page opened ahead by a window, re-protected by an
                // upload, faulting now. In the same guest frame as the open: the upload got
                // there before the writer (the window was undone). In a later frame: the
                // normal rewrite of a page the window served last frame (not counted).
                window_done.Unset(page);
                --num_window_done;
                if (UcStats::guest_flips.load(std::memory_order_relaxed) == window_flip) {
                    UcStats::write_window_refaults.fetch_add(1, std::memory_order_relaxed);
                }
            }
            last_fault_ms.store(SteadyMs(), std::memory_order_relaxed);
            // dw8port: never a page with GPU data: kept writable it would need a write-only
            // mapping (GPU data keeps reads caught), which does not exist; its writes go
            // through the download path instead.
            if (!hot_enabled || gpu.Get(page)) {
                continue;
            }
            if (write_faults[page] < HotFaults) {
                ++write_faults[page];
                continue;
            }
            if (!hot.Get(page)) {
                if (num_hot == 0) {
                    hot_since = std::chrono::steady_clock::now();
                }
                hot.Set(page);
                ++num_hot;
                UcStats::hot_pages.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    void KeepHotPagesModified(size_t start_page, size_t end_page) {
        if (num_hot == 0 || uploading_written) {
            // dw8port: a binding the GPU writes: its pages are protected as usual (kept writable,
            // the GPU data would need a write-only mapping, which does not exist).
            return;
        }
        if (!HotPagesEnabled() ||
            std::chrono::steady_clock::now() - hot_since > HotPeriod) {
            // Re-protect them (on this upload) and start counting again.
            UcStats::hot_pages.fetch_sub(num_hot, std::memory_order_relaxed);
            hot.Clear();
            write_faults.fill(0);
            num_hot = 0;
            return;
        }
        cpu |= RegionBits(hot, start_page, end_page) & ~gpu; // see CountWriteFaults
    }

    std::array<u8, NUM_PAGES_PER_REGION> write_faults{};
    /// dw8port (PinnedVertexPool): pinned pages stay CPU modified through an upload (nothing
    /// re-protects them). A binding the GPU writes tracks them as usual for that upload (a
    /// page both CPU and GPU modified has no valid protection: see KeepHotPagesModified).
    void KeepPinnedModified(size_t start_page, size_t end_page) {
        if (num_pinned == 0 || uploading_written) {
            return;
        }
        const RegionBits keep = RegionBits(pinned, start_page, end_page) & ~gpu;
        if (keep.None()) {
            return;
        }
        cpu |= keep;
        u64 pages = 0;
        for (const auto& [s, e] : keep) {
            pages += e - s;
        }
        UcStats::pinned_upload_pages.fetch_add(pages, std::memory_order_relaxed);
    }
    RegionBits pinned{};
    u32 num_pinned = 0;
    /// dw8port (write window): pages a fault opened ahead and still unprotected (`window`), and
    /// pages that were opened ahead and then re-protected by an upload (`window_done`): a
    /// fault on one of those is a re-fault (the upload undid the window). Counted per region
    /// so the bookkeeping costs nothing while no window is open.
    RegionBits window{};
    RegionBits window_done{};
    u32 num_window = 0;
    u32 num_window_done = 0;
    u64 window_open_ms = 0;
    u64 window_flip = 0; ///< guest flip count when the last window opened in this region
    /// Called from ForEachModifiedRange<CPU, clear> (under `lock`) with the pages an upload
    /// clears and re-protects; `mask` holds the CPU-modified pages of [start, end).
    void NoteWindowReprotect(const RegionBits& mask, size_t start_page, size_t end_page) {
        const RegionBits hit = RegionBits(window, start_page, end_page) & mask;
        if (hit.None()) {
            return;
        }
        u64 pages = 0;
        for (const auto& [s, e] : hit) {
            pages += e - s;
        }
        window &= ~hit;
        num_window -= static_cast<u32>(std::min<u64>(pages, num_window));
        window_done |= hit;
        num_window_done += static_cast<u32>(pages);
        UcStats::write_window_reprotected.fetch_add(pages, std::memory_order_relaxed);
        if (SteadyMs() - window_open_ms <= 2) {
            // Re-protected right after a window opened in this region: the GPU thread is
            // uploading the pages the writer is filling (the two interleave).
            UcStats::write_window_early.fetch_add(pages, std::memory_order_relaxed);
        }
    }
public:
    bool uploading_written = false; ///< dw8port: set by ForEachUploadRange under the lock
    /// dw8port: when this region last took a write fault (steady clock ms; StreamingVertexRanges).
    /// A clock, not UcStats::gpu_frames: that counts only with the upscaler's motion tracking on.
    std::atomic<u64> last_fault_ms{0};
    static u64 SteadyMs() {
        return u64(std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count()) +
               1;
    }
private:
    RegionBits hot{};
    u32 num_hot = 0;
    std::chrono::steady_clock::time_point hot_since{};

    PageManager* tracker;
    VAddr cpu_addr = 0;
    RegionBits cpu;
    RegionBits gpu;
    /// Count of GPU writes marked in this region (offloaded readbacks; read under `lock`).
    u64 gpu_write_seq = 0;

public:
    [[nodiscard]] u64 GpuWriteSeq() const noexcept {
        return gpu_write_seq;
    }

private:
    RegionBits writeable;
    RegionBits readable;
};

} // namespace VideoCore
