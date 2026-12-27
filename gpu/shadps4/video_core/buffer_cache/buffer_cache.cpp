// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <array>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <bit>
#include <cstdlib>
#ifdef _WIN32
#include <io.h> // dw8port: _access (write window off file)
#else
#include <unistd.h>
#endif
#include <magic_enum/magic_enum.hpp>
#include "ucport_copy.h"
#include "ucport_toggles.h"
#include "common/alignment.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/buffer_cache_readback.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

namespace VideoCore {

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      memory_semaphore{instance} {
    {
        const char* fast = std::getenv("UC_FAST_READBACK");
        fast_readback = fast && fast[0] == '1';
        const char* direct = std::getenv("UC_DIRECT_READBACK");
        direct_readback = direct && direct[0] == '1';
    }
    {
        // dw8port: UC_PINNED_POOL=1 pins the particle vertex pool
        // (ServePinned); toggle PinnedVertexPool (bit 31) switches it off while the game runs.
        const char* pinned = std::getenv("UC_PINNED_POOL");
        pinned_pool_enabled = pinned && pinned[0] == '1';
        if (pinned_pool_enabled) {
            std::printf("Pinned vertex pool: enabled (UC_PINNED_POOL=1; toggle bit 31 = off)\n");
        }
    }
    {
        // dw8port (write window): parsed here, not in the fault handler
        // (no printing or allocation on a faulting guest thread). UC_WRITE_WINDOW=<KiB> (4..4096,
        // rounded up to a power of two) forces the window on; unset or 0 keeps the Uncharted
        // behaviour (UC_FAULT_WINDOW, 256 KiB, active only with toggle bit 65536 clear).
        const char* env = std::getenv("UC_WRITE_WINDOW");
        const u64 kib = env ? std::strtoull(env, nullptr, 10) : 0;
        if (kib != 0) {
            write_window_forced = true;
            write_window_bytes = std::bit_ceil(std::clamp<u64>(kib, 4, 4096)) * 1024;
        } else {
            const char* legacy = std::getenv("UC_FAULT_WINDOW");
            const u64 legacy_kib = legacy ? std::strtoull(legacy, nullptr, 10) : 256;
            write_window_bytes = std::bit_ceil(std::clamp<u64>(legacy_kib, 4, 1024)) * 1024;
        }
        if (write_window_forced) {
            if (const char* off = std::getenv("UC_WRITE_WINDOW_OFF_FILE"); off && off[0]) {
                write_window_off_file = off;
            } else if (const char* user = std::getenv("UC_GPU_USER_DIR"); user && user[0]) {
                write_window_off_file = std::string(user) + "/write_window_off";
            }
            std::printf("Write window: %llu KiB around every guest write fault (UC_WRITE_WINDOW; "
                        "off while %s exists)\n",
                        static_cast<unsigned long long>(write_window_bytes >> 10),
                        write_window_off_file.empty() ? "(no off file)"
                                                      : write_window_off_file.c_str());
        }
    }
    // Offloaded readbacks with precise readbacks; UC_READBACK_OFFLOAD=0 keeps the GPU thread path.
    if (EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise) {
        const char* offload = std::getenv("UC_READBACK_OFFLOAD");
        readback_offload = !offload || offload[0] != '0';
        std::printf("Readbacks: precise, %s\n", readback_offload ? "offloaded" : "on the GPU thread");
    }
    while (arena_page_bits > MIN_ARENA_PAGE_BITS &&
           (u64{2} << arena_page_bits) > instance.GetMaxBufferSize()) {
        --arena_page_bits;
    }
    arena_page_size = u64{1} << arena_page_bits;
    num_arena_pages = u64{1} << (ADDRESS_SPACE_BITS - arena_page_bits);
    if (arena_page_bits != MAX_ARENA_PAGE_BITS) {
        LOG_INFO(Render_Vulkan, "Buffer arenas of {} MiB (driver buffer limit {} MiB)",
                 arena_page_size >> 20, instance.GetMaxBufferSize() >> 20);
    }
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = arena_page_size,
        .usage = ARENA_USAGE,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = arena_page_size / block_size;
    blocks_per_arena_page_shift = arena_page_bits - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * num_arena_pages) * sizeof(vk::DeviceAddress);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * num_arena_pages);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
    InitSharedBuffers(); // ucport: UC_SHARED_BUFFERS / UC_HOT_READBACK (all off by default)
}

BufferCache::~BufferCache() = default;

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    UcStats::fault_touch |= 4;
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        UcStats::fault_touch |= 2;
        ReadMemory(device_addr, size, true, assume_locks);
    });
}

// ucport: the game fills its per-frame buffers (constants, skinning output) sequentially and
// every 4 KiB page cost a protection fault (~110k/s in Hunter's Nightmare, a fifth of each
// render worker's time in the kernel). A fault unprotects the aligned window around it instead;
// pages marked CPU-modified without being written only cost an upload when bound.
// Item: context = BufferCache, source = guest address, destination = host pointer, size,
// extra = the Buffer whose mapping holds the destination (flushed after the copy).
void BufferCache::RunGuestCopy(const UcCopy::Item& item) {
    auto* cache = static_cast<BufferCache*>(item.context);
    auto* dst = reinterpret_cast<u8*>(item.destination);
    cache->memory->CopySparseMemory(item.source, dst, item.size);
    auto* buffer = reinterpret_cast<Buffer*>(item.extra);
    buffer->Flush(dst - buffer->mapped_data.data(), item.size);
}

// Small guest copies run on the recording thread (it spins for work: no wakeup, and it is
// idle most of the time); PoolSmallCopies (toggle 524288) batches them for the copy threads.
void BufferCache::SmallGuestCopy(const UcCopy::Item& item) {
    if (scheduler.IsRecordingDeferred() && !UcToggle::Disabled(UcToggle::PoolSmallCopies)) {
        scheduler.RecordHostCopy([item] { item.run(item); });
        return;
    }
    UcCopy::QueueCopy(item);
}

// dw8port: the off file is checked at most every 250 ms (one clock read per fault otherwise);
// _access/access take no allocation, safe on a faulting guest thread's stack.
bool BufferCache::WriteWindowOff() {
    if (write_window_off_file.empty()) {
        return false;
    }
    const u64 now = RegionManager::SteadyMs();
    u64 last = write_window_poll_ms.load(std::memory_order_relaxed);
    if (now - last >= 250 &&
        write_window_poll_ms.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
#ifdef _WIN32
        const bool off = _access(write_window_off_file.c_str(), 0) == 0;
#else
        const bool off = access(write_window_off_file.c_str(), F_OK) == 0;
#endif
        write_window_off.store(off, std::memory_order_relaxed);
    }
    return write_window_off.load(std::memory_order_relaxed);
}

