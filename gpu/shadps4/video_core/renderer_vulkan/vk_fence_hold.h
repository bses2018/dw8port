// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port (UC_SHARED_ORDER): guest fences (end-of-pipe / end-of-shader labels and their
// interrupts) held back until the GPU has finished the work recorded before them.
//
// Why: fences are written when their packet is recorded, long before the GPU runs the frame.
// With copies of guest data that is harmless (the copy is taken before the fence). Memory
// shared with the GPU (UC_SHARED_BUFFERS) is read and written by the GPU itself, later: the
// game, told "done", refills its per-frame rings while the GPU still draws from them.
//
// How: the recording thread announces every fence in stream order and gets a sequence number
// and the timeline tick it has to wait for. The signal itself is delivered later, from any
// thread (after the host copies). Signals run strictly in announce order: at once on the
// delivering thread when nothing is ahead and the tick is reached, else on this queue's thread
// once the tick is reached. Nobody ever blocks on the GPU here except that thread.
//
// It cannot hang the game: a fence is written at the latest `timeout` after it was delivered
// (counted; that is today's behaviour, only late), and a fence that never arrives stops being
// waited for after the same time.
//
// The timeline is a template parameter so the ordering can be tested without a GPU:
//   bool IsFree(u64 tick) const;              // reached, without blocking
//   bool WaitFor(u64 tick, u64 timeout_ns);   // blocks; true when reached

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

namespace Vulkan {

struct FenceToken {
    std::uint64_t seq = 0;
    std::uint64_t tick = 0;
    bool bypass = true; ///< not queued: the caller signals as it always did
    std::uint64_t shared_tick = 0; ///< last shared binding before it (statistics only)
};

struct FenceHoldStats {
    std::atomic<std::uint64_t> announced{0};   ///< fences that went through the queue
    std::atomic<std::uint64_t> inline_runs{0}; ///< written at once (tick already reached)
    std::atomic<std::uint64_t> held{0};        ///< written by the queue's thread
    std::atomic<std::uint64_t> held_past_shared{0}; ///< of `held`: last shared binding was done
    std::atomic<std::uint64_t> hold_ns{0};     ///< delivery -> written, summed over `held`
    std::atomic<std::uint64_t> max_hold_ns{0}; ///< largest since the reader last reset it
    std::atomic<std::uint64_t> timeouts{0};    ///< written before their tick (watchdog)
    std::atomic<std::uint64_t> lost{0};        ///< announced, never delivered in time
    std::atomic<std::uint64_t> late{0};        ///< delivered after being given up on
    std::atomic<std::uint64_t> dropped{0};     ///< not written (shutdown)
    std::atomic<std::uint64_t> flushes{0};     ///< submissions made only to release fences
    std::atomic<std::uint64_t> drains{0};      ///< recording waited for the queue to empty
};

template <typename Timeline>
class FenceHoldQueue {
public:
    using Clock = std::chrono::steady_clock;

    explicit FenceHoldQueue(Timeline& timeline_, std::uint64_t timeout_ns_ = 100'000'000ull)
        : timeline{timeline_}, timeout{std::chrono::nanoseconds(timeout_ns_)} {}

    ~FenceHoldQueue() {
        Stop();
    }

    FenceHoldQueue(const FenceHoldQueue&) = delete;
    FenceHoldQueue& operator=(const FenceHoldQueue&) = delete;

    /// Recording thread, in stream order. `tick`: the timeline value the fence waits for (0:
    /// none). `active` false and nothing queued: the token says bypass and nothing is counted.
    [[nodiscard]] FenceToken Announce(std::uint64_t tick, bool active,
                                      std::uint64_t shared_tick = 0) {
        if (!active && outstanding.load(std::memory_order_acquire) == 0) {
            return {};
        }
        std::scoped_lock lk{mutex};
        if (stopped) {
            return {};
        }
        if (!thread.joinable()) {
            thread = std::thread([this] { Run(); });
        }
        outstanding.fetch_add(1, std::memory_order_release);
        if (tick > max_tick.load(std::memory_order_relaxed)) {
            max_tick.store(tick, std::memory_order_release);
        }
        stats.announced.fetch_add(1, std::memory_order_relaxed);
        return FenceToken{++last_seq, tick, false, shared_tick};
    }

