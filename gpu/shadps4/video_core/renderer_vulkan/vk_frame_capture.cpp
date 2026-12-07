// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "ucport_toggles.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <mutex>

#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/tex_replace.h"
#include <unordered_map>

extern "C" int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);

namespace Vulkan {

namespace {

struct Target {
    VAddr address{};
    vk::Format format{};
    u32 width{}, height{};
    u64 key{}; ///< dw8port: the texture's replacement key (tex_replace), sampled images only
    bool operator==(const Target&) const = default;
};

struct Entry {
    bool compute{};
    std::vector<Target> colors;
    Target depth;
    u32 draws{};
    u64 indices{};
    std::vector<u64> shaders; ///< vs/ps pairs (graphics) or cs (compute), first few
    std::vector<std::pair<Target, bool>> sampled; ///< textures (false) and storage images (true)
    std::string note;
    std::vector<std::string> buffers; ///< dumped constants, per draw
};

// GPU thread only.
std::vector<Entry> entries;
std::vector<std::pair<Target, bool>> pending_sampled;
std::vector<std::string> pending_buffers;
std::string pending_record;        ///< UC_CAPTURE_DRAWS: this draw's buffer records
std::vector<std::string> draw_lines; ///< UC_CAPTURE_DRAWS: one line per draw of the frame

u64 HashBytes(const void* data, u64 size) {
    const auto* p = static_cast<const u8*>(data);
    u64 h = 14695981039346656037ull;
    u64 i = 0;
    for (; i + 8 <= size; i += 8) {
        u64 w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 1099511628211ull;
    }
    for (; i < size; ++i) {
        h = (h ^ p[i]) * 1099511628211ull;
    }
    return h;
}

void AddBuffers(Entry& entry) {
    // Constants of full-screen passes (post-processing: camera matrices) and of the first draw
    // of each geometry pass.
    if (entry.draws <= 4) {
        for (auto& b : pending_buffers) {
            entry.buffers.push_back(std::move(b));
        }
    }
    pending_buffers.clear();
}
bool pass_open = false;
std::mutex display_mutex;
std::vector<VAddr> display_buffers;
// ucport: read on every draw; the game registers a handful of display buffers once.
std::array<std::atomic<VAddr>, 16> display_list{};
std::atomic<u32> display_count{0};

Target ToTarget(const VideoCore::ImageInfo& info) {
    return {info.guest_address, info.pixel_format, info.size.width, info.size.height};
}

std::string Describe(const Target& t) {
    if (!t.address) {
        return "-";
    }
    if (t.key) {
        return std::format("{:#x} {} {}x{} key {:016x}", t.address, vk::to_string(t.format), t.width,
                           t.height, t.key);
    }
    return std::format("{:#x} {} {}x{}", t.address, vk::to_string(t.format), t.width, t.height);
}

void AddSampled(Entry& entry) {
    for (const auto& s : pending_sampled) {
        if (entry.sampled.size() < 32 &&
            std::ranges::find(entry.sampled, s) == entry.sampled.end()) {
            entry.sampled.push_back(s);
        }
    }
    pending_sampled.clear();
}

void AddShader(Entry& entry, u64 hash) {
    if (entry.shaders.size() < 8 && std::ranges::find(entry.shaders, hash) == entry.shaders.end()) {
        entry.shaders.push_back(hash);
    }
}

void Write(VAddr presented) {
    const char* dir = std::getenv("UC_CAPTURE_DIR");
    static unsigned seq = 0; // bursts: unique names
    const std::string path = std::format("{}/frame_{}_{:03}.txt", dir ? dir : ".",
                                         static_cast<long long>(std::time(nullptr)), seq++);
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) {
        std::printf("Frame capture: cannot write %s\n", path.c_str());
        return;
    }
    std::fprintf(f, "presented buffer %#llx\n", static_cast<unsigned long long>(presented));
    u32 index = 0;
    for (const auto& e : entries) {
        if (e.compute) {
            std::fprintf(f, "\n#%u COMPUTE dispatches %u, cs", index++, e.draws);
        } else {
            std::fprintf(f, "\n#%u PASS draws %u (indices %llu), vs/ps", index++, e.draws,
                         static_cast<unsigned long long>(e.indices));
        }
        for (const u64 h : e.shaders) {
            std::fprintf(f, " %016llx", static_cast<unsigned long long>(h));
        }
        std::fprintf(f, "\n");
        for (size_t i = 0; i < e.colors.size(); ++i) {
            std::fprintf(f, "  color%zu %s\n", i, Describe(e.colors[i]).c_str());
        }
        if (!e.compute) {
            std::fprintf(f, "  depth  %s\n", Describe(e.depth).c_str());
        }
        for (const auto& [t, storage] : e.sampled) {
            std::fprintf(f, "  %s %s\n", storage ? "writes " : "samples", Describe(t).c_str());
        }
        if (!e.note.empty()) {
            std::fprintf(f, "  note: %s\n", e.note.c_str());
        }
        for (const auto& b : e.buffers) {
            std::fprintf(f, "%s\n", b.c_str());
        }
    }
    std::fclose(f);
    std::printf("Frame capture: %zu passes written to %s\n", entries.size(), path.c_str());
    if (FrameCapture::DrawRecords()) {
        const std::string dpath = path.substr(0, path.size() - 4) + "_draws.txt";
        if (FILE* d = std::fopen(dpath.c_str(), "w")) {
            for (const auto& line : draw_lines) {
                std::fputs(line.c_str(), d);
                std::fputc(10, d);
            }
            std::fclose(d);
        }
        draw_lines.clear();
    }
}

} // namespace

