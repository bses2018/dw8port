// dw8port: texture dumping and replacement (see tex_replace.h).

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <xxhash.h>

#include "common/logging/log.h"
#include "video_core/amdgpu/resource.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/tex_replace.h"

namespace VideoCore::TexReplace {

namespace fs = std::filesystem;

namespace {

// ---- Formats: the DXGI code a DDS file uses for each Vulkan format ---------------------------

struct Format {
    vk::Format vk;
    u32 dxgi;
    u32 family;      ///< the UNORM code: sRGB and UNORM files are interchangeable
    u32 block_bytes; ///< bytes per 4x4 block, or per texel when not block compressed
    bool block;
};

constexpr Format formats[] = {
    {vk::Format::eBc1RgbaUnormBlock, 71, 71, 8, true},
    {vk::Format::eBc1RgbaSrgbBlock, 72, 71, 8, true},
    {vk::Format::eBc1RgbUnormBlock, 71, 71, 8, true},
    {vk::Format::eBc1RgbSrgbBlock, 72, 71, 8, true},
    {vk::Format::eBc2UnormBlock, 74, 74, 16, true},
    {vk::Format::eBc2SrgbBlock, 75, 74, 16, true},
    {vk::Format::eBc3UnormBlock, 77, 77, 16, true},
    {vk::Format::eBc3SrgbBlock, 78, 77, 16, true},
    {vk::Format::eBc4UnormBlock, 80, 80, 8, true},
    {vk::Format::eBc5UnormBlock, 83, 83, 16, true},
    {vk::Format::eBc7UnormBlock, 98, 98, 16, true},
    {vk::Format::eBc7SrgbBlock, 99, 98, 16, true},
    {vk::Format::eR8G8B8A8Unorm, 28, 28, 4, false},
    {vk::Format::eR8G8B8A8Srgb, 29, 28, 4, false},
    {vk::Format::eB8G8R8A8Unorm, 87, 87, 4, false},
    {vk::Format::eB8G8R8A8Srgb, 91, 87, 4, false},
    {vk::Format::eR8Unorm, 61, 61, 1, false},
    {vk::Format::eR8G8Unorm, 49, 49, 2, false},
    {vk::Format::eR16G16B16A16Sfloat, 10, 10, 8, false},
};

const Format* FormatOf(vk::Format f) {
    for (const auto& e : formats) {
        if (e.vk == f) {
            return &e;
        }
    }
    return nullptr;
}

const Format* FormatOfDxgi(u32 dxgi) {
    for (const auto& e : formats) {
        if (e.dxgi == dxgi) {
            return &e;
        }
    }
    return nullptr;
}

u32 MipBytes(const Format& f, u32 w, u32 h) {
    return f.block ? std::max(1u, (w + 3) / 4) * std::max(1u, (h + 3) / 4) * f.block_bytes
                   : w * h * f.block_bytes;
}

// ---- DDS ----------------------------------------------------------------------------------

constexpr u32 FourCC(char a, char b, char c, char d) {
    return u32(u8(a)) | u32(u8(b)) << 8 | u32(u8(c)) << 16 | u32(u8(d)) << 24;
}

struct DdsInfo {
    u32 width = 0, height = 0, mips = 1, dxgi = 0, data_offset = 0;
};

/// Reads the header of a DDS file in `bytes` (at least 148 bytes are enough).
bool ParseDds(const u8* bytes, size_t size, DdsInfo& out) {
    auto u32at = [&](size_t o) {
        u32 v;
        std::memcpy(&v, bytes + o, 4);
        return v;
    };
    if (size < 128 || u32at(0) != FourCC('D', 'D', 'S', ' ') || u32at(4) != 124) {
        return false;
    }
    out.height = u32at(12);
    out.width = u32at(16);
    out.mips = (u32at(8) & 0x20000) ? std::max(1u, u32at(28)) : 1;
    const u32 pf_flags = u32at(80), fourcc = u32at(84);
    out.data_offset = 128;
    if (pf_flags & 0x4) {
        if (fourcc == FourCC('D', 'X', '1', '0')) {
            if (size < 148) {
                return false;
            }
            out.dxgi = u32at(128);
            out.data_offset = 148;
        } else if (fourcc == FourCC('D', 'X', 'T', '1')) {
            out.dxgi = 71;
        } else if (fourcc == FourCC('D', 'X', 'T', '3')) {
            out.dxgi = 74;
        } else if (fourcc == FourCC('D', 'X', 'T', '5')) {
            out.dxgi = 77;
        } else if (fourcc == FourCC('A', 'T', 'I', '2') || fourcc == FourCC('B', 'C', '5', 'U')) {
            out.dxgi = 83;
        } else {
            return false;
        }
    } else if ((pf_flags & 0x40) && u32at(88) == 32) {
        // Uncompressed 32-bit: the red mask tells RGBA from BGRA.
        out.dxgi = u32at(92) == 0xff ? 28 : 87;
    } else {
        return false;
    }
    return FormatOfDxgi(out.dxgi) != nullptr;
}

void WriteDds(const fs::path& path, const Format& f, u32 w, u32 h, const u8* data, size_t size) {
    u32 header[37]{};
    header[0] = FourCC('D', 'D', 'S', ' ');
    header[1] = 124;
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | (f.block ? 0x80000 : 0x8);
    header[3] = h;
    header[4] = w;
    header[5] = f.block ? MipBytes(f, w, h) : w * f.block_bytes;
    header[7] = 1;
    header[19] = 32;          // pixel format size
    header[20] = 0x4;         // DDPF_FOURCC
    header[21] = FourCC('D', 'X', '1', '0');
    header[27] = 0x1000;      // DDSCAPS_TEXTURE
    header[32] = f.dxgi;      // DX10 header
    header[33] = 3;           // TEXTURE2D
    header[35] = 1;           // array size
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(header), sizeof(header));
    file.write(reinterpret_cast<const char*>(data), std::streamsize(size));
}

// ---- Folders --------------------------------------------------------------------------------

constexpr const char* set_dirs[] = {"replace", "glyphs-xbox", "glyphs-switch", "glyphs-ps5",
                                    "hd", "dw3r"};
constexpr int SetReplace = 0, SetXbox = 1, SetSwitch = 2, SetPS5 = 3, SetHd = 4, SetDw3r = 5,
              SetCount = 6;

struct Entry {
    fs::path path;
    std::shared_ptr<const Replacement> loaded; ///< same-size files stay in memory
    std::weak_ptr<const Replacement> weak;     ///< larger files: only while an upload holds them
    bool tried = false;
    bool failed = false;
};

/// The families a larger replacement may use (and BC7 may stand in for the others).
bool IsColorFamily(u32 family) {
    return family == 28 || family == 87 || family == 71 || family == 74 || family == 77 ||
           family == 98;
}

bool IsSrgbFormat(vk::Format f) {
    switch (f) {
    case vk::Format::eR8G8B8A8Srgb:
    case vk::Format::eB8G8R8A8Srgb:
    case vk::Format::eA8B8G8R8SrgbPack32:
    case vk::Format::eBc1RgbaSrgbBlock:
    case vk::Format::eBc1RgbSrgbBlock:
    case vk::Format::eBc2SrgbBlock:
    case vk::Format::eBc3SrgbBlock:
    case vk::Format::eBc7SrgbBlock:
        return true;
    default:
        return false;
    }
}

std::atomic<u64> hd_bytes{0};

struct State {
    std::mutex mutex;
    fs::path root;
    bool dump = false;
    bool any = false;
    bool hd_installed = false; ///< hd/ holds a set the launcher's "Build HD textures" finished
    std::unordered_map<u64, Entry> sets[SetCount];
    std::set<std::tuple<u32, u32, u32>> sizes; ///< (width, height, format family)
    std::unordered_set<u64> dumped;
};

std::atomic<int> glyph_set{GlyphsPlayStation};
std::atomic<u32> generation{0};
std::atomic<bool> hd_enabled{true};
std::atomic<bool> dw3r_enabled{false};

/// dw8port: an HD set counts as installed when the launcher's "Build HD textures"
/// (tools/dw8_hd_textures.py) finished at least one of its levels there: hd/dw8-hd-set.txt
/// starts with "dw8-hd-set 1" and holds a "level N complete ..." line. A folder that merely
/// exists (an interrupted first build, stray files) is not a set.
bool HdSetInstalled(const fs::path& dir) {
    std::ifstream file(dir / "dw8-hd-set.txt");
    std::string line;
    if (!file || !std::getline(file, line) || line.rfind("dw8-hd-set 1", 0) != 0) {
        return false;
    }
    while (std::getline(file, line)) {
        if (line.rfind("level ", 0) == 0 && line.find(" complete") != std::string::npos) {
            return true;
        }
    }
    return false;
}

State& Get() {
    static State* state = [] {
        auto* s = new State;
        if (const char* dir = std::getenv("UC_TEX_DIR"); dir && dir[0]) {
            s->root = fs::u8path(dir);
        } else if (const char* user = std::getenv("UC_GPU_USER_DIR"); user && user[0]) {
            s->root = fs::u8path(user) / "textures";
        } else {
            s->root = "textures";
        }
        const char* dump = std::getenv("UC_TEX_DUMP");
        s->dump = dump && dump[0] && dump[0] != '0';
        std::error_code ec;
        if (s->dump) {
            fs::create_directories(s->root / "dump", ec);
        }
        for (int set = 0; set < SetCount; ++set) {
            const fs::path dir = s->root / set_dirs[set];
            if (!fs::is_directory(dir, ec)) {
                continue;
            }
            if (set == SetHd) {
                // Without a built set the game runs as with "HD textures" off, whatever the
                // setting says, and the menu row is greyed out (HasHd).
                s->hd_installed = HdSetInstalled(dir);
                if (!s->hd_installed) {
                    std::printf("Textures: no built HD set in %s (the launcher's \"Build HD "
                                "textures\" makes one): HD textures off\n",
                                dir.string().c_str());
                    continue;
                }
            }
            const char* hd_off = std::getenv("UC_HD_OFF");
            const bool no_hd = hd_off && hd_off[0] && hd_off[0] != '0';
            for (const auto& item : fs::recursive_directory_iterator(dir, ec)) {
                const fs::path& p = item.path();
                std::string name = p.filename().string();
                if (!item.is_regular_file() || name.size() < 20 ||
                    p.extension() != ".dds") {
                    continue;
                }
                char* end = nullptr;
                const u64 key = std::strtoull(name.substr(0, 16).c_str(), &end, 16);
                if (!end || *end != 0) {
                    continue;
                }
                u8 head[148]{};
                std::ifstream file(p, std::ios::binary);
                file.read(reinterpret_cast<char*>(head), sizeof(head));
                DdsInfo dds;
                if (!ParseDds(head, size_t(file.gcount()), dds)) {
                    LOG_WARNING(Render_Vulkan, "textures: {} is not a supported DDS file",
                                p.string());
                    continue;
                }
                // A larger replacement is named like a dump (<key>_<w>x<h>_...) with the game's
                // size, which the cheap size filter (MightReplace) needs.
                u32 game_w = dds.width, game_h = dds.height;
                unsigned name_w = 0, name_h = 0;
                if (name.size() > 24 &&
                    std::sscanf(name.c_str() + 16, "_%ux%u_", &name_w, &name_h) == 2 && name_w &&
                    name_h && dds.width % name_w == 0 && dds.height % name_h == 0 &&
                    dds.width / name_w == dds.height / name_h) {
                    game_w = name_w;
                    game_h = name_h;
                }
                const bool larger = game_w != dds.width || game_h != dds.height;
                if (larger && no_hd) {
                    continue;
                }
                s->sets[set][key].path = p;
                if (larger) {
                    for (const u32 family : {28u, 87u, 71u, 74u, 77u, 98u}) {
                        s->sizes.emplace(game_w, game_h, family);
                    }
                } else {
                    s->sizes.emplace(game_w, game_h, FormatOfDxgi(dds.dxgi)->family);
                }
            }
            if (!s->sets[set].empty()) {
                std::printf("Textures: %zu replacement(s) in %s\n", s->sets[set].size(),
                            dir.string().c_str());
            }
        }
        for (const auto& set : s->sets) {
            s->any |= !set.empty();
        }
        return s;
    }();
    return *state;
}

std::unique_ptr<Replacement> Load(const fs::path& path, const ImageInfo& info,
                                  const Format& want) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    // dw8port: a file removed or unreadable since start-up (HD files load lazily): skip it.
    // tellg() is -1 then, and the vector below threw length_error (crash, 2026-10-21).
    const auto end = file ? file.tellg() : std::streampos(-1);
    if (!file || end <= 0 || std::streamoff(end) > (std::streamoff(1) << 31)) {
        LOG_WARNING(Render_Vulkan, "textures: {} cannot be read", path.string());
        return nullptr;
    }
    const auto size = size_t(std::streamoff(end));
    file.seekg(0);
    std::vector<u8> bytes(size);
    file.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(size));
    DdsInfo dds;
    if (!ParseDds(bytes.data(), bytes.size(), dds)) {
        return nullptr;
    }
    const Format& f = *FormatOfDxgi(dds.dxgi);
    const bool larger = dds.width != info.size.width || dds.height != info.size.height;
    vk::Format host_format = vk::Format::eUndefined;
    bool ok;
    if (!larger) {
        ok = f.family == want.family;
    } else {
        // dw8port HD: an integer multiple (same ratio), a full mip chain, the image's family or
        // BC7 (viewed through the image's views by ImageView, see image_view.cpp).
        const u32 w0 = info.size.width, h0 = info.size.height;
        ok = dds.width % w0 == 0 && dds.height % h0 == 0 && dds.width / w0 == dds.height / h0 &&
             dds.width / w0 >= 2 && dds.width / w0 <= 8 && dds.width <= 16384 &&
             dds.height <= 16384 && IsColorFamily(f.family) && IsColorFamily(want.family) &&
             (f.family == want.family || f.family == 98) && dds.mips >= info.resources.levels;
        if (ok) {
            host_format = f.family == want.family
                              ? info.pixel_format
                              : (IsSrgbFormat(info.pixel_format) ? vk::Format::eBc7SrgbBlock
                                                                 : vk::Format::eBc7UnormBlock);
        }
    }
    if (!ok) {
        LOG_WARNING(Render_Vulkan,
                    "textures: {} is {}x{} DXGI {} ({} mips), unusable for the game's image {}x{} "
                    "{} ({} mips)",
                    path.string(), dds.width, dds.height, dds.dxgi, dds.mips, info.size.width,
                    info.size.height, vk::to_string(info.pixel_format), info.resources.levels);
        return nullptr;
    }
    auto r = std::make_unique<Replacement>();
    static const bool hd_mips = [] {
        const char* e = std::getenv("UC_HD_MIPS");
        return e && e[0] == '1';
    }();
    u32 chain = 1; // full chain length of the HD size
    for (u32 d = std::max(dds.width, dds.height); d > 1; d >>= 1) {
        ++chain;
    }
    const u32 levels = (larger && hd_mips) ? std::min(dds.mips, chain)
                                           : std::min(dds.mips, info.resources.levels);
    size_t offset = dds.data_offset;
    for (u32 m = 0; m < levels; ++m) {
        const u32 w = std::max(dds.width >> m, 1u), h = std::max(dds.height >> m, 1u);
        const u32 bytes_m = MipBytes(f, w, h);
        if (offset + bytes_m > bytes.size()) {
            break;
        }
        r->copies.push_back({
            .bufferOffset = offset - dds.data_offset,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = m,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {w, h, 1},
        });
        offset += bytes_m;
    }
    if (r->copies.empty() || (larger && r->copies.size() < info.resources.levels)) {
        return nullptr;
    }
    r->data.assign(bytes.begin() + dds.data_offset, bytes.begin() + offset);
    r->hd = larger;
    r->hd_levels = larger ? static_cast<u32>(r->copies.size()) : 1;
    r->width = dds.width;
    r->height = dds.height;
    r->host_format = host_format;
    return r;
}

} // namespace

