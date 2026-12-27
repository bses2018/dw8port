// SPDX-License-Identifier: GPL-2.0-or-later
#include "ucport_overlay.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <vector>

#include <SDL3/SDL.h>
#include "ucport_cheats.h"
#include "ucport_cutscene.h"
#include "ucport_extras.h"
#include "ucport_hdr.h"
#include "ucport_frame_gen.h"
#include "ucport_menu_open.h"
#include "ucport_native_menu.h"
#include "ucport_fps_probe.h"
#include "ucport_passes.h"
#include "ucport_aspect.h"
#include "ucport_settings.h"
#include "ucport_toggles.h"
#ifdef _WIN32
#include <windows.h> // GetWindowsDirectoryA (the menu's serif)
#endif
#include "imgui.h"
#include "imgui_internal.h" // ImRect
#include "imgui_impl_vulkan.h"
#include "video_core/renderer_vulkan/scene_resolution.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/sampler.h"
#include "video_core/texture_cache/tex_replace.h"

// Fonts, embedded: DejaVu Sans (Cyrillic; text entry, FPS counter; Bitstream Vera license) and
// Barlow Condensed Medium/Bold (the menu; SIL Open Font License), from third_party/fonts.
#define UC_EMBED_FONT(name, path)                                                                  \
    asm(".section .rdata,\"dr\"\n"                                                                 \
        ".balign 16\n"                                                                             \
        ".global " #name "\n" #name ":\n"                                                          \
        ".incbin \"" path "\"\n"                                                                   \
        ".global " #name "_end\n" #name "_end:\n"                                                  \
        ".text\n");                                                                                \
    extern "C" const unsigned char name[];                                                         \
    extern "C" const unsigned char name##_end[];
#ifndef _WIN32
#undef UC_EMBED_FONT
#define UC_EMBED_FONT(name, path)                                                                  \
    asm(".section .rodata\n"                                                                       \
        ".balign 16\n"                                                                             \
        ".hidden " #name "\n.global " #name "\n" #name ":\n"                                       \
        ".incbin \"" path "\"\n"                                                                   \
        ".hidden " #name "_end\n.global " #name "_end\n" #name "_end:\n"                           \
        ".previous\n");                                                                            \
    extern "C" const unsigned char name[];                                                         \
    extern "C" const unsigned char name##_end[];
#endif
UC_EMBED_FONT(uc_font_ttf, UC_FONT_PATH)
UC_EMBED_FONT(uc_font_medium_ttf, UC_FONT_MEDIUM_PATH)
UC_EMBED_FONT(uc_font_bold_ttf, UC_FONT_BOLD_PATH)

extern "C" void runtime_restart(void); // uncharted (probe.c)

namespace UcOverlay {

namespace {

std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
bool initialized = false;
std::atomic<bool> menu_open{false};
std::atomic<bool> native_page{false}; // dw8port: opened by the game's Options > GRAPHICS
std::atomic<int> native_page_frames{0};
bool mods_changed_flag = false; // the MODS tab changed the library: a restart applies it
bool mods_reload = false;
std::atomic<double> native_closing_until{0.0};
extern "C" void runtime_pad_press_cancel(void);
bool l3_down = false, r3_down = false;
bool dirty = false; // settings changed while open: saved shortly after (and on close)
std::chrono::steady_clock::time_point last_save{};
// The menu's drawing size (the swapchain extent): mouse positions are scaled to it from the
// window's own pixel size, which differs when the window does not fit the screen.
std::atomic<uint32_t> draw_width{0}, draw_height{0};
// The game's text dialog (SetTextEntry), guarded by imgui_mutex.
bool text_entry_active = false;
std::string text_entry_prompt, text_entry_text;
float base_scale = 1.0f;
std::string game_dir;
ImFont* font_text = nullptr;   // DejaVu Sans
ImFont* font_medium = nullptr; // Barlow Condensed Medium
ImFont* font_bold = nullptr;   // Barlow Condensed Bold

// Present rate for the FPS counter.
std::chrono::steady_clock::time_point last_present{};
float last_present_ms = 0.0f;
float frame_ms_avg = 0.0f;
// dw8port: frame generation: the game's own frames (not the generated ones), and when a
// generated frame was last shown.
std::chrono::steady_clock::time_point last_game_present{};
std::chrono::steady_clock::time_point last_generated_present{};
float game_ms_avg = 0.0f;

extern "C" void* runtime_patch_variable(std::uint64_t offset, std::uint64_t length);
// runtime_pad.c: keyboard and mouse bindings (KEYBOARD tab).
extern "C" {
int runtime_input_count(void);
const char* runtime_input_name(int action);
void runtime_input_describe(int action, int slot, char* out, int size);
void runtime_input_capture(int action, int slot);
int runtime_input_capturing(void);
void runtime_input_clear(int action, int slot);
void runtime_input_reset(void);
void runtime_input_get_mouse(int* look, float* sensitivity, int* invert_y);
void runtime_input_set_mouse(int look, float sensitivity, int invert_y);
}

/// The FOV scale in the game's patch cave (tools/dw8_patches.py FOV_SCALE), or nullptr when the
/// patches loaded do not have it.
// dw8port: variable frame pacing data in the fps cave (tools/dw8_patches.py FPS_DATA +0x10..+0x40):
// mode, logic frames, last tsc, tsc remainder, tsc per 60 Hz tick, 60 / tsc Hz, last dt, late frames.
struct PacingCave {
    std::uint32_t mode, frames;
    std::uint64_t last_tsc, acc_tsc, tick_tsc;
    float inv_tick, last_dt;
    std::uint32_t late;
};
static_assert(sizeof(PacingCave) == 0x30);
PacingCave* Pacing() {
    static std::atomic<PacingCave*> cave{nullptr};
    PacingCave* found = cave.load(std::memory_order_relaxed);
    if (!found) {
        found = static_cast<PacingCave*>(runtime_patch_variable(0x1122010, sizeof(PacingCave)));
        cave.store(found, std::memory_order_relaxed);
    }
    return found;
}

// Calibrates the TSC against the steady clock over the first 2 s of presents, then enables the
// hook's variable path (tick_tsc != 0); writes the menu's mode every present.
void UpdatePacing() {
    PacingCave* cave = Pacing();
    if (!cave) {
        return;
    }
    static std::uint64_t tsc0 = 0;
    static std::chrono::steady_clock::time_point t0;
    if (tsc0 == 0) {
        tsc0 = __builtin_ia32_rdtsc();
        t0 = std::chrono::steady_clock::now();
    } else if (std::atomic_ref<std::uint64_t>(cave->tick_tsc).load(std::memory_order_relaxed) == 0) {
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (seconds >= 2.0) {
            const double hz = double(__builtin_ia32_rdtsc() - tsc0) / seconds;
            std::atomic_ref<float>(cave->inv_tick).store(float(60.0 / hz));
            std::atomic_ref<std::uint64_t>(cave->tick_tsc).store(std::uint64_t(hz / 60.0));
            std::printf("Frame pacing: TSC %.0f MHz, variable pacing available\n", hz / 1e6);
        }
    }
    std::atomic_ref<std::uint32_t>(cave->mode)
        .store(std::uint32_t(UcSettings::Get().frame_pacing.load(std::memory_order_relaxed)),
               std::memory_order_relaxed);
}

float* FovScale() {
    // Looked up until found: the first frames can come before the game's patches are applied.
    static std::atomic<float*> scale{nullptr};
    float* found = scale.load(std::memory_order_relaxed);
    if (!found) {
        found = static_cast<float*>(runtime_patch_variable(0x1124140, 4));
        scale.store(found, std::memory_order_relaxed);
    }
    return found;
}

// The device the player used last: picks the glyphs when the icon style is Auto.
enum class Device : int { Keyboard, PlayStation, Xbox, Switch };
std::atomic<Device> last_device{Device::Keyboard};
// The glyph set of the controller used last (the game's own prompts stay on it while the keyboard
// is used); -1 until a button is pressed: then the first connected controller decides.
std::atomic<int> last_pad{-1};

// ---- Backdrop: the game's own sce_sys/pic0.dds (1920x1080 BC1), sampled directly ----------

struct Backdrop {
    vk::Image image;
    vk::DeviceMemory memory;
    vk::ImageView view;
    vk::Sampler sampler;
    VkDescriptorSet set = VK_NULL_HANDLE;
    u32 width = 0, height = 0;
} backdrop, game_font;

// Vulkan results without asserting: the backdrop is optional, a failure only skips it.
bool vk_ok = true;
template <typename T>
T Take(vk::ResultValue<T> r) {
    vk_ok &= r.result == vk::Result::eSuccess;
    return std::move(r.value);
}
void Take(vk::Result r) {
    vk_ok &= r == vk::Result::eSuccess;
}

u32 FindMemory(const Vulkan::Instance& instance, u32 bits, vk::MemoryPropertyFlags flags) {
    const auto props = instance.GetPhysicalDevice().getMemoryProperties();
    for (u32 i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    return UINT32_MAX;
}

// A DDS (legacy header, top mip) into a sampled image; block_size 8 = DXT1, 16 = DXT5.
void LoadDdsImage(const Vulkan::Instance& instance, const std::string& path, const char* fourcc,
                  vk::Format format, vk::DeviceSize block_size, Backdrop& backdrop) {
    std::vector<unsigned char> file;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        unsigned char chunk[65536];
        for (size_t n; (n = std::fread(chunk, 1, sizeof(chunk), f)) > 0;) {
            file.insert(file.end(), chunk, chunk + n);
        }
        std::fclose(f);
    }
    auto u32_at = [&](size_t offset) {
        u32 v;
        std::memcpy(&v, file.data() + offset, 4);
        return v;
    };
    const bool dx10 = file.size() >= 148 && std::memcmp(file.data() + 84, "DX10", 4) == 0;
    const size_t data_at = dx10 ? 148 : 128;
    if (file.size() < 128 || std::memcmp(file.data(), "DDS ", 4) != 0 ||
        (!dx10 && std::memcmp(file.data() + 84, fourcc, 4) != 0)) {
        std::printf("Overlay: no image (%s missing or not %s)\n", path.c_str(), fourcc);
        return;
    }
    const u32 height = u32_at(12), width = u32_at(16);
    // The mips the file holds (the top one when it is cut short).
    std::vector<vk::BufferImageCopy> copies;
    vk::DeviceSize size = 0;
    const u32 mips_in_file = std::max(u32_at(28), 1u);
    for (u32 m = 0; m < mips_in_file; ++m) {
        const u32 w = std::max(width >> m, 1u), h = std::max(height >> m, 1u);
        const vk::DeviceSize level = vk::DeviceSize((w + 3) / 4) * ((h + 3) / 4) * block_size;
        if (data_at + size + level > file.size()) {
            break;
        }
        copies.push_back({.bufferOffset = size,
                          .imageSubresource = {vk::ImageAspectFlagBits::eColor, m, 0, 1},
                          .imageExtent = {w, h, 1}});
        size += level;
    }
    if (width == 0 || height == 0 || copies.empty()) {
        std::printf("Overlay: menu backdrop %s is truncated\n", path.c_str());
        return;
    }
    const vk::Device device = instance.GetDevice();
    if (!(instance.GetPhysicalDevice().getFormatProperties(format).optimalTilingFeatures &
          vk::FormatFeatureFlagBits::eSampledImage)) {
        std::printf("Overlay: BC1 textures unsupported; no menu backdrop\n");
        return;
    }

    // Staging buffer with the top mip.
    vk_ok = true;
    vk::Buffer staging = Take(device.createBuffer({.size = size, .usage = vk::BufferUsageFlagBits::eTransferSrc}));
    const auto staging_req = device.getBufferMemoryRequirements(staging);
    vk::DeviceMemory staging_memory = Take(device.allocateMemory(
        {.allocationSize = staging_req.size,
         .memoryTypeIndex = FindMemory(instance, staging_req.memoryTypeBits,
                                       vk::MemoryPropertyFlagBits::eHostVisible |
                                           vk::MemoryPropertyFlagBits::eHostCoherent)}));
    Take(device.bindBufferMemory(staging, staging_memory, 0));
    if (void* mapped = Take(device.mapMemory(staging_memory, 0, size)); vk_ok && mapped) {
        std::memcpy(mapped, file.data() + data_at, size);
        device.unmapMemory(staging_memory);
    }

    backdrop.image = Take(device.createImage({
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = u32(copies.size()),
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled,
    }));
    const auto image_req = device.getImageMemoryRequirements(backdrop.image);
    backdrop.memory = Take(device.allocateMemory(
        {.allocationSize = image_req.size,
         .memoryTypeIndex = FindMemory(instance, image_req.memoryTypeBits,
                                       vk::MemoryPropertyFlagBits::eDeviceLocal)}));
    Take(device.bindImageMemory(backdrop.image, backdrop.memory, 0));
    if (!vk_ok) {
        std::printf("Overlay: menu backdrop: Vulkan allocation failed\n");
        return;
    }

    const vk::CommandPool pool = Take(device.createCommandPool(
        {.flags = vk::CommandPoolCreateFlagBits::eTransient,
         .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex()}));
    const vk::CommandBuffer cmd = Take(device.allocateCommandBuffers(
        {.commandPool = pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1}))[0];
    Take(cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
    const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, u32(copies.size()), 0, 1};
    vk::ImageMemoryBarrier to_copy{
        .srcAccessMask = {},
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = backdrop.image,
        .subresourceRange = range,
    };
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer,
                        {}, {}, {}, to_copy);
    cmd.copyBufferToImage(staging, backdrop.image, vk::ImageLayout::eTransferDstOptimal, copies);
    vk::ImageMemoryBarrier to_read = to_copy;
    to_read.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
    to_read.dstAccessMask = vk::AccessFlagBits::eShaderRead;
    to_read.oldLayout = vk::ImageLayout::eTransferDstOptimal;
    to_read.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                        vk::PipelineStageFlagBits::eFragmentShader, {}, {}, {}, to_read);
    Take(cmd.end());
    const vk::Fence fence = Take(device.createFence({}));
    {
        std::scoped_lock submit_lock{Vulkan::Scheduler::submit_mutex};
        const vk::SubmitInfo submit{.commandBufferCount = 1, .pCommandBuffers = &cmd};
        Take(instance.GetGraphicsQueue().submit(1, &submit, fence));
    }
    Take(device.waitForFences(fence, true, UINT64_MAX));
    device.destroyFence(fence);
    device.destroyCommandPool(pool);
    device.destroyBuffer(staging);
    device.freeMemory(staging_memory);

