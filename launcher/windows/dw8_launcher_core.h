// SPDX-License-Identifier: GPL-2.0-or-later
// DW8 launcher (Windows): everything that is not drawing. Paths of the port, the data folder
// and the game; the settings files (dw8port.ini: the in-game menu's, input.ini: controls,
// launcher.ini: this launcher's); a small JSON reader; child processes; and the launch itself,
// which does what work/boot.sh does (environment, game patch file, shader prebuild, the mods
// overlay of tools/dw8_mods.py), so `DW8Launcher.exe --play` and boot.sh start the same game.
// Layout modelled on OCTR's launcher (launcher/windows/launcher.cpp, GPL-2.0-or-later).
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace dw8l {

// ---- text and files --------------------------------------------------------------------------
std::wstring Widen(const std::string& s);
std::string Narrow(const std::wstring& w);
std::string PathText(const fs::path& p);
fs::path TextPath(const std::string& s);
std::string Trim(std::string s);
std::string Lower(std::string s);
bool ReadText(const fs::path& p, std::string& out);
bool WriteFileAtomic(const fs::path& p, const std::string& text);
std::string FormatBytes(std::uintmax_t bytes);
std::string FormatTime(std::time_t t);      // local "2026-11-06 14:03"
std::time_t FileTimeOf(const fs::path& p);  // 0 when missing
std::uintmax_t TreeSize(const fs::path& p);

// ---- key=value files (dw8port.ini, input.ini, launcher.ini) ---------------------------------
// Keeps comments, order and unknown keys; Set rewrites a key in place or appends it.
struct IniFile {
    fs::path path;
    std::vector<std::string> lines;
    std::map<std::string, std::string> values;
    bool Load(const fs::path& p);
    std::string Get(const std::string& key, const std::string& fallback = "") const;
    int GetInt(const std::string& key, int fallback) const;
    bool Has(const std::string& key) const { return values.count(key) != 0; }
    void Set(const std::string& key, const std::string& value);
    bool Save(const std::string& header) const;
};

// ---- JSON (manifests, mods.json, achievements.json) -----------------------------------------
struct Json {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<Json> a;
    std::vector<std::pair<std::string, Json>> o;
    const Json* Find(const std::string& key) const;
    std::string Str(const std::string& key, const std::string& fallback = "") const;
    bool IsNull() const { return type == Null; }
};
bool ParseJson(const std::string& text, Json& out, std::string* error = nullptr);
std::string JsonQuote(const std::string& s);

// ---- PS4 param.sfo ---------------------------------------------------------------------------
std::map<std::string, std::string> ReadSfo(const fs::path& p);

// ---- environment and processes --------------------------------------------------------------
struct NoCaseLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const { return _wcsicmp(a.c_str(), b.c_str()) < 0; }
};
using EnvMap = std::map<std::wstring, std::wstring, NoCaseLess>;
EnvMap CurrentEnvironment();
std::wstring EnvGet(const EnvMap& env, const wchar_t* name, const std::wstring& fallback = L"");
std::wstring QuoteArg(const std::wstring& arg);
std::wstring CommandLine(const std::vector<std::wstring>& args);
using LineSink = std::function<void(const std::string&)>;
// Runs a console program without a window, its output line by line to `sink`. Returns the exit
// code, or -1 when it could not be started.
int RunCapture(const std::vector<std::wstring>& args, const fs::path& cwd, const EnvMap& env,
               const LineSink& sink, std::string* error = nullptr);
bool ProcessRunning(const wchar_t* image_name);
void OpenInShell(const fs::path& target);

// ---- the port's folders ----------------------------------------------------------------------
struct Paths {
    fs::path exe;        // this launcher
    fs::path port;       // dw8_pc (tools/, shaders/, out/DynastyWarriors8.exe)
    fs::path data;       // work: out/ (converted game, patch files), user/ (saves), dw8port.ini
    fs::path game_exe;   // DynastyWarriors8.exe
    fs::path DefaultGame() const;
    fs::path Ini() const { return data / L"dw8port.ini"; }
    fs::path InputIni() const { return data / L"input.ini"; }
    fs::path LauncherIni() const { return data / L"launcher.ini"; }
    fs::path User() const { return data / L"user"; }
    fs::path Mods() const { return User() / L"mods"; }
    fs::path ModsConfig() const { return User() / L"mods.json"; }
    fs::path ModsBuild() const { return data / L"out" / L"linkdata_mods"; }
    fs::path Dlc() const { return User() / L"dlc"; }  // imported outfits (tools/dw8_dlc.py)
    fs::path SaveData() const { return User() / L"savedata"; }
    // The layout of src/runtime_savebackup.c and tools/dw8_save_backup.py (extras agent).
    fs::path SaveBackups() const { return User() / L"savedata_backups"; }
    fs::path Achievements() const { return User() / L"achievements.json"; }
    fs::path RunLog() const { return data / L"run.log"; }
};
Paths FindPaths();