void FrameCapture::LightInit() {
    if (const char* env = std::getenv("UC_CAPTURE_DRAWS")) {
        draw_records = env[0] == '1';
    }
    const char* path = std::getenv("UC_CAPTURE_LIGHT");
    if (!path) {
        return;
    }
    if (const char* watch = std::getenv("UC_CAPTURE_WATCH")) {
        int n = 0;
        for (const char* p = watch; *p && n < 4; ++n) {
            char* end = nullptr;
            watch_hashes[n] = std::strtoull(p, &end, 16);
            p = (end && *end == ',') ? end + 1 : (end ? end : p + std::strlen(p));
        }
    }
    light_file = std::fopen(path, "w");
    std::printf("Frame capture: light log %s (%s)\n", path, light_file ? "on" : "cannot open");
}

void FrameCapture::OnFlip(VAddr presented_address) {
    static const bool light_init = (LightInit(), true);
    last_presented.store(presented_address, std::memory_order_relaxed);
    const u64 flip = flips.fetch_add(1, std::memory_order_release);
    if (light_file) {
        // Counts of the GPU work issued between two flips (the GPU thread runs a frame apart).
        const u32 d = light_draws.exchange(0, std::memory_order_relaxed);
        const u32 c = light_dispatches.exchange(0, std::memory_order_relaxed);
        u32 w[4];
        for (int i = 0; i < 4; ++i) {
            w[i] = light_watch[i].exchange(0, std::memory_order_relaxed);
        }
        std::fprintf(light_file, "%llu %u %u %u %u %u %u\n", static_cast<unsigned long long>(flip),
                     d, c, w[0], w[1], w[2], w[3]);
        if ((flip & 63) == 0) {
            std::fflush(light_file);
        }
    }
    static const char* trigger = std::getenv("UC_CAPTURE_TRIGGER");
    if (trigger && state.load(std::memory_order_relaxed) == Idle &&
        std::filesystem::exists(trigger)) {
        std::error_code ec;
        std::filesystem::remove(trigger, ec);
        // UC_CAPTURE_BURST=N: N consecutive frames per trigger (flicker analysis).
        static const char* burst_env = std::getenv("UC_CAPTURE_BURST");
        burst_left = burst_env ? std::max(1, std::atoi(burst_env)) - 1 : 0;
        state.store(Armed, std::memory_order_release);
        std::printf("Frame capture: armed (burst %d)\n", burst_left + 1);
    }
}

void FrameCapture::Poll() {}

bool FrameCapture::IsDisplayBuffer(VAddr address) {
    const u32 count = display_count.load(std::memory_order_acquire);
    for (u32 i = 0; i < count; ++i) {
        if (display_list[i].load(std::memory_order_relaxed) == address) {
            return true;
        }
    }
    if (count < display_list.size()) {
        return false;
    }
    std::scoped_lock lk{display_mutex};
    return std::ranges::find(display_buffers, address) != display_buffers.end();
}

void FrameCapture::AddDisplayBuffer(VAddr address) {
    std::scoped_lock lk{display_mutex};
    if (std::ranges::find(display_buffers, address) == display_buffers.end()) {
        display_buffers.push_back(address);
        const u32 count = display_count.load(std::memory_order_relaxed);
        if (count < display_list.size()) {
            display_list[count].store(address, std::memory_order_relaxed);
            display_count.store(count + 1, std::memory_order_release);
        }
    }
}