    backdrop.view = Take(device.createImageView({
        .image = backdrop.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = range,
    }));
    backdrop.sampler = Take(device.createSampler({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eLinear,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxLod = float(copies.size()),
    }));
    if (!vk_ok) {
        std::printf("Overlay: menu backdrop: upload failed\n");
        return;
    }
    backdrop.set = ImGui_ImplVulkan_AddTexture(backdrop.sampler, backdrop.view,
                                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    backdrop.width = width;
    backdrop.height = height;
    std::printf("Overlay: menu backdrop %ux%u from %s\n", width, height, path.c_str());
}

void LoadBackdrop(const Vulkan::Instance& instance) {
    if (!game_dir.empty()) {
        LoadDdsImage(instance, game_dir + "/sce_sys/pic0.dds", "DXT1", vk::Format::eBc1RgbUnormBlock, 8, backdrop);
    }
    // dw8port: the game's text font for the GRAPHICS page (the 4x copy of its atlas in textures/hd).
    if (const char* user = std::getenv("UC_GPU_USER_DIR"); user && *user) {
        const std::string font = std::string(user) + "/textures/hd/66e0518b135d5ea9_2048x256_hd4x.dds";
        if (FILE* f = std::fopen(font.c_str(), "rb")) {
            std::fclose(f);
            LoadDdsImage(instance, font, "DXT5", vk::Format::eBc3UnormBlock, 16, game_font);
        }
    }
}

// ---- Settings helpers ----------------------------------------------------------------------

// dw8port: the start-up banner's first frame; zero until the first present and when it is done.
std::chrono::steady_clock::time_point banner_from{};
bool banner_done = false;

void SetOpen(bool value) {
    if (menu_open.exchange(value) == value) {
        return;
    }
    ImGui::GetIO().MouseDrawCursor = value;
    if (value) {
        mods_reload = true; // the launcher or the files may have changed
    }
    if (!value && native_page.exchange(false)) {
        runtime_pad_press_cancel(); // the game's page under it closes too (its own cancel sound)
        native_closing_until = ImGui::GetTime() + 0.30; // our rows stay until it has
    }
    if (!value && dirty) {
        dirty = false;
        UcSettings::Save();
    }
}

ImGuiKey KeyFromSdl(SDL_Keycode key) {
    switch (key) {
    case SDLK_TAB: return ImGuiKey_Tab;
    case SDLK_LEFT: return ImGuiKey_LeftArrow;
    case SDLK_RIGHT: return ImGuiKey_RightArrow;
    case SDLK_UP: return ImGuiKey_UpArrow;
    case SDLK_DOWN: return ImGuiKey_DownArrow;
    case SDLK_PAGEUP: return ImGuiKey_PageUp;
    case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
    case SDLK_HOME: return ImGuiKey_Home;
    case SDLK_END: return ImGuiKey_End;
    case SDLK_DELETE: return ImGuiKey_Delete;
    case SDLK_BACKSPACE: return ImGuiKey_Backspace;
    case SDLK_SPACE: return ImGuiKey_Space;
    case SDLK_RETURN: return ImGuiKey_Enter;
    case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDLK_ESCAPE: return ImGuiKey_Escape;
    case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
    case SDLK_RCTRL: return ImGuiKey_RightCtrl;
    case SDLK_LSHIFT: return ImGuiKey_LeftShift;
    case SDLK_RSHIFT: return ImGuiKey_RightShift;
    case SDLK_LALT: return ImGuiKey_LeftAlt;
    case SDLK_RALT: return ImGuiKey_RightAlt;
    case SDLK_Q: return ImGuiKey_Q;
    case SDLK_E: return ImGuiKey_E;
    case SDLK_P: return ImGuiKey_P;
    default: return ImGuiKey_None;
    }
}

ImGuiKey KeyFromGamepad(u8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceDown;
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceRight;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

Device DeviceOf(SDL_JoystickID id) {
    SDL_Gamepad* pad = SDL_GetGamepadFromID(id);
    switch (pad ? SDL_GetGamepadType(pad) : SDL_GAMEPAD_TYPE_UNKNOWN) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5: return Device::PlayStation;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return Device::Switch;
    default: return Device::Xbox;
    }
}

/// The game prompts' glyph set for a controller (tex_replace.h).
int GlyphSetOf(SDL_JoystickID id) {
    SDL_Gamepad* pad = SDL_GetGamepadFromID(id);
    switch (pad ? SDL_GetGamepadType(pad) : SDL_GAMEPAD_TYPE_UNKNOWN) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4: return VideoCore::TexReplace::GlyphsPlayStation;
    case SDL_GAMEPAD_TYPE_PS5: return VideoCore::TexReplace::GlyphsPS5;
    default: break;
    }
    return DeviceOf(id) == Device::Switch ? VideoCore::TexReplace::GlyphsSwitch
                                          : VideoCore::TexReplace::GlyphsXbox;
}

// A mouse position in window coordinates, in the menu's drawing pixels.
ImVec2 MousePos(SDL_WindowID id, float x, float y) {
    SDL_Window* window = SDL_GetWindowFromID(id);
    int w = 0, h = 0;
    if (!window || !SDL_GetWindowSizeInPixels(window, &w, &h) || w <= 0 || h <= 0) {
        return ImVec2(x, y);
    }
    const float density = SDL_GetWindowPixelDensity(window) > 0.0f ? SDL_GetWindowPixelDensity(window)
                                                                   : 1.0f;
    const uint32_t dw = draw_width, dh = draw_height;
    const float sx = dw ? float(dw) / float(w) : 1.0f;
    const float sy = dh ? float(dh) / float(h) : 1.0f;
    return ImVec2(x * density * sx, y * density * sy);
}

// Renderer optimizations that may read guest memory too early or miss CPU writes (the
// flickering characters/guns hunt): switched through UC_TOGGLE_FILE, applied within 250 ms.
struct Optimization {
    std::uint64_t bit;
    const char* label;
};
constexpr Optimization suspect_optimizations[] = {
    // dw8port: the renderer optimizations Dynasty Warriors 8 runs with (src/runtime_memory.c:
    // caches and memos, the threaded draw pipeline), for diagnosis. The copy/upload group breaks
    // this game's textures and stays off; the Uncharted switches are gone.
    {UcToggle::ThreadedRecording, "Threaded Vulkan recording"},
    {UcToggle::DrawPipeline, "Draw pipeline"},
    {UcToggle::DrawPreparation, "Draw preparation"},
    {UcToggle::PreparedResources, "Prepared resources"},
    {UcToggle::EarlyDrawInputs, "Early draw inputs"},
    {UcToggle::ConstantRing, "Constant ring"},
    {UcToggle::RecordPrefetch, "Record prefetch"},
    {UcToggle::RenderStateMemo, "Render state memo"},
    {UcToggle::TextureSetMemo, "Texture set memo"},
    {UcToggle::RegionCache, "Region cache"},
    {UcToggle::PageTrackingEarlyExit, "Page tracking early exit"},
    {UcToggle::PipelinedAsyncCompute, "Pipelined async compute"},
    // dw8port: does nothing when the game was started with UC_SHARED_ORDER=0.
    {UcToggle::SharedOrderOff, "Fence order for shared memory (off: fire can flash white)"},
};

void SetDisabledOptimizations(std::uint64_t value) {
    if (const char* path = std::getenv("UC_TOGGLE_FILE"); path && path[0]) {
        if (FILE* file = std::fopen(path, "w")) {
            std::fprintf(file, "%llu\n", static_cast<unsigned long long>(value));
            std::fclose(file);
            return;
        }
    }
    __atomic_store_n(&runtime_disabled_optimizations, value, __ATOMIC_RELEASE);
}

bool EnvSet(const char* name) {
    const char* value = std::getenv(name);
    return value && value[0];
}

/// The frame rate cap is set by the launch script (UNCAPPED=1, FPS_LIMIT) instead of the menu.
bool FrameRateFromScript() {
    return EnvSet("UC_VBLANK_HZ") || EnvSet("UC_FPS_LIMIT");
}

bool NeedsRestart() {
    const auto& s = UcSettings::Get();
    bool restart = mods_changed_flag || s.object_motion != s.startup_object_motion ||
                   s.hair_aa != s.startup_hair_aa ||
                   s.live_resolution != s.startup_live_resolution ||
                   s.hdr != s.startup_hdr || // dw8port: the swapchain's format is chosen at start
                   UcSettings::ResolutionNeedsRestart();
    return restart;
}

// ---- Menu model: a tab is a list of rows, rebuilt each frame -------------------------------

struct Row {
    enum class Kind { Toggle, Choice, Action, Header, Slider, Group };
    Kind kind = Kind::Toggle;
    std::string label;
    std::string help;
    bool enabled = true;
    std::string badge; // small note after the label: "RESTART", "SOON", ...
    // Toggle
    std::function<bool()> get_on;
    std::function<void(bool)> set_on;
    // Choice
    std::vector<std::string> options;
    int index = 0;
    std::function<void(int)> choose;
    std::function<bool(int)> allowed; // options that can be picked (all when empty)
    // Action
    std::function<void()> action;
    std::function<void(int)> action_dir; // dw8port: with the direction (left -1, confirm 0, right 1)
    std::string value;                   // dw8port: shown instead of SELECT (key bindings)
    // Slider (dw8port): `value` is shown beside the bar; `mark` is the game's own value.
    float low = 0.0f, high = 1.0f, step = 1.0f, at = 0.0f, mark = 0.0f;
    std::function<void(float)> slide;
    // Group (dw8port): a drop-down. `value` is shown while it is closed; its rows follow it.
    bool open = false;
    bool child = false; // stands in a group
    std::string longest_help; // of the group's rows, open or not: the help box keeps its height
};

Row Header(const char* label) {
    Row row;
    row.kind = Row::Kind::Header;
    row.label = label;
    row.enabled = false;
    return row;
}

// dw8port: drop-downs (which are open: ucport_menu_open.h, kept in the settings file).
Row Group(const char* name, const char* help, bool starts_open, std::string summary) {
    Row row;
    row.kind = Row::Kind::Group;
    row.label = name;
    row.help = help;
    row.open = UcMenuOpen::Get(name, starts_open);
    row.value = std::move(summary);
    row.set_on = [key = std::string(name), open = row.open](bool on) {
        if (on != open) {
            UcMenuOpen::Set(key, on);
            dirty = true;
        }
    };
    return row;
}

/// The group's heading, then its rows when it is open.
void AddGroup(std::vector<Row>& to, Row group, std::vector<Row> rows) {
    if (rows.empty()) {
        return;
    }
    const bool open = group.open;
    for (const Row& row : rows) {
        if (row.help.size() > group.longest_help.size()) {
            group.longest_help = row.help;
        }
    }
    to.push_back(std::move(group));
    for (auto& row : rows) {
        if (open) {
            row.child = true;
            to.push_back(std::move(row));
        }
    }
}

/// Takes the named rows out of `from`, in this order.
std::vector<Row> Take(std::vector<Row>& from, std::initializer_list<const char*> names) {
    std::vector<Row> out;
    for (const char* name : names) {
        for (size_t i = 0; i < from.size(); ++i) {
            if (from[i].label == name) {
                out.push_back(std::move(from[i]));
                from.erase(from.begin() + std::ptrdiff_t(i));
                break;
            }
        }
    }
    return out;
}

/// What a row is set to, for a closed group.
std::string ValueOf(const std::vector<Row>& rows, const char* name) {
    for (const Row& row : rows) {
        if (row.label == name) {
            return row.kind == Row::Kind::Toggle ? (row.get_on() ? "On" : "Off") : row.kind == Row::Kind::Choice ? row.options[row.index] : row.value;
        }
    }
    return {};
}

Row Toggle(const char* label, std::atomic<bool>& value, const char* help) {
    Row row;
    row.label = label;
    row.help = help;
    row.get_on = [&value] { return value.load(); };
    row.set_on = [&value, label](bool on) {
        value = on;
        dirty = true;
        std::printf("Menu: \"%s\" -> %d\n", label, int(on));
    };
    return row;
}

Row Choice(const char* label, std::vector<std::string> options, std::atomic<int>& value,
           const char* help, std::function<int(int)> to_value = {},
           std::function<int(int)> from_value = {}) {
    Row row;
    row.kind = Row::Kind::Choice;
    row.label = label;
    row.help = help;
    row.options = std::move(options);
    const int current = value.load();
    row.index = std::clamp(from_value ? from_value(current) : current, 0, int(row.options.size()) - 1);
    row.choose = [&value, label, to_value, names = row.options](int i) {
        value = to_value ? to_value(i) : i;
        dirty = true;
        std::printf("Menu: \"%s\" -> %s\n", label, names[i].c_str());
    };
    return row;
}

Row Action(const char* label, const char* help, std::function<void()> action) {
    Row row;
    row.kind = Row::Kind::Action;
    row.label = label;
    row.help = help;
    row.action = std::move(action);
    return row;
}

Row Soon(const char* label, const char* value, const char* help) {
    Row row;
    row.kind = Row::Kind::Choice;
    row.label = label;
    row.help = help;
    row.options = {value};
    row.enabled = false;
    row.badge = "SOON";
    return row;
}

void AddRestartRow(std::vector<Row>& rows) {
    if (!NeedsRestart()) {
        return;
    }
    Row restart = Action("Apply and restart the game",
                         "Some of the changes below take effect when the game starts. Saves "
                         "the settings and restarts the game now (unsaved progress is lost).",
                         [] {
                             UcSettings::Save();
                             runtime_restart();
                         });
    rows.push_back(std::move(restart));
}

std::vector<Row> EffectsTab();
std::vector<Row> GraphicsTab();
#include "ucport_hdr_menu.inc" // dw8port: AddHdrRows (HDR rows of the DISPLAY tab)
#include "ucport_frame_gen_menu.inc" // dw8port: AddFrameGenRows (frame generation row)

