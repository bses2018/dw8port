// SPDX-License-Identifier: GPL-2.0-or-later
// DW8 launcher: files, processes and the launch (see dw8_launcher_core.h).
#include "dw8_launcher_core.h"

#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

namespace dw8l {

// ============================================================================================
// Text and files

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string PathText(const fs::path& p) { return Narrow(p.wstring()); }
fs::path TextPath(const std::string& s) { return fs::path(Widen(s)); }

std::string Trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

std::string Lower(std::string s) {
    for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ReadText(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

bool WriteFileAtomic(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    fs::path tmp = p;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << text;
        if (!f) return false;
    }
    return MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

std::string FormatBytes(std::uintmax_t bytes) {
    char buf[64];
    if (bytes >= (1ull << 30)) std::snprintf(buf, sizeof(buf), "%.2f GB", double(bytes) / double(1ull << 30));
    else if (bytes >= (1ull << 20)) std::snprintf(buf, sizeof(buf), "%.1f MB", double(bytes) / double(1ull << 20));
    else if (bytes >= 1024) std::snprintf(buf, sizeof(buf), "%.0f KB", double(bytes) / 1024.0);
    else std::snprintf(buf, sizeof(buf), "%llu bytes", static_cast<unsigned long long>(bytes));
    return buf;
}

std::string FormatTime(std::time_t t) {
    if (t <= 0) return "-";
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
    return buf;
}

std::time_t FileTimeOf(const fs::path& p) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &data)) return 0;
    ULARGE_INTEGER u;
    u.LowPart = data.ftLastWriteTime.dwLowDateTime;
    u.HighPart = data.ftLastWriteTime.dwHighDateTime;
    return std::time_t((u.QuadPart - 116444736000000000ull) / 10000000ull);
}

std::uintmax_t TreeSize(const fs::path& p) {
    std::error_code ec;
    if (fs::is_regular_file(p, ec)) return fs::file_size(p, ec);
    std::uintmax_t total = 0;
    for (fs::recursive_directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) total += it->file_size(ec);
    }
    return total;
}

// ============================================================================================
// key=value files

bool IniFile::Load(const fs::path& p) {
    path = p;
    lines.clear();
    values.clear();
    std::string text;
    if (!ReadText(p, text)) return false;
    std::stringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        const auto eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        values[Trim(line.substr(0, eq))] = Trim(line.substr(eq + 1));
    }
    return true;
}

std::string IniFile::Get(const std::string& key, const std::string& fallback) const {
    const auto it = values.find(key);
    return it == values.end() ? fallback : it->second;
}

int IniFile::GetInt(const std::string& key, int fallback) const {
    const auto it = values.find(key);
    if (it == values.end() || it->second.empty()) return fallback;
    char* end = nullptr;
    const long v = std::strtol(it->second.c_str(), &end, 0);
    return end == it->second.c_str() ? fallback : int(v);
}

void IniFile::Set(const std::string& key, const std::string& value) {
    values[key] = value;
    bool found = false;
    for (auto& line : lines) {
        const auto eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        if (Trim(line.substr(0, eq)) == key) {
            // Every copy of the key (the game reads the last one; boot.sh the last match too).
            line = key + "=" + value;
            found = true;
        }
    }
    if (!found) lines.push_back(key + "=" + value);
}

bool IniFile::Save(const std::string& header) const {
    std::string text;
    if (lines.empty() || (lines.front().empty() || lines.front()[0] != '#')) {
        if (!header.empty()) text += header + "\n";
    }
    for (const auto& line : lines) text += line + "\n";
    return WriteFileAtomic(path, text);
}

// ============================================================================================
// JSON

const Json* Json::Find(const std::string& key) const {
    if (type != Object) return nullptr;
    for (const auto& [k, v] : o)
        if (k == key) return &v;
    return nullptr;
}

std::string Json::Str(const std::string& key, const std::string& fallback) const {
    const Json* v = Find(key);
    if (!v) return fallback;
    if (v->type == String) return v->s;
    if (v->type == Number) {
        char buf[64];
        if (v->n == double(int64_t(v->n))) std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v->n));
        else std::snprintf(buf, sizeof(buf), "%g", v->n);
        return buf;
    }
    if (v->type == Bool) return v->b ? "true" : "false";
    return fallback;
}

namespace {
struct JsonParser {
    const std::string& t;
    size_t i = 0;
    std::string error;
    explicit JsonParser(const std::string& text) : t(text) {}
    void Ws() {
        while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' || t[i] == '\n')) ++i;
    }
    bool Fail(const char* what) {
        if (error.empty()) error = std::string(what) + " at offset " + std::to_string(i);
        return false;
    }
    static void Utf8(std::string& out, unsigned cp) {
        if (cp < 0x80) out += char(cp);
        else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
        else { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 0x3F)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
    }
    bool Hex4(unsigned& v) {
        if (i + 4 > t.size()) return false;
        v = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = t[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') v |= unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= unsigned(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool String(std::string& out) {
        if (i >= t.size() || t[i] != '"') return Fail("expected a string");
        ++i;
        while (i < t.size()) {
            const char c = t[i++];
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (i >= t.size()) break;
            const char e = t[i++];
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned cp = 0;
                if (!Hex4(cp)) return Fail("bad \\u escape");
                if (cp >= 0xD800 && cp < 0xDC00 && i + 6 <= t.size() && t[i] == '\\' && t[i + 1] == 'u') {
                    i += 2;
                    unsigned lo = 0;
                    if (!Hex4(lo)) return Fail("bad \\u escape");
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                Utf8(out, cp);
                break;
            }
            default: return Fail("bad escape");
            }
        }
        return Fail("unterminated string");
    }
    bool Value(Json& v, int depth) {
        if (depth > 64) return Fail("nested too deeply");
        Ws();
        if (i >= t.size()) return Fail("unexpected end");
        const char c = t[i];
        if (c == '{') {
            v.type = Json::Object;
            ++i;
            Ws();
            if (i < t.size() && t[i] == '}') { ++i; return true; }
            for (;;) {
                Ws();
                std::string key;
                if (!String(key)) return false;
                Ws();
                if (i >= t.size() || t[i] != ':') return Fail("expected ':'");
                ++i;
                Json item;
                if (!Value(item, depth + 1)) return false;
                v.o.emplace_back(std::move(key), std::move(item));
                Ws();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == '}') { ++i; return true; }
                return Fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            v.type = Json::Array;
            ++i;
            Ws();
            if (i < t.size() && t[i] == ']') { ++i; return true; }
            for (;;) {
                Json item;
                if (!Value(item, depth + 1)) return false;
                v.a.push_back(std::move(item));
                Ws();
                if (i < t.size() && t[i] == ',') { ++i; continue; }
                if (i < t.size() && t[i] == ']') { ++i; return true; }
                return Fail("expected ',' or ']'");
            }
        }
        if (c == '"') { v.type = Json::String; return String(v.s); }
        if (t.compare(i, 4, "true") == 0) { v.type = Json::Bool; v.b = true; i += 4; return true; }
        if (t.compare(i, 5, "false") == 0) { v.type = Json::Bool; v.b = false; i += 5; return true; }
        if (t.compare(i, 4, "null") == 0) { v.type = Json::Null; i += 4; return true; }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const char* start = t.c_str() + i;
            char* end = nullptr;
            v.type = Json::Number;
            v.n = std::strtod(start, &end);
            if (end == start) return Fail("bad number");
            i += size_t(end - start);
            return true;
        }
        return Fail("unexpected character");
    }
};
} // namespace