// ---- checks ----------------------------------------------------------------------------------
struct Check {
    std::string label, detail;
    bool ok = false;
    bool optional = false;  // a warning, not a blocker
};
struct GameInfo {
    std::string title, version, title_id;
    std::vector<Check> checks;
    bool ok = false;
};
GameInfo CheckGame(const fs::path& game);
struct PythonInfo {
    std::vector<std::wstring> command;  // python.exe [+ -3 for py.exe]
    std::string shown;                  // for the UI
    bool ok = false;
};
PythonInfo FindPython(const std::string& configured);
fs::path FindDllDir(const Paths& paths, const std::string& configured);

// ---- launcher settings (launcher.ini) --------------------------------------------------------
struct LauncherSettings {
    std::string game_dir, python, dll_dir, extra_env;
    std::string steam_dir;          // the Steam game the DLC outfits come from (empty: found by itself)
    bool dlc = true;                // DW8_DLC_DIR: use the imported outfits
    std::string weapon_affinity = "normal";  // normal | neutral | flinch (tools/dw8_patches.py affinity=)
    std::string physics120 = "0";   // DW8_PHYSICS120: 0 | 1 | hz
    bool shader_prebuild = true;    // UC_SHADER_RECIPE (boot.sh: on when shaders/recipe.zip exists)
    bool frame_stats = true;        // UC_FRAME_STATS=1 (boot.sh sets it)
    bool shared_buffers = true;     // off: UC_SHARED_BUFFERS=0 (the fire fix, on by default)
    bool close_on_play = false;
    int page = 0;
    void Load(const IniFile& ini);
    void Store(IniFile& ini) const;
};

// ---- save backups ----------------------------------------------------------------------------
struct SaveSlot {
    fs::path dir;
    std::string user, name, title, subtitle, detail, modified;
    std::uintmax_t bytes = 0;
    fs::path icon;
};
std::vector<SaveSlot> ListSaves(const Paths& paths);
// <user>/savedata_backups/<YYYYMMDD-HHMMSS>[-n][-before-restore]/savedata + manifest.txt: the
// game makes one at each start with save_backups=N (dw8port.ini), this launcher on request.
struct SaveBackup {
    fs::path dir;
    std::string name, created, label;
    std::uintmax_t bytes = 0;
    bool at_start = false;        // made by the game at a start (no launcher label file)
    bool before_restore = false;  // the saves a restore replaced (never pruned)
};
std::vector<SaveBackup> ListBackups(const Paths& paths);
bool BackupSaves(const Paths& paths, const std::string& label, std::string& message, const char* suffix = "");
bool RestoreBackup(const Paths& paths, const SaveBackup& backup, std::string& message);
bool DeleteBackup(const SaveBackup& backup, std::string& message);

// ---- the launch (boot.sh) --------------------------------------------------------------------
struct LaunchResult {
    HANDLE process = nullptr;
    DWORD pid = 0;
    std::string error;
};
// Prepares and starts the game; progress goes to `log`. `restarted`: the in-game restart (waits
// for the previous game process to end first, as boot.sh --restarted). `dry_run`: everything but
// starting the game; the command line and the environment it would get go to the log.
LaunchResult Launch(const Paths& paths, const LauncherSettings& settings, bool restarted, const LineSink& log,
                    bool dry_run = false);

// ---- NVIDIA DLSS runtime (downloaded from NVIDIA on request, never shipped) -------------------
// The port ships no NVIDIA runtime. After the player accepts NVIDIA's license, the launcher
// fetches the DLLs from NVIDIA's own DLSS repository (github.com/NVIDIA/DLSS, a pinned release)
// and keeps them only when their SHA-256 matches the published files.
struct DlssFile {
    const wchar_t* name;
    const char* sha256;
    std::uint64_t bytes;
    bool frame_generation;  // nvngx_dlssg.dll: only with the Frame Generation choice
};
extern const char* const kDlssRelease;      // NVIDIA's release tag, e.g. "v310.9.16"
extern const char* const kDlssLicenseUrl;   // NVIDIA's license for that release
extern const char* const kDlssRepoUrl;
const std::vector<DlssFile>& DlssFiles();
std::wstring DlssUrl(const DlssFile& file);
// The download itself: tools/dw8_dlss.py, run by the launcher (InstallDlss).

} // namespace dw8l
