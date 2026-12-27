// dw8port: Vulkan::FenceHoldQueue (UC_SHARED_ORDER) on a fake GPU timeline: no fence is written
// before its tick, fences are written in announce order whatever order they are delivered in,
// the watchdog writes a fence whose tick never comes, a fence that is never delivered does not
// block the rest, and shutdown drops what is left.
// clang++ -O2 -std=c++20 -I gpu/shadps4 tests/test_fence_hold.cpp -o fence-hold-test
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "video_core/renderer_vulkan/vk_fence_hold.h"

using namespace std::chrono_literals;
using u64 = std::uint64_t;

struct FakeTimeline {
    bool IsFree(u64 tick) const {
        return reached.load() >= tick;
    }
    bool WaitFor(u64 tick, u64 timeout_ns) {
        std::unique_lock lk{mutex};
        return cv.wait_for(lk, std::chrono::nanoseconds(timeout_ns),
                           [&] { return reached.load() >= tick; });
    }
    void Reach(u64 tick) {
        {
            std::scoped_lock lk{mutex};
            reached.store(tick);
        }
        cv.notify_all();
    }
    std::atomic<u64> reached{0};
    std::mutex mutex;
    std::condition_variable cv;
};

using Queue = Vulkan::FenceHoldQueue<FakeTimeline>;

static int failures = 0;
#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::printf("FAILED line %d: %s\n", __LINE__, #cond);                                  \
            ++failures;                                                                            \
        }                                                                                          \
    } while (0)

struct Log {
    void Add(u64 id, u64 tick, const FakeTimeline& timeline) {
        std::scoped_lock lk{mutex};
        order.push_back(id);
        early += timeline.reached.load() < tick;
    }
    std::mutex mutex;
    std::vector<u64> order;
    int early = 0;
};

// Off and nothing queued: the token says bypass and Deliver runs the signal on the caller.
static void TestBypass() {
    FakeTimeline timeline;
    Queue queue{timeline};
    const auto token = queue.Announce(0, false);
    CHECK(token.bypass);
    int ran = 0;
    queue.Deliver(token, [&] { ++ran; });
    CHECK(ran == 1);
    CHECK(queue.Outstanding() == 0);
    CHECK(queue.stats.announced.load() == 0);
}

// A reached tick with nothing ahead is written at once, on the delivering thread.
static void TestInline() {
    FakeTimeline timeline;
    timeline.Reach(5);
    Queue queue{timeline};
    const auto token = queue.Announce(5, true);
    CHECK(!token.bypass);
    std::thread::id ran_on;
    queue.Deliver(token, [&] { ran_on = std::this_thread::get_id(); });
    CHECK(ran_on == std::this_thread::get_id());
    CHECK(queue.Outstanding() == 0);
    CHECK(queue.stats.inline_runs.load() == 1);
}

