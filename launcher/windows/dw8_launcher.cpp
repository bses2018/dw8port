// SPDX-License-Identifier: GPL-2.0-or-later
// DW8 Launcher (Windows): Play, game folder, settings (dw8port.ini, the in-game menu's file),
// controllers and keyboard (input.ini), mods (tools/dw8_mods.py), save backups and achievements.
// Dear ImGui on Win32 + Direct3D 11, linked statically: one .exe next to DynastyWarriors8.exe.
// Modelled on OCTR's launcher (github.com/Ryu7w7/OCTR-NitroFueled-PC, launcher/windows/launcher.cpp,
// GPL-2.0-or-later): borderless window with its own title bar, hero artwork, side menu, cards.
//
//   DW8Launcher.exe                       the window
//   DW8Launcher.exe --play [--restarted]  the game with the saved settings, no window (the
//                                         in-game "Apply and restart" and dw8-play.exe use it)
//   DW8Launcher.exe --play --dry-run      prepares everything but starts nothing; the command
//                                         and environment go to <data>/launcher.log (tests)
//   DW8Launcher.exe --screenshot <dir> [--size WxH] [--scale S]
//                                         renders every page to <dir>/*.png and exits (writes
//                                         nothing else; for documentation and checks)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <hidsdi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include "dw8_launcher_core.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

using namespace dw8l;

namespace {

constexpr const char* kVersion = "0.1";
constexpr int kFontBold = 101, kFontMedium = 102, kFontText = 103;  // RCDATA (dw8_launcher.rc)

// ---------------------------------------------------------------------------------------------
// Colours: black lacquer, crimson and gold.

constexpr ImU32 C(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }
const ImU32 kBg = C(13, 10, 9), kPanel = C(21, 16, 14), kCard = C(29, 22, 19), kCardLine = C(62, 45, 34);
const ImU32 kCrimson = C(168, 35, 27), kCrimsonHi = C(196, 46, 34), kCrimsonDark = C(96, 20, 16);
const ImU32 kGold = C(217, 180, 95), kGoldDim = C(150, 120, 60);
const ImU32 kText = C(239, 230, 214), kMuted = C(168, 156, 138), kOk = C(127, 191, 106), kBad = C(224, 96, 79),
            kWarn = C(224, 169, 79);
ImVec4 V(ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); }

// ---------------------------------------------------------------------------------------------
// State

struct Texture {
    ID3D11ShaderResourceView* srv = nullptr;
    int width = 0, height = 0;
};

struct InputConfig;
struct ModEntry {
    std::string archive;
    int index = 0;
    std::uintmax_t size = 0;
};
struct ModInfo {
    std::string folder, name, author, version, description, model_pool;
    std::vector<ModEntry> entries;
    std::vector<std::string> problems;
    std::vector<std::pair<std::string, std::string>> env;
    fs::path dir, preview;
    bool enabled = true;
};
struct ModLibrary {
    bool enabled = true;
    std::vector<ModInfo> mods;
    double scanned = -100.0;
};
struct Achievement {
    std::string id, name, description, unlocked, grade;
    fs::path icon;
    bool done = false, hidden = false;
};
struct Controller {
    std::string name, ids;
};

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swap = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;

struct App {
    HWND hwnd = nullptr;
    float scale = 1.0f;
    bool readonly = false;  // --screenshot: nothing is written
    Paths paths;
    IniFile launcher_ini, game_ini;
    std::time_t game_ini_time = 0;
    LauncherSettings ls;
    int page = 0;
    // Folder checks (refreshed when the folders change).
    GameInfo game;
    fs::path game_dir;
    PythonInfo python;
    fs::path dlls;
    bool converted = false, dlss = false;
    // NVIDIA DLSS: the bridge (ucport_dlss.dll) ships with the port; NVIDIA's runtime is
    // downloaded from NVIDIA only after the player accepts NVIDIA's license.
    bool dlss_bridge = false, dlss_fg_installed = false;
    // DW8 uses DLSS only as DLAA (frame generation is off in this port): nvngx_dlss.dll only.
    bool dlss_dialog = false, dlss_accept = false, dlss_fg = false;
    std::atomic<bool> dlss_busy{false};
    std::atomic<bool> dlss_cancel{false};
    std::atomic<std::uint64_t> dlss_done{0};
    std::uint64_t dlss_total = 0;
    std::mutex dlss_mutex;
    std::string dlss_message;
    bool dlss_failed = false;
    // HD textures: built on this PC from the player's game files (tools/dw8_hd_textures.py).
    // hd_levels: bit n-1 set when level n is finished in user/textures/hd/dw8-hd-set.txt.
    int hd_levels = 0;
    bool hd_dialog = false, hd_accept = false, hd_failed = false;
    std::atomic<bool> hd_busy{false}, hd_cancel{false}, hd_status_busy{false}, hd_have_status{false};
    std::atomic<std::uint64_t> hd_need{0}, hd_disk_need{0}, hd_disk_free{0}, hd_dl_done{0}, hd_dl_total{0};
    std::atomic<int> hd_done[3]{}, hd_total[3]{}, hd_eta{-1};
    std::mutex hd_mutex;
    std::string hd_message, hd_texture, hd_gpu, hd_status_error;
    double checked = -100.0;
    // Launch.
    std::thread worker;
    std::atomic<bool> busy{false};
    std::atomic<bool> game_ours{false};
    HANDLE process = nullptr;
    std::mutex log_mutex;
    std::deque<std::string> log;
    std::vector<std::string> game_log;
    double game_log_read = -100.0;
    bool running = false;  // DynastyWarriors8.exe exists (ours or not)
    double running_checked = -100.0;
    bool confirm_stop = false, want_close = false;
    // Pages.
    ModLibrary mods;
    std::vector<std::string> mods_output;
    std::vector<SaveSlot> saves;
    std::vector<SaveBackup> backups;
    double saves_scanned = -100.0;
    std::string save_message;
    char backup_label[96] = "";
    int confirm_restore = -1, confirm_delete = -1;
    std::vector<Achievement> achievements;
    std::time_t achievements_time = -1;
    std::string achievements_error;
    int achievement_filter = 0;
    std::vector<Controller> controllers;
    double controllers_scanned = -100.0;
    int capture_action = -1, capture_slot = 0;
    bool capture_armed = false;
    ImVec4 capture_cancel{};  // screen rect of the capture dialog's Cancel button
    bool confirm_reset_keys = false;
    char game_dir_buf[1024] = "", python_buf[1024] = "", dll_buf[1024] = "", extra_env_buf[1024] = "";
    std::string notice;
    std::map<std::wstring, Texture> textures;
    ImFont* font_text = nullptr;
    ImFont* font_medium = nullptr;
    ImFont* font_bold = nullptr;
    RECT drag{};
    float button_area = 0;
} g;

float S(float v) { return v * g.scale; }

void AddLog(const std::string& line) {
    std::lock_guard<std::mutex> lock(g.log_mutex);
    g.log.push_back(line);
    while (g.log.size() > 600) g.log.pop_front();
}

// ---------------------------------------------------------------------------------------------
// Textures (WIC)

Texture LoadTexture(const fs::path& path) {
    auto it = g.textures.find(path.wstring());
    if (it != g.textures.end()) return it->second;
    Texture t;
    g.textures[path.wstring()] = t;
    std::error_code ec;
    if (!g_device || !fs::is_regular_file(path, ec)) return t;
    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    ID3D11Texture2D* texture = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = factory->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr)) hr = converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    UINT w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = converter->GetSize(&w, &h);
    std::vector<BYTE> pixels(size_t(w) * h * 4);
    if (SUCCEEDED(hr) && w && h) hr = converter->CopyPixels(nullptr, w * 4, UINT(pixels.size()), pixels.data());
    if (SUCCEEDED(hr) && w && h) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA sd{pixels.data(), w * 4, 0};
        hr = g_device->CreateTexture2D(&td, &sd, &texture);
        if (SUCCEEDED(hr)) hr = g_device->CreateShaderResourceView(texture, nullptr, &t.srv);
    }
    if (texture) texture->Release();
    if (converter) converter->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (factory) factory->Release();
    if (t.srv) {
        t.width = int(w);
        t.height = int(h);
    }
    g.textures[path.wstring()] = t;
    return t;
}

void ReleaseTextures() {
    for (auto& [_, t] : g.textures)
        if (t.srv) t.srv->Release();
    g.textures.clear();
}

ImTextureID Tex(const Texture& t) { return (ImTextureID)(intptr_t)t.srv; }

// Draws `t` covering the rectangle (cropped to keep its aspect).
void DrawCover(ImDrawList* d, const Texture& t, ImVec2 a, ImVec2 b, ImU32 tint = IM_COL32_WHITE) {
    const float w = b.x - a.x, h = b.y - a.y;
    const float ia = float(t.width) / float(t.height), va = w / h;
    ImVec2 uv0{0, 0}, uv1{1, 1};
    if (ia > va) {
        const float v = va / ia;
        uv0.x = (1 - v) * 0.5f;
        uv1.x = 1 - uv0.x;
    } else {
        const float v = ia / va;
        uv0.y = (1 - v) * 0.3f;  // keep the upper part (faces)
        uv1.y = uv0.y + v;
    }
    d->AddImage(Tex(t), a, b, uv0, uv1, tint);
}

// ---------------------------------------------------------------------------------------------
// Files

void SaveLauncher() {
    if (g.readonly) return;
    g.ls.page = g.page;
    g.ls.Store(g.launcher_ini);
    g.launcher_ini.Save("# DW8 launcher settings (the game's own are in dw8port.ini)");
}

void ReloadGameIni(bool force = false) {
    const std::time_t t = FileTimeOf(g.paths.Ini());
    if (!force && t == g.game_ini_time) return;
    g.game_ini.Load(g.paths.Ini());
    g.game_ini.path = g.paths.Ini();
    g.game_ini_time = t;
}

void SetGame(const std::string& key, const std::string& value) {
    ReloadGameIni();  // the in-game menu may have saved it meanwhile
    if (g.game_ini.Get(key, "\x01") == value) return;
    g.game_ini.Set(key, value);
    if (g.readonly) return;
    g.game_ini.Save("# dw8port settings (in-game menu: Insert)");
    g.game_ini_time = FileTimeOf(g.paths.Ini());
}

fs::path GameDir() {
    return g.ls.game_dir.empty() ? g.paths.DefaultGame() : TextPath(g.ls.game_dir);
}

int HdLevelsInstalled();  // below, with the HD texture build

void RefreshChecks(bool force = false) {
    const double now = ImGui::GetTime();
    if (!force && now - g.checked < 5.0) return;
    g.checked = now;
    g.game_dir = GameDir();
    g.game = CheckGame(g.game_dir);
    g.python = FindPython(g.ls.python);
    g.dlls = FindDllDir(g.paths, g.ls.dll_dir);
    std::error_code ec;
    const fs::path out = g.paths.data / L"out";
    g.converted = fs::is_regular_file(out / L"boot-linked.bin", ec) && fs::is_regular_file(out / L"content.bin", ec);
    const fs::path exe_dir = g.paths.game_exe.parent_path();
    g.dlss_bridge = fs::is_regular_file(exe_dir / L"ucport_dlss.dll", ec);
    g.dlss = g.dlss_bridge && fs::is_regular_file(exe_dir / L"nvngx_dlss.dll", ec);
    g.dlss_fg_installed = fs::is_regular_file(exe_dir / L"nvngx_dlssg.dll", ec);
    g.hd_levels = HdLevelsInstalled();
}

// Downloads NVIDIA's DLSS runtime from NVIDIA's repository (after the license was accepted in
// the dialog) next to the game executable. Each file is kept only when its size and SHA-256 match.
// The download runs in a separate process (tools/dw8_dlss.py on the launcher's Python), as the
// CTR port does: inside this process the same download ran at ~10 KB/s on a test PC while every
// other program got it in a second.
void InstallDlss(bool frame_generation) {
    if (g.dlss_busy || g.readonly) return;
    const fs::path dir = g.paths.game_exe.parent_path();
    const fs::path cancel_file = g.paths.data / L"dlss-download.cancel";
    std::vector<std::wstring> cmd = g.python.command;
    if (!g.python.ok || cmd.empty()) {
        std::lock_guard<std::mutex> lock(g.dlss_mutex);
        g.dlss_failed = true;
        g.dlss_message = "Not installed: Python was not found (" + g.python.shown + ").";
        return;
    }
    cmd.push_back((g.paths.port / L"tools" / L"dw8_dlss.py").wstring());
    std::uint64_t total = 0;
    for (const DlssFile& f : DlssFiles()) {
        if (f.frame_generation && !frame_generation) continue;
        cmd.insert(cmd.end(), {L"--get", DlssUrl(f), (dir / f.name).wstring(), Widen(f.sha256), std::to_wstring(f.bytes)});
        total += f.bytes;
    }
    cmd.insert(cmd.end(), {L"--cancel", cancel_file.wstring()});
    std::error_code ec;
    fs::create_directories(g.paths.data, ec);
    fs::remove(cancel_file, ec);
    g.dlss_total = total;
    g.dlss_done = 0;
    g.dlss_cancel = false;
    g.dlss_busy = true;
    {
        std::lock_guard<std::mutex> lock(g.dlss_mutex);
        g.dlss_message = "Downloading from NVIDIA...";
        g.dlss_failed = false;
    }
    std::thread([cmd, cancel_file] {
        std::string error, start_error;
        const int code = RunCapture(cmd, g.paths.port, CurrentEnvironment(), [&](const std::string& line) {
            if (line.rfind("@progress ", 0) == 0) g.dlss_done = std::strtoull(line.c_str() + 10, nullptr, 10);
            else if (line.rfind("@error ", 0) == 0) error = line.substr(7);
            else if (!line.empty()) error = line;  // a Python error's last line
        }, &start_error);
        std::error_code ec;
        fs::remove(cancel_file, ec);
        const bool ok = code == 0;
        if (!ok && error.empty()) error = start_error.empty() ? "the download stopped (exit " + std::to_string(code) + ")" : start_error;
        {
            std::lock_guard<std::mutex> lock(g.dlss_mutex);
            g.dlss_failed = !ok;
            g.dlss_message = ok ? std::string("Installed NVIDIA DLSS ") + kDlssRelease + " from NVIDIA's repository."
                                : "Not installed: " + error;
        }
        AddLog(ok ? std::string("DLSS: installed NVIDIA DLSS ") + kDlssRelease + " (SHA-256 verified)"
                  : "DLSS: " + error);
        g.checked = -100.0;
        g.dlss_busy = false;
    }).detach();
}

void RemoveDlss() {
    const fs::path dir = g.paths.game_exe.parent_path();
    std::error_code ec;
    for (const DlssFile& f : DlssFiles()) fs::remove(dir / f.name, ec);
    std::lock_guard<std::mutex> lock(g.dlss_mutex);
    g.dlss_failed = false;
    g.dlss_message = "NVIDIA's DLSS files were removed.";
    g.checked = -100.0;
}

// ---------------------------------------------------------------------------------------------
// HD textures: made on this PC from the player's own game files by tools/dw8_hd_textures.py, a
// separate process on the launcher's Python (as the DLSS download). Nothing upscaled ships with
// the port. The upscaler is downloaded by that tool, only after the player agreed in the dialog,
// from its publishers (ncnn: the official wheel on PyPI; 4x-UltraSharp: its author's repository),
// each file pinned by size and SHA-256 there (NCNN_WHEELS, MODEL_FILES).

constexpr int kHdLevels = 3;
const char* const kHdLevelNames[kHdLevels] = {"Level 1: menus and HUD", "Level 2: banners and titles", "Level 3: text"};
constexpr const char* kHdModelUrl = "https://huggingface.co/Kim2091/UltraSharp";
constexpr const char* kHdModelLicenseUrl = "https://creativecommons.org/licenses/by-nc-sa/4.0/";
constexpr const char* kHdNcnnUrl = "https://pypi.org/project/ncnn/1.0.20261020/";

fs::path HdDir() { return g.paths.User() / L"textures" / L"hd"; }

// The levels a build finished (the same test as the game's: gpu/.../tex_replace.cpp
// HdSetInstalled): the manifest starts with "dw8-hd-set 1" and has "level N complete" lines.
// A folder that merely exists is not a set.
int HdLevelsInstalled() {
    std::ifstream file(HdDir() / L"dw8-hd-set.txt");
    std::string line;
    if (!file || !std::getline(file, line) || line.rfind("dw8-hd-set 1", 0) != 0) return 0;
    int levels = 0;
    while (std::getline(file, line)) {
        int n = 0;
        if (std::sscanf(line.c_str(), "level %d complete", &n) == 1 && n >= 1 && n <= kHdLevels &&
            line.find(" complete") != std::string::npos)
            levels |= 1 << (n - 1);
    }
    return levels;
}

std::vector<std::wstring> HdCommand() {
    std::vector<std::wstring> cmd = g.python.command;
    cmd.push_back((g.paths.port / L"tools" / L"dw8_hd_textures.py").wstring());
    cmd.insert(cmd.end(), {L"--game", g.game_dir.wstring(), L"--data", g.paths.data.wstring(), L"--cancel",
                           (g.paths.data / L"hd-build.cancel").wstring()});
    return cmd;
}

// One output line of tools/dw8_hd_textures.py (its docstring lists them).
void HdLine(const std::string& line, std::string& error, std::string& last) {
    unsigned long long a = 0, b = 0;
    int n = 0, x = 0, y = 0;
    auto rest = [&](size_t skip) { return line.size() > skip ? line.substr(skip) : std::string(); };
    if (std::sscanf(line.c_str(), "@need %llu", &a) == 1) g.hd_need = a;
    else if (std::sscanf(line.c_str(), "@disk %llu %llu", &a, &b) == 2) g.hd_disk_need = a, g.hd_disk_free = b;
    else if (std::sscanf(line.c_str(), "@download %llu %llu", &a, &b) == 2) g.hd_dl_done = a, g.hd_dl_total = b;
    else if (std::sscanf(line.c_str(), "@plan %d %d %d", &n, &x, &y) == 3 ||
             std::sscanf(line.c_str(), "@level %d %d %d", &n, &x, &y) == 3) {
        if (n >= 1 && n <= kHdLevels) g.hd_done[n - 1] = x, g.hd_total[n - 1] = y;
    } else if (std::sscanf(line.c_str(), "@eta %d", &n) == 1) g.hd_eta = n;
    else if (line.rfind("@complete ", 0) == 0) g.checked = -100.0;  // a level became usable
    else if (line.rfind("@texture ", 0) == 0 || line.rfind("@gpu ", 0) == 0) {
        std::lock_guard<std::mutex> lock(g.hd_mutex);
        (line[1] == 't' ? g.hd_texture : g.hd_gpu) = rest(line[1] == 't' ? 9 : 5);
    } else if (line.rfind("@note ", 0) == 0) AddLog("HD textures: " + rest(6));
    else if (line.rfind("@error ", 0) == 0) error = rest(7);
    else if (!line.empty() && line[0] != '@' && line[0] != '[') last = line;  // a Python error's last line
}

