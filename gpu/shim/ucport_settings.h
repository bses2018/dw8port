// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: user settings changed at run time from the in-game menu (ucport_overlay.h) and kept
// in ucport.ini (UC_CONFIG overrides the path). Environment variables override the file at
// start. Readers load the atomics every frame; writers are the menu and Load().

#pragma once

#include <atomic>

namespace UcSettings {

enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerFsr4 = 2, UpscalerFsr411 = 3,
                      UpscalerTaa = 4, UpscalerDlss = 5, UpscalerCount };
/// FSR 4 v07 or FSR 4.1.1: the same inputs, settings and placement in the frame.
inline bool IsFsr4(int upscaler) {
    return upscaler == UpscalerFsr4 || upscaler == UpscalerFsr411;
}
/// dw8port: anti-aliasing on the finished scene before the HUD (ucport_overlay "Anti-aliasing").
/// TAA / FSR 3.1 / DLAA: temporal anti-aliasing of the HDR scene; they set `upscaler`
/// (SyncAntiAliasing). FSR 3.1 and DLSS also upscale: `preset` (menu "Upscaling") draws the 3D
/// scene below the output size; at Native AA they only anti-alias (DLSS is then DLAA).
enum AntiAliasing : int { AaOff = 0, AaFxaa = 1, AaTaa = 2, AaFsr3 = 3, AaDlaa = 4, AaCount };
enum Preset : int { NativeAA = 0, UltraQuality, Quality, Balanced, Performance, UltraPerformance, PresetCount };
/// Frame generation (vk_frame_generation.h): frames generated between two of the game's.
enum FrameGen : int { FrameGenOff = 0, FrameGenFsr3 = 1, FrameGenDlss = 2, FrameGenCount };
enum DebugView : int { DebugNone = 0, DebugReactive = 1, DebugMotion = 2, DebugHair = 3, DebugViewCount };
/// dw8port: the native TAA's resolve (taa.comp): Classic = the port's (bilinear un-jitter of the
/// current frame, bilinear history), Sharp = the current frame's own sample and a Catmull-Rom
/// history (no resampling blur).
enum TaaMode : int { TaaClassic = 0, TaaSharp = 1, TaaModeCount };