bool Active() {
    const State& s = Get();
    return s.dump || s.any;
}

bool DumpEnabled() {
    return Get().dump;
}

bool Eligible(const ImageInfo& info) {
    return info.type == AmdGpu::ImageType::Color2D && info.num_samples == 1 &&
           !info.props.is_depth && info.resources.layers == 1 && info.size.width >= 4 &&
           info.size.height >= 4 && info.size.width <= 4096 && info.size.height <= 4096 &&
           info.guest_size != 0 && info.mips_layout[0].size != 0 &&
           info.mips_layout[0].offset + info.mips_layout[0].size <= info.guest_size &&
           FormatOf(info.pixel_format) != nullptr;
}

bool MightReplace(const ImageInfo& info) {
    State& s = Get();
    if (!s.any) {
        return false;
    }
    const Format* f = FormatOf(info.pixel_format);
    return f && s.sizes.contains({info.size.width, info.size.height, f->family});
}

u64 Key(const ImageInfo& info) {
    const auto* addr = reinterpret_cast<const u8*>(info.guest_address) + info.mips_layout[0].offset;
    u64 key = XXH3_64bits(addr, info.mips_layout[0].size);
    const u64 shape = u64(info.size.width) << 32 | u64(info.size.height) << 8 |
                      u64(FormatOf(info.pixel_format)->family);
    return key ^ (shape * 0x9E3779B97F4A7C15ull);
}