    /// Any thread, once per announced token. `address`/`data`/`num_bytes`: the value the
    /// signal writes, when known (Value() answers from it while the fence is held).
    void Deliver(const FenceToken& token, std::function<void()> signal, std::uint64_t address = 0,
                 std::uint64_t data = 0, std::uint32_t num_bytes = 0) {
        if (token.bypass) {
            signal();
            return;
        }
        std::unique_lock lk{mutex};
        if (stopped) {
            stats.dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (token.seq < next_seq) {
            // Given up on by the watchdog: written now, out of order.
            lk.unlock();
            signal();
            stats.late.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const auto it = entries
                            .emplace(token.seq, Entry{token.tick, std::move(signal), address, data,
                                                      num_bytes, Clock::now()})
                            .first;
        if (!busy && token.seq == next_seq && timeline.IsFree(token.tick)) {
            // Nothing ahead and nothing to wait for: written here, as without the queue.
            busy = true;
            lk.unlock();
            it->second.signal();
            lk.lock();
            entries.erase(it);
            Released();
            stats.inline_runs.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (token.shared_tick != 0 && timeline.IsFree(token.shared_tick)) {
            stats.held_past_shared.fetch_add(1, std::memory_order_relaxed);
        }
        cv.notify_all();
    }

    /// Fences announced and not yet written.
    [[nodiscard]] std::uint64_t Outstanding() const noexcept {
        return outstanding.load(std::memory_order_acquire);
    }

    /// True when a fence waits for a tick that has not been submitted (`current_tick`: the
    /// tick the next submission will signal): somebody has to submit.
    [[nodiscard]] bool NeedsFlush(std::uint64_t current_tick) const noexcept {
        return outstanding.load(std::memory_order_acquire) != 0 &&
               max_tick.load(std::memory_order_acquire) >= current_tick;
    }

    /// The 32-bit value a held fence will write at `address` (the newest one), for the command
    /// processor's own WaitRegMem: in GPU order that fence has happened.
    [[nodiscard]] bool Value(std::uint64_t address, std::uint32_t& value) {
        if (outstanding.load(std::memory_order_acquire) == 0) {
            return false;
        }
        std::scoped_lock lk{mutex};
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            const Entry& e = it->second;
            if (e.num_bytes != 0 && address >= e.address &&
                address + sizeof(std::uint32_t) <= e.address + e.num_bytes) {
                value = static_cast<std::uint32_t>(e.data >> ((address - e.address) * 8));
                return true;
            }
        }
        return false;
    }

    /// Waits until every announced fence is written (or dropped). False on timeout.
    bool WaitEmpty(std::uint64_t timeout_ns) {
        std::unique_lock lk{mutex};
        return cv.wait_for(lk, std::chrono::nanoseconds(timeout_ns), [this] {
            return stopped || outstanding.load(std::memory_order_acquire) == 0;
        });
    }

    /// Ends the thread; fences not yet written are dropped, later deliveries too.
    void Stop() {
        {
            std::scoped_lock lk{mutex};
            if (stopped) {
                return;
            }
            stopped = true;
            stop_wait.store(true, std::memory_order_release);
        }
        cv.notify_all();
        if (thread.joinable()) {
            thread.join();
        }
        std::unique_lock lk{mutex};
        cv.wait(lk, [this] { return !busy; }); // a signal running on a delivering thread
        stats.dropped.fetch_add(entries.size(), std::memory_order_relaxed);
        entries.clear();
        outstanding.store(0, std::memory_order_release);
        cv.notify_all();
    }

    [[nodiscard]] std::uint64_t TimeoutNs() const noexcept {
        return static_cast<std::uint64_t>(timeout.count());
    }

    FenceHoldStats stats;

private:
    struct Entry {
        std::uint64_t tick;
        std::function<void()> signal;
        std::uint64_t address;
        std::uint64_t data;
        std::uint32_t num_bytes;
        Clock::time_point queued;
    };

    /// The fence `next_seq` is written. Requires the lock.
    void Released() {
        busy = false;
        ++next_seq;
        outstanding.fetch_sub(1, std::memory_order_release);
        cv.notify_all();
    }

    [[nodiscard]] bool HeadReady() const {
        return !entries.empty() && entries.begin()->first == next_seq;
    }

    void Run() {
        std::unique_lock lk{mutex};
        for (;;) {
            cv.wait(lk, [this] { return stopped || (!busy && !entries.empty()); });
            if (stopped) {
                return;
            }
            if (!HeadReady()) {
                // An earlier fence is still on its way here (behind host copies).
                const bool came =
                    cv.wait_for(lk, timeout, [this] { return stopped || busy || HeadReady(); });
                if (!came && !entries.empty() && entries.begin()->first > next_seq) {
                    const std::uint64_t skipped = entries.begin()->first - next_seq;
                    stats.lost.fetch_add(skipped, std::memory_order_relaxed);
                    outstanding.fetch_sub(skipped, std::memory_order_release);
                    next_seq = entries.begin()->first;
                    cv.notify_all();
                }
                continue;
            }
            const auto it = entries.begin();
            Entry& entry = it->second; // stays valid: nothing else erases while `busy`
            busy = true;
            lk.unlock();
            bool reached = timeline.IsFree(entry.tick);
            const auto deadline = entry.queued + timeout;
            while (!reached && !stop_wait.load(std::memory_order_acquire)) {
                const auto now = Clock::now();
                if (now >= deadline) {
                    break;
                }
                // In slices: Stop() must not wait a whole timeout.
                const auto slice = std::min<Clock::duration>(deadline - now,
                                                             std::chrono::milliseconds(20));
                reached = timeline.WaitFor(
                    entry.tick, static_cast<std::uint64_t>(
                                    std::chrono::duration_cast<std::chrono::nanoseconds>(slice)
                                        .count()));
            }
            lk.lock();
            const bool write = !stopped;
            lk.unlock();
            if (write) {
                entry.signal();
                const auto hold = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() -
                                                                         entry.queued)
                        .count());
                stats.held.fetch_add(1, std::memory_order_relaxed);
                stats.hold_ns.fetch_add(hold, std::memory_order_relaxed);
                std::uint64_t seen = stats.max_hold_ns.load(std::memory_order_relaxed);
                while (hold > seen && !stats.max_hold_ns.compare_exchange_weak(seen, hold)) {
                }
                if (!reached) {
                    stats.timeouts.fetch_add(1, std::memory_order_relaxed);
                }
            }
            lk.lock();
            if (!write) {
                busy = false;
                cv.notify_all();
                return; // Stop() drops what is left
            }
            entries.erase(it);
            Released();
        }
    }

    Timeline& timeline;
    const Clock::duration timeout;
    std::mutex mutex;
    std::condition_variable cv;
    std::map<std::uint64_t, Entry> entries; ///< by sequence number
    std::uint64_t last_seq = 0;             ///< last announced
    std::uint64_t next_seq = 1;             ///< next to write
    bool busy = false;                      ///< the fence `next_seq` is being written
    bool stopped = false;
    std::atomic<bool> stop_wait{false};
    std::atomic<std::uint64_t> outstanding{0};
    std::atomic<std::uint64_t> max_tick{0};
    std::thread thread;
};

} // namespace Vulkan
