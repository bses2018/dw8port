// SPDX-License-Identifier: GPL-2.0-or-later
// The launcher in the look of Dynasty Warriors 8's own menus, as the port's in-game menu
// (gpu/shim/ucport_menu_dw8.inc): an engraved bronze disc with a glowing blade edge, silver serif
// capitals, dark steel cells and the game's orange cell for the selection. Included by
// dw8_launcher.cpp inside its namespace. No game file is used: the bronze is painted here, and the
// serif is Times New Roman from the player's Windows (Barlow Condensed without it).

namespace Look {
constexpr ImU32 Silver = IM_COL32(206, 203, 196, 255);
constexpr ImU32 SilverDim = IM_COL32(152, 148, 141, 255);
constexpr ImU32 Field = IM_COL32(9, 7, 7, 255);
constexpr ImU32 Cell = IM_COL32(38, 34, 32, 236);
constexpr ImU32 CellTop = IM_COL32(78, 72, 66, 255);
constexpr ImU32 CellLow = IM_COL32(18, 16, 15, 255);
constexpr ImU32 CellHover = IM_COL32(74, 54, 42, 240);
constexpr ImU32 HotTop = IM_COL32(255, 202, 142, 255); // the game's selected cell
constexpr ImU32 HotLow = IM_COL32(244, 148, 84, 255);
constexpr ImU32 HotInk = IM_COL32(62, 24, 8, 255);
constexpr ImU32 HotValue = IM_COL32(158, 38, 10, 255);
constexpr ImU32 Amber = IM_COL32(250, 165, 60, 255);
constexpr ImU32 Line = IM_COL32(206, 122, 52, 255);

constexpr float DiscEdge = 304.0f, DiscBulge = 34.0f, DiscBand = 54.0f; // the blade edge, at scale 1

ImFont* serif = nullptr;  // Times New Roman Bold, else Barlow Condensed Bold
float glow_y = 0.0f;      // where the blade glows: beside the selected page

// Rows of settings: the one under the mouse is the orange cell. Its help goes to the box at the
// page's foot on pages that have one, else it stands under the name.
struct RowState {
    bool help_box = false, flat_cards = false;
    bool in_row = false;            // the next control belongs to a row: right-aligned
    bool plain = false;             // a table's row: steel only, never the orange cell
    bool hot = false, enabled = true;
    float top = -1.0f;              // the row being laid out
    ImGuiID id = 0;
    ImGuiID hovered = 0, hovered_next = 0;
    std::string label, help;        // of the row being laid out
    std::string box_label, box_help;
} rows;
} // namespace Look

using u32 = std::uint32_t;

