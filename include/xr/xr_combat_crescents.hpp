#pragma once

// Layout C: four ribbons round a free middle - mana and the spell on the left,
// the swing and health on the right - and the target's plate above.
// The ribbons are fixed to the head, on a sheet of their own; the plate stays
// on the panel. WOWEE_VR_COMBAT_HUD_FOLLOW=panel puts the ribbons there too.
// WOWEE_VR_COMBAT_HUD_ART=0 draws them plain, without the frames and patterns.
// Pictures only: nothing here takes a click or the pointer.

#include "xr/xr_combat_art.hpp"
#include "xr/xr_combat_hud.hpp"
#include <array>
#include <utility>
#include <cfloat>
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

inline void drawPercent(ImDrawList& dl, ImVec2 sign, float share, ImU32 colour, float alpha, float s) {
    char text[8];
    std::snprintf(text, sizeof(text), "%d%%", percent(share));
    const ImVec2 at(sign.x - 16 * s, sign.y + 32 * s);
    dl.AddText(ImGui::GetFont(), 20 * s, ImVec2(at.x + s, at.y + s), withAlpha(IM_COL32_BLACK, alpha), text);
    dl.AddText(ImGui::GetFont(), 20 * s, at, colour, text);
}

struct RibbonLook {
    ImU32 fill, light;
    Glyph glyph;
};

// `gauge` is null for a resource, and for any ribbon that is fading out.
inline void drawRibbon(ImDrawList& dl, const Ribbon& r, const RibbonLook& look, float share, const Gauge* gauge,
                       bool flash, float alpha, float s) {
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
}

// The drawn ribbon. The list's texture is the art's; whatever has no picture
// of its own is coloured through the white spot in it.
struct ArtBrush {
    ImDrawList& dl;
    const CrescentArt& art;
    size_t index;
    const Crescent& arc;
    ImVec2 middle;  // where the pieces' corners are counted from
    float s;
    float alpha;

    void piece(Part part, float strength = 1) const {
        const Piece& p = art.map.at(index, part);
        const ImVec2 a(middle.x + p.left * s, middle.y + p.top * s);
        dl.PrimReserve(6, 4);
        dl.PrimRectUV(a, ImVec2(a.x + p.width * s, a.y + p.height * s), ImVec2(p.u0, p.v0), ImVec2(p.u1, p.v1),
                      withAlpha(IM_COL32_WHITE, alpha * strength));
    }

    struct Row {
        float along;     // from the lower end, canvas units
        float strength;
    };
    // A piece of the channel, `half` to each side of its middle line: a part of
    // the picture, or a plain colour with soft sides.
    void channel(const Row* rows, int count, float half, ImU32 colour, const Piece* picture) const {
        if (count < 2) return;
        constexpr float kSoft = 0.7f;
        const float across[4] = {-half - kSoft, -half + kSoft, half - kSoft, half + kSoft};
        const float length = 2 * arc.half * arc.radius / s;
        dl.PrimReserve((count - 1) * 18, count * 4);
        const auto first = static_cast<ImDrawIdx>(dl._VtxCurrentIdx);
        for (int row = 0; row < count; ++row) {
            for (int i = 0; i < 4; ++i) {
                const Point at = arc.at(rows[row].along / length, across[i] * s);
                ImVec2 uv(art.map.whiteU, art.map.whiteV);
                if (picture) {
                    uv.x = picture->u0 + ((at.x - middle.x) / s - picture->left) / picture->width *
                                             (picture->u1 - picture->u0);
                    uv.y = picture->v0 + ((at.y - middle.y) / s - picture->top) / picture->height *
                                             (picture->v1 - picture->v0);
                }
                const bool side = !picture && (i == 0 || i == 3);
                dl.PrimWriteVtx(ImVec2(at.x, at.y), uv, withAlpha(colour, side ? 0 : rows[row].strength * alpha));
            }
        }
        for (int row = 0; row + 1 < count; ++row) {
            for (int i = 0; i < 3; ++i) {
                const int a = first + row * 4 + i;
                for (int index_ : {a, a + 1, a + 5, a, a + 5, a + 4}) dl.PrimWriteIdx(static_cast<ImDrawIdx>(index_));
            }
        }
    }
};