bool Known(u64 key) {
    State& s = Get();
    for (const auto& set : s.sets) {
        if (set.contains(key)) {
            return true;
        }
    }
    return false;
}

std::shared_ptr<const Replacement> Find(u64 key, const ImageInfo& info) {
    State& s = Get();
    const Format* want = FormatOf(info.pixel_format);
    if (!want) {
        return nullptr;
    }
    const int glyphs = glyph_set.load(std::memory_order_relaxed);
    // dw3r/ (textures made from the user's DYNASTY WARRIORS 3 Remastered, menu toggle) comes
    // before hd/ so it wins for the textures both hold.
    const int order[4] = {glyphs == GlyphsXbox     ? SetXbox
                          : glyphs == GlyphsSwitch ? SetSwitch
                          : glyphs == GlyphsPS5    ? SetPS5
                                                   : -1,
                          SetReplace, SetDw3r, SetHd};
    std::scoped_lock lock{s.mutex};
    const bool hd = hd_enabled.load(std::memory_order_relaxed);
    const bool dw3r = dw3r_enabled.load(std::memory_order_relaxed);
    for (const int set : order) {
        if (set < 0 || (set == SetHd && !hd) || (set == SetDw3r && !dw3r)) {
            continue;
        }
        auto it = s.sets[set].find(key);
        if (it == s.sets[set].end()) {
            continue;
        }
        Entry& e = it->second;
        if (e.failed) {
            continue;
        }
        std::shared_ptr<const Replacement> r = e.loaded ? e.loaded : e.weak.lock();
        if (!r) {
            std::unique_ptr<Replacement> fresh = Load(e.path, info, *want);
            if (!fresh) {
                e.failed = true;
                continue;
            }
            if (!e.tried) {
                std::printf("Textures: replacing %016llx with %s%s\n", (unsigned long long)key,
                            e.path.filename().string().c_str(), fresh->hd ? " (HD)" : "");
            }
            e.tried = true;
            r = std::move(fresh);
            if (r->hd) {
                e.weak = r;
            } else {
                e.loaded = r;
            }
        }
        return r;
    }
    return nullptr;
}