// What a build would do (download size, disk space, textures per level): for the dialog.
void HdStatus() {
    if (g.hd_busy || g.hd_status_busy || !g.python.ok || g.python.command.empty()) return;
    std::vector<std::wstring> cmd = HdCommand();
    cmd.push_back(L"--status");
    g.hd_status_busy = true;
    g.hd_have_status = false;
    std::thread([cmd] {
        std::string error, last, start_error;
        const int code = RunCapture(cmd, g.paths.port, CurrentEnvironment(),
                                    [&](const std::string& line) { HdLine(line, error, last); }, &start_error);
        {
            std::lock_guard<std::mutex> lock(g.hd_mutex);
            g.hd_status_error = code == 0 ? std::string()
                                : !error.empty() ? error : !start_error.empty() ? start_error
                                : !last.empty() ? last : "tools/dw8_hd_textures.py did not run (exit " + std::to_string(code) + ")";
        }
        g.hd_have_status = code == 0;
        g.hd_status_busy = false;
    }).detach();
}

void BuildHd() {
    if (g.hd_busy || g.hd_status_busy || g.readonly || g.running) return;
    if (!g.python.ok || g.python.command.empty()) {
        std::lock_guard<std::mutex> lock(g.hd_mutex);
        g.hd_failed = true;
        g.hd_message = "Not built: Python was not found (" + g.python.shown + ").";
        return;
    }
    std::vector<std::wstring> cmd = HdCommand();
    cmd.push_back(L"--download");  // the player agreed in the dialog
    const fs::path cancel_file = g.paths.data / L"hd-build.cancel";
    std::error_code ec;
    fs::create_directories(g.paths.data, ec);
    fs::remove(cancel_file, ec);
    g.hd_dl_done = 0;
    g.hd_dl_total = 0;
    g.hd_eta = -1;
    g.hd_cancel = false;
    g.hd_busy = true;
    {
        std::lock_guard<std::mutex> lock(g.hd_mutex);
        g.hd_message.clear();
        g.hd_texture.clear();
        g.hd_gpu.clear();
        g.hd_failed = false;
    }
    AddLog("HD textures: building from the game files");
    std::thread([cmd, cancel_file] {
        std::string error, last, start_error;
        const int code = RunCapture(cmd, g.paths.port, CurrentEnvironment(),
                                    [&](const std::string& line) { HdLine(line, error, last); }, &start_error);
        std::error_code ec;
        fs::remove(cancel_file, ec);
        const bool ok = code == 0;
        if (!ok && error.empty())
            error = !start_error.empty() ? start_error : !last.empty() ? last : "the build stopped (exit " + std::to_string(code) + ")";
        const bool cancelled = error == "cancelled";
        {
            std::lock_guard<std::mutex> lock(g.hd_mutex);
            g.hd_failed = !ok && !cancelled;
            g.hd_message = ok ? "HD textures built. The game uses them from its next start (Settings, HD textures)."
                           : cancelled ? "Stopped. What is finished stays, and Build goes on from there."
                                       : "Stopped: " + error + ". What is finished stays.";
        }
        AddLog(ok ? "HD textures: built" : "HD textures: " + error);
        g.checked = -100.0;
        g.hd_busy = false;
    }).detach();
}

// Deletes the built set (the .dds files and the manifest in user/textures/hd, nothing else).
void RemoveHd() {
    if (g.hd_busy || g.running || g.readonly) return;
    std::error_code ec;
    int removed = 0;
    for (fs::directory_iterator it(HdDir(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring ext = it->path().extension().wstring();
        if (it->is_regular_file(ec) && (ext == L".dds" || ext == L".part" || it->path().filename() == L"dw8-hd-set.txt")) {
            std::error_code rm;
            removed += fs::remove(it->path(), rm) ? 1 : 0;
        }
    }
    {
        std::lock_guard<std::mutex> lock(g.hd_mutex);
        g.hd_failed = false;
        g.hd_message = "Removed the HD textures (" + std::to_string(removed) + " files).";
    }
    AddLog("HD textures: removed");
    g.checked = -100.0;
}

std::string HdTime(int seconds) {
    if (seconds < 90) return "about a minute";
    if (seconds < 3600) return "about " + std::to_string((seconds + 30) / 60) + " minutes";
    return "about " + std::to_string(seconds / 3600) + " h " + std::to_string(seconds % 3600 / 60) + " min";
}

// Mods library (the same rules as tools/dw8_mods.py, which builds the overlay at Play)

void ScanMods(bool force = false) {
    const double now = ImGui::GetTime();
    if (!force && now - g.mods.scanned < 3.0) return;
    g.mods.scanned = now;
    ModLibrary lib;
    std::error_code ec;
    std::vector<fs::path> folders;
    for (fs::directory_iterator it(g.paths.Mods(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring name = it->path().filename().wstring();
        if (it->is_directory(ec) && !name.empty() && name[0] != L'.') folders.push_back(it->path());
    }
    std::sort(folders.begin(), folders.end(), [](const fs::path& a, const fs::path& b) {
        return Lower(PathText(a.filename())) < Lower(PathText(b.filename()));
    });
    Json cfg;
    std::string text;
    std::vector<std::string> order;
    std::set<std::string> disabled;
    if (ReadText(g.paths.ModsConfig(), text) && ParseJson(text, cfg) && cfg.type == Json::Object) {
        if (const Json* e = cfg.Find("enabled"); e && e->type == Json::Bool) lib.enabled = e->b;
        if (const Json* o = cfg.Find("order"); o && o->type == Json::Array)
            for (const auto& v : o->a)
                if (v.type == Json::String) order.push_back(v.s);
        if (const Json* d = cfg.Find("disabled"); d && d->type == Json::Array)
            for (const auto& v : d->a)
                if (v.type == Json::String) disabled.insert(v.s);
    }
    std::vector<std::string> names;
    for (const auto& f : folders) names.push_back(PathText(f.filename()));
    std::vector<std::string> final_order;
    for (const auto& n : order)
        if (std::find(names.begin(), names.end(), n) != names.end() &&
            std::find(final_order.begin(), final_order.end(), n) == final_order.end())
            final_order.push_back(n);
    for (const auto& n : names)
        if (std::find(final_order.begin(), final_order.end(), n) == final_order.end()) final_order.push_back(n);
    for (const auto& name : final_order) {
        ModInfo m;
        m.folder = name;
        m.dir = g.paths.Mods() / TextPath(name);
        m.name = name;
        m.enabled = !disabled.count(name);
        Json man;
        std::string mtext, error;
        if (ReadText(m.dir / L"mod.json", mtext)) {
            if (ParseJson(mtext, man, &error) && man.type == Json::Object) {
                m.name = man.Str("name", name);
                if (m.name.empty()) m.name = name;
                m.author = man.Str("author");
                m.version = man.Str("version");
                m.description = man.Str("description");
                if (const Json* r = man.Find("requires"); r && r->type == Json::Object) m.model_pool = r->Str("model_pool");
                if (const Json* e = man.Find("env"); e && e->type == Json::Object)
                    for (const auto& [k, v] : e->o) m.env.emplace_back(k, v.type == Json::String ? v.s : man.Str(k));
            } else {
                m.problems.push_back("mod.json: " + (error.empty() ? std::string("not a JSON object") : error));
            }
        }
        for (fs::directory_iterator it(m.dir, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string sub = PathText(it->path().filename());
            std::string upper = sub;
            for (auto& c : upper) c = char(std::toupper(static_cast<unsigned char>(c)));
            if (!it->is_directory(ec) || upper.rfind("LINKDATA", 0) != 0 ||
                upper.find_first_not_of("0123456789", 8) != std::string::npos)
                continue;
            for (fs::directory_iterator e(it->path(), ec), end2; !ec && e != end2; e.increment(ec)) {
                const std::string file = PathText(e->path().filename());
                const std::string lower = Lower(file);
                if (lower.size() > 4 && lower.substr(lower.size() - 4) == ".bin" &&
                    lower.find_first_not_of("0123456789") == lower.size() - 4) {
                    const std::uintmax_t size = e->file_size(ec);
                    if (size) m.entries.push_back({upper, std::atoi(file.c_str()), size});
                    else m.problems.push_back(upper + "/" + file + ": empty file, ignored");
                }
            }
            ec.clear();
        }
        ec.clear();
        std::sort(m.entries.begin(), m.entries.end(), [](const ModEntry& a, const ModEntry& b) {
            return a.archive != b.archive ? a.archive < b.archive : a.index < b.index;
        });
        if (m.entries.empty()) m.problems.push_back("replaces no LINKDATA entries (expected LINKDATA<n>/<entry>.bin)");
        for (const wchar_t* p : {L"preview.png", L"preview.jpg"})
            if (fs::is_regular_file(m.dir / p, ec)) { m.preview = m.dir / p; break; }
        lib.mods.push_back(std::move(m));
    }
    lib.scanned = now;
    g.mods = std::move(lib);
}

void SaveMods() {
    if (g.readonly) return;
    std::string text = "{\n  \"enabled\": ";
    text += g.mods.enabled ? "true" : "false";
    text += ",\n  \"order\": [";
    for (size_t i = 0; i < g.mods.mods.size(); ++i) text += (i ? ", " : "") + JsonQuote(g.mods.mods[i].folder);
    text += "],\n  \"disabled\": [";
    bool first = true;
    for (const auto& m : g.mods.mods)
        if (!m.enabled) {
            text += (first ? "" : ", ") + JsonQuote(m.folder);
            first = false;
        }
    text += "]\n}\n";
    WriteFileAtomic(g.paths.ModsConfig(), text);
}

// ---------------------------------------------------------------------------------------------
// Controls (input.ini; the same names and defaults as src/runtime_pad.c)

struct ActionDef {
    const char* name;
    const char* label;
    const char* keys;
    const char* pad;
    const char* button;  // the PS4 button it stands for
};
constexpr ActionDef kActions[] = {
    {"cross", "Jump", "M|Space", "a", "Cross"},
    {"circle", "Musou attack", "L|Mouse Middle", "b", "Circle"},
    {"square", "Normal attack", "J|Mouse Left", "x", "Square"},
    {"triangle", "Strong attack", "I|Mouse Right", "y", "Triangle"},
    {"l1", "Guard / strafe", "Left Shift", "leftshoulder", "L1"},
    {"r1", "Switch weapon", "O", "rightshoulder", "R1"},
    {"l2", "Call horse", "/", "lefttrigger", "L2"},
    {"r2", "Toggle map", ".", "righttrigger", "R2"},
    {"l3", "L3", "Left Ctrl", "leftstick", "L3"},
    {"r3", "Rage", "R", "rightstick", "R3"},
    {"options", "Pause", ",|Escape", "start", "Options"},
    {"touchpad", "Info screen", "F1", "back", "Touch pad"},
    {"up", "Bodyguard 2 (d-pad up)", "2|Up", "dpup", "D-pad up"},
    {"down", "D-pad down", "Down", "dpdown", "D-pad down"},
    {"left", "Bodyguard 1 (d-pad left)", "1|Left", "dpleft", "D-pad left"},
    {"right", "Bodyguard 3 (d-pad right)", "3|Right", "dpright", "D-pad right"},
    {"ls_up", "Move forward", "W", nullptr, nullptr},
    {"ls_down", "Move back", "S", nullptr, nullptr},
    {"ls_left", "Move left", "A", nullptr, nullptr},
    {"ls_right", "Move right", "D", nullptr, nullptr},
    {"rs_up", "Camera up", "T", nullptr, nullptr},
    {"rs_down", "Camera down", "G", nullptr, nullptr},
    {"rs_left", "Camera left", "F", nullptr, nullptr},
    {"rs_right", "Camera right", "H", nullptr, nullptr},
};
constexpr int kActionCount = int(sizeof(kActions) / sizeof(kActions[0]));
constexpr int kKeyboardOrder[] = {16, 17, 18, 19, 2, 3, 1, 0, 4, 5, 9, 6, 7, 11, 10, 14, 12, 15, 13, 8, 20, 21, 22, 23};
struct PadName {
    const char* name;
    const char* label;
};
constexpr PadName kPadButtons[] = {
    {"a", "A / Cross (bottom)"},      {"b", "B / Circle (right)"},     {"x", "X / Square (left)"},
    {"y", "Y / Triangle (top)"},      {"leftshoulder", "LB / L1"},     {"rightshoulder", "RB / R1"},
    {"lefttrigger", "LT / L2"},       {"righttrigger", "RT / R2"},     {"leftstick", "Left stick press (L3)"},
    {"rightstick", "Right stick press (R3)"}, {"back", "View / Share / Touch pad"}, {"start", "Menu / Options"},
    {"dpup", "D-pad up"},             {"dpdown", "D-pad down"},        {"dpleft", "D-pad left"},
    {"dpright", "D-pad right"},       {"touchpad", "Touch pad click"}, {"misc1", "Share / Capture"},
    {"paddle1", "Paddle 1"},          {"paddle2", "Paddle 2"},         {"paddle3", "Paddle 3"},
    {"paddle4", "Paddle 4"},          {"none", "Not mapped"},
};
constexpr int kPadCount = int(sizeof(kPadButtons) / sizeof(kPadButtons[0]));

struct InputConfig {
    std::string keys[kActionCount][2];
    std::string pad[16];
    bool mouse_look = true, mouse_invert = false, pad_invert = false;
    float sensitivity = 1.0f;
    std::time_t loaded = -1;

    static void Split(const std::string& v, std::string& a, std::string& b) {
        const auto bar = v.find('|');
        a = Trim(v.substr(0, bar));
        b = bar == std::string::npos ? "" : Trim(v.substr(bar + 1));
    }
    void Defaults() {
        for (int k = 0; k < kActionCount; ++k) {
            Split(kActions[k].keys, keys[k][0], keys[k][1]);
            if (k < 16) pad[k] = kActions[k].pad;
        }
        mouse_look = true;
        mouse_invert = pad_invert = false;
        sensitivity = 1.0f;
    }
    void Load(const fs::path& path) {
        Defaults();
        IniFile f;
        loaded = FileTimeOf(path);
        if (!f.Load(path)) return;
        for (int k = 0; k < kActionCount; ++k) {
            const std::string key = std::string("key.") + kActions[k].name;
            if (f.Has(key)) Split(f.Get(key), keys[k][0], keys[k][1]);
            if (k < 16 && f.Has(std::string("pad.") + kActions[k].name)) pad[k] = Lower(f.Get(std::string("pad.") + kActions[k].name));
        }
        mouse_look = f.GetInt("mouse_look", 1) != 0;
        mouse_invert = f.GetInt("mouse_invert_y", 0) != 0;
        pad_invert = f.GetInt("pad_invert_y", 0) != 0;
        sensitivity = float(std::atof(f.Get("mouse_sensitivity", "1.0").c_str()));
        if (sensitivity <= 0.0f) sensitivity = 1.0f;
    }
    void Save(const fs::path& path) {
        if (g.readonly) return;
        std::string text = "# Controls (in-game menu: KEYBOARD tab; DW8 launcher: Keyboard / Controllers). "
                           "key.<action>=<key>[|<second key>]\n";
        for (int k = 0; k < kActionCount; ++k)
            text += std::string("key.") + kActions[k].name + "=" + keys[k][0] + (keys[k][1].empty() ? "" : "|" + keys[k][1]) + "\n";
        for (int k = 0; k < 16; ++k) text += std::string("pad.") + kActions[k].name + "=" + pad[k] + "\n";
        char buf[160];
        std::snprintf(buf, sizeof(buf), "mouse_look=%d\nmouse_sensitivity=%.2f\nmouse_invert_y=%d\npad_invert_y=%d\n",
                      int(mouse_look), sensitivity, int(mouse_invert), int(pad_invert));
        text += buf;
        WriteFileAtomic(path, text);
        loaded = FileTimeOf(path);
    }
} g_input;

void ReloadInput() {
    if (FileTimeOf(g.paths.InputIni()) != g_input.loaded) g_input.Load(g.paths.InputIni());
}

// PC scan code (set 1, as WM_KEYDOWN gives it) -> SDL scancode name (SDL_GetScancodeName).
std::string ScanName(unsigned scan, bool extended) {
    static const char* base[0x59] = {
        nullptr, "Escape", "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", "Backspace", "Tab",
        "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "[", "]", "Return", "Left Ctrl", "A", "S",
        "D", "F", "G", "H", "J", "K", "L", ";", "'", "`", "Left Shift", "\\", "Z", "X", "C", "V",
        "B", "N", "M", ",", ".", "/", "Right Shift", "Keypad *", "Left Alt", "Space", "CapsLock", "F1", "F2", "F3",
        "F4", "F5", "F6", "F7", "F8", "F9", "F10", "Numlock", "ScrollLock", "Keypad 7", "Keypad 8", "Keypad 9", "Keypad -", "Keypad 4", "Keypad 5", "Keypad 6",
        "Keypad +", "Keypad 1", "Keypad 2", "Keypad 3", "Keypad 0", "Keypad .", nullptr, nullptr, "NonUSBackslash", "F11", "F12"};
    if (extended) {
        switch (scan) {
        case 0x1C: return "Keypad Enter";
        case 0x1D: return "Right Ctrl";
        case 0x35: return "Keypad /";
        case 0x37: return "PrintScreen";
        case 0x38: return "Right Alt";
        case 0x47: return "Home";
        case 0x48: return "Up";
        case 0x49: return "PageUp";
        case 0x4B: return "Left";
        case 0x4D: return "Right";
        case 0x4F: return "End";
        case 0x50: return "Down";
        case 0x51: return "PageDown";
        case 0x52: return "Insert";
        case 0x53: return "Delete";
        case 0x5B: return "Left GUI";
        case 0x5C: return "Right GUI";
        case 0x5D: return "Application";
        default: return {};
        }
    }
    if (scan == 0x45) return "Numlock";
    if (scan >= 0x64 && scan <= 0x6E) return "F" + std::to_string(13 + scan - 0x64);
    return scan < 0x59 && base[scan] ? base[scan] : std::string();
}

void BindCaptured(const std::string& name) {
    const int a = g.capture_action;
    g.capture_action = -1;
    if (a < 0 || name.empty()) return;
    // A key bound elsewhere moves here (one action per key), as in the game's menu.
    for (int o = 0; o < kActionCount; ++o)
        for (int s = 0; s < 2; ++s)
            if (_stricmp(g_input.keys[o][s].c_str(), name.c_str()) == 0) g_input.keys[o][s].clear();
    for (int o = 0; o < kActionCount; ++o)
        if (g_input.keys[o][0].empty() && !g_input.keys[o][1].empty()) {
            g_input.keys[o][0] = g_input.keys[o][1];
            g_input.keys[o][1].clear();
        }
    g_input.keys[a][g.capture_slot] = name;
    if (g.capture_slot == 1 && g_input.keys[a][0].empty()) {
        g_input.keys[a][0] = name;
        g_input.keys[a][1].clear();
    }
    g_input.Save(g.paths.InputIni());
}

// Controllers seen by Windows (raw input HID game pads and joysticks).
void ScanControllers(bool force = false) {
    const double now = ImGui::GetTime();
    if (!force && now - g.controllers_scanned < 3.0) return;
    g.controllers_scanned = now;
    g.controllers.clear();
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || !count) return;
    std::vector<RAWINPUTDEVICELIST> list(count);
    count = GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST));
    if (count == UINT(-1)) return;
    std::set<std::string> seen;
    for (UINT k = 0; k < count; ++k) {
        if (list[k].dwType != RIM_TYPEHID) continue;
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT size = sizeof(info);
        if (GetRawInputDeviceInfoW(list[k].hDevice, RIDI_DEVICEINFO, &info, &size) == UINT(-1)) continue;
        if (info.hid.usUsagePage != 1 || (info.hid.usUsage != 4 && info.hid.usUsage != 5)) continue;
        const unsigned vid = info.hid.dwVendorId, pid = info.hid.dwProductId;
        std::string name;
        UINT chars = 0;
        GetRawInputDeviceInfoW(list[k].hDevice, RIDI_DEVICENAME, nullptr, &chars);
        std::wstring path(chars + 1, L'\0');
        if (chars && GetRawInputDeviceInfoW(list[k].hDevice, RIDI_DEVICENAME, path.data(), &chars) != UINT(-1)) {
            HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                wchar_t product[128] = {};
                if (HidD_GetProductString(h, product, sizeof(product))) name = Trim(Narrow(product));
                CloseHandle(h);
            }
        }
        std::string kind;
        if (vid == 0x054C) kind = (pid == 0x0CE6 || pid == 0x0DF2) ? "PlayStation 5 controller" : "PlayStation 4 controller";
        else if (vid == 0x045E) kind = "Xbox controller";
        else if (vid == 0x057E) kind = "Nintendo controller";
        else if (vid == 0x28DE) kind = "Steam Input controller";
        if (name.empty()) name = kind.empty() ? "Game controller" : kind;
        else if (!kind.empty() && Lower(name).find(Lower(kind.substr(0, 4))) == std::string::npos) name += "  (" + kind + ")";
        char ids[48];
        std::snprintf(ids, sizeof(ids), "VID %04X  PID %04X", vid, pid);
        if (seen.insert(name + ids).second) g.controllers.push_back({name, ids});
    }
}

// ---------------------------------------------------------------------------------------------
// Achievements (user/achievements.json: [{id, name, description, unlocked_at}])

void LoadAchievements() {
    const std::time_t t = FileTimeOf(g.paths.Achievements());
    if (t == g.achievements_time) return;
    g.achievements_time = t;
    g.achievements.clear();
    g.achievements_error.clear();
    std::string text;
    if (!ReadText(g.paths.Achievements(), text)) return;
    Json root;
    std::string error;
    if (!ParseJson(text, root, &error)) {
        g.achievements_error = "achievements.json: " + error;
        return;
    }
    const Json* list = &root;
    if (root.type == Json::Object) list = root.Find("achievements");
    if (!list || list->type != Json::Array) {
        g.achievements_error = "achievements.json: expected a list";
        return;
    }
    for (const auto& item : list->a) {
        if (item.type != Json::Object) continue;
        Achievement a;
        a.id = item.Str("id");
        a.name = item.Str("name", a.id);
        a.description = item.Str("description");
        // tools/dw8_achievements.py (extras agent): grade, hidden, icon (relative to user/), unlocked_unix.
        a.grade = Lower(item.Str("grade"));
        if (const Json* h = item.Find("hidden"); h && h->type == Json::Bool) a.hidden = h->b;
        if (const std::string icon = item.Str("icon"); !icon.empty()) a.icon = g.paths.User() / TextPath(icon);
        const Json* unix_time = item.Find("unlocked_unix");
        const Json* u = item.Find("unlocked_at");
        if (unix_time && unix_time->type == Json::Number && unix_time->n > 0) {
            a.done = true;
            a.unlocked = FormatTime(std::time_t(unix_time->n));
            g.achievements.push_back(std::move(a));
            continue;
        }
        if (u && u->type == Json::String && !u->s.empty()) {
            a.done = true;
            a.unlocked = u->s;
            if (a.unlocked.size() >= 16 && a.unlocked[10] == 'T') a.unlocked = a.unlocked.substr(0, 10) + " " + a.unlocked.substr(11, 5);
        } else if (u && u->type == Json::Number && u->n > 0) {
            a.done = true;
            a.unlocked = FormatTime(std::time_t(u->n > 1e11 ? u->n / 1000 : u->n));
        } else if (u && u->type == Json::Bool && u->b) {
            a.done = true;
        }
        g.achievements.push_back(std::move(a));
    }
}

// ---------------------------------------------------------------------------------------------
// Workers

void JoinWorker() {
    if (g.worker.joinable() && !g.busy) g.worker.join();
}

void RunPython(std::vector<std::wstring> args, std::vector<std::string>* out) {
    if (g.busy || g.readonly) return;
    JoinWorker();
    if (g.worker.joinable()) return;
    g.busy = true;
    if (out) out->clear();
    g.worker = std::thread([args = std::move(args), out] {
        std::vector<std::wstring> cmd = g.python.command;
        cmd.insert(cmd.end(), args.begin(), args.end());
        std::vector<std::string> lines;
        std::string error;
        const int code = RunCapture(cmd, g.paths.port, CurrentEnvironment(), [&](const std::string& l) { lines.push_back(l); }, &error);
        if (code != 0) lines.push_back(error.empty() ? "Failed (exit " + std::to_string(code) + ")" : error);
        {
            std::lock_guard<std::mutex> lock(g.log_mutex);
            if (out) *out = std::move(lines);
        }
        g.mods.scanned = -100.0;
        g.busy = false;
    });
}

void StartGame() {
    if (g.busy || g.readonly || g.running) return;
    JoinWorker();
    if (g.worker.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(g.log_mutex);
        g.log.clear();
        g.game_log.clear();
    }
    SaveLauncher();
    g.busy = true;
    g.worker = std::thread([] {
        const LaunchResult r = Launch(g.paths, g.ls, false, AddLog);
        if (!r.process) {
            g.busy = false;
            return;
        }
        g.process = r.process;
        g.game_ours = true;
        g.running = true;
        if (g.ls.close_on_play) PostMessageW(g.hwnd, WM_CLOSE, 1, 0);
        WaitForSingleObject(r.process, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(r.process, &code);
        std::string tail;
        ReadText(g.paths.RunLog(), tail);
        const bool restarted = tail.find("Runtime: restarting") != std::string::npos;
        AddLog(restarted ? "The game restarted itself (Apply and restart): it runs on without the launcher."
                         : "Game closed (exit " + std::to_string(long(code)) + ").");
        g.game_ours = false;
        g.process = nullptr;
        CloseHandle(r.process);
        g.busy = false;
    });
}

void StopGame() {
    if (g.game_ours && g.process) TerminateProcess(g.process, 1);
}

void ReadGameLog() {
    const double now = ImGui::GetTime();
    if (now - g.game_log_read < 0.5) return;
    g.game_log_read = now;
    HANDLE h = CreateFileW(g.paths.RunLog().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    const LONGLONG start = std::max<LONGLONG>(0, size.QuadPart - 48 * 1024);
    LARGE_INTEGER pos;
    pos.QuadPart = start;
    SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);
    std::string text(size_t(size.QuadPart - start), '\0');
    DWORD got = 0;
    ::ReadFile(h, text.data(), DWORD(text.size()), &got, nullptr);
    CloseHandle(h);
    text.resize(got);
    std::vector<std::string> lines;
    std::stringstream ss(text);
    std::string line;
    bool first = start > 0;
    while (std::getline(ss, line)) {
        if (first) { first = false; continue; }  // partial line
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    if (lines.size() > 300) lines.erase(lines.begin(), lines.end() - 300);
    std::lock_guard<std::mutex> lock(g.log_mutex);
    g.game_log = std::move(lines);
}

// ---------------------------------------------------------------------------------------------
// Dialogs

bool PickFolder(std::string& out, const wchar_t* title, bool zip = false) {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return false;
    DWORD options = 0;
    dialog->GetOptions(&options);
    if (zip) {
        COMDLG_FILTERSPEC filter[] = {{L"Mod archive (*.zip)", L"*.zip"}};
        dialog->SetFileTypes(1, filter);
        dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    } else {
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    }
    dialog->SetTitle(title);
    bool ok = false;
    if (SUCCEEDED(dialog->Show(g.hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                out = Narrow(path);
                CoTaskMemFree(path);
                ok = true;
            }
            item->Release();
        }
    }
    dialog->Release();
    return ok;
}

bool PickFile(std::string& out, const wchar_t* title, const wchar_t* name, const wchar_t* pattern) {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return false;
    COMDLG_FILTERSPEC filter[] = {{name, pattern}};
    dialog->SetFileTypes(1, filter);
    dialog->SetTitle(title);
    bool ok = false;
    if (SUCCEEDED(dialog->Show(g.hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                out = Narrow(path);
                CoTaskMemFree(path);
                ok = true;
            }
            item->Release();
        }
    }
    dialog->Release();
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Widgets

struct FontScope {
    FontScope(ImFont* font, float size) { ImGui::PushFont(font, size); }
    ~FontScope() { ImGui::PopFont(); }
};

void TextColored(ImU32 color, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopStyleColor();
}

void Wrapped(ImU32 color, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

void PageTitle(const char* title, const char* subtitle) {
    {
        FontScope f(g.font_bold, 32.0f);
        TextColored(kGold, title);
    }
    if (subtitle && *subtitle) Wrapped(kMuted, subtitle);
    ImGui::Dummy(ImVec2(0, S(6)));
}

void EndCard();

bool BeginCard(const char* id, const char* title = nullptr) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kCard);
    ImGui::PushStyleColor(ImGuiCol_Border, kCardLine);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(6));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(18), S(14)));
    const bool open = ImGui::BeginChild(id, ImVec2(0, 0),
                                        ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding,
                                        ImGuiWindowFlags_NoScrollbar);
    if (!open) {  // clipped: EndChild is still due
        EndCard();
        return false;
    }
    if (title) {
        FontScope f(g.font_bold, 22.0f);
        TextColored(kText, title);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, p.y), ImVec2(p.x + S(36), p.y + S(2)), kCrimson);
        ImGui::Dummy(ImVec2(0, S(8)));
    }
    return open;
}

