// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include "ucport_movie.h"
#include "ucport_cutscene.h"
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <vector>
#include <chrono>
#include <cstdio>
#include <time.h>
#ifndef _WIN32
#include <sys/resource.h>
#endif
#include "common/assert.h"
#include "ucport_toggles.h"
#include "ucport_frame_timeline.h"
#include "ucport_settings.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "common/debug.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/videoout/driver.h"
#include "core/libraries/videoout/videoout_error.h"
#include "imgui/renderer/imgui_core.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;
extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Vulkan {
extern std::atomic<u64> g_bb_compile_ns;
extern std::atomic<u32> g_bb_compiles;
} // namespace Vulkan

namespace Libraries::VideoOut {

constexpr static bool Is32BppPixelFormat(PixelFormat format) {
    switch (format) {
    case PixelFormat::A8R8G8B8Srgb:
    case PixelFormat::A8B8G8R8Srgb:
    case PixelFormat::A2R10G10B10:
    case PixelFormat::A2R10G10B10Srgb:
    case PixelFormat::A2R10G10B10Bt2020Pq:
        return true;
    default:
        return false;
    }
}

constexpr u32 PixelFormatBpp(PixelFormat pixel_format) {
    switch (pixel_format) {
    case PixelFormat::A16R16G16B16Float:
        return 8;
    default:
        return 4;
    }
}

VideoOutDriver::VideoOutDriver(u32 width, u32 height) {
    main_port.resolution.full_width = width;
    main_port.resolution.full_height = height;
    main_port.resolution.pane_width = width;
    main_port.resolution.pane_height = height;
    const char* separate = std::getenv("UC_PRESENT_THREAD");
    separate_swap = !(separate && separate[0] == '0');
    if (separate_swap) {
        swap_thread = std::jthread([&](std::stop_token token) { SwapThread(token); });
    }
    present_thread = std::jthread([&](std::stop_token token) { PresentThread(token); });
}

void VideoOutDriver::RunPresenter(std::function<void()> work, bool if_idle) {
    if (!separate_swap) {
        work();
        return;
    }
    {
        std::scoped_lock lock{swap_mutex};
        if (if_idle && (swap_busy || !swap_queue.empty())) {
            return; // a redraw of the last frame is pointless while frames are queued
        }
        swap_queue.push_back(std::move(work));
    }
    swap_cv.notify_one();
}

void VideoOutDriver::SwapThread(std::stop_token token) {
    Common::SetCurrentThreadName("uc:Present");
    while (true) {
        std::function<void()> work;
        {
            std::unique_lock lock{swap_mutex};
            swap_busy = false;
            if (!swap_cv.wait(lock, token, [this] { return !swap_queue.empty(); })) {
                return;
            }
            work = std::move(swap_queue.front());
            swap_queue.pop_front();
            swap_busy = true;
        }
        work();
    }
}

VideoOutDriver::~VideoOutDriver() = default;

int VideoOutDriver::Open(const ServiceThreadParams* params) {
    if (main_port.is_open) {
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }
    main_port.is_open = true;
    liverpool->SetVoPort(&main_port);
    return 1;
}

void VideoOutDriver::Close(s32 handle) {
    std::scoped_lock lock{mutex};

    // Mark as closed
    main_port.is_open = false;
    main_port.flip_rate = 0;
    main_port.prev_index = -1;

    // Clear port information
    std::memset(main_port.buffer_labels.data(), 0, sizeof(main_port.buffer_labels));
    std::memset(main_port.groups.data(), 0, sizeof(main_port.groups));
    std::memset(&main_port.vblank_status, 0, sizeof(main_port.vblank_status));
    main_port.flip_status = FlipStatus{};

    // Re-initialize buffers
    std::memset(main_port.buffer_slots.data(), 0, sizeof(main_port.buffer_slots));
    for (auto& buffer : main_port.buffer_slots) {
        buffer.group_index = -1;
    }

    // Clear events
    for (auto event : main_port.flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.flip_events.clear();
    for (auto event : main_port.vblank_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.vblank_events.clear();
}

VideoOutPort* VideoOutDriver::GetPort(int handle) {
    if (handle != 1) [[unlikely]] {
        return nullptr;
    }
    return &main_port;
}

int VideoOutDriver::RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses,
                                    s32 bufferNum, const BufferAttribute* attribute) {
    const s32 group_index = port->FindFreeGroup();
    if (group_index >= MaxDisplayBufferGroups) {
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }

    if (startIndex + bufferNum > MaxDisplayBuffers || startIndex > MaxDisplayBuffers ||
        bufferNum > MaxDisplayBuffers) {
        LOG_ERROR(Lib_VideoOut,
                  "Attempted to register too many buffers startIndex = {}, bufferNum = {}",
                  startIndex, bufferNum);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    const s32 end_index = startIndex + bufferNum;
    if (bufferNum > 0 &&
        std::any_of(port->buffer_slots.begin() + startIndex, port->buffer_slots.begin() + end_index,
                    [](auto& buffer) { return buffer.group_index != -1; })) {
        return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "startIndex = {}, bufferNum = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             startIndex, bufferNum, GetPixelFormatString(attribute->pixel_format),
             attribute->aspect_ratio, static_cast<u32>(attribute->tiling_mode), attribute->width,
             attribute->height, attribute->pitch_in_pixel, attribute->option);
    // ucport: the game's display buffer size (its output resolution; the scene may differ).
    std::printf("VideoOut: display buffers %ux%u (%u), format %s\n", attribute->width,
                attribute->height, bufferNum, GetPixelFormatString(attribute->pixel_format).data());

    auto& group = port->groups[group_index];
    std::memcpy(&group.attrib, attribute, sizeof(BufferAttribute));
    group.is_occupied = true;

    for (u32 i = 0; i < bufferNum; i++) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(addresses[i]);
        port->buffer_slots[startIndex + i] = VideoOutBuffer{
            .group_index = group_index,
            .address_left = address,
            .address_right = 0,
        };
        Vulkan::FrameCapture::AddDisplayBuffer(address);

        // Reset flip label also when registering buffer
        port->buffer_labels[startIndex + i] = 0;
        port->SignalVoLabel();

        presenter->RegisterVideoOutSurface(group, address);
        LOG_INFO(Lib_VideoOut, "buffers[{}] = {:#x}", i + startIndex, address);
    }

    return group_index;
}

int VideoOutDriver::UnregisterBuffers(VideoOutPort* port, s32 attributeIndex) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto& group = port->groups[attributeIndex];
    group.is_occupied = false;

    for (auto& buffer : port->buffer_slots) {
        if (buffer.group_index != attributeIndex) {
            continue;
        }
        buffer.group_index = -1;
    }

    return ORBIS_OK;
}

int VideoOutDriver::ChangeBufferAttribute(VideoOutPort* port, s32 attributeIndex,
                                          const BufferAttribute* attribute) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "attributeIndex = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             attributeIndex, GetPixelFormatString(attribute->pixel_format), attribute->aspect_ratio,
             static_cast<u32>(attribute->tiling_mode), attribute->width, attribute->height,
             attribute->pitch_in_pixel, attribute->option);

    std::unique_lock lock{port->port_mutex};
    std::memcpy(&port->groups[attributeIndex].attrib, attribute, sizeof(BufferAttribute));
    return 0;
}