ImU32 Fade(ImU32 color, float alpha) {
    const u32 a = u32(float((color >> IM_COL32_A_SHIFT) & 0xff) * alpha);
    return (color & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
}

ImU32 Blend(ImU32 a, ImU32 b, float t) {
    return ImGui::ColorConvertFloat4ToU32(ImLerp(ImGui::ColorConvertU32ToFloat4(a), ImGui::ColorConvertU32ToFloat4(b), std::clamp(t, 0.0f, 1.0f)));
}

// ---- The engraved bronze ---------------------------------------------------------------------

float BronzeGrain(int x, int y, u32 seed) {
    u32 h = u32(x) * 374761393u + u32(y) * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return float((h ^ (h >> 16)) & 0xffff) / 65535.0f;
}

float BronzeNoise(float x, float y, u32 seed) {
    const int ix = int(std::floor(x)), iy = int(std::floor(y));
    float fx = x - float(ix), fy = y - float(iy);
    fx = fx * fx * (3.0f - 2.0f * fx);
    fy = fy * fy * (3.0f - 2.0f * fy);
    const float a = BronzeGrain(ix, iy, seed), b = BronzeGrain(ix + 1, iy, seed);
    const float c = BronzeGrain(ix, iy + 1, seed), d = BronzeGrain(ix + 1, iy + 1, seed);
    return a + (b - a) * fx + (c - a + (a - b - c + d) * fx) * fy;
}

// How deep the engraving is at a point of the band (0..1): a vine down the middle with a scroll
// at every bend, turned the other way each time.
float BronzeCut(float x, float y) {
    constexpr float Pitch = 170.0f, Middle = 62.0f, Swing = 26.0f;
    float cut = 0.0f;
    const auto stroke = [&cut](float distance, float width) {
        cut = std::max(cut, std::clamp(1.0f - (distance - width) / 1.3f, 0.0f, 1.0f));
    };
    const float bend = y * 3.14159265f / Pitch;
    const float slope = Swing * 3.14159265f / Pitch * std::cos(bend);
    stroke(std::fabs(x - Middle - Swing * std::sin(bend)) / std::sqrt(1.0f + slope * slope), 0.8f);
    const int near_ = int(std::floor(y / Pitch));
    for (int i = near_ - 1; i <= near_ + 1; ++i) {
        const float side = (i & 1) ? 1.0f : -1.0f;
        const float dx = (x - (Middle + side * 22.0f)) * side, dy = y - (float(i) + 0.5f) * Pitch;
        const float r = std::sqrt(dx * dx + dy * dy);
        if (r < 46.0f && r > 3.0f) {
            const float turn = std::atan2(dy, dx) / 6.2831853f;
            const float arm = r / 12.5f - turn;
            stroke(std::fabs(arm - std::round(arm)) * 12.5f, 0.7f * (1.15f - r / 60.0f));
        }
    }
    stroke(std::fabs(x - 5.0f), 0.6f); // a line along each edge
    stroke(std::fabs(x - 119.0f), 0.6f);
    return cut;
}

constexpr float BronzeUnits = 128.0f, BronzeLength = 2380.0f; // fourteen bends: an even number, so it repeats

/// The band's texture at the size it is drawn, so its fine lines stay clean. Repeats down the band.
ImTextureData* Bronze(int width) {
    static ImTextureData* texture = nullptr;
    if (texture) {
        return texture;
    }
    const int w = std::clamp(width, 32, 256);
    const float unit = BronzeUnits / float(w);
    const int h = int(std::round(BronzeLength / unit)), samples = unit > 1.2f ? 2 : 1;
    texture = IM_NEW(ImTextureData)(); // for the session
    texture->Create(ImTextureFormat_RGBA32, w, h);
    auto* out = static_cast<unsigned char*>(texture->GetPixels());
    const auto wear = [](float fx, float fy, float& patina, float& scratch) {
        patina = BronzeNoise(fx / 34.0f, fy / 46.0f, 3) * 0.6f + BronzeNoise(fx / 11.0f, fy / 13.0f, 5) * 0.4f;
        scratch = BronzeNoise((fx + fy * 0.35f) / 1.6f, (fy - fx * 0.35f) / 60.0f, 9);
    };
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float sum[3] = {};
            for (int s = 0; s < samples * samples; ++s) {
                const float fx = (float(x) + (float(s % samples) + 0.5f) / float(samples)) * unit;
                const float fy = (float(y) + (float(s / samples) + 0.5f) / float(samples)) * unit;
                float patina, scratch;
                wear(fx, fy, patina, scratch);
                if (const float join = (fy - (BronzeLength - 160.0f)) / 160.0f; join > 0.0f) { // the end meets the start
                    float p2, s2;
                    wear(fx, fy - BronzeLength, p2, s2);
                    patina += (p2 - patina) * join;
                    scratch += (s2 - scratch) * join;
                }
                float k = 0.52f + 0.55f * patina + 0.16f * (BronzeGrain(x, y, 7) - 0.5f);
                k += std::clamp(scratch - 0.86f, 0.0f, 1.0f) * 1.6f;
                // Lit from the upper left: the cut's near side dark, its far side bright.
                const float cut = BronzeCut(fx, fy);
                const float relief = BronzeCut(fx + 1.6f, fy + 1.6f) - BronzeCut(fx - 1.6f, fy - 1.6f);
                const float rgb[3] = {112.0f, 70.0f, 48.0f}, bright[3] = {214.0f, 140.0f, 92.0f};
                for (int c = 0; c < 3; ++c) {
                    float v = rgb[c] * k * (1.0f - 0.45f * cut);
                    v += (bright[c] - v) * std::clamp(-relief, 0.0f, 1.0f) * 0.62f;
                    v *= 1.0f - 0.55f * std::clamp(relief, 0.0f, 1.0f);
                    sum[c] += v;
                }
            }
            for (int c = 0; c < 3; ++c) {
                out[(y * w + x) * 4 + c] = (unsigned char)std::clamp(sum[c] / float(samples * samples), 0.0f, 255.0f);
            }
            out[(y * w + x) * 4 + 3] = 255;
        }
    }
    texture->UsedRect = {0, 0, (unsigned short)w, (unsigned short)h};
    ImGui::RegisterUserTexture(texture);
    return texture;
}

