// SPDX-License-Identifier: GPL-2.0-or-later
#include "ucport_settings.h"
#include "ucport_cheats.h"
#include "ucport_extras.h"
#include "ucport_game.h"
#include "ucport_menu_open.h"
#include "ucport_passes.h"

#include <algorithm>
#include <chrono>
#include <sys/stat.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

unsigned UcDisplayRefreshHz(); // ucgpu.cpp

namespace UcSettings {

namespace {

const char* Path() {
    const char* env = std::getenv("UC_CONFIG");
    return env && env[0] ? env : "ucport.ini";
}

float Clamp(float v, float lo, float hi) {
    return std::clamp(v, lo, hi);
}

void Set(Values& v, const std::string& key, const std::string& value) {
    const float f = float(std::atof(value.c_str()));
    const int i = std::atoi(value.c_str());
    if (key == "upscaler") {
        for (int u = 0; u < UpscalerCount; ++u) {
            if (value == UpscalerName(u)) {
                v.upscaler = u;
            }
        }
    } else if (key == "preset") {
        v.preset = std::clamp(i, 0, PresetCount - 1);
    } else if (key == "sharpen") {
        v.sharpen = i != 0;
    } else if (key == "sharpness") {
        v.sharpness = Clamp(f, 0.0f, 2.0f);
    } else if (key == "dlss_sharpness") {
        v.dlss_sharpness = Clamp(f, 0.0f, 1.0f);
    } else if (key == "dof_strength") {
        v.dof_strength = std::clamp(i, 0, 100);
    } else if (key == "anisotropic_filtering") {
        // 0 (the game's own), 2, 4, 8 or 16 samples.
        v.anisotropy = i >= 16 ? 4 : i >= 8 ? 3 : i >= 4 ? 2 : i >= 2 ? 1 : 0;
    } else if (key == "anti_aliasing") {
        v.aa_mode = (value == "fxaa" || value == "1") ? AaFxaa
                    : value == "taa"                  ? AaTaa
                    : value == "fsr3"                 ? AaFsr3
                    : value == "dlaa"                 ? AaDlaa
                                                      : AaOff;
    } else if (key == "taa_mode") {
        v.taa_mode = (value == "sharp" || value == "1") ? TaaSharp : TaaClassic;
    } else if (key == "hair_mask_test") { // only UC_HAIR_AA: older settings files have hair_aa=1
        v.hair_aa = i != 0;
    } else if (key == "hair_aa_strength") {
        v.hair_aa_strength = Clamp(f, 0.0f, 1.0f);
    } else if (key == "fov") {
        v.fov = std::clamp(i, 70, 150);
    } else if (key == "rage_aura") {
        UcCheats::AuraModeSetting() = value == "off"      ? UcCheats::AuraOff
                                      : value == "always" ? UcCheats::AuraAlways
                                                          : UcCheats::AuraInRage;
    } else if (key == "rage_aura_colour") {
        UcCheats::AuraColourSetting() = value == "blue" ? 1 : 0;
    } else if (key == "large_shaders") {
        v.large_shaders = std::clamp(i, 0, 1);
    } else if (key == "frame_pacing") {
        v.frame_pacing = std::clamp(i, 0, 1);
    } else if (key == "hd_textures") {
        v.hd_textures = i != 0;
    } else if (key == "dw3r_textures") {
        v.dw3r_textures = i != 0;
    } else if (key == "jitter") {
        v.jitter = i != 0;
    } else if (key == "reactive") {
        v.reactive = i != 0;
    } else if (key == "object_motion") {
        v.object_motion = i != 0;
    } else if (key == "reactive_scale") {
        v.reactive_scale = Clamp(f, 0.0f, 16.0f);
    } else if (key == "reactive_threshold") {
        v.reactive_threshold = Clamp(f, 0.0f, 1.0f);
    } else if (key == "reactive_max") {
        v.reactive_max = Clamp(f, 0.0f, 1.0f);
    } else if (key == "dlss_model") {
        for (int m = 0; m < DlssModelCount; ++m) {
            if (value == DlssModelNames[m]) v.dlss_model = m;
        }
    } else if (key == "frame_gen") {
        // dw8port: frame_gen=0|1 as well (1 = FSR 3.1, the provider for every graphics card).
        if (value == "0" || value == "1") {
            v.frame_gen = value == "1" ? FrameGenFsr3 : FrameGenOff;
        }
        for (int g = 0; g < FrameGenCount; ++g) {
            if (value == FrameGenName(g)) v.frame_gen = g;
        }
    } else if (key == "frame_gen_multiplier") {
        v.frame_gen_multiplier = std::clamp(i, 2, 4);
    } else if (key == "debug_view") {
        v.debug_view = std::clamp(i, 0, DebugViewCount - 1);
    } else if (key == "show_fps") {
        v.show_fps = i != 0;
    } else if (key == "no_dof") {
        v.no_dof = i != 0;
    } else if (key == "disabled_passes") {
        UcPasses::SetUserList(value);
    } else if (key.rfind("game_", 0) == 0) {
        for (int o = 0; o < UcGame::OptionCount; ++o) {
            if (key.substr(5) == UcGame::Options[o].key) {
                v.game_options[o] = i != 0;
            }
        }
    } else if (key == "fsr4_auto_exposure") {
        v.fsr4_auto_exposure = i != 0;
    } else if (key == "fsr4_invert_jitter") {
        v.fsr4_invert_jitter = i != 0;
    } else if (key == "model_lod") {
        v.model_lod = std::clamp(i, -2, 2);
    } else if (key == "live_resolution") {
        v.live_resolution = value == "auto" ? -1 : std::clamp(i, 0, 1);
    } else if (key == "frame_rate") {
        for (int r = 0; r < FrameRateCount; ++r) {
            if (value == (FrameRates[r] ? std::to_string(FrameRates[r]) : "unlocked")) {
                v.frame_rate = r;
            }
        }
    } else if (key == "vrr") {
        v.vrr = i != 0;
    } else if (key == "vsync") {
        v.vsync = i != 0;
    } else if (key == "hdr") {
        v.hdr = i != 0;
    } else if (key == "hdr_peak") {
        v.hdr_peak = i <= 0 ? 0 : std::clamp(i, 400, 10000);
    } else if (key == "hdr_paper_white") {
        v.hdr_paper_white = std::clamp(i, 80, 500);
    } else if (key == "hdr_highlights") {
        v.hdr_highlights = std::clamp(i, 0, 100);
    } else if (key == "hdr_gamma") {
        v.hdr_gamma = value == "srgb" ? 1 : 0;
    } else if (key == "hdr_view") {
        v.hdr_view = std::clamp(i, 0, 3);
    } else if (key == "fullscreen") {
        v.fullscreen = i != 0;
    } else if (key == "button_icons") {
        static constexpr const char* names[IconsCount] = {"auto", "playstation", "xbox", "switch", "playstation5"};
        for (int n = 0; n < IconsCount; ++n) {
            if (value == names[n]) {
                v.button_icons = n;
            }
        }
    } else if (key == "menu_banner") {
        v.menu_banner = i != 0;
    } else if (key == "menu_backdrop") {
        v.menu_backdrop = i != 0;
    } else if (key == "graphics_tab") {
        v.graphics_tab = i != 0;
    } else if (key == "output_res") {
        for (int r = 0; r < OutputCount; ++r) {
            if (value == std::to_string(OutputWidths[r]) + "x" + std::to_string(OutputHeights[r])) {
                v.output_res = r;
            }
        }
    } else if (key == "hud_layout") {
        // dw8port (ultrawide agent): the HUD on a non-16:9 output; read by boot.sh at start.
        for (int n = 0; n < HudLayoutCount; ++n) {
            if (value == HudLayoutNames[n]) {
                v.hud_layout = n;
            }
        }
    } else if (UcMenuOpen::Read(key, value)) {
        // dw8port: the in-game menu's drop-downs.
    } else if (UcExtras::SetSetting(key, value)) {
        // dw8port extras (ucport_extras.h): achievement notices, save backups, Discord.
    } else {
        for (int e = 0; e < EffectCount; ++e) {
            if (key == Effects[e].key) {
                v.effects[e] = i != 0;
            }
        }
    }
}

} // namespace

Values& Get() {
    static Values values;
    return values;
}

void Load() {
    auto& v = Get();
    for (int e = 0; e < EffectCount; ++e) {
        v.effects[e] = Effects[e].default_on;
    }
    if (FILE* file = std::fopen(Path(), "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file)) {
            std::string text{line};
            text.erase(text.find_last_not_of(" \t\r\n") + 1);
            const auto eq = text.find('=');
            if (text.empty() || text[0] == '#' || eq == std::string::npos) {
                continue;
            }
            Set(v, text.substr(0, eq), text.substr(eq + 1));
        }
        std::fclose(file);
        std::printf("Settings: %s\n", Path());
    }
    // Environment overrides (scripts, A/B tests).
    if (const char* env = std::getenv("UC_UPSCALER")) {
        v.upscaler = UpscalerOff;
        for (int u = 0; u < UpscalerCount; ++u) {
            if (std::strcmp(env, UpscalerName(u)) == 0) v.upscaler = u;
        }
    }
    const std::pair<const char*, const char*> env_keys[] = {
        {"UC_FSR_SHARPNESS", "sharpness"},        {"UC_JITTER", "jitter"},
        {"UC_REACTIVE", "reactive"},              {"UC_REACTIVE_SCALE", "reactive_scale"},
        {"UC_REACTIVE_THRESHOLD", "reactive_threshold"}, {"UC_REACTIVE_MAX", "reactive_max"},
        {"UC_UPSCALE_PRESET", "preset"},            {"UC_OBJECT_MOTION", "object_motion"},
        {"UC_NO_DOF", "no_dof"},                    {"UC_DISABLED_PASSES", "disabled_passes"},
        {"UC_AA", "anti_aliasing"},               {"UC_TAA_MODE", "taa_mode"},
        {"UC_HAIR_AA", "hair_mask_test"},                {"UC_HAIR_AA_STRENGTH", "hair_aa_strength"},
        {"UC_FRAME_GEN", "frame_gen"},              {"UC_FRAME_GEN_MULTIPLIER", "frame_gen_multiplier"},
        {"UC_HDR_OUTPUT", "hdr"},                   {"UC_HDR_DEBUG", "hdr_view"},
    };
    for (const auto& [env, key] : env_keys) {
        if (const char* value = std::getenv(env)) {
            Set(v, key, value);
        }
    }
    v.startup_preset = v.preset;
    // dw8port: the upscalers run only as native-resolution anti-aliasing (menu Anti-aliasing):
    // the file's upscaler is ignored. Frame generation (ucport_frame_gen.h) is the file's
    // frame_gen, off by default.
    v.upscaler = UpscalerOff;
    SyncAntiAliasing();
    v.startup_upscaler = v.upscaler;
    v.startup_object_motion = v.object_motion;
    v.startup_hair_aa = v.hair_aa;
    for (int e = 0; e < EffectCount; ++e) {
        v.startup_effects[e] = v.effects[e];
    }
    v.startup_model_lod = v.model_lod;
    v.startup_output_res = v.output_res;
    v.startup_hud_layout = v.hud_layout;
    v.startup_live_resolution = v.live_resolution;
    v.startup_frame_rate = v.frame_rate;
    v.startup_vrr = v.vrr;
    v.startup_vsync = v.vsync;
    v.startup_hdr = v.hdr;
    if (const char* env = std::getenv("UC_FULLSCREEN"); env && env[0]) {
        v.fullscreen = env[0] == '1';
    }
}

unsigned StartupVblankHz() {
    if (const char* env = std::getenv("UC_VBLANK_HZ"); env && env[0]) {
        const long hz = std::atol(env);
        return hz > 0 ? unsigned(hz) : 480u;
    }
    // Dynasty Warriors 8 times its game logic by the vblank (no frame-wait patch as for
    // Uncharted, which ran a fast 480 Hz vblank): it ran several times too fast. The PS4's 60 Hz.
    return 60u;
}

unsigned LiveFrameLimit() {
    if (const char* env = std::getenv("UC_FPS_LIMIT"); env && env[0]) {
        return unsigned(std::max(0L, std::atol(env)));
    }
    if (StartupVblankHz() <= 60) {
        return 0; // the vblank paces the game
    }
    // From the scripts: UC_VBLANK_HZ=0 caps at the display rate (at most 120), an explicit rate
    // runs without a limit (measurements).
    if (const char* env = std::getenv("UC_VBLANK_HZ"); env && env[0]) {
        return std::atol(env) > 0 ? 0u : std::min(UcDisplayRefreshHz(), 120u);
    }
    const int fps = FrameRates[Get().frame_rate];
    return unsigned(fps);
}

bool ObjectMotionAtStart() {
    static const bool on = [] {
        const auto& v = Get();
        const char* env = std::getenv("UC_OBJECT_MOTION_FG");
        return (v.object_motion && v.upscaler != UpscalerOff) ||
               (v.frame_gen != FrameGenOff && !(env && env[0] == '0'));
    }();
    return on;
}

const char* PresentMode() {
    if (const char* env = std::getenv("UC_PRESENT_MODE"); env && env[0]) {
        return env;
    }
    // dw8port: V-Sync shows each frame at a refresh (no tearing without G-Sync / FreeSync).
    // Off: Immediate, see EmulatorSettingsImpl::GetPresentMode.
    return Get().startup_vsync ? "Fifo" : "Immediate";
}

void ConfigureUpscalerSupport(bool fsr4, bool fsr411) {
    auto& v = Get();
    v.fsr4_supported = fsr4;
    v.fsr411_supported = fsr4 && fsr411;
    const int requested = v.upscaler;
    if ((requested == UpscalerFsr4 && !v.fsr4_supported) ||
        (requested == UpscalerFsr411 && !v.fsr411_supported)) {
        v.fsr4_problem = "GPU does not support the selected FSR 4 shaders; using FSR 3.1";
        std::printf("Upscaler: %s unsupported on this GPU; falling back to FSR 3.1 before the first frame\n",
                    UpscalerName(requested));
        v.upscaler = UpscalerFsr3;
    }
}

void SyncAntiAliasing() {
    auto& v = Get();
    const int aa = v.aa_mode.load(std::memory_order_relaxed);
    const int upscaler = aa == AaTaa    ? UpscalerTaa
                         : aa == AaFsr3 ? UpscalerFsr3
                         : aa == AaDlaa ? UpscalerDlss
                                        : UpscalerOff;
    if (v.upscaler.load(std::memory_order_relaxed) != upscaler) {
        v.upscaler.store(upscaler);
    }
}

bool UpscalingAvailable() {
    const int aa = Get().aa_mode.load(std::memory_order_relaxed);
    return aa == AaFsr3 || aa == AaDlaa;
}

void ConfigureDlssSupport(bool available, const char* problem) {
    auto& v = Get();
    v.dlss_supported = available;
    static std::string kept;
    kept = problem ? problem : "";
    v.dlss_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.upscaler == UpscalerDlss && !available) {
        std::printf("Upscaler: DLSS unavailable (%s); falling back to FSR 3.1\n",
                    kept.empty() ? "ucport_dlss.dll or nvngx_dlss.dll missing" : kept.c_str());
        v.upscaler = UpscalerFsr3;
    }
}

