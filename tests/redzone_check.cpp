// Offline check of the red-zone pass (src/redzone.cpp, UC_RED_ZONE=1) on a converted game image.
// Not the game: no guest code runs. It loads boot-linked.bin as the loader does, applies a patch
// file (tools/dw8_patches.py) as the loader does, runs the pass and reports:
//   - the pass's own statistics and time;
//   - the byte ranges of the image it rewrote (a compare with the image before);
//   - for each --site A: whether the instruction at guest offset A was rerouted, and the
//     trampoline it now runs in;
//   - for each --keep A:N: that the N bytes at A are unchanged (code other parts match on);
//   - that nothing the patch file adds jumps into the middle of a rewritten range: every rel32
//     branch target and every image pointer found in the patch data is tested.
// Usage: redzone-check <boot-linked.bin> <dir with functions.bin> [--patches file]...
//                      [--site hex]... [--keep hex:bytes]... [--probe]
// --probe also prints whether this Windows writes exception records into the red zone.
// Exit status 0 when every check passed.
#include "redzone.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <Zydis/Zydis.h>

namespace {

using u8 = std::uint8_t;
using u64 = std::uint64_t;

u8* image;
u64 image_size;
uintptr_t next_low;

[[noreturn]] void Fail(const char* message) {
    std::fprintf(stderr, "redzone-check: %s\n", message);
    std::exit(2);
}

std::vector<u8> ReadFile(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) Fail((std::string("cannot open ") + path).c_str());
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<u8> data(static_cast<size_t>(size));
    if (std::fread(data.data(), 1, data.size(), f) != data.size()) Fail("short read");
    std::fclose(f);
    return data;
}

u64 Get64(const std::vector<u8>& data, size_t& pos) {
    if (pos + 8 > data.size()) Fail("truncated file");
    u64 v;
    std::memcpy(&v, data.data() + pos, 8);
    pos += 8;
    return v;
}

struct Range {
    u64 start, end;
};

void Disassemble(const u8* code, size_t length, uintptr_t address, const char* indent) {
    ZydisDisassembledInstruction instruction;
    size_t offset = 0;
    while (offset < length && ZYAN_SUCCESS(ZydisDisassembleIntel(ZYDIS_MACHINE_MODE_LONG_64, address + offset,
                                                                 code + offset, length - offset, &instruction))) {
        std::printf("%s%#llx: %s\n", indent, static_cast<unsigned long long>(address + offset), instruction.text);
        offset += instruction.info.length;
        if (instruction.info.mnemonic == ZYDIS_MNEMONIC_JMP || instruction.info.mnemonic == ZYDIS_MNEMONIC_RET) break;
    }
}

} // namespace