void EndCard() {
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::Dummy(ImVec2(0, S(8)));
}

// A setting: label and help on the left, the control on the right.
bool BeginRows(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) return false;
    ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthStretch, 1.65f);
    ImGui::TableSetupColumn("control", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    return true;
}
void EndRows() { ImGui::EndTable(); }

void RowLabel(const char* label, const char* help, bool enabled = true) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::Dummy(ImVec2(0, S(2)));
    {
        FontScope f(g.font_medium, 20.0f);
        TextColored(enabled ? kText : kMuted, label);
    }
    if (help && *help) {
        ImGui::PushStyleColor(ImGuiCol_Text, kMuted);
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetColumnWidth() - S(16));
        FontScope f(g.font_text, 14.5f);
        ImGui::TextUnformatted(help);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::TableSetColumnIndex(1);
    ImGui::Dummy(ImVec2(0, S(4)));
    ImGui::SetNextItemWidth(-FLT_MIN);
}

bool Toggle(const char* id, bool* value, bool enabled = true) {
    const float h = S(24), w = S(46);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::BeginDisabled(!enabled);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    ImGui::EndDisabled();
    const bool hovered = ImGui::IsItemHovered();
    if (clicked && enabled) *value = !*value;
    ImDrawList* d = ImGui::GetWindowDrawList();
    const ImU32 track = !enabled ? C(60, 52, 46) : *value ? (hovered ? kCrimsonHi : kCrimson) : (hovered ? C(78, 66, 58) : C(62, 52, 46));
    d->AddRectFilled(p, ImVec2(p.x + w, p.y + h), track, h * 0.5f);
    const float r = h * 0.5f - S(3);
    const float x = *value ? p.x + w - h * 0.5f : p.x + h * 0.5f;
    d->AddCircleFilled(ImVec2(x, p.y + h * 0.5f), r, enabled ? (*value ? kGold : C(200, 190, 175)) : C(120, 110, 100), 20);
    return clicked && enabled;
}

bool Combo(const char* id, int* index, const std::vector<std::string>& items, bool enabled = true) {
    ImGui::BeginDisabled(!enabled);
    bool changed = false;
    const char* preview = *index >= 0 && *index < int(items.size()) ? items[size_t(*index)].c_str() : "";
    if (ImGui::BeginCombo(id, preview)) {
        for (int k = 0; k < int(items.size()); ++k) {
            if (ImGui::Selectable(items[size_t(k)].c_str(), k == *index)) {
                *index = k;
                changed = true;
            }
            if (k == *index) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    return changed;
}

bool PrimaryButton(const char* label, ImVec2 size, bool enabled = true, float font = 20.0f) {
    ImGui::PushStyleColor(ImGuiCol_Button, kCrimson);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kCrimsonHi);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kCrimsonDark);
    ImGui::BeginDisabled(!enabled);
    bool clicked;
    {
        FontScope f(g.font_bold, font);
        clicked = ImGui::Button(label, size);
    }
    ImGui::EndDisabled();
    ImGui::PopStyleColor(3);
    return clicked && enabled;
}

bool Button(const char* label, bool enabled = true) {
    ImGui::BeginDisabled(!enabled);
    const bool clicked = ImGui::Button(label);
    ImGui::EndDisabled();
    return clicked && enabled;
}

void Badge(const std::string& text, ImU32 color) {
    FontScope f(g.font_medium, 15.0f);
    const ImVec2 size = ImGui::CalcTextSize(text.c_str());
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 pad(S(7), S(2));
    ImDrawList* d = ImGui::GetWindowDrawList();
    d->AddRectFilled(p, ImVec2(p.x + size.x + pad.x * 2, p.y + size.y + pad.y * 2), (color & 0x00FFFFFF) | 0x33000000, S(4));
    d->AddRect(p, ImVec2(p.x + size.x + pad.x * 2, p.y + size.y + pad.y * 2), (color & 0x00FFFFFF) | 0xAA000000, S(4));
    d->AddText(ImVec2(p.x + pad.x, p.y + pad.y), color, text.c_str());
    ImGui::Dummy(ImVec2(size.x + pad.x * 2, size.y + pad.y * 2));
}

// A check mark, a cross or an exclamation in a circle, then the text.
void StatusLine(bool ok, const std::string& label, const std::string& detail, bool warning = false) {
    const float r = S(8);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float line = ImGui::GetTextLineHeight();
    const ImVec2 c(p.x + r, p.y + line * 0.5f + S(1));
    ImDrawList* d = ImGui::GetWindowDrawList();
    const ImU32 color = ok ? kOk : warning ? kWarn : kBad;
    d->AddCircleFilled(c, r, (color & 0x00FFFFFF) | 0x40000000, 16);
    if (ok) {
        d->AddLine(ImVec2(c.x - r * 0.45f, c.y), ImVec2(c.x - r * 0.1f, c.y + r * 0.4f), color, S(2));
        d->AddLine(ImVec2(c.x - r * 0.1f, c.y + r * 0.4f), ImVec2(c.x + r * 0.5f, c.y - r * 0.4f), color, S(2));
    } else if (warning) {
        d->AddLine(ImVec2(c.x, c.y - r * 0.5f), ImVec2(c.x, c.y + r * 0.1f), color, S(2));
        d->AddCircleFilled(ImVec2(c.x, c.y + r * 0.45f), S(1.3f), color);
    } else {
        d->AddLine(ImVec2(c.x - r * 0.4f, c.y - r * 0.4f), ImVec2(c.x + r * 0.4f, c.y + r * 0.4f), color, S(2));
        d->AddLine(ImVec2(c.x + r * 0.4f, c.y - r * 0.4f), ImVec2(c.x - r * 0.4f, c.y + r * 0.4f), color, S(2));
    }
    ImGui::Dummy(ImVec2(r * 2 + S(8), line));
    ImGui::SameLine();
    TextColored(kText, label);
    if (!detail.empty()) {
        ImGui::SameLine();
        TextColored(kMuted, detail);
    }
}

void InfoNote(const std::string& text, ImU32 color = kWarn) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, (color & 0x00FFFFFF) | 0x22000000);
    ImGui::PushStyleColor(ImGuiCol_Border, (color & 0x00FFFFFF) | 0x88000000);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, S(5));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(12), S(8)));
    ImGui::BeginChild(ImGui::GetID(text.c_str()), ImVec2(0, 0),
                      ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
    Wrapped(kText, text);
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::Dummy(ImVec2(0, S(4)));
}

// ---------------------------------------------------------------------------------------------
// Settings of the game (dw8port.ini): the same keys, values and defaults as the in-game menu
// (gpu/shim/ucport_settings.cpp).

struct Choice {
    const char* value;
    const char* label;
};

int ChoiceIndex(const std::string& value, const std::vector<Choice>& choices, int fallback) {
    for (int k = 0; k < int(choices.size()); ++k)
        if (value == choices[size_t(k)].value) return k;
    return fallback;
}

void ChoiceRow(const char* key, const char* label, const char* help, const std::vector<Choice>& choices,
               const char* fallback, bool enabled = true) {
    RowLabel(label, help, enabled);
    const std::string current = g.game_ini.Get(key, fallback);
    int index = ChoiceIndex(current, choices, -1);
    std::vector<std::string> items;
    for (const auto& c : choices) items.push_back(c.label);
    if (index < 0) {
        items.push_back("Custom (" + current + ")");
        index = int(items.size()) - 1;
    }
    const std::string id = std::string("##") + key;
    if (Combo(id.c_str(), &index, items, enabled) && index < int(choices.size())) SetGame(key, choices[size_t(index)].value);
}

void ToggleRow(const char* key, const char* label, const char* help, bool fallback, bool enabled = true) {
    RowLabel(label, help, enabled);
    bool on = g.game_ini.GetInt(key, fallback ? 1 : 0) != 0;
    const std::string id = std::string("##") + key;
    if (Toggle(id.c_str(), &on, enabled)) SetGame(key, on ? "1" : "0");
}

int CountFiles(const fs::path& dir) {
    int n = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end && n < 100000; it.increment(ec))
        if (it->is_regular_file(ec)) ++n;
    return n;
}