std::vector<Row> DisplayTab() {
    auto& s = UcSettings::Get();
    std::vector<Row> rows;
    AddRestartRow(rows);
    rows.push_back(Toggle("Fullscreen", s.fullscreen,
                          "Borderless fullscreen on the display the window is on."));
    // dw8port (ultrawide agent): the 21:9 / 32:9 / 16:10 sizes get the aspect patches
    // (tools/dw8_ultrawide.py via boot.sh); the order matches UcSettings::OutputWidths.
    Row res = Choice("Resolution",
                     {"1920x1080 (1080p, original)", "2560x1440 (1440p)", "3840x2160 (4K)",
                      "2560x1080 (21:9)", "3440x1440 (21:9)", "5120x2160 (21:9)",
                      "5120x1440 (32:9)", "1920x1200 (16:10)", "2560x1600 (16:10)"},
                     s.output_res,
                     "The size of the finished picture, HUD and text included. The 3D scene is "
                     "drawn at this size too, unless Upscaling (below) draws it smaller. Higher "
                     "looks sharper and costs GPU time. "
                     "21:9, 32:9 and 16:10 sizes widen the 3D view (no stretching) and lay the HUD "
                     "out as chosen below; on a 16:9 screen they show letterboxed (a test). "
                     "Applied after a restart.");
    if (UcSettings::ResolutionNeedsRestart()) {
        res.badge = "RESTART";
    }
    rows.push_back(std::move(res));
    {
        Row hud = Choice("HUD on wide screens", {"Centered (16:9 area)", "Stretched"}, s.hud_layout,
                         "Only for a 21:9, 32:9 or 16:10 resolution. Centered keeps the HUD, menus, "
                         "subtitles and movies at their 16:9 proportions in the middle of the screen "
                         "(bars beside menus and movies; the 3D view fills the width). Stretched "
                         "spreads the game's 1920x1080 layout over the whole screen. Applied after "
                         "a restart.");
        if (UcAspect::IsSixteenNine()) {
            hud.badge = "Only for wide or 16:10 sizes";
        } else if (s.hud_layout != s.startup_hud_layout) {
            hud.badge = "RESTART";
        }
        rows.push_back(std::move(hud));
    }
    std::vector<std::string> rates;
    for (int r = 0; r < UcSettings::FrameRateCount; ++r) {
        const int fps = UcSettings::FrameRates[r];
        rates.push_back(fps == 60   ? "60 FPS (original)"
                        : fps == 30 ? "30 FPS (low-end PCs)"
                        : fps       ? std::to_string(fps) + " FPS"
                                    : "Unlocked");
    }
    // dw8port: the game's frame rate is a patch at start (its speed is tied to frames).
    Row rate = Choice("Frame rate", rates, s.frame_rate,
                      "The game's own frame rate: it runs at exactly this rate with its speed, "
                      "timers and animations scaled to match. Pick your monitor's refresh rate; "
                      "a rate the PC cannot hold slows the game down. Applied after a restart.");
    if (s.frame_rate != s.startup_frame_rate) {
        rate.badge = "RESTART";
    }
    if (FrameRateFromScript() && !EnvSet("DW8_FRAME_RATE_SETTING")) {
        rate.enabled = false;
        rate.options = {"Set by the launch script"};
        rate.index = 0; // the only option
        rate.help = "UC_VBLANK_HZ / UC_FPS_LIMIT (UNCAPPED=1, FPS_LIMIT in run_u1.sh) set the "
                    "frame rate for this session. Launch without them to use this setting.";
    }
    rows.push_back(std::move(rate));
    {
        const std::string margin = std::to_string(UcSettings::VrrMargin);
        Row vrr = Toggle("G-Sync / VRR", s.vrr,
                         ("For G-Sync, FreeSync or other variable refresh: the game runs " +
                          margin + " FPS below the frame rate above (117 at 120), so it stays in "
                                   "the variable-refresh range. No external FPS cap is needed. "
                                   "Applied after a restart.")
                             .c_str());
        if (s.vrr != s.startup_vrr) {
            vrr.badge = "RESTART";
        }
        rows.push_back(std::move(vrr));
        Row vsync = Toggle("V-Sync", s.vsync,
                           "Shows each frame at a display refresh, so the picture never tears. "
                           "Turn it on unless your driver forces V-Sync or you use G-Sync / "
                           "FreeSync without tearing. Set the frame rate to your refresh rate: a "
                           "higher one slows the game down. Applied after a restart.");
        if (s.vsync != s.startup_vsync) {
            vsync.badge = "RESTART";
        }
        rows.push_back(std::move(vsync));
    }
    AddHdrRows(rows); // dw8port: HDR output (ucport_hdr_menu.inc)
    {
        // dw8port: variable frame pacing (tools/dw8_patches.py FPS_VAR; the presenter flips late
        // frames at once).
        Row pacing = Choice("Frame pacing", {"Locked", "Variable (VRR)"}, s.frame_pacing,
                            "Locked: every frame waits for a refresh, so a frame that misses one "
                            "waits for the next (a 10 ms frame runs at 58 FPS). Variable: a late "
                            "frame is shown as soon as it is ready and the game advances by the "
                            "real time, for G-Sync / FreeSync displays (tears on fixed-refresh "
                            "ones). Frames that make the refresh are unchanged. Applied live.");
        if (!Pacing()) {
            pacing.enabled = false;
            pacing.badge = "120 FPS ONLY";
        }
        rows.push_back(std::move(pacing));
    }
    AddFrameGenRows(rows); // dw8port: frame generation (ucport_frame_gen_menu.inc)
    rows.push_back(Choice("Anisotropic filtering", {"Game", "2x", "4x", "8x", "16x"}, s.anisotropy,
                          "Keeps ground and wall textures sharp into the distance and at shallow "
                          "angles. Game uses the original setting; 16x is the PC standard and costs "
                          "very little on a modern graphics card. Applied live."));
    {
        // dw8port: usable only with a set the launcher built from the player's game files
        // (TexReplace::HasHd); without one the game runs as with HD off and the row shows Off.
        const bool built = VideoCore::TexReplace::HasHd();
        Row hd = Toggle("HD textures", s.hd_textures,
                        built ? "Larger menu, HUD, banner and text textures, made on this PC from "
                                "your game files by the launcher's Build HD textures. Off uses the "
                                "game's originals and less video memory. Applied live."
                              : "Build HD textures in the launcher first (Game folder page, "
                                "Build HD textures): they are made on this PC from your own game "
                                "files. Until then the game uses its original textures.");
        if (!built) {
            hd.enabled = false;
            hd.badge = "BUILD IN LAUNCHER";
            hd.get_on = [] { return false; };
        }
        rows.push_back(std::move(hd));
    }
    // dw8port: only when tools/dw3r_ground.py has made the set from the user's own DW3 Remastered.
    if (VideoCore::TexReplace::HasDw3r()) {
        rows.push_back(Toggle("DW3 Remastered ground", s.dw3r_textures,
                              "Battlefield ground (dirt, gravel, grass) made from your DYNASTY "
                              "WARRIORS 3: Complete Edition Remastered install: photo-scanned "
                              "ground in DW8's colours. Applied live."));
    }
    rows.push_back(Toggle("Show FPS", s.show_fps, "Frame rate counter in the top-right corner."));
    // dw8port: the former Effects and Graphics tabs.
    for (auto& row : EffectsTab()) {
        rows.push_back(std::move(row));
    }
    for (auto& row : GraphicsTab()) {
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<Row> GraphicsTab() {
    std::vector<Row> rows;
    // dw8port: FXAA 3.11 on the finished scene before the HUD (vk_temporal_upscaler.cpp RunFxaa);
    // TAA / FSR 3.1 / DLAA: temporal anti-aliasing of the HDR scene at native resolution, with
    // the camera from the G-buffer constants (CameraMotion::OnDw8Constants).
    {
        std::vector<std::string> modes = {"Off", "FXAA", "TAA", "FSR 3.1", "DLSS / DLAA"};
        if (!UcSettings::Get().dlss_supported) {
            modes.back() = "DLSS (FSR 3.1 here)";
        }
        rows.push_back(Choice("Anti-aliasing", std::move(modes), UcSettings::Get().aa_mode,
                              "Smooths jagged edges on the 3D scene; the HUD and text stay sharp. "
                              "FXAA: a cheap filter for any graphics card, slightly soft. TAA, "
                              "FSR 3.1 (any card) and DLSS (NVIDIA RTX) also smooth shimmering "
                              "edges and fine detail over several frames; fast-moving characters "
                              "can ghost slightly. FSR 3.1 and DLSS can also upscale, see the next "
                              "row; at full size DLSS is DLAA. Applied live."));
        {
            auto& v = UcSettings::Get();
            const int output = v.startup_output_res;
            const u32 out_w = u32(UcSettings::OutputWidths[output]);
            const u32 out_h = u32(UcSettings::OutputHeights[output]);
            std::vector<std::string> sizes;
            for (int p = 0; p < UcSettings::PresetCount; ++p) {
                const auto size = Vulkan::SceneResolution::ForPreset(p, {out_w, out_h});
                sizes.push_back(p == UcSettings::NativeAA
                                    ? std::string{"Off (full size)"}
                                    : std::string{UcSettings::PresetName(p)} + " " +
                                          std::to_string((size.width * 100 + out_w / 2) / out_w) +
                                          "% (" + std::to_string(size.width) + "x" +
                                          std::to_string(size.height) + ")");
            }
            Row up = Choice("Upscaling", std::move(sizes), v.preset,
                            "Draws the 3D scene at a percentage of your resolution (width and height) and rebuilds the full "
                            "picture from several frames: more FPS when the graphics card is the "
                            "limit. The HUD and text stay at full size. Ultra Quality looks closest "
                            "to full size; Ultra Performance is for 4K only. Off looks best. Needs "
                            "Anti-aliasing = FSR 3.1 or DLSS. Not in 2-player split screen. "
                            "Applied live.");
            up.enabled = UcSettings::UpscalingAvailable();
            if (!up.enabled) {
                up.badge = "Needs FSR 3.1 or DLSS";
            }
            rows.push_back(std::move(up));
        }
        {
            // dw8port: one row for the method in use; each keeps its own value.
            auto& v = UcSettings::Get();
            const bool dlss = v.aa_mode == UcSettings::AaDlaa && v.dlss_supported;
            auto& strength = dlss ? v.dlss_sharpness : v.sharpness;
            Row sharp;
            sharp.kind = Row::Kind::Slider;
            sharp.label = "Sharpness";
            sharp.help = "Sharpens the 3D scene after DLSS or FSR 3.1 (AMD's RCAS filter); the HUD is "
                         "left alone. DLSS and FSR each remember their own value. Too much makes edges "
                         "glow and shimmer. The mark is the default (DLSS 0%, FSR 30%); Confirm goes "
                         "back to it. Applied live.";
            sharp.low = 0.0f;
            sharp.high = 100.0f;
            sharp.step = 5.0f;
            sharp.mark = dlss ? 0.0f : 30.0f;
            sharp.at = std::clamp(std::round(strength.load() * 100.0f), 0.0f, 100.0f);
            if (!dlss && !v.sharpen) sharp.at = 0.0f;
            sharp.value = std::to_string(int(sharp.at)) + "%";
            sharp.slide = [&v, &strength, dlss](float to) {
                const float value = std::clamp(std::round(to), 0.0f, 100.0f) / 100.0f;
                if (!dlss) v.sharpen = value > 0.0f;
                if (value != strength.load()) {
                    strength = value;
                    dirty = true;
                }
            };
            sharp.enabled = v.aa_mode == UcSettings::AaDlaa || v.aa_mode == UcSettings::AaFsr3;
            if (!sharp.enabled) sharp.badge = "Needs FSR 3.1 or DLSS";
            rows.push_back(std::move(sharp));
        }
        if (UcSettings::Get().dlss_supported) {
            Row model = Choice("DLSS model",
                               {"Default (K)", "J", "K", "L", "M", "F (lighter)"},
                               UcSettings::Get().dlss_model,
                               "The DLSS network. K (the default) is NVIDIA's transformer model: "
                               "the sharpest and most stable, and the heaviest. F is the older, "
                               "lighter CNN model. Applied live. Only with Anti-aliasing = DLSS. A DLSS "
                               "override in the NVIDIA app (global or for this game) can replace this "
                               "choice: turn it off for this game to use the model picked here.");
            model.enabled = UcSettings::Get().aa_mode == UcSettings::AaDlaa;
            rows.push_back(std::move(model));
        }
        // dw8port: the TAA resolve (taa.comp variant bits 32/64, vk_temporal_upscaler.cpp).
        Row taa = Choice("TAA mode", {"Classic", "Sharp"}, UcSettings::Get().taa_mode,
                         "Only with Anti-aliasing = TAA. Classic resamples the current frame and "
                         "the history bilinearly (soft). Sharp keeps each frame's own "
                         "samples and reads the history with a Catmull-Rom filter: a "
                         "crisper picture, same stability. Applied live.");
        taa.enabled = UcSettings::Get().aa_mode == UcSettings::AaTaa;
        rows.push_back(std::move(taa));
        // dw8port (tests): the motion vectors the temporal AA gets (upscale_merge.comp mode 2).
        rows.push_back(Choice("AA debug view", {"Off", "Reactive mask", "Motion vectors"},
                              UcSettings::Get().debug_view,
                              "Test view for TAA / FSR / DLAA: Motion vectors shows the motion per "
                              "pixel (red/green = how far it moved; blue = the model's own "
                              "motion, not only the camera's). Leave Off for play."));
    }
    return rows;
}

std::vector<Row> EffectsTab() {
    auto& s = UcSettings::Get();
    std::vector<Row> rows;
    {
        // dw8port: the depth of field's blur amount, scaled on the GPU (applied live).
        std::vector<std::string> steps;
        for (int i = 0; i <= 10; ++i) {
            steps.push_back(i == 0 ? std::string("Off") : std::to_string(i * 10) + "%");
        }
        static std::atomic<int> dof_step{10};
        dof_step = std::clamp(int(std::lround(s.dof_strength.load() / 10.0)), 0, 10);
        Row dof = Choice("Depth of field", steps, dof_step,
                         "How much the background (and close objects) blur. 100% is the "
                         "game's own look; Off keeps the whole scene sharp. Applied live.");
        dof.choose = [&s, names = steps](int i) {
            s.dof_strength = i * 10;
            dirty = true;
            std::printf("Menu: \"Depth of field\" -> %s\n", names[i].c_str());
        };
        rows.push_back(std::move(dof));
    }
    rows.push_back(Choice("Large effect shaders", {"Build in background", "Skip"},
                          s.large_shaders,
                          "One fire effect (the Yellow Turban fire attack) uses a shader that "
                          "takes about 3 minutes or more to compile the first time. Skip (the "
                          "default): that part of the effect is never drawn or compiled. Build in "
                          "background: it is compiled while you play and drawn once ready (then "
                          "saved). Applied live; building starts at the next start."));
    // dw8port: the Uncharted rows (haze pass, hair lighting, film grain) do not apply.
    if (!UcPasses::UserList().empty()) {
        rows.push_back(Action("Turn all post-processing passes back on",
                              "Some passes were switched off earlier (disabled_passes in the "
                              "settings file).",
                              [] {
                                  UcPasses::SetUserList("");
                                  dirty = true;
                              }));
    }
    return rows;
}

// dw8port: the DISPLAY page of this menu: DisplayTab's rows in drop-downs. Rows that do nothing
// with the other choices are left out, and the test views are on the ADVANCED page.
std::vector<Row> DisplayPage() {
    auto& s = UcSettings::Get();
    std::vector<Row> all = DisplayTab(), rows = Take(all, {"Apply and restart the game"});
    const bool wide = !UcAspect::IsSixteenNine(), dlss = s.aa_mode == UcSettings::AaDlaa, fsr = s.aa_mode == UcSettings::AaFsr3;
    const auto drop = [&all](const char* name) { Take(all, {name}); };
    if (!wide) drop("HUD on wide screens");
    if (!dlss) drop("DLSS model");
    if (!dlss && !fsr) drop("Upscaling"), drop("Sharpness");
    if (s.aa_mode != UcSettings::AaTaa) drop("TAA mode");
    if (!s.hdr) drop("HDR peak brightness"), drop("HDR paper white"), drop("HDR highlights");
    drop("AA debug view");
    drop("HDR test view");

    auto screen = Take(all, {"Fullscreen", "Resolution", "HUD on wide screens", "Show FPS"});
    const std::string size = ValueOf(screen, "Resolution");
    AddGroup(rows, Group("Screen", "Window, resolution and the frame rate counter.", true, size.substr(0, size.find(" ("))), std::move(screen));
    auto rate = Take(all, {"Frame rate", "Frame generation", "G-Sync / VRR", "V-Sync", "Frame pacing"});
    const std::string fps = ValueOf(rate, "Frame rate");
    AddGroup(rows, Group("Frame rate", "How many pictures a second the game makes and how they reach the display.", true, fps.substr(0, fps.find(" ("))), std::move(rate));
    auto edges = Take(all, {"Anti-aliasing", "Upscaling", "Sharpness", "DLSS model", "TAA mode"});
    AddGroup(rows, Group("Anti-aliasing and upscaling", "Smooth edges, and more FPS by drawing the 3D scene smaller.", false, ValueOf(edges, "Anti-aliasing")), std::move(edges));
    auto hdr = Take(all, {"HDR", "HDR peak brightness", "HDR paper white", "HDR highlights"});
    AddGroup(rows, Group("HDR", "Output in high dynamic range, with the brightness of your display.", false, ValueOf(hdr, "HDR")), std::move(hdr));
    AddGroup(rows, Group("Textures and effects", "Texture sharpness, HD textures, depth of field and heavy effects.", false, ""), std::move(all));
    return rows;
}

std::vector<Row> GameTab() {
    auto& s = UcSettings::Get();
    std::vector<Row> rows;
    {
        // dw8port: the scene camera's field of view (tools/dw8_patches.py fov, applied live). The
        // setting is in percent of the game's 40 degrees from top to bottom; shown as the degrees
        // from side to side on a 16:9 screen (66 in the game), as most games count it.
        const auto degrees = [](float percent) {
            return 2.0f * std::atan(std::tan(percent * 0.2f * 0.01745329f) * 16.0f / 9.0f) * 57.29578f;
        };
        Row fov;
        fov.kind = Row::Kind::Slider;
        fov.label = "Field of view";
        fov.help = "How much the camera sees from side to side. Further right shows more around "
                   "your officer. The mark is the game's own view; Confirm goes back to it. "
                   "Cutscenes always keep the game's own view. Applied live.";
        fov.low = std::round(degrees(70.0f));
        fov.high = std::round(degrees(150.0f));
        fov.mark = std::round(degrees(100.0f));
        fov.step = 2.0f;
        fov.at = std::round(degrees(float(s.fov.load())));
        fov.value = std::to_string(int(fov.at)) + "\xc2\xb0";
        fov.slide = [&s](float to) {
            const float across = std::tan(to * 0.5f * 0.01745329f) * 9.0f / 16.0f;
            const int percent = std::clamp(int(std::lround(std::atan(across) * 57.29578f / 0.2f)), 70, 150);
            if (percent != s.fov) {
                s.fov = percent;
                dirty = true;
            }
        };
        if (!FovScale()) {
            fov.enabled = false;
            fov.badge = "UNAVAILABLE";
        }
        rows.push_back(std::move(fov));
    }
    {
        // dw8port: the horse the player starts on in Story / Musou (normally the officer's own).
        const int start = UcCheats::StartMount();
        std::vector<std::string> names{"Officer's own"};
        for (int k = 0; k < UcCheats::MountCount(); ++k) {
            names.emplace_back(UcCheats::MountName(k));
        }
        static std::atomic<int> start_index{0};
        start_index = start >= 0 ? start + 1 : 0;
        Row row = Choice("Starting mount (Story / Musou)", names, start_index,
                         "The horse you start on in Story and Musou modes, where the game picks "
                         "one per officer (only Guan Yu and Lu Bu ride Red Hare). Applies from the "
                         "next battle. Ambition and Free mode use your stable as usual.");
        row.choose = [names](int i) {
            UcCheats::SetStartMount(i - 1);
            std::printf("Menu: \"Starting mount\" -> %s\n", names[i].c_str());
        };
        if (start == -2) {
            row.enabled = false;
            row.badge = "UNAVAILABLE";
        }
        rows.push_back(std::move(row));
    }
    // dw8port: the officer aura (red / blue flames) on your character (UcCheats::UpdateAura).
    rows.push_back(Choice("Rage aura", {"Off", "While in Rage", "Always"},
                          UcCheats::AuraModeSetting(),
                          "The flame aura some enemy officers have (Lu Bu), on your character: "
                          "while Rage mode is active, or all the time. Applied live."));
    if (UcCheats::AuraModeSetting() != UcCheats::AuraOff) {
        rows.push_back(Choice("Rage aura colour", {"Red", "Blue"}, UcCheats::AuraColourSetting(),
                              "Red: the enraged officers' aura. Blue: the other aura the game has."));
    }
    rows.push_back(Choice("Button icons", {"Auto", "PlayStation 4", "Xbox", "Nintendo Switch", "PlayStation 5"},
                          s.button_icons,
                          "Button glyphs in the game's prompts and in this menu. Auto follows "
                          "the controller you use (this menu shows keyboard keys when you use "
                          "the keyboard)."));
    rows.push_back(Toggle("Start-up banner", s.menu_banner,
                          "The note at the top left when the game starts that tells which buttons "
                          "open this menu."));
    rows.push_back(Toggle("Menu artwork", s.menu_backdrop,
                          "Shows the game's artwork behind this menu. Off shows the game itself, "
                          "so changes can be seen while the menu is open."));
    {
        // dw8port extras (ucport_extras.h).
        auto& x = UcExtras::Get();
        rows.push_back(Toggle("Achievement notices", x.achievement_toasts,
                              "A notice in the top-right corner when the game unlocks one of its "
                              "trophies. They are recorded either way (user/achievements.json)."));
    }
    // Quit: a second press within 3 s confirms; then the same path as closing the window.
    static std::chrono::steady_clock::time_point quit_armed{};
    const bool armed = std::chrono::steady_clock::now() - quit_armed < std::chrono::seconds(3);
    Row quit = Action(armed ? "Press again to quit" : "Quit game",
                      "Saves the settings and closes the game (progress since the last "
                      "checkpoint is lost, as on the console).",
                      [] {
                          const auto now = std::chrono::steady_clock::now();
                          if (now - quit_armed >= std::chrono::seconds(3)) {
                              quit_armed = now;
                              return;
                          }
                          std::printf("Menu: quit\n");
                          UcSettings::Save();
                          SDL_Event event{};
                          event.type = SDL_EVENT_QUIT;
                          SDL_PushEvent(&event);
                      });
    if (armed) {
        quit.badge = "CONFIRM";
    }
    rows.push_back(std::move(quit));
    return rows;
}

/// A number changed in steps: left lowers it, right (or confirm) raises it; the value is read
/// again every frame (rows are rebuilt), so it always shows the game's current value.
Row Stepper(std::string label, const std::string& value, const char* help,
            std::function<void(int)> step) {
    Row row;
    row.kind = Row::Kind::Choice;
    row.label = std::move(label);
    row.help = help;
    row.options = {"-", value, "+"};
    row.index = 1;
    row.choose = [step = std::move(step)](int i) {
        step(i == 0 ? -1 : 1);
        dirty = true;
    };
    return row;
}

std::string Thousands(int value) {
    std::string digits = std::to_string(value), out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i && (digits.size() - i) % 3 == 0) {
            out += ',';
        }
        out += digits[i];
    }
    return out;
}

