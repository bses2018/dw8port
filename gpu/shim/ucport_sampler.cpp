// SPDX-License-Identifier: GPL-2.0-or-later
#include "ucport_sampler.h"

#ifdef _WIN32
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <psapi.h>

namespace UcSampler {
namespace {

struct Target {
    std::string name;
    HANDLE handle;
    DWORD64 stack_base; ///< the walk stops when the stack pointer leaves the thread's stack
};

std::mutex targets_mutex;
std::vector<Target> targets;
std::once_flag started;

const char* OutputPath() {
    const char* env = std::getenv("UC_SAMPLE_PROFILE");
    return env && env[0] ? env : nullptr;
}

/// "module+offset" for an address: the module's file name and the offset from its base.
std::string Describe(DWORD64 address) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(address), &module)) {
        char text[32];
        std::snprintf(text, sizeof(text), "?+%llx", static_cast<unsigned long long>(address));
        return text;
    }
    char path[MAX_PATH];
    const DWORD n = GetModuleFileNameA(module, path, sizeof(path));
    const char* base = path;
    for (DWORD i = 0; i < n; ++i) {
        if (path[i] == '\\' || path[i] == '/') base = path + i + 1;
    }
    char text[MAX_PATH + 32];
    std::snprintf(text, sizeof(text), "%s+%llx", base,
                  static_cast<unsigned long long>(address - reinterpret_cast<DWORD64>(module)));
    return text;
}

/// Code the walk may unwind through: modules with trusted unwind tables. The walk stops at other
/// code (NVIDIA's DLSS and driver modules, JIT code): unwinding there faulted in ntdll.
struct Range {
    DWORD64 begin, end;
};
std::vector<Range> UnwindableModules() {
    std::vector<Range> ranges;
    HMODULE modules[1024];
    DWORD bytes = 0;
    const HANDLE process = GetCurrentProcess();
    if (!EnumProcessModules(process, modules, sizeof(modules), &bytes)) {
        return ranges;
    }
    for (DWORD i = 0; i < bytes / sizeof(HMODULE); ++i) {
        char path[MAX_PATH];
        const DWORD n = GetModuleFileNameA(modules[i], path, sizeof(path));
        const char* base = path;
        for (DWORD c = 0; c < n; ++c) {
            if (path[c] == '\\' || path[c] == '/') base = path + c + 1;
        }
        if (_strnicmp(base, "nv", 2) == 0 || _strnicmp(base, "ucport_dlss", 11) == 0) {
            continue;
        }
        MODULEINFO info{};
        if (GetModuleInformation(process, modules[i], &info, sizeof(info))) {
            const auto begin = reinterpret_cast<DWORD64>(info.lpBaseOfDll);
            ranges.push_back({begin, begin + info.SizeOfImage});
        }
    }
    return ranges;
}

/// Whether the bytes before `ret` are a call instruction (rel32, register, memory forms).
bool AfterCall(DWORD64 ret) {
    const auto* b = reinterpret_cast<const unsigned char*>(ret);
    if (b[-5] == 0xE8) return true;                                   // call rel32
    if (b[-6] == 0xFF && (b[-5] & 0x38) == 0x10) return true;         // call [rip/reg+disp32]
    if (b[-3] == 0xFF && (b[-2] & 0x38) == 0x10) return true;         // call [reg+disp8]
    if (b[-2] == 0xFF && (b[-1] & 0xF8) == 0xD0) return true;         // call reg
    if (b[-3] >= 0x40 && b[-3] <= 0x4F && b[-2] == 0xFF && (b[-1] & 0xF8) == 0xD0) return true;
    return false;
}

void SamplerLoop() {
    const char* path = OutputPath();
    FILE* out = std::fopen(path, "w");
    if (!out) {
        std::printf("Sampler: cannot write %s\n", path);
        return;
    }
    std::printf("Sampler: writing samples to %s\n", path);
    std::vector<DWORD64> frames;
    frames.reserve(32); // no allocation while a target is suspended (it may hold the heap lock)
    std::string line;
    unsigned long long samples = 0;
    std::vector<Range> unwindable = UnwindableModules();
    DWORD64 exe_begin = 0, exe_end = 0;
    {
        MODULEINFO info{};
        if (GetModuleInformation(GetCurrentProcess(), GetModuleHandleA(nullptr), &info,
                                 sizeof(info))) {
            exe_begin = reinterpret_cast<DWORD64>(info.lpBaseOfDll);
            exe_end = exe_begin + info.SizeOfImage;
        }
    }
    const auto can_unwind = [&](DWORD64 rip) {
        for (const Range& range : unwindable) {
            if (rip >= range.begin && rip < range.end) return true;
        }
        return false;
    };
    for (unsigned loop = 1;; ++loop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (loop % 2048 == 0) { // modules loaded since (no target suspended now)
            unwindable = UnwindableModules();
        }
        if (loop % 512 == 0) { // time marks: profiles of parts of a run
            std::fprintf(out, "# t=%lld\n",
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(
                                                    std::chrono::system_clock::now().time_since_epoch())
                                                    .count()));
        }
        std::vector<Target> now;
        {
            std::scoped_lock lock{targets_mutex};
            now = targets;
        }
        for (const auto& target : now) {
            if (SuspendThread(target.handle) == static_cast<DWORD>(-1)) {
                continue;
            }
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            frames.clear();
            if (GetThreadContext(target.handle, &context)) {
                // No unwinder (ntdll's raced with the NVIDIA driver's run-time function tables and
                // faulted): the current instruction, then every stack value that returns into this
                // executable right after a call instruction. Reads stay within the thread's stack
                // and this executable; an occasional stale frame is fine for a profile.
                frames.push_back(context.Rip);
                for (DWORD64 slot = context.Rsp & ~7ull;
                     slot + 8 <= target.stack_base && slot < context.Rsp + 0x20000 &&
                     frames.size() < 24;
                     slot += 8) {
                    const DWORD64 value = *reinterpret_cast<const DWORD64*>(slot);
                    if (value >= exe_begin + 16 && value < exe_end && AfterCall(value)) {
                        frames.push_back(value);
                    }
                }
            }
            ResumeThread(target.handle);
            // Describe after resuming: module lookups take loader locks the thread may hold.
            line = target.name;
            for (const DWORD64 frame : frames) {
                line += ' ';
                line += Describe(frame);
            }
            line += '\n';
            std::fputs(line.c_str(), out);
            if (++samples % 4096 == 0) {
                std::fflush(out);
            }
        }
    }
}

} // namespace

void RegisterCurrentThread(const char* name) {
    if (!OutputPath()) {
        return;
    }
    HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                   THREAD_QUERY_INFORMATION,
                               FALSE, GetCurrentThreadId());
    if (!handle) {
        return;
    }
    {
        std::scoped_lock lock{targets_mutex};
        const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
        targets.push_back({name, handle, reinterpret_cast<DWORD64>(tib->StackBase)});
    }
    std::call_once(started, [] { std::thread(SamplerLoop).detach(); });
}

} // namespace UcSampler

#else

namespace UcSampler {
void RegisterCurrentThread(const char*) {}
} // namespace UcSampler

#endif