// ---- Shapes ------------------------------------------------------------------------------------

/// A quad with a colour per corner (a, b, c, d clockwise from the top left).
void ShadedQuad(ImDrawList* dl, ImVec2 a, ImVec2 b, ImVec2 c, ImVec2 d, ImU32 ca, ImU32 cb, ImU32 cc, ImU32 cd) {
    const ImVec2 uv = ImGui::GetDrawListSharedData()->TexUvWhitePixel;
    dl->PrimReserve(6, 4);
    const auto i = ImDrawIdx(dl->_VtxCurrentIdx);
    for (const int n : {0, 1, 2, 0, 2, 3}) {
        dl->PrimWriteIdx(ImDrawIdx(i + n));
    }
    dl->PrimWriteVtx(a, uv, ca);
    dl->PrimWriteVtx(b, uv, cb);
    dl->PrimWriteVtx(c, uv, cc);
    dl->PrimWriteVtx(d, uv, cd);
}

/// The disc's edge at a height of the window: furthest right at the middle.
float EdgeX(float y, float height) {
    const float t = 2.0f * y / height - 1.0f;
    return S(Look::DiscEdge) - S(Look::DiscBulge) * t * t;
}

/// The disc at the window's left: dark steel with turned rings, the bronze band, and the blade edge
/// that glows hottest beside the selected page.
void DrawDisc(ImDrawList* dl, ImVec2 o, float height, float glow_y) {
    constexpr int Steps = 72;
    const float s = g.scale, band = S(Look::DiscBand);
    const auto at = [&](float y) { return o.x + EdgeX(y, height); };
    for (int i = 0; i < Steps; ++i) {
        const float y0 = std::floor(height * float(i) / Steps), y1 = std::floor(height * float(i + 1) / Steps);
        const float x0 = at(y0) - band, x1 = at(y1) - band, shade = 34.0f * s;
        const ImU32 steel = IM_COL32(24, 18, 15, 255), deep = IM_COL32(17, 13, 11, 255), dark = IM_COL32(4, 3, 3, 255);
        ShadedQuad(dl, ImVec2(o.x, o.y + y0), ImVec2(x0 - shade, o.y + y0), ImVec2(x1 - shade, o.y + y1), ImVec2(o.x, o.y + y1), steel, deep, deep, steel);
        ShadedQuad(dl, ImVec2(x0 - shade, o.y + y0), ImVec2(x0, o.y + y0), ImVec2(x1, o.y + y1), ImVec2(x1 - shade, o.y + y1), deep, dark, dark, deep);
    }
    for (int k = 1; k < 12; ++k) { // the rings
        const float in = band + (10.0f + 24.0f * float(k)) * s;
        for (int i = 0; i <= Steps; ++i) {
            const float y = height * float(i) / Steps;
            dl->PathLineTo(ImVec2(at(y) - in, o.y + y));
        }
        dl->PathStroke(IM_COL32(150, 104, 74, k % 3 == 0 ? 34 : 15), 0, std::max(1.0f, s));
    }
    // The bronze, tile by tile.
    ImTextureData* bronze = Bronze(int(std::round(band)));
    const float tile = BronzeLength * band / BronzeUnits;
    dl->PushTexture(bronze->GetTexRef());
    for (float y0 = 0.0f; y0 < height;) {
        const float next_tile = (std::floor(y0 / tile + 0.0001f) + 1.0f) * tile;
        const float y1 = std::min({y0 + height / Steps, next_tile, height});
        const float v0 = y0 / tile - std::floor(y0 / tile + 0.0001f), v1 = v0 + (y1 - y0) / tile;
        const float x0 = at(y0), x1 = at(y1), d = ((y0 + y1) * 0.5f - glow_y) / (200.0f * s);
        const ImU32 lit = Blend(IM_COL32(150, 138, 130, 255), IM_COL32(255, 236, 214, 255), std::exp(-d * d));
        dl->PrimReserve(6, 4);
        dl->PrimQuadUV(ImVec2(x0 - band, o.y + y0), ImVec2(x0, o.y + y0), ImVec2(x1, o.y + y1), ImVec2(x1 - band, o.y + y1),
                       ImVec2(0, v0), ImVec2(1, v0), ImVec2(1, v1), ImVec2(0, v1), lit);
        y0 = y1;
    }
    dl->PopTexture();
    // The edge, across: ember, hot metal, white, hot metal, and its light on the black field.
    for (int i = 0; i < Steps; ++i) {
        const float y0 = std::floor(height * float(i) / Steps), y1 = std::floor(height * float(i + 1) / Steps);
        const float x0 = at(y0), x1 = at(y1);
        const auto heat = [&](float y) {
            const float d = (y - glow_y) / (120.0f * s);
            return 0.30f + 0.70f * std::exp(-d * d);
        };
        const float h0 = heat(y0), h1 = heat(y1);
        struct Stop {
            float x;
            ImU32 cold, hot;
        };
        const Stop stops[] = {{-12.0f, IM_COL32(120, 30, 8, 0), IM_COL32(255, 80, 20, 0)},
                              {-5.0f, IM_COL32(142, 44, 16, 200), IM_COL32(255, 122, 44, 235)},
                              {-1.5f, IM_COL32(196, 116, 74, 255), IM_COL32(255, 240, 214, 255)},
                              {2.0f, IM_COL32(176, 118, 92, 255), IM_COL32(255, 252, 240, 255)},
                              {5.0f, IM_COL32(120, 52, 22, 170), IM_COL32(255, 138, 48, 210)},
                              {15.0f, IM_COL32(90, 26, 6, 40), IM_COL32(236, 92, 22, 84)},
                              {90.0f, IM_COL32(60, 16, 4, 0), IM_COL32(180, 60, 12, 0)}};
        for (size_t k = 0; k + 1 < std::size(stops); ++k) {
            const Stop &l = stops[k], &r = stops[k + 1];
            ShadedQuad(dl, ImVec2(x0 + l.x * s, o.y + y0), ImVec2(x0 + r.x * s, o.y + y0), ImVec2(x1 + r.x * s, o.y + y1), ImVec2(x1 + l.x * s, o.y + y1),
                       Blend(l.cold, l.hot, h0), Blend(r.cold, r.hot, h0), Blend(r.cold, r.hot, h1), Blend(l.cold, l.hot, h1));
        }
    }
    const ImVec2 spark(at(glow_y), o.y + glow_y);
    for (int i = 9; i >= 1; --i) {
        dl->AddCircleFilled(spark, float(i) * 2.7f * s, IM_COL32(255, 226, 170, 11 + (9 - i) * 5), 32);
    }
}

