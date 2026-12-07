// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port extras, present-thread side (ucport_extras.h): Discord Rich Presence and the startup
// timing marks.
//
// Discord: only Discord's local IPC pipe (\\.\pipe\discord-ipc-N), no network access of our own
// and no SDK; a background thread owns the pipe, so a missing or slow Discord never stalls a
// frame. It starts only when discord_presence=1. Frames: u32 opcode | u32 length | UTF-8 JSON
// (op 0 handshake {"v":1,"client_id":..} -> READY; op 1 SET_ACTIVITY; op 2 close; op 3 ping ->
// op 4 pong). Closing the pipe clears the presence. Adapted from OCTR
// (github.com/Ryu7w7/OCTR-NitroFueled-PC, launcher/windows/discord_presence.cpp,
// GPL-2.0-or-later), without its invites.
#include "ucport_extras.h"
#include "ucport_cheats.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

extern "C" void ucgpu_startup_mark(const char* what);

namespace UcExtras {

namespace {

// ---- Startup timing (UC_STARTUP_TIMING=1): "Startup: +N ms <what>" lines in run.log ----------

std::mutex startup_mutex;
bool startup_on = [] {
    const char* env = std::getenv("UC_STARTUP_TIMING");
    return env && env[0] == '1';
}();
std::chrono::steady_clock::time_point startup_origin{};
bool startup_started = false;

// ---- Discord ---------------------------------------------------------------------------------

struct Activity {
    std::string details, state;
    int64_t start = 0;
    bool operator==(const Activity& o) const {
        return details == o.details && state == o.state && start == o.start;
    }
};

std::mutex discord_mutex;
std::condition_variable discord_cv;
bool discord_enabled = false;
std::string discord_app;
Activity discord_activity;
uint64_t discord_version = 0;

std::string Escape(const std::string& s) {
    std::string out;
    for (const unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += char(c);
        } else if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else {
            out += char(c);
        }
    }
    return out;
}

#ifdef _WIN32
class Pipe {
public:
    ~Pipe() { Close(); }
    bool Open() {
        // Tests: UC_DISCORD_PIPE=\\.\pipe\<name> talks to a fake Discord instead.
        wchar_t only[256];
        const DWORD n = GetEnvironmentVariableW(L"UC_DISCORD_PIPE", only, 256);
        if (n > 0 && n < 256) {
            handle_ = CreateFileW(only, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            return handle_ != INVALID_HANDLE_VALUE;
        }
        for (int i = 0; i < 10; ++i) {
            const std::wstring name = L"\\\\.\\pipe\\discord-ipc-" + std::to_wstring(i);
            HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                handle_ = h;
                return true;
            }
        }
        return false;
    }
    void Close() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }
    bool IsOpen() const { return handle_ != INVALID_HANDLE_VALUE; }
    static constexpr DWORD kGone = ~DWORD{0};
    DWORD Available() const {
        DWORD avail = 0;
        return PeekNamedPipe(handle_, nullptr, 0, nullptr, &avail, nullptr) ? avail : kGone;
    }
    bool Write(uint32_t op, const std::string& json) {
        std::string frame(8 + json.size(), '\0');
        const uint32_t len = uint32_t(json.size());
        std::memcpy(frame.data(), &op, 4);
        std::memcpy(frame.data() + 4, &len, 4);
        std::memcpy(frame.data() + 8, json.data(), json.size());
        DWORD written = 0;
        return WriteFile(handle_, frame.data(), DWORD(frame.size()), &written, nullptr) && written == frame.size();
    }
    /// One frame, giving up after timeout_ms without blocking on an idle pipe.
    bool Read(uint32_t& op, std::string& json, DWORD timeout_ms) {
        uint32_t header[2];
        if (!ReadExact(header, sizeof header, timeout_ms) || header[1] > 64 * 1024) return false;
        op = header[0];
        json.assign(header[1], '\0');
        return header[1] == 0 || ReadExact(json.data(), header[1], timeout_ms);
    }

private:
    bool ReadExact(void* dst, DWORD size, DWORD timeout_ms) {
        const ULONGLONG deadline = GetTickCount64() + timeout_ms;
        DWORD avail;
        while ((avail = Available()) != kGone && avail < size) {
            if (GetTickCount64() >= deadline) return false;
            Sleep(10);
        }
        if (avail == kGone) return false;
        DWORD got = 0;
        return ReadFile(handle_, dst, size, &got, nullptr) && got == size;
    }
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

/// Sends a frame and waits for the reply with this nonce, answering pings on the way.
bool Request(Pipe& pipe, const std::string& json, const std::string& nonce, std::string& reply) {
    if (!pipe.Write(1, json)) return false;
    const ULONGLONG deadline = GetTickCount64() + 3000;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) return false;
        uint32_t op = 0;
        std::string frame;
        if (!pipe.Read(op, frame, DWORD(deadline - now))) return false;
        if (op == 3) {
            if (!pipe.Write(4, frame)) return false;
            continue;
        }
        if (op == 2) return false;
        if (op == 1 && frame.find("\"nonce\":\"" + nonce + "\"") != std::string::npos) {
            reply = std::move(frame);
            return true;
        }
    }
}