inline void drawArtRibbon(ImDrawList& dl, const CrescentArt& art, size_t index, const Crescent& arc, float width,
                          const RibbonLook& look, float share, const Gauge* gauge, bool flash, float alpha,
                          float s) {
    if (alpha <= 0) return;
    const bool blocked = gauge && gauge->phase == Phase::Blocked;
    const bool ready = gauge && gauge->ready();
    const ImVec2 middle(arc.centreX + arc.side * arc.radius, arc.centreY);
    const ArtBrush brush{dl, art, index, arc, middle, s, alpha};
    const float length = 2 * arc.half * arc.radius / s;
    const float half = width * 0.5f - 2.5f;  // the channel inside the frame, as the art has it

    if (ready) brush.piece(Part::Glow, flash ? 1.0f : 0.8f);
    if (ready && flash) brush.piece(Part::Glow);
    brush.piece(Part::Empty);
    if (share > 0) {
        const float level = std::min(share, 1.0f) * length;
        const Piece& liquid = art.map.at(index, blocked ? Part::Locked : Part::Full);
        std::array<ArtBrush::Row, Ribbon::kSegments + 8> rows{};
        int count = 0;
        const float top = share >= 1 ? length + 1.0f : level;
        for (float along = -1; along < top - 0.6f; along += length / Ribbon::kSegments) {
            rows[count++] = {along, 1};
        }
        rows[count++] = {top - 0.3f, 1};
        rows[count++] = {top + 0.3f, 0};
        brush.channel(rows.data(), count, half + 1, IM_COL32_WHITE, &liquid);
        if (!blocked) {
            const auto line = [&](float reach, float soft, ImU32 colour, float strength) {
                ArtBrush::Row r[4] = {{level - reach - soft, 0}, {level - reach, strength},
                                      {level + reach, strength}, {level + reach + soft, 0}};
                for (auto& row : r) row.along = std::clamp(row.along, 0.0f, length);
                brush.channel(r, 4, half, colour, nullptr);
            };
            ArtBrush::Row gleam[9];
            for (int i = 0; i < 9; ++i) {
                const float below = 28.0f * static_cast<float>(8 - i) / 8;
                gleam[i] = {std::max(level - below, 0.0f), i == 0 ? 0 : 0.62f * std::exp(-below / 7.5f)};
            }
            brush.channel(gleam, 9, half, look.light, nullptr);
            line(2.9f, 0.9f, IM_COL32(5, 5, 5, 255), 0.5f);
            line(1.4f, 0.6f, IM_COL32(236, 246, 252, 255), 1);
        }
    }
    brush.piece(Part::Frame);
    if (gauge || index == 1 || index == 2) {
        brush.piece(blocked ? Part::Lock : ready ? Part::Ready : Part::Wait);
        // Up while a cast grows, down while a channel runs out.
        if (gauge && gauge->casting()) brush.piece(gauge->phase == Phase::Casting ? Part::Up : Part::Down);
    }
}