u32 FirstMipBytes(const ImageInfo& info) {
    return MipBytes(*FormatOf(info.pixel_format), info.size.width, info.size.height);
}

bool HasDump(u64 key, const ImageInfo& info) {
    State& s = Get();
    const std::string name = fmt::format("{:016x}_{}x{}_{}.dds", key, info.size.width,
                                         info.size.height, vk::to_string(info.pixel_format));
    std::error_code ec;
    return fs::exists(s.root / "dump" / name, ec);
}

bool WantDump(u64 key, const ImageInfo& info) {
    State& s = Get();
    // Not the one- and two-channel planes of movie frames (new contents every frame).
    if (!s.dump || info.pixel_format == vk::Format::eR8Unorm ||
        info.pixel_format == vk::Format::eR8G8Unorm) {
        return false;
    }
    std::scoped_lock lock{s.mutex};
    return s.dumped.insert(key).second;
}

void WriteDump(u64 key, const ImageInfo& info, const u8* data, size_t size) {
    State& s = Get();
    const Format& f = *FormatOf(info.pixel_format);
    const std::string name = fmt::format("{:016x}_{}x{}_{}.dds", key, info.size.width,
                                         info.size.height, vk::to_string(info.pixel_format));
    const fs::path path = s.root / "dump" / name;
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        WriteDds(path, f, info.size.width, info.size.height, data, size);
    }
}

