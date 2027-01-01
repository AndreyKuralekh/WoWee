// Standalone fake inventory and server. Never links the network client.
#include "xr/xr_belt_use.hpp"
#include <cassert>
#include <iostream>

using namespace wowee::xr;
using namespace std::chrono_literals;
using Reply=BeltUse::Reply;

struct Game {
    struct Slot {
        struct Item {
            uint32_t itemId=0, stackCount=0;
            uint64_t guid=0;
            int bindType=0;
            bool soulbound=false;
        } item;
    } backpack{{2455,2,70}}, bag{};
    struct Spell { uint32_t spellId, spellTrigger, spellCategory; int32_t categoryCooldownMs; };
    struct Info {
        bool valid=true;
        uint32_t itemClass=0, subClass=1, requiredLevel=5;
        Spell spells[2]{{437,0,4,60000},{}};
    } info;
    uint32_t target=1, flags=0;
    int sent=0, sentBag=-2;
    static constexpr int NUM_BAG_SLOTS=1;
    const Game& getInventory() const { return *this; }
    int getBackpackSize() const { return 1; }
    int getBagSize(int) const { return 1; }
    const Slot& getBackpackSlot(int) const { return backpack; }
    const Slot& getBagSlot(int,int) const { return bag; }
    uint64_t getBackpackItemGuid(int) const { return 70; }
    uint64_t getBagItemGuid(int,int) const { return 71; }
    const Info* getItemInfo(uint32_t id) const { return id==2455 ? &info : nullptr; }
    uint64_t getPlayerGuid() const { return 42; }
    uint32_t getPlayerLevel() const { return 7; }
    bool isSpellKnownToClient(uint32_t id) const { return id==437; }
    uint32_t getSpellImplicitTargetA(uint32_t) const { return target; }
    uint32_t getSpellTargetFlags(uint32_t) const { return flags; }
    void useItemBySlot(int index,bool bind,uint64_t who) {
        assert(index==0 && !bind && who==42);
        ++sent;
        sentBag=-1;
    }
    void useItemInBag(int b,int index,bool bind,uint64_t who) {
        assert(b==0);
        useItemBySlot(index,bind,who);
        sentBag=b;
    }
};

int main(int argc,char** argv) {
    if (argc>1) return beltUseEnabled()==(std::string_view(argv[1])=="on") ? 0 : 1;
    Game g;
    const BeltPotion potion{2455,437,2,5,4};
    const auto stack=[&] { return findBeltStack(g,potion); };
    const auto original=stack();
    assert(original.guid==70 && original.count==2 && original.durationMs==60000);
    g.backpack.item.guid=71; assert(!stack().guid);
    g.backpack.item.guid=70;
    g.backpack.item.bindType=3; assert(!stack().guid);
    g.backpack.item.bindType=0;
    g.info.spells[1]=g.info.spells[0]; assert(!stack().guid);
    g.info.spells[1]={};
    g.info.spells[0].categoryCooldownMs=-1; assert(!stack().guid);
    g.info.spells[0].categoryCooldownMs=60000;
    g.info.requiredLevel=8; assert(!stack().guid);
    g.info.requiredLevel=5;
    g.flags=2; assert(!stack().guid);
    g.flags=0; g.target=6; assert(!stack().guid);
    g.target=1;
    BeltUse u;
    const BeltUse::Time t{};
    u.sync(42,false,t);
    auto sip=[&](bool safe=true,bool need=true,int seconds=0) {
        return u.sip(g,stack(),safe,need,seconds,1,123,t);
    };
    u.picked=original; assert(sip(false));
    u.picked=original; assert(sip(true,false));
    u.picked=original; assert(sip(true,true,1));
    u.picked=original; g.backpack.item.stackCount=1; assert(sip());
    g.backpack.item.stackCount=2;
    assert(sip() && !g.sent);
    u.picked=stack(); assert(!sip() && g.sent==1 && g.sentBag==-1);
    assert(u.display(t)==-1 && sip() && g.sent==1);
    u.spellGo(41,70,437,true,false,t);
    u.spellGo(42,71,437,true,false,t);
    u.spellGo(42,70,440,true,false,t);
    u.failed(42,440);
    assert(u.pending && u.poll().result==Reply::None);
    u.spellGo(42,70,437,true,true,t);
    const auto r=u.poll();
    assert(r.result==Reply::Success && r.hand==1 && r.grip==123);
    u.spellGo(42,70,437,true,true,t);
    assert(u.poll().result==Reply::None);
    u.sync(42,true,t+90s);
    assert(u.combatLock && u.display(t+90s)==-1);
    u.picked=stack(); assert(sip());
    u.sync(42,false,t+91s);
    assert(u.display(t+91s)==60);
    u.cooldown(42,437,t+92s);
    u.cooldown(42,437,t+95s);
    assert(u.display(t+95s)==57 && u.display(t+152s)==0);
    u.picked=stack(); assert(sip() && g.sent==1);
    u={}; u.sync(42,false,t);
    u.picked=stack();
    g.bag.item={2455,2,71};
    g.backpack={};
    assert(sip() && g.sent==1);
    u.picked=stack(); assert(!sip() && g.sent==2 && g.sentBag==0);
    u.failed(42,437);
    assert(u.poll().result==Reply::Failed && sip());
    u.picked=stack(); assert(!sip());
    u.spellGo(42,71,437,false,false,t);
    assert(u.poll().result==Reply::Failed && !u.display(t));
    u.picked=stack(); assert(!sip());
    u.sync(42,false,t+4s);
    assert(u.poll().result==Reply::Timeout && u.display(t+4s)==-1);
    u.picked=stack(); assert(sip() && g.sent==4);
    u.spellGo(42,71,437,true,false,t+5s);
    assert(u.display(t+5s)==60 && u.poll().result==Reply::None);
    u={}; u.sync(42,false,t);
    u.picked=stack(); assert(!sip());
    u.cooldown(42,437,t+1s);
    assert(u.pending && u.poll().result==Reply::None);
    u.spellGo(42,71,437,true,false,t+2s);
    assert(u.poll().result==Reply::Success && u.display(t+2s)==59);
    u.sync(43,false,t+3s);
    u.picked=stack();
    assert(sip() && !u.display(t+3s));
    std::cout<<"Belt use, refusals, server responses and cooldowns passed\n";
}