// Borrow the unit portrait for one frame. Its corners are transparent only in
// the widget renderer, so clip the same square to a circle here too.
inline void drawMedallion(ImDrawList& dl, const TargetInfo& info, ImVec2 c, float s) {
    const ImU32 shadow = IM_COL32(17, 13, 14, 255);
    const ImU32 trim = info.rank == 2 || info.rank == 4 ? IM_COL32(185, 211, 224, 255)
                                                       : IM_COL32(229, 181, 100, 255);
    const auto disc = [&](ImVec2 centre, float r, ImU32 colour) {
        dl.AddCircleFilled(centre, r*s, colour, 48);
    };
    if (info.rank >= 1 && info.rank <= 3) {
        for (int i = -1; i <= 1; ++i) {
            const float x = c.x + i * 13 * s;
            const float y = c.y - (i == 0 ? 25 : 21) * s;
            dl.AddTriangleFilled({x-7*s,y}, {x+i*6*s,y-10*s}, {x+7*s,y}, trim);
        }
    }
    disc(c, 28, shadow);
    disc(c, 26, trim);
    disc(c, 24, IM_COL32(63, 43, 26, 255));
    disc(c, 22, IM_COL32(27, 30, 37, 255));
    if (info.portrait) {
        const float r = 22*s;
        dl.AddImageRounded(static_cast<ImTextureID>(info.portrait), {c.x-r,c.y-r}, {c.x+r,c.y+r},
                           {0.085f,0.085f}, {0.915f,0.915f}, IM_COL32_WHITE, r);
    } else {
        disc({c.x,c.y-6*s}, 8, trim);
        dl.AddTriangleFilled({c.x-14*s,c.y+11*s}, {c.x,c.y-3*s}, {c.x+14*s,c.y+11*s}, trim);
    }
    const ImVec2 badge(c.x-18*s, c.y+18*s);
    disc(badge, 15, shadow);
    disc(badge, 13.5f, trim);
    disc(badge, 12, shadow);
    char level[8] = "?";
    if (info.rank == 3) std::snprintf(level, sizeof(level), "??");
    else if (info.level && info.level < 256) std::snprintf(level, sizeof(level), "%u", info.level);
    const float size = (info.level > 99 ? 12.0f : 16.0f)*s;
    ImFont* font = ImGui::GetFont();
    const float width = font->CalcTextSizeA(size, FLT_MAX, 0, level).x;
    dl.AddText(font, size, {badge.x-width*0.5f,badge.y-size*0.5f}, IM_COL32(255,233,164,255), level);
    if (info.reaction >= 5) {
        const ImVec2 cross(c.x-18*s, c.y-18*s);
        disc(cross, 8, shadow);
        dl.AddLine({cross.x-5*s,cross.y}, {cross.x+5*s,cross.y}, IM_COL32_WHITE, 3*s);
        dl.AddLine({cross.x,cross.y-5*s}, {cross.x,cross.y+5*s}, IM_COL32_WHITE, 3*s);
    }
}