/// A saved resource (gold, materials, ...) as a stepper; "-" when no save is loaded.
void AddResource(std::vector<Row>& rows, UcCheats::Resource r, const char* label, int step,
                 const char* help) {
    int value = 0;
    if (!UcCheats::GetResource(r, value)) {
        Row row = Soon(label, "-", "Load a save first.");
        row.badge = "";
        rows.push_back(std::move(row));
        return;
    }
    rows.push_back(Stepper(label, Thousands(value), help, [r, step](int dir) {
        int now = 0;
        if (UcCheats::GetResource(r, now)) {
            UcCheats::SetResource(r, now + dir * step);
            std::printf("Menu: cheat resource %d -> %d\n", int(r), now + dir * step);
        }
    }));
}

// dw8port: the cheat menu (ucport_cheats.h), modeled on the FLiNG PC trainer. Off at every launch.
std::vector<Row> CheatsTab() {
    std::vector<Row> rows;
    const bool hooks = UcCheats::HooksAvailable();
    rows.push_back(Header(UcCheats::InBattle() ? "Battle (applied now)" : "Battle (applied in battles)"));
    const auto cheat = [&rows, hooks](UcCheats::Cheat c, const char* label, const char* help,
                                      bool needs_hooks = false) {
        Row row = Toggle(label, UcCheats::Enabled(c), help);
        if (needs_hooks && !hooks) {
            row.enabled = false;
            row.badge = "UNAVAILABLE";
        }
        rows.push_back(std::move(row));
    };
    cheat(UcCheats::InfiniteHealth, "Infinite health",
          "Your health stays full (both players in two-player battles).");
    cheat(UcCheats::InfiniteAlliesHealth, "Infinite allies' health",
          "Officers and soldiers on your side take no damage (the fallen stay down).");
    cheat(UcCheats::InfiniteMusou, "Infinite Musou",
          "The Musou gauge stays full: Musou attacks as often as you like.");
    cheat(UcCheats::MaxRage, "Max Rage gauge",
          "The Rage gauge stays full: Rage mode is always ready, and never runs out.");
    cheat(UcCheats::InfiniteRage, "Infinite Rage duration",
          "Once you enter Rage mode, it lasts until the battle ends (the gauge fills as usual).");
    cheat(UcCheats::SuperDamage, "Super damage",
          "Every hit defeats the enemy it lands on, officers included.", true);
    static const std::vector<int> factors = {1, 2, 3, 5, 10, 20, 50, 100};
    std::vector<std::string> factor_names;
    for (int f : factors) {
        factor_names.push_back(f == 1 ? std::string("x1 (game)") : "x" + std::to_string(f));
    }
    const auto factor_row = [&](UcCheats::Multiplier m, const char* label, const char* help) {
        const auto to_value = [](int i) { return factors[i]; };
        const auto from_value = [](int v) {
            return int(std::find(factors.begin(), factors.end(), v) - factors.begin());
        };
        Row row = Choice(label, factor_names, UcCheats::Factor(m), help, to_value, from_value);
        if (!hooks) {
            row.enabled = false;
            row.badge = "UNAVAILABLE";
        }
        rows.push_back(std::move(row));
    };
    factor_row(UcCheats::DamageDealt, "Damage multiplier", "Damage your side deals to enemies.");
    factor_row(UcCheats::DefenseTaken, "Defense multiplier",
               "Damage your side takes is divided by this.");

    rows.push_back(Header("Experience"));
    cheat(UcCheats::InfiniteExp, "Infinite EXP",
          "Every EXP gain is the most there is: officers level up to the top quickly.", true);
    factor_row(UcCheats::ExpGained, "EXP multiplier", "EXP officers gain, multiplied.");

    rows.push_back(Header("Resources (kept with your next save)"));
    AddResource(rows, UcCheats::Gold, "Gold", 10000, "Steps of 10,000 (up to 9,999,999).");
    AddResource(rows, UcCheats::Gems, "Gems", 10, "Steps of 10.");
    return rows;
}

// dw8port: Ambition Mode's camp resources and the battle streak (its mount rewards).
std::vector<Row> AmbitionTab() {
    std::vector<Row> rows;
    rows.push_back(Header("Ambition Mode (kept with your next save)"));
    AddResource(rows, UcCheats::Fame, "Fame", 500, "Steps of 500.");
    AddResource(rows, UcCheats::FacilityMaterials, "Facility materials", 10, "Steps of 10.");
    AddResource(rows, UcCheats::WeaponMaterials, "Weapon materials", 10, "Steps of 10.");
    // The consecutive battles of a sortie: the game rewards mounts at 30 (Shadow Runner),
    // 60 (Hex Mark), 90 (Red Hare) and 100 (War Elephant).
    int streak = 0;
    if (UcCheats::GetResource(UcCheats::BattleStreak, streak)) {
        // The values offered, in order: 1, the four marks, and the current value wherever it
        // falls (the selection follows the game's value: rows are rebuilt every frame).
        std::vector<int> values = {1, 29, 59, 89, 99};
        if (std::find(values.begin(), values.end(), streak) == values.end()) {
            values.insert(std::upper_bound(values.begin(), values.end(), streak), streak);
        }
        std::vector<std::string> options;
        for (int v : values) {
            const char* next = v == 29   ? " (Shadow Runner next)"
                               : v == 59 ? " (Hex Mark next)"
                               : v == 89 ? " (Red Hare next)"
                               : v == 99 ? " (War Elephant next)"
                                         : "";
            options.push_back(std::to_string(v) + next);
        }
        Row row;
        row.kind = Row::Kind::Choice;
        row.label = "Battle streak";
        row.help = "Battles won in a row this sortie. Set it between two battles (not in camp, "
                   "where it is 0), then win the next battle: the game gives the mount for 30, "
                   "60, 90 or 100 in a row.";
        row.options = std::move(options);
        row.index = int(std::find(values.begin(), values.end(), streak) - values.begin());
        row.choose = [values](int i) {
            UcCheats::SetResource(UcCheats::BattleStreak, values[i]);
            std::printf("Menu: cheat battle streak -> %d\n", values[i]);
        };
        rows.push_back(std::move(row));
    }
    return rows;
}

// dw8port: any officer's level and stats (ucport_cheats.h); maxing everyone at the bottom.
std::vector<Row> OfficersTab() {
    std::vector<Row> rows;
    rows.push_back(Header("Officer (kept with your next save)"));
    {
        const int target = UcCheats::OfficerTarget();
        const int played = UcCheats::LastPlayedOfficer();
        const std::string which =
            target >= 0   ? std::string(UcCheats::OfficerName(target))
            : played >= 0 ? std::string("Your officer: ") + UcCheats::OfficerName(played)
                          : "Your officer (after a battle)";
        rows.push_back(Stepper("Officer", which,
                               "Your officer is the one you played last. Left/right picks any "
                               "other officer.",
                               [](int dir) {
                                   UcCheats::SetOfficerTarget(std::clamp(
                                       UcCheats::OfficerTarget() + dir, -1,
                                       UcCheats::OfficerCount() - 1));
                               }));
    }
    UcCheats::Officer o;
    if (UcCheats::GetOfficer(o)) {
        rows.push_back(Stepper("Level", std::to_string(o.level), "Sets the level and its EXP.",
                               [](int dir) {
                                   UcCheats::Officer now;
                                   if (UcCheats::GetOfficer(now)) {
                                       UcCheats::SetOfficerLevel(now.level + dir);
                                   }
                               }));
        rows.push_back(Stepper("Leadership", std::to_string(o.leadership),
                               "Leadership level (1-99).", [](int dir) {
                                   UcCheats::Officer now;
                                   if (UcCheats::GetOfficer(now)) {
                                       UcCheats::SetOfficerLeadership(now.leadership + dir);
                                   }
                               }));
        const struct {
            const char* label;
            UcCheats::Stat stat;
            int value;
        } stats[] = {{"Health", UcCheats::Health, o.health},
                     {"Attack", UcCheats::Attack, o.attack},
                     {"Defense", UcCheats::Defense, o.defense}};
        for (const auto& s : stats) {
            rows.push_back(Stepper(s.label, std::to_string(s.value), "Steps of 50 (up to 1,500).",
                                   [stat = s.stat](int dir) {
                                       UcCheats::Officer now;
                                       if (UcCheats::GetOfficer(now)) {
                                           const int v[] = {now.attack, now.defense, now.health};
                                           UcCheats::SetOfficerStat(stat, v[stat] + dir * 50);
                                       }
                                   }));
        }
        const char* skill_names[] = {"Dash", "Dive", "Shadow sprint", "Whirlwind"};
        for (int i = 0; i < 4; ++i) {
            rows.push_back(Stepper(skill_names[i], std::to_string(o.skills[i]),
                                   "Movement skill level, steps of 5 (up to 100).", [i](int dir) {
                                       UcCheats::Officer now;
                                       if (UcCheats::GetOfficer(now)) {
                                           UcCheats::SetOfficerSkill(i, now.skills[i] + dir * 5);
                                       }
                                   }));
        }
        rows.push_back(Action("Max this officer",
                              "Level 150, leadership 99, health/attack/defense 1,500, skills 100.",
                              [] {
                                  UcCheats::SetOfficerLevel(150);
                                  UcCheats::SetOfficerLeadership(99);
                                  for (auto stat : {UcCheats::Attack, UcCheats::Defense, UcCheats::Health}) {
                                      UcCheats::SetOfficerStat(stat, 1500);
                                  }
                                  for (int i = 0; i < 4; ++i) {
                                      UcCheats::SetOfficerSkill(i, 100);
                                  }
                                  std::printf("Menu: cheat max officer\n");
                              }));
    } else {
        Row row = Soon("Stats", "-",
                       "Play a battle to edit your officer, or pick one above (a save must be "
                       "loaded).");
        row.badge = "";
        rows.push_back(std::move(row));
    }

    rows.push_back(Header("Every officer"));
    {
        // Two presses: the first only asks (for 5 seconds), the second does it.
        static std::chrono::steady_clock::time_point armed{};
        const bool confirm = std::chrono::steady_clock::now() - armed < std::chrono::seconds(5);
        Row all = Action(confirm ? "Are you sure? Press again: this cannot be undone"
                                 : "Max all officers (cannot be undone)...",
                         "Every officer: level 150, leadership 99, health/attack/defense 1,500, "
                         "movement skills 100. Asks first. Kept with your next save: there is no "
                         "way back (back up your save first if unsure).",
                         [] {
                             const auto now = std::chrono::steady_clock::now();
                             if (now - armed >= std::chrono::seconds(5)) {
                                 armed = now;
                                 return;
                             }
                             armed = {};
                             UcCheats::MaxAllOfficers();
                             std::printf("Menu: cheat max all officers\n");
                         });
        if (confirm) {
            all.badge = "CONFIRM";
        }
        rows.push_back(std::move(all));
    }
    return rows;
}