void FrameCapture::BeginPass(const VideoCore::ImageInfo* const* colors, u32 num_colors,
                             const VideoCore::ImageInfo* depth) {
    std::vector<Target> targets;
    bool display = false;
    {
        std::scoped_lock lk{display_mutex};
        for (u32 i = 0; i < num_colors; ++i) {
            targets.push_back(colors[i] ? ToTarget(*colors[i]) : Target{});
            display |= colors[i] && std::ranges::find(display_buffers, colors[i]->guest_address) !=
                                        display_buffers.end();
        }
    }
    // Frame boundaries in the command stream: the pass that writes a display buffer.
    const bool new_pass = !(pass_open && !entries.empty() && !entries.back().compute &&
                            entries.back().colors == targets);
    // Uncharted draws to the display buffer more than once a frame (the scaled frame, then the
    // UI): a frame ends at a display pass after more than a few passes. That pass is recorded
    // too; the file is written at the next pass.
    static bool closing = false;
    if (closing && new_pass) {
        closing = false;
        if (state.load(std::memory_order_relaxed) == Recording) {
            Write(last_presented.load(std::memory_order_relaxed));
            entries.clear();
            pending_sampled.clear();
            pending_buffers.clear();
            if (burst_left > 0) {
                --burst_left;
                state.store(Armed, std::memory_order_release);
                goto armed; // this pass may open the next frame
            }
            state.store(Idle, std::memory_order_release);
        }
        return;
    }
armed:
    // UC_CAPTURE_MIN_PASSES (default 8): passes recorded before a display-buffer pass ends the log.
    // DW8 draws its UI into the display buffer after tonemapping: with 8, the log closed before
    // the next frame's 3D scene; ~80 covers the UI, the scene and its tonemap.
    static const size_t min_passes = [] {
        const char* env = std::getenv("UC_CAPTURE_MIN_PASSES");
        return env ? size_t(std::max(1, std::atoi(env))) : size_t(8);
    }();
    const bool frame_end = state.load(std::memory_order_relaxed) == Recording && entries.size() > min_passes;
    if (display && new_pass && frame_end) {
        closing = true;
    } else if (display && new_pass && state.load(std::memory_order_relaxed) != Recording) {
        entries.clear();
        pending_sampled.clear();
        pending_buffers.clear();
        pass_open = false;
        state.store(Recording, std::memory_order_release);
    }
    if (state.load(std::memory_order_relaxed) != Recording) {
        pending_sampled.clear();
        pending_buffers.clear();
        return;
    }
    const Target d = depth ? ToTarget(*depth) : Target{};
    if (pass_open && !entries.empty() && !entries.back().compute &&
        entries.back().colors == targets && entries.back().depth == d) {
        return;
    }
    entries.push_back({.compute = false, .colors = std::move(targets), .depth = d});
    pass_open = true;
}

void FrameCapture::Draw(u64 vs_hash, u64 ps_hash, u32 num_indices, u32 num_instances) {
    if (light_file) {
        light_draws.fetch_add(1, std::memory_order_relaxed);
    }
    if (state.load(std::memory_order_relaxed) != Recording || entries.empty() ||
        entries.back().compute) {
        pending_record.clear();
        return;
    }
    auto& e = entries.back();
    if (draw_records) {
        // Textures bound to this draw: address, format, size (storage images marked with !).
        for (const auto& [t, storage] : pending_sampled) {
            pending_record += std::format(" T{}@{:x}/{}/{}x{}", storage ? "!" : "", t.address,
                                          u32(t.format), t.width, t.height);
        }
        draw_lines.push_back(std::format("p{} d{} {:08x} {:08x} i{}{}", entries.size() - 1,
                                         e.draws, u32(vs_hash), u32(ps_hash), num_indices,
                                         pending_record));
        pending_record.clear();
    }
    ++e.draws;
    e.indices += u64(num_indices) * std::max(num_instances, 1u);
    AddShader(e, vs_hash);
    AddShader(e, ps_hash);
    AddSampled(e);
    AddBuffers(e);
}

