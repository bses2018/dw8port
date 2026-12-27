// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Vulkan::Motion {

struct VertexRange {
    uint32_t first{}, count{};
    bool operator==(const VertexRange&) const = default;
};

// Reserve only the vertices referenced by this draw, not the whole shared vertex buffer.
// Primitive restart markers are not vertex shader invocations. Reject signed overflow.
template <class Index, size_t Extent>
VertexRange IndexedRange(std::span<const Index, Extent> indices, int32_t base_vertex, bool restart) {
    uint32_t lo = UINT32_MAX, hi = 0;
    for (const auto index : indices) {
        if (restart && index == std::numeric_limits<Index>::max()) {
            continue;
        }
        lo = std::min(lo, uint32_t(index));
        hi = std::max(hi, uint32_t(index));
    }
    if (lo > hi || int64_t(lo) + base_vertex < 0 ||
        int64_t(hi) + base_vertex > INT32_MAX) {
        return {};
    }
    return {uint32_t(int64_t(lo) + base_vertex), hi - lo + 1};
}

// Vertex shader constant buffers (stride 16) of Bloodborne's G-buffer shaders: the 864-byte
// scene constants (camera), 416-byte model constants and palettes of 3x4 bone matrices
// (48 bytes per bone). Characters have 656+ bytes; weapons and props 2-8 bones (96-384).
enum class BufferRole { Other, Skeleton, SmallSkeleton };
inline BufferRole ClassifyBuffer(uint32_t size) {
    if (size == 864 || size > 16384) {
        return BufferRole::Other;
    }
    if (size >= 640) {
        return BufferRole::Skeleton;
    }
    return size >= 96 && size % 48 == 0 ? BufferRole::SmallSkeleton : BufferRole::Other;
}

// dw8port: DW8's G-buffer vertex shaders bind the 80-byte camera block and one model block
// (stride 16). Capture 2026-10-21 (horse on screen): static world 128/144 bytes; skinned
// characters N x 48 (336, 1728, 3264) or 16 + N x 48 (304, 400, 1984: a header before the
// palette). The Bloodborne rule (above) rejected 304/400 (mounted rider / horse stayed on camera
// motion). Sizes below 640 are gated on the palette changing (History::Moving) like Bloodborne's
// small skeletons; 144 (3 x 48, static pieces) only costs that hash. UC_MOTION_RULE=bb: the old rule.
inline BufferRole ClassifyBufferDw8(uint32_t size) {
    static const bool bloodborne_rule = [] {
        const char* value = std::getenv("UC_MOTION_RULE");
        return value && value[0] == 'b';
    }();
    if (bloodborne_rule) {
        return ClassifyBuffer(size);
    }
    if (size == 80 || size > 16384 || size % 16 != 0) {
        return BufferRole::Other;
    }
    if (size >= 640) {
        return BufferRole::Skeleton;
    }
    return size >= 144 && (size % 48 == 0 || size % 48 == 16) ? BufferRole::SmallSkeleton
                                                               : BufferRole::Other;
}

// Scanning and hashing the index list of every stored draw each frame took ~10% of the GPU
// thread. Static meshes keep their index buffers, so a result is reused and fully verified
// again every `Revalidate` frames. A stale result only costs camera-quality vectors: the
// shader bounds every history access by the stored range.
class IndexRangeCache {
public:
    static constexpr uint64_t Revalidate = 32, Unused = 600;
    struct Key {
        uint64_t address{};
        uint32_t count{}, index_size{};
        int32_t base_vertex{};
        bool restart{};
        bool operator==(const Key&) const = default;
    };
    struct Result {
        VertexRange range;
        uint64_t topology{};
    };
    struct Stats {
        uint64_t hits{}, scans{}, stale{};
    } stats;

    template <class Scan>
    Result Get(const Key& key, uint64_t frame, Scan&& scan) {
        auto& entry = entries[key];
        entry.last_use = frame;
        if (entry.valid && frame - entry.verified < Revalidate) {
            ++stats.hits;
            return entry.result;
        }
        ++stats.scans;
        const Result fresh = scan();
        if (entry.valid && (fresh.topology != entry.result.topology ||
                            !(fresh.range == entry.result.range))) {
            ++stats.stale; // the cached result was wrong for up to Revalidate frames
        }
        entry.result = fresh;
        entry.verified = frame;
        entry.valid = true;
        return entry.result;
    }
    void Trim(uint64_t frame) {
        std::erase_if(entries, [frame](const auto& e) { return frame - e.second.last_use > Unused; });
    }
    size_t Size() const { return entries.size(); }

private:
    struct Entry {
        Result result;
        uint64_t verified{}, last_use{};
        bool valid{};
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            uint64_t h = k.address * 0x9e3779b97f4a7c15ULL;
            h ^= (uint64_t(k.count) << 32 | uint32_t(k.base_vertex)) + (h << 6) + (h >> 2);
            h ^= uint64_t(k.index_size << 1 | uint32_t(k.restart)) + (h << 6) + (h >> 2);
            return size_t(h);
        }
    };
    std::unordered_map<Key, Entry, KeyHash> entries;
};

