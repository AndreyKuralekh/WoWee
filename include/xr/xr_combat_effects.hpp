#pragma once

// What fits on the target plate of combat layout C: how much of the name, which
// of the unit's auras and in what order. Pure: the picture is elsewhere.

#include "game/spell_defines.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace wowee::xr::combat {

struct Effect {
    enum class Kind : uint8_t { Mine, Debuff, Buff };  // in the order they are shown
    uint32_t spellId = 0;
    Kind kind = Kind::Mine;
    uint8_t count = 0;
    float left = -1;       // the share of its time still to run; negative: no clock
    uint64_t texture = 0;  // an ImTextureID, 0 until the icon is there

    bool operator==(const Effect&) const = default;
};

struct Effects {
    static constexpr size_t kShown = 6;
    std::array<Effect, kShown> shown{};
    size_t count = 0;
    size_t more = 0;  // that did not fit
};

/// The player's own debuffs, then everyone else's, then what helps the unit;
/// by slot within each, so that a renewed effect keeps its place. Two casters'
/// copies of one spell stay two effects.
inline Effects selectEffects(const std::vector<game::AuraSlot>& auras, uint64_t player, uint64_t nowMs) {
    Effects out;
    for (const auto kind : {Effect::Kind::Mine, Effect::Kind::Debuff, Effect::Kind::Buff}) {
        for (const game::AuraSlot& aura : auras) {
            if (aura.isEmpty()) continue;
            const bool harmful = (aura.flags & 0x80) != 0;
            const auto is = !harmful                                    ? Effect::Kind::Buff
                            : player != 0 && aura.casterGuid == player ? Effect::Kind::Mine
                                                                       : Effect::Kind::Debuff;
            if (is != kind) continue;
            const bool timed = aura.durationMs >= 0 && aura.maxDurationMs > 0;
            const int32_t left = timed ? aura.getRemainingMs(nowMs) : -1;
            if (timed && left <= 0) continue;  // run out; the server's word is on its way
            if (out.count == Effects::kShown) {
                ++out.more;
                continue;
            }
            Effect& effect = out.shown[out.count++];
            effect.spellId = aura.spellId;
            effect.kind = kind;
            effect.count = aura.charges;
            if (timed) {
                effect.left = std::clamp(static_cast<float>(left) / static_cast<float>(aura.maxDurationMs), 0.0f, 1.0f);
            }
        }
    }
    return out;
}

/// The name, or as many whole letters of it as fit with an ellipsis. `width`
/// measures a UTF-8 string.
template <typename Measure>
std::string fitName(const std::string& name, float room, const Measure& width) {
    if (width(name) <= room) return name;
    std::string cut = name;
    while (!cut.empty()) {
        while (cut.size() > 1 && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80) cut.pop_back();
        cut.pop_back();
        while (!cut.empty() && cut.back() == ' ') cut.pop_back();
        if (width(cut + "...") <= room) break;
    }
    return cut + "...";
}

}  // namespace wowee::xr::combat