/// A thin line that starts bright and fades out to the right.
void FadeLine(ImDrawList* dl, float x0, float x1, float y, ImU32 color) {
    const float h = std::max(1.0f, std::round(S(1.3f)));
    y = std::floor(y);
    dl->AddRectFilledMultiColor(ImVec2(x0, y), ImVec2(x1, y + h), color, Fade(color, 0.0f), Fade(color, 0.0f), color);
}

/// The game's cells: dark steel, or the orange one of the selection.
void MenuCell(ImDrawList* dl, ImVec2 a, ImVec2 b, bool selected, bool hovered, float alpha = 1.0f) {
    const float t = std::max(1.0f, std::round(S(1.3f)));
    if (selected) {
        dl->AddRectFilledMultiColor(a, b, Fade(Look::HotTop, alpha), Fade(Look::HotTop, alpha), Fade(Look::HotLow, alpha), Fade(Look::HotLow, alpha));
        dl->AddRectFilled(a, ImVec2(b.x, a.y + t), Fade(IM_COL32(255, 236, 208, 255), alpha));
        dl->AddRectFilled(ImVec2(a.x, b.y - t), b, Fade(IM_COL32(190, 90, 36, 255), alpha));
    } else {
        dl->AddRectFilled(a, b, Fade(hovered ? Look::CellHover : Look::Cell, alpha));
        dl->AddRectFilled(a, ImVec2(b.x, a.y + t), Fade(Look::CellTop, 0.8f * alpha));
        dl->AddRectFilled(ImVec2(a.x, b.y - t), b, Fade(Look::CellLow, alpha));
    }
}