// The target's name and health in an aged brass frame, to go with the ribbons'
// silver and bone. The same place and size as the plate of A and B.
inline void drawPlate(ImDrawList& dl, const Display& d, float x, float y, float s) {
    if (!d.target) return;
    constexpr ImU32 ink = IM_COL32(14, 10, 10, 255), dark = IM_COL32(92, 62, 30, 255),
                    brass = IM_COL32(178, 134, 72, 255), light = IM_COL32(240, 208, 140, 255);
    const float half = targetHalfWidth(d, s), tall = 16 * s;
    const ImVec2 lo(x - half, y - tall), hi(x + half, y + tall);
    // A pointed tip at each end, the frame's own lines running into it.
    for (const float side : {-1.0f, 1.0f}) {
        if (side < 0 && d.info.view == TargetView::Plate) continue;
        const float edge = x + side * half;
        const auto at = [&](float out, float up) { return ImVec2(edge + side * out * s, y - up * s); };
        const auto tip = [&](float grow, ImU32 colour) {
            const ImVec2 points[] = {at(-4, 16 + grow), at(4, 11 + grow), at(24 + grow * 1.6f, 0),
                                     at(4, -11 - grow), at(-4, -16 - grow)};
            dl.AddConvexPolyFilled(points, 5, colour);
        };
        tip(4, ink);
        tip(2, brass);
        tip(-2, dark);
        const auto gem = [&](float r, ImU32 colour) {
            dl.AddQuadFilled(at(11 - r, 0), at(11, r), at(11 + r, 0), at(11, -r), colour);
        };
        gem(6.5f, ink);
        gem(5, light);
        gem(3, IM_COL32(150, 30, 24, 255));
    }
    const auto grown = [&](float by) {
        return std::pair(ImVec2(lo.x - by * s, lo.y - by * s), ImVec2(hi.x + by * s, hi.y + by * s));
    };
    const auto [outLo, outHi] = grown(4);
    const auto [rimLo, rimHi] = grown(3);
    dl.AddRectFilled(outLo, outHi, ink, 3 * s);
    dl.AddRectFilledMultiColor(rimLo, rimHi, light, light, dark, dark);
    dl.AddRectFilled(lo, hi, IM_COL32(24, 15, 18, 255));
    if (d.health > 0) {
        const float end = lo.x + 2 * half * d.health;
        ImU32 top = IM_COL32(196, 50, 30, 255), low = IM_COL32(92, 13, 14, 255);
        targetColours(d.info, top, low);
        dl.AddRectFilledMultiColor(lo, ImVec2(end, hi.y), top, top, low, low);
        if (d.health < 1) dl.AddLine(ImVec2(end, lo.y), ImVec2(end, hi.y), IM_COL32(255, 190, 150, 255), 1.5f * s);
    }
    dl.AddRect(lo, hi, IM_COL32(0, 0, 0, 150), 0, 0, 1.5f * s);

    const float fontSize = 20 * s;
    ImFont* font = ImGui::GetFont();
    const auto width = [&](const std::string& value) {
        return font->CalcTextSizeA(fontSize, FLT_MAX, 0, value.c_str()).x;
    };
    const auto text = [&](float left, const std::string& value) {
        const ImVec2 at(left, y - 10 * s);
        dl.AddText(font, fontSize, ImVec2(at.x + 1.5f * s, at.y + 1.5f * s), IM_COL32_BLACK, value.c_str());
        dl.AddText(font, fontSize, at, IM_COL32(255, 248, 220, 255), value.c_str());
    };
    char percent[16] = "?";
    if (d.health >= 0) std::snprintf(percent, sizeof(percent), "%d%%", static_cast<int>(std::ceil(d.health * 100)));
    const float right = hi.x - 10 * s - width(percent);
    text(right, percent);
    text(lo.x + 10 * s, fitName(d.name, right - 12 * s - (lo.x + 10 * s), width));
}