void SettingsPage() {
    PageTitle("Settings", "The game's own settings (dw8port.ini): the same file the in-game menu (Insert) "
                          "edits. Changes are saved at once and used at the next start.");
    ReloadGameIni();
    if (g.running)
        InfoNote("The game is running: these changes apply when it starts next. Its own menu (Insert) "
                 "changes the same settings live and saves over this file when you leave it.");
    static int hd_count = -1, dw3r_count = -1;
    static double counted = -100.0;
    if (ImGui::GetTime() - counted > 10.0) {
        counted = ImGui::GetTime();
        hd_count = CountFiles(g.paths.User() / L"textures" / L"hd");
        g.hd_levels = HdLevelsInstalled();
        dw3r_count = CountFiles(g.paths.User() / L"textures" / L"dw3r");
    }
    const int rate = std::atoi(g.game_ini.Get("frame_rate", "60").c_str());

    if (BeginCard("display", "Display")) {
        if (BeginRows("display_rows")) {
            ToggleRow("fullscreen", "Fullscreen", "Borderless fullscreen on the display the window is on.", false);
            ChoiceRow("output_res", "Resolution",
                      "The resolution the game renders at, natively (not an upscale): the engine is patched "
                      "at start to this size. Higher looks sharper and costs GPU time. 21:9, 32:9 and 16:10 "
                      "sizes widen the 3D view (no stretching) and lay the HUD out as chosen below.",
                      {{"1920x1080", "1920 x 1080 (1080p, original)"}, {"2560x1440", "2560 x 1440 (1440p)"},
                       {"3840x2160", "3840 x 2160 (4K)"}, {"2560x1080", "2560 x 1080 (21:9)"},
                       {"3440x1440", "3440 x 1440 (21:9)"}, {"5120x2160", "5120 x 2160 (21:9)"},
                       {"5120x1440", "5120 x 1440 (32:9)"}, {"1920x1200", "1920 x 1200 (16:10)"},
                       {"2560x1600", "2560 x 1600 (16:10)"}},
                      "1920x1080");
            {
                // tools/dw8_ultrawide.py (boot.sh): only for a non-16:9 resolution.
                const std::string res = g.game_ini.Get("output_res", "1920x1080");
                const auto x = res.find('x');
                const long w = std::atol(res.c_str()), h = x == std::string::npos ? 0 : std::atol(res.c_str() + x + 1);
                const bool wide = w > 0 && h > 0 && w * 9 != h * 16;
                ChoiceRow("hud_layout", "HUD on wide screens",
                          "Only for a 21:9, 32:9 or 16:10 resolution. Centered keeps the HUD, menus, subtitles and "
                          "movies at their 16:9 proportions in the middle of the screen (the 3D view fills the "
                          "width). Stretched spreads the game's 1920x1080 layout over the whole screen.",
                          {{"centred", "Centered (16:9 area)"}, {"stretched", "Stretched"}}, "centred", wide);
            }
            ChoiceRow("frame_rate", "Frame rate",
                      "The game's own frame rate: it runs at exactly this rate with its speed, timers and "
                      "animations scaled to match. Pick your monitor's refresh rate; a rate the PC cannot "
                      "hold slows the game down.",
                      {{"60", "60 FPS (original)"}, {"90", "90 FPS"}, {"120", "120 FPS"}, {"144", "144 FPS"},
                       {"165", "165 FPS"}, {"240", "240 FPS"}},
                      "60");
            ToggleRow("vrr", "G-Sync / VRR",
                      "For G-Sync, FreeSync or other variable refresh: the game runs 3 FPS below the frame "
                      "rate above (117 at 120), so it stays in the variable-refresh range.",
                      false);
            ToggleRow("vsync", "V-Sync",
                      "Shows each frame at a display refresh, so the picture never tears. Turn it on "
                      "unless your graphics driver already forces V-Sync. Keep the frame rate at your "
                      "monitor's refresh rate: a higher one slows the game down.",
                      false);
            ChoiceRow("frame_pacing", "Frame pacing",
                      "Locked: every frame waits for a refresh. Variable: a late frame is shown as soon as it "
                      "is ready and the game advances by the real time, for G-Sync / FreeSync displays. "
                      "Needs a frame rate above 60.",
                      {{"0", "Locked"}, {"1", "Variable (VRR)"}}, "0", rate > 60);
            ToggleRow("show_fps", "Show FPS", "Frame rate counter in the top-right corner.", false);
            EndRows();
        }
        EndCard();
    }
    if (BeginCard("quality", "Image quality")) {
        if (BeginRows("quality_rows")) {
            ChoiceRow("anti_aliasing", "Anti-aliasing",
                      "Smooths jagged edges on the 3D scene; the HUD and text stay sharp. FXAA: cheap, any "
                      "graphics card, slightly soft. TAA, FSR 3.1 and DLAA (NVIDIA RTX) also smooth shimmering "
                      "edges over several frames at native resolution.",
                      {{"off", "Off"}, {"fxaa", "FXAA"}, {"taa", "TAA"}, {"fsr3", "FSR 3.1 (native)"},
                       {"dlaa", g.dlss ? "DLAA (NVIDIA RTX)" : "DLAA (DLSS files missing: FSR 3.1)"}},
                      "off");
            const bool dlaa = g.game_ini.Get("anti_aliasing", "off") == "dlaa";
            ChoiceRow("dlss_model", "DLSS model",
                      "The DLAA network. K (the default) is NVIDIA's transformer model: the sharpest and most "
                      "stable, and the heaviest. F is the older, lighter CNN model. Used with DLAA.",
                      {{"default", "Default (K)"}, {"j", "J"}, {"k", "K"}, {"l", "L"}, {"m", "M"}, {"f", "F (lighter)"}},
                      "default", dlaa);
            {
                // TAA agent: taa_mode (live) and hair_aa (needs a temporal AA mode at start).
                const std::string aa = g.game_ini.Get("anti_aliasing", "off");

                ChoiceRow("taa_mode", "TAA mode",
                          "Classic: the original TAA resolve. Sharp: each frame's own jittered sample and a "
                          "sharper (Catmull-Rom) history: crisper, a little more shimmer. Used with TAA.",
                          {{"classic", "Classic"}, {"sharp", "Sharp"}}, "classic", aa == "taa");
            }
            ChoiceRow("anisotropic_filtering", "Anisotropic filtering",
                      "Keeps ground and wall textures sharp into the distance and at shallow angles. 16x is "
                      "the PC standard and costs very little on a modern graphics card.",
                      {{"0", "Game"}, {"2", "2x"}, {"4", "4x"}, {"8", "8x"}, {"16", "16x"}}, "16");
            {
                // Usable only with a set built on this PC (Game folder page): without one the
                // game runs as with HD off, so the row is greyed out and shows Off.
                if (g.hd_levels) {
                    const std::string help = "Larger menu, HUD, banner and text textures, built on this PC from "
                                             "your game files (" + std::to_string(hd_count) + " files in "
                                             "user/textures/hd). Off uses the game's originals and less video memory.";
                    ToggleRow("hd_textures", "HD textures", help.c_str(), true);
                } else {
                    RowLabel("HD textures",
                             "Build HD textures in the launcher first: Game folder page, Build HD textures... "
                             "(optional; made on this PC from your own game files).", false);
                    bool off = false;
                    Toggle("##hd_textures", &off, false);
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                        ImGui::SetTooltip("Build HD textures in the launcher first");
                }
            }
            if (dw3r_count > 0)
                ToggleRow("dw3r_textures", "DW3 Remastered ground",
                          "Battlefield ground made from your own DYNASTY WARRIORS 3: Complete Edition Remastered "
                          "install (tools/dw3r_ground.py).",
                          false);
            RowLabel("Depth of field", "How much the background (and close objects) blur. 100% is the game's own "
                                       "look; Off keeps the whole scene sharp.");
            {
                int dof = std::clamp(g.game_ini.GetInt("dof_strength", 100), 0, 100) / 10;
                const std::string text = dof == 0 ? "Off" : std::to_string(dof * 10) + "%%";  // a format string
                if (ImGui::SliderInt("##dof", &dof, 0, 10, text.c_str(), ImGuiSliderFlags_AlwaysClamp))
                    SetGame("dof_strength", std::to_string(dof * 10));
            }
            ChoiceRow("large_shaders", "Large effect shaders",
                      "One fire effect (the Yellow Turban fire attack) uses a shader that takes about 3 "
                      "minutes or more to compile the first time. Skip (default): that part of the effect is "
                      "not drawn. Build in background: compiled while you play, drawn once ready, then "
                      "saved (needs a fast CPU; the effect appears part-way through the stage).",
                      {{"1", "Skip"}, {"0", "Build in background"}}, "1");
            EndRows();
        }
        EndCard();
    }
    if (BeginCard("game", "Game")) {
        if (BeginRows("game_rows")) {
            RowLabel("Field of view", "How wide the camera sees, in percent of the game's own view. Higher shows "
                                      "more around your officer.");
            {
                int fov = (std::clamp(g.game_ini.GetInt("fov", 100), 70, 150) - 70 + 2) / 5;
                const int value = 70 + fov * 5;
                const std::string text = value == 100 ? "100%% (game)" : std::to_string(value) + "%%";  // a format string
                if (ImGui::SliderInt("##fov", &fov, 0, 16, text.c_str(), ImGuiSliderFlags_AlwaysClamp))
                    SetGame("fov", std::to_string(70 + fov * 5));
            }
            ChoiceRow("button_icons", "Button icons",
                      "Button glyphs in the game's prompts and in its settings menu. Auto follows the "
                      "controller you use.",
                      {{"auto", "Auto"}, {"playstation", "PlayStation 4"}, {"xbox", "Xbox"},
                       {"switch", "Nintendo Switch"}, {"playstation5", "PlayStation 5"}},
                      "auto");
            ToggleRow("menu_backdrop", "Menu artwork",
                      "Shows the game's artwork behind the in-game settings menu. Off shows the game itself.", false);
            ToggleRow("achievement_toasts", "Achievement notices",
                      "A notice with the trophy's picture when you earn one (Achievements page lists them).", false);
            ToggleRow("graphics_tab", "Native menu entries",
                      "In the game's menus: GRAPHICS in Options (in place of the PS4's Network) opens the port's "
                      "picture settings, and QUIT GAME on the main menu.",
                      true);
            ToggleRow("discord_presence", "Discord status",
                      "Shows in Discord that you play, in battle or in the menus, and as which officer. Only "
                      "talks to the Discord app on this PC.",
                      false);
            ChoiceRow("save_backups", "Save backups",
                      "At every start the game copies your saves to user/savedata_backups when they changed, "
                      "keeping the newest ones (Saves page).",
                      {{"0", "Off"}, {"3", "Keep 3"}, {"5", "Keep 5"}, {"10", "Keep 10"}}, "0");
            EndRows();
        }
        EndCard();
    }
    if (BeginCard("launch", "Launch options (this launcher)")) {
        if (BeginRows("launch_rows")) {
            RowLabel("Shader prebuild",
                     "At start, translate the shaders met in play (shaders/recipe.zip) before the first "
                     "battle, so they do not stutter in. Recommended.");
            if (Toggle("##prebuild", &g.ls.shader_prebuild)) SaveLauncher();
            RowLabel("Frame statistics in run.log", "Frame timing lines in the log, for performance reports.");
            if (Toggle("##stats", &g.ls.frame_stats)) SaveLauncher();
            RowLabel("Shared GPU memory (fire performance fix)",
                     "Lets the GPU read buffers the game rewrites every frame straight from memory "
                     "(UC_SHARED_BUFFERS). About 40 -> 85 FPS in the Chang Shan fire. On is the "
                     "default; turn it off if particles or effects look wrong.");
            if (Toggle("##shared", &g.ls.shared_buffers)) SaveLauncher();
            RowLabel("Cloth physics at high frame rates (experimental)",
                     "Hair, capes and banners at frame rates above 60 (DW8_PHYSICS120). Off is the tested "
                     "default.");
            {
                const std::vector<Choice> phys = {{"0", "Off"}, {"1", "On (fixed step)"}, {"hz", "On (substeps follow the frame rate)"}};
                int index = ChoiceIndex(g.ls.physics120, phys, 0);
                std::vector<std::string> items;
                for (const auto& c : phys) items.push_back(c.label);
                if (Combo("##phys", &index, items)) {
                    g.ls.physics120 = phys[size_t(index)].value;
                    SaveLauncher();
                }
            }
            RowLabel("Close the launcher when the game starts", nullptr);
            if (Toggle("##close", &g.ls.close_on_play)) SaveLauncher();
            RowLabel("Extra environment variables",
                     "For tests: KEY=VALUE pairs separated by spaces, given to the game and the tools.");
            if (ImGui::InputText("##extra_env", g.extra_env_buf, sizeof(g.extra_env_buf))) {
                g.ls.extra_env = g.extra_env_buf;
                SaveLauncher();
            }
            EndRows();
        }
        EndCard();
    }
}

// ---------------------------------------------------------------------------------------------
// Pages