bool FixedRenderSession() {
    const char* size = std::getenv("UC_RENDER_RES");
    return size && size[0];
}

int RenderPreset() {
    const auto& v = Get();
    // dw8port: TAA (and no anti-aliasing) only at the native size; the menu keeps the choice.
    return FixedRenderSession() ? v.startup_preset :
        v.upscaler == UpscalerTaa || v.upscaler == UpscalerOff ? NativeAA : v.preset.load();
}

bool ResolutionNeedsRestart() {
    const auto& v = Get();
    // Uncharted: the render resolution is a patch applied at start (run_u1.sh reads output_res).
    if (v.output_res != v.startup_output_res || v.hud_layout != v.startup_hud_layout) {
        return true;
    }
    // dw8port: the frame rate is a game patch at start too (boot.sh reads frame_rate and vrr).
    if (v.frame_rate != v.startup_frame_rate || v.vrr != v.startup_vrr ||
        v.vsync != v.startup_vsync) {
        return true;
    }
    // (dw8port: anti-aliasing and upscaling presets are live, DLSS included.)
    // TAA needs the live path (native guest targets): run.sh selects it on restart.
    return FixedRenderSession() &&
        (v.preset != v.startup_preset || v.output_res != v.startup_output_res ||
         (v.upscaler == UpscalerOff) != (v.startup_upscaler == UpscalerOff) ||
         (v.upscaler == UpscalerTaa) != (v.startup_upscaler == UpscalerTaa));
}

