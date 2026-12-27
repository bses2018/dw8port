// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: UC_DRAW_PROFILE=1 frame timeline and thread CPU table (see ucport_frame_timeline.h).
#include "ucport_frame_timeline.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <x86intrin.h>

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace UcTimeline {
namespace {

struct Window {
    std::uint64_t frames = 0;
    std::uint64_t period = 0, period_max = 0;
    std::uint64_t offset[NumEvents]{}; ///< sums of the offsets from the frame start
    std::uint64_t count[NumEvents]{};
    std::uint64_t after_done = 0, after_done_max = 0, after_done_count = 0;
    /// The game's flip request after the later of the two things it can wait for: the frame's
    /// last end-of-pipe label and the previous flip being shown; and how often the label was
    /// the later one.
    std::uint64_t gate_to_flip = 0, gate_to_flip_max = 0, gate_count = 0, gate_label_last = 0;
    std::uint64_t count_to_flip = 0, count_to_flip_n = 0; ///< vblank count -> flip request
    std::uint64_t label_hold = 0, label_hold_n = 0; ///< last label: recorded -> written
};

std::mutex mutex;
Window window;
std::uint64_t origin = 0;

#ifdef _WIN32
std::uint64_t FileTimeNs(const FILETIME& t) {
    return ((std::uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime) * 100;
}

/// CPU time of every thread of the process since the previous call, busiest first.
void PrintThreads(double seconds) {
    static std::unordered_map<DWORD, std::uint64_t> previous;
    struct Row {
        DWORD tid;
        std::uint64_t ns;
        std::string name;
    };
    std::vector<Row> rows;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return;
    }
    const DWORD pid = GetCurrentProcessId();
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    std::unordered_map<DWORD, std::uint64_t> current;
    using GetDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    static const auto get_description = reinterpret_cast<GetDescription>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription")));
    for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != pid) {
            continue;
        }
        const HANDLE thread =
            OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (!thread) {
            continue;
        }
        FILETIME created, exited, kernel, user;
        if (GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
            const std::uint64_t total = FileTimeNs(kernel) + FileTimeNs(user);
            current[entry.th32ThreadID] = total;
            const auto it = previous.find(entry.th32ThreadID);
            const std::uint64_t delta = it != previous.end() && total >= it->second
                                            ? total - it->second
                                            : 0;
            if (delta >= 1'000'000) {
                Row row{entry.th32ThreadID, delta, {}};
                PWSTR wide = nullptr;
                if (get_description && SUCCEEDED(get_description(thread, &wide)) && wide) {
                    for (const wchar_t* c = wide; *c && row.name.size() < 24; ++c) {
                        row.name.push_back(*c < 127 && *c >= 32 ? static_cast<char>(*c) : '?');
                    }
                    LocalFree(wide);
                }
                rows.push_back(std::move(row));
            }
        }
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
    const bool first = previous.empty();
    previous = std::move(current);
    if (first || rows.empty()) {
        return;
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ns > b.ns; });
    char line[1024];
    int n = std::snprintf(line, sizeof(line), "Threads (CPU ms per second, busiest first):");
    for (size_t i = 0; i < rows.size() && i < 14 && n < int(sizeof(line)) - 64; ++i) {
        n += std::snprintf(line + n, sizeof(line) - n, " %s[%lu] %.0f",
                           rows[i].name.empty() ? "thread" : rows[i].name.c_str(),
                           static_cast<unsigned long>(rows[i].tid), rows[i].ns / 1e6 / seconds);
    }
    std::printf("%s\n", line);
}

void ThreadTableLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    auto last = std::chrono::steady_clock::now();
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        const auto now = std::chrono::steady_clock::now();
        PrintThreads(std::chrono::duration<double>(now - last).count());
        last = now;
    }
}
#endif

} // namespace

void StartFrame(std::uint64_t now) {
    std::scoped_lock lock{mutex};
    const std::uint64_t start = origin;
    origin = now;
    std::uint64_t first[NumEvents], last[NumEvents];
    for (unsigned e = 0; e < NumEvents; ++e) {
        first[e] = stamps[e].first.exchange(0, std::memory_order_relaxed);
        last[e] = stamps[e].last.load(std::memory_order_relaxed);
    }
    if (start == 0 || now <= start || now - start > 1'000'000'000ull) {
        return; // the first frame, or a pause (loading, menu without submissions)
    }
    auto& w = window;
    ++w.frames;
    const std::uint64_t period = now - start;
    w.period += period;
    w.period_max = std::max(w.period_max, period);
    const auto in_frame = [&](std::uint64_t t) { return t >= start && t <= now; };
    const auto add = [&](Event e, std::uint64_t t) {
        if (in_frame(t)) {
            w.offset[e] += t - start;
            ++w.count[e];
            return true;
        }
        return false;
    };
    add(SubmitDone, last[SubmitDone]);
    add(HostWake, first[HostWake]);
    add(Eop, last[Eop]);
    add(FlipRequest, last[FlipRequest]);
    add(FlipShown, last[FlipShown]);
    if (in_frame(last[FlipRequest]) && last[VblankCount] && last[VblankCount] <= last[FlipRequest]) {
        w.count_to_flip += last[FlipRequest] - last[VblankCount];
        ++w.count_to_flip_n;
    }
    if (in_frame(last[LabelRecorded]) && in_frame(last[Eop]) && last[Eop] >= last[LabelRecorded]) {
        w.label_hold += last[Eop] - last[LabelRecorded];
        ++w.label_hold_n;
    }
    if (add(HostDone, last[HostDone])) {
        const std::uint64_t after = now - last[HostDone];
        w.after_done += after;
        w.after_done_max = std::max(w.after_done_max, after);
        ++w.after_done_count;
    }
    if (in_frame(last[Eop]) && in_frame(last[FlipRequest]) && last[FlipRequest] >= last[Eop]) {
        const bool shown_counts = in_frame(last[FlipShown]) && last[FlipShown] <= last[FlipRequest];
        const std::uint64_t gate =
            shown_counts ? std::max(last[Eop], last[FlipShown]) : last[Eop];
        const std::uint64_t wait = last[FlipRequest] - gate;
        w.gate_to_flip += wait;
        w.gate_to_flip_max = std::max(w.gate_to_flip_max, wait);
        ++w.gate_count;
        w.gate_label_last += gate == last[Eop];
    }
}