void PlayPage() {
    RefreshChecks();
    ReloadGameIni();
    ScanMods();
    const bool python_ok = g.python.ok;
    // The converted game is made by Launch() at the first PLAY (from the player's eboot.bin).
    const bool ready = g.game.ok && python_ok && fs::exists(g.paths.game_exe);
    {
        FontScope f(g.font_bold, 32.0f);
        TextColored(kGold, "Play");
    }
    // Summary of what the next start uses.
    const std::string res = g.game_ini.Get("output_res", "1920x1080");
    const int rate = std::atoi(g.game_ini.Get("frame_rate", "60").c_str());
    const bool vrr = g.game_ini.GetInt("vrr", 0) != 0;
    const std::string aa = g.game_ini.Get("anti_aliasing", "off");
    static const std::map<std::string, std::string> aa_names = {
        {"off", "No AA"}, {"fxaa", "FXAA"}, {"taa", "TAA"}, {"fsr3", "FSR 3.1"}, {"dlaa", "DLAA"}};
    const int af = g.game_ini.GetInt("anisotropic_filtering", 16);
    int enabled_mods = 0;
    std::string pool;
    for (const auto& m : g.mods.mods)
        if (m.enabled && g.mods.enabled) {
            ++enabled_mods;
            if (!m.model_pool.empty()) pool = m.model_pool;
        }
    ImGui::Dummy(ImVec2(0, S(2)));
    Badge(res, kGold);
    ImGui::SameLine();
    Badge(std::to_string(rate) + " FPS" + (vrr ? " (VRR " + std::to_string(rate - 3) + ")" : ""), kGold);
    ImGui::SameLine();
    Badge(aa_names.count(aa) ? aa_names.at(aa) : aa, kGold);
    ImGui::SameLine();
    Badge(af ? std::to_string(af) + "x AF" : "Game AF", kGold);
    ImGui::SameLine();
    Badge("FOV " + std::to_string(g.game_ini.GetInt("fov", 100)) + "%", kGold);
    ImGui::SameLine();
    Badge(enabled_mods ? std::to_string(enabled_mods) + (enabled_mods == 1 ? " mod" : " mods") : "No mods",
          enabled_mods ? kOk : kMuted);
    ImGui::Dummy(ImVec2(0, S(8)));

    const float left = std::min(ImGui::GetContentRegionAvail().x * 0.42f, S(430));
    if (!ImGui::BeginTable("playcols", 2, ImGuiTableFlags_SizingFixedFit, ImVec2(0, ImGui::GetContentRegionAvail().y))) return;
    ImGui::TableSetupColumn("left", ImGuiTableColumnFlags_WidthFixed, left);
    ImGui::TableSetupColumn("right", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    {
        const char* label = g.running ? "RUNNING" : g.busy ? "STARTING..." : "PLAY";
        if (PrimaryButton(label, ImVec2(left, S(78)), ready && !g.running && !g.busy, 40.0f)) StartGame();
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddRect(a, b, ready && !g.running ? kGold : kGoldDim, ImGui::GetStyle().FrameRounding, 0, S(1.5f));
        ImGui::Dummy(ImVec2(0, S(6)));
        if (g.running && g.game_ours) {
            if (Button("Stop the game")) g.confirm_stop = true;
        } else if (g.running) {
            Wrapped(kMuted, "DynastyWarriors8.exe is running (started elsewhere).");
        } else if (!ready) {
            Wrapped(kWarn, "Not ready: see the checks below and the Game folder page.");
        }
        ImGui::Dummy(ImVec2(0, S(6)));
        if (BeginCard("checks", "Ready to play")) {
            StatusLine(g.game.ok, "Game folder", g.game.ok ? g.game.title_id + "  " + g.game.version : "Game folder page");
            StatusLine(g.converted, "Converted game",
                       g.converted ? "out/boot-linked.bin" : "made from your eboot.bin when you press PLAY (first start)", true);
            StatusLine(fs::exists(g.paths.game_exe), "Port", PathText(g.paths.game_exe.filename()));
            StatusLine(python_ok, "Python 3", python_ok ? "for the game patches (" + g.python.shown + ")" : g.python.shown);
            StatusLine(!g.dlls.empty(), "Libraries", g.dlls.empty() ? "SDL3.dll not found" : "found", true);
            StatusLine(g.dlss, "DLSS files", g.dlss ? "DLAA available" : "optional (NVIDIA RTX)", true);
            const std::string mods_text = !g.mods.enabled ? "switched off"
                                          : enabled_mods ? std::to_string(enabled_mods) + " enabled" +
                                                               (pool.empty() ? "" : ", model pool " + pool)
                                                         : "none enabled";
            StatusLine(true, "Mods", mods_text);
            EndCard();
        }
        if (Toggle("##close_on_play", &g.ls.close_on_play)) SaveLauncher();
        ImGui::SameLine();
        TextColored(kMuted, "Close the launcher when the game starts");
        {
            // The game's own backup at each start (save_backups=N in dw8port.ini, extras agent).
            bool on = g.game_ini.GetInt("save_backups", 0) > 0;
            if (Toggle("##backup_on_play", &on)) SetGame("save_backups", on ? "5" : "0");
            ImGui::SameLine();
            TextColored(kMuted, on ? "Back up saves at every start (keep " + g.game_ini.Get("save_backups") + ")"
                                   : std::string("Back up saves at every start"));
        }
    }
    ImGui::TableSetColumnIndex(1);
    {
        ReadGameLog();
        FontScope f(g.font_medium, 18.0f);
        TextColored(kText, "Launcher and game log");
        ImGui::SameLine();
        if (ImGui::SmallButton("Open run.log")) OpenInShell(g.paths.RunLog());
        ImGui::SameLine();
        if (ImGui::SmallButton("Open data folder")) OpenInShell(g.paths.data);
    }
    ImGui::PushStyleColor(ImGuiCol_ChildBg, C(9, 7, 6));
    ImGui::PushStyleColor(ImGuiCol_Border, kCardLine);
    ImGui::BeginChild("log", ImVec2(0, std::max(S(200), ImGui::GetContentRegionAvail().y)), ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_HorizontalScrollbar);
    {
        FontScope f(g.font_text, 13.5f);
        std::lock_guard<std::mutex> lock(g.log_mutex);
        for (const auto& line : g.log) {
            const ImU32 color = line.rfind("ERROR", 0) == 0 ? kBad : line.rfind("Mods:", 0) == 0 ? kGold : kText;
            TextColored(color, line);
        }
        if (!g.game_log.empty()) {
            TextColored(kGoldDim, "---- run.log ----");
            for (const auto& line : g.game_log) TextColored(kMuted, line);
        }
        if (g.log.empty() && g.game_log.empty()) TextColored(kMuted, "Press PLAY: the preparation steps and the game's log appear here.");
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - S(40)) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
    ImGui::EndTable();
}

// The Port card's HD textures part: state, the Build button, and while a build runs one
// progress bar per level, the whole, the time left and Cancel.
void HdSection() {
    const int all = (1 << kHdLevels) - 1;
    int finished = 0;
    for (int n = 0; n < kHdLevels; ++n) finished += (g.hd_levels >> n) & 1;
    StatusLine(g.hd_levels != 0, "HD textures",
               g.hd_levels == all ? "built on this PC (menus and HUD, banners, text)"
               : g.hd_levels ? "partly built (" + std::to_string(finished) + " of " + std::to_string(kHdLevels) +
                                   " levels, usable): Build makes the rest"
                             : "not built (optional): made on this PC from your own game files",
               true);
    if (!g.hd_busy) {
        if (Button(g.hd_levels && g.hd_levels != all ? "Continue building HD textures..." : "Build HD textures...",
                   g.game.ok && !g.readonly && !g.running)) {
            g.hd_dialog = true;
            g.hd_accept = false;
            HdStatus();
        }
        if (g.hd_levels) {
            // Two clicks: the set can be hours of work on a slow graphics card.
            static double armed = -100.0;
            const bool confirm = ImGui::GetTime() - armed < 5.0;
            ImGui::SameLine();
            if (Button(confirm ? "Click again to remove them" : "Remove HD textures", !g.running && !g.readonly)) {
                if (confirm) RemoveHd();
                armed = confirm ? -100.0 : ImGui::GetTime();
            }
        }
        if (g.running) {
            ImGui::SameLine();
            TextColored(kMuted, "Close the game first.");
        }
        std::lock_guard<std::mutex> lock(g.hd_mutex);
        if (!g.hd_message.empty()) Wrapped(g.hd_failed ? kBad : kOk, g.hd_message);
        return;
    }
    bool cancel = false;
    const std::uint64_t dl_total = g.hd_dl_total, dl_done = g.hd_dl_done;
    const ImVec2 bar(ImGui::GetContentRegionAvail().x - S(24), S(18));
    if (dl_total && dl_done < dl_total) {
        Wrapped(kWarn, "Downloading the upscaler (ncnn from PyPI, 4x-UltraSharp from its author's repository): " +
                           FormatBytes(dl_done) + " of " + FormatBytes(dl_total));
        ImGui::ProgressBar(float(double(dl_done) / double(dl_total)), bar, "");
    } else {
        int done = 0, total = 0;
        for (int n = 0; n < kHdLevels; ++n) {
            const int d = g.hd_done[n], t = g.hd_total[n];
            done += d;
            total += t;
            TextColored(d >= t && t ? kOk : kText, kHdLevelNames[n]);
            const std::string count = std::to_string(d) + " / " + std::to_string(t) + (d >= t && t ? "  (ready)" : "");
            ImGui::ProgressBar(t ? float(d) / float(t) : 0.0f, bar, count.c_str());
        }
        TextColored(kGold, "All levels");
        const std::string count = std::to_string(done) + " / " + std::to_string(total) + " textures";
        ImGui::ProgressBar(total ? float(done) / float(total) : 0.0f, bar, count.c_str());
        std::string now, gpu;
        {
            std::lock_guard<std::mutex> lock(g.hd_mutex);
            now = g.hd_texture;
            gpu = g.hd_gpu;
        }
        const int eta = g.hd_eta;
        std::string line = eta >= 0 ? "Time left: " + HdTime(eta) : std::string("Starting the upscaler...");
        if (!gpu.empty()) line += "   On: " + gpu;
        if (!now.empty()) line += "   Now: " + now;
        Wrapped(kMuted, line);
    }
    if (Button(g.hd_cancel ? "Stopping..." : "Cancel", !g.hd_cancel)) cancel = true;
    ImGui::SameLine();
    TextColored(kMuted, "What is finished stays; Build goes on from there.");
    if (cancel) {
        g.hd_cancel = true;
        std::ofstream(g.paths.data / L"hd-build.cancel") << "cancel";  // tools/dw8_hd_textures.py --cancel
    }
}

void FolderPage() {
    PageTitle("Game folder", "Your own decrypted dump of DYNASTY WARRIORS 8: Xtreme Legends Complete Edition "
                             "(PS4, CUSA00365). The port reads it in place and never changes it.");
    RefreshChecks();
    if (BeginCard("gamefolder", "Game (CUSA00365)")) {
        if (!ImGui::IsAnyItemActive() && g.game_dir_buf[0] == 0 && !g.ls.game_dir.empty())
            std::snprintf(g.game_dir_buf, sizeof(g.game_dir_buf), "%s", g.ls.game_dir.c_str());
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - S(240));
        const std::string hint = g.paths.DefaultGame().empty() ? "Choose the folder that holds eboot.bin"
                                                               : "Detected: " + PathText(g.paths.DefaultGame());
        if (ImGui::InputTextWithHint("##gamedir", hint.c_str(), g.game_dir_buf, sizeof(g.game_dir_buf))) {
            g.ls.game_dir = Trim(g.game_dir_buf);
            SaveLauncher();
            RefreshChecks(true);
        }
        ImGui::SameLine();
        if (Button("Browse...", !g.readonly)) {
            std::string chosen;
            if (PickFolder(chosen, L"Choose the game folder (CUSA00365, with eboot.bin)")) {
                g.ls.game_dir = chosen;
                std::snprintf(g.game_dir_buf, sizeof(g.game_dir_buf), "%s", chosen.c_str());
                SaveLauncher();
                RefreshChecks(true);
            }
        }
        ImGui::SameLine();
        if (Button("Open", !g.game_dir.empty())) OpenInShell(g.game_dir);
        ImGui::Dummy(ImVec2(0, S(6)));
        if (!g.game.title.empty()) {
            FontScope f(g.font_medium, 20.0f);
            TextColored(kGold, g.game.title);
        }
        for (const auto& c : g.game.checks) StatusLine(c.ok, c.label, c.detail, c.optional);
        if (g.game.ok) Wrapped(kOk, "This folder is ready.");
        EndCard();
    }
    if (BeginCard("portfolder", "Port")) {
        std::error_code ec;
        StatusLine(fs::exists(g.paths.game_exe), "Executable", PathText(g.paths.game_exe));
        StatusLine(g.converted, "Converted game",
                   g.converted ? PathText(g.paths.data / L"out") : "made from your eboot.bin at the first PLAY (a few seconds)", true);
        StatusLine(true, "Data folder", PathText(g.paths.data) + "  (settings, saves, shader cache, mods)");
        StatusLine(g.dlss, "NVIDIA DLSS",
                   g.dlss ? std::string("installed (used as DLAA)")
                   : !g.dlss_bridge ? "ucport_dlss.dll missing (release zip, or build gpu/dlss_bridge): DLSS falls back to FSR 3.1"
                                    : "not installed (optional, NVIDIA RTX): DLSS falls back to FSR 3.1",
                   true);
        if (g.dlss_bridge) {
            if (Button(g.dlss ? "Reinstall DLSS..." : "Install DLSS from NVIDIA...", !g.dlss_busy && !g.readonly)) {
                g.dlss_dialog = true;
                g.dlss_accept = false;
            }
            if (g.dlss) {
                ImGui::SameLine();
                if (Button("Remove DLSS", !g.dlss_busy && !g.running && !g.readonly)) RemoveDlss();
            }
        }
        {
            bool cancel = false;
            {
            std::lock_guard<std::mutex> lock(g.dlss_mutex);
            if (g.dlss_busy) {
                const double total = double(g.dlss_total ? g.dlss_total : 1);
                Wrapped(kWarn, "Downloading NVIDIA DLSS from NVIDIA's repository: " +
                                   std::to_string(int(100.0 * double(g.dlss_done.load()) / total)) + "%" +
                                   (g.dlss_cancel ? " (cancelling...)" : ""));
                cancel = Button("Cancel download", !g.dlss_cancel);
            } else if (!g.dlss_message.empty()) {
                Wrapped(g.dlss_failed ? kBad : kOk, g.dlss_message);
            }
            }
            if (cancel) {
                g.dlss_cancel = true;
                std::ofstream(g.paths.data / L"dlss-download.cancel") << "cancel";  // tools/dw8_dlss.py --cancel
            }
        }
        HdSection();
        ImGui::Dummy(ImVec2(0, S(4)));
        if (Button("Open data folder")) OpenInShell(g.paths.data);
        ImGui::SameLine();
        if (Button("Open port folder")) OpenInShell(g.paths.port);
        EndCard();
    }
    if (BeginCard("tools", "Tools")) {
        if (BeginRows("tool_rows")) {
            RowLabel("Python 3", "Runs the game patch and mod tools before each start (tools/*.py). Leave empty to "
                                 "use the Python included in the release (the python folder), or one installed on this PC.");
            if (g.python_buf[0] == 0 && !g.ls.python.empty()) std::snprintf(g.python_buf, sizeof(g.python_buf), "%s", g.ls.python.c_str());
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - S(90));
            if (ImGui::InputTextWithHint("##python", g.python.shown.c_str(), g.python_buf, sizeof(g.python_buf))) {
                g.ls.python = Trim(g.python_buf);
                SaveLauncher();
                RefreshChecks(true);
            }
            ImGui::SameLine();
            if (Button("Browse...##py", !g.readonly)) {
                std::string chosen;
                if (PickFile(chosen, L"Choose python.exe", L"python.exe", L"python*.exe")) {
                    g.ls.python = chosen;
                    std::snprintf(g.python_buf, sizeof(g.python_buf), "%s", chosen.c_str());
                    SaveLauncher();
                    RefreshChecks(true);
                }
            }
            StatusLine(g.python.ok, g.python.ok ? "Found" : "Missing", g.python.ok ? g.python.shown : "");
            RowLabel("Libraries folder", "Where SDL3.dll and the other libraries of the build are (MSYS2 CLANG64 "
                                         "bin). Empty: next to the game, then C:\\msys64\\clang64\\bin.");
            if (g.dll_buf[0] == 0 && !g.ls.dll_dir.empty()) std::snprintf(g.dll_buf, sizeof(g.dll_buf), "%s", g.ls.dll_dir.c_str());
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - S(90));
            const std::string dll_hint = g.dlls.empty() ? std::string("not found") : PathText(g.dlls);
            if (ImGui::InputTextWithHint("##dlls", dll_hint.c_str(), g.dll_buf, sizeof(g.dll_buf))) {
                g.ls.dll_dir = Trim(g.dll_buf);
                SaveLauncher();
                RefreshChecks(true);
            }
            ImGui::SameLine();
            if (Button("Browse...##dll", !g.readonly)) {
                std::string chosen;
                if (PickFolder(chosen, L"Choose the folder with SDL3.dll")) {
                    g.ls.dll_dir = chosen;
                    std::snprintf(g.dll_buf, sizeof(g.dll_buf), "%s", chosen.c_str());
                    SaveLauncher();
                    RefreshChecks(true);
                }
            }
            EndRows();
        }
        EndCard();
    }
}

void ControllersPage() {
    PageTitle("Controllers", "Which controller button does what. PlayStation, Xbox, Switch and most other "
                             "controllers work together with the keyboard and mouse.");
    ReloadInput();
    ScanControllers();
    if (BeginCard("pads", "Connected")) {
        if (g.controllers.empty()) Wrapped(kMuted, "No controller found. Connect one (USB or Bluetooth); the game finds it at any time.");
        for (const auto& c : g.controllers) {
            StatusLine(true, c.name, c.ids);
        }
        if (ImGui::SmallButton("Refresh")) ScanControllers(true);
        EndCard();
    }
    if (BeginCard("padmap", "Buttons")) {
        std::vector<std::string> items;
        for (const auto& p : kPadButtons) items.push_back(p.label);
        if (ImGui::BeginTable("padtable", 3, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Game action", ImGuiTableColumnFlags_WidthStretch, 1.2f);
            ImGui::TableSetupColumn("PS4 button", ImGuiTableColumnFlags_WidthStretch, 0.7f);
            ImGui::TableSetupColumn("Controller button", ImGuiTableColumnFlags_WidthStretch, 1.2f);
            ImGui::TableHeadersRow();
            bool changed = false;
            for (int k = 0; k < 16; ++k) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::AlignTextToFramePadding();
                TextColored(kText, kActions[k].label);
                ImGui::TableSetColumnIndex(1);
                ImGui::AlignTextToFramePadding();
                TextColored(kGold, kActions[k].button);
                ImGui::TableSetColumnIndex(2);
                int index = kPadCount - 1;
                for (int p = 0; p < kPadCount; ++p)
                    if (g_input.pad[k] == kPadButtons[p].name) index = p;
                ImGui::SetNextItemWidth(-FLT_MIN);
                const std::string id = std::string("##pad") + kActions[k].name;
                if (Combo(id.c_str(), &index, items)) {
                    g_input.pad[k] = kPadButtons[index].name;
                    changed = true;
                }
            }
            ImGui::EndTable();
            if (changed) g_input.Save(g.paths.InputIni());
        }
        EndCard();
    }
    if (BeginCard("padopts", "Options")) {
        if (BeginRows("padopt_rows")) {
            RowLabel("Invert camera up / down", "The right stick's vertical axis.");
            if (Toggle("##padinv", &g_input.pad_invert)) g_input.Save(g.paths.InputIni());
            ChoiceRow("button_icons", "Button icons", "Glyphs in the game's prompts. Auto follows the controller you use.",
                      {{"auto", "Auto"}, {"playstation", "PlayStation 4"}, {"xbox", "Xbox"},
                       {"switch", "Nintendo Switch"}, {"playstation5", "PlayStation 5"}},
                      "auto");
            EndRows();
        }
        if (Button("Reset buttons to the defaults")) {
            for (int k = 0; k < 16; ++k) g_input.pad[k] = kActions[k].pad;
            g_input.pad_invert = false;
            g_input.Save(g.paths.InputIni());
        }
        EndCard();
    }
}

std::string KeyLabel(const std::string& name) {
    if (name.empty()) return "-";
    std::string up = name;
    for (auto& c : up) c = char(std::toupper(static_cast<unsigned char>(c)));
    return up;
}