// One row under the plate. Whose effect it is shows in the frame's colour and
// its shape: thick gold for the player's own, thin red for another's, green
// with a peak on top for what helps the target.
inline void drawEffects(ImDrawList& dl, const Effects& effects, float x, float top, float s) {
    if (effects.count == 0) return;
    constexpr float kSize = 36, kGap = 7, kGroup = 18;
    const auto gap = [&](size_t i) {
        return effects.shown[i].kind == effects.shown[i - 1].kind ? kGap : kGroup;
    };
    char more[8] = "";
    if (effects.more) std::snprintf(more, sizeof(more), "+%d", static_cast<int>(std::min<size_t>(effects.more, 99)));
    const float fontSize = 20 * s;
    ImFont* font = ImGui::GetFont();
    const float tail = effects.more ? 10 * s + font->CalcTextSizeA(fontSize, FLT_MAX, 0, more).x : 0;
    float width = kSize * s * static_cast<float>(effects.count) + tail;
    for (size_t i = 1; i < effects.count; ++i) width += gap(i) * s;
    const auto text = [&](ImVec2 at, const char* value) {
        for (const ImVec2 off : {ImVec2(-1, 0), ImVec2(1, 0), ImVec2(0, -1), ImVec2(0, 1), ImVec2(1.5f, 1.5f)}) {
            dl.AddText(font, fontSize, ImVec2(at.x + off.x * s, at.y + off.y * s), IM_COL32_BLACK, value);
        }
        dl.AddText(font, fontSize, at, IM_COL32(255, 248, 220, 255), value);
    };
    float left = x - width * 0.5f;
    for (size_t i = 0; i < effects.count; ++i) {
        const Effect& effect = effects.shown[i];
        if (i) left += gap(i) * s;
        const ImVec2 lo(left, top), hi(left + kSize * s, top + kSize * s);
        const ImVec2 middle((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
        const bool mine = effect.kind == Effect::Kind::Mine, buff = effect.kind == Effect::Kind::Buff;
        const ImU32 colour = mine ? IM_COL32(255, 205, 92, 255) : buff ? IM_COL32(112, 214, 104, 255)
                                                                       : IM_COL32(206, 66, 52, 255);
        const float rim = (mine ? 3.0f : 2.0f) * s;
        dl.AddRectFilled(ImVec2(lo.x - rim - s, lo.y - rim - s), ImVec2(hi.x + rim + s, hi.y + rim + s),
                         IM_COL32(10, 8, 10, 230), 3 * s);
        if (effect.texture) {
            // The edge of an icon is its own painted border.
            dl.AddImage(static_cast<ImTextureID>(effect.texture), lo, hi, ImVec2(0.07f, 0.07f), ImVec2(0.93f, 0.93f));
        } else {
            dl.AddRectFilled(lo, hi, IM_COL32(58, 52, 56, 255));
            dl.AddCircle(middle, 7 * s, IM_COL32(150, 140, 140, 255), 20, 2 * s);
        }
        if (effect.left >= 0 && effect.left < 1) {
            // The time that has gone is dark, clockwise from the top.
            constexpr float kTurn = 6.28318531f;
            constexpr int kSteps = 48;
            const float gone = 1 - effect.left;
            const int steps = std::max(1, static_cast<int>(std::ceil(gone * kSteps)));
            dl.PushClipRect(lo, hi, true);
            const ImVec2 white = ImGui::GetFontTexUvWhitePixel();
            const ImU32 shade = IM_COL32(0, 0, 0, 165);
            dl.PrimReserve(steps * 3, steps + 2);
            const auto first = static_cast<ImDrawIdx>(dl._VtxCurrentIdx);
            dl.PrimWriteVtx(middle, white, shade);
            for (int k = 0; k <= steps; ++k) {
                const float turn = kTurn * gone * static_cast<float>(k) / static_cast<float>(steps);
                dl.PrimWriteVtx(ImVec2(middle.x + std::sin(turn) * kSize * s, middle.y - std::cos(turn) * kSize * s),
                                white, shade);
            }
            for (int k = 0; k < steps; ++k) {
                for (int index : {0, k + 1, k + 2}) dl.PrimWriteIdx(static_cast<ImDrawIdx>(first + index));
            }
            dl.PopClipRect();
        }
        dl.AddRect(ImVec2(lo.x - rim * 0.5f, lo.y - rim * 0.5f), ImVec2(hi.x + rim * 0.5f, hi.y + rim * 0.5f), colour,
                   2 * s, 0, rim);
        if (buff) {
            dl.AddTriangleFilled(ImVec2(middle.x - 8 * s, lo.y - rim), ImVec2(middle.x, lo.y - rim - 7 * s),
                                 ImVec2(middle.x + 8 * s, lo.y - rim), colour);
        }
        if (effect.count > 1) {
            char count[8];
            std::snprintf(count, sizeof(count), "%d", static_cast<int>(effect.count));
            const float w = font->CalcTextSizeA(fontSize, FLT_MAX, 0, count).x;
            text(ImVec2(hi.x - w - 1 * s, hi.y - fontSize + 2 * s), count);
        }
        left = hi.x;
    }
    if (effects.more) text(ImVec2(left + 10 * s, top + (kSize * s - fontSize) * 0.5f), more);
}

inline bool followsHead() {
    static const bool head = [] {
        const char* v = std::getenv("WOWEE_VR_COMBAT_HUD_FOLLOW");
        return std::string_view(v ? v : "") != "panel";
    }();
    return head && system().headPictureUsable();
}

// Drawn before the interface, so that its windows cover the ribbons.
inline void renderCrescents(const Display& d, double now, rendering::VkContext* ctx) {
    static const float scale = static_cast<float>(core::envIntClamped("WOWEE_VR_COMBAT_HUD_SCALE", 100, 50, 130)) / 100;
    // Both pairs towards the middle, in percent of the panel's width.
    static const float inset = static_cast<float>(core::envIntClamped("WOWEE_VR_COMBAT_HUD_INSET", 0, -6, 12)) / 100;
    static const bool numbers = core::envFlagEnabled("WOWEE_VR_COMBAT_HUD_PERCENT");
    static constexpr float kMiddle[4] = {0.12f, 0.17f, 0.17f, 0.12f};
    static constexpr float kHeight[4] = {0.58f, 0.50f, 0.50f, 0.58f};
    static constexpr float kWidth[4] = {45, 30, 30, 45};
    static std::array<Ribbon, 4> ribbons;
    static std::array<Crescent, 4> drawn;  // the art keeps its shape on any window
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
        for (size_t i = 0; i < ribbons.size(); ++i) {
            const float side = i < 2 ? -1.0f : 1.0f;
            const float x = i < 2 ? kMiddle[i] + inset : 1 - kMiddle[i] - inset;
            ribbons[i].place(Crescent::make(x * size.x, y, kHeight[i] * scale * size.y, side), kWidth[i] * scale * s);
            drawn[i] = Crescent::make(x * size.x, y, kHeight[i] * scale * 1020 * s, side);
        }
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
    const CrescentArt* art = crescentArt(ctx);
    const VkDescriptorSet texture = art ? art->texture : VK_NULL_HANDLE;
    const auto draw = [&](ImDrawList& dl) {
        if (art) dl.PushTexture(reinterpret_cast<ImTextureID>(texture));
        for (size_t i = 0; i < ribbons.size(); ++i) {
            // Going, a ribbon keeps its last filling and says nothing of readiness.
            const bool shown = gauges[i] ? gauges[i]->phase != Phase::Hidden : values[i] >= 0;
            const Gauge* gauge = shown ? gauges[i] : nullptr;
            if (art) {
                drawArtRibbon(dl, *art, i, drawn[i], kWidth[i], kLooks[i], last[i], gauge, flashes[i],
                              fades[i].alpha, s * scale);
            } else {
                drawRibbon(dl, ribbons[i], kLooks[i], last[i], gauge, flashes[i], fades[i].alpha, s * scale);
            }
        }
        if (art) dl.PopTexture();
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
        if (sheet.IdxBuffer.Size > 0) system().setHeadPicture(sheet, size.x, size.y, texture);
        // Without a headset the window shows both, one over the other.
        if (system().fakeHeadset()) draw(panel);
    } else {
        draw(panel);
    }
    if (numbers) {
        // For checking only, and always on the panel: the sheet has no font.
        for (size_t i = 0; i < ribbons.size(); ++i) {
            const Point end = ribbons[i].arc.at(0);
            const float k = s * scale;
            drawPercent(panel, ImVec2(end.x - ribbons[i].arc.side * 6 * k, end.y + 34 * k), last[i],
                        withAlpha(kLooks[i].light, fades[i].alpha), fades[i].alpha, k);
        }
    }
    if (d.info.view == TargetView::Frame || d.info.view == TargetView::Dialog) return;
    static const bool plain = !core::envFlagEnabled("WOWEE_VR_COMBAT_HUD_ART", true);
    (plain ? drawTarget : drawPlate)(panel, d, screen.x * 0.5f, screen.y * 0.102f, plate);
    if (d.target && d.info.view == TargetView::Plate)
        drawMedallion(panel, d.info, {screen.x * 0.5f - targetHalfWidth(d, plate) - 26*plate,
                                      screen.y * 0.102f}, 1.16f*plate);
    if (d.target) drawEffects(panel, d.effects, screen.x * 0.5f, screen.y * 0.102f + 34 * plate, plate);
}

} // namespace wowee::xr::combat
