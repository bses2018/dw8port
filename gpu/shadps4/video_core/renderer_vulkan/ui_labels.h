// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: frame generation: the names and health bars over the enemies.
// The game draws them with its HUD, after the scene. A generated frame got the HUD of the frame
// after it, pixel for pixel: right for the parts fixed on the screen, but the labels stand in the
// world: the enemy moved with every picture shown and its label only with every second one (it
// trembled while walking or riding). The HUD's vertices carry a depth: 0 for the fixed parts, the
// enemy's own for its label. From that, every label's movement since the last frame, and a map of
// tiles telling the UI pass (frame_gen_ui.comp) where to fetch which label's pixels.
// Standalone (no Vulkan): tests/test_ui_labels.cpp.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace Vulkan::UiLabels {

/// The HUD's vertex (vertex shader 0c2125df9d05d237): position (z = depth), colour, texture.
struct Vertex {
    float x, y, z;
    std::uint32_t colour;
    float u, v;
};
static_assert(sizeof(Vertex) == 24);

struct Rect {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    void Add(float x, float y) {
        x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
    }
    void Add(const Rect& r) {
        Add(r.x0, r.y0), Add(r.x1, r.y1);
    }
    [[nodiscard]] float W() const { return x1 - x0; }
    [[nodiscard]] float H() const { return y1 - y0; }
    [[nodiscard]] bool Valid() const { return x1 >= x0 && y1 >= y0; }
};

/// The two cameras of this frame (camera_motion.comp's constants).
struct Cameras {
    std::array<float, 12> reproject{}; ///< previous view * inverse current view, 3x4 rows
    std::array<float, 4> proj{}, prev_proj{}; ///< x scale, y scale, z scale, z offset
    bool valid = false;
};

using Vec3 = std::array<float, 3>;

/// Whether a HUD vertex's depth is a place in the world. 0 is the fixed HUD, but the player's
/// health bar and the morale bar are drawn on layers of their own, at 0.1 and 0.2: a whole number
/// of hundredths is a layer, an enemy's depth is not.
[[nodiscard]] inline bool InWorld(float z) {
    return z > 0.0f && z < 1.0f && std::abs(z - std::round(double(z) * 100.0) / 100.0) > 1e-7;
}

enum class Shape { Triangles, TriangleStrip, Quads, Other };

/// Tiles of the screen: 0 = as the frame (HUD at its place), 1..254 = that label's shift,
/// 255 = HUD fixed on the screen.
constexpr std::uint8_t Fixed = 255;
constexpr std::uint32_t MaxLabels = 254;

struct Stats {
    std::uint32_t frames = 0, labels = 0, matched = 0, unclear = 0, fresh = 0;
    std::uint32_t layers = 0; ///< fixed HUD found by its distance
    double residual = 0; ///< pixels between the matched movement and the camera's, summed
    float worst = 0;
};

class Tracker {
public:
    /// One draw of the HUD: `at(vertex)` in pixels, y down.
    template <typename ToPixels>
    void Add(std::uint64_t shader, std::span<const Vertex> vertices,
             std::span<const std::uint32_t> indices, Shape shape, ToPixels&& at) {
        draw_parts.clear();
        const auto part_of = [&](float z) -> Rect& {
            if (!draw_parts.empty() && draw_parts.back().z == z) {
                return draw_parts.back().rect;
            }
            for (Part& p : draw_parts) {
                if (p.z == z) {
                    return p.rect;
                }
            }
            draw_parts.push_back({z, shader, {}});
            return draw_parts.back().rect;
        };
        const std::uint32_t step = shape == Shape::Triangles ? 3 : shape == Shape::Quads ? 4 : 1;
        const std::uint32_t corners = shape == Shape::Quads ? 4 : 3;
        for (std::size_t i = 0; i + corners <= indices.size(); i += step) {
            Rect r;
            float z = 0;
            bool whole = true;
            for (std::uint32_t c = 0; c < corners && whole; ++c) {
                const std::uint32_t index = indices[i + c];
                if (index >= vertices.size()) { // also the primitive restart
                    whole = false;
                    break;
                }
                const Vertex& v = vertices[index];
                const std::array<float, 2> p = at(v);
                if (!std::isfinite(p[0]) || !std::isfinite(p[1])) {
                    whole = false;
                    break;
                }
                r.Add(p[0], p[1]);
                if (c == 0) {
                    z = v.z;
                } else if (v.z != z) {
                    whole = false;
                }
            }
            if (!whole || r.W() <= 0 || r.H() <= 0) {
                continue; // strips joined by empty triangles
            }
            if (InWorld(z)) {
                part_of(z).Add(r);
            } else {
                fixed.push_back(r);
            }
        }
        for (const Part& p : draw_parts) {
            Label* label = nullptr;
            for (Label& l : now) {
                if (l.z == p.z) {
                    label = &l;
                    break;
                }
            }
            if (!label) {
                now.push_back({.z = p.z, .parts = {}});
                label = &now.back();
            }
            label->parts.push_back(p);
        }
    }