/// Game effects switched by the community patches at start (patches.py EFFECTS): ini key,
/// menu label, default (the game's own behaviour).
struct Effect {
    const char* key;
    const char* label;
    bool default_on;
};
inline constexpr Effect Effects[] = {
    {"effect_chromatic_aberration", "Хроматическая аберрация", true},
    {"effect_dof", "Глубина резкости (DoF)", true},
    {"effect_motion_blur", "Размытие в движении", true},
    {"effect_ssao", "Затенение SSAO", true},
    {"effect_game_aa", "Собственное сглаживание игры", true},
    {"effect_dynamic_shadows", "Тени от динамических источников", true},
    {"effect_ssr", "Отражения SSR (не было в игре)", false},
    {"skip_intro", "Пропуск заставок при запуске", false},
    {"debug_camera", "Свободная камера (Cross + L3)", false},
    {"debug_menu", "Debug menu (нужны файлы шрифтов)", false},
    {"cheat_no_death", "Чит: бессмертие (не ниже 1 HP)", false},
    {"cheat_stealth", "Чит: враги не замечают", false},
    {"cheat_silent", "Чит: враги не слышат", false},
    {"cheat_rally_no_decay", "Чит: Rally не угасает", false},
    {"cheat_enemy_control", "Чит: управление врагом (R3 / L3)", false},
    {"tweak_no_rally", "Без Rally (возврата HP)", false},
    {"tweak_camera_distance", "Камера дальше", false},
    {"tweak_no_camera_rotation", "Без автоповорота камеры", false},
    {"tweak_easy_run", "Бег с меньшим наклоном стика", false},
    {"tweak_ragdoll", "Физика тел как в Dark Souls", false},
};
inline constexpr int EffectCount = int(sizeof(Effects) / sizeof(Effects[0]));
/// Live output resolutions: the upscaler's output and the UI host targets.
/// dw8port (ultrawide agent): after the three 16:9 sizes, 21:9, 32:9 and 16:10 outputs; the
/// aspect's patches (Hor+ projection, HUD layout) come from tools/dw8_ultrawide.py via boot.sh.
inline constexpr int OutputWidths[] = {1920, 2560, 3840, 2560, 3440, 5120, 5120, 1920, 2560};
inline constexpr int OutputHeights[] = {1080, 1440, 2160, 1080, 1440, 2160, 1440, 1200, 1600};
inline constexpr int OutputCount = 9;
/// HUD layout on a non-16:9 output (ini hud_layout=centred|stretched; a patch at start).
enum HudLayout : int { HudCentred = 0, HudStretched, HudLayoutCount };
inline constexpr const char* HudLayoutNames[HudLayoutCount] = {"centred", "stretched"};
/// DLSS render presets (NVSDK_NGX_DLSS_Hint_Render_Preset): 0 = NVIDIA's default per mode
/// (K for DLAA/Quality/Balanced, M Performance, L Ultra Performance), then J, K, L, M, and
/// dw8port: F, the lighter CNN model (DLSS 3), for GPUs the transformer models load fully.
inline constexpr unsigned DlssModels[] = {0, 10, 11, 12, 13, 6};
inline constexpr const char* DlssModelNames[] = {"default", "j", "k", "l", "m", "f"};
inline constexpr int DlssModelCount = 6;
inline constexpr int OutputDefault = 0; ///< 1920x1080, the game's own size (no patch)
/// Frame rate caps (menu "Frame rate"), applied live by the present thread; 0 = unlocked.
/// dw8port: the game's own frame rate (its speed is tied to frames: the rate is a game patch at
/// start, tools/dw8_patches.py fps=); match the monitor's refresh rate.
inline constexpr int FrameRates[] = {30, 60, 90, 120, 144, 165, 240};
inline constexpr int FrameRateCount = 7;
/// The index of 60 FPS (the default): 30 is first for low-end PCs (the game's own 30 FPS step).
inline constexpr int FrameRate60 = 1;
/// dw8port: with G-Sync / VRR the game runs this many FPS below the chosen rate (no external cap).
inline constexpr int VrrMargin = 3;
/// Button glyphs drawn by the menu.
enum ButtonIcons : int { IconsAuto = 0, IconsPlayStation, IconsXbox, IconsSwitch, IconsPS5, IconsCount };