// Open-addressing map for the per-frame tables of History: entries are keyed per draw and
// the tables are cleared every frame. std::unordered_map allocated a node per insert (four
// per draw) and freed them all at the frame end; here clear() only starts a new generation.
template <class Key, class Value, class Hash>
class FlatMap {
public:
    FlatMap() : slots(64) {}

    Value& operator[](const Key& key) {
        return Insert(key).first->value;
    }
    /// Inserts `value` when `key` is absent (like std::unordered_map::emplace).
    void emplace(const Key& key, const Value& value) {
        const auto [slot, inserted] = Insert(key);
        if (inserted) {
            slot->value = value;
        }
    }
    const Value* find(const Key& key) const {
        const size_t mask = slots.size() - 1;
        for (size_t i = Start(key) & mask;; i = (i + 1) & mask) {
            const Slot& slot = slots[i];
            if (slot.generation != generation) {
                return nullptr;
            }
            if (slot.key == key) {
                return &slot.value;
            }
        }
    }
    void clear() {
        size = 0;
        if (++generation == 0) { // wrapped: stale slots could look current
            for (auto& slot : slots) {
                slot.generation = 0;
            }
            generation = 1;
        }
    }
    void swap(FlatMap& other) noexcept {
        slots.swap(other.slots);
        std::swap(size, other.size);
        std::swap(generation, other.generation);
    }

private:
    struct Slot {
        Key key{};
        Value value{};
        uint32_t generation = 0;
    };
    static size_t Start(const Key& key) {
        const uint64_t h = uint64_t(Hash{}(key)) * 0x9e3779b97f4a7c15ULL;
        return size_t(h ^ (h >> 29));
    }
    std::pair<Slot*, bool> Insert(const Key& key) {
        if ((size + 1) * 2 > slots.size()) {
            Grow();
        }
        const size_t mask = slots.size() - 1;
        for (size_t i = Start(key) & mask;; i = (i + 1) & mask) {
            Slot& slot = slots[i];
            if (slot.generation != generation) {
                slot = {key, Value{}, generation};
                ++size;
                return {&slot, true};
            }
            if (slot.key == key) {
                return {&slot, false};
            }
        }
    }
    void Grow() {
        std::vector<Slot> old(slots.size() * 2);
        old.swap(slots);
        const uint32_t live = generation;
        generation = 1;
        size = 0;
        for (const auto& slot : old) {
            if (slot.generation == live) {
                *Insert(slot.key).first = {slot.key, slot.value, generation};
            }
        }
    }

    std::vector<Slot> slots;
    size_t size = 0;
    uint32_t generation = 1;
};

inline uint32_t JitterPhases(uint32_t render_width, uint32_t output_width) {
    if (!render_width || !output_width) {
        return 8;
    }
    const double ratio = double(output_width) / render_width;
    return uint32_t(std::clamp(std::ceil(8.0 * ratio * ratio), 8.0, 256.0));
}

struct Draw {
    uint64_t shader{}, geometry{}, indices{}, topology{};
    uint32_t index_count{}, instances{}, first_instance{};
    VertexRange vertices;
    bool operator==(const Draw& rhs) const = default;
};