// dw8port: every mount's speed, power and abilities (as owned and in the game's catalog).
std::vector<Row> HorsesTab() {
    std::vector<Row> rows;
    static std::atomic<int> kind{UcCheats::RedHareKind};
    UcCheats::Mount m;
    if (!UcCheats::GetMount(kind, m)) {
        Row row = Soon("Mounts", "-", "Load a save first.");
        row.badge = "";
        rows.push_back(Header("Mount"));
        rows.push_back(std::move(row));
        return rows;
    }
    rows.push_back(Header("All horses (kept with your next save)"));
    rows.push_back(Action("Give every horse Red Hare's speed and power",
                          "Every horse (the plain ones, Shadow Runner and Hex Mark) gets Red Hare's "
                          "speed and power; the other mounts keep theirs.",
                          [] {
                              UcCheats::MatchHorsesToRedHare();
                              std::printf("Menu: cheat horses -> Red Hare speed/power\n");
                          }));
    rows.push_back(Header("Mount (kept with your next save)"));
    rows.push_back(Stepper("Mount",
                           std::string(UcCheats::MountName(kind)) + (m.owned ? "" : " (not owned)"),
                           "Left/right picks a mount. Changes apply to every one of that kind you "
                           "own, and to new ones.",
                           [](int dir) {
                               kind = std::clamp(kind + dir, 0, UcCheats::MountCount() - 1);
                           }));
    rows.push_back(Stepper("Speed", std::to_string(m.speed), "Steps of 10.", [](int dir) {
        UcCheats::Mount now;
        if (UcCheats::GetMount(kind, now)) {
            now.speed += dir * 10;
            UcCheats::SetMount(kind, now);
        }
    }));
    rows.push_back(Stepper("Power", std::to_string(m.power), "Steps of 10.", [](int dir) {
        UcCheats::Mount now;
        if (UcCheats::GetMount(kind, now)) {
            now.power += dir * 10;
            UcCheats::SetMount(kind, now);
        }
    }));
    std::vector<std::string> names = {"None"};
    for (int a = 0; a < UcCheats::MountAbilityCount(); ++a) {
        names.push_back(UcCheats::MountAbilityName(a));
    }
    for (int slot = 0; slot < 4; ++slot) {
        Row row;
        row.kind = Row::Kind::Choice;
        row.label = "Ability " + std::to_string(slot + 1);
        row.help = UcCheats::MountAbilityHelp(m.abilities[slot]);
        row.options = names;
        row.index = m.abilities[slot] + 1;
        row.choose = [slot](int i) {
            UcCheats::Mount now;
            if (UcCheats::GetMount(kind, now)) {
                now.abilities[slot] = i - 1;
                UcCheats::SetMount(kind, now);
                std::printf("Menu: cheat %s ability %d -> %s\n", UcCheats::MountName(kind),
                            slot + 1, UcCheats::MountAbilityName(i - 1));
            }
        };
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<Row> AdvancedTab() {
    // The switches stay folded away until asked for (developer use).
    static bool shown = false;
    std::vector<Row> rows;
    rows.push_back(Action(shown ? "Hide developer switches" : "Show developer switches...",
                          "Renderer optimization and investigation switches, applied live and "
                          "not saved. The defaults are the tested settings.",
                          [] { shown = !shown; }));
    if (shown || UcSettings::Get().debug_view || UcSettings::Get().hdr_view) {
        std::vector<Row> all = DisplayTab();
        for (Row& row : Take(all, {"AA debug view", "HDR test view"})) {
            rows.push_back(std::move(row));
        }
    }
    if (!shown) {
        return rows;
    }
    const std::uint64_t current = __atomic_load_n(&runtime_disabled_optimizations, __ATOMIC_ACQUIRE);
    for (const auto& opt : suspect_optimizations) {
        Row row;
        row.label = opt.label;
        row.help = "Renderer optimization or investigation switch, applied live. The defaults "
                   "are the fixed settings.";
        row.get_on = [current, bit = opt.bit] { return (current & bit) == 0; };
        row.set_on = [current, bit = opt.bit, label = opt.label](bool on) {
            SetDisabledOptimizations(on ? current & ~bit : current | bit);
            std::printf("Menu: optimization \"%s\" -> %s\n", label, on ? "on" : "off");
        };
        rows.push_back(std::move(row));
    }
    return rows;
}

// dw8port: keyboard and mouse bindings (runtime_pad.c). Each action shows its keys; confirm (or a
// click) waits for a new key, right adds a second key, left removes the second key.

// ---- dw8port: the MODS tab: the mod library's switches (user/mods, user/mods.json: tools/dw8_mods.py).
// The launcher builds the overlay at each start, so a change applies at the next start.

struct ModRow {
    std::string name, description;
    bool enabled = true;
};
std::vector<ModRow> mod_rows;
bool mods_master = true, mods_loaded = false;
std::vector<std::string> mods_order;

std::string ReadWholeFile(const std::filesystem::path& path) {
    std::string text;
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
        char chunk[4096];
        for (size_t n; (n = std::fread(chunk, 1, sizeof(chunk), f)) > 0;) text.append(chunk, n);
        std::fclose(f);
    }
    return text;
}

// A JSON string at text[at] (the opening quote); its value, and at moved past it.
std::string JsonString(const std::string& text, size_t& at) {
    std::string out;
    for (++at; at < text.size() && text[at] != '"'; ++at) {
        if (text[at] == '\\' && at + 1 < text.size()) ++at;
        out += text[at];
    }
    ++at;
    return out;
}

std::vector<std::string> JsonStringList(const std::string& text, const char* key) {
    std::vector<std::string> out;
    size_t at = text.find(std::string("\"") + key + "\"");
    if (at == std::string::npos || (at = text.find('[', at)) == std::string::npos) return out;
    const size_t end = text.find(']', at);
    for (at = text.find('"', at); at != std::string::npos && at < end; at = text.find('"', at)) {
        out.push_back(JsonString(text, at));
    }
    return out;
}

std::filesystem::path UserDir() {
    const char* user = std::getenv("UC_GPU_USER_DIR");
    return std::filesystem::u8path(user ? user : ".");
}

void LoadMods() {
    mod_rows.clear();
    mods_order.clear();
    const std::string config = ReadWholeFile(UserDir() / "mods.json");
    const auto disabled = JsonStringList(config, "disabled");
    mods_order = JsonStringList(config, "order");
    mods_master = config.find("\"enabled\": false") == std::string::npos;
    std::error_code ec;
    std::vector<std::string> names;
    for (const auto& item : std::filesystem::directory_iterator(UserDir() / "mods", ec)) {
        if (item.is_directory(ec)) {
            const auto u8 = item.path().filename().u8string();
            names.emplace_back(u8.begin(), u8.end());
        }
    }
    std::sort(names.begin(), names.end());
    // The library's order first, then new mods by name.
    std::vector<std::string> ordered;
    for (const auto& n : mods_order) {
        if (std::find(names.begin(), names.end(), n) != names.end()) ordered.push_back(n);
    }
    for (const auto& n : names) {
        if (std::find(ordered.begin(), ordered.end(), n) == ordered.end()) ordered.push_back(n);
    }
    for (const auto& n : ordered) {
        ModRow row;
        row.name = n;
        row.enabled = std::find(disabled.begin(), disabled.end(), n) == disabled.end();
        const std::string manifest = ReadWholeFile(UserDir() / "mods" / std::filesystem::u8path(n) / "mod.json");
        size_t at = manifest.find("\"description\"");
        if (at != std::string::npos && (at = manifest.find(':', at)) != std::string::npos &&
            (at = manifest.find('"', at)) != std::string::npos) {
            row.description = JsonString(manifest, at);
        }
        mod_rows.push_back(std::move(row));
    }
    mods_loaded = true;
}

void SaveMods() {
    auto quoted = [](const std::string& text) {
        std::string out = "\"";
        for (char c : text) {
            if (c == '"' || c == '\\') out += '\\';
            out += c;
        }
        return out + "\"";
    };
    std::string order, disabled;
    for (const auto& row : mod_rows) {
        order += (order.empty() ? "    " : ",\n    ") + quoted(row.name);
        if (!row.enabled) disabled += (disabled.empty() ? "    " : ",\n    ") + quoted(row.name);
    }
    const std::string text = "{\n  \"order\": [\n" + order + "\n  ],\n  \"disabled\": [\n" + disabled +
                             "\n  ],\n  \"enabled\": " + (mods_master ? "true" : "false") + "\n}\n";
    if (FILE* f = _wfopen((UserDir() / "mods.json").c_str(), L"wb")) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
    }
    mods_changed_flag = true;
    std::printf("Menu: mods changed (applied at the next start)\n");
}

std::vector<Row> ModsTab() {
    if (!mods_loaded || mods_reload) LoadMods();
    mods_reload = false;
    std::vector<Row> rows;
    AddRestartRow(rows);
    if (mod_rows.empty()) {
        rows.push_back(Soon("No mods installed", "-", "Mods go in user/mods; the launcher's Mods page installs them."));
        return rows;
    }
    Row master;
    master.label = "Use mods";
    master.help = "Turns every mod below on or off at once, keeping their own switches. Applied when the game restarts.";
    master.get_on = [] { return mods_master; };
    master.set_on = [](bool on) {
        mods_master = on;
        SaveMods();
    };
    rows.push_back(std::move(master));
    for (size_t i = 0; i < mod_rows.size(); ++i) {
        Row row;
        row.label = mod_rows[i].name;
        row.help = mod_rows[i].description.empty() ? "Applied when the game restarts."
                                                   : mod_rows[i].description + " Applied when the game restarts.";
        row.enabled = mods_master;
        row.get_on = [i] { return mod_rows[i].enabled; };
        row.set_on = [i](bool on) {
            mod_rows[i].enabled = on;
            SaveMods();
        };
        rows.push_back(std::move(row));
    }
    return rows;
}

struct Tab {
    const char* name;
    std::vector<Row> (*build)();
};
// dw8port: every cheat on one page; the old pages' headings are its drop-downs.
std::vector<Row> CheatsPage() {
    std::vector<Row> all, rows;
    for (auto build : {CheatsTab, AmbitionTab, OfficersTab, HorsesTab}) {
        for (Row& row : build()) {
            all.push_back(std::move(row));
        }
    }
    for (size_t i = 0; i < all.size();) {
        if (all[i].kind != Row::Kind::Header) {
            rows.push_back(std::move(all[i++]));
            continue;
        }
        const std::string head = all[i++].label;
        std::string name = head.substr(0, head.find(" ("));
        // "Horses" and "Officers" are two headings each on the old pages.
        const auto section = [](const std::string& n) {
            return n == "Officer" || n == "Every officer"                      ? std::string("Officers")
                   : n == "All horses" || n == "Mount" ? std::string("Horses")
                                                                               : n;
        };
        std::vector<Row> part;
        int on = 0;
        while (i < all.size()) {
            if (all[i].kind == Row::Kind::Header) {
                if (section(all[i].label.substr(0, all[i].label.find(" ("))) != section(name)) break;
                ++i; // the same section goes on
                continue;
            }
            on += all[i].kind == Row::Kind::Toggle && all[i].get_on();
            part.push_back(std::move(all[i++]));
        }
        std::string note = head.size() > name.size() ? head.substr(name.size() + 2) : std::string(); // "(kept with your next save)"
        if (!note.empty()) note.pop_back(), note[0] = char(std::toupper(static_cast<unsigned char>(note[0]))), note += ".";
        name = section(name);
        if (note.empty() && name == "Experience") note = "How fast your officers level up.";
        AddGroup(rows, Group(name.c_str(), note.c_str(), false, on ? std::to_string(on) + " on" : std::string()), std::move(part));
    }
    return rows;
}

constexpr Tab tabs[] = {
    {"DISPLAY", DisplayPage},   {"GAME", GameTab},         {"MODS", ModsTab},
    {"CHEATS", CheatsPage},
    {"ADVANCED", AdvancedTab},
};
constexpr int TabCount = int(sizeof(tabs) / sizeof(tabs[0]));
int current_tab = 0;
int selected[TabCount]{};
// The selected row by name: rows come and go (the restart row), the selection stays put.
std::string selected_label[TabCount];
float scroll[TabCount]{};

// ---- Drawing --------------------------------------------------------------------------------

// dw8port: Dynasty Warriors 8's palette: black lacquer, crimson and gold, light text. (The names
// are the Uncharted collection's: "ink" is the text, "parchment" the panel, "leather" the
// selection.)
constexpr ImU32 Ink = IM_COL32(236, 226, 206, 255);
constexpr ImU32 InkSoft = IM_COL32(168, 150, 126, 255);
constexpr ImU32 Ochre = IM_COL32(206, 162, 82, 255);
constexpr ImU32 Gold = IM_COL32(196, 44, 34, 255);
constexpr ImU32 GoldLight = IM_COL32(246, 208, 124, 255);
constexpr ImU32 Cream = IM_COL32(252, 242, 222, 255);
constexpr ImU32 Leather = IM_COL32(122, 22, 18, 236);
constexpr ImU32 LeatherFade = IM_COL32(122, 22, 18, 150);
constexpr ImU32 LeatherHover = IM_COL32(160, 30, 24, 70);
constexpr ImU32 Track = IM_COL32(255, 240, 220, 26);
constexpr ImU32 ToggleOff = IM_COL32(84, 72, 66, 255);
constexpr ImU32 ArrowOffSelected = IM_COL32(120, 92, 60, 255);
constexpr ImU32 ArrowOff = IM_COL32(92, 80, 70, 255);
constexpr ImU32 PanelEdge = IM_COL32(150, 30, 24, 255);
constexpr ImU32 ParchmentTop = IM_COL32(26, 18, 16, 236);
constexpr ImU32 ParchmentBottom = IM_COL32(10, 7, 7, 242);

