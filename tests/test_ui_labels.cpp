// SPDX-License-Identifier: GPL-2.0-or-later
// The labels over the enemies in generated frames: no game, Vulkan device or window required.
#include <cassert>
#include <cstdio>
#include <random>
#include "gpu/shadps4/video_core/renderer_vulkan/ui_labels.h"

using namespace Vulkan::UiLabels;

constexpr float W = 3840, H = 2160;
constexpr std::array<float, 4> Proj{0.9743f, 1.7321f, 1.000801f, -64.0508f}; // from the game's log

struct Cam { // looks along +z, turned by yaw, at x y z
    float yaw, x, y, z;
    Vec3 ToView(Vec3 w) const {
        const float c = std::cos(yaw), s = std::sin(yaw);
        w = {w[0] - x, w[1] - y, w[2] - z};
        return {c * w[0] - s * w[2], w[1], s * w[0] + c * w[2]};
    }
    std::array<float, 12> View() const {
        const float c = std::cos(yaw), s = std::sin(yaw);
        return {c, 0, -s, -(c * x - s * z), 0, 1, 0, -y, s, 0, c, -(s * x + c * z)};
    }
    std::array<float, 12> Inverse() const {
        const float c = std::cos(yaw), s = std::sin(yaw);
        return {c, 0, s, x, 0, 1, 0, y, -s, 0, c, z};
    }
};
std::array<float, 12> Mul(const std::array<float, 12>& a, const std::array<float, 12>& b) {
    std::array<float, 12> r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 4; ++j)
            r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + (j == 3 ? a[i * 4 + 3] : 0);
    return r;
}
struct P { float x, y, depth; };
P Project(const Cam& cam, Vec3 world) {
    const Vec3 v = cam.ToView(world);
    return {(v[0] * Proj[0] / v[2] * .5f + .5f) * W, (.5f - v[1] * Proj[1] / v[2] * .5f) * H, Proj[2] + Proj[3] / v[2]};
}
void Quad(Tracker& t, float x, float y, float w, float h, float z, std::uint64_t shader = 1) {
    const Vertex v[4]{{x, y, z, 0, 0, 0}, {x + w, y, z, 0, 0, 0}, {x, y + h, z, 0, 0, 0}, {x + w, y + h, z, 0, 0, 0}};
    const std::uint32_t i[6]{0, 1, 2, 2, 1, 3};
    t.Add(shader, v, i, Shape::Triangles, [](const Vertex& a) { return std::array<float, 2>{a.x, a.y}; });
}
void Bar(Tracker& t, P p, float fill = 1) { // frame, then its fill, as one draw's label
    Quad(t, p.x - 127, p.y, 254, 6, p.depth);
    Quad(t, p.x - 127, p.y, 254 * fill, 6, p.depth);
}
float Err(const std::array<float, 2>& s, P now, P before) { return std::hypot(s[0] - (now.x - before.x), s[1] - (now.y - before.y)); }

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::mt19937 rng{7};
    std::uniform_real_distribution<float> u{-1, 1};
    // A crowd that walks (up to 6 m/s) while the camera turns, moves and bobs at 30 FPS.
    float worst = 0, worst_camera = 0;
    int seen = 0, off = 0;
    std::vector<Vec3> men, speed;
    for (int i = 0; i < 80; ++i) {
        men.push_back({u(rng) * 900, 200, 1700 + u(rng) * 1000});
        speed.push_back({u(rng) * 14, 0, u(rng) * 14});
    }
    Tracker t;
    std::vector<P> before;
    for (int f = 0; f < 60; ++f) {
        const Cam cam{f * .012f, f * 12.f, 190 + 6 * std::sin(f * .9f), f * 8.f};
        const Cam old{(f - 1) * .012f, (f - 1) * 12.f, 190 + 6 * std::sin((f - 1) * .9f), (f - 1) * 8.f};
        std::vector<P> now;
        for (std::size_t i = 0; i < men.size(); ++i) {
            for (int k = 0; k < 3; ++k) men[i][k] += speed[i][k];
            now.push_back(Project(cam, men[i]));
            if (now.back().depth < 1) Bar(t, now.back(), i % 3 ? 1.f : std::max(0.1f, 1 - f * .01f));
        }
        const Cameras c{Mul(old.View(), cam.Inverse()), Proj, Proj, true};
        t.Solve(c, W, H, f == 0);
        if (f) {
            for (std::size_t i = 0; i < men.size(); ++i) {
                if (before[i].depth >= 1 || now[i].depth >= 1 || now[i].x < 0 || now[i].x > W || now[i].y < 0 || now[i].y > H) {
                    continue; // not on the screen
                }
                const Tracker::Label* label = nullptr;
                for (const auto& l : t.Labels()) if (l.z == now[i].depth) label = &l;
                if (!label) {
                    continue; // behind the camera
                }
                assert(label->has_shift);
                const float error = Err(label->shift, now[i], before[i]);
                worst = std::max(worst, error);
                ++seen;
                off += error > 1.0f;
                worst_camera = std::max(worst_camera, std::hypot(now[i].x - before[i].x, now[i].y - before[i].y));
            }
        }
        before = now;
        t.Next();
    }
    std::printf("on the screen: %d, of them more than 1 px off: %d\n", seen, off);
    std::printf("crowd: %u labels, %u matched, %u unclear, %u fresh; worst error %.2f px (labels move up to %.0f px)\n",
                t.stats.labels, t.stats.matched, t.stats.unclear, t.stats.fresh, worst, worst_camera);
    assert(t.stats.matched > t.stats.labels * 9 / 10);
    assert(worst < 45); // an unclear one follows the camera: off by its own steps only

    // A point that stands still, only the camera moves, no past: the camera's movement is exact.
    {
        Tracker s;
        const Cam cam{.05f, 30, 200, 20}, old{.03f, 10, 195, 0};
        const Vec3 man{100, 250, 1500};
        Bar(s, Project(cam, man));
        s.Solve({Mul(old.View(), cam.Inverse()), Proj, Proj, true}, W, H, false);
        assert(s.stats.fresh == 1 && s.Labels()[0].has_shift);
        assert(Err(s.Labels()[0].shift, Project(cam, man), Project(old, man)) < 0.2f);
        s.Next();
        // After a cut, without a camera: as the frame.
        Bar(s, Project(cam, man));
        s.Solve({}, W, H, false);
        assert(!s.Labels()[0].has_shift);
        s.Next();
        Bar(s, Project(cam, man));
        s.Solve({Mul(old.View(), cam.Inverse()), Proj, Proj, true}, W, H, true);
        assert(!s.Labels()[0].has_shift);
    }

    // The shader's rule on a small screen: the label midway, the fixed HUD untouched, no copy left.
    {
        constexpr int w = 640, h = 360, tile = 16, cols = w / tile, rows = (h + tile - 1) / tile;
        Tracker s;
        const auto quad = [&](float x, float y, float qw, float qh, float z) {
            Quad(s, x, y, qw, qh, z);
        };
        const std::array<float, 12> same{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        const float z = Proj[2] + Proj[3] / 1000.f;
        quad(300, 100, 60, 6, z);
        s.Solve({same, Proj, Proj, true}, w, h, true);
        s.Next();
        quad(312, 108, 60, 6, z); // moved by 12, 8
        quad(20, 300, 100, 20, 0); // fixed
        quad(0, 0, w, h, 0);       // a cover over everything
        s.Solve({same, Proj, Proj, true}, w, h, false);
        std::vector<std::uint8_t> tiles(cols * rows);
        std::vector<std::array<float, 2>> shifts(256);
        assert(s.Tiles(.5f, w, h, tile, cols, rows, tiles, shifts) == 1);
        const auto ui = [](int x, int y) { return (x >= 312 && x < 372 && y >= 108 && y < 114) || (x >= 20 && x < 120 && y >= 300 && y < 320); };
        const auto at = [&](int x, int y) { return tiles[y / tile * cols + x / tile]; };
        int label = 0, fixed = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const int l = at(x, y);
                bool drawn;
                if (l == 0 || l == Fixed) drawn = ui(x, y);
                else {
                    const int sx = x + int(shifts[l][0]), sy = y + int(shifts[l][1]);
                    drawn = ui(sx, sy) && at(sx, sy) != 0 && at(sx, sy) != Fixed;
                }
                const bool mid = x >= 306 && x < 366 && y >= 104 && y < 110, hud = x >= 20 && x < 120 && y >= 300 && y < 320;
                assert(drawn == (mid || hud));
                label += drawn && mid, fixed += drawn && hud;
            }
        assert(label == 360 && fixed == 2000);
        std::printf("picture: label midway (%d px), fixed HUD in place (%d px), nothing left behind\n", label, fixed);
    }
    // The player's health bar and the morale bar: layers at 0.1 and 0.2, pieces of the same size.
    // Whatever the camera does they stay, also with a label beside them.
    for (const float depth : {0.1f, 0.2f, 0.9f, 0.15321f}) {
        Tracker s;
        std::vector<std::uint8_t> tiles(480 * 270);
        std::vector<std::array<float, 2>> shifts(256);
        const Vec3 man{100, 250, 1500};
        for (int f = 0; f < 6; ++f) {
            const Cam cam{.03f * f, 20.f * f, 200, 15.f * f}, old{.03f * (f - 1), 20.f * (f - 1), 200, 15.f * (f - 1)};
            if (f != 2) Quad(s, 2790, 165, 740, 12, depth); // a piece that comes and goes
            for (int i = 0; i < 3; ++i) Quad(s, 600.f + i * 740, 1915, 740, 24, depth);
            Bar(s, Project(cam, man));
            s.Solve({Mul(old.View(), cam.Inverse()), Proj, Proj, true}, W, H, f == 0);
            assert(s.Labels().size() == 1);
            if (f) {
                assert(s.Tiles(.5f, W, H, 8, 480, 270, tiles, shifts) == 1);
                for (int x = 600; x < 2820; x += 8) assert(tiles[1920 / 8 * 480 + x / 8] == Fixed);
            }
            s.Next();
        }
    }
    assert(InWorld(Proj[2] + Proj[3] / 1000.f) && !InWorld(0) && !InWorld(1));
    std::puts("layers: the player's health bar stays");
    std::puts("UI labels: PASS");
}