void BufferCache::ExtendWriteFault(VAddr device_addr) {
    const u64 window = write_window_bytes;
    if (window <= TRACKER_BYTES_PER_PAGE) {
        return;
    }
    if (write_window_forced) {
        // dw8port (UC_WRITE_WINDOW): on regardless of toggle bit 65536; the off file is the
        // live switch.
        if (WriteWindowOff()) {
            return;
        }
    } else if (UcToggle::Disabled(UcToggle::FaultWindow)) {
        return;
    }
    memory_tracker->ExtendWriteFault(Common::AlignDown(device_addr, window), window);
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    // ucport (shared buffers / hot readbacks): a guest thread's access that hit GPU data.
    if (share_tracking && !assume_locks) {
        NoteHotCpuAccess(device_addr, size, is_write);
    }
    // ucport (UC_FAULT_DOWNLOAD_KB): such writes take the wide download below.
    const bool wide = fault_download_bytes != 0 && is_write;
    if (readback_offload && !assume_locks && !wide &&
        OffloadReadback(device_addr, size, is_write)) {
        return;
    }
    const auto flush_request = [this, device_addr, size, is_write] {
        const u32 first_block = device_addr >> block_shift;
        const u32 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);

        // GPU-modified ranges come as many small scattered islands,
        // so the download is widened to a window around the request
        // ucport: from dw8xl-pc-port f4dfa33: UC_FAULT_DOWNLOAD_KB sets this window (each such
        // download waits for the GPU; only GPU-modified bytes are copied, whatever the window).
        const u64 window_size = fault_download_bytes ? fault_download_bytes : READBACK_WINDOW_SIZE;
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
        const VAddr window_start =
            std::max<VAddr>(Common::AlignDown(device_addr, window_size), arena->cpu_addr);
        const VAddr window_end = std::min<VAddr>(
            std::max<VAddr>(window_start + window_size, device_addr + size), arena_end);
        DownloadMemory(arena, window_start, window_end - window_start);
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
    };
    if (assume_locks) {
        flush_request();
    } else {
        liverpool->SendCommand<true>(std::move(flush_request));
    }
}

u64 BufferCache::CollectDownloads(const Buffer* arena, VAddr device_addr, u64 size,
                                  DownloadCopies& copies) {
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
    });
    return total_size_bytes;
}