bool ParseJson(const std::string& text, Json& out, std::string* error) {
    JsonParser p(text);
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF)
        p.i = 3;  // UTF-8 BOM
    out = Json{};
    if (!p.Value(out, 0)) {
        if (error) *error = p.error;
        return false;
    }
    p.Ws();
    if (p.i != text.size()) {
        if (error) *error = "trailing characters at offset " + std::to_string(p.i);
        return false;
    }
    return true;
}

std::string JsonQuote(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", unsigned(c));
                out += buf;
            } else {
                out += c;
            }
        }
    }
    return out + "\"";
}

// ============================================================================================
// param.sfo

std::map<std::string, std::string> ReadSfo(const fs::path& p) {
    std::map<std::string, std::string> values;
    std::string d;
    if (!ReadText(p, d) || d.size() < 20 || d.compare(0, 4, std::string("\0PSF", 4)) != 0) return values;
    auto u32 = [&](size_t o) -> uint32_t {
        uint32_t v = 0;
        if (o + 4 <= d.size()) std::memcpy(&v, d.data() + o, 4);
        return v;
    };
    auto u16 = [&](size_t o) -> uint16_t {
        uint16_t v = 0;
        if (o + 2 <= d.size()) std::memcpy(&v, d.data() + o, 2);
        return v;
    };
    const uint32_t key_table = u32(8), data_table = u32(12), count = u32(16);
    for (uint32_t k = 0; k < count && k < 1024; ++k) {
        const size_t e = 20 + size_t(k) * 16;
        if (e + 16 > d.size()) break;
        const uint16_t key_off = u16(e), fmt = u16(e + 2);
        const uint32_t length = u32(e + 4), data_off = u32(e + 12);
        const size_t ks = size_t(key_table) + key_off;
        if (ks >= d.size()) continue;
        const std::string key(d.c_str() + ks);
        if (fmt == 0x0204 || fmt == 0x0004) {
            const size_t ds = size_t(data_table) + data_off;
            if (ds + length > d.size()) continue;
            std::string value(d.data() + ds, length);
            value = value.substr(0, value.find('\0'));
            values[key] = value;
        } else if (fmt == 0x0404) {
            values[key] = std::to_string(u32(size_t(data_table) + data_off));
        }
    }
    return values;
}

// ============================================================================================
// Environment and processes

EnvMap CurrentEnvironment() {
    EnvMap env;
    wchar_t* block = GetEnvironmentStringsW();
    if (!block) return env;
    for (const wchar_t* p = block; *p; p += std::wcslen(p) + 1) {
        const std::wstring entry(p);
        // "=C:=C:\dir" entries: the name starts with '='.
        const size_t eq = entry.find(L'=', 1);
        if (eq == std::wstring::npos) continue;
        env[entry.substr(0, eq)] = entry.substr(eq + 1);
    }
    FreeEnvironmentStringsW(block);
    return env;
}

std::wstring EnvGet(const EnvMap& env, const wchar_t* name, const std::wstring& fallback) {
    const auto it = env.find(name);
    return it == env.end() ? fallback : it->second;
}

namespace {
std::vector<wchar_t> EnvBlock(const EnvMap& env) {
    std::vector<wchar_t> block;
    for (const auto& [k, v] : env) {
        const std::wstring entry = k + L"=" + v;
        block.insert(block.end(), entry.begin(), entry.end());
        block.push_back(0);
    }
    block.push_back(0);
    if (block.size() == 1) block.push_back(0);
    return block;
}

HANDLE NulHandle(DWORD access) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    return CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
}

// CreateProcess with only `handles` inherited (not every inheritable handle of the launcher).
bool StartWithHandles(const std::wstring& exe, std::wstring line, const fs::path& cwd, const EnvMap& env,
                      HANDLE in, HANDLE out, HANDLE err, DWORD flags, PROCESS_INFORMATION& pi) {
    HANDLE list[3];
    DWORD n = 0;
    for (HANDLE h : {in, out, err}) {
        bool seen = false;
        for (DWORD k = 0; k < n; ++k) seen |= list[k] == h;
        if (h && h != INVALID_HANDLE_VALUE && !seen) list[n++] = h;
    }
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attrs, 1, 0, &size)) return false;
    if (n && !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, n * sizeof(HANDLE),
                                        nullptr, nullptr)) {
        DeleteProcThreadAttributeList(attrs);
        return false;
    }
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in;
    si.StartupInfo.hStdOutput = out;
    si.StartupInfo.hStdError = err;
    si.lpAttributeList = attrs;
    auto block = EnvBlock(env);
    const std::wstring dir = cwd.wstring();
    const BOOL ok = CreateProcessW(exe.empty() ? nullptr : exe.c_str(), line.data(), nullptr, nullptr, n ? TRUE : FALSE,
                                   flags | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                                   block.data(), dir.empty() ? nullptr : dir.c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    return ok != 0;
}
} // namespace

std::wstring QuoteArg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    for (size_t i = 0;; ++i) {
        size_t slashes = 0;
        while (i < arg.size() && arg[i] == L'\\') { ++i; ++slashes; }
        if (i == arg.size()) { out.append(slashes * 2, L'\\'); break; }
        if (arg[i] == L'"') { out.append(slashes * 2 + 1, L'\\'); out += L'"'; }
        else { out.append(slashes, L'\\'); out += arg[i]; }
    }
    return out + L"\"";
}

std::wstring CommandLine(const std::vector<std::wstring>& args) {
    std::wstring line;
    for (const auto& a : args) {
        if (!line.empty()) line += L' ';
        line += QuoteArg(a);
    }
    return line;
}

int RunCapture(const std::vector<std::wstring>& args, const fs::path& cwd, const EnvMap& env, const LineSink& sink,
               std::string* error) {
    if (args.empty()) return -1;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &sa, 0)) {
        if (error) *error = "CreatePipe failed";
        return -1;
    }
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = NulHandle(GENERIC_READ);
    EnvMap child = env;
    child[L"PYTHONIOENCODING"] = L"utf-8";
    child[L"PYTHONUNBUFFERED"] = L"1";
    PROCESS_INFORMATION pi{};
    const bool started = StartWithHandles(args[0], CommandLine(args), cwd, child, nul, write, write, CREATE_NO_WINDOW, pi);
    const DWORD start_error = GetLastError();
    CloseHandle(write);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(read);
        if (error) *error = "cannot start " + Narrow(args[0]) + " (error " + std::to_string(start_error) + ")";
        return -1;
    }
    std::string pending;
    char buf[4096];
    DWORD got = 0;
    while (::ReadFile(read, buf, sizeof(buf), &got, nullptr) && got) {
        pending.append(buf, got);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (sink) sink(line);
            pending.erase(0, nl + 1);
        }
    }
    if (!pending.empty() && sink) sink(pending);
    CloseHandle(read);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
}

bool ProcessRunning(const wchar_t* image_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
        if (_wcsicmp(e.szExeFile, image_name) == 0) { found = true; break; }
    }
    CloseHandle(snap);
    return found;
}

