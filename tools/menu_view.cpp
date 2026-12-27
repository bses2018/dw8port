// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: the menu's pages as pictures, without the game, a window or the graphics card. The
// real row builders and drawing code are cut out of ucport_overlay.cpp by tools/menu_view.sh
// (menu_view_rows.inc, menu_view_draw.inc); the values are made up. A small software rasterizer
// fills ImGui's triangles.
//   menu_view <folder> <width>x<height> [background.ppm]
// Also checks the drop-downs with keys and the mouse; ends with an error when one fails.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include <SDL3/SDL.h>
#include "ucport_aspect.h"
#include "ucport_cheats.h"
#include "ucport_extras.h"
#include "ucport_frame_gen.h"
#include "ucport_hdr.h"
#include "ucport_menu_open.h"
#include "ucport_passes.h"
#include "ucport_settings.h"
#include "../gpu/shadps4/video_core/renderer_vulkan/scene_resolution.h"
#include "imgui.h"
#include "imgui_internal.h"

using u8 = unsigned char;
using u32 = unsigned;

static int capturing = -1;
extern "C" int runtime_input_capturing(void) { return capturing; }
extern "C" void runtime_restart(void) {}
namespace VideoCore::TexReplace { static bool HasDw3r() { return true; } static bool HasHd() { return true; } }

namespace {
ImFont *font_text, *font_medium, *font_bold;
bool dirty;
enum class Device : int { Keyboard, PlayStation, Xbox, Switch };
std::atomic<Device> last_device{Device::PlayStation};
struct Backdrop { void* set = nullptr; u32 width = 1, height = 1; } backdrop;
bool open_ = true;
void SetOpen(bool v) { open_ = v; }
bool NeedsRestart() { return true; }
bool EnvSet(const char*) { return false; }
bool FrameRateFromScript() { return false; }
struct PacingCave {};
PacingCave* Pacing() { static PacingCave p; return &p; }
float* FovScale() { static float f = 1; return &f; }
extern "C" std::uint64_t runtime_disabled_optimizations;
std::uint64_t runtime_disabled_optimizations = 0;
struct Optimization { const char* label; std::uint64_t bit; };
constexpr Optimization suspect_optimizations[] = {{"A switch", 1}};
void SetDisabledOptimizations(std::uint64_t v) { runtime_disabled_optimizations = v; }
#include "menu_view_rows.inc"
std::vector<Row> ModsTab() {
    static std::atomic<bool> a{true};
    std::vector<Row> rows;
    rows.push_back(Toggle("Use mods", a, "All mods at once."));
    rows.push_back(Header("Mod library"));
    for (const char* n : {"Red Hare (DW3 Remastered)", "Matsukaze (Warriors Orochi 4)", "A mod with a very long name that does not fit on its line at all", "Ulkus \xC3\xBC\xC3\xB1\xC3\xAF code"})
        rows.push_back(Toggle(n, a, "A model mod. Applied at the next start."));
    return rows;
}
#include "menu_view_draw.inc"
} // namespace