void VideoOutDriver::Flip(const Request& req) {
    UcTimeline::MaybePrint(); // UC_DRAW_PROFILE
    // Update HDR status before presenting, then present the frame (ucport: on the swap thread).
    RunPresenter([this, frame = req.frame, hdr = req.port->is_hdr] {
        presenter->SetHDR(hdr);
        presenter->Present(frame);
    });
    Vulkan::FrameCapture::OnFlip(req.index >= 0 ? req.port->buffer_slots[req.index].address_left
                                                : 0);

    // ucport: UC_FRAME_STATS=1 prints flip rate and frame time spread every 5 seconds.
    static const bool frame_stats = EmulatorSettingsImpl::Flag("UC_FRAME_STATS", false);
    if (frame_stats) {
        using Clock = std::chrono::steady_clock;
        static Clock::time_point window_start = Clock::now(), last = window_start;
        static u32 frames;
        static double worst_ms;
        const auto now = Clock::now();
        const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count();
        worst_ms = std::max(worst_ms, frame_ms);
        static std::vector<double> intervals;
        intervals.push_back(frame_ms);
        last = now;
        // Stall diagnostics: what happened during a long frame.
        static u64 last_gpu_ns, last_images, last_image_bytes, last_buffer_bytes;
        static u64 last_t[6], last_minflt, last_sigf, last_pc, last_pp, last_rc, last_rp;
        const u64 pc = UcStats::protect_calls.load(), pp = UcStats::protect_pages.load(),
                  rc = UcStats::protect_revoke_calls.load(), rp = UcStats::protect_revoke_pages.load();
        const u64 minflt = UcStats::gpu_minor_faults.load(), sigf = UcStats::gpu_signal_faults.load();
        static u64 last_copy_cpu, last_copy_sys, last_copy_flt;
        const u64 copy_cpu = UcStats::t_copy_cpu.load(), copy_sys = UcStats::copy_sys_us.load(),
                  copy_flt = UcStats::copy_minflt.load();
        static u64 last_proc_flt, last_copy_ns, last_copy_bytes, last_rf, last_trf, last_twf;
        const u64 rf = UcStats::read_faults.load(), trf = UcStats::t_read_faults.load(),
                  twf = UcStats::t_write_faults.load();
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("       fault handlers: %llu read faults %.1f ms, write faults %.1f ms\n",
                        static_cast<unsigned long long>(rf - last_rf), (trf - last_trf) / 1e6,
                        (twf - last_twf) / 1e6);
        }
        last_rf = rf;
        last_trf = trf;
        last_twf = twf;
        const u64 copy_ns = UcStats::t_copy.load(), copy_bytes = UcStats::copy_bytes.load();
        u64 proc_flt = 0;
#ifndef _WIN32
        if (rusage usage{}; getrusage(RUSAGE_SELF, &usage) == 0) {
            proc_flt = usage.ru_minflt;
        }
#endif
        const u64 t_now[6] = {UcStats::t_resident.load(), UcStats::t_protect.load(),
                              UcStats::t_image_create.load(), UcStats::t_refresh.load(),
                              UcStats::t_staging.load(), UcStats::t_host_wait.load()};
        static u64 last_draws, last_dispatches, last_subs, last_sys, last_user, last_invol, last_vol;
        const u64 draws = UcStats::draws.load(), dispatches = UcStats::dispatches.load(),
                  subs = UcStats::submissions.load(), sys_us = UcStats::gpu_sys_us.load(),
                  user_us = UcStats::gpu_user_us.load(), invol = UcStats::gpu_invol_switches.load(),
                  vol = UcStats::gpu_vol_switches.load();
        u64 gpu_ns = 0;
        if (const int clock = UcStats::gpu_thread_clock.load(); clock != -1) {
            timespec ts{};
            clock_gettime(static_cast<clockid_t>(clock), &ts);
            gpu_ns = u64(ts.tv_sec) * 1000000000ull + u64(ts.tv_nsec);
        }
        const u64 images = UcStats::images_registered.load();
        const u64 image_bytes = UcStats::image_upload_bytes.load();
        const u64 buffer_bytes = UcStats::buffer_upload_bytes.load();
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("Stall: %.1f ms frame; GPU thread on CPU %.1f ms; %llu images registered, "
                        "%.1f MB image uploads, %.1f MB buffer uploads\n",
                        frame_ms, (gpu_ns - last_gpu_ns) / 1e6,
                        static_cast<unsigned long long>(images - last_images),
                        (image_bytes - last_image_bytes) / 1e6,
                        (buffer_bytes - last_buffer_bytes) / 1e6);
            std::printf("       %llu draws, %llu dispatches, %llu submissions; GPU thread user %.1f ms, "
                        "kernel %.1f ms, %llu preempted, %llu waits\n",
                        static_cast<unsigned long long>(draws - last_draws),
                        static_cast<unsigned long long>(dispatches - last_dispatches),
                        static_cast<unsigned long long>(subs - last_subs), (user_us - last_user) / 1e3,
                        (sys_us - last_sys) / 1e3, static_cast<unsigned long long>(invol - last_invol),
                        static_cast<unsigned long long>(vol - last_vol));
        }
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("       ms in: resident %.1f, protect %.1f, image create %.1f, "
                        "image refresh %.1f, staging %.1f, waiting for host copies %.1f\n",
                        (t_now[0] - last_t[0]) / 1e6, (t_now[1] - last_t[1]) / 1e6,
                        (t_now[2] - last_t[2]) / 1e6, (t_now[3] - last_t[3]) / 1e6,
                        (t_now[4] - last_t[4]) / 1e6, (t_now[5] - last_t[5]) / 1e6);
            std::printf("       GPU thread page faults %llu (process %llu), protection faults %llu; "
                        "protect calls %llu (%llu pages), of which write-revoking %llu (%llu pages)\n",
                        static_cast<unsigned long long>(minflt - last_minflt),
                        static_cast<unsigned long long>(proc_flt - last_proc_flt),
                        static_cast<unsigned long long>(sigf - last_sigf),
                        static_cast<unsigned long long>(pc - last_pc),
                        static_cast<unsigned long long>(pp - last_pp),
                        static_cast<unsigned long long>(rc - last_rc),
                        static_cast<unsigned long long>(rp - last_rp));
        }
        last_pc = pc;
        last_pp = pp;
        last_rc = rc;
        last_rp = rp;
        last_minflt = minflt;
        if (frame_ms > 40.0 && last_gpu_ns != 0 && copy_ns > last_copy_ns) {
            std::printf("       guest copies %.1f MB in %.1f thread-ms, %.1f ms on CPU (kernel %.1f ms, "
                        "%llu page faults in large copies) (%.2f GB/s per thread)\n",
                        (copy_bytes - last_copy_bytes) / 1e6, (copy_ns - last_copy_ns) / 1e6,
                        (copy_cpu - last_copy_cpu) / 1e6, (copy_sys - last_copy_sys) / 1e3,
                        static_cast<unsigned long long>(copy_flt - last_copy_flt),
                        double(copy_bytes - last_copy_bytes) / double(copy_ns - last_copy_ns));
        }
        last_copy_ns = copy_ns;
        last_copy_cpu = copy_cpu;
        last_copy_sys = copy_sys;
        last_copy_flt = copy_flt;
        last_copy_bytes = copy_bytes;
        last_proc_flt = proc_flt;
        last_sigf = sigf;
        std::copy(std::begin(t_now), std::end(t_now), std::begin(last_t));
        last_draws = draws;
        last_dispatches = dispatches;
        last_subs = subs;
        last_sys = sys_us;
        last_user = user_us;
        last_invol = invol;
        last_vol = vol;
        last_gpu_ns = gpu_ns;
        last_images = images;
        last_image_bytes = image_bytes;
        last_buffer_bytes = buffer_bytes;
        ++frames;
        const double window = std::chrono::duration<double>(now - window_start).count();
        if (window >= 5.0) {
            const u32 compiles = Vulkan::g_bb_compiles.exchange(0);
            const u64 compile_ns = Vulkan::g_bb_compile_ns.exchange(0);
            const u64 direct = Vulkan::Scheduler::direct_recordings.exchange(0);
            const u64 faults = UcStats::tracker_faults.exchange(0);
            // GPU command thread CPU time per draw: comparable between builds even when the scene
            // (and so the frame rate) differs a little.
            static u64 window_draws = 0, window_gpu_us = 0;
            const u64 all_draws = UcStats::draws.load();
            const u64 gpu_us = UcStats::gpu_user_us.load() + UcStats::gpu_sys_us.load();
            const double us_per_draw = all_draws > window_draws
                                           ? double(gpu_us - window_gpu_us) / (all_draws - window_draws)
                                           : 0.0;
            const double draws_per_frame = frames ? double(all_draws - window_draws) / frames : 0.0;
            window_draws = all_draws;
            window_gpu_us = gpu_us;
            static u64 window_read_faults = 0, window_cmd = 0, window_t_cmd = 0, window_t = 0;
            const u64 all_read_faults = UcStats::read_faults.load();
            const u64 cmd = UcStats::read_faults_cmd.load(),
                      t_cmd = UcStats::t_read_faults_cmd.load(),
                      t_other = UcStats::t_read_faults.load();
            // Wall time in the handlers per second: the command thread (stalls the GPU feed)
            // and other threads (guest threads waiting for GPU results).
            std::printf("Read faults (readbacks): %.0f/s; command thread %.0f/s, %.0f ms/s; "
                        "others %.0f ms/s\n",
                        (all_read_faults - window_read_faults) / window,
                        (cmd - window_cmd) / window, (t_cmd - window_t_cmd) / 1e6 / window,
                        (t_other - window_t) / 1e6 / window);
            {
                // dw8port: UC_READBACK_LOG=2 samples stored by the fault handler.
                static u32 printed = 0;
                const u32 count =
                    UcStats::readback_sample_count.load(std::memory_order_acquire);
                if (count - printed > 64) {
                    printed = count - 64;
                }
                for (; printed < count; ++printed) {
                    const auto& s = UcStats::readback_samples[printed % 64];
                    std::printf("Readback sample: %c %#llx rip %#llx code %02x %02x %02x %02x "
                                "%02x %02x %02x %02x\n",
                                s.tag, static_cast<unsigned long long>(s.addr),
                                static_cast<unsigned long long>(s.rip), s.code[0], s.code[1],
                                s.code[2], s.code[3], s.code[4], s.code[5], s.code[6],
                                s.code[7]);
                }
            }
            {
                static u64 last[7];
                const u64 now[7] = {UcStats::readback_done.load(), UcStats::readback_running.load(),
                                    UcStats::readback_recording.load(),
                                    UcStats::readback_unknown.load(), UcStats::readback_fast.load(),
                                    UcStats::download_fast.load(), UcStats::download_drain.load()};
                std::printf("Readbacks by last GPU write: offloaded done %.0f/s (fast %.0f/s), "
                            "running %.0f/s, recording %.0f/s, unknown %.0f/s; GPU thread "
                            "downloads fast %.0f/s, draining %.0f/s\n",
                            (now[0] - last[0]) / window, (now[4] - last[4]) / window,
                            (now[1] - last[1]) / window, (now[2] - last[2]) / window,
                            (now[3] - last[3]) / window, (now[5] - last[5]) / window,
                            (now[6] - last[6]) / window);
                std::copy(std::begin(now), std::end(now), std::begin(last));
                static u64 last_wait;
                const u64 wait_ns = UcStats::t_fast_wait.load();
                static u64 last_direct, last_skip, last_both;
                const u64 direct = UcStats::readback_direct.load();
                const u64 skip = UcStats::upload_gpu_bytes_skipped.load(),
                          both = UcStats::cpu_gpu_both_pages.load();
                std::printf("Page tracking: CPU-marked pages also GPU-marked %.0f/s; GPU bytes "
                            "kept out of uploads %.0f/s\n",
                            (both - last_both) / window, (skip - last_skip) / window);
                last_skip = skip;
                last_both = both;
                {
                    static u64 last_lag_ns, last_lag_count;
                    const u64 lag_ns = UcStats::submit_lag_ns.load(), lag_count = UcStats::submit_lag_count.load();
                    const u64 n = lag_count - last_lag_count;
                    static u64 last_early;
                    const u64 early = UcStats::early_tables.load();
                    std::printf("Submission lag (submit -> GPU command thread): avg %.2f ms, max %.2f ms over %llu submissions; early tables adopted %.0f/s\n",
                                n ? (lag_ns - last_lag_ns) / 1e6 / n : 0.0,
                                UcStats::submit_lag_max_ns.exchange(0) / 1e6,
                                static_cast<unsigned long long>(n), (early - last_early) / window);
                    last_early = early;
                    last_lag_ns = lag_ns;
                    last_lag_count = lag_count;
                }
                static u64 last_dma[4];
                const u64 dma[4] = {UcStats::dma_src_cpu.load(), UcStats::dma_src_gpu.load(),
                                    UcStats::dma_src_page_only.load(), UcStats::dma_src_image.load()};
                std::printf("DmaData sources: cpu %.0f/s, gpu bytes %.0f/s, page-marked only "
                            "%.0f/s, image %.0f/s\n",
                            (dma[0] - last_dma[0]) / window, (dma[1] - last_dma[1]) / window,
                            (dma[2] - last_dma[2]) / window, (dma[3] - last_dma[3]) / window);
                std::copy(std::begin(dma), std::end(dma), std::begin(last_dma));
                std::printf("Readback queue copies: %.0f ms/s waiting; direct guest readbacks "
                            "%.0f/s\n",
                            (wait_ns - last_wait) / 1e6 / window, (direct - last_direct) / window);
                last_wait = wait_ns;
                last_direct = direct;
            }
            window_read_faults = all_read_faults;
            window_cmd = cmd;
            window_t_cmd = t_cmd;
            window_t = t_other;
            static u64 window_rewalked = 0;
            const u64 all_rewalked = UcStats::rewalked_tables.load();
            if (all_rewalked != window_rewalked) {
                std::printf("Resource tables refreshed on the recording thread: %.0f/s\n",
                            (all_rewalked - window_rewalked) / window);
            }
            window_rewalked = all_rewalked;
            {
                static u64 last_sharp = 0, last_data = 0;
                const u64 sharp = UcStats::walker_gpu_sharp_words.load(),
                          data = UcStats::walker_gpu_data_words.load();
                static u64 last_dma = 0;
                const u64 dma = UcStats::walker_dma_words.load();
                if (sharp != last_sharp || data != last_data) {
                    std::printf("Walker GPU-written words: descriptors %.0f/s, data %.0f/s "
                                "(read by the shader on the GPU: %.0f/s)\n",
                                (sharp - last_sharp) / window, (data - last_data) / window,
                                (dma - last_dma) / window);
                }
                last_sharp = sharp;
                last_data = data;
                last_dma = dma;
            }
            static u64 window_patches = 0;
            const u64 all_patches = UcStats::walker_patches.load();
            if (all_patches != window_patches) {
                static u64 window_batches = 0;
                const u64 all_batches = UcStats::patch_batches.load();
                std::printf("Table words patched on the GPU (no readback): %.0f/s in %.0f "
                            "batches/s\n",
                            (all_patches - window_patches) / window,
                            (all_batches - window_batches) / window);
                window_batches = all_batches;
            }
            window_patches = all_patches;
            std::printf("Frame stats: %.1f FPS, worst frame %.1f ms (vblank %u Hz); "
                        "%u shader/pipeline compiles, %.1f ms; %llu recorder syncs; "
                        "%.0f write faults/s (%.0f ms/s in handlers), %lld hot pages; GPU thread "
                        "%.2f us/draw, "
                        "%.0f draws/frame, idle %.1f%%; blocked: recorder %.1f%%, host copies "
                        "%.1f%% (%.0f/frame), copy threads %.1f%%, GPU ticks %.1f%%; "
                        "reduced-size draws %.0f/frame of %.0f in the scene\n",
                        frames / window, worst_ms, EmulatorSettings.GetVblankFrequency(), compiles,
                        compile_ns / 1e6, static_cast<unsigned long long>(direct),
                        faults / window,
                        [window] {
                            // dw8port: wall time in the write fault handlers, all threads.
                            static u64 last = 0;
                            const u64 now = UcStats::t_write_faults.load();
                            const double ms = (now - last) / 1e6 / window;
                            last = now;
                            return ms;
                        }(),
                        static_cast<long long>(UcStats::hot_pages.load()),
                        us_per_draw, draws_per_frame,
                        UcStats::gpu_idle_ns.exchange(0) / (window * 1e7),
                        UcStats::sync_recording_ns.exchange(0) / (window * 1e7),
                        UcStats::host_copies_wait_ns.exchange(0) / (window * 1e7),
                        frames ? double(UcStats::host_copy_waits.exchange(0)) / frames : 0.0,
                        UcStats::copy_threads_wait_ns.exchange(0) / (window * 1e7),
                        UcStats::tick_wait_ns.exchange(0) / (window * 1e7),
                        frames ? double(UcStats::reduced_draws.exchange(0)) / frames : 0.0,
                        frames ? double(UcStats::scene_draws.exchange(0)) / frames : 0.0);
            {
                // dw8port: vertex range narrowing and streamed uploads (StreamingVertexRanges).
                static u64 last[6];
                const u64 now[6] = {UcStats::vertex_ranges_narrowed.load(),
                                    UcStats::vertex_range_unknown[0].load(),
                                    UcStats::vertex_range_unknown[1].load(),
                                    UcStats::vertex_range_unknown[2].load(),
                                    UcStats::streaming_uploads.load(),
                                    UcStats::streaming_bytes.load()};
                std::printf("Vertex ranges: narrowed %.0f/s, unknown %.0f/s (no fetch/count %.0f, "
                            "index buffer %.0f, index read %.0f), streamed %.0f/s %.1f MB/s\n",
                            (now[0] - last[0]) / window,
                            (now[1] + now[2] + now[3] - last[1] - last[2] - last[3]) / window,
                            (now[1] - last[1]) / window, (now[2] - last[2]) / window,
                            (now[3] - last[3]) / window, (now[4] - last[4]) / window,
                            (now[5] - last[5]) / window / 1e6);
                std::copy(std::begin(now), std::end(now), std::begin(last));
            }
            {
                // dw8port: pages counted in "write faults/s" that were marked without a
                // protection fault (the guest copy hook, readback write-backs): cheap marks,
                // not writer stalls.
                static u64 last_marks = 0;
                const u64 marks = UcStats::marks_without_fault.load();
                if (marks != last_marks) {
                    std::printf("Write marks without a fault: %.0f pages/s (included in the write "
                                "faults above)\n",
                                (marks - last_marks) / window);
                }
                last_marks = marks;
            }
            {
                // dw8port (UC_WRITE_WINDOW): windows opened ahead of
                // sequential guest writers, and whether uploads undo them. Printed only while
                // windows open. "pages ahead" are the faults saved if nothing undoes them;
                // "re-faults" are window pages that faulted after an upload re-protected them
                // (each one is a saved fault lost); "early" re-protects (within 2 ms of the
                // open) mean the GPU thread uploads the pages while the writer fills them.
                static u64 last_w[6];
                const u64 now_w[6] = {UcStats::write_window_opens.load(),
                                      UcStats::write_window_pages.load(),
                                      UcStats::write_window_reprotected.load(),
                                      UcStats::write_window_early.load(),
                                      UcStats::write_window_refaults.load(),
                                      UcStats::buffer_upload_bytes.load()};
                if (now_w[0] != last_w[0]) {
                    const double opens = double(now_w[0] - last_w[0]);
                    std::printf("Write window: %.0f opens/s, %.0f pages ahead/s (%.1f per open); "
                                "window pages re-protected by uploads %.0f/s (%.0f/s early), "
                                "re-faults %.0f/s; buffer uploads %.1f MB/s\n",
                                opens / window, (now_w[1] - last_w[1]) / window,
                                opens > 0 ? (now_w[1] - last_w[1]) / opens : 0.0,
                                (now_w[2] - last_w[2]) / window, (now_w[3] - last_w[3]) / window,
                                (now_w[4] - last_w[4]) / window,
                                (now_w[5] - last_w[5]) / window / 1e6);
                }
                std::copy(std::begin(now_w), std::end(now_w), std::begin(last_w));
            }
            if (UcStats::pinned_pages.load() != 0 || UcStats::pinned_copies.load() != 0) {
                // dw8port (UC_PINNED_POOL): the pinned particle vertex pool.
                static u64 last_p[7];
                const u64 now_p[7] = {UcStats::pinned_copies.load(),
                                      UcStats::pinned_copy_bytes.load(),
                                      UcStats::pinned_full_uploads.load(),
                                      UcStats::pinned_upload_pages.load(),
                                      UcStats::pinned_invalidations.load(),
                                      UcStats::pinned_mirrors.load(),
                                      UcStats::pinned_private.load()};
                std::printf("Pinned pool: %llu ranges, %llu pages; mirror copies %.0f/s %.1f MB/s "
                            "(%.0f mirrors/s, %.0f private copies/s); tracked uploads %.0f/s of "
                            "%.0f pages/s; pages marked again %.0f/s\n",
                            static_cast<unsigned long long>(UcStats::pinned_ranges.load()),
                            static_cast<unsigned long long>(UcStats::pinned_pages.load()),
                            (now_p[0] - last_p[0]) / window,
                            (now_p[1] - last_p[1]) / window / 1e6,
                            (now_p[5] - last_p[5]) / window, (now_p[6] - last_p[6]) / window,
                            (now_p[2] - last_p[2]) / window, (now_p[3] - last_p[3]) / window,
                            (now_p[4] - last_p[4]) / window);
                std::copy(std::begin(now_p), std::end(now_p), std::begin(last_p));
            }
            // Frame pacing: spread of the guest flip intervals (judder that the mean hides).
            if (intervals.size() > 2) {
                std::vector<double> sorted = intervals;
                std::sort(sorted.begin(), sorted.end());
                const double median = sorted[sorted.size() / 2];
                double sum = 0, sq = 0;
                u32 spikes = 0;
                for (const double ms : intervals) {
                    sum += ms;
                    sq += ms * ms;
                    spikes += ms > 1.5 * median;
                }
                const double mean = sum / intervals.size();
                std::printf("Frame pacing: median %.2f ms, stddev %.2f ms, p99 %.2f ms, "
                            "%u frames over 1.5x median\n",
                            median, std::sqrt(std::max(0.0, sq / intervals.size() - mean * mean)),
                            sorted[std::min(sorted.size() - 1, sorted.size() * 99 / 100)], spikes);
            }
            intervals.clear();
            window_start = now;
            frames = 0;
            worst_ms = 0;
        }
    }

    // Update flip status.
    auto* port = req.port;
    {
        std::unique_lock lock{port->port_mutex};
        auto& flip_status = port->flip_status;
        flip_status.count++;
        UcStats::guest_flips.fetch_add(1, std::memory_order_relaxed); // dw8port: pinned pool
        flip_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        flip_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        flip_status.flip_arg = req.flip_arg;
        flip_status.current_buffer = req.index;
        if (req.eop) {
            --flip_status.gc_queue_num;
        }
        --flip_status.flip_pending_num;
    }

    // Trigger flip events for the port.
    for (auto event : port->flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->TriggerEvent(
                static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                Kernel::OrbisKernelEvent::Filter::VideoOut,
                reinterpret_cast<void*>(static_cast<u64>(OrbisVideoOutInternalEventId::Flip) |
                                        (req.flip_arg << 16)));
        }
    }

    UcTimeline::Mark(UcTimeline::FlipShown); // UC_DRAW_PROFILE

    // Reset prev flip label
    if (port->prev_index != -1) {
        port->buffer_labels[port->prev_index] = 0;
        port->SignalVoLabel();
    }
    // save to prev buf index
    port->prev_index = req.index;
}

