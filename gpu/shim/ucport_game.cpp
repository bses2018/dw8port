// SPDX-License-Identifier: GPL-2.0-or-later
#include "ucport_game.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "ucport_settings.h"

extern "C" unsigned char* uc_image_base; // uncharted (probe.c)

namespace UcGame {

const OptionInfo Options[OptionCount] = {
    {"dof", "Depth of field",
     "The game's own \"Enable Depth of Field\" switch (developer Rendering menu). Off = no "
     "distance blur."},
    {"camera_motion_blur", "Camera motion blur",
     "The game's \"Enable Camera Motion Blur\": blur when the camera turns."},
    {"object_motion_blur", "Object motion blur",
     "The game's \"Enable Object Motion Blur\": blur on moving characters and objects."},
};

namespace {

// Each flag: a pointer slot in the image (filled by relocation at load), then the flag's offset
// from the object it points to. From the menu code (eboot 1.02):
//   0x101bf0: [0x94ac10] + 0x87   "Enable Depth of Field"
//   0x4cb552: [0x94abd8] + 0x1b9  "Enable Camera Motion Blur"
//   0x4cb5d4: [0x94abd8] + 0x1ba  "Enable Object Motion Blur"
// ([0x94abd8] + 0x1c2 is "Enable Dynamic Lights": deliberately left alone.)
struct Location {
    uint64_t slot;
    uint32_t offset;
};
constexpr Location locations[OptionCount] = {
    {0x94ac10, 0x87},
    {0x94abd8, 0x1b9},
    {0x94abd8, 0x1ba},
};

int saved[OptionCount] = {-1, -1, -1}; ///< the game's value, kept while forced off
bool forced[OptionCount] = {};

uint8_t* Flag(Option option) {
    if (!uc_image_base) {
        return nullptr;
    }
    uint64_t object = 0;
    std::memcpy(&object, uc_image_base + locations[option].slot, sizeof(object));
    return object ? reinterpret_cast<uint8_t*>(object) + locations[option].offset : nullptr;
}

} // namespace

void Apply() {
    auto& s = UcSettings::Get();
    for (int i = 0; i < OptionCount; ++i) {
        const auto option = static_cast<Option>(i);
        uint8_t* flag = Flag(option);
        if (!flag) {
            continue;
        }
        const bool off = !s.game_options[i];
        if (off && !forced[i]) {
            saved[i] = *flag;
            forced[i] = true;
            std::printf("Game option %s: forced off (game value %d)\n", Options[i].key, saved[i]);
        } else if (!off && forced[i]) {
            *flag = static_cast<uint8_t>(saved[i]);
            forced[i] = false;
            std::printf("Game option %s: game value %d restored\n", Options[i].key, saved[i]);
        }
        if (off) {
            *flag = 0;
        }
    }
}

int GameValue(Option option) {
    if (forced[option]) {
        return saved[option];
    }
    const uint8_t* flag = Flag(option);
    return flag ? *flag : -1;
}

} // namespace UcGame