// Held until the tick; Value() answers meanwhile; NeedsFlush follows the unsubmitted tick.
static void TestHoldAndValue() {
    FakeTimeline timeline;
    Queue queue{timeline, 5'000'000'000ull};
    Log log;
    const auto a = queue.Announce(3, true);
    const auto b = queue.Announce(3, true);
    const auto c = queue.Announce(4, true);
    queue.Deliver(a, [&] { log.Add(1, 3, timeline); }, 0x1000, 0x1111222233334444ull, 8);
    queue.Deliver(b, [&] { log.Add(2, 3, timeline); }, 0x1000, 0x55, 4);
    queue.Deliver(c, [&] { log.Add(3, 4, timeline); });
    std::this_thread::sleep_for(50ms);
    CHECK(log.order.empty());
    CHECK(queue.Outstanding() == 3);
    std::uint32_t value = 0;
    CHECK(queue.Value(0x1000, value) && value == 0x55);       // the newest fence at the address
    CHECK(queue.Value(0x1004, value) && value == 0x11112222); // upper half of the 8-byte one
    CHECK(!queue.Value(0x2000, value));
    CHECK(queue.NeedsFlush(4));  // a fence waits for tick 4, which the next submission signals
    CHECK(!queue.NeedsFlush(5)); // everything waited for is submitted
    timeline.Reach(3);
    std::this_thread::sleep_for(50ms);
    CHECK(log.order.size() == 2);
    CHECK(queue.Outstanding() == 1);
    timeline.Reach(4);
    CHECK(queue.WaitEmpty(2'000'000'000ull));
    CHECK((log.order == std::vector<u64>{1, 2, 3}));
    CHECK(log.early == 0);
    CHECK(!queue.Value(0x1000, value));
    CHECK(queue.stats.held.load() == 3 && queue.stats.timeouts.load() == 0);
}

// Deliveries in any order from several threads, ticks reached at random times: announce order
// and "never before its tick" hold; switching off while fences are held keeps the order.
static void TestOrderStress() {
    FakeTimeline timeline;
    Queue queue{timeline, 5'000'000'000ull};
    Log log;
    constexpr u64 Count = 4000;
    std::vector<Vulkan::FenceToken> tokens;
    std::mt19937 rng{7};
    u64 tick = 1;
    for (u64 i = 0; i < Count; ++i) {
        tick += rng() % 8 == 0;
        // The last quarter is announced "off" (tick 0): still queued behind the held ones.
        const bool on = i < Count * 3 / 4;
        tokens.push_back(queue.Announce(on ? tick : 0, on));
        CHECK(!tokens.back().bypass);
    }
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            std::mt19937 local{unsigned(100 + t)};
            while (!go.load()) {
            }
            // Thread t delivers every 4th token; within a window of 8 in shuffled order.
            std::vector<u64> mine;
            for (u64 i = t; i < Count; i += 4) {
                mine.push_back(i);
            }
            for (size_t i = 0; i + 1 < mine.size(); i += 2) {
                if (local() & 1) {
                    std::swap(mine[i], mine[i + 1]);
                }
            }
            for (const u64 i : mine) {
                queue.Deliver(tokens[i], [&log, &timeline, i, tk = tokens[i].tick] {
                    log.Add(i, tk, timeline);
                });
                if (local() % 64 == 0) {
                    std::this_thread::sleep_for(100us);
                }
            }
        });
    }
    std::thread gpu([&] {
        for (u64 reach = 1; reach <= tick; ++reach) {
            std::this_thread::sleep_for(200us);
            timeline.Reach(reach);
        }
    });
    go.store(true);
    for (auto& thread : threads) {
        thread.join();
    }
    gpu.join();
    CHECK(queue.WaitEmpty(10'000'000'000ull));
    CHECK(log.order.size() == Count);
    bool ordered = true;
    for (u64 i = 0; i < log.order.size(); ++i) {
        ordered &= log.order[i] == i;
    }
    CHECK(ordered);
    CHECK(log.early == 0);
    CHECK(queue.stats.timeouts.load() == 0 && queue.stats.lost.load() == 0);
    // Nothing held any more and off: bypass again.
    CHECK(queue.Announce(0, false).bypass);
}

// The watchdog: a tick that never comes is written after the timeout, counted, and the
// fences behind it follow (no cascade of timeouts: each is bounded from its own delivery).
static void TestWatchdog() {
    FakeTimeline timeline;
    Queue queue{timeline, 100'000'000ull};
    Log log;
    const auto start = std::chrono::steady_clock::now();
    std::vector<Vulkan::FenceToken> tokens;
    for (u64 i = 0; i < 20; ++i) {
        tokens.push_back(queue.Announce(9, true));
    }
    for (u64 i = 0; i < 20; ++i) {
        queue.Deliver(tokens[i], [&, i] { log.Add(i, 0, timeline); });
    }
    CHECK(queue.WaitEmpty(5'000'000'000ull));
    const auto took = std::chrono::steady_clock::now() - start;
    CHECK(took >= 95ms);
    CHECK(took < 400ms); // 20 fences, one timeout in all
    CHECK(log.order.size() == 20);
    CHECK(queue.stats.timeouts.load() == 20);
}

// A fence that is announced but never delivered is given up on; a late delivery still runs.
static void TestLost() {
    FakeTimeline timeline;
    timeline.Reach(100);
    Queue queue{timeline, 100'000'000ull};
    Log log;
    const auto a = queue.Announce(1, true);
    const auto b = queue.Announce(1, true);
    queue.Deliver(b, [&] { log.Add(2, 1, timeline); });
    std::this_thread::sleep_for(30ms);
    CHECK(log.order.empty()); // waits for `a`
    std::this_thread::sleep_for(250ms);
    CHECK((log.order == std::vector<u64>{2}));
    CHECK(queue.stats.lost.load() == 1);
    CHECK(queue.Outstanding() == 0);
    queue.Deliver(a, [&] { log.Add(1, 1, timeline); });
    CHECK((log.order == std::vector<u64>{2, 1}));
    CHECK(queue.stats.late.load() == 1);
    CHECK(queue.Outstanding() == 0);
}

// Shutdown with fences pending: none is written, Stop() returns promptly, later deliveries
// are dropped.
static void TestShutdown() {
    FakeTimeline timeline;
    int ran = 0;
    const auto start = std::chrono::steady_clock::now();
    {
        Queue queue{timeline, 5'000'000'000ull};
        const auto a = queue.Announce(50, true);
        const auto b = queue.Announce(50, true);
        const auto c = queue.Announce(50, true);
        queue.Deliver(a, [&] { ++ran; });
        queue.Deliver(b, [&] { ++ran; });
        std::this_thread::sleep_for(20ms);
        queue.Stop();
        queue.Deliver(c, [&] { ++ran; });
        CHECK(queue.Outstanding() == 0);
        CHECK(queue.Announce(1, true).bypass);
    }
    CHECK(ran == 0);
    CHECK(std::chrono::steady_clock::now() - start < 1s);
}

int main() {
    TestBypass();
    TestInline();
    TestHoldAndValue();
    TestOrderStress();
    TestWatchdog();
    TestLost();
    TestShutdown();
    if (failures) {
        std::printf("fence hold test: %d FAILED\n", failures);
        return 1;
    }
    std::printf("fence hold test: all passed\n");
    return 0;
}
