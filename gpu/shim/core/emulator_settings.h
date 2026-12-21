// ucport: shadPS4 settings used by the video core, read once from UC_* environment
// variables (defaults match shadPS4 except the pipeline cache, which is on).
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string>
#include "common/types.h"

u32 UcDisplayRefreshHz(); // ucgpu.cpp: primary display refresh rate, 60 when unknown
namespace UcSettings { // ucport_settings.cpp
unsigned StartupVblankHz();
unsigned LiveFrameLimit();
const char* PresentMode();
}

enum GpuReadbacksMode : int { Disabled, Relaxed, Precise };

class EmulatorSettingsImpl {
public:
    static EmulatorSettingsImpl* GetInstance() { static EmulatorSettingsImpl s; return &s; }
    static bool Flag(const char* name, bool fallback) {
        const char* v = std::getenv(name);
        return v ? (v[0] == '1' || v[0] == 'y' || v[0] == 't') : fallback;
    }
    static long Number(const char* name, long fallback) {
        const char* v = std::getenv(name);
        return v ? std::strtol(v, nullptr, 10) : fallback;
    }
    s32 GetGpuId() { static const auto value = s32(Number("UC_GPU_ID", -1)); return value; }
    u32 GetInternalScreenWidth() { static const auto value = u32(Number("UC_INTERNAL_WIDTH", 1920)); return value; }
    u32 GetInternalScreenHeight() { static const auto value = u32(Number("UC_INTERNAL_HEIGHT", 1080)); return value; }
    // ucport: Immediate by default: NVIDIA holds Mailbox to the refresh rate in fullscreen (a 120 FPS
    // cap with the menu's Unlocked); the frame limit paces, VRR displays stay tear-free below it.
    // dw8port: Fifo instead with the V-Sync setting (or UC_PRESENT_MODE), UcSettings::PresentMode.
    std::string GetPresentMode() { return UcSettings::PresentMode(); }
    int GetRcasAttenuation() { static const auto value = int(Number("UC_RCAS_ATTENUATION", 250)); return value; }
    // ucport: Relaxed by default: without readbacks FaceGen reads stale GPU-written vertices
    // (vertex explosions); in Hunter's Nightmare it costs no measurable frame rate.
    u32 GetReadbacksMode() { static const auto value = u32(Number("UC_READBACKS", GpuReadbacksMode::Precise)) /* dw8port: precise by default (GPU-measured exposure) */; return value; }
    // ucport: above 60 FPS (menu frame rate cap, or UC_VBLANK_HZ=0) vblank runs at 480 Hz so a
    // finished frame is shown within ~2 ms instead of waiting for the next display-rate vblank,
    // and GetFrameLimit() caps the rate. An explicit UC_VBLANK_HZ above 0 is used as given,
    // without a limit (measurements). See UcSettings::StartupVblankHz / LiveFrameLimit.
    u32 GetVblankFrequency() {
        static const u32 value = UcSettings::StartupVblankHz();
        return value;
    }
    /// Frames per second the present thread lets through; 0 = no limit. Live: the menu's
    /// frame rate cap, or UC_FPS_LIMIT.
    u32 GetFrameLimit() { return UcSettings::LiveFrameLimit(); }
    bool IsCopyGpuBuffers() { static const auto value = Flag("UC_COPY_GPU_BUFFERS", false); return value; }
    bool IsDirectMemoryAccessEnabled() { static const auto value = Flag("UC_DIRECT_MEMORY_ACCESS", false); return value; }
    bool IsDumpShaders() { static const auto value = Flag("UC_DUMP_SHADERS", false); return value; }
    bool IsFsrEnabled() { static const auto value = Flag("UC_FSR1", false); return value; }
    bool IsHdrAllowed() { static const auto value = Flag("UC_HDR", false); return value; }
    bool IsNullGPU() { static const auto value = Flag("UC_NULL_GPU", false); return value; }
    bool IsPatchShaders() { return false; }
    bool IsPipelineCacheArchived() { return false; }
    bool IsPipelineCacheEnabled() { static const auto value = Flag("UC_PIPELINE_CACHE", true); return value; }
    bool IsRcasEnabled() { static const auto value = Flag("UC_RCAS", true); return value; }
    bool IsReadbackLinearImagesEnabled() { static const auto value = Flag("UC_READBACK_LINEAR", false); return value; }
    bool IsRenderdocEnabled() { return false; }
    bool IsShaderCollect() { return false; }
    bool IsUserfaultfdTracking() { return false; }
    bool IsVkCrashDiagnosticEnabled() { return false; }
    bool IsVkGuestMarkersEnabled() { static const auto value = Flag("UC_VK_MARKERS", false); return value; }
    bool IsVkHostMarkersEnabled() { static const auto value = Flag("UC_VK_MARKERS", false); return value; }
    bool IsVkValidationCoreEnabled() { return true; }
    bool IsVkValidationEnabled() { static const auto value = Flag("UC_VK_VALIDATION", false); return value; }
    bool IsVkValidationGpuEnabled() { return false; }
    bool IsVkValidationSyncEnabled() { static const auto value = Flag("UC_VK_VALIDATION_SYNC", false); return value; }
    // ucport co-op: online play through a shadNet server (UC_ONLINE=1, set by the launcher).
    static std::string Text(const char* name, const char* fallback) {
        const char* v = std::getenv(name);
        return v && v[0] ? v : fallback;
    }
    bool IsConnectedToNetwork() { static const auto value = Flag("UC_ONLINE", false); return value; }
    bool IsShadNetEnabled() { return IsConnectedToNetwork() && !shadnet_session_disabled.load(); }
    void SetShadNetSessionDisabled(bool v) { shadnet_session_disabled.store(v); }
    std::string GetShadNetServer() { return Text("UC_SHADNET_SERVER", "127.0.0.1:31313"); }
    std::string GetShadNetWebApiServer() { return Text("UC_SHADNET_WEBAPI", "http://127.0.0.1:31315"); }
    bool IsUPnPEnabled() { static const auto value = Flag("UC_UPNP", true); return value; }

private:
    std::atomic<bool> shadnet_session_disabled{false};
};
#define EmulatorSettings (*EmulatorSettingsImpl::GetInstance())
