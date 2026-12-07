// dw8port extras: Discord Rich Presence (gpu/shim/ucport_extras.cpp) against a fake Discord on a
// private pipe (UC_DISCORD_PIPE), never the real one. Windows:
//   clang++ -std=c++20 -Igpu/shim -o test_extras_discord.exe tests/test_extras_discord.cpp
//       gpu/shim/ucport_extras.cpp gpu/shim/ucport_extras_settings.cpp
// Expected: a handshake with the default application id, "In battle / Playing as Zhao Yun", then
// "In the menus", then "Discord: presence off" when it is turned off.
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include "ucport_extras.h"
namespace UcCheats {
bool in_battle = false;
bool InBattle() { return in_battle; }
int LastPlayedOfficer() { return 10; }
int OfficerCount() { return 82; }
const char* OfficerName(int) { return "Zhao Yun"; }
}
static bool rd(HANDLE h, uint32_t& op, std::string& s) {
    uint32_t hd[2];
    DWORD got;
    if (!ReadFile(h, hd, 8, &got, nullptr) || got != 8) return false;
    op = hd[0];
    s.assign(hd[1], '\0');
    return !hd[1] || (ReadFile(h, s.data(), hd[1], &got, nullptr) && got == hd[1]);
}
static void wr(HANDLE h, uint32_t op, const std::string& s) {
    uint32_t hd[2] = {op, (uint32_t)s.size()};
    DWORD w;
    WriteFile(h, hd, 8, &w, nullptr);
    WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
}
int main() {
    const wchar_t* name = L"\\\\.\\pipe\\dw8-discord-test";
    SetEnvironmentVariableW(L"UC_DISCORD_PIPE", name);
    HANDLE p = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1,
                                65536, 65536, 0, nullptr);
    std::thread server([p] {
        ConnectNamedPipe(p, nullptr);
        uint32_t op;
        std::string s;
        int n = 0;
        while (rd(p, op, s)) {
            std::printf("server got op %u: %s\n", op, s.c_str());
            std::fflush(stdout);
            if (op == 4) continue;
            if (op == 0) {
                wr(p, 1, "{\"cmd\":\"DISPATCH\",\"evt\":\"READY\",\"data\":{}}");
            } else {
                auto at = s.find("\"nonce\":\"");
                std::string nonce = s.substr(at + 9, s.find('"', at + 9) - at - 9);
                wr(p, 3, "{\"ping\":1}");
                wr(p, 1, "{\"cmd\":\"SET_ACTIVITY\",\"data\":{},\"evt\":null,\"nonce\":\"" + nonce + "\"}");
                ++n;
            }
        }
        std::printf("server done\n");
    });
    UcExtras::OnPresent(); // off: nothing
    UcExtras::SetSetting("discord_presence", "1");
    UcExtras::OnPresent();
    Sleep(1500);
    UcCheats::in_battle = true;
    UcExtras::OnPresent();
    Sleep(1500);
    UcCheats::in_battle = false;
    UcExtras::OnPresent();
    Sleep(1500);
    UcExtras::SetSetting("discord_presence", "0");
    UcExtras::OnPresent();
    server.join();
    FILE* f = std::fopen("ini.txt", "w");
    UcExtras::SaveSettings(f);
    std::fclose(f);
    return 0;
}
