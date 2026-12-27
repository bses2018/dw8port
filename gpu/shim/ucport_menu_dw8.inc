// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port: the port's menu (F10, Insert, L3+R3) and the start-up banner, in the look of Dynasty
// Warriors 8's own menus: an engraved bronze disc with a glowing blade edge beside the live game,
// silver serif capitals, and the game's orange cell for the selection. Included by
// ucport_overlay.cpp inside its namespace, and by tools/menu_view.cpp, which draws the pages to
// pictures without the game. No game file is used: the bronze is painted here, and the serif is
// Times New Roman from the player's Windows (Barlow Condensed without it).

ImFont* font_serif = nullptr; // Times New Roman Bold, else font_bold

namespace Look {
constexpr ImU32 Silver = IM_COL32(206, 203, 196, 255);
constexpr ImU32 SilverDim = IM_COL32(152, 148, 141, 255);
constexpr ImU32 Panel = IM_COL32(9, 7, 7, 244);
constexpr ImU32 Cell = IM_COL32(38, 34, 32, 232);
constexpr ImU32 CellTop = IM_COL32(78, 72, 66, 255);
constexpr ImU32 CellLow = IM_COL32(18, 16, 15, 255);
constexpr ImU32 CellHover = IM_COL32(74, 54, 42, 235);
constexpr ImU32 HotTop = IM_COL32(255, 202, 142, 255); // the game's selected cell
constexpr ImU32 HotLow = IM_COL32(244, 148, 84, 255);
constexpr ImU32 HotInk = IM_COL32(62, 24, 8, 255);
constexpr ImU32 HotValue = IM_COL32(158, 38, 10, 255);
constexpr ImU32 Amber = IM_COL32(250, 165, 60, 255);
constexpr ImU32 Line = IM_COL32(206, 122, 52, 255);
} // namespace Look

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

ImTextureData* Bronze() {
    static ImTextureData* texture = nullptr;
    if (texture) {
        return texture;
    }
    constexpr int W = 128, H = 1870; // eleven bends: the screen's height at the band's scale
    texture = IM_NEW(ImTextureData)(); // for the session
    texture->Create(ImTextureFormat_RGBA32, W, H);
    auto* out = static_cast<unsigned char*>(texture->GetPixels());
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const float fx = float(x), fy = float(y);
            const float patina = BronzeNoise(fx / 34.0f, fy / 46.0f, 3) * 0.6f + BronzeNoise(fx / 11.0f, fy / 13.0f, 5) * 0.4f;
            const float scratch = BronzeNoise((fx + fy * 0.35f) / 1.6f, (fy - fx * 0.35f) / 60.0f, 9);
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
                out[(y * W + x) * 4 + c] = (unsigned char)std::clamp(v, 0.0f, 255.0f);
            }
            out[(y * W + x) * 4 + 3] = 255;
        }
    }
    texture->UsedRect = {0, 0, (unsigned short)W, (unsigned short)H};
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

ImU32 Blend(ImU32 a, ImU32 b, float t) {
    return ImGui::ColorConvertFloat4ToU32(ImLerp(ImGui::ColorConvertU32ToFloat4(a), ImGui::ColorConvertU32ToFloat4(b), std::clamp(t, 0.0f, 1.0f)));
}

/// The disc's edge: furthest right at the middle of the screen, as on the game's main menu.
float EdgeX(float y, float height, float middle, float bulge) {
    const float t = 2.0f * y / height - 1.0f;
    return middle - bulge * t * t;
}

