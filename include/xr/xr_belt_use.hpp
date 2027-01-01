#pragma once

#include "xr/xr_belt.hpp"
#include "xr/xr_belt_stock.hpp"
#include <chrono>
#include <utility>

namespace wowee::xr {

// Opt in explicitly. A simulator, replay or visual probe can never send an item use.
inline bool beltUseEnabled() {
    static const bool enabled=[] {
        const auto on=[](const char* key) {
            const char* value=std::getenv(key);
            return value && std::string_view(value)=="1";
        };
        return on("WOWEE_VR_BELT_USE") && beltMode()!=BeltMode::Off &&
               on("WOWEE_VR_BELT_STOCK") && on("WOWEE_VR_BELT_GLASS") &&
               !on("WOWEE_VR_FAKE") && !on("WOWEE_VR_BELT_USE_PREVIEW") &&
               !on("WOWEE_VR_BELT_PROBE") && !on("WOWEE_VR_BELT_STOCK_DEMO");
    }();
    return enabled;
}

struct BeltStack {
    uint64_t player=0, guid=0;
    uint32_t item=0, spell=0, count=0, durationMs=0;
    int bag=-1, index=-1;
    bool operator==(const BeltStack&) const = default;
};

// Choose one exact stack, in the same order as the read-only inventory scan.
// No fallback to another GUID if the bag cache and slot disagree.
template<class Game>
BeltStack findBeltStack(const Game& game, const BeltPotion& p) {
    if (!p.item || !p.count || !game.getPlayerGuid()) return {};
    const auto* info=game.getItemInfo(p.item);
    if (!info || !info->valid || info->itemClass!=0 || info->subClass!=1 ||
        info->requiredLevel>game.getPlayerLevel() || p.category!=4) return {};
    uint32_t duration=0;
    for (const auto& sp : info->spells) {
        if (!sp.spellId || (sp.spellTrigger!=0 && sp.spellTrigger!=5)) continue;
        if (duration || sp.spellTrigger!=0 || sp.spellId!=p.spell ||
            sp.spellCategory!=4 || sp.categoryCooldownMs<=0) return {};
        duration=static_cast<uint32_t>(sp.categoryCooldownMs);
    }
    if (!duration || !game.isSpellKnownToClient(p.spell) ||
        game.getSpellImplicitTargetA(p.spell)!=1 || game.getSpellTargetFlags(p.spell)!=0) return {};
    const auto& inv=game.getInventory();
    for (int bag=-1;bag<inv.NUM_BAG_SLOTS;++bag) {
        const int size=bag<0 ? inv.getBackpackSize() : inv.getBagSize(bag);
        for (int i=0;i<size;++i) {
            const auto& item=(bag<0 ? inv.getBackpackSlot(i) : inv.getBagSlot(bag,i)).item;
            if (item.itemId!=p.item) continue;
            const uint64_t guid=bag<0 ? game.getBackpackItemGuid(i) : game.getBagItemGuid(bag,i);
            if (!guid || guid!=item.guid || !item.stackCount || (item.bindType==3 && !item.soulbound)) return {};
            return {game.getPlayerGuid(),guid,p.item,p.spell,item.stackCount,duration,bag,i};
        }
    }
    return {};
}

// All transitions run on the game thread. Use a monotonic clock for network
// timeouts, independent of the predicted XR display time used by the gesture.
struct BeltUse {
    using Clock=std::chrono::steady_clock;
    using Time=Clock::time_point;
    enum class Reply { None, Success, Failed, Timeout };
    struct Receipt {
        Reply result=Reply::None;
        int hand=-1;
        int64_t grip=0;
    };
    uint64_t player=0;
    BeltStack picked{}, request{};
    int hand=-1;
    int64_t grip=0;
    bool pending=false, timedOut=false, combatLock=false, sawCooldown=false;
    Time deadline{}, until{};
    Receipt receipt{};

    void sync(uint64_t guid, bool combat, Time now) {
        if (player!=guid) { *this={}; player=guid; }
        if (pending && now>=deadline) {
            finish(Reply::Timeout);
            // The stock may already have been consumed. Do not retry the same
            // GUID during the potion window while the outcome is uncertain.
            timedOut=true;
            if (!sawCooldown) until=now+std::chrono::milliseconds(request.durationMs);
        }
        // Normally the server sends COOLDOWN_EVENT on leaving combat. If
        // that packet was missed, do not advertise readiness immediately.
        if (combatLock && !combat) startCooldown(now);
    }
    void startCooldown(Time now) {
        combatLock=false;
        until=now+std::chrono::milliseconds(request.durationMs);
    }
    int display(Time now) const {
        if (pending || combatLock || (timedOut && !sawCooldown && now<until)) return -1;
        return now>=until ? 0 : int(std::chrono::ceil<std::chrono::seconds>(until-now).count());
    }
    void finish(Reply result) {
        pending=false;
        receipt={result,hand,grip};
    }
    Receipt poll() { return std::exchange(receipt,Receipt{}); }

    // Consume the pickup token on every attempt, including refusals.
    template<class Game>
    const char* sip(Game& game, BeltStack current, bool safe, bool needsResource,
                    uint32_t seconds, int side, int64_t taken, Time now) {
        const auto token=std::exchange(picked,BeltStack{});
        if (!safe) return "busy";
        if (pending || display(now)!=0 || seconds) return "locked";
        if (!token.guid || token!=current || current.player!=player || player!=game.getPlayerGuid())
            return "stack_changed";
        if (!needsResource) return "resource_full";
        request=current;
        hand=side;
        grip=taken;
        pending=true;
        timedOut=false;
        sawCooldown=false;
        deadline=now+std::chrono::seconds(4);
        if (request.bag<0) game.useItemBySlot(request.index,false,player);
        else game.useItemInBag(request.bag,request.index,false,player);
        return nullptr;
    }
    void spellGo(uint64_t who, uint64_t item, uint32_t spell, bool hitSelf, bool combat, Time now) {
        if ((!pending && !timedOut) || who!=player || request.guid!=item || request.spell!=spell) return;
        // A late acknowledgement still affects availability, never a subsequent grip.
        if (!hitSelf) { failed(who,spell); return; }
        if (!sawCooldown) {
            if (combat) combatLock=true;
            else startCooldown(now);
        }
        if (pending) finish(now>=deadline ? Reply::Timeout : Reply::Success);
        timedOut=false;
    }
    void failed(uint64_t who, uint32_t spell) {
        if (player!=who || request.spell!=spell) return;
        if (pending) finish(Reply::Failed);
        if (timedOut && !sawCooldown) until={};
        timedOut=false;
    }
    void cooldown(uint64_t who, uint32_t spell, Time now) {
        if (!who || player!=who || !request.guid || request.spell!=spell || sawCooldown) return;
        sawCooldown=true;
        startCooldown(now);
    }
};

inline BeltUse& beltUse() { static BeltUse state; return state; }
} // namespace wowee::xr