// dw8port: where a skinned draw stands in the world (centimetres), from the 3x4 matrices (rows,
// translation in w) of its model block: the first bone. The three character shaders (blocks of
// 640 bytes and more) keep them from row 6, the 304-byte block one matrix at row 5. Rows that
// are no rotation (another shader's layout) give no place.
struct Place {
    bool valid{};
    float p[3]{};
};
inline Place PlaceOf(const float* f, uint32_t bytes) {
    const uint32_t row = bytes >= 640 ? 6 : 5;
    if (!f || bytes < (row + 3) * 16) {
        return {};
    }
    const float* m = f + row * 4;
    const auto dot = [m](int a, int b) {
        return m[a * 4] * m[b * 4] + m[a * 4 + 1] * m[b * 4 + 1] + m[a * 4 + 2] * m[b * 4 + 2];
    };
    const float n0 = dot(0, 0), n1 = dot(1, 1), n2 = dot(2, 2);
    // Scales from 0.1 to 10; written so that NaN fails.
    if (!(n0 > 0.01f && n0 < 100.0f && std::abs(n1 - n0) < 0.2f * n0 &&
          std::abs(n2 - n0) < 0.2f * n0 && std::abs(dot(0, 1)) < 0.05f * n0 &&
          std::abs(dot(0, 2)) < 0.05f * n0 && std::abs(dot(1, 2)) < 0.05f * n0)) {
        return {};
    }
    const Place place{true, {m[3], m[7], m[11]}};
    for (const float v : place.p) {
        if (!(std::abs(v) < 1e6f)) {
            return {};
        }
    }
    return place;
}

// CPU bookkeeping shared with the regression test. Draw identity includes topology and
// offsets: a reused index buffer or another submesh must never read uninitialised history.
class History {
public:
    explicit History(uint32_t capacity) : capacity{capacity} {}

    struct Allocation {
        uint32_t store{}, load{}, vertices{}, instances{}, first_vertex{}, first_instance{};
    };
    struct Stats {
        uint64_t draws{}, stored{}, loaded{}, unmatched{}, exhausted{}, invalid{}, still{};
        uint64_t loose{}; ///< matched without the vertex streams (cloth in alternating buffers)
        uint64_t placed{};  ///< matched by where it stands (soldiers share one model)
        uint64_t strangers{}; ///< same model last frame, but nobody near enough
    } stats;

    // A small skeleton (weapon, prop; most are static world pieces) only needs history
    // while its bone palette changes: with last frame's bones its motion is the camera's.
    // Checked before the index scan of Prepare, with a cheap identity. The first frame
    // of a change stores positions (nothing to load yet), the next one loads them.
    struct GateKey {
        uint64_t shader{}, geometry{}, indices{};
        uint32_t index_count{}, instances{}, first_instance{}, occurrence{};
        bool operator==(const GateKey&) const = default;
    };
    bool Moving(GateKey key, uint64_t palette) {
        key.occurrence = 0;
        key.occurrence = gate_occurrences[key]++;
        const auto* prev = gate_previous.find(key);
        const bool moving = prev && *prev != palette;
        gate_current.emplace(key, palette);
        stats.still += moving ? 0 : 1;
        return moving;
    }

    void NextFrame() {
        previous.swap(current);
        current.clear();
        occurrences.clear();
        gate_previous.swap(gate_current);
        gate_current.clear();
        gate_occurrences.clear();
        placed_previous.swap(placed_current);
        placed_current.clear();
        placed_heads_previous.swap(placed_heads);
        placed_heads.clear();
        loose_previous.swap(loose_current);
        loose_current.clear();
        loose_previous_counts.swap(loose_counts);
        loose_counts.clear();
        ++frame;
        used = 0;
    }

    // dw8port: soldiers share one model, so their draws are identical and only their order told
    // them apart: one entering or leaving the view handed every later one its neighbour's
    // positions (vectors of up to 2132 pixels, soldiers dragged across the generated frames).
    // Matched by place: the nearest of last frame's to where it was heading. How far off that
    // may be: a change of pace within one frame, or a whole step for one seen only once.
    static constexpr float NearKnown = 80.0f, NearNew = 100.0f; // centimetres

    Allocation Prepare(const Draw& draw, const Place& place) {
        if (!place.valid) {
            return Prepare(draw);
        }
        ++stats.draws;
        const uint64_t count = uint64_t(draw.vertices.count) * draw.instances;
        if (!count || uint64_t(draw.vertices.first) + draw.vertices.count - 1 > INT32_MAX ||
            uint64_t(draw.first_instance) + draw.instances > UINT32_MAX) {
            ++stats.invalid;
            return {};
        }
        Allocation result{0, 0, draw.vertices.count, draw.instances,
                          draw.vertices.first, draw.first_instance};
        const Key key{draw, 0};
        Placed now{.place = place};
        const auto* head = placed_heads_previous.find(key);
        Placed* best = nullptr;
        float best_distance = std::numeric_limits<float>::max();
        for (uint32_t i = head ? *head : 0; i != 0; i = placed_previous[i - 1].next) {
            Placed& was = placed_previous[i - 1];
            if (was.taken) {
                continue;
            }
            float distance = 0.0f;
            for (int c = 0; c < 3; ++c) {
                const float d = place.p[c] - was.place.p[c] - was.step[c];
                distance += d * d;
            }
            const float limit = was.known ? NearKnown : NearNew;
            if (distance < limit * limit && distance < best_distance) {
                best = &was;
                best_distance = distance;
            }
        }
        if (best) {
            best->taken = true;
            now.known = true;
            for (int c = 0; c < 3; ++c) {
                now.step[c] = place.p[c] - best->place.p[c];
            }
            result.load = best->store;
            ++stats.loaded;
            ++stats.placed;
        } else {
            ++stats.unmatched;
            stats.strangers += head ? 1 : 0;
        }
        if (count <= capacity - used) {
            result.store = 1 + uint32_t(frame & 1) * capacity + used;
            used += uint32_t(count);
            now.store = result.store;
            uint32_t& first = placed_heads[key];
            now.next = first;
            placed_current.push_back(now);
            first = uint32_t(placed_current.size());
            ++stats.stored;
        } else {
            ++stats.exhausted;
        }
        return result;
    }