void SetGlyphSet(int set) {
    if (glyph_set.exchange(set) != set) {
        generation.fetch_add(1);
    }
}

void SetHdEnabled(bool on) {
    if (hd_enabled.exchange(on) != on) {
        generation.fetch_add(1);
        std::printf("Textures: HD textures %s\n", on ? "on" : "off");
    }
}

void SetDw3rEnabled(bool on) {
    if (dw3r_enabled.exchange(on) != on) {
        generation.fetch_add(1);
        std::printf("Textures: DW3 Remastered set %s\n", on ? "on" : "off");
    }
}

bool HasHd() {
    State& s = Get();
    std::scoped_lock lock{s.mutex};
    return s.hd_installed && !s.sets[SetHd].empty();
}

bool HasDw3r() {
    State& s = Get();
    std::scoped_lock lock{s.mutex};
    return !s.sets[SetDw3r].empty();
}

u32 Generation() {
    return generation.load(std::memory_order_relaxed);
}

bool HdReserve(u64 bytes) {
    static const u64 budget = [] {
        const char* env = std::getenv("UC_HD_BUDGET_MB");
        const u64 mb = env && env[0] ? std::strtoull(env, nullptr, 10) : 4096;
        return mb << 20;
    }();
    u64 cur = hd_bytes.load();
    do {
        if (cur + bytes > budget) {
            return false;
        }
    } while (!hd_bytes.compare_exchange_weak(cur, cur + bytes));
    return true;
}

void HdRelease(u64 bytes) {
    hd_bytes.fetch_sub(bytes);
}

} // namespace VideoCore::TexReplace