void Outline(ImDrawList* dl, ImFont* font, float size, ImVec2 p, ImU32 color, const char* text, float r) {
    for (int i = 0; i < 8; ++i) {
        const float a = float(i) * 0.785398f;
        dl->AddText(font, size, ImVec2(p.x + std::cos(a) * r, p.y + std::sin(a) * r), color, text);
    }
}

enum class Letters { Silver, Hot, Ink };

/// The game's lettering: serif small caps, in silver, glowing, or dark on the orange cell. `size`
/// is in pixels. Returns the width; draws when dl.
float SmallCaps(ImDrawList* dl, float size, ImVec2 pos, const char* text, Letters kind = Letters::Silver, float alpha = 1.0f) {
    ImFont* font = Look::serif ? Look::serif : g.font_bold;
    const float s = g.scale, small_size = size * 0.79f;
    const float drop = font->GetFontBaked(size)->Ascent - font->GetFontBaked(small_size)->Ascent;
    // Two passes: the outlines first, so no letter's outline covers its neighbour.
    float x = 0.0f;
    for (int pass = dl && kind != Letters::Ink ? 0 : 1; pass < 2; ++pass) {
        bool first = true;
        x = 0.0f;
        for (const char* c = text; *c; ++c) {
            const char glyph[2] = {char(std::toupper(static_cast<unsigned char>(*c))), 0};
            const bool large = first || !std::islower(static_cast<unsigned char>(*c));  // "DLC" stays large
            const float px = large ? size : small_size;
            first = *c == ' ' || *c == '-' || (first && !std::isalnum(static_cast<unsigned char>(*c)));
            if (dl && *c != ' ') {
                const ImVec2 p(pos.x + x, pos.y + (large ? 0.0f : drop));
                if (pass == 0) {
                    if (kind == Letters::Hot) {
                        Outline(dl, font, px, p, Fade(IM_COL32(255, 96, 20, 34), alpha), glyph, 4.0f * s);
                        Outline(dl, font, px, p, Fade(IM_COL32(255, 110, 24, 70), alpha), glyph, 2.1f * s);
                    }
                    Outline(dl, font, px, p, Fade(kind == Letters::Hot ? IM_COL32(120, 34, 4, 220) : IM_COL32(0, 0, 0, 210), alpha), glyph,
                            std::max(1.0f, 1.2f * s));
                } else if (kind == Letters::Ink) {
                    dl->AddText(font, px, p, Fade(Look::HotInk, alpha), glyph);
                } else {
                    const int from = dl->VtxBuffer.Size;
                    dl->AddText(font, px, p, Fade(IM_COL32_WHITE, alpha), glyph);
                    const bool hot = kind == Letters::Hot;
                    ImGui::ShadeVertsLinearColorGradientKeepAlpha(
                        dl, from, dl->VtxBuffer.Size, ImVec2(0.0f, pos.y + size * 0.22f), ImVec2(0.0f, pos.y + size * 0.84f),
                        hot ? IM_COL32(255, 250, 228, 255) : IM_COL32(244, 242, 236, 255),
                        hot ? IM_COL32(255, 178, 88, 255) : IM_COL32(140, 136, 130, 255));
                }
            }
            x += font->CalcTextSizeA(px, FLT_MAX, 0.0f, glyph).x + 0.6f * s;
        }
    }
    return x;
}

/// Small caps in the middle of a box, smaller when they do not fit.
void SmallCapsIn(ImDrawList* dl, float size, ImVec2 a, ImVec2 b, const char* text, Letters kind, float alpha = 1.0f) {
    float w = SmallCaps(nullptr, size, ImVec2(), text);
    const float room = b.x - a.x - S(12);
    if (w > room && room > 0) {
        size *= room / w;
        w = SmallCaps(nullptr, size, ImVec2(), text);
    }
    SmallCaps(dl, size, ImVec2(std::floor((a.x + b.x - w) * 0.5f), std::floor((a.y + b.y) * 0.5f - size * 0.56f)), text, kind, alpha);
}

/// Small caps as a line of the page. `size` at scale 1.
void SmallCapsLine(const char* text, float size, Letters kind = Letters::Silver) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = SmallCaps(ImGui::GetWindowDrawList(), S(size), p, text, kind);
    ImGui::Dummy(ImVec2(w, S(size * 1.12f)));
}