void VideoOutDriver::DrawBlankFrame() {
    RunPresenter([this] {
        const auto empty_frame = presenter->PrepareBlankFrame(true);
        presenter->Present(empty_frame, false, false);
    }, true);
}

void VideoOutDriver::DrawLastFrame() {
    RunPresenter([this] {
        const auto frame = presenter->PrepareLastFrame();
        if (frame != nullptr) {
            presenter->Present(frame, true);
        }
    }, true);
}

namespace {
std::atomic<u64> eop_flips_reached{0};
std::mutex eop_flip_mutex;
std::condition_variable eop_flip_cv;
} // namespace

u64 EopFlipsReached() {
    return eop_flips_reached.load(std::memory_order_relaxed);
}

void WaitEopFlipsReached(u64 count, u32 timeout_ms) {
    std::unique_lock lock{eop_flip_mutex};
    eop_flip_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [count] {
        return eop_flips_reached.load(std::memory_order_relaxed) >= count;
    });
}

bool VideoOutDriver::SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg,
                                bool is_eop /*= false*/) {
    UcTimeline::Mark(UcTimeline::FlipRequest); // UC_DRAW_PROFILE
    {
        std::unique_lock lock{port->port_mutex};
        if (index != -1 && port->flip_status.flip_pending_num > 16) {
            LOG_ERROR(Lib_VideoOut, "Flip queue is full");
            return false;
        }

        if (is_eop) {
            ++port->flip_status.gc_queue_num;
        }
        ++port->flip_status.flip_pending_num; // integral GPU and CPU pending flips counter
        port->flip_status.submit_tsc = Libraries::Kernel::sceKernelReadTsc();
    }

    if (!is_eop) {
        // Non EOP flips can arrive from any thread so ask GPU thread to perform them
        liverpool->SendCommand([=, this]() { SubmitFlipInternal(port, index, flip_arg, is_eop); });
    } else {
        SubmitFlipInternal(port, index, flip_arg, is_eop);
        {
            std::scoped_lock lock{eop_flip_mutex};
            eop_flips_reached.fetch_add(1, std::memory_order_relaxed);
        }
        eop_flip_cv.notify_all();
    }

    return true;
}