// ucport: struct BufferCache::Readback is in buffer_cache_readback.h.

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size) {
    if (readback_offload) {
        // A pending offloaded readback owns the GPU modified pages of its window until done.
        std::unique_lock lk{readback_mutex};
        readback_cv.wait(lk, [&] { return !IsReadbackPending(device_addr, size); });
        MergeReadbackReturns();
    }
    DownloadCopies copies;
    const VAddr arena_base = arena->cpu_addr;
    const u64 total_size_bytes = CollectDownloads(arena, device_addr, size, copies);
    if (total_size_bytes == 0) {
        return;
    }
    const auto download = staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    // ucport: when the GPU has finished the range's last write, copy it on the readback queue
    // instead of flushing the frame being recorded and waiting for all of it.
    bool fast = false;
    if (fast_readback && instance.GetReadbackQueue()) {
        const u64 mask = (1ull << (ADDRESS_SPACE_BITS - 19)) - 1;
        u64 written = 0;
        bool known = true;
        for (u64 w = device_addr >> 19; w <= (device_addr + size - 1) >> 19; ++w) {
            const u64 tick = window_write_ticks[w & mask].load(std::memory_order_relaxed);
            known &= tick != 0;
            written = std::max(written, tick);
        }
        auto* semaphore = scheduler.GetWorkSemaphore();
        semaphore->Refresh();
        if (known && semaphore->IsFree(written)) {
            Readback job{};
            job.copies = copies;
            job.staging = download;
            const int slot = RecordFastReadback(job, arena, written);
            if (slot >= 0) {
                {
                    UcStats::Timer timer{UcStats::t_fast_wait};
                    (void)instance.GetDevice().waitForFences(*fast_slots[slot].fence, true,
                                                             UINT64_MAX);
                }
                fast_slots[slot].busy.store(false, std::memory_order_release);
                fast = true;
            }
        }
    }
    if (fast) {
        UcStats::download_fast.fetch_add(1, std::memory_order_relaxed);
    } else {
        UcStats::download_drain.fetch_add(1, std::memory_order_relaxed);
        runtime.CopyBuffer(arena, download.buffer, copies);
        scheduler.Finish();
    }

    download.buffer->Invalidate(download.offset, download.size);
    for (const auto& copy : copies) {
        auto* dst_addr = std::bit_cast<u8*>(arena_base + copy.srcOffset);
        memory->TryWriteBacking(dst_addr, download.mapped + (copy.dstOffset - download.offset),
                                copy.size);
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
}

int BufferCache::RecordFastReadback(Readback& job, const Buffer* arena, u64 written_tick) {
    const auto device = instance.GetDevice();
    if (!fast_pool) {
        fast_pool = Vulkan::Check(device.createCommandPoolUnique({
            .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
            .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex(),
        }));
        const auto buffers = Vulkan::Check(device.allocateCommandBuffers({
            .commandPool = *fast_pool,
            .level = vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = u32(fast_slots.size()),
        }));
        for (size_t i = 0; i < fast_slots.size(); ++i) {
            fast_slots[i].cmdbuf = buffers[i];
            fast_slots[i].fence = Vulkan::Check(device.createFenceUnique({}));
        }
    }
    for (int i = 0; i < int(fast_slots.size()); ++i) {
        auto& slot = fast_slots[i];
        if (slot.busy.load(std::memory_order_acquire)) {
            continue;
        }
        slot.busy.store(true, std::memory_order_relaxed);
        (void)device.resetFences(*slot.fence);
        const auto cmdbuf = slot.cmdbuf;
        (void)cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        cmdbuf.copyBuffer(arena->Handle(), job.staging.buffer->Handle(),
                          vk::ArrayProxy<const vk::BufferCopy>(u32(job.copies.size()),
                                                               job.copies.data()));
        const vk::MemoryBarrier2 to_host{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
        (void)cmdbuf.end();
        // The graphics queue's writes up to the window's last one are visible to the copy.
        const vk::Semaphore timeline = scheduler.GetWorkSemaphore()->Handle();
        const vk::TimelineSemaphoreSubmitInfo timeline_info{
            .waitSemaphoreValueCount = 1,
            .pWaitSemaphoreValues = &written_tick,
        };
        const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
        const vk::SubmitInfo submit{
            .pNext = &timeline_info,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &timeline,
            .pWaitDstStageMask = &wait_stage,
            .commandBufferCount = 1,
            .pCommandBuffers = &cmdbuf,
        };
        std::scoped_lock queue_lock{readback_queue_mutex};
        if (instance.GetReadbackQueue().submit(submit, *slot.fence) != vk::Result::eSuccess) {
            slot.busy.store(false, std::memory_order_release);
            return -1;
        }
        return i;
    }
    return -1;
}

bool BufferCache::TryDirectReadback(VAddr window) {
    if (!direct_readback || !instance.GetReadbackQueue() || !pipe_idle || !pipe_idle()) {
        return false;
    }
    const u64 mask = (1ull << (ADDRESS_SPACE_BITS - 19)) - 1;
    const u64 written = window_write_ticks[(window >> 19) & mask].load(std::memory_order_relaxed);
    auto* semaphore = scheduler.GetWorkSemaphore();
    semaphore->Refresh();
    if (written == 0 || !semaphore->IsFree(written)) {
        return false;
    }
    const Buffer* arena = address_space[(window >> block_shift) >> blocks_per_arena_page_shift];
    if (!arena || !arena->IsInBounds(window, READBACK_WINDOW_SIZE)) {
        return false;
    }
    int slot = -1;
    for (int i = 0; i < int(direct_slots.size()); ++i) {
        bool expected = false;
        if (direct_busy[i].compare_exchange_strong(expected, true, std::memory_order_acquire)) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return false;
    }
    {
        std::scoped_lock lk{readback_mutex};
        if (IsReadbackPending(window, READBACK_WINDOW_SIZE)) {
            direct_busy[slot].store(false, std::memory_order_release);
            return false;
        }
        pending_readbacks.push_back(window);
    }
    // The GPU modified ranges of the window (pages), left marked until the copy is written back.
    boost::container::small_vector<vk::BufferCopy, 8> copies;
    memory_tracker->ForEachDownloadRange<false>(window, READBACK_WINDOW_SIZE,
                                                [&](u64 address, u64 size) {
                                                    copies.push_back({address - arena->cpu_addr,
                                                                      address - window, size});
                                                });
    const u64 write_seq = memory_tracker->GpuWriteSeq(window, READBACK_WINDOW_SIZE);
    bool ok = true;
    auto& s = direct_slots[slot];
    if (!copies.empty()) {
        const auto device = instance.GetDevice();
        {
            std::scoped_lock queue_lock{readback_queue_mutex};
            if (!direct_pool) {
                direct_pool = Vulkan::Check(device.createCommandPoolUnique({
                    .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
                    .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex(),
                }));
                const auto buffers = Vulkan::Check(device.allocateCommandBuffers({
                    .commandPool = *direct_pool,
                    .level = vk::CommandBufferLevel::ePrimary,
                    .commandBufferCount = u32(direct_slots.size()),
                }));
                for (size_t i = 0; i < direct_slots.size(); ++i) {
                    direct_slots[i].cmdbuf = buffers[i];
                    direct_slots[i].fence = Vulkan::Check(device.createFenceUnique({}));
                }
            }
            if (!s.staging) {
                s.staging = std::make_unique<Buffer>(instance, 0, READBACK_WINDOW_SIZE,
                                                     MemoryType::HostCached, "Direct readback");
            }
            (void)device.resetFences(*s.fence);
            (void)s.cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
            s.cmdbuf.copyBuffer(arena->Handle(), s.staging->Handle(),
                                vk::ArrayProxy<const vk::BufferCopy>(u32(copies.size()),
                                                                     copies.data()));
            const vk::MemoryBarrier2 to_host{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
            };
            s.cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
            (void)s.cmdbuf.end();
            const vk::Semaphore timeline = semaphore->Handle();
            const vk::TimelineSemaphoreSubmitInfo timeline_info{
                .waitSemaphoreValueCount = 1,
                .pWaitSemaphoreValues = &written,
            };
            const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
            const vk::SubmitInfo submit{
                .pNext = &timeline_info,
                .waitSemaphoreCount = 1,
                .pWaitSemaphores = &timeline,
                .pWaitDstStageMask = &wait_stage,
                .commandBufferCount = 1,
                .pCommandBuffers = &s.cmdbuf,
            };
            ok = instance.GetReadbackQueue().submit(submit, *s.fence) == vk::Result::eSuccess;
        }
        if (ok) {
            (void)device.waitForFences(*s.fence, true, UINT64_MAX);
            s.staging->Invalidate(0, READBACK_WINDOW_SIZE);
            for (const auto& copy : copies) {
                memory->TryWriteBacking(std::bit_cast<u8*>(window + copy.dstOffset),
                                        s.staging->mapped_data.data() + copy.dstOffset,
                                        copy.size);
            }
            (void)memory_tracker->TryUnmarkRegionAsGpuModified(window, READBACK_WINDOW_SIZE,
                                                               write_seq);
        }
    }
    direct_busy[slot].store(false, std::memory_order_release);
    {
        std::scoped_lock lk{readback_mutex};
        std::erase(pending_readbacks, window);
    }
    readback_cv.notify_all();
    return ok;
}

bool BufferCache::OffloadReadback(VAddr device_addr, u64 size, bool is_write) {
    const VAddr window = Common::AlignDown(device_addr, READBACK_WINDOW_SIZE);
    if (device_addr + size > window + READBACK_WINDOW_SIZE) {
        return false;
    }
    // A request still GPU modified after two rounds of its own takes the synchronous download,
    // which copies and unmarks in one GPU thread command.
    for (u32 attempts = 0; attempts < 2;) {
        Readback job{.window = window};
        if (TryDirectReadback(window)) {
            ++attempts;
            UcStats::readback_direct.fetch_add(1, std::memory_order_relaxed);
        } else if (liverpool->SendCommand<true>([this, &job] { RecordReadback(job); }); job.busy) {
            // Another thread's readback of this window is in flight: wait for it.
            std::unique_lock lk{readback_mutex};
            readback_cv.wait(lk, [&] { return !IsReadbackPending(window, READBACK_WINDOW_SIZE); });
        } else {
            ++attempts;
            if (!job.copies.empty()) {
                if (job.fast_slot >= 0) {
                    auto& slot = fast_slots[job.fast_slot];
                    {
                        UcStats::Timer timer{UcStats::t_fast_wait};
                        (void)instance.GetDevice().waitForFences(*slot.fence, true, UINT64_MAX);
                    }
                    FinishReadback(job);
                    slot.busy.store(false, std::memory_order_release);
                } else {
                    scheduler.GetWorkSemaphore()->Wait(job.tick);
                    FinishReadback(job);
                }
            }
        }
        bool resolved = true;
        if (is_write) {
            // Marks the range CPU modified if it is GPU clean.
            memory_tracker->InvalidateRegion(device_addr, size, [&resolved] { resolved = false; });
        } else {
            resolved = !memory_tracker->IsRegionGpuModified(device_addr, size);
        }
        if (resolved) {
            return true;
        }
    }
    return false;
}

void BufferCache::RecordReadback(Readback& job) {
    {
        std::scoped_lock lk{readback_mutex};
        if (IsReadbackPending(job.window, READBACK_WINDOW_SIZE)) {
            job.busy = true;
            return;
        }
        MergeReadbackReturns();
    }
    const u64 block = job.window >> block_shift;
    const auto* arena = GetArena(block, block);
    const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
    const VAddr start = std::max<VAddr>(job.window, arena->cpu_addr);
    const VAddr end = std::min<VAddr>(job.window + READBACK_WINDOW_SIZE, arena_end);
    if (end <= start) {
        return;
    }
    const u64 total_size_bytes = CollectDownloads(arena, start, end - start, job.copies);
    if (total_size_bytes == 0) {
        return;
    }
    // Held until FinishReadback frees it; the pool reuses it once the GPU passes that release.
    job.staging = staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached, 0, true);
    for (auto& copy : job.copies) {
        copy.dstOffset += job.staging.offset;
    }
    job.arena_base = arena->cpu_addr;
    job.write_seq = memory_tracker->GpuWriteSeq(job.window, READBACK_WINDOW_SIZE);
    {
        // Measurement: could this readback have skipped the queue drain?
        const u64 mask = (1ull << (ADDRESS_SPACE_BITS - 19)) - 1;
        const u64 written = window_write_ticks[(job.window >> 19) & mask].load(std::memory_order_relaxed);
        auto* semaphore = scheduler.GetWorkSemaphore();
        semaphore->Refresh();
        if (written == 0) {
            UcStats::readback_unknown.fetch_add(1, std::memory_order_relaxed);
        } else if (semaphore->IsFree(written)) {
            UcStats::readback_done.fetch_add(1, std::memory_order_relaxed);
            if (fast_readback && instance.GetReadbackQueue()) {
                job.fast_slot = RecordFastReadback(job, arena, written);
                if (job.fast_slot >= 0) {
                    UcStats::readback_fast.fetch_add(1, std::memory_order_relaxed);
                    std::scoped_lock lk{readback_mutex};
                    pending_readbacks.push_back(job.window);
                    return;
                }
            }
        } else if (written < scheduler.CurrentTick()) {
            UcStats::readback_running.fetch_add(1, std::memory_order_relaxed);
        } else {
            UcStats::readback_recording.fetch_add(1, std::memory_order_relaxed);
        }
    }
    runtime.CopyBuffer(arena, job.staging.buffer, job.copies);
    job.tick = scheduler.CurrentTick();
    scheduler.Flush();
    std::scoped_lock lk{readback_mutex};
    pending_readbacks.push_back(job.window);
}

void BufferCache::FinishReadback(const Readback& job) {
    job.staging.Invalidate();
    // The write-back runs ahead of the verdict: other downloads of the window wait while this one
    // is pending, and a vetoed window stays GPU modified.
    for (const auto& copy : job.copies) {
        auto* dst_addr = std::bit_cast<u8*>(job.arena_base + copy.srcOffset);
        memory->TryWriteBacking(
            dst_addr, job.staging.mapped + (copy.dstOffset - job.staging.offset), copy.size);
    }
    const bool unmarked = memory_tracker->TryUnmarkRegionAsGpuModified(
        job.window, READBACK_WINDOW_SIZE, job.write_seq);
    {
        std::scoped_lock lk{readback_mutex};
        if (!unmarked) {
            for (const auto& copy : job.copies) {
                readback_returns.emplace_back(job.arena_base + copy.srcOffset, copy.size);
            }
        }
        std::erase(pending_readbacks, job.window);
    }
    readback_cv.notify_all();
    // The staging pool belongs to the GPU thread.
    liverpool->SendCommand([this, staging = job.staging] { staging_pool.FreeDeferred(staging); });
}

bool BufferCache::IsReadbackPending(VAddr addr, u64 size) const {
    return std::ranges::any_of(pending_readbacks, [&](VAddr window) {
        return window < addr + size && addr < window + READBACK_WINDOW_SIZE;
    });
}

void BufferCache::MergeReadbackReturns() {
    for (const auto& [addr, size] : readback_returns) {
        gpu_modified_ranges.Add(addr, size);
    }
    readback_returns.clear();
}

namespace {
// ucport: UC_BUFFER_STATS=1 — how buffer bindings reach the GPU, by guest region (256 MiB),
// printed every 5 s: small read-only copies into the stream buffer, arena bindings, and the
// bytes those re-upload after CPU writes. Input for engine-level short paths.
struct BufferStats {
    struct Region {
        u64 stream_count{}, stream_bytes{}, arena_count{}, arena_bytes{}, upload_bytes{};
    };
    std::map<u64, Region> regions;
    /// Hot window: frame of the last binding per 64 KiB block, and the distribution of the
    /// frames between uses (1, 2, 3, 4, 5-8, 9-16, 17+): the ring's reuse distance.
    std::unordered_map<u64, u64> last_use;
    std::array<u64, 7> reuse{};
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
    u64 calls = 0;
};
/// 256 MiB regions; 1 MiB inside the hot 0x104xxxxxxx window (the engine's frame data).
BufferStats& Stats();
void NoteHotUse(VAddr address, u32 size) {
    if ((address >> 28) != 0x104) {
        return;
    }
    auto& st = Stats();
    const u64 frame = UcStats::gpu_frames.load(std::memory_order_relaxed);
    for (u64 block = address >> 16; block <= (address + size - 1) >> 16; ++block) {
        auto [it, inserted] = st.last_use.try_emplace(block, frame);
        if (!inserted && it->second != frame) {
            const u64 d = frame - it->second;
            ++st.reuse[d <= 4 ? d - 1 : d <= 8 ? 4 : d <= 16 ? 5 : 6];
            it->second = frame;
        }
    }
}
u64 RegionKey(VAddr address) {
    return (address >> 28) == 0x104 ? (address >> 20) | (1ull << 40) : address >> 28;
}
bool BufferStatsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("UC_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    return enabled;
}
BufferStats& Stats() {
    static BufferStats stats;
    return stats;
}
void PrintBufferStats() {
    auto& st = Stats();
    if ((++st.calls & 4095) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - st.window).count();
    if (seconds < 5.0) {
        return;
    }
    std::printf("Buffer stats (%.1f s, per second): region, stream copies/bytes, arena bindings, "
                "re-uploaded bytes\n", seconds);
    std::printf("  hot window reuse distance in frames (1,2,3,4,5-8,9-16,17+): %llu %llu %llu %llu "
                "%llu %llu %llu\n",
                (unsigned long long)st.reuse[0], (unsigned long long)st.reuse[1],
                (unsigned long long)st.reuse[2], (unsigned long long)st.reuse[3],
                (unsigned long long)st.reuse[4], (unsigned long long)st.reuse[5],
                (unsigned long long)st.reuse[6]);
    st.reuse = {};
    for (const auto& [region, r] : st.regions) {
        const u64 base = (region >> 40) ? (region & ((1ull << 40) - 1)) << 20 : region << 28;
        if ((region >> 40) && r.stream_bytes + r.upload_bytes < 1e6 * seconds) {
            continue; // quiet MiB of the hot window
        }
        std::printf("  %#012llx: %8.0f copies %8.2f MB, %8.0f arena %8.2f MB bound, %8.2f MB uploads\n",
                    static_cast<unsigned long long>(base), r.stream_count / seconds,
                    r.stream_bytes / seconds / 1e6, r.arena_count / seconds,
                    r.arena_bytes / seconds / 1e6,
                    r.upload_bytes / seconds / 1e6);
    }
    st.regions.clear();
    st.window = now;
}
} // namespace

// dw8port (UC_SHARED_ORDER=3): GPU writes to shared memory, until the GPU has run them.
void BufferCache::NotePendingSharedWrite(VAddr begin, VAddr end) {
    // The command itself can land in the submission after the one open now.
    const u64 tick = scheduler.CurrentTick() + 1;
    for (auto& write : pending_shared_writes) {
        if (write.begin == begin && write.end == end) {
            write.tick = tick;
            return;
        }
    }
    if (pending_shared_writes.size() >= 256) {
        std::erase_if(pending_shared_writes,
                      [this](const auto& write) { return scheduler.IsFree(write.tick); });
    }
    pending_shared_writes.push_back({begin, end, tick});
}

bool BufferCache::SharedWritePending(VAddr begin, VAddr end) {
    bool pending = false;
    for (size_t i = 0; i < pending_shared_writes.size();) {
        const auto& write = pending_shared_writes[i];
        if (write.begin < end && begin < write.end) {
            if (!scheduler.IsFree(write.tick)) {
                pending = true;
                break;
            }
            pending_shared_writes[i] = pending_shared_writes.back();
            pending_shared_writes.pop_back();
            continue;
        }
        ++i;
    }
    return pending;
}

bool BufferCache::GuestIsCurrent(VAddr device_addr, u64 size) {
    return !memory_tracker->IsRegionGpuModified(device_addr, size) &&
           !SharedWritePending(device_addr, device_addr + size);
}

// A private copy of shared memory for a draw after the scene, taken as for memory that is not
// shared. Nothing when a GPU write to the range may still have to run (guest memory does not
// hold it yet), when an image owns the range, or when it is too large.
std::optional<std::pair<const Buffer*, u64>> BufferCache::LateSharedCopy(VAddr device_addr,
                                                                         u32 size,
                                                                         bool is_texel_buffer) {
    if (!UcSharedOrder::LateCopies()) {
        return std::nullopt;
    }
    const bool tracked = memory_tracker->IsRegionGpuModified(device_addr, size);
    const bool image = is_texel_buffer && SharedRangeIsImage(device_addr, size);
    if (tracked || image || SharedWritePending(device_addr, device_addr + size)) {
        (tracked ? UcSharedOrder::late_tracked
         : image ? UcSharedOrder::late_image
                 : UcSharedOrder::late_pending)
            .fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    const bool large = size > STREAM_THRESHOLD;
    if (large) {
        const u64 tick = scheduler.CurrentTick();
        if (late_copy_tick != tick) {
            late_copy_tick = tick;
            late_copy_bytes = 0;
            late_copies.clear();
        }
        // Within one submission only: the stream buffer keeps a copy for the submission that
        // was open when it was made.
        if (late_epoch != 0) {
            for (const auto& copy : late_copies) {
                if (copy.address == device_addr && copy.size == size && copy.epoch == late_epoch) {
                    return std::pair<const Buffer*, u64>{&stream_buffer, copy.offset};
                }
            }
        }
        if (late_epoch == 0 || size > LATE_COPY_MAX ||
            late_copy_bytes + size > LATE_COPY_BUDGET) {
            UcSharedOrder::late_big.fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        }
    }
    u64 offset = 0;
    std::optional<u64> reserved;
    if (!stream_buffer.mapped_data.empty() && !UcToggle::Disabled(UcToggle::DeferredStreamCopies)) {
        reserved = stream_buffer.Reserve(size, instance.UniformMinAlignment());
    }
    if (reserved) {
        offset = *reserved;
        SmallGuestCopy({
            .run = &RunGuestCopy,
            .context = this,
            .source = device_addr,
            .destination = reinterpret_cast<u64>(stream_buffer.mapped_data.data() + offset),
            .size = size,
            .extra = reinterpret_cast<u64>(static_cast<Buffer*>(&stream_buffer)),
        });
    } else {
        const auto [data, mapped] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        offset = mapped;
    }
    // Making room can submit (a full stream buffer): then the copy belongs to the new submission.
    if (large && scheduler.CurrentTick() == late_copy_tick) {
        late_copy_bytes += size;
        late_copies.push_back({device_addr, size, offset, late_epoch, late_copy_tick});
    }
    return std::pair<const Buffer*, u64>{&stream_buffer, offset};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer,
                                                        VAddr sync_addr, u64 sync_size) {
    // ucport (UC_SHARED_BUFFERS): a binding inside a shared region is that region's imported
    // guest memory: no upload, tracking or stream copy.
    // dw8port (UC_SHARED_ORDER=3): after the scene was submitted, read-only ranges are copied
    // instead (UcSharedOrder::scene_submitted), so that a fence does not wait for these draws.
    if (UcSharedOrder::scene_submitted && has_shared.load(std::memory_order_relaxed) &&
        InsideSharedSlow(device_addr, size)) {
        if (is_written) {
            UcSharedOrder::late_written.fetch_add(1, std::memory_order_relaxed);
        } else if (const auto copy = LateSharedCopy(device_addr, size, is_texel_buffer)) {
            UcSharedOrder::late_copied.fetch_add(1, std::memory_order_relaxed);
            return *copy;
        }
    }
    if (has_shared.load(std::memory_order_relaxed)) {
        if (const auto shared = SharedBinding(device_addr, size, is_written)) {
            if (UcSharedOrder::scene_submitted) {
                UcSharedOrder::late_shared.fetch_add(1, std::memory_order_relaxed);
                if (size > UcSharedOrder::late_shared_max.load(std::memory_order_relaxed)) {
                    UcSharedOrder::late_shared_max.store(size, std::memory_order_relaxed);
                }
            }
            if (!is_texel_buffer || is_written || !SharedRangeIsImage(device_addr, size)) {
                if (shared_check_on) [[unlikely]] { // dw8port (UC_SHARED_CHECK)
                    if (is_written) {
                        SharedCheckGpuWrite(device_addr, size);
                    } else {
                        SharedCheckSample(device_addr, size, sync_addr, sync_size);
                    }
                }
                return *shared;
            }
            // The range is an image's memory, which this binding reads from the image (below):
            // guest memory does not hold it, so the region ends.
            DropShared(device_addr, device_addr + size, true);
        }
    }
    const bool stats = BufferStatsEnabled();
    if (stats) {
        PrintBufferStats();
        NoteHotUse(device_addr, size);
    }
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    if (!is_written && size <= STREAM_THRESHOLD && !IsRegionGpuModified(device_addr, size)) {
        if (stats) {
            auto& region = Stats().regions[RegionKey(device_addr)];
            ++region.stream_count;
            region.stream_bytes += size;
        }
        // ucport: the guest data is copied on a copy thread, started now; submission and
        // guest-visible fences wait for it (Scheduler::WaitHostCopies).
        if (!stream_buffer.mapped_data.empty() &&
            !UcToggle::Disabled(UcToggle::DeferredStreamCopies)) {
            if (const auto offset = stream_buffer.Reserve(size, instance.UniformMinAlignment())) {
                SmallGuestCopy({
                    .run = &RunGuestCopy,
                    .context = this,
                    .source = device_addr,
                    .destination = reinterpret_cast<u64>(stream_buffer.mapped_data.data() + *offset),
                    .size = size,
                    .extra = reinterpret_cast<u64>(static_cast<Buffer*>(&stream_buffer)),
                });
                return {&stream_buffer, *offset};
            }
        }
        const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        return {&stream_buffer, offset};
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    const u64 uploaded_before = UcStats::buffer_upload_bytes.load(std::memory_order_relaxed);
    const bool narrowed = sync_size != 0 && !is_written && sync_addr >= device_addr &&
                          sync_addr + sync_size <= device_addr + size;
    // dw8port (PinnedVertexPool, UC_PINNED_POOL=1): the particle vertex
    // pool's pages stay writable and CPU modified; a draw's vertices come from a stream copy.
    if (pinned_pool_enabled && !is_written && !is_texel_buffer) {
        std::pair<const Buffer*, u64> served;
        if (ServePinned(device_addr, size, narrowed, sync_addr, sync_size, served)) {
            return served;
        }
    }
    // ucport (UC_SHARED_BUFFERS=2): large read-only ranges in memory that keeps faulting are
    // candidates for sharing (the particle vertex ring).
    if (shared_mode >= 2 && !is_written && !is_texel_buffer && size >= shared_vertex_min) {
        NoteVertexBinding(device_addr, size);
    }
    // dw8port (StreamingVertexRanges, from the fire spot plan 2026-10-21): a large vertex range in
    // memory the guest keeps writing (a write fault within 3 frames: the particle pool after the
    // Yellow Turban fire) uploads the draw's vertices unconditionally and leaves the tracker
    // alone: no clear, no re-protect, so the writer stops faulting on every page every frame.
    const bool streaming = narrowed && !is_texel_buffer && size >= (1u << 20) &&
                           sync_size <= (1u << 20) &&
                           !UcToggle::Disabled(UcToggle::StreamingVertexRanges) &&
                           memory_tracker->RecentlyFaulted(device_addr, size, 100) &&
                           !IsRegionGpuModified(sync_addr, sync_size);
    if (streaming) {
        boost::container::small_vector<vk::BufferCopy, 1> copies;
        copies.emplace_back(0, sync_addr, sync_size);
        if (Vulkan::FrameCapture::Active()) {
            Vulkan::FrameCapture::Upload(sync_addr, sync_size);
        }
        if (const Buffer* src = UploadCopies(arena, copies, sync_size)) {
            runtime.CopyBuffer(src, arena, copies);
        }
        UcStats::streaming_uploads.fetch_add(1, std::memory_order_relaxed);
        UcStats::streaming_bytes.fetch_add(sync_size, std::memory_order_relaxed);
    } else if (narrowed) {
        SynchronizeMemory(arena, sync_addr, sync_size, is_written, is_texel_buffer);
    } else {
        SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    }
    if (stats) {
        auto& region = Stats().regions[RegionKey(device_addr)];
        ++region.arena_count;
        region.arena_bytes += size;
        region.upload_bytes +=
            UcStats::buffer_upload_bytes.load(std::memory_order_relaxed) - uploaded_before;
    }
    if (!is_written && size >= (512u << 10)) {
        // dw8port: UC_READBACK_LOG=2 samples large read-only bindings (tag v, size in the rip
        // field): bindings much larger than a draw uses re-protect pages the guest is writing.
        static const bool sample_large = [] {
            const char* env = std::getenv("UC_READBACK_LOG");
            return env && env[0] == '2';
        }();
        static u64 large_count = 0;
        if (sample_large && large_count++ % 100 == 0) {
            const u32 n = UcStats::readback_sample_count.load(std::memory_order_relaxed);
            auto& sample = UcStats::readback_samples[n % 64];
            sample.addr = device_addr;
            sample.rip = size;
            std::memset(sample.code, 0, sizeof(sample.code));
            sample.code[0] = is_texel_buffer;
            const u32 synced = u32(std::min<u64>(sync_size, 0xFFFFFFFFu));
            std::memcpy(sample.code + 1, &synced, sizeof(synced)); // 0: the whole range
            sample.tag = 'v';
            UcStats::readback_sample_count.store(n + 1, std::memory_order_release);
        }
    }
    if (is_written) {
        gpu_modified_ranges.Add(device_addr, size);
        if (share_tracking) {
            NoteGpuWrite(device_addr, size); // ucport: shared buffers / hot readbacks
        }
        // dw8port: UC_READBACK_LOG=2 samples writable bindings too (tag w, the size in the rip
        // field): matched against the write faults of the guest's per-frame writes.
        static const bool sample_bindings = [] {
            const char* env = std::getenv("UC_READBACK_LOG");
            return env && env[0] == '2';
        }();
        if (sample_bindings) {
            static u64 count = 0;
            if (count++ % 500 == 0) {
                const u32 n = UcStats::readback_sample_count.load(std::memory_order_relaxed);
                auto& sample = UcStats::readback_samples[n % 64];
                sample.addr = device_addr;
                sample.rip = size;
                std::memset(sample.code, 0, sizeof(sample.code));
                sample.code[0] = is_texel_buffer;
                sample.tag = 'w';
                UcStats::readback_sample_count.store(n + 1, std::memory_order_release);
            }
        }
        static_assert(READBACK_WINDOW_SIZE == 1ull << 19);
        const u64 tick = scheduler.CurrentTick();
        const u64 mask = (1ull << (ADDRESS_SPACE_BITS - 19)) - 1;
        for (u64 w = device_addr >> 19; w <= (device_addr + size - 1) >> 19; ++w) {
            window_write_ticks[w & mask].store(tick, std::memory_order_relaxed);
        }
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    // ucport: shared memory may still be written by GPU work not yet run: copied on the GPU, in
    // order.
    if (IsRegionGpuModified(device_addr, size) ||
        (has_shared.load(std::memory_order_relaxed) && OverlapsShared(device_addr, size))) {
        return ObtainBuffer(device_addr, size, false);
    }
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    if (!UcToggle::Disabled(UcToggle::DeferredUploads)) {
        // ucport: texture data is copied on the copy threads (streaming: 100+ MB per frame);
        // the upload reads the staging only after submission, which waits for the copies.
        constexpr u64 Chunk = 1_MB;
        for (u64 offset = 0; offset < staging.size; offset += Chunk) {
            const UcCopy::Item item{
                .run = &RunGuestCopy,
                .context = this,
                .source = device_addr + offset,
                .destination = reinterpret_cast<u64>(staging.mapped + offset),
                .size = std::min(Chunk, staging.size - offset),
                .extra = reinterpret_cast<u64>(staging.buffer),
            };
            if (staging.size < Chunk) {
                SmallGuestCopy(item);
            } else {
                UcCopy::Async([item] { item.run(item); });
            }
        }
        return {staging.buffer, staging.offset};
    }
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    // ucport (UC_SHARED_BUFFERS): a shared region the GPU writes counts as GPU modified for the
    // callers' shortcuts (constant ring copies, CPU fills and copies, index reads): its memory
    // may still be written by GPU work not yet run, so they go through ObtainBuffer instead.
    if (has_shared_gpu.load(std::memory_order_relaxed) && OverlapsShared(addr, size, true)) {
        return true;
    }
    return memory_tracker->IsRegionGpuModified(addr, size);
}

void BufferCache::RefreshFromGuest(VAddr addr, size_t size, bool force) {
    if (memory_tracker->IsRegionGpuModified(addr, size)) {
        if (!force) {
            return;
        }
        // Guest memory becomes the current copy: the GPU mark goes first (a page both GPU and
        // CPU modified would be protected write-only, which is not a valid protection).
        memory_tracker->UnmarkRegionAsGpuModified(addr, size);
        gpu_modified_ranges.Subtract(addr, size);
    }
    memory_tracker->MarkRegionAsCpuModified(addr, size);
}

void BufferCache::ProcessFaultBuffer() {
    fault_manager->ProcessFaultBuffer();
}

void BufferCache::SynchronizeDmaBuffers() {
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (arena_page_bits - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        if (has_shared.load(std::memory_order_relaxed)) {
            SynchronizeOutsideShared(address_space[page], device_addr, size); // ucport
            continue;
        }
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    ASSERT_MSG(last_page - first_page <= 1,
               "Buffer request cannot span more than two VA arena pages");

    const auto* first_arena = address_space[first_page];
    const auto* last_arena = address_space[last_page];
    if (first_arena == last_arena) {
        if (!first_arena) {
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            const auto* new_arena =
                &arenas.emplace_back(instance, base_block << block_shift,
                                     num_pages << arena_page_bits, MemoryType::Sparse);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
        }
        return address_space[first_page];
    }

    LOG_WARNING(Render, "Migrating arena");

    const u64 first_addr = first_arena ? first_arena->cpu_addr : (first_page << arena_page_bits);
    const u64 first_size = first_arena ? first_arena->size_bytes : arena_page_size;
    const u64 last_size = last_arena ? last_arena->size_bytes : arena_page_size;

    const u64 base_block = first_addr >> block_shift;
    const u64 total_size = first_size + last_size;
    const u64 end_block = (first_addr + total_size) >> block_shift;
    auto* new_arena = &arenas.emplace_back(instance, first_addr, total_size, MemoryType::Sparse);
    auto* bind = BindsForArena(new_arena);
    resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
        const u64 start = std::max(base_block, backing.start);
        const u64 end = std::min(end_block, backing.end);
        bind->binds.push_back(vk::SparseMemoryBind{
            .resourceOffset = (start - base_block) << block_shift,
            .size = (end - start) << block_shift,
            .memory = backing.memory,
            .memoryOffset = backing.offset + ((start - backing.start) << block_shift),
        });
    });

    u64 base_page = first_addr >> arena_page_bits;
    for (u32 page = 0; page < (first_size >> arena_page_bits); ++page) {
        address_space[base_page + page] = new_arena;
    }
    base_page = last_page;
    for (u32 page = 0; page < (last_size >> arena_page_bits); ++page) {
        address_space[base_page + page] = new_arena;
    }
    return new_arena;
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }
    UcStats::Timer timer{UcStats::t_resident};

    const vk::MemoryAllocateInfo alloc_info = {
        .allocationSize = resident_blocks << block_shift,
        .memoryTypeIndex = arena_memory_type_index,
    };
    const auto device_memory = Vulkan::Check(instance.GetDevice().allocateMemory(alloc_info));

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    u64 memory_offset{};
    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = memory_offset;
        resident_ranges.Add(backing);

        LOG_INFO(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        });
        memory_offset += bind.size;

        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    const Buffer* src_buffer{};
    memory_tracker->ForEachUploadRange(
        device_addr, size, is_written,
        [&](u64 addr, u64 size) {
            if (Vulkan::FrameCapture::Active()) {
                Vulkan::FrameCapture::Upload(addr, size); // draw records: guest uploads
            }
            if (!UcToggle::PageFix()) {
                copies.emplace_back(total_size_bytes, addr, size);
                total_size_bytes += size;
                return;
            }
            // ucport: a CPU-modified page may also hold bytes the GPU wrote (4-byte GDS counter
            // copies land on the pages of CPU-written constants): those keep the GPU's data,
            // the guest copy of them is stale until a readback. The rest uploads as before.
            u64 kept = 0;
            gpu_modified_ranges.ForEachNotInRange(addr, size, [&](VAddr part, size_t n) {
                copies.emplace_back(total_size_bytes, part, n);
                total_size_bytes += n;
                kept += n;
            });
            UcStats::upload_gpu_bytes_skipped.fetch_add(size - kept, std::memory_order_relaxed);
        },
        [&] { src_buffer = UploadCopies(arena, copies, total_size_bytes); });

    if (src_buffer) {
        runtime.CopyBuffer(src_buffer, arena, copies);
    }
    if (is_texel_buffer && !is_written) {
        return SynchronizeMemoryFromImage(arena, device_addr, size);
    }
    return false;
}

const Buffer* BufferCache::UploadCopies(const Buffer* arena, std::span<vk::BufferCopy> copies,
                                        size_t total_size_bytes) {
    if (copies.empty()) {
        return nullptr;
    }
    UcStats::buffer_upload_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
    // ucport: the guest memory is copied into staging on the copy threads, started now in
    // groups of about 1 MiB; submission and guest-visible fences wait for them
    // (Scheduler::WaitHostCopies).
    if (!UcToggle::Disabled(UcToggle::DeferredUploads) && total_size_bytes < 1_MB) {
        // Small uploads join the calling thread's batch.
        for (auto& copy : copies) {
            SmallGuestCopy({
                .run = &RunGuestCopy,
                .context = this,
                .source = copy.dstOffset,
                .destination = reinterpret_cast<u64>(staging.mapped + copy.srcOffset),
                .size = copy.size,
                .extra = reinterpret_cast<u64>(staging.buffer),
            });
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        return staging.buffer;
    }
    if (!UcToggle::Disabled(UcToggle::DeferredUploads)) {
        struct HostCopy {
            VAddr source;
            u8* destination;
            u64 size;
        };
        using Group = boost::container::small_vector<HostCopy, 8>;
        auto group = std::make_shared<Group>();
        u64 group_bytes = 0;
        const auto launch = [&] {
            UcCopy::Async([group, memory = memory, staging] {
                for (const auto& copy : *group) {
                    memory->CopySparseMemory(copy.source, copy.destination, copy.size);
                }
                staging.Flush();
            });
        };
        for (auto& copy : copies) {
            group->push_back({copy.dstOffset, staging.mapped + copy.srcOffset, copy.size});
            group_bytes += copy.size;
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
            if (group_bytes >= 1_MB) {
                launch();
                group = std::make_shared<Group>();
                group_bytes = 0;
            }
        }
        if (!group->empty()) {
            launch();
        }
        return staging.buffer;
    }
    const auto copy = [&](std::size_t i) {
        memory->CopySparseMemory(copies[i].dstOffset, staging.mapped + copies[i].srcOffset,
                                 copies[i].size);
    };
    if (total_size_bytes >= 2_MB && copies.size() > 1) {
        UcCopy::ParallelFor(copies.size(), copy);
    } else {
        for (std::size_t i = 0; i < copies.size(); ++i) {
            copy(i);
        }
    }
    for (auto& copy : copies) {
        copy.srcOffset += staging.offset;
        copy.dstOffset -= arena->cpu_addr;
    }
    staging.Flush();
    return staging.buffer;
}

bool BufferCache::SyncImageToBuffer(VAddr addr, u32 size) {
    if (!texture_cache.FindImageFromRange(addr, size)) {
        return false;
    }
    const auto [arena, offset] = ObtainBuffer(addr, size, true);
    return SynchronizeMemoryFromImage(arena, addr, size);
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    if (auto type = texture_cache.IsMeta(device_addr)) {
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
    }
    // ucport: most texel buffers alias no image; remember misses until images change.
    const u64 generation = texture_cache.RegistryGeneration();
    auto& miss = image_miss_cache[((device_addr >> 6) ^ size * 0x9E3779B1u) % image_miss_cache.size()];
    if (miss.address == device_addr && miss.size == size && miss.generation == generation &&
        !UcToggle::Disabled(UcToggle::TextureBindingMemo)) {
        return false;
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        miss = {device_addr, size, generation};
        return false;
    }
    // ucport: the lookups above only read what the texture binding helper leaves alone; the
    // copy below changes image state, so the helper finishes first.
    runtime.BeforeImageAccess();
    Image& image = texture_cache.GetImage(image_id);
    ASSERT_MSG(device_addr == image.info.guest_address,
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.guest_address);
    const u64 arena_offset = arena->Offset(device_addr);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    return true;
}

// dw8port (PinnedVertexPool): Dynasty Warriors 8's particle system rewrites
// a 2.6 MB vertex ring every frame and binds it for each of its ~1,500 draws: mostly whole from the
// ring base, otherwise from the batch's first vertex to the ring's end (282 distinct base/size
// pairs sampled); the page tracking cost the writer a protection fault per 4 KiB page per frame
// (~500 per frame in the Chang Shan fire, 31-37k/s). A large read-only vertex range whose memory
// keeps faulting is pinned: its pages stay writable and CPU modified (RegionManager::Pin), and the
// tracked path never sees it (it would upload every permanently dirty pinned page in range on each
// draw: 1.5-4.7 M pages/s in the first version). Instead each pinned range has one MIRROR per
// guest frame in the stream buffer, filled incrementally: a draw copies only the bytes it reads
// (its narrowed vertex range, else its whole binding) that are not mirrored yet, and every binding
// inside the range points at the mirror with its offset. Bytes copied per frame <= the extent the
// game wrote. (Fix 2 copied per draw, whole bindings when not narrowed: 13.5 GB/s.) A range that
// faults in PIN_HITS windows at least 80 ms apart is a per-frame writer (a mesh written once at
// load faults in one window only); a binding belongs to a range's ring when it overlaps it and
// ends within PIN_SAME_END of its end (the ring's buffers are adjacent: overlap alone merged them
// and their neighbours in fix 2).
bool BufferCache::ServePinned(VAddr device_addr, u32 size, bool narrowed, VAddr sync_addr,
                              u64 sync_size, std::pair<const Buffer*, u64>& out) {
    if (UcToggle::Disabled(UcToggle::PinnedVertexPool)) {
        // Switched off while running: the pages stay CPU modified, so their next tracked upload
        // copies and re-protects them, back to the usual path. Candidates start over.
        for (const auto& range : pinned_ranges) {
            if (range.pinned) {
                memory_tracker->UnpinRegion(range.base, range.size);
                UcStats::pinned_ranges.fetch_sub(1, std::memory_order_relaxed);
                std::printf("Pinned vertex pool: %#llx released (toggle)\n",
                            static_cast<unsigned long long>(range.base));
            }
        }
        pinned_ranges.clear();
        return false;
    }
    const VAddr end = device_addr + size;
    // What the draw reads: the narrowed vertex range, else the whole binding.
    const VAddr copy_addr = narrowed ? sync_addr : device_addr;
    const VAddr copy_end = copy_addr + (narrowed ? sync_size : size);
    const auto same_ring = [&](const PinnedRange& r) {
        const VAddr r_end = r.base + r.size;
        const u64 shift = r_end > end ? r_end - end : end - r_end;
        return shift <= PIN_SAME_END && device_addr < r_end && r.base < end;
    };
    const u64 now = RegionManager::SteadyMs();
    // The pinned range the read bytes touch (the first; rings do not overlap by more than a few
    // bytes, and a copy range inside one ring touches no other).
    PinnedRange* range = nullptr;
    for (auto& r : pinned_ranges) {
        if (r.pinned && copy_addr < r.base + r.size && r.base < copy_end) {
            range = &r;
            if (copy_addr >= r.base && copy_end <= r.base + r.size) {
                break;
            }
        }
    }
    if (!range) {
        // Not pinned. Candidates: large narrowed vertex ranges in memory that keeps faulting.
        if (size < PIN_MIN_SIZE || !narrowed) {
            return false;
        }
        auto it = std::ranges::find_if(pinned_ranges, [&](const PinnedRange& r) {
            return !r.pinned && same_ring(r);
        });
        if (it == pinned_ranges.end()) {
            if (!memory_tracker->RecentlyFaulted(device_addr, size, 100)) {
                return false;
            }
            if (pinned_ranges.size() >= MAX_PINNED) {
                // Replace the stalest candidate; pinned ranges stay.
                auto victim = pinned_ranges.end();
                for (auto c = pinned_ranges.begin(); c != pinned_ranges.end(); ++c) {
                    if (!c->pinned &&
                        (victim == pinned_ranges.end() || c->last_hit_ms < victim->last_hit_ms)) {
                        victim = c;
                    }
                }
                if (victim == pinned_ranges.end()) {
                    return false;
                }
                pinned_ranges.erase(victim);
            }
            pinned_ranges.push_back({device_addr, size, now, 1, false});
            return false;
        }
        PinnedRange& cand = *it;
        // The same ring bound from another base: the candidate covers the union.
        const VAddr base = std::min(cand.base, device_addr);
        const VAddr cand_end = std::max(cand.base + cand.size, end);
        if (cand_end - base <= PIN_MAX_RANGE) {
            cand.base = base;
            cand.size = cand_end - base;
        }
        if (!memory_tracker->RecentlyFaulted(cand.base, cand.size, 100)) {
            cand.hits = 0; // a one-time writer (load): not a candidate until it faults again
            return false;
        }
        if (now - cand.last_hit_ms >= 80) {
            ++cand.hits;
            cand.last_hit_ms = now;
        }
        if (cand.hits < PIN_HITS) {
            return false;
        }
        if (IsRegionGpuModified(cand.base, cand.size)) {
            cand.hits = 0;
            return false;
        }
        memory_tracker->PinRegion(cand.base, cand.size);
        cand.pinned = true;
        UcStats::pinned_ranges.fetch_add(1, std::memory_order_relaxed);
        std::printf("Pinned vertex pool: %#llx + %llu bytes (faulting for %u windows; %llu pages "
                    "pinned)\n",
                    static_cast<unsigned long long>(cand.base),
                    static_cast<unsigned long long>(cand.size), cand.hits,
                    static_cast<unsigned long long>(UcStats::pinned_pages.load()));
        range = &cand;
    }
    VAddr r_end = range->base + range->size;
    bool inside = copy_addr >= range->base && copy_end <= r_end && device_addr >= range->base;
    if (!inside && narrowed && size >= PIN_MIN_SIZE && same_ring(*range)) {
        // The ring bound from below the pinned range: grow down over it (new whole pages pinned).
        const VAddr base = std::min(range->base, device_addr);
        const VAddr grown_end = std::max(r_end, end);
        if (grown_end - base <= PIN_MAX_RANGE && !IsRegionGpuModified(base, grown_end - base)) {
            memory_tracker->PinRegion(base, grown_end - base);
            range->base = base;
            range->size = grown_end - base;
            range->mirror_frame = ~0ull; // the mirror's layout changed
            r_end = grown_end;
            inside = copy_addr >= range->base && copy_end <= r_end && device_addr >= range->base;
            std::printf("Pinned vertex pool: grown to %#llx + %llu bytes (%llu pages pinned)\n",
                        static_cast<unsigned long long>(range->base),
                        static_cast<unsigned long long>(range->size),
                        static_cast<unsigned long long>(UcStats::pinned_pages.load()));
        }
    }
    // Mirror of the range for this guest frame (one per range per frame; the triple-buffered ring
    // is not rewritten within a frame). Reserved whole so every binding inside has a fixed offset;
    // bytes are copied as draws need them.
    const u64 frame = UcStats::guest_flips.load(std::memory_order_relaxed);
    if (inside && range->mirror_frame != frame) {
        const auto mapped = stream_buffer.Map(range->size, 64);
        if (!mapped.first) {
            inside = false;
        } else {
            stream_buffer.Commit();
            range->mirror_frame = frame;
            range->mirror_offset = mapped.second;
            range->mirror_lo = copy_addr;
            range->mirror_hi = copy_addr;
            UcStats::pinned_mirrors.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (inside) {
        const auto copy = [&](VAddr a, VAddr b) {
            if (b <= a) {
                return;
            }
            const u64 at = range->mirror_offset + (a - range->base);
            memory->CopySparseMemory(a, stream_buffer.mapped_data.data() + at, b - a);
            if (!stream_buffer.is_coherent) {
                stream_buffer.Flush(at, b - a);
            }
            if (Vulkan::FrameCapture::Active()) {
                Vulkan::FrameCapture::Upload(a, b - a);
            }
            UcStats::pinned_copies.fetch_add(1, std::memory_order_relaxed);
            UcStats::pinned_copy_bytes.fetch_add(b - a, std::memory_order_relaxed);
        };
        // Extend the mirrored window over the read bytes (gaps included, so a later draw inside
        // the window always finds current data).
        if (copy_addr < range->mirror_lo) {
            copy(copy_addr, range->mirror_lo);
            range->mirror_lo = copy_addr;
        }
        if (copy_end > range->mirror_hi) {
            copy(range->mirror_hi, copy_end);
            range->mirror_hi = copy_end;
        }
        out = {&stream_buffer, range->mirror_offset + (device_addr - range->base)};
        return true;
    }
    // Partly over a pinned range (another buffer sharing a page, or the mirror could not be
    // reserved): a private copy of the read bytes for this draw.
    const u64 copy_size = copy_end - copy_addr;
    if (copy_size > PIN_MAX_COPY) {
        UcStats::pinned_full_uploads.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // The offset returned is the binding base's (ResolveVertexBuffers adds each stream's offset
    // inside the range), so the copy sits `delta` bytes into the reservation whenever the
    // stream buffer's cursor is below delta (after a wrap: one padded copy per wrap).
    const u64 delta = copy_addr - device_addr;
    u64 pad = 0;
    auto mapped = stream_buffer.Map(copy_size, 64);
    for (int attempt = 0; mapped.first && mapped.second + pad < delta && attempt < 3; ++attempt) {
        pad = delta - mapped.second;
        mapped = stream_buffer.Map(pad + copy_size, 64);
    }
    if (!mapped.first || mapped.second + pad < delta) {
        UcStats::pinned_full_uploads.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (Vulkan::FrameCapture::Active()) {
        Vulkan::FrameCapture::Upload(copy_addr, copy_size);
    }
    memory->CopySparseMemory(copy_addr, mapped.first + pad, copy_size);
    stream_buffer.Commit();
    UcStats::pinned_private.fetch_add(1, std::memory_order_relaxed);
    UcStats::pinned_copy_bytes.fetch_add(copy_size, std::memory_order_relaxed);
    out = {&stream_buffer, mapped.second + pad - delta};
    return true;
}

void BufferCache::UnpinMemory(VAddr addr, u64 size) {
    for (auto it = pinned_ranges.begin(); it != pinned_ranges.end();) {
        if (it->base < addr + size && addr < it->base + it->size) {
            if (it->pinned) {
                memory_tracker->UnpinRegion(it->base, it->size);
                UcStats::pinned_ranges.fetch_sub(1, std::memory_order_relaxed);
                std::printf("Pinned vertex pool: %#llx released (unmapped)\n",
                            static_cast<unsigned long long>(it->base));
            }
            it = pinned_ranges.erase(it);
        } else {
            ++it;
        }
    }
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    auto submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
    ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");

    pending_binds.clear();
}

} // namespace VideoCore