namespace {
// The file's modification time last read or written here: PollFixes ignores the menu's own saves.
std::atomic<long long> seen{-1};

long long FileTime() {
    struct stat st {};
    return stat(Path(), &st) == 0 ? static_cast<long long>(st.st_mtime) : -1;
}
} // namespace

void PollFixes() {
    static auto next = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now < next) {
        return;
    }
    next = now + std::chrono::seconds(1);
    struct stat st {};
    if (stat(Path(), &st) != 0) {
        return;
    }
    const long long mtime = static_cast<long long>(st.st_mtime);
    if (seen < 0 || mtime == seen) {
        seen = mtime;
        return;
    }
    seen = mtime;
    FILE* file = std::fopen(Path(), "r");
    if (!file) {
        return;
    }
    auto& v = Get();
    bool dof_listed = false, passes_listed = false;
    // Game options not in the file are the game's own (on).
    for (auto& option : v.game_options) {
        option = true;
    }
    char line[1024];
    while (std::fgets(line, sizeof(line), file)) {
        std::string text{line};
        text.erase(text.find_last_not_of(" \t\r\n") + 1);
        const auto eq = text.find('=');
        if (text.empty() || text[0] == '#' || eq == std::string::npos) {
            continue;
        }
        const std::string key = text.substr(0, eq);
        if (key.rfind("game_", 0) == 0) {
            Set(v, key, text.substr(eq + 1));
            continue;
        }
        if (key == "no_dof" || key == "disabled_passes") {
            Set(v, key, text.substr(eq + 1));
            (key == "no_dof" ? dof_listed : passes_listed) = true;
        }
    }
    std::fclose(file);
    if (!dof_listed) {
        v.no_dof = false;
    }
    if (!passes_listed) {
        UcPasses::SetUserList("");
    }
    std::printf("Settings: %s changed: no_dof=%d disabled_passes=%s\n", Path(),
                int(v.no_dof.load()), UcPasses::UserList().c_str());
    // The passes of the last frame, for scripts that switch them one by one.
    for (const auto& pass : UcPasses::LastFrame()) {
        std::printf("Pass: %#llx %ux%u %s x%u%s\n", static_cast<unsigned long long>(pass.hash),
                    pass.width, pass.height, UcPasses::FormatName(pass.format), pass.count,
                    pass.targets > 1 ? " mrt" : "");
    }
}