void KeyboardPage() {
    PageTitle("Keyboard and mouse", "Click a key to change it, then press the new key or mouse button "
                                    "(Escape cancels). A key used by another action moves here. The in-game "
                                    "menu's KEYBOARD tab edits the same file (input.ini).");
    ReloadInput();
    if (BeginCard("keys", "Keys")) {
        if (ImGui::BeginTable("keytable", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("Second key", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, S(30));
            ImGui::TableHeadersRow();
            for (const int k : kKeyboardOrder) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::AlignTextToFramePadding();
                TextColored(kText, kActions[k].label);
                if (kActions[k].button) {
                    ImGui::SameLine();
                    TextColored(kMuted, std::string("(") + kActions[k].button + ")");
                }
                for (int s = 0; s < 2; ++s) {
                    ImGui::TableSetColumnIndex(1 + s);
                    const bool waiting = g.capture_action == k && g.capture_slot == s;
                    const std::string label = (waiting ? std::string("press a key...") : KeyLabel(g_input.keys[k][s])) +
                                              "##key" + std::to_string(k) + "_" + std::to_string(s);
                    ImGui::PushStyleColor(ImGuiCol_Button, waiting ? kCrimson : C(44, 34, 29));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, waiting ? kCrimsonHi : C(70, 52, 42));
                    if (ImGui::Button(label.c_str(), ImVec2(-FLT_MIN, 0)) && !g.readonly) {
                        g.capture_action = k;
                        g.capture_slot = s;
                        g.capture_armed = false;
                    }
                    ImGui::PopStyleColor(2);
                }
                ImGui::TableSetColumnIndex(3);
                const std::string clear = "x##clear" + std::to_string(k);
                if (!g_input.keys[k][1].empty()) {
                    if (ImGui::SmallButton(clear.c_str())) {
                        g_input.keys[k][1].clear();
                        g_input.Save(g.paths.InputIni());
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Remove the second key");
                }
            }
            ImGui::EndTable();
        }
        EndCard();
    }
    if (BeginCard("mouse", "Mouse")) {
        if (BeginRows("mouse_rows")) {
            RowLabel("Mouse look", "Moving the mouse turns the camera (as the right stick).");
            if (Toggle("##look", &g_input.mouse_look)) g_input.Save(g.paths.InputIni());
            RowLabel("Sensitivity", "Camera turn per mouse movement.");
            if (ImGui::SliderFloat("##sens", &g_input.sensitivity, 0.1f, 5.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp) ||
                ImGui::IsItemDeactivatedAfterEdit())
                if (!ImGui::IsItemActive()) g_input.Save(g.paths.InputIni());
            RowLabel("Invert mouse up / down", nullptr);
            if (Toggle("##minv", &g_input.mouse_invert)) g_input.Save(g.paths.InputIni());
            EndRows();
        }
        if (Button("Reset keyboard and mouse to the defaults")) g.confirm_reset_keys = true;
        EndCard();
    }
    // The key capture dialog.
    if (g.capture_action >= 0) ImGui::OpenPopup("capture");
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("capture", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        if (g.capture_action < 0) {
            ImGui::CloseCurrentPopup();
        } else {
            {
                FontScope f(g.font_bold, 24.0f);
                TextColored(kGold, kActions[g.capture_action].label);
            }
            TextColored(kText, g.capture_slot ? "Press the second key or mouse button" : "Press a key or mouse button");
            TextColored(kMuted, "Escape cancels. Insert is the in-game menu's key and cannot be bound.");
            ImGui::Dummy(ImVec2(0, S(6)));
            if (ImGui::Button("Cancel")) g.capture_action = -1;
            const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            g.capture_cancel = ImVec4(a.x, a.y, b.x, b.y);
        }
        ImGui::EndPopup();
    }
    if (g.confirm_reset_keys) ImGui::OpenPopup("reset_keys");
    if (ImGui::BeginPopupModal("reset_keys", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        TextColored(kText, "Reset every key and the mouse settings to the defaults (the PC version's layout)?");
        if (PrimaryButton("Reset", ImVec2(S(120), 0), true, 18.0f)) {
            std::string pads[16];
            for (int k = 0; k < 16; ++k) pads[k] = g_input.pad[k];
            const bool pad_invert = g_input.pad_invert;
            g_input.Defaults();
            for (int k = 0; k < 16; ++k) g_input.pad[k] = pads[k];
            g_input.pad_invert = pad_invert;
            g_input.Save(g.paths.InputIni());
            g.confirm_reset_keys = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            g.confirm_reset_keys = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

std::string PoolOf(const std::vector<ModInfo>& mods, bool all_on) {
    unsigned long long v = 0, i = 0;
    bool any = false, index = false;
    for (const auto& m : mods) {
        if ((!m.enabled && !all_on) || m.model_pool.empty()) continue;
        unsigned long long a = 0, b = 0;
        const auto comma = m.model_pool.find(',');
        a = std::strtoull(m.model_pool.c_str(), nullptr, 0);
        if (comma != std::string::npos) {
            b = std::strtoull(m.model_pool.c_str() + comma + 1, nullptr, 0);
            index = true;
            i = std::max(i, b);
        }
        v = std::max(v, a);
        any = true;
    }
    if (!any) return {};
    char buf[64];
    v = std::max(v, 0x69000ull);
    if (index) std::snprintf(buf, sizeof(buf), "%#llx,%#llx", v, std::max(i, 0x19000ull));
    else std::snprintf(buf, sizeof(buf), "%#llx", v);
    return buf;
}

void ModsPage() {
    PageTitle("Mods", "Replacements of the game's archive entries (LINKDATA), from user/mods. Every enabled mod is "
                      "merged into one overlay when you press Play; the game files are never changed. Mods lower "
                      "in the list win when two replace the same entry.");
    ScanMods();
    RefreshChecks();
    bool changed = false;
    if (BeginCard("modtop")) {
        if (Toggle("##mods_on", &g.mods.enabled)) changed = true;
        ImGui::SameLine();
        {
            FontScope f(g.font_medium, 20.0f);
            TextColored(g.mods.enabled ? kText : kMuted, g.mods.enabled ? "Mods on" : "Mods off (the game as it is)");
        }
        ImGui::SameLine(0, S(20));
        if (Button("Open mods folder")) {
            std::error_code ec;
            if (!g.readonly) fs::create_directories(g.paths.Mods(), ec);
            OpenInShell(g.paths.Mods());
        }
        ImGui::SameLine();
        if (Button("Install from .zip...", !g.busy && g.python.ok && !g.readonly)) {
            std::string chosen;
            if (PickFolder(chosen, L"Choose a mod (.zip)", true))
                RunPython({(g.paths.port / L"tools" / L"dw8_mods.py").wstring(), L"install", TextPath(chosen).wstring(),
                           L"--mods", g.paths.Mods().wstring()},
                          &g.mods_output);
        }
        ImGui::SameLine();
        if (Button("Install from folder...", !g.busy && g.python.ok && !g.readonly)) {
            std::string chosen;
            if (PickFolder(chosen, L"Choose a mod folder (with mod.json or LINKDATA<n>\\)"))
                RunPython({(g.paths.port / L"tools" / L"dw8_mods.py").wstring(), L"install", TextPath(chosen).wstring(),
                           L"--mods", g.paths.Mods().wstring()},
                          &g.mods_output);
        }
        ImGui::SameLine();
        if (Button("Check", !g.busy && g.python.ok && !g.readonly))
            RunPython({(g.paths.port / L"tools" / L"dw8_mods.py").wstring(), L"build", L"--data", g.paths.data.wstring(),
                       L"--game", g.game_dir.wstring(), L"--mods", g.paths.Mods().wstring(), L"--config",
                       g.paths.ModsConfig().wstring(), L"--out", g.paths.ModsBuild().wstring()},
                      &g.mods_output);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Builds the overlay now and lists what each mod replaces (Play does it too).");
        // What the next start gets.
        std::map<std::pair<std::string, int>, std::vector<std::string>> owners;
        int on = 0, entries = 0;
        for (const auto& m : g.mods.mods) {
            if (!m.enabled) continue;
            ++on;
            for (const auto& e : m.entries) owners[{e.archive, e.index}].push_back(m.name);
        }
        entries = int(owners.size());
        const std::string pool = PoolOf(g.mods.mods, false);
        ImGui::Dummy(ImVec2(0, S(4)));
        std::string summary = std::to_string(on) + " of " + std::to_string(g.mods.mods.size()) + " mods enabled, " +
                              std::to_string(entries) + (entries == 1 ? " entry" : " entries") + " replaced";
        if (!pool.empty()) summary += ", model pool " + pool + " (DW8_MODEL_POOL)";
        TextColored(g.mods.enabled ? kMuted : C(110, 100, 90), summary);
        for (const auto& [key, names] : owners)
            if (names.size() > 1 && g.mods.enabled) {
                std::string text = key.first + ":" + std::to_string(key.second) + " is replaced by ";
                for (size_t k = 0; k < names.size(); ++k) text += (k ? ", " : "") + ("\"" + names[k] + "\"");
                text += ": \"" + names.back() + "\" wins (lowest in the list).";
                Wrapped(kWarn, text);
            }
        EndCard();
    }
    if (g.mods.mods.empty()) {
        InfoNote("No mods yet. Put each mod in its own folder in " + PathText(g.paths.Mods()) +
                     " (mod.json + LINKDATA<n>/<entry>.bin files), or install a .zip. See docs/DW8_MODS.md.",
                 kMuted);
    }
    int move_from = -1, move_to = -1;
    ImGui::BeginDisabled(!g.mods.enabled);
    for (int k = 0; k < int(g.mods.mods.size()); ++k) {
        ModInfo& m = g.mods.mods[size_t(k)];
        ImGui::PushID(k);
        const std::string card = "mod" + std::to_string(k);
        if (BeginCard(card.c_str())) {
            const float right = S(150);
            ImGui::BeginGroup();
            if (Toggle("##on", &m.enabled)) changed = true;
            ImGui::EndGroup();
            ImGui::SameLine(0, S(14));
            if (!m.preview.empty()) {
                const Texture t = LoadTexture(m.preview);
                if (t.srv) {
                    const float h = S(72), w = h * float(t.width) / float(t.height);
                    ImGui::Image(Tex(t), ImVec2(std::min(w, S(128)), h));
                    ImGui::SameLine(0, S(12));
                }
            }
            ImGui::BeginGroup();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - right);
            {
                FontScope f(g.font_bold, 22.0f);
                TextColored(m.enabled ? kText : kMuted, std::to_string(k + 1) + ".  " + m.name);
            }
            if (!m.version.empty() || !m.author.empty()) {
                TextColored(kMuted, (m.version.empty() ? "" : "Version " + m.version) +
                                        (m.version.empty() || m.author.empty() ? "" : "   ") +
                                        (m.author.empty() ? "" : "by " + m.author));
            }
            if (!m.description.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, kText);
                ImGui::TextUnformatted(m.description.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::PopTextWrapPos();
            ImGui::Dummy(ImVec2(0, S(2)));
            int shown = 0;
            for (const auto& e : m.entries) {
                if (shown++ == 6) {
                    TextColored(kMuted, "+" + std::to_string(m.entries.size() - 6) + " more");
                    break;
                }
                Badge(e.archive + " : " + std::to_string(e.index) + "  " + FormatBytes(e.size), kGold);
                ImGui::SameLine();
            }
            if (!m.model_pool.empty()) {
                Badge("model pool " + m.model_pool, kWarn);
                ImGui::SameLine();
            }
            for (const auto& [key, value] : m.env) {
                Badge(key + "=" + value, kWarn);
                ImGui::SameLine();
            }
            ImGui::NewLine();
            for (const auto& p : m.problems) Wrapped(kBad, p);
            ImGui::EndGroup();
            // Order and folder buttons on the right.
            ImGui::SameLine(ImGui::GetWindowWidth() - right);
            ImGui::BeginGroup();
            if (ImGui::ArrowButton("##up", ImGuiDir_Up) && k > 0) { move_from = k; move_to = k - 1; }
            ImGui::SameLine();
            if (ImGui::ArrowButton("##down", ImGuiDir_Down) && k + 1 < int(g.mods.mods.size())) { move_from = k; move_to = k + 1; }
            ImGui::SameLine();
            if (ImGui::SmallButton("Folder")) OpenInShell(m.dir);
            ImGui::EndGroup();
            EndCard();
        }
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    if (move_from >= 0) {
        std::swap(g.mods.mods[size_t(move_from)], g.mods.mods[size_t(move_to)]);
        changed = true;
    }
    if (changed) SaveMods();
    {
        std::lock_guard<std::mutex> lock(g.log_mutex);
        if (!g.mods_output.empty() || g.busy) {
            if (BeginCard("modout", "Mod tool")) {
                if (g.busy) TextColored(kMuted, "Working...");
                for (const auto& line : g.mods_output) {
                    const ImU32 color = line.find("conflict") != std::string::npos ? kWarn
                                        : line.rfind("ENV ", 0) == 0               ? kGold
                                        : line.find("dw8_mods:") != std::string::npos || line.rfind("Failed", 0) == 0 ? kBad
                                                                                                                       : kText;
                    Wrapped(color, line);
                }
                EndCard();
            }
        }
    }
}

void SavesPage() {
    PageTitle("Saves", "Your saves (user/savedata) and copies of them (user/savedata_backups, shared with the "
                       "game's own backups and tools/dw8_save_backup.py). A restore first backs up the saves it "
                       "replaces, so nothing is lost.");
    const double now = ImGui::GetTime();
    if (now - g.saves_scanned > 4.0) {
        g.saves_scanned = now;
        g.saves = ListSaves(g.paths);
        g.backups = ListBackups(g.paths);
    }
    if (!g.save_message.empty()) InfoNote(g.save_message, kOk);
    if (BeginCard("saves", "Saves")) {
        if (g.saves.empty()) Wrapped(kMuted, "No saves yet: they appear after the game saves for the first time.");
        for (const auto& s : g.saves) {
            ImGui::PushID(s.name.c_str());
            if (!s.icon.empty()) {
                const Texture t = LoadTexture(s.icon);
                if (t.srv) {
                    ImGui::Image(Tex(t), ImVec2(S(96) * float(t.width) / float(std::max(1, t.height)), S(96) * 0.56f * 1.0f));
                    ImGui::SameLine(0, S(12));
                }
            }
            ImGui::BeginGroup();
            {
                FontScope f(g.font_medium, 20.0f);
                TextColored(kText, s.title.empty() ? s.name : s.title);
            }
            TextColored(kMuted, (s.subtitle.empty() ? std::string() : s.subtitle + "   ") + s.name + "   user " + s.user);
            if (!s.detail.empty()) Wrapped(kMuted, s.detail);
            TextColored(kMuted, "Last saved " + s.modified + "   " + FormatBytes(s.bytes));
            ImGui::EndGroup();
            ImGui::SameLine(ImGui::GetWindowWidth() - S(110));
            if (ImGui::SmallButton("Folder")) OpenInShell(s.dir);
            ImGui::PopID();
            ImGui::Separator();
        }
        EndCard();
    }
    if (BeginCard("backups", "Backups")) {
        ImGui::SetNextItemWidth(S(320));
        ImGui::InputTextWithHint("##label", "Label (optional), e.g. before chapter 5", g.backup_label, sizeof(g.backup_label));
        ImGui::SameLine();
        if (PrimaryButton("Back up now", ImVec2(S(150), 0), !g.saves.empty() && !g.readonly, 18.0f)) {
            BackupSaves(g.paths, Trim(g.backup_label), g.save_message);
            g.backup_label[0] = 0;
            g.saves_scanned = -100.0;
        }
        ImGui::SameLine();
        if (Button("Open backups folder")) {
            std::error_code ec;
            if (!g.readonly) fs::create_directories(g.paths.SaveBackups(), ec);
            OpenInShell(g.paths.SaveBackups());
        }
        ImGui::Dummy(ImVec2(0, S(4)));
        {
            // The game's own backup at each start (save_backups=N in dw8port.ini, src/runtime_savebackup.c):
            // it copies the saves when they changed and keeps the newest N.
            ReloadGameIni();
            const std::vector<Choice> keep = {{"0", "Off"}, {"3", "Keep 3"}, {"5", "Keep 5"}, {"10", "Keep 10"}};
            int index = ChoiceIndex(g.game_ini.Get("save_backups", "0"), keep, 0);
            std::vector<std::string> items;
            for (const auto& c : keep) items.push_back(c.label);
            ImGui::AlignTextToFramePadding();
            TextColored(kText, "Back up at every start of the game");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(S(140));
            if (Combo("##keep", &index, items)) SetGame("save_backups", keep[size_t(index)].value);
            ImGui::SameLine();
            TextColored(kMuted, "(only when the saves changed; \"before restore\" copies are kept)");
        }
        ImGui::Dummy(ImVec2(0, S(6)));
        if (g.backups.empty()) Wrapped(kMuted, "No backups yet.");
        if (!g.backups.empty() &&
            ImGui::BeginTable("backuptable", 5, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Created", ImGuiTableColumnFlags_WidthStretch, 0.9f);
            ImGui::TableSetupColumn("Label", ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthStretch, 0.5f);
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, S(200));
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, S(4));
            ImGui::TableHeadersRow();
            for (int k = 0; k < int(g.backups.size()); ++k) {
                const auto& b = g.backups[size_t(k)];
                ImGui::PushID(k);
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::AlignTextToFramePadding();
                TextColored(kText, b.created);
                ImGui::TableSetColumnIndex(1);
                ImGui::AlignTextToFramePadding();
                if (b.before_restore) {
                    Badge("before restore", kWarn);
                    ImGui::SameLine();
                } else if (b.at_start) {
                    Badge("at start", kMuted);
                    ImGui::SameLine();
                }
                TextColored(b.label.empty() ? kMuted : kText, b.label.empty() ? b.name : b.label);
                ImGui::TableSetColumnIndex(2);
                ImGui::AlignTextToFramePadding();
                TextColored(kMuted, FormatBytes(b.bytes));
                ImGui::TableSetColumnIndex(3);
                if (Button("Restore", !g.running && !g.readonly)) g.confirm_restore = k;
                ImGui::SameLine();
                if (Button("Delete", !g.readonly)) g.confirm_delete = k;
                ImGui::SameLine();
                if (ImGui::SmallButton("Folder")) OpenInShell(b.dir);
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (g.running) Wrapped(kMuted, "Restoring is possible once the game is closed.");
        EndCard();
    }
    if (g.confirm_restore >= 0) ImGui::OpenPopup("restore");
    if (ImGui::BeginPopupModal("restore", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        if (g.confirm_restore < int(g.backups.size())) {
            const auto& b = g.backups[size_t(g.confirm_restore)];
            TextColored(kText, "Replace your saves with the backup of " + b.created + "?");
            TextColored(kMuted, "Your current saves are backed up first.");
            if (PrimaryButton("Restore", ImVec2(S(120), 0), true, 18.0f)) {
                RestoreBackup(g.paths, b, g.save_message);
                g.confirm_restore = -1;
                g.saves_scanned = -100.0;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
        }
        if (ImGui::Button("Cancel")) {
            g.confirm_restore = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (g.confirm_delete >= 0) ImGui::OpenPopup("delete_backup");
    if (ImGui::BeginPopupModal("delete_backup", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        if (g.confirm_delete < int(g.backups.size())) {
            const auto& b = g.backups[size_t(g.confirm_delete)];
            TextColored(kText, "Delete the backup of " + b.created + "?");
            if (PrimaryButton("Delete", ImVec2(S(120), 0), true, 18.0f)) {
                DeleteBackup(b, g.save_message);
                g.confirm_delete = -1;
                g.saves_scanned = -100.0;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
        }
        if (ImGui::Button("Cancel")) {
            g.confirm_delete = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void DrawTrophy(ImDrawList* d, ImVec2 c, float s, bool done) {
    const ImU32 ink = done ? kGold : C(95, 86, 78);
    d->AddCircleFilled(c, s * 1.15f, done ? C(70, 45, 20) : C(40, 34, 30), 28);
    d->AddCircle(c, s * 1.15f, done ? kGoldDim : C(70, 62, 56), 28, S(1.5f));
    // Cup.
    d->PathArcTo(ImVec2(c.x, c.y - s * 0.35f), s * 0.5f, 0.0f, 3.14159f, 16);
    d->PathLineTo(ImVec2(c.x - s * 0.5f, c.y - s * 0.55f));
    d->PathLineTo(ImVec2(c.x + s * 0.5f, c.y - s * 0.55f));
    d->PathFillConvex(ink);
    d->AddRectFilled(ImVec2(c.x - s * 0.08f, c.y + s * 0.1f), ImVec2(c.x + s * 0.08f, c.y + s * 0.4f), ink);
    d->AddRectFilled(ImVec2(c.x - s * 0.32f, c.y + s * 0.38f), ImVec2(c.x + s * 0.32f, c.y + s * 0.52f), ink, S(1));
    d->AddCircle(ImVec2(c.x - s * 0.52f, c.y - s * 0.3f), s * 0.18f, ink, 12, S(1.6f));
    d->AddCircle(ImVec2(c.x + s * 0.52f, c.y - s * 0.3f), s * 0.18f, ink, 12, S(1.6f));
}

void AchievementsPage() {
    PageTitle("Achievements", "The game's trophies, earned on this PC. They are tracked while you play "
                              "(user/achievements.json).");
    LoadAchievements();
    if (!g.achievements_error.empty()) InfoNote(g.achievements_error, kBad);
    if (g.achievements.empty()) {
        if (BeginCard("ach_empty")) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            DrawTrophy(ImGui::GetWindowDrawList(), ImVec2(p.x + S(34), p.y + S(34)), S(26), false);
            ImGui::Dummy(ImVec2(S(80), S(70)));
            ImGui::SameLine();
            ImGui::BeginGroup();
            {
                FontScope f(g.font_medium, 22.0f);
                TextColored(kText, "No achievements yet");
            }
            Wrapped(kMuted, "The list is made when the game starts (tools/dw8_achievements.py writes " +
                                PathText(g.paths.Achievements()) + "); unlocks are added while you play.");
            ImGui::EndGroup();
            EndCard();
        }
        return;
    }
    int done = 0;
    for (const auto& a : g.achievements) done += a.done;
    if (BeginCard("ach_head")) {
        // The game's trophy-set picture (user/achievements/ICON0.png, 320x176).
        const Texture set_icon = LoadTexture(g.paths.User() / L"achievements" / L"ICON0.png");
        if (set_icon.srv) {
            const float h = S(76);
            ImGui::Image(Tex(set_icon), ImVec2(h * float(set_icon.width) / float(set_icon.height), h));
            ImGui::SameLine(0, S(16));
        }
        ImGui::BeginGroup();
        {
            FontScope f(g.font_bold, 28.0f);
            TextColored(kGold, std::to_string(done) + " / " + std::to_string(g.achievements.size()));
        }
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        TextColored(kMuted, "unlocked");
        const float frac = g.achievements.empty() ? 0.0f : float(done) / float(g.achievements.size());
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ImDrawList* d = ImGui::GetWindowDrawList();
        d->AddRectFilled(p, ImVec2(p.x + w, p.y + S(8)), C(48, 38, 32), S(4));
        d->AddRectFilled(p, ImVec2(p.x + w * frac, p.y + S(8)), kCrimson, S(4));
        ImGui::Dummy(ImVec2(w, S(14)));
        const char* filters[] = {"All", "Unlocked", "Locked"};
        for (int k = 0; k < 3; ++k) {
            if (k) ImGui::SameLine();
            const bool on = g.achievement_filter == k;
            ImGui::PushStyleColor(ImGuiCol_Button, on ? kCrimson : C(44, 34, 29));
            if (ImGui::Button(filters[k])) g.achievement_filter = k;
            ImGui::PopStyleColor();
        }
        ImGui::EndGroup();
        EndCard();
    }
    const float avail = ImGui::GetContentRegionAvail().x;
    const int columns = avail > S(900) ? 2 : 1;
    if (ImGui::BeginTable("ach", columns, ImGuiTableFlags_SizingStretchSame)) {
        int k = 0;
        for (const auto& a : g.achievements) {
            if ((g.achievement_filter == 1 && !a.done) || (g.achievement_filter == 2 && a.done)) continue;
            ImGui::TableNextColumn();
            ImGui::PushID(k++);
            if (BeginCard("a")) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const Texture icon = a.icon.empty() ? Texture{} : LoadTexture(a.icon);
                if (icon.srv) {
                    // The trophy's own picture; grey while locked.
                    ImGui::GetWindowDrawList()->AddImageRounded(Tex(icon), p, ImVec2(p.x + S(56), p.y + S(56)), ImVec2(0, 0),
                                                                ImVec2(1, 1), a.done ? IM_COL32_WHITE : C(90, 90, 90, 255), S(6));
                    ImGui::Dummy(ImVec2(S(56), S(56)));
                } else {
                    DrawTrophy(ImGui::GetWindowDrawList(), ImVec2(p.x + S(24), p.y + S(26)), S(18), a.done);
                    ImGui::Dummy(ImVec2(S(54), S(52)));
                }
                ImGui::SameLine();
                ImGui::BeginGroup();
                const bool secret = a.hidden && !a.done;
                {
                    FontScope f(g.font_medium, 20.0f);
                    TextColored(a.done ? kText : kMuted, secret ? std::string("Hidden trophy") : a.name);
                }
                if (!a.grade.empty() && a.grade != "unknown") {
                    ImGui::SameLine();
                    const ImU32 color = a.grade == "platinum" ? C(190, 214, 230) : a.grade == "gold" ? kGold
                                        : a.grade == "silver"  ? C(196, 196, 204) : C(196, 128, 76);
                    Badge(std::string(1, char(std::toupper(static_cast<unsigned char>(a.grade[0])))) + a.grade.substr(1), color);
                }
                if (secret || !a.description.empty()) {
                    ImGui::PushTextWrapPos(0.0f);
                    TextColored(kMuted, secret ? std::string("Keep playing to reveal it.") : a.description);
                    ImGui::PopTextWrapPos();
                }
                if (a.done) TextColored(kGold, a.unlocked.empty() ? "Unlocked" : "Unlocked " + a.unlocked);
                ImGui::EndGroup();
                EndCard();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// ---------------------------------------------------------------------------------------------
// Frame

enum Page { PagePlay, PageFolder, PageSettings, PageControllers, PageKeyboard, PageMods, PageSaves, PageAchievements, PageCount };
const char* kPageNames[PageCount] = {"Play", "Game folder", "Settings", "Controllers", "Keyboard", "Mods", "Saves", "Achievements"};
const char* kPageFiles[PageCount] = {"play", "folder", "settings", "controllers", "keyboard", "mods", "saves", "achievements"};

void MenuIcon(ImDrawList* d, int id, ImVec2 c, ImU32 ink, float s) {
    switch (id) {
    case PagePlay: {
        const ImVec2 pts[] = {{c.x - 5 * s, c.y - 7 * s}, {c.x + 7 * s, c.y}, {c.x - 5 * s, c.y + 7 * s}};
        d->AddConvexPolyFilled(pts, 3, ink);
        break;
    }
    case PageFolder:
        d->AddRectFilled({c.x - 8 * s, c.y - 5 * s}, {c.x + 8 * s, c.y + 7 * s}, ink, 1.5f * s);
        d->AddRectFilled({c.x - 8 * s, c.y - 8 * s}, {c.x - 1 * s, c.y - 4 * s}, ink, 1.5f * s);
        break;
    case PageSettings:
        d->AddCircle(c, 5.5f * s, ink, 16, 2.5f * s);
        for (int i = 0; i < 8; ++i) {
            const float a = float(i) * 0.785398f;
            d->AddLine({c.x + 6 * s * std::cos(a), c.y + 6 * s * std::sin(a)}, {c.x + 9 * s * std::cos(a), c.y + 9 * s * std::sin(a)}, ink, 2.5f * s);
        }
        break;
    case PageControllers:
        d->AddRect({c.x - 9 * s, c.y - 5 * s}, {c.x + 9 * s, c.y + 6 * s}, ink, 5 * s, 0, 2 * s);
        d->AddLine({c.x - 6 * s, c.y}, {c.x - 2 * s, c.y}, ink, 1.8f * s);
        d->AddLine({c.x - 4 * s, c.y - 2 * s}, {c.x - 4 * s, c.y + 2 * s}, ink, 1.8f * s);
        d->AddCircleFilled({c.x + 4 * s, c.y - 1 * s}, 1.4f * s, ink);
        d->AddCircleFilled({c.x + 6 * s, c.y + 2 * s}, 1.4f * s, ink);
        break;
    case PageKeyboard:
        d->AddRect({c.x - 9 * s, c.y - 6 * s}, {c.x + 9 * s, c.y + 6 * s}, ink, 2 * s, 0, 1.8f * s);
        for (int r = 0; r < 2; ++r)
            for (int k = 0; k < 4; ++k)
                d->AddRectFilled({c.x - 6 * s + k * 3.4f * s, c.y - 3.5f * s + r * 3.2f * s}, {c.x - 4.2f * s + k * 3.4f * s, c.y - 2 * s + r * 3.2f * s}, ink);
        d->AddRectFilled({c.x - 4 * s, c.y + 3 * s}, {c.x + 4 * s, c.y + 4.3f * s}, ink);
        break;
    case PageMods: {
        const ImVec2 top[] = {{c.x, c.y - 8 * s}, {c.x + 8 * s, c.y - 4 * s}, {c.x, c.y}, {c.x - 8 * s, c.y - 4 * s}};
        d->AddConvexPolyFilled(top, 4, ink);
        d->AddPolyline(std::vector<ImVec2>{{c.x - 8 * s, c.y + 0 * s}, {c.x, c.y + 4 * s}, {c.x + 8 * s, c.y}}.data(), 3, ink, 0, 2 * s);
        d->AddPolyline(std::vector<ImVec2>{{c.x - 8 * s, c.y + 4 * s}, {c.x, c.y + 8 * s}, {c.x + 8 * s, c.y + 4 * s}}.data(), 3, ink, 0, 2 * s);
        break;
    }
    case PageSaves:
        d->AddRect({c.x - 7 * s, c.y - 8 * s}, {c.x + 7 * s, c.y + 8 * s}, ink, 1.5f * s, 0, 2 * s);
        d->AddRectFilled({c.x - 4 * s, c.y - 8 * s}, {c.x + 3 * s, c.y - 3 * s}, ink);
        d->AddRectFilled({c.x - 4 * s, c.y + 1 * s}, {c.x + 4 * s, c.y + 5 * s}, ink, 0.8f * s);
        break;
    default:
        d->PathArcTo(ImVec2(c.x, c.y - 3 * s), 6 * s, 0.0f, 3.14159f, 12);
        d->PathLineTo({c.x - 6 * s, c.y - 6 * s});
        d->PathLineTo({c.x + 6 * s, c.y - 6 * s});
        d->PathFillConvex(ink);
        d->AddRectFilled({c.x - 1.2f * s, c.y + 2 * s}, {c.x + 1.2f * s, c.y + 6 * s}, ink);
        d->AddRectFilled({c.x - 4.5f * s, c.y + 6 * s}, {c.x + 4.5f * s, c.y + 8 * s}, ink);
        break;
    }
}

bool MenuEntry(int id, const char* label, bool selected, float width) {
    const ImVec2 a = ImGui::GetCursorScreenPos();
    const ImVec2 size{width, S(46)};
    const bool clicked = ImGui::InvisibleButton(label, size);
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 b{a.x + size.x, a.y + size.y};
    ImDrawList* d = ImGui::GetWindowDrawList();
    if (selected) {
        d->AddRectFilledMultiColor(a, b, C(150, 30, 23, 235), C(96, 20, 16, 160), C(96, 20, 16, 160), C(150, 30, 23, 235));
        d->AddRectFilled(a, ImVec2(a.x + S(4), b.y), kGold);
    } else if (hovered) {
        d->AddRectFilled(a, b, C(255, 255, 255, 14));
    }
    MenuIcon(d, id, ImVec2(a.x + S(30), a.y + size.y * 0.5f), selected ? kGold : hovered ? kText : kMuted, g.scale * 0.85f);
    FontScope f(g.font_medium, 21.0f);
    const ImVec2 ts = ImGui::CalcTextSize(label);
    d->AddText(ImVec2(a.x + S(54), a.y + (size.y - ts.y) * 0.5f), selected ? C(255, 246, 228) : hovered ? kText : kMuted, label);
    return clicked;
}

void TitleBar(float width) {
    const float h = S(38);
    ImDrawList* d = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetWindowPos();
    d->AddRectFilled(p, ImVec2(p.x + width, p.y + h), C(8, 6, 5));
    d->AddLine(ImVec2(p.x, p.y + h - 1), ImVec2(p.x + width, p.y + h - 1), C(60, 40, 28));
    // The game's own icon from the player's dump when there is one (the port ships a neutral one).
    std::error_code icon_ec;
    const fs::path game_icon = g.game_dir / L"sce_sys" / L"icon0.png";
    const Texture icon = LoadTexture(!g.game_dir.empty() && fs::is_regular_file(game_icon, icon_ec)
                                         ? game_icon : g.paths.port / L"launcher" / L"dw8.png");
    float x = S(12);
    if (icon.srv) {
        d->AddImage(Tex(icon), ImVec2(p.x + x, p.y + S(7)), ImVec2(p.x + x + S(24), p.y + S(31)));
        x += S(32);
    }
    {
        FontScope f(g.font_medium, 18.0f);
        d->AddText(ImVec2(p.x + x, p.y + (h - ImGui::GetFontSize()) * 0.5f), kMuted, "DYNASTY WARRIORS 8  |  PC PORT LAUNCHER");
    }
    const float bw = S(46);
    g.button_area = bw * 3;
    auto button = [&](int kind, float bx) {
        ImGui::SetCursorScreenPos(ImVec2(p.x + bx, p.y));
        ImGui::PushID(kind);
        const bool clicked = ImGui::InvisibleButton("wb", ImVec2(bw, h - 1));
        const bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        if (hovered) d->AddRectFilled(a, b, kind == 2 ? kCrimson : C(255, 255, 255, 24));
        const ImVec2 c{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
        const float r = S(5);
        if (kind == 0) d->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), kText, S(1.2f));
        else if (kind == 1) d->AddRect(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), kText, 0, 0, S(1.2f));
        else {
            d->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), kText, S(1.2f));
            d->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x - r, c.y + r), kText, S(1.2f));
        }
        return clicked;
    };
    if (button(0, width - bw * 3)) ShowWindow(g.hwnd, SW_MINIMIZE);
    if (button(1, width - bw * 2)) ShowWindow(g.hwnd, IsZoomed(g.hwnd) ? SW_RESTORE : SW_MAXIMIZE);
    if (button(2, width - bw)) PostMessageW(g.hwnd, WM_CLOSE, 0, 0);
    g.drag = RECT{0, 0, LONG(width - g.button_area), LONG(h)};
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
}

void Hero(float width) {
    const float h = S(150);
    const ImVec2 a = ImGui::GetCursorScreenPos(), b{a.x + width, a.y + h};
    ImDrawList* d = ImGui::GetWindowDrawList();
    // The game's own artwork from the user's dump (sce_sys/pic1.png), never shipped with the port.
    Texture art;
    if (!g.game_dir.empty()) art = LoadTexture(g.game_dir / L"sce_sys" / L"pic1.png");
    if (art.srv) DrawCover(d, art, a, b, C(255, 255, 255, 235));
    else d->AddRectFilledMultiColor(a, b, C(90, 18, 14), C(30, 10, 8), C(14, 8, 6), C(60, 14, 10));
    d->AddRectFilledMultiColor(a, ImVec2(a.x + width * 0.75f, b.y), C(8, 5, 4, 235), C(8, 5, 4, 0), C(8, 5, 4, 0), C(8, 5, 4, 235));
    d->AddRectFilledMultiColor(ImVec2(a.x, b.y - h * 0.45f), b, C(13, 10, 9, 0), C(13, 10, 9, 0), C(13, 10, 9, 255), C(13, 10, 9, 255));
    {
        FontScope f(g.font_bold, 52.0f);
        const ImVec2 t{a.x + S(32), a.y + S(26)};
        d->AddText(ImVec2(t.x + S(2), t.y + S(2)), C(0, 0, 0, 200), "DYNASTY WARRIORS 8");
        d->AddText(t, kGold, "DYNASTY WARRIORS 8");
    }
    {
        FontScope f(g.font_medium, 22.0f);
        d->AddText(ImVec2(a.x + S(34), a.y + S(86)), kText, "Xtreme Legends Complete Edition");
    }
    {
        FontScope f(g.font_text, 14.0f);
        d->AddText(ImVec2(a.x + S(35), a.y + S(114)), kMuted, "Native PC port of the PS4 version (CUSA00365)");
    }
    d->AddRectFilled(ImVec2(a.x, b.y - S(3)), ImVec2(b.x, b.y), kCrimson);
    d->AddRectFilled(ImVec2(a.x, b.y - S(3)), ImVec2(a.x + width * 0.22f, b.y), kGold);
    ImGui::Dummy(ImVec2(width, h));
}

void Frame() {
    if (g.running_checked < 0 || ImGui::GetTime() - g.running_checked > 1.0) {
        g.running_checked = ImGui::GetTime();
        g.running = g.game_ours || ProcessRunning(L"DynastyWarriors8.exe");
        JoinWorker();
    }
    RefreshChecks();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("launcher", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    const float width = ImGui::GetWindowSize().x;
    TitleBar(width);
    Hero(width);

    const float menu_w = S(232);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kPanel);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, S(10)));
    ImGui::BeginChild("menu", ImVec2(menu_w, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    for (int i = 0; i < PageCount; ++i) {
        if (MenuEntry(i, kPageNames[i], g.page == i, menu_w)) {
            g.page = i;
            g.capture_action = -1;
            SaveLauncher();
        }
    }
    {
        const float y = ImGui::GetWindowHeight() - S(64);
        if (ImGui::GetCursorPosY() < y) ImGui::SetCursorPosY(y);
        ImGui::SetCursorPosX(S(18));
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const ImU32 dot = g.running ? kOk : g.busy ? kWarn : C(90, 80, 72);
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + S(5), p.y + ImGui::GetTextLineHeight() * 0.5f), S(4.5f), dot, 12);
        ImGui::SetCursorPosX(S(32));
        TextColored(kMuted, g.running ? "Game running" : g.busy ? "Preparing..." : "Game not running");
        ImGui::SetCursorPosX(S(18));
        FontScope f(g.font_text, 13.0f);
        TextColored(C(110, 100, 90), std::string("dw8port launcher ") + kVersion);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SameLine(0, 0);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kBg);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(S(26), S(18)));
    ImGui::BeginChild("content", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
    switch (g.page) {
    case PagePlay: PlayPage(); break;
    case PageFolder: FolderPage(); break;
    case PageSettings: SettingsPage(); break;
    case PageControllers: ControllersPage(); break;
    case PageKeyboard: KeyboardPage(); break;
    case PageMods: ModsPage(); break;
    case PageSaves: SavesPage(); break;
    default: AchievementsPage(); break;
    }
    // Dialogs of the whole window.
    if (g.confirm_stop) ImGui::OpenPopup("stop");
    if (ImGui::BeginPopupModal("stop", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        TextColored(kText, "Stop the game now? Progress since the last save is lost.");
        if (PrimaryButton("Stop the game", ImVec2(S(160), 0), true, 18.0f)) {
            StopGame();
            g.confirm_stop = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            g.confirm_stop = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (g.dlss_dialog) ImGui::OpenPopup("dlss_install");
    ImGui::SetNextWindowSize(ImVec2(S(640), 0));
    if (ImGui::BeginPopupModal("dlss_install", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        {
            FontScope f(g.font_medium, 20.0f);
            TextColored(kGold, "Install NVIDIA DLSS");
        }
        Wrapped(kText,
                "DLSS is NVIDIA software. It is not part of this port and is not shipped with it. The launcher "
                "downloads nvngx_dlss.dll (59 MB) directly from NVIDIA's official DLSS repository (github.com/NVIDIA/DLSS, release " +
                std::string(kDlssRelease) +
                ") into the game's folder, and keeps each file only if it matches NVIDIA's published file "
                "(SHA-256).");
        Wrapped(kMuted,
                "These files are licensed to you by NVIDIA Corporation under the NVIDIA RTX SDKs License, not under "
                "this port's license. This project is not affiliated with or endorsed by NVIDIA. Needs a GeForce RTX "
                "graphics card; other cards use FSR 3.1. The port uses DLSS as DLAA (anti-aliasing at native resolution).");
        if (Button("Read NVIDIA's license")) OpenInShell(fs::path(Widen(kDlssLicenseUrl)));
        ImGui::SameLine();
        if (Button("Open NVIDIA's repository")) OpenInShell(fs::path(Widen(kDlssRepoUrl)));
        ImGui::Dummy(ImVec2(0, S(6)));
        ImGui::Checkbox("I have read NVIDIA's license and accept it for these files", &g.dlss_accept);
        ImGui::Dummy(ImVec2(0, S(6)));
        if (PrimaryButton("Download from NVIDIA", ImVec2(S(220), 0), g.dlss_accept && !g.dlss_busy && !g.running, 18.0f)) {
            InstallDlss(g.dlss_fg);
            g.dlss_dialog = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            g.dlss_dialog = false;
            ImGui::CloseCurrentPopup();
        }
        if (g.running) Wrapped(kWarn, "Close the game first: it keeps the DLSS files open.");
        ImGui::EndPopup();
    }
    if (g.hd_dialog) ImGui::OpenPopup("hd_build");
    ImGui::SetNextWindowSize(ImVec2(S(680), 0));
    if (ImGui::BeginPopupModal("hd_build", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        {
            FontScope f(g.font_medium, 20.0f);
            TextColored(kGold, "Build HD textures");
        }
        Wrapped(kText,
                "Makes the menus, the HUD, the title banners and the text sharper on high-resolution screens. "
                "The launcher reads those textures from your own game files, enlarges them 2x or 4x on this PC "
                "with an AI upscaler and saves them in your data folder. No upscaled picture comes with the "
                "port, and nothing is uploaded.");
        Wrapped(kText,
                "For that it downloads the upscaler once (41 MB), each file kept only if it matches the pinned "
                "one (SHA-256):");
        Wrapped(kMuted,
                "- ncnn 1.0.20261020 (7 MB): Tencent's neural-network runtime, BSD 3-Clause license, the official "
                "package from pypi.org. Runs on NVIDIA, AMD and Intel graphics cards (Vulkan).\n"
                "- 4x-UltraSharp (34 MB): the upscaling model by Kim2091, from the author's own repository on "
                "huggingface.co. License: CC BY-NC-SA 4.0 (credit the author, non-commercial use only, share "
                "alike). It is licensed to you by its author, not under this port's license, and this project "
                "is not affiliated with the author.");
        if (Button("Read the model's license")) OpenInShell(fs::path(Widen(kHdModelLicenseUrl)));
        ImGui::SameLine();
        if (Button("Open the model's page")) OpenInShell(fs::path(Widen(kHdModelUrl)));
        ImGui::SameLine();
        if (Button("Open ncnn on PyPI")) OpenInShell(fs::path(Widen(kHdNcnnUrl)));
        ImGui::Dummy(ImVec2(0, S(4)));
        const bool have = g.hd_have_status;
        const std::uint64_t need = g.hd_need, disk = g.hd_disk_need, free_bytes = g.hd_disk_free;
        int left = 0;
        if (have) {
            std::string plan = "To make:";
            for (int n = 0; n < kHdLevels; ++n) {
                const int todo = g.hd_total[n] - g.hd_done[n];
                left += todo;
                plan += std::string(n ? ";  " : "  ") + kHdLevelNames[n] + ": " + std::to_string(todo) +
                        (g.hd_done[n] ? " (" + std::to_string(g.hd_done[n].load()) + " made already)" : "");
            }
            Wrapped(kText, left ? plan : std::string("Everything is built already."));
            if (left)
                Wrapped(disk + (64u << 20) > free_bytes ? kBad : kText,
                        "Disk space: " + FormatBytes(disk) + " needed in the data folder, " + FormatBytes(free_bytes) + " free.");
        } else {
            std::string problem;
            {
                std::lock_guard<std::mutex> lock(g.hd_mutex);
                problem = g.hd_status_error;
            }
            if (g.hd_status_busy) Wrapped(kMuted, "Checking what is there...");
            else if (!g.python.ok) Wrapped(kBad, "Python was not found (" + g.python.shown + ").");
            else Wrapped(kBad, "Cannot build: " + (problem.empty() ? std::string("the build tool did not answer") : problem) + ".");
        }
        Wrapped(kMuted,
                "Time: about 8 minutes for everything on a GeForce RTX 4090 (measured; menus and HUD take 7 of them). "
                "Mid-range cards take a few times longer, integrated graphics can take hours. The time "
                "left is measured on your card and shown as soon as the build starts. The order is menus and HUD, "
                "then banners, then text; each finished level is used at the game's next start. Cancel keeps "
                "what is finished and the next build goes on from there.");
        const bool need_accept = !have || need > 0;
        if (need_accept) {
            ImGui::Dummy(ImVec2(0, S(4)));
            ImGui::Checkbox("I have read the model's license (CC BY-NC-SA 4.0, non-commercial) and accept it for this download",
                            &g.hd_accept);
        }
        ImGui::Dummy(ImVec2(0, S(6)));
        const bool can = have && left > 0 && (!need_accept || g.hd_accept) && !g.hd_busy && !g.running &&
                         disk + (64u << 20) <= free_bytes;
        if (PrimaryButton(need > 0 || !have ? "Download and build" : "Build", ImVec2(S(220), 0), can, 18.0f)) {
            BuildHd();
            g.hd_dialog = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(have && left == 0 ? "Close" : "Cancel")) {
            g.hd_dialog = false;
            ImGui::CloseCurrentPopup();
        }
        if (g.running) Wrapped(kWarn, "Close the game first: the build uses the graphics card.");
        ImGui::EndPopup();
    }
    if (g.want_close) ImGui::OpenPopup("close");
    if (ImGui::BeginPopupModal("close", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        TextColored(kText, "The game is still starting. Close the launcher anyway? (The game keeps running.)");
        if (PrimaryButton("Close", ImVec2(S(120), 0), true, 18.0f)) {
            g.want_close = false;
            ImGui::CloseCurrentPopup();
            PostQuitMessage(0);
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            g.want_close = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::End();
}

// ---------------------------------------------------------------------------------------------
// Fonts and style

const void* Resource(int id, DWORD& size) {
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10));  // RT_RCDATA
    if (!res) return nullptr;
    HGLOBAL data = LoadResource(nullptr, res);
    size = SizeofResource(nullptr, res);
    return data ? LockResource(data) : nullptr;
}

void SetupStyle() {
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;
    DWORD size = 0;
    std::string segoe;
    if (ReadText(L"C:\\Windows\\Fonts\\segoeui.ttf", segoe) && !segoe.empty()) {
        static std::string keep;
        keep = std::move(segoe);
        g.font_text = io.Fonts->AddFontFromMemoryTTF(keep.data(), int(keep.size()), 16.0f, &cfg);
    }
    if (const void* text = Resource(kFontText, size)) {
        ImFontConfig merge = cfg;
        if (g.font_text) merge.MergeMode = true;  // DejaVu fills the glyphs Segoe UI lacks
        ImFont* f = io.Fonts->AddFontFromMemoryTTF(const_cast<void*>(text), int(size), 16.0f, &merge);
        if (!g.font_text) g.font_text = f;
    }
    if (const void* medium = Resource(kFontMedium, size))
        g.font_medium = io.Fonts->AddFontFromMemoryTTF(const_cast<void*>(medium), int(size), 20.0f, &cfg);
    if (const void* bold = Resource(kFontBold, size))
        g.font_bold = io.Fonts->AddFontFromMemoryTTF(const_cast<void*>(bold), int(size), 28.0f, &cfg);
    if (!g.font_text) g.font_text = io.Fonts->AddFontDefault();
    if (!g.font_medium) g.font_medium = g.font_text;
    if (!g.font_bold) g.font_bold = g.font_medium;
    io.FontDefault = g.font_text;

    ImGuiStyle& st = ImGui::GetStyle();
    st = ImGuiStyle();
    ImGui::StyleColorsDark(&st);
    st.FontSizeBase = 16.0f;
    st.WindowRounding = 0;
    st.ChildRounding = 6;
    st.FrameRounding = 5;
    st.PopupRounding = 6;
    st.GrabRounding = 4;
    st.ScrollbarRounding = 6;
    st.FramePadding = ImVec2(10, 6);
    st.ItemSpacing = ImVec2(10, 8);
    st.CellPadding = ImVec2(6, 5);
    st.ScrollbarSize = 12;
    st.WindowBorderSize = 0;
    st.PopupBorderSize = 1;
    st.ChildBorderSize = 1;
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = V(kText);
    c[ImGuiCol_TextDisabled] = V(C(120, 110, 100));
    c[ImGuiCol_WindowBg] = V(kBg);
    c[ImGuiCol_ChildBg] = V(C(0, 0, 0, 0));
    c[ImGuiCol_PopupBg] = V(C(30, 23, 20, 250));
    c[ImGuiCol_Border] = V(kCardLine);
    c[ImGuiCol_FrameBg] = V(C(44, 34, 29));
    c[ImGuiCol_FrameBgHovered] = V(C(62, 47, 39));
    c[ImGuiCol_FrameBgActive] = V(C(78, 58, 46));
    c[ImGuiCol_Button] = V(C(52, 40, 34));
    c[ImGuiCol_ButtonHovered] = V(C(78, 58, 46));
    c[ImGuiCol_ButtonActive] = V(kCrimsonDark);
    c[ImGuiCol_Header] = V(C(120, 28, 22, 160));
    c[ImGuiCol_HeaderHovered] = V(C(150, 34, 26, 200));
    c[ImGuiCol_HeaderActive] = V(kCrimson);
    c[ImGuiCol_CheckMark] = V(kGold);
    c[ImGuiCol_SliderGrab] = V(kGold);
    c[ImGuiCol_SliderGrabActive] = V(C(240, 205, 120));
    c[ImGuiCol_Separator] = V(kCardLine);
    c[ImGuiCol_ScrollbarBg] = V(C(0, 0, 0, 0));
    c[ImGuiCol_ScrollbarGrab] = V(C(70, 56, 48));
    c[ImGuiCol_ScrollbarGrabHovered] = V(C(96, 76, 64));
    c[ImGuiCol_TableHeaderBg] = V(C(40, 31, 27));
    c[ImGuiCol_TableRowBg] = V(C(0, 0, 0, 0));
    c[ImGuiCol_TableRowBgAlt] = V(C(255, 255, 255, 8));
    c[ImGuiCol_TableBorderLight] = V(kCardLine);
    c[ImGuiCol_ModalWindowDimBg] = V(C(0, 0, 0, 150));
    c[ImGuiCol_NavCursor] = V(kGold);
    st.ScaleAllSizes(g.scale);
    st.FontScaleDpi = g.scale;
}

// ---------------------------------------------------------------------------------------------
// Direct3D 11 and the window

void CreateRenderTarget() {
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(g_swap->GetBuffer(0, IID_PPV_ARGS(&back)))) {
        g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
}

void CleanupRenderTarget() {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
}

bool CreateDevice(HWND hwnd) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL level;
    if (!hwnd) {
        for (D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP})
            if (SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &g_device, &level, &g_context)))
                return true;
        return false;
    }
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                               &sd, &g_swap, &g_device, &level, &g_context);
    if (FAILED(hr))
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd,
                                           &g_swap, &g_device, &level, &g_context);
    if (FAILED(hr)) return false;
    CreateRenderTarget();
    return true;
}

void CleanupDevice() {
    CleanupRenderTarget();
    if (g_swap) g_swap->Release();
    if (g_context) g_context->Release();
    if (g_device) g_device->Release();
    g_swap = nullptr;
    g_context = nullptr;
    g_device = nullptr;
}

bool CaptureInput(UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g.capture_action < 0) return false;
    auto in_cancel = [&] {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const ImVec4& r = g.capture_cancel;
        return pt.x >= r.x && pt.x <= r.z && pt.y >= r.y && pt.y <= r.w;
    };
    switch (msg) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        const unsigned scan = (lparam >> 16) & 0xFF;
        const bool extended = (lparam >> 24) & 1;
        if (lparam & (1 << 30)) return true;  // auto-repeat
        if (scan == 0x01 && !extended) {
            g.capture_action = -1;
            return true;
        }
        const std::string name = ScanName(scan, extended);
        if (name == "Insert" || name.empty()) return true;
        BindCaptured(name);
        return true;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP:
    case WM_CHAR:
    case WM_SYSCHAR:
        return true;
    case WM_LBUTTONDOWN:
        if (in_cancel()) return false;
        BindCaptured("Mouse Left");
        return true;
    case WM_RBUTTONDOWN: BindCaptured("Mouse Right"); return true;
    case WM_MBUTTONDOWN: BindCaptured("Mouse Middle"); return true;
    case WM_XBUTTONDOWN: BindCaptured(GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? "Mouse 4" : "Mouse 5"); return true;
    case WM_MOUSEWHEEL: BindCaptured(GET_WHEEL_DELTA_WPARAM(wparam) > 0 ? "Wheel Up" : "Wheel Down"); return true;
    default: return false;
    }
}

LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (CaptureInput(msg, wparam, lparam)) return 0;
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam)) return true;
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wparam) {
            // The client area is the whole window (own title bar); when maximized, Windows puts
            // the frame outside the screen: keep the content inside it.
            if (IsZoomed(hwnd)) {
                auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
                const int frame = GetSystemMetrics(SM_CXFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
                p->rgrc[0].left += frame;
                p->rgrc[0].right -= frame;
                p->rgrc[0].top += frame;
                p->rgrc[0].bottom -= frame;
            }
            return 0;
        }
        break;
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(hwnd, &pt);
        RECT rc;
        GetClientRect(hwnd, &rc);
        const int border = int(S(6));
        if (!IsZoomed(hwnd)) {
            const bool left = pt.x < border, right = pt.x >= rc.right - border, top = pt.y < border, bottom = pt.y >= rc.bottom - border;
            if (top && left) return HTTOPLEFT;
            if (top && right) return HTTOPRIGHT;
            if (bottom && left) return HTBOTTOMLEFT;
            if (bottom && right) return HTBOTTOMRIGHT;
            if (left) return HTLEFT;
            if (right) return HTRIGHT;
            if (top) return HTTOP;
            if (bottom) return HTBOTTOM;
        }
        if (PtInRect(&g.drag, pt) && g.capture_action < 0) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        info->ptMinTrackSize.x = LONG(S(1040));
        info->ptMinTrackSize.y = LONG(S(680));
        return 0;
    }
    case WM_SIZE:
        if (g_device && g_swap && wparam != SIZE_MINIMIZED) {
            CleanupRenderTarget();
            g_swap->ResizeBuffers(0, LOWORD(lparam), HIWORD(lparam), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
        }
        return 0;
    case WM_DPICHANGED: {
        g.scale = float(HIWORD(wparam)) / 96.0f;
        SetupStyle();
        const RECT* r = reinterpret_cast<RECT*>(lparam);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wparam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_CLOSE:
        if (g.busy && !g.game_ours && wparam == 0) {
            g.want_close = true;
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void LoadState() {
    g.paths = FindPaths();
    g.launcher_ini.Load(g.paths.LauncherIni());
    g.launcher_ini.path = g.paths.LauncherIni();
    g.ls.Load(g.launcher_ini);
    g.page = std::clamp(g.ls.page, 0, int(PageCount) - 1);
    std::snprintf(g.extra_env_buf, sizeof(g.extra_env_buf), "%s", g.ls.extra_env.c_str());
    ReloadGameIni(true);
    g_input.Load(g.paths.InputIni());
}

bool SavePng(ID3D11Texture2D* texture, UINT w, UINT h, const fs::path& path) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    g_context->CopyResource(staging, texture);
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(g_context->Map(staging, 0, D3D11_MAP_READ, 0, &map))) {
        staging->Release();
        return false;
    }
    std::vector<BYTE> pixels(size_t(w) * h * 4);
    for (UINT y = 0; y < h; ++y) {
        const BYTE* row = static_cast<const BYTE*>(map.pData) + size_t(y) * map.RowPitch;
        for (UINT x = 0; x < w; ++x) {
            BYTE* o = &pixels[(size_t(y) * w + x) * 4];
            o[0] = row[x * 4 + 0];  // B8G8R8A8 target, written as 32bppBGRA
            o[1] = row[x * 4 + 1];
            o[2] = row[x * 4 + 2];
            o[3] = 255;
        }
    }
    g_context->Unmap(staging, 0);
    staging->Release();
    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (SUCCEEDED(hr)) hr = frame->WritePixels(h, w * 4, UINT(pixels.size()), pixels.data());
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    return SUCCEEDED(hr);
}

int Screenshots(const fs::path& dir, int w, int h) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (!CreateDevice(nullptr)) return 1;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"DW8LauncherShot";
    RegisterClassExW(&wc);
    RECT rc{0, 0, w, h};
    g.hwnd = CreateWindowExW(0, wc.lpszClassName, L"shot", WS_POPUP, 0, 0, rc.right, rc.bottom, nullptr, nullptr, wc.hInstance, nullptr);
    ImGui::CreateContext();
    SetupStyle();
    ImGui_ImplWin32_Init(g.hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w);
    td.Height = UINT(h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* target = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    g_device->CreateTexture2D(&td, nullptr, &target);
    g_device->CreateRenderTargetView(target, nullptr, &rtv);
    int failures = 0;
    for (int page = 0; page < PageCount; ++page) {
        g.page = page;
        for (int frame = 0; frame < 6; ++frame) {
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::GetIO().DisplaySize = ImVec2(float(w), float(h));
            ImGui::GetIO().MousePos = ImVec2(-FLT_MAX, -FLT_MAX);
            ImGui::NewFrame();
            Frame();
            ImGui::Render();
            const float clear[4] = {0.05f, 0.04f, 0.035f, 1.0f};
            g_context->OMSetRenderTargets(1, &rtv, nullptr);
            g_context->ClearRenderTargetView(rtv, clear);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
        const fs::path file = dir / Widen("launcher_" + std::to_string(page + 1) + "_" + kPageFiles[page] + ".png");
        if (!SavePng(target, UINT(w), UINT(h), file)) ++failures;
    }
    rtv->Release();
    target->Release();
    ReleaseTextures();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDevice();
    DestroyWindow(g.hwnd);
    return failures;
}

int PlayHeadless(bool restarted, bool dry_run) {
    LoadState();
    const LaunchResult r = Launch(g.paths, g.ls, restarted, nullptr, dry_run);
    if (dry_run) return r.error == "dry run" ? 0 : 1;
    if (!r.process) {
        if (!restarted) MessageBoxW(nullptr, Widen("The game could not start:\n" + r.error).c_str(), L"Dynasty Warriors 8", MB_OK | MB_ICONERROR);
        return 1;
    }
    WaitForSingleObject(r.process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(r.process, &code);
    CloseHandle(r.process);
    return int(code);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    ImGui_ImplWin32_EnableDpiAwareness();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args(argv, argv + argc);
    LocalFree(argv);
    for (size_t k = 1; k < args.size(); ++k) {
        if (args[k] == L"--play") {
            bool restarted = false, dry_run = false;
            for (const auto& a : args) {
                restarted |= a == L"--restarted";
                dry_run |= a == L"--dry-run";  // tests: prepares everything, starts nothing (launcher.log)
            }
            return PlayHeadless(restarted, dry_run);
        }
        if (args[k] == L"--screenshot" && k + 1 < args.size()) {
            int w = 1280, h = 860;
            for (size_t j = k + 2; j + 1 < args.size(); ++j) {
                if (args[j] == L"--size") std::swscanf(args[j + 1].c_str(), L"%dx%d", &w, &h);
                if (args[j] == L"--scale") g.scale = float(_wtof(args[j + 1].c_str()));
            }
            g.readonly = true;
            LoadState();
            return Screenshots(args[k + 1], w, h);
        }
    }
    LoadState();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DW8Launcher";
    RegisterClassExW(&wc);
    const POINT origin{0, 0};
    g.scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY));
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int w = std::min(int(S(1280)), int(work.right - work.left)), h = std::min(int(S(860)), int(work.bottom - work.top));
    g.hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"Dynasty Warriors 8 - Launcher",
                             WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_CAPTION,
                             work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2, w, h,
                             nullptr, nullptr, instance, nullptr);
    const MARGINS shadow{0, 0, 0, 1};
    DwmExtendFrameIntoClientArea(g.hwnd, &shadow);
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(g.hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    SetWindowPos(g.hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    if (!CreateDevice(g.hwnd)) {
        MessageBoxW(nullptr, L"Direct3D 11 is not available.", L"Dynasty Warriors 8", MB_OK | MB_ICONERROR);
        return 1;
    }
    ShowWindow(g.hwnd, SW_SHOWDEFAULT);
    UpdateWindow(g.hwnd);
    ImGui::CreateContext();
    SetupStyle();
    ImGui_ImplWin32_Init(g.hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    bool done = false;
    while (!done) {
        // Idle when the window is in the background: wait for input instead of drawing at the
        // display rate.
        if (GetForegroundWindow() != g.hwnd && !g.busy) MsgWaitForMultipleObjects(0, nullptr, FALSE, 250, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        if (IsIconic(g.hwnd)) {
            Sleep(50);
            continue;
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        Frame();
        ImGui::Render();
        const float clear[4] = {0.05f, 0.04f, 0.035f, 1.0f};
        g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_context->ClearRenderTargetView(g_rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swap->Present(1, 0);
    }
    // The game keeps running when the launcher closes (it is not a child that dies with it).
    if (g.worker.joinable()) g.worker.detach();
    ReleaseTextures();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDevice();
    if (g.hwnd && IsWindow(g.hwnd)) DestroyWindow(g.hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    CoUninitialize();
    return 0;
}
