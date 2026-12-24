#pragma once

// Layout C: four ribbons round a free middle - mana and the spell on the left,
// the swing and health on the right - and the target's plate above.
// The ribbons are fixed to the head, on a sheet of their own; the plate stays
// on the panel. WOWEE_VR_COMBAT_HUD_FOLLOW=panel puts the ribbons there too.
// Pictures only: nothing here takes a click or the pointer.

#include "xr/xr_combat_hud.hpp"
#include <array>
#include <iterator>
#include <string_view>

namespace wowee::xr::combat {

struct Ribbon {
    static constexpr int kSegments = 72;
    Crescent arc;
    float width = 0;
    std::array<Point, kSegments + 1> rim{};  // the unit direction at each step

    void place(const Crescent& shape, float w) {
        arc = shape;
        width = w;
        for (int i = 0; i <= kSegments; ++i) {
            const float angle = arc.half * (1 - 2 * static_cast<float>(i) / kSegments);
            rim[i] = {arc.side * std::cos(angle), std::sin(angle)};
        }
    }
};

inline ImU32 withAlpha(ImU32 rgb, float alpha) {
    const auto a = static_cast<ImU32>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
    return (rgb & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
}

// The band from the lower end to `share` of its length, between two offsets
// across it. One mesh with soft edges, so that translucent pieces never
// overlap; the end is computed, not snapped to a segment.
inline void fillBand(ImDrawList& dl, const Ribbon& r, float share, float inner, float outer, ImU32 colour) {
    share = std::clamp(share, 0.0f, 1.0f);
    if (share <= 0 || (colour & IM_COL32_A_MASK) == 0) return;
    const float along = share * Ribbon::kSegments;
    const int whole = std::min(static_cast<int>(along), Ribbon::kSegments);
    const bool cut = along - static_cast<float>(whole) > 1e-4f;
    const int rows = whole + 1 + (cut ? 1 : 0);
    if (rows < 2) return;
    constexpr float kSoft = 0.8f;
    const float across[4] = {inner - kSoft, inner, outer, outer + kSoft};
    const ImU32 clear = colour & ~IM_COL32_A_MASK;
    dl.PrimReserve((rows - 1) * 18, rows * 4);
    const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
    const auto first = static_cast<ImDrawIdx>(dl._VtxCurrentIdx);
    for (int row = 0; row < rows; ++row) {
        Point d;
        if (row <= whole) {
            d = r.rim[row];
        } else {
            const float angle = r.arc.half * (1 - 2 * share);
            d = {r.arc.side * std::cos(angle), std::sin(angle)};
        }
        for (int i = 0; i < 4; ++i) {
            const float radius = r.arc.radius + across[i];
            dl.PrimWriteVtx(ImVec2(r.arc.centreX + d.x * radius, r.arc.centreY + d.y * radius), uv,
                            i == 0 || i == 3 ? clear : colour);
        }
    }
    for (int row = 0; row + 1 < rows; ++row) {
        for (int i = 0; i < 3; ++i) {
            const int a = first + row * 4 + i;
            for (int index : {a, a + 1, a + 5, a, a + 5, a + 4}) dl.PrimWriteIdx(static_cast<ImDrawIdx>(index));
        }
    }
}

enum class Glyph { Drop, Star, Blade, Heart };

inline void drawGlyph(ImDrawList& dl, ImVec2 c, float s, Glyph glyph, ImU32 colour, bool solid) {
    const auto at = [&](float x, float y) { return ImVec2(c.x + x * s, c.y + y * s); };
    const float line = 2.4f * s;
    switch (glyph) {
    case Glyph::Drop:
        dl.PathLineTo(at(0, -14));
        dl.PathBezierQuadraticCurveTo(at(-18, 6), at(-7, 11), 10);
        dl.PathBezierQuadraticCurveTo(at(0, 16), at(7, 11), 6);
        dl.PathBezierQuadraticCurveTo(at(18, 6), at(0, -14), 10);
        dl.PathStroke(colour, ImDrawFlags_Closed, line);
        break;
    case Glyph::Heart:
        dl.PathLineTo(at(0, 12));
        dl.PathLineTo(at(-11, 1));
        dl.PathBezierCubicCurveTo(at(-20, -11), at(-5, -16), at(0, -8), 12);
        dl.PathBezierCubicCurveTo(at(5, -16), at(20, -11), at(11, 1), 12);
        dl.PathStroke(colour, ImDrawFlags_Closed, line);
        break;
    case Glyph::Star: {
        const ImVec2 p[] = {at(0, -14), at(4, -4), at(13, 0), at(4, 4), at(0, 14), at(-4, 4), at(-13, 0), at(-4, -4)};
        if (!solid) {
            dl.AddPolyline(p, static_cast<int>(std::size(p)), colour, ImDrawFlags_Closed, line);
            break;
        }
        const ImVec2 tall[] = {p[0], p[1], p[3], p[4], p[5], p[7]};
        const ImVec2 wide[] = {p[1], p[2], p[3], p[5], p[6], p[7]};
        dl.AddConvexPolyFilled(tall, 6, colour);
        dl.AddConvexPolyFilled(wide, 6, colour);
        break;
    }
    case Glyph::Blade: {
        const ImVec2 blade[] = {at(-5, 1), at(6, -11), at(12, -12), at(11, -6), at(-1, 5)};
        if (solid) dl.AddConvexPolyFilled(blade, 5, colour);
        else dl.AddPolyline(blade, 5, colour, ImDrawFlags_Closed, line);
        dl.AddLine(at(-9, -2), at(2, 9), colour, line);
        dl.AddLine(at(-4, 4), at(-11, 11), colour, line);
        break;
    }
    }
}

inline void drawLock(ImDrawList& dl, ImVec2 c, float s, ImU32 colour) {
    const auto at = [&](float x, float y) { return ImVec2(c.x + x * s, c.y + y * s); };
    dl.PathLineTo(at(-6, -1));
    constexpr float kPi = 3.14159265f;
    dl.PathArcTo(at(0, -6), 6 * s, kPi, 2 * kPi, 12);
    dl.PathLineTo(at(6, -1));
    dl.PathStroke(colour, 0, 2.8f * s);
    dl.AddRectFilled(at(-10, -1), at(10, 13), colour, 2 * s);
}

struct RibbonLook {
    ImU32 fill, light;
    Glyph glyph;
};

// `gauge` is null for a resource, and for any ribbon that is fading out.
inline void drawRibbon(ImDrawList& dl, const Ribbon& r, const RibbonLook& look, float share, const Gauge* gauge,
                       bool flash, float alpha, ImDrawList* numbers, float s) {
    if (alpha <= 0) return;
    constexpr ImU32 kInk = IM_COL32(6, 11, 18, 255);
    constexpr ImU32 kWhite = IM_COL32(241, 250, 255, 255);
    constexpr ImU32 kBrass = IM_COL32(222, 184, 120, 255);
    const bool blocked = gauge && gauge->phase == Phase::Blocked;
    const bool ready = gauge && gauge->ready();
    const float half = r.width * 0.5f;
    const float rim = 2.2f * s;

    fillBand(dl, r, 1, -half, half, withAlpha(kInk, 0.28f * alpha));
    fillBand(dl, r, share, -half, half, withAlpha(look.fill, (blocked ? 0.26f : 0.64f) * alpha));
    // A dark line outside a light one: one of them shows on snow, one at night.
    for (const float side : {-1.0f, 1.0f}) {
        const float edge = side * half;
        fillBand(dl, r, 1, std::min(edge, edge + side * rim), std::max(edge, edge + side * rim),
                 withAlpha(kInk, 0.55f * alpha));
        const float in = edge - side * 1.3f * s;
        fillBand(dl, r, 1, std::min(edge, in), std::max(edge, in), withAlpha(look.light, 0.5f * alpha));
    }
    const auto bar = [&](float t, float reach, ImU32 colour, float thick) {
        const Point a = r.arc.at(t, -reach), b = r.arc.at(t, reach);
        dl.AddLine(ImVec2(a.x, a.y), ImVec2(b.x, b.y), colour, thick);
    };
    for (const float t : {0.0f, 1.0f}) bar(t, half + rim, withAlpha(look.light, 0.6f * alpha), 1.6f * s);
    if (share > 0 && !blocked) {
        bar(share, half + 1.5f * s, withAlpha(kInk, 0.6f * alpha), 6 * s);
        bar(share, half + 1.5f * s, withAlpha(kWhite, alpha), (ready ? 4.0f : 2.8f) * s);
    }

    // The sign stays below the lower end, whatever the filling does.
    const Point end = r.arc.at(0);
    const ImVec2 c(end.x - r.arc.side * 6 * s, end.y + 34 * s);
    const float g = 1.15f * s;
    const auto diamond = [&](float reach, ImU32 colour) {
        dl.AddQuadFilled(ImVec2(c.x, c.y - reach), ImVec2(c.x + reach, c.y), ImVec2(c.x, c.y + reach),
                         ImVec2(c.x - reach, c.y), colour);
    };
    if (blocked) {
        drawLock(dl, ImVec2(c.x, c.y + s), g * 1.12f, withAlpha(kInk, 0.7f * alpha));
        drawLock(dl, c, g, withAlpha(kBrass, alpha));
    } else if (ready) {
        if (flash) diamond(39 * s, withAlpha(look.light, 0.4f * alpha));
        diamond(31 * s, withAlpha(kInk, 0.65f * alpha));
        diamond(28 * s, withAlpha(IM_COL32(239, 255, 255, 255), alpha));
        drawGlyph(dl, c, s, look.glyph, withAlpha(IM_COL32(16, 32, 53, 255), alpha), true);
    } else {
        drawGlyph(dl, ImVec2(c.x + 1.3f * s, c.y + 1.3f * s), g, look.glyph, withAlpha(kInk, 0.75f * alpha), false);
        drawGlyph(dl, c, g, look.glyph, withAlpha(look.light, alpha), false);
        if (gauge && gauge->casting()) {
            // Up while a cast grows, down while a channel runs out.
            const float way = gauge->phase == Phase::Casting ? -1.0f : 1.0f;
            const float x = c.x - r.arc.side * 25 * s;
            const ImVec2 tip(x, c.y + way * 10 * s);
            for (const auto& [colour, thick] : {std::pair{withAlpha(kInk, 0.7f * alpha), 5.0f},
                                                std::pair{withAlpha(look.light, alpha), 2.4f}}) {
                dl.AddLine(ImVec2(x, c.y - way * 10 * s), tip, colour, thick * s);
                dl.AddLine(ImVec2(x - 5 * s, tip.y - way * 6 * s), tip, colour, thick * s);
                dl.AddLine(ImVec2(x + 5 * s, tip.y - way * 6 * s), tip, colour, thick * s);
            }
        }
    }
    if (numbers) {
        char text[8];
        std::snprintf(text, sizeof(text), "%d%%", percent(share));
        const ImVec2 at(c.x - 16 * s, c.y + 32 * s);
        numbers->AddText(ImGui::GetFont(), 20 * s, ImVec2(at.x + s, at.y + s), withAlpha(IM_COL32_BLACK, alpha), text);
        numbers->AddText(ImGui::GetFont(), 20 * s, at, withAlpha(look.light, alpha), text);
    }
}

inline bool followsHead() {
    static const bool head = [] {
        const char* v = std::getenv("WOWEE_VR_COMBAT_HUD_FOLLOW");
        return std::string_view(v ? v : "") != "panel";
    }();
    return head && system().headPictureUsable();
}

// Drawn before the interface, so that its windows cover the ribbons.
inline void renderCrescents(const Display& d, double now) {
    static const float scale = static_cast<float>(core::envIntClamped("WOWEE_VR_COMBAT_HUD_SCALE", 100, 50, 130)) / 100;
    // Both pairs towards the middle, in percent of the panel's width.
    static const float inset = static_cast<float>(core::envIntClamped("WOWEE_VR_COMBAT_HUD_INSET", 0, -6, 12)) / 100;
    static const bool numbers = core::envFlagEnabled("WOWEE_VR_COMBAT_HUD_PERCENT");
    static std::array<Ribbon, 4> ribbons;
    static std::array<Fade, 4> fades;
    static std::array<float, 4> last{};
    static ImVec2 placed;
    static double before = now;

    const Flash flash = updateSignals(d, now);
    const auto dt = static_cast<float>(now - before);
    before = now;
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    const float plate = std::min(screen.x / 1920.0f, screen.y / 1020.0f);
    if (plate <= 0) return;
    // On the head the picture does not depend on the window's size.
    const bool head = followsHead();
    const ImVec2 size = head ? ImVec2(1920, 1020) : screen;
    const float s = head ? 1.0f : plate;
    if (placed.x != size.x || placed.y != size.y) {
        placed = size;
        const float y = size.y * 0.48f;
        const auto put = [&](int i, float middle, float height, float width, float side) {
            const float x = side < 0 ? middle + inset : 1 - middle - inset;
            ribbons[i].place(Crescent::make(x * size.x, y, height * scale * size.y, side), width * scale * s);
        };
        put(0, 0.12f, 0.58f, 45, -1);
        put(1, 0.17f, 0.50f, 30, -1);
        put(2, 0.17f, 0.50f, 30, 1);
        put(3, 0.12f, 0.58f, 45, 1);
        LOG_INFO("VR combat crescents: ", head ? "head " : "panel ", size.x, "x", size.y, " scale=", scale, " inset=", inset);
    }

    static constexpr RibbonLook kLooks[4] = {
        {IM_COL32(0x3D, 0x89, 0xFF, 255), IM_COL32(0x9B, 0xCA, 0xFF, 255), Glyph::Drop},
        {IM_COL32(0x5F, 0xDC, 0xFF, 255), IM_COL32(0xC1, 0xF4, 0xFF, 255), Glyph::Star},
        {IM_COL32(0xFF, 0x88, 0xAC, 255), IM_COL32(0xFF, 0xCF, 0xDE, 255), Glyph::Blade},
        {IM_COL32(0xFB, 0x48, 0x58, 255), IM_COL32(0xFF, 0xB2, 0xA3, 255), Glyph::Heart}};
    const Gauge* gauges[4] = {nullptr, &d.spell, &d.weapon, nullptr};
    const float values[4] = {d.mana, d.spell.share(), d.weapon.share(), d.vitality};
    const bool flashes[4] = {false, flash.spell, flash.weapon, false};
    ImDrawList& panel = *ImGui::GetBackgroundDrawList();
    const auto draw = [&](ImDrawList& dl) {
        for (size_t i = 0; i < ribbons.size(); ++i) {
            // Going, a ribbon keeps its last filling and says nothing of readiness.
            const bool shown = gauges[i] ? gauges[i]->phase != Phase::Hidden : values[i] >= 0;
            // The figures are for checking, and stay on the panel: the sheet has no font.
            drawRibbon(dl, ribbons[i], kLooks[i], last[i], shown ? gauges[i] : nullptr, flashes[i],
                       fades[i].alpha, numbers ? &panel : nullptr, s * scale);
        }
    };
    for (size_t i = 0; i < ribbons.size(); ++i) {
        const bool shown = gauges[i] ? gauges[i]->phase != Phase::Hidden : values[i] >= 0;
        if (shown) last[i] = values[i];
        fades[i].update(shown, dt);
    }
    if (head) {
        ImDrawList sheet(ImGui::GetDrawListSharedData());
        sheet._ResetForNewFrame();  // a list of one's own starts without a command to draw into
        // Colours alone reach the sheet, so no line may lean on a texture.
        sheet.Flags = ImDrawListFlags_AntiAliasedLines | ImDrawListFlags_AntiAliasedFill;
        draw(sheet);
        if (sheet.IdxBuffer.Size > 0) system().setHeadPicture(sheet, size.x, size.y);
        // Without a headset the window shows both, one over the other.
        if (system().fakeHeadset()) draw(panel);
    } else {
        draw(panel);
    }
    drawTarget(panel, d, screen.x * 0.5f, screen.y * 0.102f, plate);
}

} // namespace wowee::xr::combat