ImU32 Fade(ImU32 color, float alpha) {
    const u32 a = u32(float((color >> IM_COL32_A_SHIFT) & 0xff) * alpha);
    return (color & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
}

ImVec2 TextSize(ImFont* font, float size, const char* text, float spacing = 0.0f) {
    ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    extent.x += spacing * float(std::max<size_t>(std::strlen(text), 1) - 1);
    return extent;
}

// Text with extra space between letters (headings), ASCII.
void SpacedText(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 color,
                const char* text, float spacing) {
    for (const char* c = text; *c; ++c) {
        const char glyph[2] = {*c, 0};
        dl->AddText(font, size, pos, color, glyph);
        pos.x += font->CalcTextSizeA(size, FLT_MAX, 0.0f, glyph).x + spacing;
    }
}

enum class Button { Confirm, Back, Preview, TabLeft, TabRight };

Device GlyphDevice() {
    switch (UcSettings::Get().button_icons.load()) {
    case UcSettings::IconsPlayStation:
    case UcSettings::IconsPS5: return Device::PlayStation;
    case UcSettings::IconsXbox: return Device::Xbox;
    case UcSettings::IconsSwitch: return Device::Switch;
    default: return last_device.load();
    }
}

/// Draws a button glyph with its left edge at `pos` (vertically centred on pos.y); returns its
/// width.
float Glyph(ImDrawList* dl, ImVec2 pos, float s, Button button) {
    const Device device = GlyphDevice();
    const float r = 13.0f * s;
    const ImVec2 c(pos.x + r, pos.y);
    // dw8port: dark button bodies with a gold rim and light lettering ("Ink" is this palette's
    // light text colour: the Uncharted menu's dark-on-parchment glyphs were cream on cream here).
    const ImU32 body = IM_COL32(16, 11, 10, 255);
    const ImU32 rim = GoldLight;
    auto key_cap = [&](const char* text) {
        const float size = 18.0f * s;
        const ImVec2 t = TextSize(font_bold, size, text);
        const float w = std::max(t.x + 14.0f * s, 2.0f * r);
        dl->AddRectFilled(ImVec2(pos.x, pos.y - r), ImVec2(pos.x + w, pos.y + r), body, 5.0f * s);
        dl->AddRect(ImVec2(pos.x, pos.y - r), ImVec2(pos.x + w, pos.y + r), rim, 5.0f * s, 0, 1.5f * s);
        dl->AddText(font_bold, size, ImVec2(pos.x + (w - t.x) * 0.5f, pos.y - t.y * 0.5f), Cream, text);
        return w;
    };
    auto shoulder = [&](const char* text) {
        const float size = 16.0f * s;
        const ImVec2 t = TextSize(font_bold, size, text);
        const float w = t.x + 16.0f * s;
        const ImVec2 a(pos.x, pos.y - r * 0.85f), b(pos.x + w, pos.y + r * 0.85f);
        dl->AddRectFilled(a, b, body, 8.0f * s);
        dl->AddRect(a, b, rim, 8.0f * s, 0, 1.5f * s);
        dl->AddText(font_bold, size, ImVec2(pos.x + (w - t.x) * 0.5f, pos.y - t.y * 0.5f), GoldLight, text);
        return w;
    };
    auto lettered = [&](const char* letter, ImU32 color) {
        dl->AddCircleFilled(c, r, body, 24);
        dl->AddCircle(c, r, rim, 24, 1.5f * s);
        const float size = 19.0f * s;
        const ImVec2 t = TextSize(font_bold, size, letter);
        dl->AddText(font_bold, size, ImVec2(c.x - t.x * 0.5f, c.y - t.y * 0.52f), color, letter);
        return 2.0f * r;
    };
    if (device == Device::Keyboard) {
        switch (button) {
        case Button::Confirm: return key_cap("Enter");
        case Button::Back: return key_cap("Esc");
        case Button::Preview: return key_cap("P");
        case Button::TabLeft: return key_cap("Q");
        case Button::TabRight: return key_cap("E");
        }
    }
    if (button == Button::TabLeft || button == Button::TabRight) {
        const bool left = button == Button::TabLeft;
        return shoulder(device == Device::PlayStation ? (left ? "L1" : "R1")
                        : device == Device::Xbox      ? (left ? "LB" : "RB")
                                                      : (left ? "L" : "R"));
    }
    // Face buttons by position: confirm = bottom, back = right, preview = top.
    if (device == Device::Xbox) {
        return button == Button::Confirm ? lettered("A", IM_COL32(96, 190, 70, 255))
               : button == Button::Back  ? lettered("B", IM_COL32(228, 80, 66, 255))
                                         : lettered("Y", IM_COL32(242, 196, 52, 255));
    }
    if (device == Device::Switch) {
        return button == Button::Confirm ? lettered("B", Cream)
               : button == Button::Back  ? lettered("A", Cream)
                                         : lettered("X", Cream);
    }
    // PlayStation shapes.
    dl->AddCircleFilled(c, r, body, 24);
    dl->AddCircle(c, r, rim, 24, 1.5f * s);
    const float k = r * 0.48f, line = 2.2f * s;
    switch (button) {
    case Button::Confirm: { // cross
        const ImU32 col = IM_COL32(124, 167, 226, 255);
        dl->AddLine(ImVec2(c.x - k, c.y - k), ImVec2(c.x + k, c.y + k), col, line);
        dl->AddLine(ImVec2(c.x - k, c.y + k), ImVec2(c.x + k, c.y - k), col, line);
        break;
    }
    case Button::Back: // circle
        dl->AddCircle(c, k * 1.05f, IM_COL32(228, 104, 104, 255), 20, line);
        break;
    default: { // triangle
        const ImU32 col = IM_COL32(80, 196, 160, 255);
        dl->AddTriangle(ImVec2(c.x, c.y - k * 1.1f), ImVec2(c.x + k * 1.1f, c.y + k * 0.8f),
                        ImVec2(c.x - k * 1.1f, c.y + k * 0.8f), col, line);
        break;
    }
    }
    return 2.0f * r;
}

/// A glyph followed by its label; returns the total width.
float Hint(ImDrawList* dl, ImVec2 pos, float s, Button button, const char* label) {
    float x = pos.x + Glyph(dl, pos, s, button) + 8.0f * s;
    const float size = 21.0f * s;
    const ImVec2 t = TextSize(font_medium, size, label);
    dl->AddText(font_medium, size, ImVec2(x, pos.y - t.y * 0.5f), Ink, label);
    return x + t.x - pos.x;
}

void DrawToggle(ImDrawList* dl, ImVec2 right_center, float s, bool on, bool selected, float alpha) {
    const float w = 50.0f * s, h = 24.0f * s;
    const ImVec2 a(right_center.x - w, right_center.y - h * 0.5f);
    const ImVec2 b(right_center.x, right_center.y + h * 0.5f);
    dl->AddRectFilled(a, b, Fade(on ? Gold : ToggleOff, alpha), h * 0.5f);
    const float knob = h * 0.5f - 3.0f * s;
    const ImVec2 k(on ? b.x - h * 0.5f : a.x + h * 0.5f, right_center.y);
    dl->AddCircleFilled(k, knob, Fade(Cream, alpha), 20);
    const char* text = on ? "ON" : "OFF";
    const float size = 20.0f * s;
    const ImVec2 t = TextSize(font_bold, size, text);
    dl->AddText(font_bold, size, ImVec2(a.x - 12.0f * s - t.x, right_center.y - t.y * 0.5f),
                Fade(selected ? (on ? GoldLight : Cream) : (on ? Ink : InkSoft), alpha), text);
}

/// "◀ value ▶" right-aligned at right_center; returns the arrows' hit boxes (left, right).
std::pair<ImRect, ImRect> DrawChoice(ImDrawList* dl, ImVec2 right_center, float s,
                                     const std::string& value, bool can_left, bool can_right,
                                     bool selected, float alpha) {
    const float size = 23.0f * s, arrow = 7.0f * s, gap = 12.0f * s;
    const ImVec2 t = TextSize(font_bold, size, value.c_str());
    const float right_x = right_center.x - arrow;
    const float text_x = right_x - arrow - gap - t.x;
    const float left_x = text_x - gap - arrow;
    const ImU32 value_color = selected ? GoldLight : Ochre;
    const ImU32 arrow_on = selected ? GoldLight : Ochre;
    const ImU32 arrow_off = selected ? ArrowOffSelected : ArrowOff;
    const float y = right_center.y;
    dl->AddTriangleFilled(ImVec2(left_x - arrow, y), ImVec2(left_x + arrow * 0.6f, y - arrow),
                          ImVec2(left_x + arrow * 0.6f, y + arrow),
                          Fade(can_left ? arrow_on : arrow_off, alpha));
    dl->AddTriangleFilled(ImVec2(right_x + arrow, y), ImVec2(right_x - arrow * 0.6f, y - arrow),
                          ImVec2(right_x - arrow * 0.6f, y + arrow),
                          Fade(can_right ? arrow_on : arrow_off, alpha));
    dl->AddText(font_bold, size, ImVec2(text_x, y - t.y * 0.5f), Fade(value_color, alpha), value.c_str());
    const float hit = 20.0f * s;
    return {ImRect(ImVec2(left_x - hit, y - hit), ImVec2(left_x + hit, y + hit)),
            ImRect(ImVec2(right_x - hit, y - hit), ImVec2(right_x + hit, y + hit))};
}

int NextAllowed(const Row& row, int from, int step) {
    for (int i = from + step; i >= 0 && i < int(row.options.size()); i += step) {
        if (!row.allowed || row.allowed(i)) {
            return i;
        }
    }
    return -1;
}

void Activate(Row& row, int direction) {
    if (!row.enabled) {
        return;
    }
    switch (row.kind) {
    case Row::Kind::Toggle:
        row.set_on(!row.get_on());
        break;
    case Row::Kind::Choice: {
        int next = NextAllowed(row, row.index, direction == 0 ? 1 : direction);
        if (next < 0 && direction == 0) { // confirm on the last option wraps to the first
            next = NextAllowed(row, -1, 1);
        }
        if (next >= 0 && next != row.index) {
            row.index = next;
            row.choose(next);
        }
        break;
    }
    case Row::Kind::Action:
        if (row.action_dir) {
            row.action_dir(direction);
        } else if (direction == 0) {
            row.action();
        }
        break;
    case Row::Kind::Slider: { // a step to the side; Confirm: the game's own value
        const float to = direction == 0 ? row.mark : row.at + float(direction) * row.step;
        row.slide(std::clamp(to, row.low, row.high));
        break;
    }
    case Row::Kind::Group: // left closes, right opens, Confirm turns it over
        row.set_on(direction == 0 ? !row.open : direction > 0);
        break;
    case Row::Kind::Header:
        break;
    }
}

/// What the selection is remembered by: a drop-down can have the name of a row inside it.
std::string RowKey(const Row& row) {
    return row.kind == Row::Kind::Group ? "[] " + row.label : row.label;
}

bool Selectable(const Row& row) {
    return row.kind != Row::Kind::Header;
}

#include "ucport_menu_dw8.inc" // dw8port: Menu() and DrawBanner() in the look of the game's menus

// ---- dw8port: the GRAPHICS page. The game opens its own page for that entry (title banner,
// header, translucent panel over the live game, button prompts: tools/dw8_native_menu.py); only
// the rows are drawn here, on its panel, in the same style: a label cell and a choices cell
// between rounded caps, the selected row orange, a check mark on the current choice, and the
// Restore Defaults / Apply buttons in the game's places over its own. Insert keeps the full port
// menu. All coordinates are the game's 1920x1080 layout.

void DrawCaps(ImDrawList* dl, float x0, float x1, float y0, float y1, float s, bool sel) {
    const ImU32 fill = sel ? IM_COL32(250, 236, 208, 255) : IM_COL32(58, 50, 40, 255);
    const ImU32 edge = sel ? IM_COL32(150, 110, 60, 255) : IM_COL32(30, 26, 22, 255);
    for (const float x : {x0, x1}) {
        const ImVec2 a(x, y0 + 2.0f * s), b(x + 15.0f * s, y1 - 2.0f * s);
        dl->AddRectFilled(a, b, fill, 7.0f * s);
        dl->AddRect(a, b, edge, 7.0f * s, 0, 1.5f * s);
    }
}

void DrawCell(ImDrawList* dl, ImVec2 a, ImVec2 b, float s, bool sel) {
    if (sel) {
        const ImU32 top = IM_COL32(255, 200, 140, 255), bottom = IM_COL32(244, 148, 84, 255);
        dl->AddRectFilledMultiColor(a, b, top, top, bottom, bottom);
        dl->AddLine(a, ImVec2(b.x, a.y), IM_COL32(255, 232, 200, 255), 2.0f * s);
        dl->AddLine(ImVec2(a.x, b.y), b, IM_COL32(196, 96, 40, 255), 2.0f * s);
    } else {
        dl->AddRectFilled(a, b, IM_COL32(36, 33, 31, 255)); // opaque: the game's own buttons are under it
        dl->AddLine(a, ImVec2(b.x, a.y), IM_COL32(72, 68, 64, 255), 1.5f * s);
        dl->AddLine(ImVec2(a.x, b.y), b, IM_COL32(20, 18, 16, 255), 1.5f * s);
    }
}

void DrawCheck(ImDrawList* dl, ImVec2 p, float s, bool sel) {
    const ImVec2 b(p.x + 30.0f * s, p.y + 30.0f * s);
    dl->AddRectFilled(p, b, sel ? IM_COL32(226, 150, 100, 255) : IM_COL32(40, 36, 33, 255), 4.0f * s);
    dl->AddRect(p, b, sel ? IM_COL32(150, 90, 50, 255) : IM_COL32(92, 86, 78, 255), 4.0f * s, 0, 1.5f * s);
    const ImVec2 line[3] = {ImVec2(p.x + 5.0f * s, p.y + 15.0f * s), ImVec2(p.x + 12.0f * s, p.y + 25.0f * s),
                            ImVec2(p.x + 27.0f * s, p.y + 2.0f * s)};
    dl->AddPolyline(line, 3, sel ? IM_COL32(170, 60, 15, 255) : IM_COL32(250, 150, 40, 255), 0, 4.5f * s);
}

// The game's text font: ASCII from 0x20 in 24x32 cells, 85 a row, from y = 128 of the 2048x256
// atlas. {ink left, ink width} per glyph, measured from the atlas.
constexpr unsigned char GameGlyphs[95][2] = {{0, 0}, {1, 4}, {2, 8}, {2, 16}, {1, 18}, {2, 20}, {2, 20}, {2, 4}, {2, 8}, {2, 8}, {2, 9}, {2, 18}, {2, 4}, {8, 9}, {4, 4}, {7, 10}, {3, 18}, {6, 8}, {3, 17}, {3, 17}, {2, 19}, {3, 17}, {3, 18}, {3, 17}, {3, 18}, {3, 17}, {5, 4}, {5, 4}, {4, 15}, {2, 18}, {5, 15}, {1, 20}, {1, 21}, {1, 20}, {2, 17}, {2, 18}, {2, 18}, {2, 16}, {2, 15}, {2, 19}, {2, 17}, {2, 3}, {2, 16}, {2, 16}, {2, 15}, {1, 21}, {2, 17}, {2, 19}, {2, 17}, {2, 19}, {2, 17}, {2, 17}, {1, 18}, {2, 18}, {1, 20}, {1, 22}, {1, 19}, {1, 19}, {2, 17}, {2, 7}, {1, 18}, {2, 7}, {2, 11}, {1, 13}, {2, 6}, {2, 14}, {2, 15}, {2, 15}, {2, 15}, {2, 15}, {2, 10}, {1, 17}, {2, 14}, {1, 4}, {1, 7}, {2, 14}, {2, 3}, {1, 21}, {2, 14}, {2, 15}, {2, 15}, {1, 15}, {2, 10}, {1, 15}, {2, 11}, {2, 14}, {1, 16}, {1, 21}, {1, 15}, {1, 15}, {2, 14}, {3, 7}, {2, 3}, {3, 7}, {1, 10}};
constexpr float GameFontGap = 2.0f, GameFontSpace = 9.0f;

float GameTextWidth(const char* text, float k) {
    float x = 0.0f;
    for (const char* c = text; *c; ++c) {
        const unsigned u = static_cast<unsigned char>(*c);
        const int width = u >= 0x20 && u < 0x7f ? GameGlyphs[u - 0x20][1] : 0;
        x += (width ? float(width) + GameFontGap : GameFontSpace) * k;
    }
    return x;
}

// The text's cell box from y (32 * ky high). The game draws this font condensed: kx < ky.
void GameText(ImDrawList* dl, ImVec2 pos, float k, float ky, ImU32 color, const char* text) {
    const ImTextureRef tex(ImTextureID(reinterpret_cast<intptr_t>(game_font.set)));
    float x = pos.x;
    for (const char* c = text; *c; ++c) {
        const unsigned u = static_cast<unsigned char>(*c);
        const int i = u >= 0x20 && u < 0x7f ? int(u) - 0x20 : 0;
        const int width = GameGlyphs[i][1];
        if (width == 0) {
            x += GameFontSpace * k;
            continue;
        }
        const float cx = float((i % 85) * 24 + GameGlyphs[i][0]), cy = float(128 + (i / 85) * 32);
        dl->AddImage(tex, ImVec2(x, pos.y), ImVec2(x + float(width) * k, pos.y + 32.0f * ky),
                     ImVec2(cx / 2048.0f, cy / 256.0f), ImVec2((cx + float(width)) / 2048.0f, (cy + 32.0f) / 256.0f), color);
        x += (float(width) + GameFontGap) * k;
    }
}

void NativePage(bool interactive) {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const ImVec2 screen = io.DisplaySize;
    const float s = std::min(screen.y / 1080.0f, screen.x / 1920.0f);
    const float ox = (screen.x - 1920.0f * s) * 0.5f, oy = (screen.y - 1080.0f * s) * 0.5f;
    auto X = [&](float x) { return ox + x * s; };
    auto Y = [&](float y) { return oy + y * s; };
    auto pressed = [interactive](std::initializer_list<ImGuiKey> keys, bool repeat = true) {
        if (!interactive) return false;
        for (ImGuiKey key : keys) {
            if (ImGui::IsKeyPressed(key, repeat)) return true;
        }
        return false;
    };
    const bool mouse_on = interactive;

    // The game's page animates in first.
    if (native_page_frames.fetch_add(1) < 15) {
        return;
    }

    // The rows: this page shows what a player tunes; the debug-only rows stay in the full menu.
    std::vector<Row> all = DisplayTab(), rows;
    for (Row& row : all) {
        if (row.kind == Row::Kind::Header || row.kind == Row::Kind::Action || row.label == "Show FPS" ||
            row.label == "AA debug view" || row.label == "DW3 Remastered ground") {
            continue;
        }
        rows.push_back(std::move(row));
    }
    const int action_first = int(rows.size());
    rows.push_back(Action("Restore Defaults",
                          "Back to the closest to the PS4 game: 1080p, 60 FPS, no anti-aliasing, HD "
                          "textures off, the game's own filtering. Press Apply to restart with them.",
                          [] {
                              auto& v = UcSettings::Get();
                              v.output_res = 0;   // 1920x1080
                              v.frame_rate = UcSettings::FrameRate60;
                              v.vrr = false;
                              v.frame_pacing = 0; // locked
                              v.frame_gen = UcSettings::FrameGenOff;
                              v.aa_mode = UcSettings::AaOff;
                              v.preset = UcSettings::NativeAA;
                              v.taa_mode = UcSettings::TaaClassic;
                              v.anisotropy = 0;   // the game's own
                              v.hd_textures = false;
                              v.dof_strength = 100;
                              v.fov = 100;
                              dirty = true;
                          }));
    rows.push_back(Action("Apply", NeedsRestart() ? "Some changes need a restart: saves the settings and restarts the game now (unsaved progress is lost)."
                                                  : "Back to the Options list. Changes are saved.",
                          [] {
                              if (NeedsRestart()) {
                                  UcSettings::Save();
                                  runtime_restart();
                              } else {
                                  SetOpen(false);
                              }
                          }));
    if (rows.empty()) return;

    static std::string selected_row;
    static int sel = 0, first_visible = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].label == selected_row) {
            sel = int(i);
            break;
        }
    }
    sel = std::clamp(sel, 0, int(rows.size()) - 1);
    if (pressed({ImGuiKey_GamepadDpadUp, ImGuiKey_UpArrow})) {
        sel = (sel + int(rows.size()) - 1) % int(rows.size());
        UcNativeMenu::PlaySound(1);
    }
    if (pressed({ImGuiKey_GamepadDpadDown, ImGuiKey_DownArrow})) {
        sel = (sel + 1) % int(rows.size());
        UcNativeMenu::PlaySound(1);
    }
    if (interactive && io.MouseWheel != 0.0f) {
        const int next = std::clamp(sel + (io.MouseWheel > 0.0f ? -1 : 1), 0, int(rows.size()) - 1);
        if (next != sel) {
            sel = next;
            UcNativeMenu::PlaySound(1);
        }
    }

    const float step = 48.0f, cell_h = 44.0f, list_top = 213.0f;
    const float block_top = 789.0f; // the game's Restore Defaults / Apply
    const float list_bottom = 775.0f;
    const int visible = std::max(int((list_bottom - list_top) / step), 1);
    if (sel < action_first) {
        if (sel < first_visible) first_visible = sel;
        if (sel >= first_visible + visible) first_visible = sel - visible + 1;
    }
    first_visible = std::clamp(first_visible, 0, std::max(action_first - visible, 0));

    const float columns[3] = {654.0f, 955.0f, 1254.0f};
    const float text_size = 31.0f * s;
    const float game_k = 0.873f * s, game_ky = 1.15f * s; // measured on the game's rows
    auto width_of = [&](const char* text) {
        return game_font.set ? GameTextWidth(text, game_k) : TextSize(font_medium, text_size, text).x;
    };
    auto text_at = [&](float x, float cy, const char* text, ImU32 color) {
        if (game_font.set) {
            GameText(dl, ImVec2(x, cy - 16.0f * game_ky), game_k, game_ky, color, text);
        } else {
            const ImVec2 t = TextSize(font_medium, text_size, text);
            dl->AddText(font_medium, text_size, ImVec2(x, cy - t.y * 0.5f), color, text);
        }
    };
    auto centred = [&](ImVec2 a, ImVec2 b, const char* text, ImU32 color) {
        text_at((a.x + b.x - width_of(text)) * 0.5f, (a.y + b.y) * 0.5f, text, color);
    };
    int clicked_row = -1, clicked_column = -1, clicked_dir = 0;
    for (int i = 0; i < int(rows.size()); ++i) {
        Row& row = rows[i];
        const bool is_action = i >= action_first;
        if (!is_action && (i < first_visible || i >= first_visible + visible)) continue;
        const float top = is_action ? block_top + float(i - action_first) * step
                                    : list_top + float(i - first_visible) * step;
        const float y0 = Y(top), y1 = Y(top + cell_h);
        const ImRect whole(ImVec2(X(205.0f), y0), ImVec2(X(is_action ? 544.0f : 1718.0f), y1));
        const bool hovered = mouse_on && whole.Contains(io.MousePos);
        if (hovered && (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f || io.MouseClicked[0])) sel = i;
        const bool is_sel = i == sel;
        const float alpha = row.enabled ? 1.0f : 0.45f;

        if (is_action) {
            DrawCaps(dl, X(205.0f), X(529.0f), y0, y1, s, is_sel);
            const ImVec2 a(X(225.0f), y0), b(X(521.0f), y1);
            DrawCell(dl, a, b, s, is_sel);
            centred(a, b, row.label.c_str(),
                    is_sel ? IM_COL32(70, 30, 10, 255) : IM_COL32(192, 188, 180, 255));
            if (hovered && io.MouseClicked[0]) clicked_row = i;
            continue;
        }
        DrawCaps(dl, X(205.0f), X(1703.0f), y0, y1, s, is_sel);
        const ImVec2 la(X(225.0f), y0), lb(X(521.0f), y1);
        const ImVec2 ca(X(525.0f), y0), cb(X(1695.0f), y1);
        DrawCell(dl, la, lb, s, is_sel);
        DrawCell(dl, ca, cb, s, is_sel);
        centred(la, lb, row.label.c_str(), Fade(is_sel ? IM_COL32(70, 30, 10, 255) : IM_COL32(192, 188, 180, 255), alpha));

        const ImU32 current = Fade(is_sel ? IM_COL32(168, 44, 14, 255) : IM_COL32(250, 165, 60, 255), alpha);
        const ImU32 other = Fade(is_sel ? IM_COL32(120, 76, 46, 255) : IM_COL32(142, 138, 130, 255), alpha);
        const float tcy = (y0 + y1) * 0.5f;
        auto option = [&](float x, const char* text, bool on, ImU32 color) {
            if (on) DrawCheck(dl, ImVec2(X(x - 36.0f), tcy - 15.0f * s), s, is_sel);
            text_at(X(x), tcy, text, color);
        };
        if (row.kind == Row::Kind::Toggle) {
            const bool on = row.get_on();
            option(columns[0], "On", on, on ? current : other);
            option(columns[1], "Off", !on, on ? other : current);
            if (hovered && io.MouseClicked[0] && row.enabled) {
                const bool want = io.MousePos.x < X(columns[1] - 36.0f);
                if (want != on) row.set_on(want);
            }
        } else if (row.kind == Row::Kind::Choice && row.options.size() <= 3) {
            for (int o = 0; o < int(row.options.size()); ++o) {
                const bool can = !row.allowed || row.allowed(o);
                option(columns[o], row.options[o].c_str(), o == row.index,
                       o == row.index ? current : (can ? other : Fade(other, 0.4f)));
                if (hovered && io.MouseClicked[0] && io.MousePos.x >= X(columns[o] - 36.0f) &&
                    (o + 1 == int(row.options.size()) || io.MousePos.x < X(columns[o + 1] - 36.0f))) {
                    clicked_row = i;
                    clicked_column = o;
                }
            }
        } else if (row.kind == Row::Kind::Choice) {
            // More choices than columns: the current one between arrows.
            const float x = columns[0] + 26.0f;
            DrawCheck(dl, ImVec2(X(columns[0] - 36.0f), tcy - 15.0f * s), s, is_sel);
            const char* text = row.options[row.index].c_str();
            const ImVec2 t(width_of(text), 0.0f);
            text_at(X(x), tcy, text, current);
            const float ax0 = X(columns[0] + 6.0f), ax1 = X(x) + t.x + 12.0f * s;
            const ImU32 arrow = is_sel ? IM_COL32(150, 60, 20, 255) : IM_COL32(170, 160, 146, 255);
            if (row.enabled && NextAllowed(row, row.index, -1) >= 0) {
                dl->AddTriangleFilled(ImVec2(ax0, tcy), ImVec2(ax0 + 12.0f * s, tcy - 9.0f * s), ImVec2(ax0 + 12.0f * s, tcy + 9.0f * s), arrow);
            }
            if (row.enabled && NextAllowed(row, row.index, 1) >= 0) {
                dl->AddTriangleFilled(ImVec2(ax1 + 12.0f * s, tcy), ImVec2(ax1, tcy - 9.0f * s), ImVec2(ax1, tcy + 9.0f * s), arrow);
            }
            if (hovered && io.MouseClicked[0]) {
                clicked_row = i;
                clicked_dir = io.MousePos.x < X(x) + t.x * 0.5f ? -1 : 1;
            }
        }
        if (!row.badge.empty()) {
            const ImVec2 t = TextSize(font_medium, 22.0f * s, row.badge.c_str());
            dl->AddText(font_medium, 22.0f * s, ImVec2(X(1680.0f) - t.x, tcy - t.y * 0.5f),
                        is_sel ? IM_COL32(120, 50, 20, 255) : IM_COL32(190, 150, 90, 255), row.badge.c_str());
        }
    }

    // A scroll hint when the list is longer than the panel.
    if (action_first > visible) {
        const float bx = X(1732.0f), by0 = Y(list_top), by1 = Y(list_bottom - 4.0f);
        const float h = (by1 - by0) * float(visible) / float(action_first);
        const float t = by0 + (by1 - by0 - h) * float(first_visible) / float(std::max(action_first - visible, 1));
        dl->AddRectFilled(ImVec2(bx, by0), ImVec2(bx + 5.0f * s, by1), IM_COL32(30, 27, 24, 200), 2.0f * s);
        dl->AddRectFilled(ImVec2(bx, t), ImVec2(bx + 5.0f * s, t + h), IM_COL32(244, 170, 100, 255), 2.0f * s);
    }

    // What the selected row does, beside the bottom block.
    if (!rows[sel].help.empty()) {
        const ImU32 help = IM_COL32(214, 210, 202, 255);
        if (game_font.set) {
            const float k = 0.7f * s, ky = 0.92f * s, room = 1100.0f * s;
            std::string line, word;
            float y = Y(790.0f);
            const std::string& all_help = rows[sel].help;
            for (size_t c = 0; c <= all_help.size(); ++c) {
                if (c < all_help.size() && all_help[c] != ' ') {
                    word += all_help[c];
                    continue;
                }
                const std::string next = line.empty() ? word : line + " " + word;
                if (GameTextWidth(next.c_str(), k) > room) {
                    GameText(dl, ImVec2(X(585.0f), y), k, ky, help, line.c_str());
                    y += 27.0f * s;
                    line = word;
                } else {
                    line = next;
                }
                word.clear();
            }
            GameText(dl, ImVec2(X(585.0f), y), k, ky, help, line.c_str());
        } else {
            dl->AddText(font_medium, 25.0f * s, ImVec2(X(585.0f), Y(795.0f)), help, rows[sel].help.c_str(), nullptr, 1100.0f * s);
        }
    }

    // Input on the selected row.
    Row& row = rows[sel];
    if (pressed({ImGuiKey_GamepadFaceDown, ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space}, false)) {
        UcNativeMenu::PlaySound(2);
        Activate(row, 0);
    } else if (pressed({ImGuiKey_GamepadDpadLeft, ImGuiKey_LeftArrow})) {
        if (row.kind == Row::Kind::Toggle) {
            if (row.enabled && !row.get_on()) { // On is the left column here
                row.set_on(true);
                UcNativeMenu::PlaySound(1);
            }
        } else if (row.kind == Row::Kind::Choice && row.enabled && NextAllowed(row, row.index, -1) >= 0) {
            Activate(row, -1);
            UcNativeMenu::PlaySound(1);
        }
    } else if (pressed({ImGuiKey_GamepadDpadRight, ImGuiKey_RightArrow})) {
        if (row.kind == Row::Kind::Toggle) {
            if (row.enabled && row.get_on()) {
                row.set_on(false);
                UcNativeMenu::PlaySound(1);
            }
        } else if (row.kind == Row::Kind::Choice && row.enabled && NextAllowed(row, row.index, 1) >= 0) {
            Activate(row, 1);
            UcNativeMenu::PlaySound(1);
        }
    }
    if (clicked_row >= 0) {
        Row& target = rows[clicked_row];
        if (clicked_column >= 0) {
            if (target.enabled && clicked_column != target.index &&
                (!target.allowed || target.allowed(clicked_column))) {
                target.choose(clicked_column);
            }
        } else {
            Activate(target, clicked_dir);
        }
    }
    selected_row = rows[sel].label;

    if (pressed({ImGuiKey_GamepadFaceRight}, false)) {
        SetOpen(false);
    }
}

