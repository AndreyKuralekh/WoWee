#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace wowee::xr {

// Snapshot only. The practice gesture never dispatches an item use.
struct BeltPotion {
    uint32_t item = 0, spell = 0, count = 0, level = 0, category = 0, seconds = 0;
    bool operator==(const BeltPotion&) const = default;
};
struct BeltStock {
    std::array<BeltPotion,2> slots{};
    bool pending = false;
    bool operator==(const BeltStock&) const = default;
};

struct BeltEffect {
    bool mana = false, life = false;
    void add(uint32_t effect, uint32_t power) {
        mana |= effect == 30 && power == 0; // Energize, mana only
        life |= effect == 10;               // Instant heal
    }
};

template<class Game, class Resolve>
BeltStock readBeltStock(const Game& game, Resolve resolve) {
    BeltStock stock;
    const auto& bags = game.getInventory();
    const auto visit = [&](const auto& slot) {
        if (slot.empty()) return;
        const auto id = slot.item.itemId;
        const auto* info = game.getItemInfo(id);
        if (!info || !info->valid) {
            stock.pending = true;
            return;
        }
        if (info->itemClass != 0 || info->subClass != 1 ||
            info->requiredLevel > game.getPlayerLevel()) return;
        BeltEffect effects;
        uint32_t use = 0, category = 0;
        for (const auto& sp : info->spells) {
            if (sp.spellId == 0 || sp.spellTrigger != 0) continue;
            const auto effect = resolve(sp.spellId);
            if (effect.mana || effect.life) {
                use = sp.spellId;
                category = sp.spellCategory;
                effects.mana |= effect.mana;
                effects.life |= effect.life;
            }
        }
        // Never double-count a mixed restoration potion.
        if (effects.mana == effects.life) return;
        auto& best = stock.slots[effects.life ? 1 : 0];
        if (!best.item || info->itemLevel > best.level ||
            (info->itemLevel == best.level && id < best.item))
            best = {id, use, 0, info->itemLevel, category};
    };
    for (int i=0;i<bags.getBackpackSize();++i) visit(bags.getBackpackSlot(i));
    for (int bag=0;bag<bags.NUM_BAG_SLOTS;++bag)
        for (int i=0;i<bags.getBagSize(bag);++i) visit(bags.getBagSlot(bag,i));

    const auto& timers = game.getSpellCooldowns();
    for (auto& p : stock.slots) {
        if (!p.item) continue;
        p.count = bags.countItem(p.item);
        auto it = timers.find(p.spell);
        if (it!=timers.end() && std::isfinite(it->second) && it->second>0)
            p.seconds = static_cast<uint32_t>(std::ceil(std::min(it->second,86400.f)));
    }
    // The server may override Spell.dbc per item. Check the cache even for a
    // potion whose last stack has disappeared, but never start a local timer.
    if (!timers.empty() && (stock.slots[0].category || stock.slots[1].category)) {
        for (const auto& [id, info] : game.getItemInfoCache()) {
            if (!info.valid || info.itemClass!=0 || info.subClass!=1) continue;
            for (const auto& sp : info.spells) {
                if (sp.spellTrigger!=0 || !sp.spellCategory || sp.categoryCooldownMs<=0) continue;
                const auto it = timers.find(sp.spellId);
                if (it==timers.end() || !(it->second>0) || !std::isfinite(it->second)) continue;
                const float elapsed=std::max(0.f,game.getSpellCooldownTotal(sp.spellId)-it->second);
                const float shared=std::min(it->second,sp.categoryCooldownMs/1000.f-elapsed);
                if (!(shared>0)) continue;
                for (auto& p : stock.slots)
                    if (p.category==sp.spellCategory)
                        p.seconds=std::max(p.seconds,static_cast<uint32_t>(std::ceil(shared)));
            }
        }
    }
    return stock;
}
} // namespace wowee::xr