// The loader's allocator (src/runtime_memory.c): here, memory right after the image.
extern "C" void* runtime_low_map(size_t size, int) {
    size = (size + 0xffff) & ~static_cast<size_t>(0xffff);
    for (int tries = 0; tries < 4096; ++tries) {
        void* p = VirtualAlloc(reinterpret_cast<void*>(next_low), size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        next_low += size + 0x10000;
        if (p) return p;
    }
    return nullptr;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: %s <boot-linked.bin> <dir with functions.bin> [--patches file]... [--site hex]... [--keep hex:bytes]...\n", argv[0]);
        return 2;
    }
    std::vector<const char*> patch_files;
    std::vector<u64> sites;
    std::vector<Range> keep;
    bool probe = false;
    for (int i = 3; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--patches") && i + 1 < argc) patch_files.push_back(argv[++i]);
        else if (!std::strcmp(argv[i], "--probe")) probe = true;
        else if (!std::strcmp(argv[i], "--site") && i + 1 < argc) sites.push_back(std::strtoull(argv[++i], nullptr, 16));
        else if (!std::strcmp(argv[i], "--keep") && i + 1 < argc) {
            char* end;
            const u64 at = std::strtoull(argv[++i], &end, 16);
            keep.push_back({at, at + (*end == ':' ? std::strtoull(end + 1, nullptr, 0) : 1)});
        } else Fail("unknown option");
    }

    // boot-linked.bin (BBPROBE5, scripts/link_modules.py), read as src/probe.c reads it.
    const std::vector<u8> boot = ReadFile(argv[1]);
    if (boot.size() < 64 || std::memcmp(boot.data(), "BBPROBE5", 8)) Fail("expected a BBPROBE5 boot file");
    size_t pos = 8;
    image_size = Get64(boot, pos);
    Get64(boot, pos); // entry
    const u64 ns = Get64(boot, pos), nr = Get64(boot, pos), imports = Get64(boot, pos);
    Get64(boot, pos); // capabilities
    pos += 8 + 4 * 8; // procparam, eboot TLS
    const u64 module_count = Get64(boot, pos);
    pos += module_count * 56;
    const u64 nb = Get64(boot, pos);
    pos += nb * 24;
    std::vector<UcRedZoneSegment> segments(ns);
    for (auto& s : segments) {
        s.address = Get64(boot, pos);
        s.size = Get64(boot, pos);
        s.flags = Get64(boot, pos);
    }
    pos += imports * 128;
    const size_t reloc_pos = pos;
    pos += nr * 32;
    if (pos + image_size != boot.size()) Fail("the image does not end the boot file");

    // Low, like the loader's image (runtime_low_map from 0x400000).
    for (uintptr_t at = 0x400000; !image && at < 0x40000000; at += 0x10000)
        image = static_cast<u8*>(VirtualAlloc(reinterpret_cast<void*>(at), image_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!image) Fail("no memory for the image");
    next_low = (reinterpret_cast<uintptr_t>(image) + image_size + 0x1ffff) & ~static_cast<uintptr_t>(0xffff);
    std::memcpy(image, boot.data() + pos, image_size);
    // Relocations as the loader applies them before the pass: image pointers (kind 0) point into
    // the image; imports (kinds 1, 2: the runtime's functions and data) get an address outside it.
    u64 rebased = 0;
    for (u64 i = 0; i < nr; ++i) {
        size_t r = reloc_pos + i * 32;
        const u64 target = Get64(boot, r), kind = Get64(boot, r), value = Get64(boot, r);
        if (target + 8 > image_size) Fail("bad relocation");
        const u64 pointer = kind == 0 ? reinterpret_cast<u64>(image) + value : 0x7fff00000000ull + value * 32;
        std::memcpy(image + target, &pointer, 8);
        rebased += kind == 0;
    }
    std::printf("Image: %llu bytes at %p, %llu segments, %llu relocations (%llu image pointers)\n",
                static_cast<unsigned long long>(image_size), static_cast<void*>(image), static_cast<unsigned long long>(ns),
                static_cast<unsigned long long>(nr), static_cast<unsigned long long>(rebased));

    // Patch files (BBPATCH2), applied as apply_patches does; what they write is kept for the checks.
    struct Written {
        u64 offset;
        std::vector<u8> data;
        u64 base;
    };
    std::vector<Written> written;
    std::vector<Range> writable; // ranges the patch file leaves writable: variables set while the game runs
    for (const char* path : patch_files) {
        const std::vector<u8> patch = ReadFile(path);
        if (patch.size() < 24 || std::memcmp(patch.data(), "BBPATCH2", 8)) Fail("expected a BBPATCH2 patch file");
        size_t p = 8;
        const u64 base = Get64(patch, p), count = Get64(patch, p);
        u64 bytes = 0;
        for (u64 i = 0; i < count; ++i) {
            u64 offset = Get64(patch, p);
            const u64 length = Get64(patch, p);
            if (offset >> 63) { // a writable range, no data
                offset &= ~(1ull << 63);
                writable.push_back({offset, offset + length});
                continue;
            }
            if (offset + length > image_size || p + length > patch.size()) Fail("bad patch entry");
            std::memcpy(image + offset, patch.data() + p, length);
            written.push_back({offset, std::vector<u8>(patch.begin() + p, patch.begin() + p + length), base});
            // Pointers in the patch data are rebased as apply_patches does (they lie on relocations).
            for (u64 i = 0; i < nr; ++i) {
                size_t r = reloc_pos + i * 32;
                const u64 target = Get64(boot, r), kind = Get64(boot, r);
                if (kind || target < offset || target + 8 > offset + length) continue;
                u64 value;
                std::memcpy(&value, image + target, 8);
                value = reinterpret_cast<u64>(image) + (value - base);
                std::memcpy(image + target, &value, 8);
            }
            p += length;
            bytes += length;
        }
        std::printf("Patches: %s: %llu entries, %llu bytes\n", path, static_cast<unsigned long long>(count),
                    static_cast<unsigned long long>(bytes));
    }

    if (probe) {
        // What this Windows does to the red zone on a fault (ProbeRedZoneClobbering), nothing else.
        _putenv("UC_RED_ZONE=probe");
        ucport_red_zone_protect(argv[1], image, image_size, segments.data(), ns);
        std::fflush(stdout);
    }
    const std::vector<u8> before(image, image + image_size);
    _putenv("UC_RED_ZONE=1");
    const std::string boot_file = std::string(argv[2]) + "/boot-linked.bin";
    ucport_red_zone_protect(boot_file.c_str(), image, image_size, segments.data(), ns);
    std::fflush(stdout);

    // The rewritten ranges: runs of changed bytes, joined over gaps of up to 4 equal bytes (a
    // displacement byte that happens to equal the old code).
    std::vector<Range> ranges;
    for (u64 i = 0; i < image_size; ++i) {
        if (image[i] == before[i]) continue;
        if (!ranges.empty() && i - ranges.back().end <= 4) ranges.back().end = i + 1;
        else ranges.push_back({i, i + 1});
    }
    u64 changed = 0;
    for (const Range& r : ranges) changed += r.end - r.start;
    std::printf("Check: %zu rewritten ranges, %llu bytes of the image changed\n", ranges.size(),
                static_cast<unsigned long long>(changed));
    if (ranges.empty()) {
        std::puts("Check: FAILED: the pass changed nothing");
        return 1;
    }
    const auto range_of = [&](u64 at) -> const Range* {
        auto it = std::upper_bound(ranges.begin(), ranges.end(), at, [](u64 v, const Range& r) { return v < r.start; });
        if (it == ranges.begin()) return nullptr;
        --it;
        return at < it->end ? &*it : nullptr;
    };
    int failures = 0;

    for (const u64 site : sites) {
        const Range* r = range_of(site);
        if (!r) {
            std::printf("Site %#llx: NOT rerouted\n", static_cast<unsigned long long>(site));
            ++failures;
            continue;
        }
        std::printf("Site %#llx: rerouted (range %#llx-%#llx). Before:\n", static_cast<unsigned long long>(site),
                    static_cast<unsigned long long>(r->start), static_cast<unsigned long long>(r->end));
        Disassemble(before.data() + r->start, static_cast<size_t>(r->end - r->start) + 8, r->start, "    ");
        std::puts("  Now:");
        Disassemble(image + r->start, 16, reinterpret_cast<uintptr_t>(image) + r->start, "    ");
        if (image[r->start] == 0xe9) {
            std::int32_t rel;
            std::memcpy(&rel, image + r->start + 1, 4);
            const u8* target = image + r->start + 5 + rel;
            std::puts("  Trampoline:");
            Disassemble(target, 96, reinterpret_cast<uintptr_t>(target), "    ");
        }
    }
    for (const Range& k : keep) {
        const bool same = k.end <= image_size && !std::memcmp(image + k.start, before.data() + k.start, static_cast<size_t>(k.end - k.start));
        std::printf("Keep %#llx (%llu bytes): %s\n", static_cast<unsigned long long>(k.start),
                    static_cast<unsigned long long>(k.end - k.start), same ? "unchanged" : "CHANGED");
        failures += !same;
    }

    // Memory the menu and the cheats write while the game runs (the patch file's writable ranges)
    // must not be code the pass moved: a write there would hit the jump to a trampoline.
    for (const Range& w : writable) {
        bool clear = true;
        for (const Range& r : ranges) clear = clear && (r.end <= w.start || r.start >= w.end);
        std::printf("Writable %#llx-%#llx: %s\n", static_cast<unsigned long long>(w.start),
                    static_cast<unsigned long long>(w.end), clear ? "no rewritten code in it" : "HOLDS REWRITTEN CODE");
        failures += !clear;
    }

    // Entries from the patch data into rewritten code. Any 4 bytes after an e8 / e9 / 0f 8x opcode
    // byte are taken as a rel32 and any 8 bytes as a pointer (base + offset): more than the patch
    // really holds, so a pass here is safe. A target at a range's first byte is fine (the jump to
    // the trampoline is there); one inside it would land in the middle of that jump.
    u64 tested = 0, into_ranges = 0;
    const auto test_target = [&](u64 from, u64 target, const char* kind) {
        ++tested;
        const Range* r = target < image_size ? range_of(target) : nullptr;
        if (!r) return;
        // The patch may itself sit in the range (the pass rewrote patched code): its own bytes are
        // gone then, and the target was decoded by the pass as part of that code.
        if (range_of(from)) return;
        if (target == r->start) { ++into_ranges; return; }
        std::printf("Check: patch data at %#llx has a %s to %#llx, INSIDE the rewritten range %#llx-%#llx\n",
                    static_cast<unsigned long long>(from), kind, static_cast<unsigned long long>(target),
                    static_cast<unsigned long long>(r->start), static_cast<unsigned long long>(r->end));
        ++failures;
    };
    for (const Written& w : written) {
        for (size_t i = 0; i < w.data.size(); ++i) {
            const bool near_branch = w.data[i] == 0xe8 || w.data[i] == 0xe9 ||
                                     (i > 0 && w.data[i - 1] == 0x0f && (w.data[i] & 0xf0) == 0x80);
            if (near_branch && i + 5 <= w.data.size()) {
                std::int32_t rel;
                std::memcpy(&rel, w.data.data() + i + 1, 4);
                test_target(w.offset + i, w.offset + i + 5 + static_cast<std::int64_t>(rel), "rel32 branch");
            }
            if ((w.data[i] == 0xeb || (w.data[i] & 0xf0) == 0x70) && i + 2 <= w.data.size())
                test_target(w.offset + i, w.offset + i + 2 + static_cast<std::int8_t>(w.data[i + 1]), "rel8 branch");
            if (i + 8 <= w.data.size()) {
                u64 pointer;
                std::memcpy(&pointer, w.data.data() + i, 8);
                if (pointer >= w.base && pointer - w.base < image_size) test_target(w.offset + i, pointer - w.base, "pointer");
            }
        }
    }
    // The other way round: a patch entry written over code the pass then moved is fine (the pass
    // ran after it), but say how many there are.
    u64 patched_in_ranges = 0;
    for (const Written& w : written)
        for (u64 at = w.offset; at < w.offset + w.data.size(); ++at)
            if (range_of(at)) { ++patched_in_ranges; break; }
    std::printf("Check: %llu possible branch targets and pointers in the patch data tested; %llu lead to the start of a "
                "rewritten range; %llu patch entries lie in code the pass rewrote afterwards\n",
                static_cast<unsigned long long>(tested), static_cast<unsigned long long>(into_ranges),
                static_cast<unsigned long long>(patched_in_ranges));
    std::printf("Check: %s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