// The game's text dialog: what is typed, and how to finish (keyboard or controller).
void TextEntryBox() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.42f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(viewport->WorkSize.x * 0.32f, 0.0f),
                                        ImVec2(viewport->WorkSize.x * 0.8f, FLT_MAX));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::Begin("##text_entry", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextColored(ImVec4(0.85f, 0.72f, 0.45f, 1.0f), "%s", text_entry_prompt.c_str());
    ImGui::Separator();
    ImGui::SetWindowFontScale(1.4f);
    ImGui::Text("%s_", text_entry_text.c_str());
    ImGui::SetWindowFontScale(1.0f);
    ImGui::Separator();
    ImGui::TextDisabled("Keyboard: type, Backspace to erase, Enter = OK, Esc = cancel");
    ImGui::TextDisabled("Controller: Cross (A) = OK, Circle (B) = cancel");
    ImGui::End();
}

void FpsCounter() {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    // Top right; at the left while the menu's bar is open there.
    const bool at_left = menu_open;
    ImGui::SetNextWindowPos(ImVec2(at_left ? viewport->WorkPos.x + pad : viewport->WorkPos.x + viewport->WorkSize.x - pad,
                                   viewport->WorkPos.y + pad),
                            ImGuiCond_Always, ImVec2(at_left ? 0.0f : 1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.5f);
    ImGui::Begin("##fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing);
    const auto& s = UcSettings::Get();
    // dw8port: with frame generation running, the game's own rate and the rate shown.
    const bool generating =
        game_ms_avg > 0.0f && std::chrono::steady_clock::now() - last_generated_present <
                                  std::chrono::milliseconds(500);
    if (generating) {
        ImGui::Text("%.0f FPS game  %.0f FPS shown (frame generation)  %.1f ms",
                    1000.0f / game_ms_avg, frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f,
                    game_ms_avg);
        ImGui::End();
        return;
    }
    ImGui::Text("%.0f FPS  %.1f ms  %s", frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f,
                frame_ms_avg,
                s.upscaler == UcSettings::UpscalerFsr3   ? "FSR 3.1"
                : s.upscaler == UcSettings::UpscalerFsr4 ? "FSR 4"
                : s.upscaler == UcSettings::UpscalerFsr411 ? "FSR 4.1.1"
                : s.upscaler == UcSettings::UpscalerTaa ? "TAA"
                : s.upscaler == UcSettings::UpscalerDlss ? "DLSS"
                                                         : "");
    ImGui::End();
}

} // namespace

void SetGameDirectory(const std::string& app0) {
    game_dir = app0;
}

void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count) {
    std::scoped_lock lock{imgui_mutex};
    if (initialized) {
        return;
    }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // window positions are not kept
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "ucport";

    // Parchment and ink for the small windows (text entry, FPS counter).
    ImGui::StyleColorsLight();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.94f, 0.90f, 0.81f, 0.92f);
    style.Colors[ImGuiCol_Text] = ImVec4(0.17f, 0.11f, 0.07f, 1.0f);
    style.Colors[ImGuiCol_Border] = ImVec4(0.29f, 0.20f, 0.11f, 0.8f);
    style.Colors[ImGuiCol_Separator] = ImVec4(0.60f, 0.41f, 0.17f, 0.6f);

    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false;
    font_text = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(uc_font_ttf),
                                               int(uc_font_ttf_end - uc_font_ttf), 18.0f, &font_config);
    font_medium = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(uc_font_medium_ttf),
                                                 int(uc_font_medium_ttf_end - uc_font_medium_ttf),
                                                 24.0f, &font_config);
    font_bold = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(uc_font_bold_ttf),
                                               int(uc_font_bold_ttf_end - uc_font_bold_ttf), 24.0f,
                                               &font_config);
