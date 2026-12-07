// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: native menu entries (ucport_native_menu.h). Modelled on OCTR's bbport_graphics_tab
// (the Options menu's hidden tab opens the port's menu, a hidden main-menu button quits), with
// DW8's static code patch instead of runtime detours.
#include "ucport_native_menu.h"

#include <atomic>
#include <cstdint>
#include <cstdio>

#include <SDL3/SDL.h>

#include "ucport_overlay.h"
#include "ucport_settings.h"

extern "C" void* runtime_patch_variable(std::uint64_t offset, std::uint64_t length);

namespace UcNativeMenu {
namespace {

// tools/dw8_native_menu.py: MENU_DATA, 16 bytes made writable by the patch; +0 the request.
constexpr std::uint64_t MenuData = 0x1121E00;
constexpr std::uint64_t MenuDataSize = 16;
enum Request : std::uint8_t { None = 0, OpenMenu = 1, Quit = 2 };

std::uint8_t* Cell() {
    // Looked up until found: the first frames can come before the patches are applied, and
    // without the patch (setting off) there is nothing to find.
    static std::atomic<std::uint8_t*> cell{nullptr};
    std::uint8_t* found = cell.load(std::memory_order_relaxed);
    if (!found) {
        found = static_cast<std::uint8_t*>(runtime_patch_variable(MenuData, MenuDataSize));
        if (found) {
            std::printf("Native menu: entries hooked (Options > GRAPHICS, main menu > QUIT GAME)\n");
            cell.store(found, std::memory_order_relaxed);
        }
    }
    return found;
}

} // namespace

bool Available() {
    return Cell() != nullptr;
}

void PlaySound(int kind) {
    if (std::uint8_t* cell = Cell()) {
        __atomic_store_n(cell + 1, std::uint8_t(kind), __ATOMIC_RELEASE);
    }
}

void Tick() {
    std::uint8_t* cell = Cell();
    if (!cell) {
        return;
    }
    // The game's thread writes the byte; this (present) thread takes it.
    const std::uint8_t request = __atomic_exchange_n(cell, std::uint8_t(None), __ATOMIC_ACQ_REL);
    switch (request) {
    case OpenMenu:
        std::printf("Native menu: Options > Graphics\n");
        std::fflush(stdout);
        UcOverlay::OpenNativePage();
        break;
    case Quit:
        // The same path as the menu's own Quit row and closing the window (window.cpp).
        std::printf("Native menu: Quit Game\n");
        std::fflush(stdout);
        UcSettings::Save();
        {
            SDL_Event event{};
            event.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&event);
        }
        break;
    default:
        break;
    }
}

} // namespace UcNativeMenu