// ---- rasterizer ----------------------------------------------------------------------------------
struct Picture {
    int w, h;
    std::vector<float> rgb;
};
static void Draw(Picture& out, const ImDrawData* data) {
    if (data->Textures)
        for (ImTextureData* t : *data->Textures)
            if (t->Status != ImTextureStatus_OK) {
                t->SetTexID(ImTextureID(reinterpret_cast<intptr_t>(t)));
                t->SetStatus(ImTextureStatus_OK);
            }
    for (const ImDrawList* list : data->CmdLists)
        for (const ImDrawCmd& cmd : list->CmdBuffer) {
            const auto* tex = reinterpret_cast<ImTextureData*>(intptr_t(cmd.GetTexID()));
            const int cx0 = std::max(0, int(cmd.ClipRect.x)), cy0 = std::max(0, int(cmd.ClipRect.y));
            const int cx1 = std::min(out.w, int(cmd.ClipRect.z)), cy1 = std::min(out.h, int(cmd.ClipRect.w));
            const auto texel = [&](int x, int y, float* c) {
                x = std::clamp(x, 0, tex->Width - 1), y = std::clamp(y, 0, tex->Height - 1);
                const auto* p = static_cast<const u8*>(const_cast<ImTextureData*>(tex)->GetPixelsAt(x, y));
                if (tex->BytesPerPixel == 1) c[0] = c[1] = c[2] = 1, c[3] = p[0] / 255.f;
                else for (int k = 0; k < 4; ++k) c[k] = p[k] / 255.f;
            };
            for (unsigned e = 0; e + 2 < cmd.ElemCount; e += 3) {
                const ImDrawVert* v[3];
                for (int k = 0; k < 3; ++k) v[k] = &list->VtxBuffer[int(cmd.VtxOffset + list->IdxBuffer[int(cmd.IdxOffset + e) + k])];
                const auto cross = [](ImVec2 a, ImVec2 b, ImVec2 p) { return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x); };
                float area = cross(v[0]->pos, v[1]->pos, v[2]->pos);
                if (std::fabs(area) < 1e-6f) continue;
                if (area < 0) std::swap(v[1], v[2]), area = -area;
                const auto [lx, hx] = std::minmax({v[0]->pos.x, v[1]->pos.x, v[2]->pos.x});
                const auto [ly, hy] = std::minmax({v[0]->pos.y, v[1]->pos.y, v[2]->pos.y});
                const auto top_left = [](ImVec2 a, ImVec2 b) { return (a.y == b.y && b.x > a.x) || b.y < a.y; };
                for (int y = std::max(cy0, int(std::floor(ly))); y < std::min(cy1, int(std::ceil(hy))); ++y)
                    for (int x = std::max(cx0, int(std::floor(lx))); x < std::min(cx1, int(std::ceil(hx))); ++x) {
                        const ImVec2 p(x + 0.5f, y + 0.5f);
                        const float w[3] = {cross(v[1]->pos, v[2]->pos, p), cross(v[2]->pos, v[0]->pos, p), cross(v[0]->pos, v[1]->pos, p)};
                        bool in = true;
                        for (int k = 0; k < 3; ++k)
                            in &= w[k] > 0 || (w[k] == 0 && top_left(v[(k + 1) % 3]->pos, v[(k + 2) % 3]->pos));
                        if (!in) continue;
                        float c[4] = {}, tu = 0, tv = 0;
                        for (int k = 0; k < 3; ++k) {
                            const float q = w[k] / area;
                            for (int n = 0; n < 4; ++n) c[n] += q * float((v[k]->col >> (8 * n)) & 255) / 255.f;
                            tu += q * v[k]->uv.x, tv += q * v[k]->uv.y;
                        }
                        const float fx = tu * tex->Width - 0.5f, fy = tv * tex->Height - 0.5f;
                        const int ix = int(std::floor(fx)), iy = int(std::floor(fy));
                        float s00[4], s10[4], s01[4], s11[4];
                        texel(ix, iy, s00), texel(ix + 1, iy, s10), texel(ix, iy + 1, s01), texel(ix + 1, iy + 1, s11);
                        const float ax = fx - ix, ay = fy - iy;
                        for (int n = 0; n < 4; ++n)
                            c[n] *= (s00[n] * (1 - ax) + s10[n] * ax) * (1 - ay) + (s01[n] * (1 - ax) + s11[n] * ax) * ay;
                        float* o = &out.rgb[size_t(y * out.w + x) * 3];
                        for (int n = 0; n < 3; ++n) o[n] = c[n] * c[3] + o[n] * (1 - c[3]);
                    }
            }
        }
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    int w = 0, h = 0;
    if (std::sscanf(argv[2], "%dx%d", &w, &h) != 2) return 2;
    std::vector<float> back(size_t(w) * h * 3, 0.35f);
    if (argc > 3)
        if (FILE* f = std::fopen(argv[3], "rb")) {
            int bw = 0, bh = 0;
            if (std::fscanf(f, "P6 %d %d 255", &bw, &bh) == 2 && bw == w && bh == h) {
                std::fgetc(f);
                std::vector<u8> raw(size_t(w) * h * 3);
                if (std::fread(raw.data(), 1, raw.size(), f) == raw.size())
                    for (size_t i = 0; i < raw.size(); ++i) back[i] = raw[i] / 255.f;
            }
            std::fclose(f);
        }
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_HasGamepad;
    font_text = io.Fonts->AddFontFromFileTTF(UC_FONT_PATH, 18.0f);
    font_medium = io.Fonts->AddFontFromFileTTF(UC_FONT_MEDIUM_PATH, 24.0f);
    font_bold = io.Fonts->AddFontFromFileTTF(UC_FONT_BOLD_PATH, 24.0f);
    if (!std::getenv("NO_SERIF")) font_serif = io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/timesbd.ttf", 24.0f);
    io.DisplaySize = ImVec2(float(w), float(h));
    const auto frame = [&](const std::function<void()>& draw, const char* name) {
        ImGui::NewFrame();
        draw();
        ImGui::Render();
        Picture p{w, h, back};
        ImDrawData* data = ImGui::GetDrawData();
        if (name || (data->Textures && std::any_of(data->Textures->begin(), data->Textures->end(), [](ImTextureData* t) { return t->Status != ImTextureStatus_OK; }))) Draw(p, data);
        if (!name) return;
        const std::string path = std::string(argv[1]) + "/" + argv[2] + "_" + name + ".ppm";
        FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) return;
        std::fprintf(f, "P6 %d %d 255\n", w, h);
        std::vector<u8> raw(p.rgb.size());
        for (size_t i = 0; i < raw.size(); ++i) raw[i] = u8(std::clamp(p.rgb[i], 0.f, 1.f) * 255.f + 0.5f);
        std::fwrite(raw.data(), 1, raw.size(), f);
        std::fclose(f);
        std::printf("%s: %d vertices\n", path.c_str(), data->TotalVtxCount);
    };
    const auto settle = [&](int n) { for (int i = 0; i < n; ++i) { io.DeltaTime = 0.05f; frame(Menu, nullptr); } };
    const auto press = [&](ImGuiKey k, int times) {
        for (int i = 0; i < times; ++i) { io.AddKeyEvent(k, true); settle(1); io.AddKeyEvent(k, false); settle(1); }
        settle(12);
    };
    int failed = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s: %s\n", ok ? "ok" : "FAILED", what);
        failed += !ok;
    };
    const char* const groups[] = {"Screen", "Frame rate", "Anti-aliasing and upscaling", "HDR", "Textures and effects",
                                  "Battle", "Experience", "Resources", "Ambition Mode", "Officers", "Horses"};
    const auto all = [&](bool on) { for (const char* n : groups) UcMenuOpen::Set(n, on); };
    const auto is_open = [](const char* n) { return UcMenuOpen::Get(n, false); };
    const auto has = [](const std::vector<Row>& rows, const std::string& n) {
        return std::any_of(rows.begin(), rows.end(), [&](const Row& r) { return r.kind != Row::Kind::Group && r.label == n; });
    };
    auto& v = UcSettings::Get();
    v.aa_mode = UcSettings::AaDlaa;
    settle(20);
    frame(Menu, "1_display");
    frame([] { current_tab = 1; Menu(); }, nullptr), settle(12);
    frame(Menu, "2_game");
    current_tab = 0;
    all(false), settle(12);
    frame(Menu, "3_display_closed");
    const auto to = [&](const std::string& key) {
        for (int i = 0; i < 60 && selected_label[current_tab] != key; ++i) press(ImGuiKey_DownArrow, 1);
        return selected_label[current_tab] == key;
    };
    const char* const aa = "Anti-aliasing and upscaling";
    check(to(std::string("[] ") + aa), "down reaches the drop-down");
    press(ImGuiKey_RightArrow, 1);
    check(is_open(aa), "right opens");
    press(ImGuiKey_RightArrow, 1);
    check(is_open(aa), "right again leaves it open");
    frame(Menu, "4_display_aa");
    press(ImGuiKey_LeftArrow, 1);
    check(!is_open(aa), "left closes");
    // A drop-down and a row in it with the same name: the selection must not jump back.
    check(to("[] HDR"), "down reaches HDR");
    press(ImGuiKey_Enter, 1);
    check(is_open("HDR"), "Confirm opens");
    press(ImGuiKey_DownArrow, 1);
    check(selected_label[0] == "HDR", "down goes to the HDR row in it");
    press(ImGuiKey_Enter, 1);
    check(v.hdr && is_open("HDR"), "Confirm switches HDR and leaves the drop-down open");
    check(has(DisplayPage(), "HDR peak brightness"), "HDR on: its details show");
    press(ImGuiKey_Enter, 1);
    check(!v.hdr && !has(DisplayPage(), "HDR peak brightness"), "HDR off: they go");
    press(ImGuiKey_UpArrow, 1);
    check(selected_label[0] == "[] HDR", "up goes back to the drop-down");
    // The mouse on the drop-down: the rows are 46 units high; the glow is at the selected one.
    all(false), settle(12);
    {
        const float s = std::min(float(w) / 1920.0f, float(h) / 1080.0f);
        int at = -1;
        const auto rows = DisplayPage();
        for (size_t i = 0; i < rows.size(); ++i) if (rows[i].kind == Row::Kind::Group && rows[i].label == "HDR") at = int(i);
        const float y = (84.0f + 41.0f + 14.0f + 46.0f * (float(at) + 0.5f)) * s;
        const auto click = [&] {
            io.AddMousePosEvent(float(w) - 200.0f * s, y), settle(1);
            io.AddMouseButtonEvent(0, true), settle(1);
            io.AddMouseButtonEvent(0, false), settle(12);
        };
        click();
        check(is_open("HDR"), "a click opens");
        click();
        check(!is_open("HDR"), "a click closes");
        io.AddMousePosEvent(-1.0f, -1.0f), settle(2);
    }
    // Every page with everything open: no two rows the selection could mix up, nothing lost.
    all(true);
    for (int aa_mode = 0; aa_mode < UcSettings::AaCount; ++aa_mode) {
        v.aa_mode = aa_mode;
        for (const Tab& tab : tabs) {
            std::map<std::string, int> seen;
            for (const Row& row : tab.build()) if (++seen[RowKey(row)] == 2 && Selectable(row)) check(false, (std::string("twice on ") + tab.name + ": " + row.label).c_str());
        }
        std::string lost;
        const auto page = DisplayPage();
        for (const Row& row : DisplayTab()) if (row.enabled && !has(page, row.label)) lost += row.label + "; ";
        std::printf("not on DISPLAY with anti-aliasing %d: %s\n", aa_mode, lost.c_str());
    }
    v.aa_mode = UcSettings::AaDlaa;
    check(has(GameTab(), "Starting mount (Story / Musou)") && !has(CheatsPage(), "Starting mount (Story / Musou)"), "the start horse is on GAME, not on CHEATS");
    {
        const auto old = {CheatsTab(), AmbitionTab(), OfficersTab(), HorsesTab()};
        const auto page = CheatsPage();
        size_t before = 0, after = 0, stray = 0;
        for (const auto& rows : old) for (const Row& row : rows) before += row.kind != Row::Kind::Header;
        for (const Row& row : page) after += row.kind != Row::Kind::Group, stray += row.kind != Row::Kind::Group && !row.child;
        check(before == after && !stray, "every cheat row is in a drop-down");
        std::printf("cheats: %zu rows\n", after);
    }
    current_tab = 0, settle(12);
    frame(Menu, "5_display_all");
    current_tab = 4, settle(12);
    check(has(AdvancedTab(), "AA debug view") == false, "the test views are folded away");
    press(ImGuiKey_Enter, 1);
    check(has(AdvancedTab(), "AA debug view") && has(AdvancedTab(), "HDR test view"), "ADVANCED lists them with the switches");
    press(ImGuiKey_Enter, 1);
    v.debug_view = 1;
    check(has(AdvancedTab(), "AA debug view"), "a test view that is on can always be turned off");
    v.debug_view = 0;
    current_tab = 3;
    all(false), UcMenuOpen::Set("Horses", true), settle(12);
    frame(Menu, "6_cheats_horses");
    all(false), UcMenuOpen::Set("Battle", true), settle(12);
    frame(Menu, "7_cheats");
    // The settings file: written, forgotten, read again.
    all(false), UcMenuOpen::Set("Frame rate", true);
    {
        const std::string path = std::string(argv[1]) + "/open.ini";
        FILE* f = std::fopen(path.c_str(), "w");
        UcMenuOpen::Write(f), std::fclose(f);
        UcMenuOpen::changed.clear();
        f = std::fopen(path.c_str(), "r");
        char line[256];
        while (std::fgets(line, sizeof(line), f)) {
            std::string text = line;
            text.erase(text.find_last_not_of("\r\n") + 1);
            UcMenuOpen::Read(text.substr(0, text.find('=')), text.substr(text.find('=') + 1));
        }
        std::fclose(f);
        check(is_open("Frame rate") && !UcMenuOpen::Get("Screen", true) && UcMenuOpen::changed.size() == std::size(groups), "open and closed survive the settings file");
        check(!UcMenuOpen::Read("menu_banner", "1"), "other settings are left alone");
    }
    frame([] { DrawBanner(3.0f); }, "banner");
    std::printf("%d failed\n", failed);
    return failed != 0;
}