void MaybePrint() {
    if (!Enabled()) {
        return;
    }
    static auto window_start = std::chrono::steady_clock::now();
    static std::uint64_t window_tsc = __rdtsc();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - window_start).count();
    if (seconds < 5.0) {
        return;
    }
#ifdef _WIN32
    static std::once_flag threads_started;
    std::call_once(threads_started, [] { std::thread(ThreadTableLoop).detach(); });
#endif
    const std::uint64_t tsc = __rdtsc();
    const double cycles_per_us = double(tsc - window_tsc) / (seconds * 1e6);
    window_start = now;
    window_tsc = tsc;
    Window w;
    {
        std::scoped_lock lock{mutex};
        w = window;
        window = {};
    }
    std::uint64_t span[NumSpans];
    for (unsigned s = 0; s < NumSpans; ++s) {
        span[s] = spans[s].exchange(0, std::memory_order_relaxed);
    }
    std::uint64_t c[NumCounters];
    for (unsigned i = 0; i < NumCounters; ++i) {
        c[i] = counters[i].exchange(0, std::memory_order_relaxed);
    }
    if (w.frames) {
        const double frames = double(w.frames);
        const auto at = [&](Event e) {
            return w.count[e] ? w.offset[e] / 1e6 / double(w.count[e]) : -1.0;
        };
        std::printf(
            "Frame timeline (%llu frames): period %.2f ms (worst %.2f) | game: submit calls "
            "%.2f ms (blocked for the GPU thread %.2f, command copy %.2f), SubmitDone +%.2f | "
            "GPU thread: starts +%.2f, last end-of-pipe label +%.2f, done +%.2f (flip prepare "
            "%.2f ms) | flip: requested +%.2f, shown +%.2f | game after 'done': %.2f ms (worst "
            "%.2f) | the game requests the flip %.2f ms (worst %.2f) after the later of label and "
            "previous flip shown (the label was the later one in %.0f%% of frames); %.2f vblank "
            "ticks per frame\n",
            static_cast<unsigned long long>(w.frames), w.period / 1e6 / frames,
            w.period_max / 1e6, span[SubmitCalls] / 1e6 / frames,
            span[SubmitBlocked] / 1e6 / frames, span[PrepCopy] / 1e6 / frames, at(SubmitDone),
            at(HostWake), at(Eop), at(HostDone), span[FlipPrepare] / 1e6 / frames,
            at(FlipRequest), at(FlipShown),
            w.after_done_count ? w.after_done / 1e6 / double(w.after_done_count) : -1.0,
            w.after_done_max / 1e6,
            w.gate_count ? w.gate_to_flip / 1e6 / double(w.gate_count) : -1.0,
            w.gate_to_flip_max / 1e6,
            w.gate_count ? 100.0 * double(w.gate_label_last) / double(w.gate_count) : 0.0,
            c[VblankTicks] / frames);
        std::printf("Frame gate: flip requested %.2f ms after the last vblank count; %.2f empty "
                    "ticks, %.2f late flips, %.1f limiter polls per frame; last label written "
                    "%.2f ms after it was recorded (%llu frames)\n",
                    w.count_to_flip_n ? w.count_to_flip / 1e6 / double(w.count_to_flip_n) : -1.0,
                    c[EmptyTicks] / frames, c[LateFlips] / frames, c[LimiterPolls] / frames,
                    w.label_hold_n ? w.label_hold / 1e6 / double(w.label_hold_n) : -1.0,
                    static_cast<unsigned long long>(w.label_hold_n));
        std::printf(
            "Draw causes (per frame): render state memo misses: pass ended %.0f, clear %.0f, "
            "other targets/state %.0f, target bound as texture %.0f, no memo %.0f | unprepared "
            "draws: worker not there yet %.0f, not preparable %.0f, registers differ %.0f, "
            "tables differ %.0f | vertex ranges: %.0f index scans, %.0f indices, %.2f ms, "
            "%.0f scans skipped\n",
            c[MemoNotRendering] / frames, c[MemoClear] / frames, c[MemoSignature] / frames,
            c[MemoImageBound] / frames, c[MemoInvalid] / frames, c[PrepPending] / frames,
            c[PrepUnavailable] / frames, c[PrepChecksum] / frames, c[PrepRejected] / frames,
            c[RangeScans] / frames, c[RangeIndices] / frames,
            c[RangeCycles] / cycles_per_us / 1e3 / frames, c[RangeSkipped] / frames);
        std::printf("Draw neighbours (per frame): %.0f draws, %.0f blended | same as the draw "
                    "before: pipeline %.0f, and textures %.0f, and vertex buffers %.0f (%.0f "
                    "blended)\n",
                    c[DrawsRecorded] / frames, c[DrawsBlended] / frames, c[SamePipeline] / frames,
                    c[SameTextures] / frames, c[SameVertices] / frames,
                    c[SameVerticesBlended] / frames);
    }
}

} // namespace UcTimeline