    /// Every draw of the frame was added: how far each label moved since the last frame.
    /// `restart`: the last frame is not related (a cut).
    void Solve(const Cameras& cameras, float width, float height, bool restart) {
        ++stats.frames;
        if (cameras.valid) {
            // Nearer than any enemy: a layer of the fixed HUD with an odd depth.
            std::erase_if(now, [&](const Label& label) {
                const Rect& r = label.parts.front().rect;
                if (View(cameras.proj, r, label.z, width, height)[2] >= Closest) {
                    return false;
                }
                for (const Part& p : label.parts) {
                    fixed.push_back(p.rect);
                }
                ++stats.layers;
                return true;
            });
        }
        std::vector<bool> taken(last.size());
        for (Label& label : now) {
            const Rect& r = label.parts.front().rect;
            label.place = View(cameras.proj, r, label.z, width, height);
            label.has_shift = false;
            if (!cameras.valid || restart) {
                continue;
            }
            // Where a point fixed in the world was seen by the last frame's camera.
            const Vec3 before = Transform(cameras.reproject, label.place);
            if (!(before[2] > 1.0f)) {
                continue;
            }
            const float old_x = (before[0] * cameras.prev_proj[0] / before[2] * 0.5f + 0.5f) * width;
            const float old_y = (0.5f - before[1] * cameras.prev_proj[1] / before[2] * 0.5f) * height;
            const float camera_x = (r.x0 + r.x1) * 0.5f - old_x;
            const float camera_y = (r.y0 + r.y1) * 0.5f - old_y;
            // The same label in the last frame: the same shape, nearest in the world.
            int best = -1;
            float best_d = Near, second = 1e9f;
            const Part *mine = nullptr, *theirs = nullptr;
            for (std::size_t i = 0; i < last.size(); ++i) {
                if (taken[i]) {
                    continue;
                }
                const auto [a, b] = SamePart(label, last[i]);
                if (!a) {
                    continue;
                }
                // Both by the same part: a label's first part can differ (a name came in).
                const Vec3 p = Transform(cameras.reproject,
                                         View(cameras.proj, a->rect, label.z, width, height));
                const Vec3 q = View(cameras.prev_proj, b->rect, last[i].z, width, height);
                const float d = std::hypot(p[0] - q[0], p[1] - q[1], p[2] - q[2]);
                if (d < best_d) {
                    second = best_d < Near ? best_d : second;
                    best_d = d, best = int(i), mine = a, theirs = b;
                } else {
                    second = std::min(second, d);
                }
            }
            ++stats.labels;
            label.shift = {camera_x, camera_y};
            if (best >= 0 && (best_d < 5.0f || second > best_d * 1.5f)) {
                taken[std::size_t(best)] = true;
                // From the left edge and the top: a bar keeps those, whatever its width.
                label.shift = {mine->rect.x0 - theirs->rect.x0, mine->rect.y0 - theirs->rect.y0};
                const float off = std::hypot(label.shift[0] - camera_x, label.shift[1] - camera_y);
                ++stats.matched;
                stats.residual += off;
                stats.worst = std::max(stats.worst, off);
            } else if (best >= 0) {
                ++stats.unclear; // two candidates: the camera's movement
            } else {
                ++stats.fresh;
            }
            const float limit = 0.15f * width;
            label.has_shift = std::isfinite(label.shift[0]) && std::isfinite(label.shift[1]) &&
                              std::abs(label.shift[0]) < limit && std::abs(label.shift[1]) < limit;
        }
    }