/// The game's check box.
void CheckBox(ImDrawList* dl, ImVec2 p, float size, bool on, bool selected, float alpha) {
    const float s = g.scale;
    const ImVec2 b(p.x + size, p.y + size);
    dl->AddRectFilled(p, b, Fade(selected ? IM_COL32(232, 164, 112, 255) : IM_COL32(24, 21, 19, 255), alpha), 3.0f * s);
    dl->AddRect(p, b, Fade(selected ? IM_COL32(140, 78, 40, 255) : IM_COL32(112, 104, 94, 255), alpha), 3.0f * s, 0, 1.4f * s);
    if (on) {
        const ImVec2 line[3] = {ImVec2(p.x + size * 0.18f, p.y + size * 0.50f), ImVec2(p.x + size * 0.42f, p.y + size * 0.80f),
                                ImVec2(p.x + size * 0.92f, p.y + size * 0.06f)};
        dl->AddPolyline(line, 3, Fade(selected ? Look::HotValue : Look::Amber, alpha), 0, 3.6f * s);
    }
}

/// `text`, cut short with dots where it is wider than `room` (pixels, the current font).
std::string Fitted(const std::string& text, float room) {
    if (ImGui::CalcTextSize(text.c_str()).x <= room) {
        return text;
    }
    std::string cut = text;
    while (!cut.empty() && ImGui::CalcTextSize((cut + "...").c_str()).x > room) {
        do {
            cut.pop_back();
        } while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80);
        if (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0xC0) {
            cut.pop_back();
        }
    }
    return cut + "...";
}

// ---- The window ----------------------------------------------------------------------------------

#ifdef DW8_LOOK_TEST
std::map<std::string, ImRect> g_spots;  // where the controls are, for the click test
void Spot(const std::string& name) { g_spots[name] = ImGui::GetCurrentContext()->LastItemData.Rect; }
#else
inline void Spot(const std::string&) {}
#endif

/// Behind the pages: black, with the game's artwork from the player's own dump at the top right
/// (never shipped with the port), or the glow of embers without it.
void DrawBackdrop(ImDrawList* d, ImVec2 o, ImVec2 size, bool play_page) {
    d->AddRectFilled(o, ImVec2(o.x + size.x, o.y + size.y), Look::Field);
    Texture art;
    if (!g.game_dir.empty()) art = LoadTexture(g.game_dir / L"sce_sys" / L"pic1.png");
    const float x0 = o.x + S(Look::DiscEdge) - S(Look::DiscBulge);
    const float w = o.x + size.x - x0;
    if (art.srv) {
        const float shift = w * 0.20f, iw = w * 1.02f, ih = iw * float(art.height) / float(art.width);
        const float up = ih * 0.03f, show = std::min(ih - up, size.y);
        const float strength = play_page ? 1.0f : 0.40f;
        const ImVec2 a(x0 + shift, o.y), b(o.x + size.x, o.y + show);
        const float u1 = (w - shift) / iw;
        d->AddImage(Tex(art), a, b, ImVec2(0, up / ih), ImVec2(u1, (up + show) / ih), C(255, 255, 255, int(255 * strength)));
        const ImU32 none = Fade(Look::Field, 0.0f), full = Look::Field;
        d->AddRectFilledMultiColor(a, ImVec2(a.x + w * 0.32f, b.y), full, none, none, full);
        d->AddRectFilledMultiColor(ImVec2(a.x, a.y + show * 0.30f), ImVec2(b.x, b.y + 1), none, none, full, full);
    } else {
        d->AddRectFilledMultiColor(ImVec2(x0, o.y), ImVec2(o.x + size.x, o.y + S(320)), C(70, 24, 8, 60), C(120, 44, 12, 150), C(60, 20, 6, 0), C(40, 14, 6, 0));
    }
}

/// The line and dark field of the game's help box. Draws behind the item laid out next.
void FieldBox(ImDrawList* d, ImVec2 a, ImVec2 b, ImU32 line = Look::Line, int alpha = 226) {
    d->AddRectFilled(a, b, C(20, 17, 15, alpha));
    d->AddRectFilled(a, ImVec2(a.x + std::max(1.0f, S(2)), b.y), line);
}