#ifdef _WIN32
    // dw8port: the menu's serif, from the player's Windows (never shipped); optional.
    {
        char windows[MAX_PATH] = {};
        if (GetWindowsDirectoryA(windows, MAX_PATH) != 0) {
            const std::string path = std::string(windows) + "\\Fonts\\timesbd.ttf";
            if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                font_serif = io.Fonts->AddFontFromFileTTF(path.c_str(), 24.0f);
            }
        }
    }
#endif
    io.FontDefault = font_text;

    const vk::Instance vk_instance = instance.GetInstance();
    ImGui_ImplVulkan_LoadFunctions(
        instance.ApiVersion(),
        [](const char* name, void* user) {
            return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(
                *static_cast<const vk::Instance*>(user), name);
        },
        const_cast<vk::Instance*>(&vk_instance));

    const VkFormat color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = instance.ApiVersion();
    info.Instance = vk_instance;
    info.PhysicalDevice = instance.GetPhysicalDevice();
    info.Device = instance.GetDevice();
    info.QueueFamily = instance.GetGraphicsQueueFamilyIndex();
    info.Queue = instance.GetGraphicsQueue();
    info.DescriptorPoolSize = 16;
    info.MinImageCount = std::max(image_count, 2u);
    info.ImageCount = std::max(image_count, 2u);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    if (!ImGui_ImplVulkan_Init(&info)) {
        std::printf("Overlay: ImGui Vulkan backend init failed\n");
        ImGui::DestroyContext();
        return;
    }
    LoadBackdrop(instance);
    initialized = true;
    std::printf("Overlay: menu ready (F10, Insert or L3+R3)\n");
}

void UpdateTextInput(SDL_Window* window) {
    bool want = false;
    {
        std::scoped_lock lock{imgui_mutex};
        want = initialized && menu_open && ImGui::GetIO().WantTextInput;
    }
    if (want != SDL_TextInputActive(window)) {
        if (want) {
            SDL_StartTextInput(window);
        } else {
            SDL_StopTextInput(window);
        }
    }
    // Fullscreen follows the menu setting (SDL window calls belong to this thread).
    const bool fullscreen = UcSettings::Get().fullscreen;
    if (fullscreen != ((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0)) {
        SDL_SetWindowFullscreen(window, fullscreen);
    }
}

bool HandleEvent(const SDL_Event& event) {
    std::scoped_lock lock{imgui_mutex};
    if (!initialized) {
        return false;
    }
    ImGuiIO& io = ImGui::GetIO();
    const bool is_open = menu_open;
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = event.type == SDL_EVENT_KEY_DOWN;
        const bool menu_key = event.key.key == SDLK_INSERT || event.key.key == SDLK_F10;
        if (down && !event.key.repeat && (menu_key || (is_open && event.key.key == SDLK_ESCAPE))) {
            last_device = Device::Keyboard;
            SetOpen(menu_key ? !is_open : false);
            return true;
        }
        if (!is_open) {
            return false;
        }
        last_device = Device::Keyboard;
        io.AddKeyEvent(ImGuiMod_Ctrl, (event.key.mod & SDL_KMOD_CTRL) != 0);
        io.AddKeyEvent(ImGuiMod_Shift, (event.key.mod & SDL_KMOD_SHIFT) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, (event.key.mod & SDL_KMOD_ALT) != 0);
        if (const ImGuiKey key = KeyFromSdl(event.key.key); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const u8 button = event.gbutton.button;
        if (down) {
            last_device = DeviceOf(event.gbutton.which);
            last_pad = GlyphSetOf(event.gbutton.which);
        }
        if (button == SDL_GAMEPAD_BUTTON_LEFT_STICK) {
            l3_down = down;
        } else if (button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) {
            r3_down = down;
        }
        if (down && l3_down && r3_down) {
            SetOpen(!is_open);
            return true;
        }
        if (!is_open) {
            return false;
        }
        if (const ImGuiKey key = KeyFromGamepad(button); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!is_open) {
            return false;
        }
        // dw8port: the left stick navigates like the D-pad (with hysteresis).
        static bool held[4] = {};
        const int axis = event.gaxis.axis;
        if (axis == SDL_GAMEPAD_AXIS_LEFTX || axis == SDL_GAMEPAD_AXIS_LEFTY) {
            const int value = event.gaxis.value;
            const int base = axis == SDL_GAMEPAD_AXIS_LEFTX ? 0 : 2;
            const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight,
                                      ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadDown};
            for (int dir = 0; dir < 2; ++dir) {
                const int along = dir == 0 ? -value : value;
                const bool want = held[base + dir] ? along > 12000 : along > 20000;
                if (want != held[base + dir]) {
                    held[base + dir] = want;
                    io.AddKeyEvent(keys[base + dir], want);
                }
            }
        }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT: {
        if (!is_open) {
            return false;
        }
        io.AddInputCharactersUTF8(event.text.text);
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!is_open) {
            return false;
        }
        const ImVec2 pos = MousePos(event.motion.windowID, event.motion.x, event.motion.y);
        io.AddMousePosEvent(pos.x, pos.y);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (!is_open) {
            return false;
        }
        last_device = Device::Keyboard;
        const int button = event.button.button == SDL_BUTTON_LEFT    ? 0
                           : event.button.button == SDL_BUTTON_RIGHT  ? 1
                           : event.button.button == SDL_BUTTON_MIDDLE ? 2
                                                                      : -1;
        if (button >= 0) {
            // The click's own position (no motion event may have come since the cursor moved).
            const ImVec2 pos = MousePos(event.button.windowID, event.button.x, event.button.y);
            io.AddMousePosEvent(pos.x, pos.y);
            io.AddMouseButtonEvent(button, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (!is_open) {
            return false;
        }
        io.AddMouseWheelEvent(event.wheel.x, event.wheel.y);
        return true;
    default:
        return false;
    }
}

bool Visible() {
    return initialized && (menu_open || banner_from != std::chrono::steady_clock::time_point{} || text_entry_active || UcSettings::Get().show_fps ||
                           (native_closing_until.load() > 0.0) ||
                           UcExtras::ToastVisible());
}

void Open() {
    SetOpen(true);
}

void OpenNativePage() {
    native_page_frames = 0;
    native_page = true;
    SetOpen(true);
}

bool CapturesInput() {
    return menu_open || text_entry_active;
}

void SetTextEntry(bool active, const std::string& prompt, const std::string& text) {
    std::scoped_lock lock{imgui_mutex};
    text_entry_active = active;
    text_entry_prompt = prompt;
    text_entry_text = text;
}

// Called for every presented frame (generated ones included): the interval for the FPS readout
// and UC_FPS_LOG.
/// The glyph set of the game's own button prompts (texture replacement, tex_replace.h).
void UpdateGameGlyphs() {
    using namespace VideoCore::TexReplace;
    int set;
    switch (UcSettings::Get().button_icons.load()) {
    case UcSettings::IconsPlayStation: set = GlyphsPlayStation; break;
    case UcSettings::IconsPS5: set = GlyphsPS5; break;
    case UcSettings::IconsXbox: set = GlyphsXbox; break;
    case UcSettings::IconsSwitch: set = GlyphsSwitch; break;
    default:
        set = last_pad.load();
        if (set < 0) {
            int count = 0;
            SDL_JoystickID* pads = SDL_GetGamepads(&count);
            set = pads && count > 0 ? GlyphSetOf(pads[0]) : GlyphsPlayStation;
            SDL_free(pads);
        }
        break;
    }
    SetGlyphSet(set);
}

void NotePresent(bool generated) {
    const auto now = std::chrono::steady_clock::now();
    if (generated) {
        // dw8port: a generated frame: the readout's interval only; the per-frame work below
        // (cheats, native menu, pacing data) stays once per game frame.
        last_generated_present = now;
        const float ms = std::chrono::duration<float, std::milli>(now - last_present).count();
        last_present = now;
        last_present_ms = ms;
        if (ms > 0.0f && ms < 1000.0f) {
            frame_ms_avg = frame_ms_avg == 0.0f ? ms : frame_ms_avg * 0.95f + ms * 0.05f;
        }
        return;
    }
    {
        const float ms = std::chrono::duration<float, std::milli>(now - last_game_present).count();
        last_game_present = now;
        if (ms > 0.0f && ms < 1000.0f) {
            game_ms_avg = game_ms_avg == 0.0f ? ms : game_ms_avg * 0.95f + ms * 0.05f;
        }
    }
    if (!banner_done && initialized) {
        // dw8port: the banner that names the menu's keys, a moment after the first picture.
        if (banner_from == std::chrono::steady_clock::time_point{}) {
            if (UcSettings::Get().menu_banner) {
                banner_from = now + std::chrono::milliseconds(1200);
            } else {
                banner_done = true;
            }
        } else if (now - banner_from > std::chrono::seconds(10)) {
            banner_from = {};
            banner_done = true;
        }
    }
    UpdateGameGlyphs();
    {
        // dw8port: HD textures on/off (menu), and off while UC_HD_TOGGLE_FILE exists (A/B shots).
        static const char* toggle_file = std::getenv("UC_HD_TOGGLE_FILE");
        static auto next_check = now;
        static bool file_off = false;
        if (toggle_file && toggle_file[0] && now >= next_check) {
            next_check = now + std::chrono::milliseconds(250);
            std::error_code ec;
            file_off = std::filesystem::exists(toggle_file, ec);
        }
        VideoCore::TexReplace::SetHdEnabled(UcSettings::Get().hd_textures.load() && !file_off);
        VideoCore::TexReplace::SetDw3rEnabled(UcSettings::Get().dw3r_textures.load() && !file_off);
        const int aniso = UcSettings::Get().anisotropy.load(std::memory_order_relaxed);
        VideoCore::SetForcedAnisotropy(aniso > 0 ? 1 << aniso : 0);
    }
    UcCheats::Tick();
    UcExtras::OnPresent(); // dw8port: Discord presence, startup timing
    UcNativeMenu::Tick(); // dw8port: the game's own entries (Options > GRAPHICS, QUIT GAME)
    if (float* fov = FovScale()) {
        // dw8port (ultrawide agent): a narrower output than 16:9 keeps the horizontal view.
        // Cutscenes keep the game's own field of view (ucport_cutscene.h).
        const float menu = float(UcSettings::Get().fov.load(std::memory_order_relaxed)) / 100.0f;
        *fov = UcCutscene::Fov(menu) * UcAspect::FovFactor();
    }
    UpdatePacing();
    UcFpsProbe::Tick(); // dw8port (fps_audit): DW8_FPS_PROBE=1 logs the logic rates once a second
    UcSettings::SyncAntiAliasing();
    const float ms = std::chrono::duration<float, std::milli>(now - last_present).count();
    last_present = now;
    last_present_ms = ms;
    if (ms > 0.0f && ms < 1000.0f) {
        frame_ms_avg = frame_ms_avg == 0.0f ? ms : frame_ms_avg * 0.95f + ms * 0.05f;
    }
    // UC_FPS_LOG=1: presents per second and the slowest frame, every 5 seconds (test runs).
    static const bool fps_log = [] {
        const char* env = std::getenv("UC_FPS_LOG");
        return env && env[0] == '1';
    }();
    if (fps_log) {
        static auto window_start = now;
        static int frames = 0;
        static float worst = 0.0f;
        ++frames;
        worst = std::max(worst, ms < 1000.0f ? ms : 0.0f);
        const float elapsed = std::chrono::duration<float>(now - window_start).count();
        if (elapsed >= 5.0f) {
            std::printf("Frame rate: %.1f FPS, slowest frame %.1f ms\n", frames / elapsed, worst);
            window_start = now;
            frames = 0;
            worst = 0.0f;
        }
    }
}

void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent) {
    const auto now = std::chrono::steady_clock::now();
    const float ms = last_present_ms;
    if (!Visible()) {
        return;
    }
    std::scoped_lock lock{imgui_mutex};
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(extent.width), float(extent.height));
    draw_width = extent.width;
    draw_height = extent.height;
    io.DeltaTime = ms > 0.0f && ms < 1000.0f ? ms / 1000.0f : 1.0f / 60.0f;
    // UI scale follows the display height (1080p = 1).
    const float scale = std::max(float(extent.height) / 1080.0f, 0.75f);
    if (std::abs(scale - base_scale) > 0.01f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale / base_scale);
        style.FontScaleMain = scale;
        base_scale = scale;
    }

    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (menu_open) {
        if (native_page) {
            NativePage(true);
        } else {
            Menu();
        }
    } else if (native_closing_until.load() > 0.0) {
        if (ImGui::GetTime() < native_closing_until.load()) {
            NativePage(false);
        } else {
            native_closing_until = 0.0;
        }
    }
    // Changes are saved as they are made (the game may be closed with the menu open).
    if (menu_open && dirty && now - last_save > std::chrono::milliseconds(500)) {
        dirty = false;
        last_save = now;
        UcSettings::Save();
    }
    if (UcSettings::Get().show_fps && !(menu_open && native_page)) {
        FpsCounter();
    }
    if (!menu_open && banner_from != std::chrono::steady_clock::time_point{}) {
        DrawBanner(std::chrono::duration<float>(now - banner_from).count());
    }
    if (text_entry_active) {
        TextEntryBox();
    }
    UcExtras::DrawToasts(base_scale, font_bold, font_text); // dw8port: achievement notices
    ImGui::Render();

    const vk::RenderingAttachmentInfo attachment{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {{0, 0}, extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    {
        // Font atlas uploads submit to the graphics queue themselves.
        std::scoped_lock submit_lock{Vulkan::Scheduler::submit_mutex};
        ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmdbuf);
    }
    cmdbuf.endRendering();
}

} // namespace UcOverlay