/// The panel: shadow, bronze band, blade edge glowing hottest beside the selection, black field.
void DrawPanel(ImDrawList* dl, float edge, float bulge, float band, float right, float height, float glow_y, float s) {
    constexpr int Steps = 72;
    ImTextureData* bronze = Bronze();
    const float v_scale = 128.0f / band / float(bronze->Height);
    const auto at = [&](float y) { return EdgeX(y, height, edge, bulge); };
    const ImU32 clear = IM_COL32(0, 0, 0, 0);
    for (int i = 0; i < Steps; ++i) {
        const float y0 = std::floor(height * float(i) / Steps), y1 = std::floor(height * float(i + 1) / Steps);
        const float x0 = at(y0), x1 = at(y1);
        const float shade = 44.0f * s;
        ShadedQuad(dl, ImVec2(x0 - band - shade, y0), ImVec2(x0 - band, y0), ImVec2(x1 - band, y1), ImVec2(x1 - band - shade, y1),
                   clear, IM_COL32(0, 0, 0, 170), IM_COL32(0, 0, 0, 170), clear);
        ShadedQuad(dl, ImVec2(x0, y0), ImVec2(right, y0), ImVec2(right, y1), ImVec2(x1, y1), Look::Panel, Look::Panel, Look::Panel, Look::Panel);
    }
    dl->PushTexture(bronze->GetTexRef());
    for (int i = 0; i < Steps; ++i) {
        const float y0 = std::floor(height * float(i) / Steps), y1 = std::floor(height * float(i + 1) / Steps);
        const float x0 = at(y0), x1 = at(y1);
        const auto lit = [&](float y) {
            const float d = (y - glow_y) / (250.0f * s);
            return Blend(IM_COL32(150, 138, 130, 255), IM_COL32(255, 236, 214, 255), std::exp(-d * d));
        };
        dl->PrimReserve(6, 4);
        dl->PrimQuadUV(ImVec2(x0 - band, y0), ImVec2(x0, y0), ImVec2(x1, y1), ImVec2(x1 - band, y1), ImVec2(0, y0 * v_scale),
                       ImVec2(1, y0 * v_scale), ImVec2(1, y1 * v_scale), ImVec2(0, y1 * v_scale), lit((y0 + y1) * 0.5f));
    }
    dl->PopTexture();
    // The edge, across: ember, hot metal, white, hot metal, and its light on the black field.
    for (int i = 0; i < Steps; ++i) {
        const float y0 = std::floor(height * float(i) / Steps), y1 = std::floor(height * float(i + 1) / Steps);
        const float x0 = at(y0), x1 = at(y1);
        const auto heat = [&](float y) {
            const float d = (y - glow_y) / (150.0f * s);
            return 0.30f + 0.70f * std::exp(-d * d);
        };
        const float h0 = heat(y0), h1 = heat(y1);
        struct Stop {
            float x;
            ImU32 cold, hot;
        };
        const Stop stops[] = {{-16.0f, IM_COL32(120, 30, 8, 0), IM_COL32(255, 80, 20, 0)},
                              {-7.0f, IM_COL32(142, 44, 16, 200), IM_COL32(255, 122, 44, 235)},
                              {-2.0f, IM_COL32(196, 116, 74, 255), IM_COL32(255, 240, 214, 255)},
                              {3.0f, IM_COL32(176, 118, 92, 255), IM_COL32(255, 252, 240, 255)},
                              {7.0f, IM_COL32(120, 52, 22, 170), IM_COL32(255, 138, 48, 210)},
                              {20.0f, IM_COL32(90, 26, 6, 40), IM_COL32(236, 92, 22, 84)},
                              {120.0f, IM_COL32(60, 16, 4, 0), IM_COL32(180, 60, 12, 0)}};
        for (size_t k = 0; k + 1 < std::size(stops); ++k) {
            const Stop &l = stops[k], &r = stops[k + 1];
            ShadedQuad(dl, ImVec2(x0 + l.x * s, y0), ImVec2(x0 + r.x * s, y0), ImVec2(x1 + r.x * s, y1), ImVec2(x1 + l.x * s, y1),
                       Blend(l.cold, l.hot, h0), Blend(r.cold, r.hot, h0), Blend(r.cold, r.hot, h1), Blend(l.cold, l.hot, h1));
        }
    }
    // The spark beside the selection.
    const ImVec2 spark(at(glow_y), glow_y);
    for (int i = 9; i >= 1; --i) {
        dl->AddCircleFilled(spark, float(i) * 3.4f * s, IM_COL32(255, 226, 170, 11 + (9 - i) * 5), 32);
    }
}

/// A thin line that starts bright and fades out to the right.
void FadeLine(ImDrawList* dl, float x0, float x1, float y, float s, ImU32 color) {
    const float h = std::max(1.0f, std::round(1.4f * s));
    y = std::floor(y);
    dl->AddRectFilledMultiColor(ImVec2(x0, y), ImVec2(x1, y + h), color, Fade(color, 0.0f), Fade(color, 0.0f), color);
}

/// The game's cells: dark steel, or the orange one of the selection.
void MenuCell(ImDrawList* dl, ImVec2 a, ImVec2 b, float s, bool selected, bool hovered) {
    const float t = std::max(1.0f, std::round(1.5f * s));
    if (selected) {
        dl->AddRectFilledMultiColor(a, b, Look::HotTop, Look::HotTop, Look::HotLow, Look::HotLow);
        dl->AddRectFilled(a, ImVec2(b.x, a.y + t), IM_COL32(255, 236, 208, 255));
        dl->AddRectFilled(ImVec2(a.x, b.y - t), b, IM_COL32(190, 90, 36, 255));
    } else {
        dl->AddRectFilled(a, b, hovered ? Look::CellHover : Look::Cell);
        dl->AddRectFilled(a, ImVec2(b.x, a.y + t), Fade(Look::CellTop, 0.8f));
        dl->AddRectFilled(ImVec2(a.x, b.y - t), b, Look::CellLow);
    }
}

void Outline(ImDrawList* dl, ImFont* font, float size, ImVec2 p, ImU32 color, const char* text, float r) {
    for (int i = 0; i < 8; ++i) {
        const float a = float(i) * 0.785398f;
        dl->AddText(font, size, ImVec2(p.x + std::cos(a) * r, p.y + std::sin(a) * r), color, text);
    }
}

