// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: achievement notices (toasts) over the game, one at a time for a few seconds, top right
// (under the FPS counter when it shows): the trophy's picture, grade, name and description.
// The runtime (src/runtime_achievements.c) calls ucgpu_achievement_notice when the game unlocks a
// trophy; nothing is queued while achievement_toasts is off.
// The notice and the PNG decoder are adapted from OCTR (github.com/Ryu7w7/OCTR-NitroFueled-PC,
// gpu/shim/bbport_overlay.cpp, GPL-2.0-or-later).
#include "ucport_extras.h"
#include "ucport_settings.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <miniz.h>
#include "imgui.h"
#include "imgui_internal.h" // RegisterUserTexture

namespace UcExtras {

namespace {

struct Notice {
    std::string name, detail;
    char grade = 0; // 'P' 'G' 'S' 'B', 0 unknown
    std::vector<unsigned char> rgba; // kIconSize x kIconSize, empty: a cup in the grade's colour
    ImTextureData* texture = nullptr;
    std::chrono::steady_clock::time_point start{};
};

constexpr float kSeconds = 6.0f;
constexpr float kFade = 0.35f;
constexpr int kIconSize = 128;
constexpr size_t kMaxQueued = 8;

std::mutex mutex;
std::deque<Notice> notices;
std::atomic<bool> pending{false};
std::vector<std::unique_ptr<ImTextureData>> textures; // kept for the session: a few per play

/// An 8-bit, non-interlaced PNG (grey, RGB, grey+alpha, RGBA) to RGBA, box-filtered to kIconSize.
bool DecodePng(const unsigned char* png, size_t size, std::vector<unsigned char>& out) {
    if (size < 33 || std::memcmp(png, "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    auto be32 = [](const unsigned char* p) {
        return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    };
    uint32_t w = 0, h = 0;
    int channels = 0;
    std::vector<unsigned char> idat;
    for (size_t at = 8; at + 12 <= size;) {
        const uint32_t len = be32(png + at);
        const unsigned char* type = png + at + 4;
        if (at + 12 + size_t(len) > size) return false;
        const unsigned char* data = png + at + 8;
        if (!std::memcmp(type, "IHDR", 4) && len >= 13) {
            w = be32(data);
            h = be32(data + 4);
            const int depth = data[8], color = data[9], interlace = data[12];
            channels = color == 0 ? 1 : color == 2 ? 3 : color == 4 ? 2 : color == 6 ? 4 : 0;
            if (depth != 8 || interlace || !channels || !w || !h || w > 2048 || h > 2048) return false;
        } else if (!std::memcmp(type, "IDAT", 4)) {
            idat.insert(idat.end(), data, data + len);
        } else if (!std::memcmp(type, "IEND", 4)) {
            break;
        }
        at += 12 + size_t(len);
    }
    if (!channels || idat.empty()) return false;
    const size_t stride = size_t(w) * channels;
    std::vector<unsigned char> raw((stride + 1) * h);
    mz_ulong raw_size = mz_ulong(raw.size());
    if (mz_uncompress(raw.data(), &raw_size, idat.data(), mz_ulong(idat.size())) != MZ_OK ||
        raw_size != raw.size()) {
        return false;
    }
    std::vector<unsigned char> pixels(stride * h);
    for (uint32_t y = 0; y < h; ++y) {
        const unsigned char filter = raw[y * (stride + 1)];
        const unsigned char* src = &raw[y * (stride + 1) + 1];
        unsigned char* row = &pixels[y * stride];
        const unsigned char* up = y ? &pixels[(y - 1) * stride] : nullptr;
        for (size_t x = 0; x < stride; ++x) {
            const int a = x >= size_t(channels) ? row[x - channels] : 0, b = up ? up[x] : 0,
                      c = up && x >= size_t(channels) ? up[x - channels] : 0;
            int v = src[x];
            switch (filter) {
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) / 2; break;
            case 4: {
                const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
                v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                break;
            }
            default: break;
            }
            row[x] = (unsigned char)v;
        }
    }
    out.assign(size_t(kIconSize) * kIconSize * 4, 0);
    for (int oy = 0; oy < kIconSize; ++oy) {
        for (int ox = 0; ox < kIconSize; ++ox) {
            const uint32_t x0 = ox * w / kIconSize, x1 = std::max(x0 + 1, (ox + 1) * w / kIconSize);
            const uint32_t y0 = oy * h / kIconSize, y1 = std::max(y0 + 1, (oy + 1) * h / kIconSize);
            uint32_t sum[4]{}, n = 0;
            for (uint32_t y = y0; y < y1 && y < h; ++y) {
                for (uint32_t x = x0; x < x1 && x < w; ++x, ++n) {
                    const unsigned char* px = &pixels[y * stride + x * channels];
                    const unsigned char r = px[0], g = channels >= 3 ? px[1] : px[0],
                                        bl = channels >= 3 ? px[2] : px[0];
                    const unsigned char al = channels == 4 ? px[3] : channels == 2 ? px[1] : 255;
                    sum[0] += r; sum[1] += g; sum[2] += bl; sum[3] += al;
                }
            }
            for (int k = 0; k < 4; ++k) {
                out[(size_t(oy) * kIconSize + ox) * 4 + k] = (unsigned char)(n ? sum[k] / n : 0);
            }
        }
    }
    return true;
}

/// The notice to draw now and its age in seconds; finished ones are dropped. Present thread with
/// the ImGui context: the picture's texture is made here the first time.
Notice* Current(float& age) {
    std::scoped_lock lock{mutex};
    const auto now = std::chrono::steady_clock::now();
    while (!notices.empty()) {
        Notice& n = notices.front();
        if (n.start == std::chrono::steady_clock::time_point{}) {
            n.start = now;
        }
        age = std::chrono::duration<float>(now - n.start).count();
        if (age < kSeconds) {
            if (!n.texture && !n.rgba.empty()) {
                auto texture = std::make_unique<ImTextureData>();
                texture->Create(ImTextureFormat_RGBA32, kIconSize, kIconSize);
                std::memcpy(texture->GetPixels(), n.rgba.data(), n.rgba.size());
                texture->UsedRect = {0, 0, (unsigned short)kIconSize, (unsigned short)kIconSize};
                ImGui::RegisterUserTexture(texture.get());
                n.texture = texture.get();
                textures.push_back(std::move(texture));
            }
            return &n;
        }
        notices.pop_front();
    }
    pending = false;
    return nullptr;
}

ImVec4 GradeColor(char grade) {
    switch (grade) {
    case 'P': return ImVec4(0.72f, 0.86f, 1.00f, 1.0f);
    case 'G': return ImVec4(0.96f, 0.78f, 0.30f, 1.0f);
    case 'S': return ImVec4(0.78f, 0.81f, 0.86f, 1.0f);
    case 'B': return ImVec4(0.86f, 0.55f, 0.28f, 1.0f);
    default: return ImVec4(0.85f, 0.72f, 0.45f, 1.0f);
    }
}

const char* GradeName(char grade) {
    switch (grade) {
    case 'P': return "Platinum";
    case 'G': return "Gold";
    case 'S': return "Silver";
    case 'B': return "Bronze";
    default: return nullptr;
    }
}

} // namespace

bool ToastVisible() {
    return pending.load(std::memory_order_relaxed);
}

void DrawToasts(float scale, ImFont* title_font, ImFont* text_font) {
    float age = 0.0f;
    Notice* n = Current(age);
    if (!n) {
        return;
    }
    const float in = std::min(1.0f, age / kFade);
    const float alpha = std::min(in, std::clamp((kSeconds - age) / kFade, 0.0f, 1.0f));
    const float s = scale;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float width = 470.0f * s, icon = 84.0f * s, pad = 14.0f * s, margin = 22.0f * s;
    const float under_fps = UcSettings::Get().show_fps ? 40.0f * s : 0.0f;
    const float slide = (1.0f - in) * 60.0f * s;
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - margin + slide,
                                   viewport->WorkPos.y + margin + under_fps),
                            ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(width, 0.0f));
    const ImVec4 color = GradeColor(n->grade);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.5f * s);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.10f, 0.08f, 0.06f, 0.92f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(color.x, color.y, color.z, 0.7f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.92f, 0.86f, 1.0f));
    ImGui::Begin("##achievement", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImU32 c = ImGui::GetColorU32(color);
    if (n->texture) {
        dl->AddImageRounded(ImTextureRef(n->texture->GetTexRef()), p, ImVec2(p.x + icon, p.y + icon),
                            ImVec2(0, 0), ImVec2(1, 1), ImGui::GetColorU32(ImVec4(1, 1, 1, 1)), 8.0f * s);
    } else {
        // No picture: a cup in the grade's colour.
        dl->AddRectFilled(p, ImVec2(p.x + icon, p.y + icon),
                          ImGui::GetColorU32(ImVec4(0.18f, 0.15f, 0.12f, 1.0f)), 8.0f * s);
        const float w = icon * 0.5f, x = p.x + icon * 0.25f, top = p.y + icon * 0.2f;
        dl->AddRectFilled(ImVec2(x + w * 0.15f, top), ImVec2(x + w * 0.85f, top + w * 0.55f), c,
                          w * 0.3f, ImDrawFlags_RoundCornersBottom);
        dl->AddRectFilled(ImVec2(x + w * 0.44f, top + w * 0.55f), ImVec2(x + w * 0.56f, top + w * 0.85f), c);
        dl->AddRectFilled(ImVec2(x + w * 0.22f, top + w * 0.85f), ImVec2(x + w * 0.78f, top + w), c, 2.0f * s);
    }
    dl->AddRect(p, ImVec2(p.x + icon, p.y + icon), c, 8.0f * s, 0, 2.0f * s);
    ImGui::Dummy(ImVec2(icon, icon));
    ImGui::SameLine(0.0f, 14.0f * s);
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width - icon - pad * 2.0f - 14.0f * s);
    const float base = ImGui::GetStyle().FontSizeBase;
    ImGui::PushFont(title_font, base * 0.9f);
    std::string header = "ACHIEVEMENT UNLOCKED";
    if (const char* grade = GradeName(n->grade)) {
        header += std::string("  -  ") + grade;
    }
    ImGui::TextColored(color, "%s", header.c_str());
    ImGui::PopFont();
    ImGui::PushFont(title_font, base * 1.35f);
    ImGui::TextUnformatted(n->name.c_str());
    ImGui::PopFont();
    if (!n->detail.empty()) {
        ImGui::PushFont(text_font, base * 0.9f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.78f, 0.74f, 0.66f, 1.0f));
        ImGui::TextUnformatted(n->detail.c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    ImGui::End();
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(4);
}

} // namespace UcExtras

/// src/runtime_achievements.c: a trophy was unlocked (any thread). Dropped while
/// achievement_toasts is off.
extern "C" void ucgpu_achievement_notice(const char* name, const char* detail, int grade,
                                         const void* png, uint64_t png_size) {
    using namespace UcExtras;
    if (!Get().achievement_toasts.load(std::memory_order_relaxed)) {
        return;
    }
    Notice n;
    n.name = name ? name : "";
    n.detail = detail ? detail : "";
    n.grade = char(grade);
    if (png && png_size) {
        if (!DecodePng(static_cast<const unsigned char*>(png), size_t(png_size), n.rgba)) {
            n.rgba.clear();
        }
    }
    std::scoped_lock lock{mutex};
    if (notices.size() < kMaxQueued) {
        notices.push_back(std::move(n));
        pending = true;
    }
}