void OpenInShell(const fs::path& target) {
    ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// ============================================================================================
// Folders

Paths FindPaths() {
    Paths p;
    std::wstring buf(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
    buf.resize(n);
    p.exe = fs::path(buf);
    const fs::path dir = p.exe.parent_path();
    std::error_code ec;
    p.port = dir;
    if (const wchar_t* env = _wgetenv(L"DW8_PORT_DIR"); env && *env) {
        p.port = env;
    } else {
        fs::path d = dir;
        for (int depth = 0; depth < 4; ++depth) {
            if (fs::is_regular_file(d / L"tools" / L"dw8_patches.py", ec)) { p.port = d; break; }
            if (d == d.parent_path()) break;
            d = d.parent_path();
        }
    }
    if (const wchar_t* env = _wgetenv(L"DW8_DATA_DIR"); env && *env) p.data = env;
    // A development checkout next to its work folder (one the port already uses, not any "work").
    else if (fs::is_regular_file(p.port.parent_path() / L"work" / L"dw8port.ini", ec)) p.data = p.port.parent_path() / L"work";
    else p.data = p.port / L"data";
    for (const fs::path& c : {p.port / L"out" / L"DynastyWarriors8.exe", dir / L"DynastyWarriors8.exe",
                              p.port / L"bin" / L"DynastyWarriors8.exe"}) {
        if (fs::is_regular_file(c, ec)) { p.game_exe = c; break; }
    }
    if (p.game_exe.empty()) p.game_exe = p.port / L"out" / L"DynastyWarriors8.exe";
    return p;
}

fs::path Paths::DefaultGame() const {
    std::error_code ec;
    for (const fs::path& c : {data.parent_path() / L"CUSA00365", port.parent_path() / L"CUSA00365", data / L"CUSA00365"})
        if (fs::is_regular_file(c / L"eboot.bin", ec)) return c;
    return {};
}

GameInfo CheckGame(const fs::path& game) {
    GameInfo info;
    std::error_code ec;
    auto add = [&](std::string label, bool ok, std::string detail = {}, bool optional = false) {
        info.checks.push_back({std::move(label), std::move(detail), ok, optional});
    };
    if (game.empty() || !fs::is_directory(game, ec)) {
        add("Game folder", false, game.empty() ? "not chosen" : "not found");
        return info;
    }
    const bool eboot = fs::is_regular_file(game / L"eboot.bin", ec);
    add("eboot.bin", eboot, eboot ? FormatBytes(fs::file_size(game / L"eboot.bin", ec)) : "missing (a decrypted dump is needed)");
    const auto sfo = ReadSfo(game / L"sce_sys" / L"param.sfo");
    info.title_id = sfo.count("TITLE_ID") ? sfo.at("TITLE_ID") : "";
    info.title = sfo.count("TITLE") ? sfo.at("TITLE") : "";
    info.version = sfo.count("APP_VER") ? sfo.at("APP_VER") : (sfo.count("VERSION") ? sfo.at("VERSION") : "");
    if (sfo.empty()) add("sce_sys/param.sfo", false, "missing or unreadable");
    else add("Title " + (info.title_id.empty() ? std::string("?") : info.title_id), info.title_id == "CUSA00365",
             info.title_id == "CUSA00365" ? info.title + (info.version.empty() ? "" : "  (version " + info.version + ")")
                                          : "the port is made for CUSA00365 (DW8 XL Complete Edition)");
    bool archives = true;
    std::uintmax_t bytes = 0;
    std::string missing;
    for (const wchar_t* name : {L"LINKDATA", L"LINKDATA1", L"LINKDATA2", L"LINKDATA3"}) {
        const fs::path idx = game / (std::wstring(name) + L".IDX"), bin = game / (std::wstring(name) + L".BIN");
        if (fs::is_regular_file(idx, ec) && fs::is_regular_file(bin, ec)) {
            bytes += fs::file_size(bin, ec);
        } else {
            archives = false;
            missing += (missing.empty() ? "" : ", ") + Narrow(name);
        }
    }
    add("Game archives (LINKDATA)", archives, archives ? "4 archives, " + FormatBytes(bytes) : "missing: " + missing);
    add("sce_module", fs::is_directory(game / L"sce_module", ec), "");
    add("Movies", fs::is_directory(game / L"movie", ec), fs::is_directory(game / L"movie", ec) ? "" : "missing (cutscene movies)", true);
    info.ok = true;
    for (const auto& c : info.checks)
        if (!c.ok && !c.optional) info.ok = false;
    return info;
}

PythonInfo FindPython(const std::string& configured) {
    PythonInfo info;
    std::error_code ec;
    if (!configured.empty()) {
        const fs::path p = TextPath(configured);
        if (fs::is_regular_file(p, ec)) {
            info.command = {p.wstring()};
            info.shown = configured;
            info.ok = true;
        } else {
            info.shown = configured + " (not found)";
        }
        return info;
    }
    // The release's own copy: python.org's embeddable Python, unmodified, in python\ next to
    // this launcher (packaging/windows/package.sh). Players need no Python of their own.
    {
        std::wstring buf(32768, L'\0');
        buf.resize(GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size())));
        const fs::path bundled = fs::path(buf).parent_path() / L"python" / L"python.exe";
        if (fs::is_regular_file(bundled, ec)) {
            info.command = {bundled.wstring()};
            info.shown = "included (python\\python.exe)";
            info.ok = true;
            return info;
        }
    }
    // PATH, skipping the Microsoft Store stub (WindowsApps\python.exe opens the Store).
    if (const wchar_t* path = _wgetenv(L"PATH")) {
        std::wstringstream ss(path);
        std::wstring dir;
        while (std::getline(ss, dir, L';')) {
            if (dir.empty() || Lower(Narrow(dir)).find("windowsapps") != std::string::npos) continue;
            const fs::path c = fs::path(dir) / L"python.exe";
            if (fs::is_regular_file(c, ec)) {
                info.command = {c.wstring()};
                info.shown = PathText(c);
                info.ok = true;
                return info;
            }
        }
        std::wstringstream ss2(path);
        while (std::getline(ss2, dir, L';')) {
            const fs::path c = fs::path(dir) / L"py.exe";
            if (!dir.empty() && fs::is_regular_file(c, ec)) {
                info.command = {c.wstring(), L"-3"};
                info.shown = PathText(c) + " -3";
                info.ok = true;
                return info;
            }
        }
    }
    if (const wchar_t* local = _wgetenv(L"LOCALAPPDATA")) {
        const fs::path base = fs::path(local) / L"Programs" / L"Python";
        fs::path best;
        for (fs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path c = it->path() / L"python.exe";
            if (fs::is_regular_file(c, ec) && (best.empty() || it->path().filename().wstring() > best.parent_path().filename().wstring()))
                best = c;
        }
        if (!best.empty()) {
            info.command = {best.wstring()};
            info.shown = PathText(best);
            info.ok = true;
            return info;
        }
    }
    info.shown = "not found (install Python 3 from python.org)";
    return info;
}

fs::path FindDllDir(const Paths& paths, const std::string& configured) {
    std::error_code ec;
    if (!configured.empty()) return TextPath(configured);
    if (fs::is_regular_file(paths.game_exe.parent_path() / L"SDL3.dll", ec)) return paths.game_exe.parent_path();
    for (const wchar_t* c : {L"C:\\msys64\\clang64\\bin", L"D:\\msys64\\clang64\\bin"})
        if (fs::is_regular_file(fs::path(c) / L"SDL3.dll", ec)) return c;
    return {};
}

// ============================================================================================
// launcher.ini

void LauncherSettings::Load(const IniFile& ini) {
    game_dir = ini.Get("game_dir");
    python = ini.Get("python");
    dll_dir = ini.Get("dll_dir");
    steam_dir = ini.Get("steam_dir");
    dlc = ini.GetInt("dlc", 1) != 0;
    weapon_affinity = ini.Get("weapon_affinity", "normal");
    if (weapon_affinity != "neutral" && weapon_affinity != "flinch") weapon_affinity = "normal";
    extra_env = ini.Get("extra_env");
    physics120 = ini.Get("physics120", "0");
    shader_prebuild = ini.GetInt("shader_prebuild", 1) != 0;
    frame_stats = ini.GetInt("frame_stats", 1) != 0;
    shared_buffers = ini.GetInt("shared_buffers", 1) != 0;
    close_on_play = ini.GetInt("close_on_play", 0) != 0;
    page = ini.GetInt("page", 0);
}