void Save() {
    const auto& v = Get();
    FILE* file = std::fopen(Path(), "w");
    if (!file) {
        std::printf("Settings: cannot write %s\n", Path());
        return;
    }
    std::fprintf(file,
                 "# ucport settings (in-game menu: F10, Insert or L3+R3)\n"
                 "upscaler=%s\npreset=%d\nsharpen=%d\nsharpness=%.2f\njitter=%d\n"
                 "reactive=%d\nobject_motion=%d\nreactive_scale=%.2f\nreactive_threshold=%.2f\nreactive_max=%.2f\n"
                 "debug_view=%d\nshow_fps=%d\nfsr4_auto_exposure=%d\nfsr4_invert_jitter=%d\n",
                 UpscalerName(v.upscaler), v.preset.load(), int(v.sharpen.load()),
                 v.sharpness.load(), int(v.jitter.load()), int(v.reactive.load()),
                 int(v.object_motion.load()),
                 v.reactive_scale.load(), v.reactive_threshold.load(), v.reactive_max.load(),
                 v.debug_view.load(), int(v.show_fps.load()),
                 int(v.fsr4_auto_exposure.load()), int(v.fsr4_invert_jitter.load()));
    std::fprintf(file, "dlss_sharpness=%.2f\n", v.dlss_sharpness.load());
    std::fprintf(file, "dlss_model=%s\n",
                 DlssModelNames[std::clamp(v.dlss_model.load(), 0, DlssModelCount - 1)]);
    std::fprintf(file, "frame_gen=%s\nframe_gen_multiplier=%d\n", FrameGenName(v.frame_gen),
                 v.frame_gen_multiplier.load());
    std::fprintf(file, "dof_strength=%d\n", v.dof_strength.load());
    std::fprintf(file, "anisotropic_filtering=%d\n",
                 v.anisotropy.load() > 0 ? 1 << v.anisotropy.load() : 0);
    std::fprintf(file, "fov=%d\n", v.fov.load());
    {
        const int aura = UcCheats::AuraModeSetting().load();
        std::fprintf(file, "rage_aura=%s\nrage_aura_colour=%s\n",
                     aura == UcCheats::AuraOff      ? "off"
                     : aura == UcCheats::AuraAlways ? "always"
                                                    : "rage",
                     UcCheats::AuraColourSetting().load() ? "blue" : "red");
    }
    {
        static const char* const aa_names[AaCount] = {"off", "fxaa", "taa", "fsr3", "dlaa"};
        const int aa = v.aa_mode.load();
        std::fprintf(file, "anti_aliasing=%s\n", aa >= 0 && aa < AaCount ? aa_names[aa] : "off");
    }
    std::fprintf(file, "taa_mode=%s\n",
                 v.taa_mode.load() == TaaSharp ? "sharp" : "classic");
    std::fprintf(file, "large_shaders=%d\n", v.large_shaders.load());
    std::fprintf(file, "frame_pacing=%d\n", v.frame_pacing.load());
    std::fprintf(file, "hd_textures=%d\n", int(v.hd_textures.load()));
    std::fprintf(file, "dw3r_textures=%d\n", int(v.dw3r_textures.load()));
    std::fprintf(file, "vrr=%d\n", int(v.vrr.load()));
    std::fprintf(file, "vsync=%d\n", int(v.vsync.load()));
    std::fprintf(file, "hdr=%d\nhdr_peak=%d\nhdr_paper_white=%d\nhdr_highlights=%d\nhdr_gamma=%s\n",
                 int(v.hdr.load()), v.hdr_peak.load(), v.hdr_paper_white.load(),
                 v.hdr_highlights.load(), v.hdr_gamma.load() ? "srgb" : "2.2");
    // Read by patches.py at start.
    for (int e = 0; e < EffectCount; ++e) {
        std::fprintf(file, "%s=%d\n", Effects[e].key, int(v.effects[e].load()));
    }
    std::fprintf(file, "model_lod=%d\noutput_res=%dx%d\n", v.model_lod.load(),
                 OutputWidths[v.output_res], OutputHeights[v.output_res]);
    // dw8port (ultrawide agent): read by boot.sh with output_res (tools/dw8_patches.py hud=).
    std::fprintf(file, "hud_layout=%s\n", HudLayoutNames[std::clamp(v.hud_layout.load(), 0, HudLayoutCount - 1)]);
    // Read by run.sh at start.
    std::fprintf(file, "live_resolution=%s\n", v.live_resolution < 0 ? "auto"
                                                  : v.live_resolution ? "1" : "0");
    static constexpr const char* icon_names[IconsCount] = {"auto", "playstation", "xbox", "switch", "playstation5"};
    std::fprintf(file, "frame_rate=%s\nfullscreen=%d\nbutton_icons=%s\nmenu_backdrop=%d\n",
                 FrameRates[v.frame_rate] ? std::to_string(FrameRates[v.frame_rate]).c_str() : "unlocked",
                 int(v.fullscreen.load()), icon_names[v.button_icons], int(v.menu_backdrop.load()));
    // dw8port: read by boot.sh (the game patch, text and banners of the native menu entries).
    std::fprintf(file, "graphics_tab=%d\nmenu_banner=%d\n", int(v.graphics_tab.load()),
                 int(v.menu_banner.load()));
    // Uncharted fixes.
    std::fprintf(file, "no_dof=%d\ndisabled_passes=%s\n", int(v.no_dof.load()),
                 UcPasses::UserList().c_str());
    for (int o = 0; o < UcGame::OptionCount; ++o) {
        std::fprintf(file, "game_%s=%d\n", UcGame::Options[o].key,
                     int(v.game_options[o].load()));
    }
    UcMenuOpen::Write(file);
    UcExtras::SaveSettings(file); // dw8port extras: only keys that differ from the default
    std::fclose(file);
    seen = FileTime();
}

float PresetScale(int preset) {
    static constexpr float scales[PresetCount] = {1.0f, 1.3f, 1.5f, 1.7f, 2.0f, 3.0f};
    return scales[std::clamp(preset, 0, PresetCount - 1)];
}

const char* PresetName(int preset) {
    static constexpr const char* names[PresetCount] = {"Native AA", "Ultra Quality", "Quality", "Balanced",
                                                       "Performance", "Ultra Performance"};
    return names[std::clamp(preset, 0, PresetCount - 1)];
}

const char* FrameGenName(int frame_gen) {
    static constexpr const char* names[FrameGenCount] = {"off", "fsr3", "dlss"};
    return names[std::clamp(frame_gen, 0, FrameGenCount - 1)];
}

const char* UpscalerName(int upscaler) {
    static constexpr const char* names[UpscalerCount] = {"off", "fsr3", "fsr4", "fsr411", "taa", "dlss"};
    return names[std::clamp(upscaler, 0, UpscalerCount - 1)];
}

} // namespace UcSettings
