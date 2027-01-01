#pragma once

#include "core/env_flag.hpp"
#include "core/logger.hpp"
#include "xr/xr_combat.hpp"
#include "xr/xr_target_ui.hpp"
#include "xr/xr_combat_effects.hpp"
#include "xr/xr_system.hpp"
#include <imgui.h>
#include <cmath>
#include <cstdio>
#include <string>

namespace wowee::xr::combat {

inline Layout layout() {
    static const auto value = [] {
        const char* key = std::getenv("WOWEE_VR_COMBAT_HUD");
        return parseLayout(key ? key : "");
    }();
    return value;
}

struct Display {
    std::string name;
    float health = -1;
    uint64_t target = 0;
    uint32_t spellId = 0;
    Gauge spell, weapon;
    // The player's own, layout C. Negative: not known, or not this resource.
    float mana = -1, vitality = -1;
    Effects effects;  // the target's, layout C
    TargetInfo info;
};

inline const char* label(Phase p) {
    switch (p) {
    case Phase::Waiting: return "wait";
    case Phase::Casting: return "cast";
    case Phase::Channeling: return "channel";
    case Phase::Ready: return "ready";
    case Phase::Blocked: return "blocked";
    default: return "off";
    }
}

// Never feeds input to the game. Exercise boundary states even on an idle server.
inline Display sample(double time) {
    Display d;
    if (time < 2.0) return d;
    d.name = "Тренировочная цель";
    d.health = 0.71f;
    d.target = 1;
    if (singleTarget()) {
        d.info.view = TargetView::Plate;
        d.info.sample = true;
        d.info.encounter = true;
        d.info.level = time < 6.2 ? 30 : 32;
        d.info.rank = time < 6.2 ? 0 : 1;
        d.info.reaction = time < 6.2 ? 2 : time < 8.9 ? 4 : 5;
    }
    d.spellId = 133;
    d.mana = 0.90f;
    d.vitality = 0.60f;
    // Fireball, Frostbolt, Rend, Demoralizing Shout, Fortitude, Battle Shout, Might.
    const auto aura = [&](uint32_t spell, uint8_t flags, uint64_t caster, uint8_t count, int32_t ms) {
        game::AuraSlot a;
        a.spellId = spell;
        a.flags = flags;
        a.casterGuid = caster;
        a.charges = count;
        a.durationMs = a.maxDurationMs = ms;
        return a;
    };
    std::vector<game::AuraSlot> auras = {aura(1243, 0, 2, 0, -1), aura(133, 0x80, 1, 0, 16000),
                                         aura(772, 0x80, 2, 0, 12000)};
    if (time < 6.2) {
        auras.insert(auras.end(), {aura(116, 0x80, 1, 3, 9000), aura(1160, 0x80, 2, 0, -1),
                                   aura(6673, 0, 2, 2, 30000), aura(19740, 0, 2, 0, -1)});
    }
    if (time >= 6.2) d.name = "Осквернённый страж Сумеречного леса";
    if (time < 8.9) d.effects = selectEffects(auras, 1, static_cast<uint64_t>((time - 2.0) * 1000));
    if (time < 3.5) {
        d.spell = cast(0.75f, false);
        d.weapon = swing(0.30f, true);
    } else if (time < 6.2) {
        const float value = time < 4.8 ? 0.95f : 0.99f;
        d.spell = d.weapon = {Phase::Waiting, value};
    } else if (time < 7.6) {
        d.spell = d.weapon = {Phase::Ready, 1};
    } else if (time < 8.9) {
        d.spell = d.weapon = {Phase::Blocked, 1};
    } else if (time < 10.3) {
        d.spell = cast(0.63f, true);
        d.weapon = swing(1, true);
    } else if (time < 11.7 || time > 13.0) {
        d.spell = {Phase::Blocked, 1};
        d.weapon = swing(0.45f, true);
    } else {  // the target lost in the middle of a fight
        d.target = 0;
        d.effects = {};
        d.name.clear();
        d.health = -1;
        d.mana = 0;
    }
    return d;
}

inline void drawGauge(ImDrawList& dl, ImVec2 centre, float s, Gauge gauge, bool sword,
                      bool flash, Layout mode) {
    if (gauge.phase == Phase::Hidden) return;
    const auto point = [&](float x, float y) { return ImVec2(centre.x + x*s, centre.y + y*s); };
    constexpr ImU32 gold = IM_COL32(222, 174, 94, 255);
    constexpr ImU32 ink = IM_COL32(16, 12, 20, 247);
    const ImU32 tint = sword ? IM_COL32(255, 111, 58, 255) : IM_COL32(82, 204, 255, 255);
    const ImU32 light = IM_COL32(255, 247, 200, 255);
    const bool blocked = gauge.phase == Phase::Blocked;
    const bool full = gauge.ready();
    const ImU32 colour = blocked ? gold : full ? light : tint;
    const bool arc = mode == Layout::Arcs || gauge.casting();
    const float radius = arc ? 28.0f : 22.0f;
    if (flash) dl.AddCircleFilled(centre, (radius + 11)*s, IM_COL32(255, 226, 150, 120), 48);
    dl.AddCircleFilled(centre, (radius + 3)*s, ink, 48);
    dl.AddCircle(centre, (radius + 3)*s, full ? light : gold, 48, (full ? 2.5f : 1.2f)*s);
    if (arc) {
        constexpr float halfPi = 1.57079633f;
        dl.AddCircle(centre, (radius - 3)*s, IM_COL32(67, 61, 65, 255), 48, 5*s);
        if (gauge.arc() > 0) {
            dl.PathArcTo(centre, (radius - 3)*s, -halfPi, halfPi*(4*gauge.arc()-1), 48);
            dl.PathStroke(colour, 0, 5*s);
        }
    }
    if (blocked) {
        dl.AddCircle(point(0,-5), 7*s, gold, 20, 3*s);
        dl.AddRectFilled(point(-10,-3), point(10,11), gold, 2*s);
        dl.AddCircleFilled(point(0,3), 2*s, ink);
        return;
    }
    // Outline while waiting, bright solid star or blade only on readiness.
    const auto facet = [&](ImVec2 a, ImVec2 b, ImVec2 c) {
        if (full) dl.AddTriangleFilled(a,b,c,colour);
        else dl.AddTriangle(a,b,c,colour,1.5f*s);
    };
    if (full) dl.AddCircleFilled(centre, 17*s, sword ? IM_COL32(167, 48, 18, 255) : IM_COL32(15, 99, 167, 255), 32);
    if (sword) {
        facet(point(-7,2), point(12,-12), point(-2,7));
        dl.AddLine(point(-11,0), point(0,11), colour, 3*s);
        dl.AddLine(point(-5,5), point(-11,11), colour, 3*s);
    } else {
        for (int sign : {-1,1}) {
            const float r = static_cast<float>(sign);
            facet(point(-4,0), point(0,15*r), point(4,0));
            facet(point(0,-4), point(13*r,0), point(0,4));
        }
    }
}

struct Flash { bool spell = false, weapon = false; };

// Once per frame, whichever layout draws.
inline Flash updateSignals(const Display& d, double now) {
    static Signal left, right;
    const bool changed = left.previous != d.spell.phase || right.previous != d.weapon.phase ||
                         left.target != d.target || left.action != d.spellId;
    const bool star = left.update(d.spell, d.spellId, d.target, now);
    const bool blade = right.update(d.weapon, 0, d.target, now);
    if (changed) LOG_INFO("VR combat: ", layoutName(layout()),
                          " spell=", label(d.spell.phase), " weapon=", label(d.weapon.phase));
    return {star, blade};
}

inline float targetHalfWidth(const Display& d, float s) {
    if (d.info.view != TargetView::Plate) return 164*s;
    // Reserve the same space for 1% and 100% so taking damage never moves the face.
    const float name = ImGui::GetFont()->CalcTextSizeA(20*s, 1000*s, 0, d.name.c_str()).x;
    return std::clamp((name + 96*s)*0.5f, 164*s, 226*s);
}

inline void targetColours(const TargetInfo& info, ImU32& top, ImU32& low) {
    if (info.view != TargetView::Plate) return;
    if (info.reaction >= 5) {
        top = IM_COL32(31, 150, 83, 255);
        low = IM_COL32(10, 64, 37, 255);
    } else if (info.reaction == 4) {
        top = IM_COL32(210, 153, 32, 255);
        low = IM_COL32(115, 65, 8, 255);
    }
}

inline void drawTarget(ImDrawList& dl, const Display& d, float x, float y, float s) {
    if (d.target) {
        const float half = targetHalfWidth(d, s);
        const ImVec2 lo(x-half,y-16*s), hi(x+half,y+16*s);
        dl.AddRectFilled(lo,hi,IM_COL32(27, 16, 21, 244),6*s);
        if (d.health > 0) {
            const ImVec2 end(lo.x + 2*half*d.health,hi.y);
            ImU32 top = IM_COL32(192,47,26,255), low = IM_COL32(89,12,13,255);
            targetColours(d.info, top, low);
            dl.AddRectFilledMultiColor(lo,end,top,top,low,low);
        }
        dl.AddRect(lo,hi,IM_COL32(233,186,103,255),6*s,0,2*s);
        const float fontSize = 20*s;
        const auto text = [&](ImVec2 at, const char* value) {
            dl.AddText(ImGui::GetFont(),fontSize,ImVec2(at.x+s,at.y+s),IM_COL32_BLACK,value);
            dl.AddText(ImGui::GetFont(),fontSize,at,IM_COL32(255,248,220,255),value);
        };
        dl.PushClipRect(lo,ImVec2(hi.x-72*s,hi.y),true);
        text(ImVec2(lo.x+12*s,y-10*s),d.name.c_str());
        dl.PopClipRect();
        char percent[16] = "?";
        if (d.health >= 0) std::snprintf(percent,sizeof(percent),"%d%%",static_cast<int>(std::ceil(d.health*100)));
        text(ImVec2(hi.x-61*s,y-10*s),percent);
    }
}

// Layouts A and B, over the whole interface.
inline void render(const Display& d, double now) {
    const Layout mode = layout();
    const auto [star, blade] = updateSignals(d, now);
    const auto size = ImGui::GetIO().DisplaySize;
    const float s = std::min(size.x / 1920.0f, size.y / 1020.0f);
    if (s <= 0) return;
    const float x = size.x * 0.5f, y = size.y * 0.102f;
    ImDrawList& dl = *ImGui::GetForegroundDrawList();
    drawTarget(dl, d, x, y, s);
    const float row = d.target ? y+57*s : y;
    const float offset = (mode == Layout::Arcs ? 76.0f : 48.0f)*s;
    drawGauge(dl,ImVec2(x-offset,row),s,d.spell,false,star,mode);
    drawGauge(dl,ImVec2(x+offset,row),s,d.weapon,true,blade,mode);
}

} // namespace wowee::xr::combat