struct Values {
    std::atomic<int> upscaler{UpscalerFsr3};
    std::atomic<int> preset{NativeAA};
    std::atomic<bool> sharpen{true};
    std::atomic<float> sharpness{0.3f};
    /// dw8port: the same for DLSS, 0..1. Its own setting: DLSS 3.x+ no longer sharpens by itself,
    /// so 0 is the picture it always had here (TemporalUpscaler::ExtraSharpen does it).
    std::atomic<float> dlss_sharpness{0.0f};
    /// dw8port: depth of field strength, percent of the game's (0 = off; applied live).
    std::atomic<int> dof_strength{100};
    /// dw8port: forced anisotropic filtering: index into {game, 2x, 4x, 8x, 16x}; applied live.
    /// Default 16x (tested: clear gain on distant ground, finer textures).
    std::atomic<int> anisotropy{4};
    /// dw8port: the scene camera's field of view in percent of the game's (live, a patch cave).
    std::atomic<int> fov{100};
    /// dw8port: shaders too large to compile while the game waits (the fire effect's): 0 built
    /// in the background (drawn when ready), 1 skipped (never drawn, nothing compiled). Default
    /// Skip: the background build takes minutes of CPU and the effect pops in when it is done.
    std::atomic<int> large_shaders{1};
    /// dw8port: anti-aliasing mode (AntiAliasing), applied live; ini key anti_aliasing, env UC_AA.
    std::atomic<int> aa_mode{AaOff};
    /// dw8port: TAA resolve (TaaMode), applied live; ini taa_mode=classic|sharp, env UC_TAA_MODE.
    std::atomic<int> taa_mode{TaaClassic};
    /// dw8port: strand hair anti-ghosting: the hair pipelines write a mask (needs an AA mode at
    /// start; its own shader cache folder); TAA blends less history there, FSR 3.1 gets it as its
    /// transparency mask, DLAA as its bias mask (bridge ABI 3). ini hair_aa, env UC_HAIR_AA.
    std::atomic<bool> hair_aa{false}; // off for good; UC_HAIR_AA=1 only for tests
    /// dw8port: the mask value, 0..1 (1 = no history on hair at all). ini hair_aa_strength.
    std::atomic<float> hair_aa_strength{0.75f};
    std::atomic<int> frame_pacing{0};
    /// dw8port: textures/dw3r (ground made from the user's DW3 Remastered; tools/dw3r_ground.py).
    std::atomic<bool> dw3r_textures{false};
    std::atomic<bool> hd_textures{true}; ///< dw8port: textures/hd (larger UI/model textures) ///< dw8port: 0 locked to the vblank, 1 variable (VRR)
    std::atomic<bool> jitter{true};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{true};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    std::atomic<int> debug_view{DebugNone};
    std::atomic<bool> show_fps{false};
    std::atomic<bool> vrr{false}; ///< dw8port: G-Sync / VRR (VrrMargin below the frame rate)
    std::atomic<bool> vsync{false}; ///< dw8port: V-Sync (Fifo presentation; off: Immediate)
    /// dw8port: HDR output (ucport_hdr.h, vk_hdr.h). `hdr` applies at start (ini hdr, env
    /// UC_HDR_OUTPUT); the rest live. Peak in nits, 0 = the display's (Windows); paper white in
    /// nits (HUD, menus and SDR white); highlights 0..100 % (how far below SDR white the
    /// extended curve starts); gamma 0 = show the SDR part like a 2.2 display, 1 = sRGB.
    std::atomic<bool> hdr{false};
    std::atomic<int> hdr_peak{0};
    std::atomic<int> hdr_paper_white{200};
    std::atomic<int> hdr_highlights{50};
    std::atomic<int> hdr_gamma{0};
    std::atomic<int> hdr_view{0}; ///< test view (not saved): 1 split, 2 brightness map, 3 layer
    /// Uncharted fixes: no depth of field (its mask pass is cleared, ucport_passes.h).
    std::atomic<bool> no_dof{false};
    /// The game's own render options (ucport_game.h, same order): false forces one off.
    std::atomic<bool> game_options[3]{true, true, true};
    // FSR 4 checks (menu): the provider's auto exposure, the jitter sign it is given.
    std::atomic<bool> fsr4_auto_exposure{true};
    std::atomic<bool> fsr4_invert_jitter{false};
    std::atomic<int> active_render_width{1920}, active_render_height{1080};
    /// Applied at start (patches.py); the menu shows when a restart is needed.
    std::atomic<bool> effects[EffectCount]{};
    std::atomic<int> model_lod{0}; ///< -2 highest .. 2 lowest, 0 the game's
    std::atomic<int> output_res{OutputDefault}; ///< index into OutputWidths
    std::atomic<int> hud_layout{HudCentred};    ///< dw8port: HudLayout on a non-16:9 output
    /// Live resolution and preset changes (run.sh): 0 off by default (startup patch, fastest
    /// on the Steam Deck and older GPUs), -1 auto (strong discrete GPUs), 1 on. On restart.
    std::atomic<int> live_resolution{0};
    std::atomic<int> frame_rate{FrameRate60}; ///< index into FrameRates
    std::atomic<bool> fullscreen{false};     ///< borderless, on the window's display
    std::atomic<int> button_icons{IconsAuto};
    std::atomic<bool> menu_banner{true};     ///< dw8port: the start-up note naming the menu's keys
    std::atomic<bool> menu_backdrop{false};  ///< the collection's artwork behind the menu
    /// dw8port: the game's own Options > GRAPHICS and main menu > QUIT GAME entries
    /// (ucport_native_menu.h); boot.sh reads it, a change applies at the next launch.
    std::atomic<bool> graphics_tab{true};
    /// DLSS model (render preset): index into DlssModels; applied live (the feature is recreated).
    std::atomic<int> dlss_model{0};
    /// Frame generation: provider and output frames per game frame (2 = one generated frame,
    /// up to 4 with DLSS on RTX 50). dlssg_max_multiplier: 1 without DLSS Frame Generation.
    std::atomic<int> frame_gen{FrameGenOff};
    std::atomic<int> frame_gen_multiplier{2};
    std::atomic<int> dlssg_max_multiplier{1};
    std::atomic<const char*> frame_gen_problem{nullptr};
    /// Why FSR 4 cannot run (assets, device features), or null. Set by the renderer.
    std::atomic<const char*> fsr4_problem{nullptr};
    std::atomic<bool> fsr4_supported{false}, fsr411_supported{false};
    /// DLSS (ucport_dlss.dll, NVIDIA RTX) is ready, or why not (null before the device exists).
    std::atomic<bool> dlss_supported{false};
    std::atomic<const char*> dlss_problem{nullptr};