void DiscordThread() {
    Pipe pipe;
    std::string connected;
    uint64_t sent = ~uint64_t{0}, nonce = 0;
    ULONGLONG last_attempt = 0;
    bool logged_missing = false;
    std::unique_lock lock{discord_mutex};
    for (;;) {
        const bool enabled = discord_enabled;
        const std::string app = discord_app;
        const Activity activity = discord_activity;
        const uint64_t version = discord_version;
        lock.unlock();
        if (pipe.IsOpen() && pipe.Available() == Pipe::kGone) {
            pipe.Close(); // Discord quit: send again once it is back
            connected.clear();
        }
        if (!enabled) {
            if (pipe.IsOpen()) std::printf("Discord: presence off\n");
            pipe.Close();
            connected.clear();
            sent = ~uint64_t{0};
        } else if ((sent != version || !pipe.IsOpen()) &&
                   (pipe.IsOpen() || !last_attempt || GetTickCount64() - last_attempt >= 15000)) {
            if (!pipe.IsOpen() || connected != app) {
                pipe.Close();
                last_attempt = GetTickCount64();
                if (!pipe.Open()) {
                    if (!logged_missing) std::printf("Discord: not running (retrying every 15 s)\n");
                    logged_missing = true;
                } else {
                    uint32_t op = 0;
                    std::string reply;
                    if (!pipe.Write(0, "{\"v\":1,\"client_id\":\"" + Escape(app) + "\"}") ||
                        !pipe.Read(op, reply, 3000) || op != 1 || reply.find("\"READY\"") == std::string::npos) {
                        std::printf("Discord: handshake refused: %.200s\n", reply.c_str());
                        pipe.Close();
                    } else {
                        connected = app;
                        logged_missing = false;
                        std::printf("Discord: connected (application %s)\n", app.c_str());
                    }
                }
            }
            if (pipe.IsOpen()) {
                const std::string n = std::to_string(++nonce);
                std::string json = "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" +
                                   std::to_string(GetCurrentProcessId()) + ",\"activity\":{\"details\":\"" +
                                   Escape(activity.details) + "\"";
                if (!activity.state.empty()) json += ",\"state\":\"" + Escape(activity.state) + "\"";
                if (activity.start > 0) json += ",\"timestamps\":{\"start\":" + std::to_string(activity.start) + "}";
                json += "}},\"nonce\":\"" + n + "\"}";
                std::string reply;
                if (Request(pipe, json, n, reply)) {
                    sent = version;
                    if (reply.find("\"evt\":\"ERROR\"") != std::string::npos) {
                        std::printf("Discord: activity refused: %.200s\n", reply.c_str());
                    }
                } else {
                    pipe.Close();
                    connected.clear();
                }
            }
        }
        // Pings while idle.
        while (pipe.IsOpen()) {
            const DWORD avail = pipe.Available();
            if (avail == Pipe::kGone || avail < 8) break;
            uint32_t op = 0;
            std::string frame;
            if (!pipe.Read(op, frame, 1000) || op == 2 || (op == 3 && !pipe.Write(4, frame))) {
                pipe.Close();
                connected.clear();
            }
        }
        lock.lock();
        discord_cv.wait_for(lock, std::chrono::seconds(1),
                            [&] { return discord_version != version; });
    }
}
#endif

void UpdateDiscord(bool enabled, const Activity& activity) {
#ifdef _WIN32
    const std::string app = DiscordAppId();
    std::scoped_lock lock{discord_mutex};
    static bool started = false;
    if (!started) {
        if (!enabled) return; // the thread starts the first time it is turned on
        started = true;
        // Lives with the process; the pipe (and with it the presence) closes when it exits.
        std::thread(DiscordThread).detach();
    }
    if (discord_enabled == enabled && discord_app == app && discord_activity == activity) return;
    discord_enabled = enabled;
    discord_app = app;
    discord_activity = activity;
    ++discord_version;
    discord_cv.notify_all();
#else
    (void)enabled;
    (void)activity;
#endif
}

} // namespace

void OnPresent() {
    if (startup_on) {
        static bool first = true;
        if (first) {
            first = false;
            ucgpu_startup_mark("first frame presented");
        }
    }
    // Discord: once a second.
    static auto next = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now < next) {
        return;
    }
    next = now + std::chrono::seconds(1);
    static bool ever = false;
    const bool enabled = Get().discord_presence.load(std::memory_order_relaxed);
    if (!enabled && !ever) {
        return; // never turned on: nothing to do
    }
    ever = true;
    static const int64_t session_start = int64_t(std::time(nullptr));
    Activity activity;
    activity.start = session_start;
    if (UcCheats::InBattle()) {
        activity.details = "In battle";
        const int officer = UcCheats::LastPlayedOfficer();
        if (officer >= 0 && officer < UcCheats::OfficerCount()) {
            if (const char* name = UcCheats::OfficerName(officer); name && *name) {
                activity.state = std::string("Playing as ") + name;
            }
        }
    } else {
        activity.details = "In the menus";
    }
    UpdateDiscord(enabled, activity);
}

} // namespace UcExtras

/// The time since the first mark (the loader's start), printed with UC_STARTUP_TIMING=1.
extern "C" void ucgpu_startup_mark(const char* what) {
    using namespace UcExtras;
    if (!startup_on) {
        return;
    }
    std::scoped_lock lock{startup_mutex};
    const auto now = std::chrono::steady_clock::now();
    if (!startup_started) {
        startup_started = true;
        startup_origin = now;
    }
    std::printf("Startup: +%lld ms %s\n",
                static_cast<long long>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - startup_origin).count()),
                what ? what : "");
    std::fflush(stdout);
}