    Allocation Prepare(const Draw& draw) {
        ++stats.draws;
        Key key{draw, 0};
        key.occurrence = occurrences[key]++;
        const uint64_t count = uint64_t(draw.vertices.count) * draw.instances;
        if (!count || uint64_t(draw.vertices.first) + draw.vertices.count - 1 > INT32_MAX ||
            uint64_t(draw.first_instance) + draw.instances > UINT32_MAX) {
            ++stats.invalid;
            return {};
        }
        const auto* prev = previous.find(key);
        Allocation result{0, 0, draw.vertices.count, draw.instances,
                          draw.vertices.first, draw.first_instance};
        // dw8port: cloth (horse tails, capes, hair) is rewritten every frame into alternating
        // vertex buffers, so the exact identity never repeats. Without the vertex streams the
        // draw (shader, index contents, vertex range) still matches when it was unique last frame.
        Key loose{draw, 0};
        loose.draw.geometry = 0;
        const uint32_t loose_seen = loose_counts[loose]++;
        if (prev) {
            result.load = *prev;
            ++stats.loaded;
        } else if (const auto* lp = loose_previous.find(loose);
                   lp && loose_seen == 0 && loose_previous_counts[loose] == 1) {
            result.load = *lp;
            ++stats.loaded;
            ++stats.loose;
        } else {
            ++stats.unmatched;
        }
        if (count <= capacity - used) {
            result.store = 1 + uint32_t(frame & 1) * capacity + used;
            used += uint32_t(count);
            current.emplace(key, result.store);
            if (loose_seen == 0) {
                loose_current.emplace(loose, result.store);
            }
            ++stats.stored;
        } else {
            ++stats.exhausted;
        }
        return result;
    }

    uint32_t Used() const { return used; }

private:
    struct Key {
        Draw draw;
        uint32_t occurrence;
        bool operator==(const Key&) const = default;
    };
    struct Hash {
        size_t operator()(const Key& key) const {
            uint64_t h = 0;
            const auto mix = [&](uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
            const auto& d = key.draw;
            mix(d.shader); mix(d.geometry); mix(d.indices); mix(d.topology);
            mix(d.index_count); mix(d.instances); mix(d.first_instance);
            mix(d.vertices.first); mix(d.vertices.count); mix(key.occurrence);
            return size_t(h);
        }
    };
    uint32_t capacity{}, used{};
    uint64_t frame{};
    struct Placed {
        Place place;
        float step[3]{}; ///< moved since the frame before (when known)
        uint32_t store{}, next{}; ///< next: 1 + index of the same model's previous one, 0 = none
        bool known{}, taken{};
    };
    std::vector<Placed> placed_previous, placed_current;
    FlatMap<Key, uint32_t, Hash> previous, current, occurrences;
    FlatMap<Key, uint32_t, Hash> placed_heads, placed_heads_previous;
    FlatMap<Key, uint32_t, Hash> loose_previous, loose_current, loose_counts, loose_previous_counts;
    struct GateHash {
        size_t operator()(const GateKey& key) const {
            uint64_t h = 0;
            const auto mix = [&](uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
            mix(key.shader); mix(key.geometry); mix(key.indices); mix(key.index_count);
            mix(key.instances); mix(key.first_instance); mix(key.occurrence);
            return size_t(h);
        }
    };
    FlatMap<GateKey, uint64_t, GateHash> gate_previous, gate_current;
    FlatMap<GateKey, uint32_t, GateHash> gate_occurrences;
};

} // namespace Vulkan::Motion