void VideoOutDriver::SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop) {
    UcTimeline::Timed prepare{UcTimeline::FlipPrepare}; // UC_DRAW_PROFILE
    Vulkan::Frame* frame;
    if (index == -1) {
        frame = presenter->PrepareBlankFrame(false);
    } else {
        const auto& buffer = port->buffer_slots[index];
        ASSERT_MSG(buffer.group_index >= 0, "Trying to flip an unregistered buffer!");
        const auto& group = port->groups[buffer.group_index];
        frame = presenter->PrepareFrame(group, buffer.address_left);
    }

    {
        std::scoped_lock lock{mutex};
        requests.push({
            .frame = frame,
            .port = port,
            .flip_arg = flip_arg,
            .index = index,
            .eop = is_eop,
        });
    }
    request_cv.notify_one();
}

void VideoOutDriver::PresentThread(std::stop_token token) {
    // dw8port: 60 Hz while a cutscene plays (ucport_cutscene.h), else the session's rate.
    unsigned vblank_hz = EmulatorSettings.GetVblankFrequency();
    std::chrono::nanoseconds vblank_period(1000000000 / vblank_hz);

    Common::SetCurrentThreadName("shadPS4:PresentThread");
    Common::SetCurrentThreadRealtime(vblank_period);

    Common::AccurateTimer timer{vblank_period};

    // ucport: frame limit (see EmulatorSettings::GetFrameLimit). A request waits in the queue
    // until its slot; slots advance by one period (no drift) but never lag behind by more.
    // The limit follows the menu's frame rate cap live.
    const auto frame_period = [] {
        const u32 limit = EmulatorSettings.GetFrameLimit();
        return limit ? std::chrono::nanoseconds(1000000000 / limit) : std::chrono::nanoseconds(0);
    };
    const u32 frame_limit = EmulatorSettings.GetFrameLimit();
    // ucport: pre-rendered videos advance one frame per game frame, timed for 60 FPS: while one
    // plays (UcMovie), flips are held to 60 FPS when vblank runs faster (uncapped presets).
    const auto movie_period = std::chrono::nanoseconds(1000000000 / UcMovie::MovieFps);
    const bool vblank_paced = EmulatorSettings.GetVblankFrequency() <= UcMovie::MovieFps;
    bool movie_paced = false;
    const auto current_period = [&] {
        const auto limit_period = frame_period();
        const bool movie = !vblank_paced && limit_period < movie_period && UcMovie::Playing();
        if (movie != movie_paced) {
            movie_paced = movie;
            std::printf("VideoOut: %s\n", movie ? "video playing, held to 60 FPS"
                                                : "video finished, frame limit restored");
        }
        return movie ? movie_period : limit_period;
    };
    auto next_flip = std::chrono::steady_clock::now();
    std::printf("VideoOut: vblank %u Hz, frame limit %u FPS\n",
                EmulatorSettings.GetVblankFrequency(), frame_limit);

    const auto receive_request = [this] -> Request {
        std::scoped_lock lk{mutex};
        if (!requests.empty()) {
            const auto request = requests.front();
            requests.pop();
            return request;
        }
        return {};
    };

    // ucport: above 60 FPS (fast vblank) a queued flip is presented as soon as it
    // arrives and its slot allows, between vblanks, instead of on the next vblank tick.
    // dw8port: UC_IMMEDIATE_FLIPS=0 keeps one flip per vblank tick at a fast vblank (Dynasty
    // Warriors 8 at 120 Hz: the immediate path faulted in a mutex unlock entering a battle).
    const char* immediate_env = std::getenv("UC_IMMEDIATE_FLIPS");
    const bool immediate_env_on = !(immediate_env && immediate_env[0] == '0');
    // dw8port: "Frame pacing: Variable" (menu, live). Keyed on ticks, not on wall-clock gaps: a
    // request pending at a tick flips at the tick (as when locked); only a tick that had nothing
    // to show (late_ok) lets the next request flip as soon as it arrives, and the vblank grid
    // restarts from that present, so presents are never closer than one period (a VRR display
    // stays in range) and a late frame is never rounded up to the tick after. (A wall-clock floor
    // was tried first: it gated every frame through an oversleeping sleep_until (103 FPS) and,
    // compared against the ticks' ~1 ms wake-up jitter, skipped ticks (83 FPS).)
    const auto variable_pacing = [] {
        return UcSettings::Get().frame_pacing.load(std::memory_order_relaxed) == 1;
    };
    bool late_ok = false;
    // dw8port: UC_LATE_VBLANK (on; 0 turns it off). The game's frame limiter waits for
    // the vblank count to advance before it starts a frame. After a late flip the grid restarts,
    // but the count only advanced at the next tick, a whole period later: the game then began its
    // frame at that tick, was late again, and stayed at period + its own frame work (10.4-12.7 ms
    // at 117 Hz) with the GPU and the CPU idle. Now the late flip is itself the vblank of the
    // restarted grid, and the next tick does not count again unless it shows a frame: still one
    // count per frame. Live: toggle bit LateVblankOff.
    static const bool late_vblank_env = [] {
        const char* env = std::getenv("UC_LATE_VBLANK");
        return !(env && env[0] == '0');
    }();
    if (late_vblank_env) {
        std::printf("Frame pacing: late flips count as vblanks (UC_LATE_VBLANK=0 turns it off)\n");
    }
    bool late_flip_counted = false;
    const auto signal_vblank = [&] {
        auto& vblank_status = main_port.vblank_status;
        // Needs lock here as can be concurrently read by `sceVideoOutGetVblankStatus`
        std::scoped_lock lock{main_port.vo_mutex};

        // Trigger flip events for the port
        for (auto event : main_port.vblank_events) {
            auto equeue = Kernel::GetEqueue(event);
            if (equeue != nullptr) {
                equeue->TriggerEvent(
                    static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                    Kernel::OrbisKernelEvent::Filter::VideoOut,
                    reinterpret_cast<void*>(
                        static_cast<u64>(OrbisVideoOutInternalEventId::Vblank) |
                        (vblank_status.count << 16)));
            }
        }

        // Update vblank status
        vblank_status.count++;
        vblank_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        vblank_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        main_port.vblank_cv.notify_all();
        UcTimeline::Mark(UcTimeline::VblankCount); // UC_DRAW_PROFILE
    };

    while (!token.stop_requested()) {
        if (const unsigned hz = UcCutscene::Update(EmulatorSettings.GetVblankFrequency());
            hz != vblank_hz) {
            vblank_hz = hz;
            vblank_period = std::chrono::nanoseconds(1000000000 / hz);
            timer = Common::AccurateTimer{vblank_period};
        }
        timer.Start();
        UcTimeline::Add(UcTimeline::VblankTicks); // UC_DRAW_PROFILE
        const auto tick_deadline = std::chrono::steady_clock::now() + vblank_period;

        if (DebugState.IsGuestThreadsPaused()) {
            DrawLastFrame();
            timer.End();
            continue;
        }

        // Check if it's time to take a request.
        auto& vblank_status = main_port.vblank_status;
        const auto now = std::chrono::steady_clock::now();
        const auto period = current_period();
        const bool variable = variable_pacing();
        const bool immediate_flips = !vblank_paced && (immediate_env_on || variable);
        const bool flip_slot = period.count() == 0 || now >= next_flip;
        bool shown = false;
        if (flip_slot && vblank_status.count % (main_port.flip_rate + 1) == 0) {
            const auto request = receive_request();
            if (request && period.count() != 0) {
                next_flip = std::max(next_flip + period, now - period);
            }
            if (!request) {
                if (timer.GetTotalWait().count() < 0) { // Dont draw too fast
                    if (!main_port.is_open) {
                        DrawBlankFrame();
                    } else if (ImGui::Core::MustKeepDrawing()) {
                        DrawLastFrame();
                    }
                }
                late_ok = variable; // this tick showed nothing: the next frame is late
                UcTimeline::Add(UcTimeline::EmptyTicks);
            } else {
                Flip(request);
                FRAME_END;
                late_ok = false;
                shown = true;
            }
        }

        // The late flip that restarted the grid was this tick's vblank already (see above).
        if (!late_flip_counted || shown) {
            signal_vblank();
        }
        late_flip_counted = false;

        if (!immediate_flips || main_port.flip_rate != 0) {
            timer.End();
            continue;
        }
        if (variable) {
            // dw8port: Variable pacing (see late_ok above). The frame limit / movie hold
            // (period != 0) keeps to the tick path.
            if (late_ok && period.count() == 0) {
                bool arrived;
                {
                    std::unique_lock lk{mutex};
                    arrived = request_cv.wait_until(lk, tick_deadline,
                                                    [&] { return !requests.empty(); });
                }
                if (arrived) {
                    if (const auto request = receive_request()) {
                        Flip(request);
                        FRAME_END;
                        late_ok = false;
                        UcTimeline::Add(UcTimeline::LateFlips);
                        if (late_vblank_env && !UcToggle::Disabled(UcToggle::LateVblankOff)) {
                            signal_vblank();
                            late_flip_counted = true;
                        }
                        // The grid restarts here: no wait is pending, so Start() only marks this
                        // present as the tick's start; End() below then schedules the next tick
                        // one period from now.
                        timer = Common::AccurateTimer{vblank_period};
                        timer.Start();
                    }
                }
            }
            timer.End();
            continue;
        }
        while (!token.stop_requested()) {
            {
                std::unique_lock lk{mutex};
                if (!request_cv.wait_until(lk, tick_deadline,
                                           [&] { return !requests.empty(); })) {
                    break; // next vblank
                }
            }
            if (std::chrono::steady_clock::now() < next_flip) {
                if (next_flip >= tick_deadline) {
                    break;
                }
                std::this_thread::sleep_until(next_flip);
            }
            const auto now = std::chrono::steady_clock::now();
            const auto request = receive_request();
            if (request) {
                const auto period = current_period();
                next_flip = std::max(next_flip + period, now - period);
                Flip(request);
                FRAME_END;
            }
        }
        // dw8port: end the tick through the timer (it sleeps the rest at the next Start and
        // compensates drift). A plain sleep_until left the timer's old wait in place, which
        // Start slept again every tick: ~1 ms extra per vblank (103 FPS instead of 117).
        timer.End();
    }
}

} // namespace Libraries::VideoOut