void FrameCapture::Dispatch(u64 cs_hash, u32 x, u32 y, u32 z) {
    if (draw_records && state.load(std::memory_order_relaxed) == Recording) {
        // Dispatch records share the draw record format (pass = entries so far, "c" index).
        draw_lines.push_back(std::format("p{} c{} {:08x} 00000000 i{}{}", entries.size(),
                                         x * y * z, u32(cs_hash), 0, pending_record));
    }
    pending_record.clear();
    if (light_file) {
        light_dispatches.fetch_add(1, std::memory_order_relaxed);
        for (int i = 0; i < 4; ++i) {
            if (watch_hashes[i] == cs_hash) {
                light_watch[i].fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    if (state.load(std::memory_order_relaxed) != Recording) {
        pending_sampled.clear();
        pending_buffers.clear();
        return;
    }
    if (!entries.empty() && entries.back().compute && !entries.back().shaders.empty() &&
        entries.back().shaders[0] == cs_hash) {
        ++entries.back().draws;
    } else {
        entries.push_back({.compute = true, .draws = 1, .shaders = {cs_hash}});
        entries.back().note = std::format("groups {}x{}x{}", x, y, z);
    }
    AddSampled(entries.back());
    AddBuffers(entries.back());
    pass_open = false;
}

void FrameCapture::Buffer(u64 stage_hash, u32 slot, VAddr address, const void* data, u64 size) {
    if (draw_records) {
        pending_record += std::format(" {:08x}.{}@{:x}/{}:{:016x}", u32(stage_hash), slot,
                                      address, size,
                                      data ? HashBytes(data, std::min<u64>(size, 4096)) : 0);
        if (address == 0 && data && size >= 44 * 4) {
            // Flat user data: Uncharted's vertex shaders keep the transforms around dwords
            // 24..71; dumped as floats for comparing the passes of one mesh.
            const auto* f = reinterpret_cast<const float*>(static_cast<const u8*>(data) + 24 * 4);
            const int count = int(std::min<u64>(48, size / 4 - 24));
            pending_record += " F:";
            for (int i = 0; i < count; ++i) {
                pending_record += std::format("{}{:.9g}", i ? "," : "", f[i]);
            }
        }
    }
    if (!data) {
        return;
    }
    const u64 bytes = std::min<u64>(size, 1024) & ~u64(3);
    std::string out = std::format("  buffer stage {:016x} slot {} at {:#x} size {}:", stage_hash,
                                  slot, address, size);
    const auto* words = static_cast<const float*>(data);
    for (u64 i = 0; i < bytes / 4; ++i) {
        if (i % 8 == 0) {
            out += std::format("\n    [{:3}]", i);
        }
        out += std::format(" {:12.6g}", words[i]);
    }
    pending_buffers.push_back(std::move(out));
}

void FrameCapture::Upload(VAddr address, u64 size) {
    if (draw_records && state.load(std::memory_order_relaxed) == Recording) {
        pending_record += std::format(" U@{:x}/{}", address, size);
    }
}

void FrameCapture::BufferGuest(u64 stage_hash, u32 slot, VAddr address, u64 size) {
    alignas(16) static u8 copy[4096]; // GPU thread only
    const u64 bytes = std::min<u64>(size, sizeof(copy));
    if (!runtime_memory_read_backing(address, copy, bytes)) {
        Buffer(stage_hash | 0xF00000000ull, slot, address, nullptr, 0); // unreadable
        return;
    }
    Buffer(stage_hash, slot, address, copy, bytes);
}

void FrameCapture::Sampled(const VideoCore::ImageInfo& info, bool storage) {
    if (pending_sampled.size() < 64) {
        Target t = ToTarget(info);
        // dw8port: the replacement key (as in dump file names), hashed once per image per capture.
        static std::unordered_map<VAddr, u64> keys;
        static size_t keyed_entries = size_t(-1);
        if (entries.size() < keyed_entries) {
            keys.clear(); // a new capture
        }
        keyed_entries = entries.size();
        if (!storage && VideoCore::TexReplace::Eligible(info)) {
            auto [it, fresh] = keys.try_emplace(info.guest_address, 0);
            if (fresh) {
                it->second = VideoCore::TexReplace::Key(info);
            }
            t.key = it->second;
        }
        pending_sampled.emplace_back(t, storage);
    }
}

void FrameCapture::Note(std::nullptr_t, const char* token) {
    if (draw_records) {
        pending_record += ' ';
        pending_record += token;
    }
}

void FrameCapture::Note(const char* text) {
    if (!entries.empty()) {
        entries.back().note += text;
    }
}

} // namespace Vulkan