void LauncherSettings::Store(IniFile& ini) const {
    ini.Set("game_dir", game_dir);
    ini.Set("python", python);
    ini.Set("dll_dir", dll_dir);
    ini.Set("steam_dir", steam_dir);
    ini.Set("dlc", dlc ? "1" : "0");
    ini.Set("weapon_affinity", weapon_affinity);
    ini.Set("extra_env", extra_env);
    ini.Set("physics120", physics120);
    ini.Set("shader_prebuild", shader_prebuild ? "1" : "0");
    ini.Set("frame_stats", frame_stats ? "1" : "0");
    ini.Set("shared_buffers", shared_buffers ? "1" : "0");
    ini.Set("close_on_play", close_on_play ? "1" : "0");
    ini.Set("page", std::to_string(page));
}

// ============================================================================================
// Saves

namespace {
std::string FixedString(const std::string& d, size_t offset, size_t size) {
    if (offset >= d.size()) return {};
    std::string s = d.substr(offset, std::min(size, d.size() - offset));
    return s.substr(0, s.find('\0'));
}

std::time_t NewestTime(const fs::path& dir) {
    std::time_t newest = 0;  // the files' times (a restored copy has new folder times)
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec)) newest = std::max(newest, FileTimeOf(it->path()));
    return newest;
}

bool CopyTree(const fs::path& from, const fs::path& to, std::string& message) {
    std::error_code ec;
    fs::create_directories(to, ec);
    fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) {
        message = "copy failed: " + Narrow(Widen(ec.message()));
        return false;
    }
    // Keep the file times (save backups compare them through their manifest.txt).
    for (fs::recursive_directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::error_code e2;
        const fs::path rel = fs::relative(it->path(), from, e2);
        fs::last_write_time(to / rel, fs::last_write_time(it->path(), e2), e2);
    }
    return true;
}
} // namespace

std::vector<SaveSlot> ListSaves(const Paths& paths) {
    std::vector<SaveSlot> slots;
    std::error_code ec;
    for (fs::directory_iterator users(paths.SaveData(), ec), end; !ec && users != end; users.increment(ec)) {
        if (!users->is_directory(ec)) continue;
        const fs::path title = users->path() / L"CUSA00365";
        for (fs::directory_iterator it(title, ec), end2; !ec && it != end2; it.increment(ec)) {
            const std::wstring name = it->path().filename().wstring();
            if (!it->is_directory(ec) || (name.size() > 8 && name.substr(name.size() - 8) == L".sce_sys")) continue;
            SaveSlot slot;
            slot.dir = it->path();
            slot.user = PathText(users->path().filename());
            slot.name = Narrow(name);
            const fs::path sys = title / (name + L".sce_sys");
            std::string param;
            if (ReadText(sys / L"param.bin", param)) {
                slot.title = FixedString(param, 0, 128);
                slot.subtitle = FixedString(param, 128, 128);
                slot.detail = FixedString(param, 256, 1024);
            }
            if (fs::is_regular_file(sys / L"icon0.png", ec)) slot.icon = sys / L"icon0.png";
            slot.modified = FormatTime(NewestTime(slot.dir));
            slot.bytes = TreeSize(slot.dir) + TreeSize(sys);
            slots.push_back(std::move(slot));
        }
        ec.clear();
    }
    return slots;
}

namespace {
// The manifest of tools/dw8_save_backup.py / src/runtime_savebackup.c: per folder, sorted names,
// "rel size mtime" lines (lets the game's start-up backup see unchanged saves).
void ManifestLines(const fs::path& root, const std::string& rel, std::string& out) {
    std::error_code ec;
    std::vector<std::string> names;
    for (fs::directory_iterator it(rel.empty() ? root : root / TextPath(rel), ec), end; !ec && it != end; it.increment(ec))
        names.push_back(PathText(it->path().filename()));
    std::sort(names.begin(), names.end());
    for (const auto& name : names) {
        const std::string sub = rel.empty() ? name : rel + "/" + name;
        const fs::path p = root / TextPath(sub);
        if (fs::is_directory(p, ec)) {
            ManifestLines(root, sub, out);
        } else {
            out += sub + " " + std::to_string(fs::file_size(p, ec)) + " " +
                   std::to_string(static_cast<long long>(FileTimeOf(p))) + "\n";
        }
    }
}

bool BackupName(const std::string& name, bool& before_restore) {
    static const std::regex re(R"(\d{8}-\d{6}(-\d+)?(-before-restore)?)");
    std::smatch m;
    if (!std::regex_match(name, m, re)) return false;
    before_restore = m[2].matched;
    return true;
}
} // namespace

std::vector<SaveBackup> ListBackups(const Paths& paths) {
    std::vector<SaveBackup> list;
    std::error_code ec;
    for (fs::directory_iterator it(paths.SaveBackups(), ec), end; !ec && it != end; it.increment(ec)) {
        SaveBackup b;
        b.name = PathText(it->path().filename());
        if (!it->is_directory(ec) || !BackupName(b.name, b.before_restore) ||
            !fs::is_directory(it->path() / L"savedata", ec))
            continue;
        b.dir = it->path();
        IniFile info;
        b.at_start = !info.Load(it->path() / L"backup.ini");
        b.label = info.Get("label");
        const std::string& n = b.name;  // YYYYMMDD-HHMMSS
        b.created = n.substr(0, 4) + "-" + n.substr(4, 2) + "-" + n.substr(6, 2) + " " + n.substr(9, 2) + ":" +
                    n.substr(11, 2) + ":" + n.substr(13, 2);
        b.bytes = TreeSize(it->path() / L"savedata");
        list.push_back(std::move(b));
    }
    std::sort(list.begin(), list.end(), [](const SaveBackup& a, const SaveBackup& b) { return a.name > b.name; });
    return list;
}

bool BackupSaves(const Paths& paths, const std::string& label, std::string& message, const char* suffix) {
    std::error_code ec;
    if (!fs::is_directory(paths.SaveData(), ec)) {
        message = "There are no saves yet (" + PathText(paths.SaveData()) + ").";
        return false;
    }
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &now);
    char stamp[64];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    std::string name = std::string(stamp) + suffix;
    fs::path dest = paths.SaveBackups() / TextPath(name);
    for (int n = 2; fs::exists(dest, ec); ++n) {
        name = std::string(stamp) + "-" + std::to_string(n) + suffix;
        dest = paths.SaveBackups() / TextPath(name);
    }
    fs::path tmp = dest;
    tmp += L".tmp";
    fs::remove_all(tmp, ec);
    if (!CopyTree(paths.SaveData(), tmp / L"savedata", message)) {
        fs::remove_all(tmp, ec);
        return false;
    }
    std::string manifest;
    ManifestLines(tmp / L"savedata", "", manifest);
    WriteFileAtomic(tmp / L"manifest.txt", manifest);
    IniFile info;
    info.path = tmp / L"backup.ini";
    info.Set("label", label);
    info.Set("created_by", "DW8 launcher");
    info.Save("# DW8 launcher save backup (the folder layout of tools/dw8_save_backup.py)");
    fs::rename(tmp, dest, ec);
    if (ec) {
        message = "cannot finish the backup: " + ec.message();
        fs::remove_all(tmp, ec);
        return false;
    }
    message = "Saves backed up (" + name + ").";
    return true;
}