    /// The tiles for a generated frame `back` (0..1) of the way from this frame to the last one.
    /// Returns the number of labels moved (0: nothing to do, the HUD as in the frame).
    std::uint32_t Tiles(float back, float width, float height, std::uint32_t tile,
                        std::uint32_t columns, std::uint32_t rows, std::span<std::uint8_t> tiles,
                        std::span<std::array<float, 2>> shifts) const {
        std::fill(tiles.begin(), tiles.end(), std::uint8_t(0));
        std::fill(shifts.begin(), shifts.end(), std::array<float, 2>{});
        const auto mark = [&](const Rect& r, float pad, std::uint8_t value) {
            const int x0 = std::max(int(std::floor((r.x0 - pad) / float(tile))), 0);
            const int y0 = std::max(int(std::floor((r.y0 - pad) / float(tile))), 0);
            const int x1 = std::min(int(std::floor((r.x1 + pad) / float(tile))), int(columns) - 1);
            const int y1 = std::min(int(std::floor((r.y1 + pad) / float(tile))), int(rows) - 1);
            for (int y = y0; y <= y1; ++y) {
                for (int x = x0; x <= x1; ++x) {
                    tiles[std::size_t(y) * columns + std::size_t(x)] = value;
                }
            }
        };
        // Farthest first: a nearer label keeps the tiles both touch.
        order.clear();
        for (const Label& label : now) {
            if (label.has_shift) {
                order.push_back(&label);
            }
        }
        std::ranges::sort(order, [](const Label* a, const Label* b) { return a->z > b->z; });
        const std::size_t skip = order.size() > MaxLabels ? order.size() - MaxLabels : 0;
        std::uint32_t used = 0;
        for (std::size_t i = skip; i < order.size(); ++i) {
            const Label& label = *order[i];
            const std::array<float, 2> s{label.shift[0] * back, label.shift[1] * back};
            shifts[++used] = s;
            for (const Part& part : label.parts) {
                Rect r = part.rect; // where the frame has it, and where this picture shows it
                r.Add(Rect{part.rect.x0 - s[0], part.rect.y0 - s[1], part.rect.x1 - s[0],
                           part.rect.y1 - s[1]});
                mark(r, 2.0f, std::uint8_t(used));
            }
        }
        if (!used) {
            return 0;
        }
        for (const Rect& r : fixed) {
            // A cover over most of the screen (a fade, a vignette) does not hold the labels.
            if (r.W() * r.H() < 0.2f * width * height) {
                mark(r, 1.0f, Fixed);
            }
        }
        return used;
    }

    /// The frame is done: its labels are the next one's past.
    void Next() {
        std::swap(last, now);
        now.clear();
        fixed.clear();
    }
    void Clear() {
        last.clear(), now.clear(), fixed.clear();
    }
    [[nodiscard]] bool Empty() const { return now.empty(); }

    struct Part {
        float z;
        std::uint64_t shader;
        Rect rect;
    };
    struct Label {
        float z;
        std::vector<Part> parts;
        Vec3 place{};                 ///< in this frame's view (cm)
        std::array<float, 2> shift{}; ///< pixels moved since the last frame
        bool has_shift = false;
    };
    [[nodiscard]] const std::vector<Label>& Labels() const { return now; }
    Stats stats;

private:
    static constexpr float Closest = 100.0f; ///< cm from the camera (it clips at 64)
    static constexpr float Near = 100.0f; ///< cm in one frame: an enemy on horseback at 30 FPS

    static Vec3 View(const std::array<float, 4>& proj, const Rect& r, float depth, float width,
                     float height) {
        // As camera_motion.comp: depth = scale + offset / z.
        const float z = proj[3] / std::min(depth - proj[2], -1e-8f);
        const float x = (r.x0 + r.x1) / width - 1.0f, y = 1.0f - (r.y0 + r.y1) / height;
        return {x * z / proj[0], y * z / proj[1], z};
    }
    static Vec3 Transform(const std::array<float, 12>& m, const Vec3& v) {
        return {m[0] * v[0] + m[1] * v[1] + m[2] * v[2] + m[3],
                m[4] * v[0] + m[5] * v[1] + m[6] * v[2] + m[7],
                m[8] * v[0] + m[9] * v[1] + m[10] * v[2] + m[11]};
    }
    /// A part both have (drawn alike, the same size), or none.
    static std::pair<const Part*, const Part*> SamePart(const Label& a, const Label& b) {
        for (const Part& p : a.parts) {
            for (const Part& q : b.parts) {
                if (p.shader == q.shader && std::abs(p.rect.W() - q.rect.W()) < 1.5f &&
                    std::abs(p.rect.H() - q.rect.H()) < 1.5f) {
                    return {&p, &q};
                }
            }
        }
        return {nullptr, nullptr};
    }

    std::vector<Label> now, last;
    std::vector<Rect> fixed;
    std::vector<Part> draw_parts;
    mutable std::vector<const Label*> order;
};

} // namespace Vulkan::UiLabels
