// SPDX-License-Identifier: GPL-2.0-or-later
// ucport: in-game settings menu, drawn with Dear ImGui by the presenter into the swapchain image
// after the game frame, at display resolution. Insert (keyboard) or L3+R3 (gamepad) opens it;
// while it is open the game gets no pad/keyboard input. Settings live in ucport_settings.h.
// The look follows the collection's own menus: the game's sce_sys/pic0 artwork (parchment and
// Drake) as the backdrop, a parchment panel with tabs, and button glyphs in the chosen style.

#pragma once

#include <string>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

union SDL_Event;
struct SDL_Window;

namespace Vulkan {
class Instance;
}

namespace UcOverlay {

/// The game folder (app0): the menu backdrop is its sce_sys/pic0.dds. Before Init.
void SetGameDirectory(const std::string& app0);

/// Present thread, once: the ImGui context and its Vulkan backend.
void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count);

/// Window thread, for every SDL event: true when the menu consumed it.
bool HandleEvent(const SDL_Event& event);
/// Turns SDL text input on while the menu edits a value, and applies the fullscreen setting
/// (window thread, once per poll).
void UpdateTextInput(SDL_Window* window);

/// Whether anything is drawn this frame (menu open or FPS counter on).
bool Visible();

/// Present thread: draws into `view` (layout ColorAttachmentOptimal).
void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent);

/// The menu is open or a text entry is shown: the game's input is held neutral.
bool CapturesInput();
/// dw8port: opens the menu (the game's own Options > GRAPHICS entry, ucport_native_menu.cpp).
void Open();
/// dw8port: the same, as the page drawn like the game's own option pages (Options > GRAPHICS).
void OpenNativePage();
/// Every presented frame (FPS readout; UC_FPS_LOG=1 prints the rate every 5 seconds).
/// dw8port: `generated`: a frame made by frame generation, not one of the game's: only counted.
void NotePresent(bool generated = false);

/// Window thread: the game's text dialog (sceImeDialog). Shown as a box on screen until
/// `active` is false; typing goes to the window (sdl_window), the box only displays it.
void SetTextEntry(bool active, const std::string& prompt, const std::string& text);

} // namespace UcOverlay
