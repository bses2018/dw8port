// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Uncharted fixes: the game's full-screen post-processing passes, identified by pixel shader
// hash. The renderer notes each one per frame (overlay list) and clears the targets of the
// disabled ones instead of drawing (a cleared depth-of-field mask = no blur).
namespace UcPasses {

struct Pass {
    uint64_t hash;
    uint32_t width, height;
    uint32_t format; ///< vk::Format of the first color target
    uint32_t targets;
    uint32_t count; ///< draws with this shader in the frame
};

/// Once per frame (a draw to a display buffer): re-reads the fixes settings when changed.
void EndFrame();
/// A full-screen draw with this pixel shader and first target.
void Note(uint64_t hash, uint32_t width, uint32_t height, uint32_t format, uint32_t targets);
/// Passes seen in the last two-second window, in order of first appearance.
std::vector<Pass> LastFrame();

/// Whether to clear this pass's targets instead of drawing it (user list or a fix).
bool Disabled(uint64_t hash);
/// The user's list (overlay checkboxes, "disabled_passes" in the ini).
bool UserDisabled(uint64_t hash);
void SetUserDisabled(uint64_t hash, bool disabled);
std::string UserList();             ///< "0x..,0x.."
void SetUserList(const std::string& list);

/// The haze / blur pass skipped by no_dof (pixel shader hash).
uint64_t DofHash();

/// dw8port: the depth of field's blur-amount pass (pixel shader): writes the scene's alpha,
/// LUT(depth), a signed blur amount around 0.5 (in focus) that the final composite uses to mix
/// the blurred scene in. The recompiler scales it towards 0.5 by DofStrength (a shader variant
/// per 10% step, runtime_info.h dw8_dof_reduce).
inline constexpr uint64_t Dw8DofCocHash = 0x985da567bf9c1768ULL;
/// The dof_strength setting as a factor (1 = the game's own depth of field, 0 = off).
float DofStrength();

const char* FormatName(uint32_t format);

} // namespace UcPasses
