// dw8port: texture dumping and replacement, keyed by the guest data of an image's first mip.
//
// Folder: UC_TEX_DIR, else <UC_GPU_USER_DIR>/textures.
//   replace/         always used
//   glyphs-xbox/     used while the game's button prompts show Xbox glyphs
//   glyphs-switch/   ... Nintendo Switch glyphs
//   glyphs-ps5/      ... DualSense glyphs
// A file is <key as 16 hex digits>[_anything].dds, in the image's format and size; its mips
// replace the image's first mips (the rest keep the game's data).
//   hd/              (and any of the folders above) may hold LARGER replacements: width and height
//                    an integer multiple 2..8 of the game's image, same ratio.  The host image is
//                    then created at the larger size (a second "backing" of the guest image, the
//                    guest side keeps the original size, address range and sampler coordinates)
//                    and needs a full mip chain (>= the image's levels).  Name the file like a dump
//                    (<key>_<w>x<h>_<fmt>.dds with the GAME's w,h) so the size filter knows it.
//                    Format: the image's own family, or BC7 for RGBA8/BGRA8/BC1/BC2/BC3 images.
//                    UC_HD_OFF=1 ignores them, UC_HD_BUDGET_MB (4096) caps their host memory.
//   dw3r/            dw8port: textures made from the user's own DYNASTY WARRIORS 3 Remastered
//                    install (tools/dw3r_ground.py: terrain ground layers); off unless the menu's
//                    "DW3 Remastered ground" is on; ahead of hd/ when on.
// UC_TEX_DUMP=1 writes the first mip of every sampled 2D texture once, as
// dump/<key>_<w>x<h>_<format>.dds (slow: each one waits for the GPU).

#pragma once

#include <memory>
#include <vector>
#include <vulkan/vulkan.hpp>
#include "common/types.h"

namespace VideoCore {
struct ImageInfo;
}

namespace VideoCore::TexReplace {

/// Glyph sets for the game's button prompts.
enum GlyphSet : int { GlyphsPlayStation = 0, GlyphsXbox, GlyphsSwitch, GlyphsPS5 };

struct Replacement {
    std::vector<u8> data;
    std::vector<vk::BufferImageCopy> copies; ///< bufferOffset relative to data
    // Larger than the game's image (hd): the host image gets this size and format.
    bool hd = false;
    u32 width = 0, height = 0;
    vk::Format host_format = vk::Format::eUndefined;
    u32 hd_levels = 1; ///< mip levels of the HD host image (UC_HD_MIPS=1: the whole DDS chain)
};

/// True when dumping is on or a replacement folder holds files.
bool Active();
bool DumpEnabled();

/// Whether `info` can be dumped or replaced at all (plain 2D colour image of a known format).
bool Eligible(const ImageInfo& info);

/// Whether some replacement file has this image's size and format (a cheap filter before
/// hashing).
bool MightReplace(const ImageInfo& info);

/// The image's key: its first mip's guest bytes, size and format.
u64 Key(const ImageInfo& info);

/// Whether any set (any glyph style) replaces this key.
bool Known(u64 key);

/// The replacement for `key` under the current glyph set, or nullptr.
/// (A larger replacement is loaded on demand and freed when the caller drops it.)
std::shared_ptr<const Replacement> Find(u64 key, const ImageInfo& info);

/// Host memory budget of the larger replacements: Reserve before creating one, Release when the
/// image is destroyed.
bool HdReserve(u64 bytes);
void HdRelease(u64 bytes);

/// Size of the first mip, layer 0, in bytes (the dump download).
u32 FirstMipBytes(const ImageInfo& info);

/// Writes a dumped first mip (once per key; not movie frames).
bool WantDump(u64 key, const ImageInfo& info);
/// dw8port: dump/<key>_<w>x<h>_<format>.dds exists (the terrain log saves missing ones).
bool HasDump(u64 key, const ImageInfo& info);
void WriteDump(u64 key, const ImageInfo& info, const u8* data, size_t size);

/// The glyph set the game's prompts use; a change bumps Generation().
void SetGlyphSet(int set);
/// dw8port: the hd/ set on or off (menu "HD textures"); a change bumps Generation().
void SetHdEnabled(bool on);
/// dw8port: hd/ holds a set built by the launcher's "Build HD textures" (hd/dw8-hd-set.txt with
/// a finished level, see tex_replace.cpp) and files of it loaded. Without one the hd/ folder is
/// not read at all and the menu row is greyed out.
bool HasHd();
/// dw8port: the dw3r/ set on or off (menu); a change bumps Generation(). HasDw3r: it holds files.
void SetDw3rEnabled(bool on);
bool HasDw3r();
u32 Generation();

} // namespace VideoCore::TexReplace