    /// Startup settings for the explicit UC_RENDER_RES compatibility patch only.
    int startup_preset = NativeAA;
    int startup_upscaler = UpscalerFsr3;
    bool startup_object_motion = true;
    bool startup_hair_aa = true;
    bool startup_effects[EffectCount]{};
    int startup_model_lod = 0;
    int startup_output_res = OutputDefault;
    int startup_hud_layout = HudCentred;
    int startup_live_resolution = 0;
    int startup_frame_rate = FrameRate60;
    bool startup_vrr = false;
    bool startup_vsync = false;
    bool startup_hdr = false;
};

Values& Get();

/// Reads the file, then the environment overrides. Called once at start.
void Load();
/// Checks the loaded choice before the first frame; unsupported FSR 4 uses FSR 3.1.
void ConfigureUpscalerSupport(bool fsr4, bool fsr411);
/// After device creation: DLSS availability; a DLSS setting falls back to FSR 3.1 without it.
void ConfigureDlssSupport(bool available, const char* problem);
/// Startup-patched scene dimensions cannot change until run.sh prepares a new image.
bool FixedRenderSession();
int RenderPreset();
bool ResolutionNeedsRestart();
/// Vblank rate for this session: UC_VBLANK_HZ, else 480 (fast; the frame cap paces the game).
unsigned StartupVblankHz();
/// Present-thread frame limit, live: UC_FPS_LIMIT, else the menu's cap (0 = none).
unsigned LiveFrameLimit();
/// dw8port: the swapchain's present mode: UC_PRESENT_MODE, else Fifo with the V-Sync setting
/// (as the game started), else Immediate.
/// dw8port: whether this session tracks the characters' own motion: object_motion with an
/// anti-aliasing mode, or frame generation, chosen at the start (UC_OBJECT_MOTION_FG=0: not for it).
bool ObjectMotionAtStart();
const char* PresentMode();
/// Writes the file (menu changes).
void Save();
/// dw8port: the upscaler and preset that the anti-aliasing choice stands for (each frame).
void SyncAntiAliasing();
/// dw8port: whether the anti-aliasing choice can upscale (FSR 3.1, DLSS).
bool UpscalingAvailable();
const char* FrameGenName(int frame_gen);
/// Uncharted fixes: re-reads no_dof and disabled_passes when the file changed (at most once a
/// second; called each frame), so they can be edited while the game runs.
void PollFixes();

/// Render resolution divisor of a preset (1.0 native, 1.5 quality, ...).
float PresetScale(int preset);
const char* PresetName(int preset);
const char* UpscalerName(int upscaler);

} // namespace UcSettings