bool RestoreBackup(const Paths& paths, const SaveBackup& backup, std::string& message) {
    std::error_code ec;
    if (ProcessRunning(L"DynastyWarriors8.exe")) {
        message = "Close the game first: it would overwrite the restored saves.";
        return false;
    }
    std::string ignored;
    if (fs::is_directory(paths.SaveData(), ec) &&
        !BackupSaves(paths, "Before restoring " + backup.name, ignored, "-before-restore")) {
        message = "Restore cancelled: the current saves could not be backed up first (" + ignored + ").";
        return false;
    }
    fs::path old = paths.SaveData();
    old += L".restore-old";
    fs::remove_all(old, ec);
    if (fs::exists(paths.SaveData(), ec)) {
        fs::rename(paths.SaveData(), old, ec);
        if (ec) {
            message = "cannot move the current saves aside: " + ec.message();
            return false;
        }
    }
    if (!CopyTree(backup.dir / L"savedata", paths.SaveData(), message)) {
        fs::remove_all(paths.SaveData(), ec);
        fs::rename(old, paths.SaveData(), ec);
        message = "Restore failed, the saves are unchanged (" + message + ").";
        return false;
    }
    fs::remove_all(old, ec);
    message = "Restored " + backup.name + ". The saves it replaced are in a \"before restore\" backup.";
    return true;
}

bool DeleteBackup(const SaveBackup& backup, std::string& message) {
    std::error_code ec;
    fs::remove_all(backup.dir, ec);
    if (ec) {
        message = "cannot delete " + backup.name + ": " + ec.message();
        return false;
    }
    message = "Deleted " + backup.name + ".";
    return true;
}

// ============================================================================================
// The launch: work/boot.sh in C++.

namespace {
// Names the launcher set in the game's environment, so an in-game restart (which inherits it)
// starts from the user's own values again: DW8_LAUNCHER_VARS lists them, DW8_LAUNCHER_ORIG_<name>
// keeps a value that was there before.
struct EnvWriter {
    EnvMap& env;
    std::set<std::wstring, NoCaseLess> names;
    explicit EnvWriter(EnvMap& e) : env(e) {
        const std::wstring list = EnvGet(env, L"DW8_LAUNCHER_VARS");
        std::wstringstream ss(list);
        std::wstring name;
        while (std::getline(ss, name, L';')) {
            if (name.empty()) continue;
            const std::wstring orig = L"DW8_LAUNCHER_ORIG_" + name;
            const auto it = env.find(orig);
            if (it != env.end()) {
                env[name] = it->second;
                env.erase(orig);
            } else {
                env.erase(name);
            }
        }
        env.erase(L"DW8_LAUNCHER_VARS");
    }
    void Set(const std::wstring& name, const std::wstring& value) {
        if (!names.count(name)) {
            names.insert(name);
            const auto it = env.find(name);
            if (it != env.end() && it->second != value) env[L"DW8_LAUNCHER_ORIG_" + name] = it->second;
        }
        env[name] = value;
    }
    // ${NAME:-fallback}
    void Default(const std::wstring& name, const std::wstring& value) {
        if (EnvGet(env, name.c_str()).empty()) Set(name, value);
    }
    void Finish() {
        std::wstring list;
        for (const auto& n : names) list += n + L";";
        if (!list.empty()) env[L"DW8_LAUNCHER_VARS"] = list;
    }
};

bool ParsePool(const std::string& text, unsigned long long& v, unsigned long long& i, bool& has_index) {
    static const std::regex re(R"(\s*(0x[0-9a-fA-F]+|\d+)\s*(?:,\s*(0x[0-9a-fA-F]+|\d+)\s*)?)");
    std::smatch m;
    if (!std::regex_match(text, m, re)) return false;
    v = std::stoull(m[1].str(), nullptr, 0);
    has_index = m[2].matched;
    i = has_index ? std::stoull(m[2].str(), nullptr, 0) : 0;
    return true;
}

std::string Hex(unsigned long long v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%#llx", v);
    return buf;
}

// The larger of two model pool requests (the mods' and DW8_MODEL_POOL from the environment).
std::string MergePool(const std::string& a, const std::string& b) {
    unsigned long long av, ai, bv, bi;
    bool ah, bh;
    const bool aok = ParsePool(a, av, ai, ah), bok = ParsePool(b, bv, bi, bh);
    if (!aok) return b;
    if (!bok) return a;
    const unsigned long long v = std::max(av, bv);
    if (!ah && !bh) return Hex(v);
    return Hex(v) + "," + Hex(std::max(ah ? ai : 0x19000ull, bh ? bi : 0x19000ull));
}

// The last `key=` value of the ini as boot.sh's sed reads it (digits only for these keys).
std::string IniLast(const std::string& text, const std::string& key, const char* pattern) {
    std::string found;
    std::stringstream ss(text);
    std::string line;
    const std::regex re(pattern);
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.compare(0, key.size() + 1, key + "=") != 0) continue;
        std::smatch m;
        const std::string value = line.substr(key.size() + 1);
        if (std::regex_search(value, m, re) && m.position(0) == 0) found = m[0].str();
    }
    return found;
}

const char* kDefaultIni =
    "# dw8port settings (in-game menu: F10 or L3+R3)\n"
    "upscaler=off\n"
    "preset=0\n"
    "output_res=1920x1080\n"
    "frame_rate=60\n"
    "fullscreen=0\n"
    "show_fps=0\n"
    "object_motion=0\n"
    "menu_backdrop=0\n"
    "graphics_tab=1\n";
} // namespace