/// The game's lettering: serif small caps, silver or glowing. Returns the width; draws when dl.
/// Without an outline when s is 0.
float SmallCaps(ImDrawList* dl, float size, ImVec2 pos, const char* text, bool hot, float s) {
    ImFont* font = font_serif ? font_serif : font_bold;
    const float small_size = size * 0.79f;
    const float drop = font->GetFontBaked(size)->Ascent - font->GetFontBaked(small_size)->Ascent;
    // Two passes: the outlines first, so no letter's outline covers its neighbour.
    float x = 0.0f;
    for (int pass = dl && s > 0.0f ? 0 : 1; pass < 2; ++pass) {
        bool first = true;
        x = 0.0f;
        for (const char* c = text; *c; ++c) {
            const char glyph[2] = {char(std::toupper(static_cast<unsigned char>(*c))), 0};
            const char *from = c, *to = c; // "HDR": a short word in capitals stays large
            while (from > text && std::isalpha(static_cast<unsigned char>(from[-1]))) --from;
            while (std::isalpha(static_cast<unsigned char>(*to))) ++to;
            const bool short_name = to - from <= 3 && std::all_of(from, to, [](char l) { return std::isupper(static_cast<unsigned char>(l)); });
            const bool large = first || short_name || !std::isalpha(static_cast<unsigned char>(*c));
            const float px = large ? size : small_size;
            first = *c == ' ' || *c == '-' || (first && !std::isalnum(static_cast<unsigned char>(*c)));
            if (dl && *c != ' ') {
                const ImVec2 p(pos.x + x, pos.y + (large ? 0.0f : drop));
                if (pass == 0) {
                    if (hot) {
                        Outline(dl, font, px, p, IM_COL32(255, 96, 20, 34), glyph, 4.5f * s);
                        Outline(dl, font, px, p, IM_COL32(255, 110, 24, 70), glyph, 2.4f * s);
                    }
                    Outline(dl, font, px, p, hot ? IM_COL32(120, 34, 4, 220) : IM_COL32(0, 0, 0, 210), glyph, std::max(1.0f, 1.3f * s));
                } else {
                    const int from = dl->VtxBuffer.Size;
                    dl->AddText(font, px, p, IM_COL32_WHITE, glyph);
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

/// The game's check box.
void CheckBox(ImDrawList* dl, ImVec2 p, float size, float s, bool on, bool selected, float alpha) {
    const ImVec2 b(p.x + size, p.y + size);
    dl->AddRectFilled(p, b, Fade(selected ? IM_COL32(232, 164, 112, 255) : IM_COL32(24, 21, 19, 255), alpha), 3.0f * s);
    dl->AddRect(p, b, Fade(selected ? IM_COL32(140, 78, 40, 255) : IM_COL32(112, 104, 94, 255), alpha), 3.0f * s, 0, 1.5f * s);
    if (on) {
        const ImVec2 line[3] = {ImVec2(p.x + size * 0.18f, p.y + size * 0.50f), ImVec2(p.x + size * 0.42f, p.y + size * 0.80f),
                                ImVec2(p.x + size * 0.92f, p.y + size * 0.06f)};
        dl->AddPolyline(line, 3, Fade(selected ? Look::HotValue : Look::Amber, alpha), 0, 4.0f * s);
    }
}

/// `text`, cut short with dots where it is wider than `room`.
std::string Fitted(ImFont* font, float size, const std::string& text, float room) {
    if (TextSize(font, size, text.c_str()).x <= room) {
        return text;
    }
    std::string cut = text;
    while (!cut.empty() && TextSize(font, size, (cut + "...").c_str()).x > room) {
        do {
            cut.pop_back();
        } while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80);
        if (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0xC0) {
            cut.pop_back(); // the first byte of a character whose rest is gone
        }
    }
    return cut + "...";
}

// ---- The menu ------------------------------------------------------------------------------------

void Menu() {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const ImVec2 screen = io.DisplaySize;
    const float s = std::max(screen.y / 1080.0f, 0.6f);
    auto& settings = UcSettings::Get();

    // While the keyboard bindings wait for a key, the menu's own keys do nothing.
    const bool binding_key = runtime_input_capturing() >= 0;
    auto pressed = [binding_key](std::initializer_list<ImGuiKey> keys, bool repeat = true) {
        if (binding_key) {
            return false;
        }
        for (ImGuiKey key : keys) {
            if (ImGui::IsKeyPressed(key, repeat)) {
                return true;
            }
        }
        return false;
    };

    // Preview: the game alone while held.
    if (ImGui::IsKeyDown(ImGuiKey_GamepadFaceUp) || ImGui::IsKeyDown(ImGuiKey_P)) {
        const char* text = "Release to return to the menu";
        const float size = 22.0f * s;
        const ImVec2 t = TextSize(font_medium, size, text);
        const ImVec2 p(screen.x * 0.5f - t.x * 0.5f, 28.0f * s);
        const ImVec2 a(p.x - 18.0f * s, p.y - 8.0f * s), b(p.x + t.x + 18.0f * s, p.y + t.y + 8.0f * s);
        dl->AddRectFilled(a, b, IM_COL32(9, 7, 7, 210));
        dl->AddRectFilled(ImVec2(a.x, b.y - 2.0f * s), b, Look::Line);
        dl->AddText(font_medium, size, p, Look::Silver, text);
        return;
    }

    // The bar slides in when the menu opens.
    static int last_frame = -10;
    static double opened_at = 0.0;
    if (ImGui::GetFrameCount() > last_frame + 1) {
        opened_at = ImGui::GetTime();
    }
    last_frame = ImGui::GetFrameCount();
    const float in = 1.0f - std::clamp(float((ImGui::GetTime() - opened_at) / 0.16), 0.0f, 1.0f);

    // The game's own artwork behind the menu, when chosen (GAME > Menu artwork).
    if (settings.menu_backdrop && backdrop.set) {
        const float screen_aspect = screen.x / screen.y;
        const float image_aspect = float(backdrop.width) / float(backdrop.height);
        ImVec2 uv0(0.0f, 0.0f), uv1(1.0f, 1.0f);
        if (screen_aspect > image_aspect) {
            const float v = image_aspect / screen_aspect;
            uv0.y = (1.0f - v) * 0.5f;
            uv1.y = uv0.y + v;
        } else {
            const float u = screen_aspect / image_aspect;
            uv0.x = (1.0f - u) * 0.8f;
            uv1.x = uv0.x + u;
        }
        dl->AddImage(ImTextureRef(ImTextureID(reinterpret_cast<intptr_t>(backdrop.set))), ImVec2(0, 0), screen, uv0, uv1);
    }

    // Layout: the bronze band and the blade edge, then the black field to the screen's edge.
    const float band = 74.0f * s, bulge = 46.0f * s;
    const float field = std::min(620.0f * s, screen.x * 0.8f);
    const float slide = in * in * in * (field + band + 60.0f * s);
    const float screen_right = screen.x + slide;
    const float edge = std::floor(screen_right - field);
    const float left = edge + 30.0f * s, right = std::floor(screen_right - 30.0f * s);

    // Tabs.
    if (pressed({ImGuiKey_GamepadL1, ImGuiKey_Q, ImGuiKey_PageUp}, false)) {
        current_tab = (current_tab + TabCount - 1) % TabCount;
    }
    if (pressed({ImGuiKey_GamepadR1, ImGuiKey_E, ImGuiKey_PageDown, ImGuiKey_Tab}, false)) {
        current_tab = (current_tab + 1) % TabCount;
    }
    constexpr int Columns = TabCount <= 5 ? TabCount : 4;
    const float title_y = 22.0f * s, tabs_y = 84.0f * s, tab_h = 36.0f * s, tab_gap = 5.0f * s;
    const float tab_w = (right - left - tab_gap * float(Columns - 1)) / float(Columns);
    const auto tab_box = [&](int t) {
        const ImVec2 a(std::floor(left + float(t % Columns) * (tab_w + tab_gap)),
                       std::floor(tabs_y + float(t / Columns) * (tab_h + tab_gap)));
        return ImRect(a, ImVec2(std::floor(a.x + tab_w), a.y + tab_h));
    };
    for (int t = 0; t < TabCount; ++t) {
        if (tab_box(t).Contains(io.MousePos) && io.MouseClicked[0]) {
            current_tab = t;
        }
    }
    const int tab_rows = (TabCount + Columns - 1) / Columns;
    const float list_top = tabs_y + float(tab_rows) * (tab_h + tab_gap) + 14.0f * s;

    // Rows.
    std::vector<Row> rows = tabs[current_tab].build();
    int& sel = selected[current_tab];
    for (size_t i = 0; i < rows.size(); ++i) {
        if (RowKey(rows[i]) == selected_label[current_tab]) {
            sel = int(i);
            break;
        }
    }
    sel = std::clamp(sel, 0, std::max(int(rows.size()) - 1, 0));
    while (sel + 1 < int(rows.size()) && !Selectable(rows[sel])) {
        ++sel;
    }
    auto move = [&](int step) {
        for (int i = sel + step; i >= 0 && i < int(rows.size()); i += step) {
            if (Selectable(rows[i])) {
                sel = i;
                return;
            }
        }
    };
    if (pressed({ImGuiKey_GamepadDpadUp, ImGuiKey_UpArrow})) {
        move(-1);
    }
    if (pressed({ImGuiKey_GamepadDpadDown, ImGuiKey_DownArrow})) {
        move(1);
    }

    // The help box is as high as the page's longest help, so nothing jumps.
    const float help_size = 20.0f * s, help_pad = 12.0f * s, help_width = right - left - 2.0f * help_pad;
    float help_text = 3.0f * help_size;
    for (const Row& row : rows) {
        for (const std::string* help : {&row.help, &row.longest_help}) {
            help_text = std::max(help_text, font_medium->CalcTextSizeA(help_size, FLT_MAX, help_width, help->c_str()).y);
        }
    }
    help_text = std::min(help_text, 9.0f * help_size);
    const float hints_h = 58.0f * s, help_h = help_text + 2.0f * help_pad;
    const float hints_top = screen.y - hints_h, help_top = hints_top - 10.0f * s - help_h;
    const float list_bottom = help_top - 12.0f * s;
    const float row_h = 46.0f * s, header_h = 42.0f * s;
    std::vector<float> row_y(rows.size());
    float total = 0.0f;
    for (size_t i = 0; i < rows.size(); ++i) {
        row_y[i] = total;
        total += rows[i].kind == Row::Kind::Header ? header_h : row_h;
    }
    float& off = scroll[current_tab];
    const float view_h = list_bottom - list_top;
    const auto keep_in_view = [&] {
        if (rows.empty()) {
            return;
        }
        // The heading above a page's first row comes into view with it.
        const float top = sel > 0 && !Selectable(rows[sel - 1]) ? row_y[sel - 1] : row_y[sel];
        off = std::min(off, top);
        off = std::max(off, row_y[sel] + row_h - view_h);
    };
    keep_in_view();
    const bool mouse_in_list = io.MousePos.x >= left && io.MousePos.x <= right && io.MousePos.y >= list_top &&
                               io.MousePos.y <= list_bottom;
    if (mouse_in_list && io.MouseWheel != 0.0f) {
        move(io.MouseWheel > 0.0f ? -1 : 1); // the view follows the selection
        keep_in_view();
    }
    off = std::clamp(off, 0.0f, std::max(total - view_h, 0.0f));
    for (size_t i = 0; i < rows.size() && mouse_in_list; ++i) {
        const float top = list_top + row_y[i] - off;
        if (Selectable(rows[i]) && io.MousePos.y >= top && io.MousePos.y < top + row_h &&
            (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f || io.MouseClicked[0])) {
            sel = int(i);
        }
    }

    // The glow glides to the selected row.
    static float glow_y = 0.0f;
    const float glow_to = rows.empty() ? screen.y * 0.5f : list_top + row_y[sel] - off + row_h * 0.5f;
    glow_y = in >= 1.0f || glow_y <= 0.0f ? glow_to : glow_y + (glow_to - glow_y) * (1.0f - std::exp(-io.DeltaTime * 18.0f));
    DrawPanel(dl, edge, bulge, band, screen_right, screen.y, glow_y, s);

    // Title.
    SmallCaps(dl, 40.0f * s, ImVec2(left, title_y), "Dynasty Warriors 8", false, s);
    FadeLine(dl, left, right, title_y + 50.0f * s, s, Look::Line);

    for (int t = 0; t < TabCount; ++t) {
        const ImRect box = tab_box(t);
        const bool active = t == current_tab;
        MenuCell(dl, box.Min, box.Max, s, active, box.Contains(io.MousePos));
        float size = 21.0f * s;
        const float width = SmallCaps(nullptr, size, ImVec2(), tabs[t].name, false, s);
        if (width > tab_w - 10.0f * s) {
            size *= (tab_w - 10.0f * s) / width;
        }
        const float w = SmallCaps(nullptr, size, ImVec2(), tabs[t].name, false, s);
        const ImVec2 p(std::floor((box.Min.x + box.Max.x - w) * 0.5f), std::floor((box.Min.y + box.Max.y) * 0.5f - size * 0.56f));
        if (active) {
            // Dark letters on the lit cell.
            const int from = dl->VtxBuffer.Size;
            SmallCaps(dl, size, p, tabs[t].name, false, 0.0f);
            for (int v = from; v < dl->VtxBuffer.Size; ++v) {
                ImU32& c = dl->VtxBuffer[v].col;
                c = (Look::HotInk & ~IM_COL32_A_MASK) | (c & IM_COL32_A_MASK);
            }
        } else {
            SmallCaps(dl, size, p, tabs[t].name, false, s);
        }
    }

    dl->PushClipRect(ImVec2(edge - bulge, list_top), ImVec2(screen_right, list_bottom), true);
    int clicked = -1, clicked_dir = 0;
    static std::string dragged; // the slider the mouse holds
    for (size_t i = 0; i < rows.size(); ++i) {
        Row& row = rows[i];
        const float top = std::floor(list_top + row_y[i] - off);
        if (top + row_h < list_top || top > list_bottom) {
            continue;
        }
        if (row.kind == Row::Kind::Header) {
            SmallCaps(dl, 24.0f * s, ImVec2(left + 2.0f * s, top + 7.0f * s), row.label.c_str(), true, s);
            FadeLine(dl, left, right, top + header_h - 5.0f * s, s, Fade(Look::Line, 0.8f));
            continue;
        }
        ImRect box(ImVec2(left, top + 2.0f * s), ImVec2(right, std::floor(top + row_h - 2.0f * s)));
        const bool hovered = mouse_in_list && box.Contains(io.MousePos);
        const bool is_sel = int(i) == sel;
        const float alpha = row.enabled ? 1.0f : is_sel ? 0.68f : 0.5f;
        if (row.kind == Row::Kind::Group) { // a drop-down: its name in the game's lettering, an arrow, and what it is set to
            MenuCell(dl, box.Min, box.Max, s, is_sel, hovered);
            if (!is_sel) {
                dl->AddRectFilledMultiColor(box.Min, ImVec2(box.Min.x + (box.Max.x - box.Min.x) * 0.7f, box.Max.y), IM_COL32(150, 74, 28, 120), IM_COL32(150, 74, 28, 0),
                                            IM_COL32(150, 74, 28, 0), IM_COL32(150, 74, 28, 120));
            }
            const float y = (box.Min.y + box.Max.y) * 0.5f, ax = left + 20.0f * s, r = 7.0f * s;
            const ImU32 ink = is_sel ? Look::HotInk : Look::Amber;
            if (row.open) {
                dl->AddTriangleFilled(ImVec2(ax - r, y - r * 0.6f), ImVec2(ax + r, y - r * 0.6f), ImVec2(ax, y + r * 0.8f), ink);
            } else {
                dl->AddTriangleFilled(ImVec2(ax - r * 0.6f, y - r), ImVec2(ax + r * 0.8f, y), ImVec2(ax - r * 0.6f, y + r), ink);
            }
            const float size = 23.0f * s;
            const ImVec2 p(left + 38.0f * s, std::floor(y - size * 0.56f));
            const int from = dl->VtxBuffer.Size;
            SmallCaps(dl, size, p, row.label.c_str(), false, is_sel ? 0.0f : s);
            for (int v = from; is_sel && v < dl->VtxBuffer.Size; ++v) {
                ImU32& c = dl->VtxBuffer[v].col;
                c = (Look::HotInk & ~IM_COL32_A_MASK) | (c & IM_COL32_A_MASK);
            }
            if (!row.open && !row.value.empty()) {
                const std::string text = Fitted(font_bold, 21.0f * s, row.value, (right - left) * 0.4f);
                const ImVec2 ts = TextSize(font_bold, 21.0f * s, text.c_str());
                dl->AddText(font_bold, 21.0f * s, ImVec2(right - 14.0f * s - ts.x, y - ts.y * 0.5f), is_sel ? Look::HotValue : Look::SilverDim, text.c_str());
            }
            if (hovered && io.MouseClicked[0]) {
                clicked = int(i);
            }
            continue;
        }
        if (row.child) { // inside its drop-down
            dl->AddRectFilled(ImVec2(left + 5.0f * s, top), ImVec2(left + 7.0f * s, top + row_h), Fade(Look::Line, 0.75f));
            box.Min.x = std::floor(left + 16.0f * s);
        }
        MenuCell(dl, box.Min, box.Max, s, is_sel, false);
        const float cy = (box.Min.y + box.Max.y) * 0.5f, end = right - 14.0f * s;
        const ImU32 value_color = Fade(is_sel ? Look::HotValue : Look::Amber, alpha);

        // The value first: the name gets the room that is left.
        float value_left = end;
        switch (row.kind) {
        case Row::Kind::Toggle: {
            const float size = 24.0f * s, text = 22.0f * s;
            const bool on = row.get_on();
            CheckBox(dl, ImVec2(end - size, cy - size * 0.5f), size, s, on, is_sel, alpha);
            const char* word = on ? "On" : "Off";
            const ImVec2 t = TextSize(font_bold, text, word);
            value_left = end - size - 12.0f * s - t.x;
            dl->AddText(font_bold, text, ImVec2(value_left, cy - t.y * 0.5f),
                        on ? value_color : Fade(is_sel ? Look::HotInk : Look::SilverDim, alpha), word);
            if (hovered && io.MouseClicked[0]) {
                clicked = int(i);
            }
            break;
        }
        case Row::Kind::Choice: {
            const bool can_left = row.enabled && NextAllowed(row, row.index, -1) >= 0;
            const bool can_right = row.enabled && NextAllowed(row, row.index, 1) >= 0;
            const float text = 22.0f * s, arrow = 7.0f * s, gap = 11.0f * s;
            const std::string value = Fitted(font_bold, text, row.options[row.index], (right - left) * 0.58f);
            const ImVec2 t = TextSize(font_bold, text, value.c_str());
            const float x1 = end - 2.0f * arrow - gap - t.x, x0 = x1 - gap - 2.0f * arrow;
            const ImU32 idle = Fade(is_sel ? IM_COL32(200, 116, 66, 255) : IM_COL32(84, 76, 70, 255), alpha);
            dl->AddTriangleFilled(ImVec2(x0, cy), ImVec2(x0 + arrow * 1.6f, cy - arrow), ImVec2(x0 + arrow * 1.6f, cy + arrow),
                                  can_left ? value_color : idle);
            dl->AddTriangleFilled(ImVec2(end, cy), ImVec2(end - arrow * 1.6f, cy + arrow), ImVec2(end - arrow * 1.6f, cy - arrow),
                                  can_right ? value_color : idle);
            dl->AddText(font_bold, text, ImVec2(x1, cy - t.y * 0.5f), value_color, value.c_str());
            value_left = x0;
            if (hovered && io.MouseClicked[0]) {
                clicked = int(i);
                clicked_dir = io.MousePos.x < x1 && io.MousePos.x > x0 - 16.0f * s ? -1 : 1;
            }
            break;
        }
        case Row::Kind::Action: {
            const std::string go = row.value.empty() ? std::string("Select") : Fitted(font_bold, 21.0f * s, row.value, (right - left) * 0.5f);
            const ImVec2 t = TextSize(font_bold, 21.0f * s, go.c_str());
            value_left = end - t.x;
            dl->AddText(font_bold, 21.0f * s, ImVec2(value_left, cy - t.y * 0.5f), value_color, go.c_str());
            if (hovered && io.MouseClicked[0]) {
                clicked = int(i);
            }
            break;
        }
        case Row::Kind::Slider: {
            // The number at the right end, the bar before it: sunken, filled up to the knob.
            const float text = 22.0f * s, number_w = TextSize(font_bold, text, "000\xc2\xb0").x;
            const ImVec2 t = TextSize(font_bold, text, row.value.c_str());
            const float x1 = std::floor(end - number_w - 14.0f * s), x0 = std::floor(x1 - (right - left) * 0.36f);
            const float h = 5.0f * s, knob = 9.0f * s;
            const auto x_of = [&](float v) { return x0 + (x1 - x0) * std::clamp((v - row.low) / (row.high - row.low), 0.0f, 1.0f); };
            if (row.enabled && io.MouseClicked[0] && mouse_in_list && io.MousePos.x >= x0 - knob && io.MousePos.x <= x1 + knob &&
                box.Contains(io.MousePos)) {
                dragged = row.label;
            }
            if (dragged == row.label) {
                sel = int(i);
                if (io.MouseDown[0]) {
                    row.at = std::round(row.low + (row.high - row.low) * std::clamp((io.MousePos.x - x0) / (x1 - x0), 0.0f, 1.0f));
                    row.slide(row.at);
                } else {
                    dragged.clear();
                }
            }
            const float x = x_of(row.at), m = std::floor(x_of(row.mark));
            dl->AddRectFilled(ImVec2(x0 - s, cy - h - s), ImVec2(x1 + s, cy + h + s), Fade(is_sel ? IM_COL32(74, 22, 6, 255) : IM_COL32(12, 10, 9, 255), alpha));
            const ImU32 from = Fade(is_sel ? IM_COL32(122, 34, 8, 255) : Look::HotLow, alpha), to = is_sel ? Fade(IM_COL32(206, 58, 14, 255), alpha) : value_color;
            dl->AddRectFilledMultiColor(ImVec2(x0, cy - h), ImVec2(x, cy + h), from, to, to, from);
            dl->AddLine(ImVec2(x0, cy + h), ImVec2(x1, cy + h), Fade(Look::Line, 0.7f * alpha), std::max(1.0f, s));
            dl->AddRectFilled(ImVec2(m - s, cy - h - 5.0f * s), ImVec2(m + s, cy + h + 5.0f * s), Fade(is_sel ? Look::HotInk : Look::Silver, alpha));
            const ImVec2 diamond[4] = {ImVec2(x, cy - knob * 1.25f), ImVec2(x + knob, cy), ImVec2(x, cy + knob * 1.25f), ImVec2(x - knob, cy)};
            dl->AddConvexPolyFilled(diamond, 4, Fade(is_sel ? IM_COL32(255, 244, 224, 255) : Look::Silver, alpha));
            dl->AddPolyline(diamond, 4, Fade(IM_COL32(40, 20, 10, 255), alpha), ImDrawFlags_Closed, std::max(1.0f, 1.4f * s));
            dl->AddText(font_bold, text, ImVec2(end - t.x, cy - t.y * 0.5f), value_color, row.value.c_str());
            value_left = x0 - knob;
            break;
        }
        case Row::Kind::Group:
        case Row::Kind::Header: break;
        }

        const float name_size = 25.0f * s, name_x = box.Min.x + 14.0f * s, room = value_left - 16.0f * s - name_x;
        const std::string name = Fitted(font_medium, name_size, row.label, room);
        const ImVec2 lt = TextSize(font_medium, name_size, name.c_str());
        const bool noted = !row.badge.empty();
        dl->AddText(font_medium, name_size, ImVec2(name_x, cy - lt.y * 0.5f - (noted ? 8.0f * s : 0.0f)),
                    Fade(is_sel ? Look::HotInk : Look::Silver, alpha), name.c_str());
        if (noted) { // a note under the name: a restart is due, why the row is off, ...
            const float note = 14.5f * s;
            const std::string text = Fitted(font_bold, note, row.badge, room);
            SpacedText(dl, font_bold, note, ImVec2(name_x, cy + 5.0f * s), is_sel ? Look::HotValue : Look::Line, text.c_str(), 0.6f * s);
        }
    }
    dl->PopClipRect();
    if (total > view_h) { // scroll bar
        const float bar_x = right + 10.0f * s, h = view_h * view_h / total;
        const float t = list_top + (view_h - h) * (off / std::max(total - view_h, 1.0f));
        dl->AddRectFilled(ImVec2(bar_x, list_top), ImVec2(bar_x + 4.0f * s, list_bottom), IM_COL32(48, 42, 38, 255));
        dl->AddRectFilled(ImVec2(bar_x, t), ImVec2(bar_x + 4.0f * s, t + h), Look::HotLow);
    }

    // Input on the selected row.
    if (!rows.empty()) {
        Row& row = rows[sel];
        if (pressed({ImGuiKey_GamepadFaceDown, ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space}, false)) {
            Activate(row, 0);
        } else if (pressed({ImGuiKey_GamepadDpadLeft, ImGuiKey_LeftArrow})) {
            if (row.kind == Row::Kind::Toggle) {
                if (row.enabled && row.get_on()) row.set_on(false);
            } else {
                Activate(row, -1);
            }
        } else if (pressed({ImGuiKey_GamepadDpadRight, ImGuiKey_RightArrow})) {
            if (row.kind == Row::Kind::Toggle) {
                if (row.enabled && !row.get_on()) row.set_on(true);
            } else {
                Activate(row, 1);
            }
        }
    }
    if (clicked >= 0 && !binding_key) {
        Activate(rows[clicked], clicked_dir);
    }
    if (!rows.empty()) {
        selected_label[current_tab] = RowKey(rows[sel]);
    }

    // Help for the selected row.
    dl->AddRectFilled(ImVec2(left, help_top), ImVec2(right, help_top + help_h), IM_COL32(26, 22, 20, 236));
    dl->AddRectFilled(ImVec2(left, help_top), ImVec2(left + 3.0f * s, help_top + help_h), Look::Line);
    if (!rows.empty() && !rows[sel].help.empty()) {
        const char* help = rows[sel].help.c_str();
        float size = help_size;
        while (size > help_size * 0.7f && font_medium->CalcTextSizeA(size, FLT_MAX, help_width, help).y > help_text) {
            size *= 0.95f;
        }
        dl->AddText(font_medium, size, ImVec2(left + help_pad + 2.0f * s, help_top + help_pad), IM_COL32(222, 217, 208, 255), help,
                    nullptr, help_width);
    }

    // Button hints, under a line that bends down at its start like the game's.
    const float hy = std::floor(hints_top + 4.0f * s);
    const ImVec2 bend[4] = {ImVec2(left - 18.0f * s, screen.y - 6.0f * s), ImVec2(left - 4.0f * s, hy + 16.0f * s),
                            ImVec2(left + 8.0f * s, hy), ImVec2(left + 44.0f * s, hy)};
    dl->AddBezierCubic(bend[0], bend[1], bend[2], bend[3], Look::Line, std::max(1.0f, 1.6f * s));
    dl->AddLine(bend[3], ImVec2(screen_right, hy), Look::Line, std::max(1.0f, 1.6f * s));
    const float fy = (hy + screen.y) * 0.5f;
    float x = left + 14.0f * s;
    x += Hint(dl, ImVec2(x, fy), s, Button::Confirm, "Change") + 20.0f * s;
    x += Hint(dl, ImVec2(x, fy), s, Button::Back, "Close") + 20.0f * s;
    x += Glyph(dl, ImVec2(x, fy), s, Button::TabLeft) + 5.0f * s;
    x += Hint(dl, ImVec2(x, fy), s, Button::TabRight, "Page") + 20.0f * s;
    Hint(dl, ImVec2(x, fy), s, Button::Preview, "Hold to hide");

    if (pressed({ImGuiKey_GamepadFaceRight, ImGuiKey_GamepadStart}, false)) {
        SetOpen(false);
    }
}

// ---- The start-up banner -------------------------------------------------------------------------

constexpr float BannerSeconds = 9.0f;

/// Tells how to open the menu, at the top left for the first seconds.
void DrawBanner(float age) {
    if (age < 0.0f || age > BannerSeconds) {
        return;
    }
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    const float s = std::max(screen.y / 1080.0f, 0.6f);
    const float in = std::clamp(age / 0.35f, 0.0f, 1.0f), alpha = std::min(in, std::clamp((BannerSeconds - age) / 0.5f, 0.0f, 1.0f));
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const int from = dl->VtxBuffer.Size;
    const char* line = "Click both sticks (L3 + R3) or press F10 to open the menu";
    const float size = 22.0f * s, band = 26.0f * s;
    const ImVec2 t = TextSize(font_medium, size, line);
    const float slide = (1.0f - in) * (1.0f - in) * 80.0f * s;
    const ImVec2 a(std::floor(26.0f * s - slide), std::floor(26.0f * s));
    const ImVec2 b(a.x + band + t.x + 46.0f * s, a.y + 88.0f * s);
    dl->AddRectFilledMultiColor(ImVec2(a.x + band, a.y), b, Look::Panel, IM_COL32(9, 7, 7, 190), IM_COL32(9, 7, 7, 190), Look::Panel);
    ImTextureData* bronze = Bronze();
    dl->AddImage(bronze->GetTexRef(), a, ImVec2(a.x + band, b.y), ImVec2(0.28f, 0.0f), ImVec2(0.28f + 0.42f, 0.42f * 128.0f * (b.y - a.y) / band / float(bronze->Height)));
    const float e = a.x + band;
    dl->AddRectFilledMultiColor(ImVec2(e - 5.0f * s, a.y), ImVec2(e, b.y), IM_COL32(255, 90, 24, 0), IM_COL32(255, 236, 206, 255),
                                IM_COL32(255, 190, 130, 255), IM_COL32(255, 90, 24, 0));
    dl->AddRectFilledMultiColor(ImVec2(e, a.y), ImVec2(e + 26.0f * s, b.y), IM_COL32(255, 150, 60, 190), IM_COL32(200, 70, 16, 0),
                                IM_COL32(200, 70, 16, 0), IM_COL32(255, 120, 40, 150));
    SmallCaps(dl, 31.0f * s, ImVec2(e + 22.0f * s, a.y + 8.0f * s), "Dynasty Warriors 8", true, s);
    dl->AddText(font_medium, size, ImVec2(e + 22.0f * s, a.y + 51.0f * s), IM_COL32(226, 221, 212, 255), line);
    for (int v = from; v < dl->VtxBuffer.Size; ++v) {
        dl->VtxBuffer[v].col = Fade(dl->VtxBuffer[v].col, alpha);
    }
}
