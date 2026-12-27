// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: from dw8xl-pc-port a0dd480, 7f63c1e and c4b74c7 (see vk_gpu_submit.h).

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "common/logging/log.h"
#include "video_core/renderer_vulkan/vk_gpu_submit.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace UcGpuSubmit {
namespace {

std::atomic<u64> g_splits{0};
std::atomic<u64> g_filled_skips{0};

/// Every 10 s while a switch is on: how often it acted (run.log, for A/B comparisons).
void PrintStats() {
    using Clock = std::chrono::steady_clock;
    static std::atomic<u32> calls{0};
    if ((calls.fetch_add(1, std::memory_order_relaxed) & 255) != 0) {
        return;
    }
    static std::atomic<s64> last_ns{0};
    static u64 last_splits = 0, last_skips = 0;
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        Clock::now().time_since_epoch())
                        .count();
    s64 last = last_ns.load(std::memory_order_relaxed);
    if (last == 0) {
        last_ns.compare_exchange_strong(last, now);
        return;
    }
    if (now - last < 10'000'000'000ll || !last_ns.compare_exchange_strong(last, now)) {
        return;
    }
    const double seconds = double(now - last) / 1e9;
    const u64 splits = g_splits.load(std::memory_order_relaxed);
    const u64 skips = g_filled_skips.load(std::memory_order_relaxed);
    std::printf("GPU submit: split submissions %.0f/s, filled-size dispatches skipped %.0f/s\n",
                double(splits - last_splits) / seconds, double(skips - last_skips) / seconds);
    last_splits = splits;
    last_skips = skips;
}

} // namespace

u32 SplitDraws() {
    static const u32 draws = [] {
        const char* env = std::getenv("UC_SPLIT_SUBMIT");
        if (!env || !env[0] || env[0] == '0') {
            return 0u;
        }
        unsigned long value = std::strtoul(env, nullptr, 10);
        if (value <= 1) {
            value = 500; // dw8xl-pc-port's SplitSubmitDraws
        }
        value = value < 50 ? 50 : value > 100000 ? 100000 : value;
        std::printf("GPU submit: UC_SPLIT_SUBMIT: recorded work goes to the GPU every %lu draws\n",
                    value);
        return static_cast<u32>(value);
    }();
    return draws;
}

void MaybeSplit(Vulkan::Scheduler& scheduler) {
    u32 limit = SplitDraws();
    if (limit == 0) [[likely]] {
        // dw8port (UC_SHARED_ORDER=2): fences wait for the GPU, so it must not sit idle until
        // the end of the game's submission.
        if (UcSharedOrder::EnvMode() < 2 || UcSharedOrder::Mode() < 2 ||
            !UcSharedOrder::regions.load(std::memory_order_relaxed)) {
            return;
        }
        limit = UcSharedOrder::SplitDraws();
    }
    // One recording thread at a time owns the scheduler (the draw pipe hands it over with a
    // drain), so plain counters do; they restart with every new submission (tick).
    static u64 split_tick = 0;
    static u32 split_draws = 0;
    const u64 tick = scheduler.CurrentTick();
    if (tick != split_tick) {
        split_tick = tick;
        split_draws = 0;
    }
    if (++split_draws < limit) {
        return;
    }
    scheduler.Flush();
    split_tick = scheduler.CurrentTick();
    split_draws = 0;
    g_splits.fetch_add(1, std::memory_order_relaxed);
    PrintStats();
}

void CountEmptyStreamOut(EmptyStreamOut what) {
    static u64 counts[static_cast<int>(EmptyStreamOut::Count)]{};
    static auto last = std::chrono::steady_clock::now();
    ++counts[static_cast<int>(what)];
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - last).count();
    if (seconds < 10.0) {
        return;
    }
    std::printf("Empty stream-out: %.0f jobs/s and %.0f draws/s left out; run: %.0f/s other "
                "layout, %.0f/s GPU data, %.0f/s not empty\n",
                counts[0] / seconds, counts[1] / seconds, counts[2] / seconds,
                counts[3] / seconds, counts[4] / seconds);
    std::fill(std::begin(counts), std::end(counts), 0);
    last = now;
}

bool SkipDispatch(u64 pgm_hash) {
    static const bool enabled = [] {
        const char* env = std::getenv("UC_SKIP_FILLED_SIZE");
        const bool on = env && env[0] == '1';
        if (on) {
            std::printf("GPU submit: UC_SKIP_FILLED_SIZE: stream-out filled-size dispatches "
                        "skipped\n");
        }
        return on;
    }();
    if (!enabled) [[likely]] {
        return false;
    }
    // 0xc998b695614f9153: CUSA00365 (user/cache/CUSA00365/0xc998b695614f9153_0.spv, a
    // 1x1x1 kernel: buf0[1] = (buf0[0] * 4) / stride). 0xc998b695a26b90a0: the same shader in
    // the HK release CUSA00159 (dw8xl-pc-port). Same high half, a different build.
    if (pgm_hash != 0xc998b695614f9153ull && pgm_hash != 0xc998b695a26b90a0ull) {
        return false;
    }
    if (g_filled_skips.fetch_add(1, std::memory_order_relaxed) == 0) {
        std::printf("GPU submit: first filled-size dispatch skipped (shader %#llx)\n",
                    static_cast<unsigned long long>(pgm_hash));
    }
    PrintStats();
    return true;
}

bool ShaderGuard() {
    static const bool enabled = [] {
        const char* env = std::getenv("UC_SHADER_MEMORY_GUARD");
        const bool on = !(env && env[0] == '0');
        if (!on) {
            std::printf("GPU submit: UC_SHADER_MEMORY_GUARD=0: shader memory without code "
                        "stops the game (old behaviour)\n");
        }
        return on;
    }();
    return enabled;
}

void ReportMissingShader(const void* address, const char* what) {
    static std::atomic<u32> reported{0};
    const u32 n = reported.fetch_add(1, std::memory_order_relaxed);
    if (n < 8 || (n & (n - 1)) == 0) {
        std::printf("GPU submit: shader memory at %p held no code (%s); skipped (%u so far)\n",
                    address, what, n + 1);
        LOG_WARNING(Render_Vulkan, "ucport: shader memory at {} held no code ({}); skipped",
                    address, what);
    }
}

} // namespace UcGpuSubmit