LaunchResult Launch(const Paths& paths, const LauncherSettings& s, bool restarted, const LineSink& sink, bool dry_run) {
    LaunchResult r;
    std::error_code ec;
    fs::create_directories(paths.data, ec);
    std::ofstream file_log(paths.data / L"launcher.log", std::ios::binary | std::ios::trunc);
    auto log = [&](const std::string& line) {
        if (file_log) file_log << line << "\n" << std::flush;
        if (sink) sink(line);
    };
    auto fail = [&](const std::string& error) {
        r.error = error;
        log("ERROR: " + error);
        return r;
    };
    log(std::string("DW8 launcher: ") + (restarted ? "restart from the in-game menu" : "start"));
    EnvMap env = CurrentEnvironment();
    EnvWriter w(env);
    // Extra variables from the launcher's Advanced settings (KEY=VALUE, separated by spaces).
    {
        std::stringstream ss(s.extra_env);
        std::string item;
        while (ss >> item) {
            const auto eq = item.find('=');
            if (eq != std::string::npos && eq > 0) env[Widen(item.substr(0, eq))] = Widen(item.substr(eq + 1));
        }
    }
    // The fire fix (shared GPU memory) is on in the game unless UC_SHARED_BUFFERS=0; a value set
    // in the environment or in the extra variables wins over the launcher setting.
    if (!s.shared_buffers && env.find(L"UC_SHARED_BUFFERS") == env.end()) env[L"UC_SHARED_BUFFERS"] = L"0";
    const fs::path game = s.game_dir.empty() ? paths.DefaultGame() : TextPath(s.game_dir);
    const GameInfo info = CheckGame(game);
    if (game.empty()) return fail("choose the game folder (CUSA00365) on the Game folder page");
    if (!info.ok) {
        for (const auto& c : info.checks)
            if (!c.ok && !c.optional) return fail("game folder " + PathText(game) + ": " + c.label + " " + c.detail);
        return fail("choose the game folder (CUSA00365) on the Game folder page");
    }
    if (!fs::is_regular_file(paths.game_exe, ec)) return fail(PathText(paths.game_exe) + " is missing (build the port)");
    const PythonInfo python = FindPython(s.python);
    if (!python.ok) return fail("Python 3 is needed for the game patches: " + python.shown);

    // The converted game: eboot.bin and the game's own modules (sce_module) linked into one native
    // image (scripts/prepare.py, link_modules.py, content_profile.py). Done at the first start and
    // again when the dump or the scripts are newer than the image; it takes a few seconds.
    const fs::path out = paths.data / L"out";
    {
        std::time_t newest = FileTimeOf(game / L"eboot.bin");
        for (const wchar_t* script : {L"prepare.py", L"link_modules.py", L"content_profile.py"})
            newest = std::max(newest, FileTimeOf(paths.port / L"scripts" / script));
        bool current = true;
        for (const wchar_t* name : {L"boot-linked.bin", L"content.bin"})
            if (!fs::is_regular_file(out / name, ec) || FileTimeOf(out / name) < newest) current = false;
        if (!current) {
            {
                log("Converting the game executable (first start; a few seconds) into " + PathText(out));
                fs::create_directories(out, ec);
                const std::vector<std::vector<std::wstring>> steps = {
                    {L"prepare.py", game.wstring(), L"--out", out.wstring(), L"--main", L"eboot.bin"},
                    {L"link_modules.py", game.wstring(), L"--out", out.wstring(), L"--main", L"eboot.bin"},
                    {L"content_profile.py", game.wstring(), L"--out", out.wstring(), L"--sku", L"full"},
                };
                for (const auto& step : steps) {
                    std::vector<std::wstring> cmd = python.command;
                    cmd.push_back((paths.port / L"scripts" / step[0]).wstring());
                    cmd.insert(cmd.end(), step.begin() + 1, step.end());
                    std::string error;
                    std::vector<std::string> lines;
                    const int code = RunCapture(cmd, paths.port, env, [&](const std::string& l) { lines.push_back(l); }, &error);
                    if (code != 0) {
                        for (size_t k = lines.size() > 12 ? lines.size() - 12 : 0; k < lines.size(); ++k) log(lines[k]);
                        for (const wchar_t* name : {L"boot-linked.bin", L"content.bin"}) fs::remove(out / name, ec);
                        return fail("converting the game failed in scripts/" + Narrow(step[0]) +
                                    (error.empty() ? "" : ": " + error) + " (is this a decrypted CUSA00365 dump?)");
                    }
                }
                log("Converted.");
            }
        }
    }
    for (const wchar_t* name : {L"boot-linked.bin", L"content.bin"})
        if (!fs::is_regular_file(out / name, ec))
            return fail("the converted game " + PathText(out / name) + " is missing");

    // A restart from the in-game menu (new resolution): the previous process ends first.
    if (restarted) {
        for (int k = 0; k < 40 && ProcessRunning(L"DynastyWarriors8.exe"); ++k) Sleep(250);
    } else if (!dry_run && ProcessRunning(L"DynastyWarriors8.exe")) {
        return fail("the game is running already");
    }
    fs::create_directories(paths.User(), ec);
    // Settings the in-game menu (F10) edits; first start: no upscaler, no object motion.
    // The launcher writes this file too as soon as a setting is changed there, so a missing
    // default line is added before every start (the game's own defaults are not the port's:
    // object motion would be on).
    if (!fs::exists(paths.Ini(), ec)) {
        WriteFileAtomic(paths.Ini(), kDefaultIni);
    } else {
        IniFile ini;
        if (ini.Load(paths.Ini())) {
            bool added = false;
            std::istringstream defaults(kDefaultIni);
            for (std::string line; std::getline(defaults, line);) {
                const auto eq = line.find('=');
                if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
                const std::string key = line.substr(0, eq);
                if (!ini.Has(key)) {
                    ini.Set(key, line.substr(eq + 1));
                    added = true;
                }
            }
            if (added) ini.Save("# dw8port settings (in-game menu: F10 or L3+R3)");
        }
    }

    // Startup timing (DW8_STARTUP_TIMING=1, boot.sh): the game's "Startup: +N ms" lines in run.log.
    if (EnvGet(env, L"DW8_STARTUP_TIMING") == L"1") w.Set(L"UC_STARTUP_TIMING", L"1");
    else env.erase(L"UC_STARTUP_TIMING");

    auto python_args = [&](std::initializer_list<std::wstring> extra) {
        std::vector<std::wstring> args = python.command;
        args.insert(args.end(), extra.begin(), extra.end());
        return args;
    };

    // Native menu entries (graphics_tab=1, the default; as boot.sh): tools/graphics_tab.py makes
    // the relabelled text and the banners from the game's own files (numpy + Pillow from pylibs/
    // in a release; a failed picture only leaves that picture out); they are used only together
    // with the game patch (dw8_patches.py graphicstab).
    const fs::path gtab_dir = paths.data / L"mods" / L"graphics_tab";
    bool gtab_ready = false;
    {
        std::string early_ini;
        ReadText(paths.Ini(), early_ini);
        if (IniLast(early_ini, "graphics_tab", R"([0-9]*)") == "1") {
            std::vector<std::wstring> cmd = python.command;
            const fs::path venv = paths.data / L"hdtools" / L"venv" / L"Scripts" / L"python.exe";  // a developer's Python with Pillow
            if (fs::is_regular_file(venv, ec)) cmd = {venv.wstring()};
            cmd.insert(cmd.end(), {(paths.port / L"tools" / L"graphics_tab.py").wstring(), game.wstring(), gtab_dir.wstring()});
            gtab_ready = RunCapture(cmd, paths.port, env, [&](const std::string& line) {
                             if (line.find("up to date") == std::string::npos) log(line);
                         }) == 0;
            if (!gtab_ready) log("graphics_tab: tools/graphics_tab.py failed: native menu entries off");
        }
    }

    // Mods (tools/dw8_mods.py): every enabled mod merged into one LINKDATA overlay.
    std::string mod_pool;
    if (fs::is_directory(paths.Mods(), ec) || fs::is_directory(paths.ModsBuild(), ec) || gtab_ready) {
        std::vector<std::string> mod_env;
        std::string error;
        std::vector<std::wstring> mods_cmd =
            python_args({(paths.port / L"tools" / L"dw8_mods.py").wstring(), L"build", L"--data", paths.data.wstring(),
                         L"--game", game.wstring(), L"--mods", paths.Mods().wstring(), L"--config",
                         paths.ModsConfig().wstring(), L"--out", paths.ModsBuild().wstring()});
        if (gtab_ready) {
            mods_cmd.insert(mods_cmd.end(), {L"--also", L"LINKDATA/1=" + (gtab_dir / L"LINKDATA_1.bin").wstring()});
        }
        const int code = RunCapture(
            mods_cmd,
            paths.port, env,
            [&](const std::string& line) {
                if (line.rfind("ENV ", 0) == 0) mod_env.push_back(line.substr(4));
                else log(line);
            },
            &error);
        if (code != 0) return fail("the mods could not be prepared" + (error.empty() ? "" : ": " + error));
        for (const auto& kv : mod_env) {
            const auto eq = kv.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = kv.substr(0, eq), value = kv.substr(eq + 1);
            if (key == "DW8_MODEL_POOL") mod_pool = value;
            else w.Set(Widen(key), Widen(value));
        }
    }

    // boot.sh's environment.
    const std::wstring data_w = paths.data.wstring();
    w.Default(L"UC_GPU_USER_DIR", data_w + L"\\user");
    w.Set(L"UC_CONFIG", paths.Ini().wstring());
    if (s.frame_stats) w.Set(L"UC_FRAME_STATS", L"1");
    w.Default(L"UC_TOGGLE_FILE", data_w + L"\\toggles.txt");
    w.Default(L"UC_HD_TOGGLE_FILE", data_w + L"\\hd_off");
    w.Default(L"UC_HD_MIPS", L"1");
    w.Set(L"UC_INPUT_CONFIG", paths.InputIni().wstring());
    std::string ini_text;
    ReadText(paths.Ini(), ini_text);
    const std::string res = IniLast(ini_text, "output_res", R"([0-9]*x[0-9]*)");
    std::string rate = IniLast(ini_text, "frame_rate", R"([0-9]*)");
    const std::string vrr = IniLast(ini_text, "vrr", R"([0-9]*)");
    if (rate != "30" && rate != "60" && rate != "90" && rate != "120" && rate != "144" && rate != "165" && rate != "240") rate = "60";
    int fps = std::stoi(rate);
    if (vrr == "1" && fps > 30) fps -= 3;  // 30 is below the variable-refresh range of most displays
    w.Set(L"DW8_FRAME_RATE_SETTING", L"1");
    std::vector<std::wstring> args;
    if (!res.empty() && res != "1920x1080")
        for (const char* k : {"render=", "display=", "targets=", "scene="}) args.push_back(Widen(k + res));
    // A 21:9 / 32:9 / 16:10 output (tools/dw8_ultrawide.py): Hor+ projection and the HUD layout
    // (hud_layout=centred|stretched). 16:9: no patch.
    std::wstring hud;
    if (!res.empty()) {
        const auto x = res.find('x');
        const long long rw = std::atoll(res.c_str()), rh = std::atoll(res.c_str() + x + 1);
        if (rw > 0 && rh > 0 && rw * 9 != rh * 16) {
            std::string layout = IniLast(ini_text, "hud_layout", R"([a-z]*)");
            if (layout != "centred" && layout != "stretched") layout = "centred";
            args.push_back(Widen("hud=" + layout));
            hud = Widen("-hud-" + layout);
        }
    }
    w.Set(L"UC_VBLANK_HZ", std::to_wstring(fps));
    w.Set(L"UC_IMMEDIATE_FLIPS", EnvGet(env, L"UC_IMMEDIATE_FLIPS_TEST", L"0"));
    if (fps != 60) args.push_back(L"fps=" + std::to_wstring(fps));
    args.push_back(L"fov");
    args.push_back(L"cheats");
    // The native menu entries' game patch (their text and banners are made above).
    std::wstring gtab;
    if (gtab_ready) {
        args.push_back(L"graphicstab");
        gtab = L"-gtab";
    }
    std::wstring phys;
    const std::string physics = Narrow(EnvGet(env, L"DW8_PHYSICS120", Widen(s.physics120)));
    if (physics == "1") { args.push_back(L"physics120"); phys = L"-phys"; }
    else if (physics == "probe") { args.insert(args.end(), {L"physics120", L"physics120probe"}); phys = L"-physprobe"; }
    else if (physics == "hz") { args.insert(args.end(), {L"physics120", L"physics120hz"}); phys = L"-physhz"; }
    else if (physics == "hzprobe") { args.insert(args.end(), {L"physics120", L"physics120probe", L"physics120hz"}); phys = L"-physhzprobe"; }
    else if (physics.size() > 2 && physics.compare(0, 2, "hz") == 0 && std::isdigit(static_cast<unsigned char>(physics[2]))) {
        args.insert(args.end(), {L"physics120", Widen("physics120hz=" + physics.substr(2))});
        phys = Widen("-physhz" + physics.substr(2));
    }
    // Frame-rate switches (tools/dw8_patches.py fpsx=..., e.g. DW8_FPSX=nosched60e): the tool reads
    // DW8_FPSX from the environment; the patch file gets its own name, or an old file would be reused.
    if (const std::string fpsx = Narrow(EnvGet(env, L"DW8_FPSX")); !fpsx.empty() && fps != 60) {
        std::string tag;
        for (const char c : fpsx) tag += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
        phys += Widen("-x" + tag);
    }
    // Weapon affinity (Mods page; launcher.ini weapon_affinity, boot.sh reads it too): a game patch,
    // so the patch file gets its own name. Normal adds nothing.
    if (s.weapon_affinity == "neutral" || s.weapon_affinity == "flinch") {
        args.push_back(Widen("affinity=" + s.weapon_affinity));
        phys += Widen("-aff" + s.weapon_affinity);
        log("Weapon affinity: " + s.weapon_affinity);
    }
    // Model swaps: DW8_MODEL_POOL raises the model GPU pool blocks (the mods ask for it too).
    std::string pool = Narrow(EnvGet(env, L"DW8_MODEL_POOL"));
    if (!mod_pool.empty()) {
        const std::string merged = pool.empty() ? mod_pool : MergePool(pool, mod_pool);
        if (merged != pool) log("Mods: model pool " + merged);
        pool = merged;
        w.Set(L"DW8_MODEL_POOL", Widen(pool));
    }
    if (!pool.empty()) {
        args.push_back(Widen("modelpool=" + pool));
        phys += Widen("-pool" + pool);
    }
    std::wstring patches;
    if (const std::wstring custom = EnvGet(env, L"DW8_PATCHES"); !custom.empty()) {
        patches = custom;
    } else {
        // The patch tools' own text is part of the file's name: after an update of the port the file is
        // made again whatever the dates of the unpacked tools are.
        std::uint32_t version = 2166136261u;
        for (const wchar_t* name : {L"dw8_patches.py", L"dw8_ultrawide.py", L"disasm.py", L"dw8_native_menu.py"}) {
            std::string text;
            if (ReadText(paths.port / L"tools" / name, text))
                for (const unsigned char c : text) version = (version ^ c) * 16777619u;
        }
        wchar_t tools_tag[16];
        std::swprintf(tools_tag, 16, L"-t%08x", version);
        const fs::path file = out / (L"patches-res-" + Widen(res.empty() ? "1920x1080" : res) + hud + L"-fps" +
                                     std::to_wstring(fps) + L"-fov-cheats" + phys + gtab + tools_tag + L".bin");
        const fs::path tool = paths.port / L"tools" / L"dw8_patches.py";
        const fs::path wide_tool = paths.port / L"tools" / L"dw8_ultrawide.py";
        // Made again when an input is newer: the patch tool, the modules it imports, the game image.
        const std::time_t made = FileTimeOf(file);
        if (!fs::is_regular_file(file, ec) || FileTimeOf(tool) > made || FileTimeOf(wide_tool) > made ||
            FileTimeOf(paths.port / L"tools" / L"disasm.py") > made || FileTimeOf(out / L"boot.bin") > made ||
            (!gtab.empty() && FileTimeOf(paths.port / L"tools" / L"dw8_native_menu.py") > made)) {
            log("Game patches: " + PathText(file.filename()));
            std::vector<std::wstring> cmd = python_args({tool.wstring(), out.wstring(), file.wstring()});
            cmd.insert(cmd.end(), args.begin(), args.end());
            std::vector<std::string> output;
            const int code = RunCapture(cmd, paths.port, env, [&](const std::string& l) { output.push_back(l); });
            if (code != 0) {
                for (size_t k = output.size() > 20 ? output.size() - 20 : 0; k < output.size(); ++k) log(output[k]);
                return fail("game patch failed");
            }
        }
        patches = file.wstring();
    }
    // The native menu entries' text and banners reach the game only with their hooks in (as
    // boot.sh): the relabelled text's overlay (unless the mods already set UC_LINKDATA_MODS) and
    // the banner folder inside replace/.
    {
        const fs::path banners = paths.User() / L"textures" / L"replace" / L"graphics_tab";
        fs::remove_all(banners, ec);
        if (!gtab.empty() && !patches.empty()) {
            if (EnvGet(env, L"UC_LINKDATA_MODS").empty()) w.Set(L"UC_LINKDATA_MODS", (gtab_dir / L"linkdata").wstring());
            fs::create_directories(banners.parent_path(), ec);
            fs::copy(gtab_dir / L"textures", banners, fs::copy_options::recursive, ec);
        }
    }
    // Imported DLC outfits (the DLC page, tools/dw8_dlc.py): only finished packs are in the manifest.
    // A folder given in the environment or the extra variables wins.
    if (EnvGet(env, L"DW8_DLC_DIR").empty()) {
        std::string set;
        if (s.dlc && ReadText(paths.Dlc() / L"dw8-dlc-set.txt", set) && set.rfind("dw8-dlc-set 1", 0) == 0 &&
            set.find(" complete") != std::string::npos) {
            w.Set(L"DW8_DLC_DIR", paths.Dlc().wstring());
            log("DLC outfits: " + PathText(paths.Dlc()));
        }
    }
    w.Set(L"UC_RESTART_COMMAND", QuoteArg(paths.exe.wstring()) + L" --play --restarted");

    // Shader prebuild (tools/dw8_gcn_shaders.py + shaders/recipe.zip), as boot.sh.
    const fs::path recipe = paths.port / L"shaders" / L"recipe.zip";
    if (EnvGet(env, L"UC_SHADER_RECIPE_UPDATE") == L"1" && fs::is_directory(paths.User() / L"cache" / L"CUSA00365", ec)) {
        RunCapture(python_args({(paths.port / L"tools" / L"dw8_shader_recipe.py").wstring(),
                                (paths.User() / L"cache" / L"CUSA00365").wstring(), L"--out", recipe.wstring(), L"--update"}),
                   paths.port, env, log);
    }
    // Boot cache (DW8_BOOT_CACHE=1, boot.sh): no game-shader check while gcn_shaders.bin and its
    // stamp are newer than the game's files and the tool.
    auto gcn_current = [&] {
        const fs::path stamp = out / L"gcn_shaders.json";
        if (EnvGet(env, L"DW8_BOOT_CACHE") != L"1" || !fs::is_regular_file(out / L"gcn_shaders.bin", ec) ||
            !fs::is_regular_file(stamp, ec))
            return false;
        const std::time_t t = FileTimeOf(stamp);
        std::vector<fs::path> inputs = {game / L"eboot.bin", paths.port / L"tools" / L"dw8_gcn_shaders.py"};
        for (fs::directory_iterator it(game, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string n = Lower(PathText(it->path().filename()));
            if (n.rfind("linkdata", 0) == 0) inputs.push_back(it->path());
        }
        for (const auto& f : inputs)
            if (FileTimeOf(f) > t) return false;
        return true;
    };
    if (s.shader_prebuild && fs::is_regular_file(recipe, ec) && EnvGet(env, L"UC_SHADER_RECIPE") != L"0") {
        const int code = gcn_current() ? 0 : RunCapture(python_args({(paths.port / L"tools" / L"dw8_gcn_shaders.py").wstring(),
                                                 game.wstring(), out.wstring()}),
                                    paths.port, env, log);
        if (code == 0) {
            w.Set(L"UC_SHADER_RECIPE", recipe.wstring());
            w.Set(L"UC_GCN_SHADERS", (out / L"gcn_shaders.bin").wstring());
        } else {
            log("Shader prebuild skipped (dw8_gcn_shaders.py failed)");
        }
    }
    // Achievements (tools/dw8_achievements.py, extras agent): the trophy list, names, grades and
    // pictures for the in-game notices and this launcher, made again only when an input changed.
    {
        const fs::path stamp = paths.User() / L"achievements" / L".stamp";
        const fs::path tool = paths.port / L"tools" / L"dw8_achievements.py";
        const std::time_t t = FileTimeOf(stamp);
        const std::wstring appdata = EnvGet(env, L"APPDATA");
        const bool stale = !fs::is_regular_file(stamp, ec) ||
                           FileTimeOf(game / L"sce_sys" / L"trophy" / L"trophy00.trp") > t || FileTimeOf(tool) > t ||
                           FileTimeOf(paths.User() / L"achievements" / L"names.tsv") > t ||
                           (!appdata.empty() && FileTimeOf(fs::path(appdata) / L"shadPS4" / L"keys.json") > t);
        if (stale && fs::is_regular_file(tool, ec) &&
            RunCapture(python_args({tool.wstring(), L"--game", game.wstring(), L"--user", paths.User().wstring()}),
                       paths.port, env, nullptr) != 0)
            log("achievements: list not made (the game runs without names)");
    }
    // The game's libraries (MSYS2 CLANG64: SDL3, libc++, FFmpeg) when they are not next to it.
    const fs::path dlls = FindDllDir(paths, s.dll_dir);
    if (!dlls.empty()) w.Set(L"PATH", dlls.wstring() + L";" + EnvGet(env, L"PATH"));
    w.Finish();

    std::vector<std::wstring> cmd = {paths.game_exe.wstring(), (out / L"boot-linked.bin").wstring(), L"--content-profile",
                                     (out / L"content.bin").wstring(), L"--app0", game.wstring(), L"--user",
                                     paths.User().wstring()};
    if (!patches.empty()) cmd.insert(cmd.end(), {L"--patches", patches});
    cmd.insert(cmd.end(), {L"--timeout", L"0"});
    if (dry_run) {
        log("Dry run: " + Narrow(CommandLine(cmd)));
        log("  working folder " + PathText(paths.port));
        for (const auto& name : w.names) log("  " + Narrow(name) + "=" + Narrow(EnvGet(env, name.c_str())));
        r.error = "dry run";
        return r;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE run_log = CreateFileW(paths.RunLog().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (run_log == INVALID_HANDLE_VALUE) return fail("cannot write " + PathText(paths.RunLog()));
    HANDLE nul = NulHandle(GENERIC_READ);
    log("Starting " + PathText(paths.game_exe.filename()) + " (log: " + PathText(paths.RunLog()) + ")");
    PROCESS_INFORMATION pi{};
    const bool ok = StartWithHandles(paths.game_exe.wstring(), CommandLine(cmd), paths.port, env, nul, run_log, run_log,
                                     CREATE_NO_WINDOW, pi);
    const DWORD error = GetLastError();
    CloseHandle(run_log);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) return fail("cannot start the game (error " + std::to_string(error) + ")");
    CloseHandle(pi.hThread);
    r.process = pi.hProcess;
    r.pid = pi.dwProcessId;
    return r;
}

// ============================================================================================
// NVIDIA DLSS runtime: fetched from NVIDIA's repository after the player accepts its license.

const char* const kDlssRelease = "v310.9.16";
const char* const kDlssRepoUrl = "https://github.com/NVIDIA/DLSS";
const char* const kDlssLicenseUrl = "https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt";

const std::vector<DlssFile>& DlssFiles() {
    // SHA-256 of the files in NVIDIA's release (signed by NVIDIA Corporation, version 310.9.16).
    static const std::vector<DlssFile> files = {
        {L"nvngx_dlss.dll", "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e", 58956912, false},
        {L"nvngx_dlssg.dll", "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7", 7506544, true},
    };
    return files;
}

std::wstring DlssUrl(const DlssFile& file) {
    return L"https://raw.githubusercontent.com/NVIDIA/DLSS/" + Widen(kDlssRelease) + L"/lib/Windows_x86_64/rel/" +
           file.name;
}

} // namespace dw8l
