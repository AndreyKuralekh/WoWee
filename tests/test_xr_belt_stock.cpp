// Standalone, read-only inventory fixture. No client, item use or server.
#include "xr/xr_belt_stock.hpp"
#include <cassert>
#include <iostream>
#include <map>

using namespace wowee::xr;

struct Slot {
    struct { uint32_t itemId, stackCount; } item{};
    bool empty() const { return !item.itemId; }
};
struct Info {
    uint32_t itemLevel, requiredLevel;
    struct Spell {
        uint32_t spellId, spellTrigger;
        uint32_t spellCategory=4;
        int32_t categoryCooldownMs=60000;
    };
    std::array<Spell,2> spells{};
    uint32_t itemClass=0, subClass=1;
    bool valid=true;
};
struct Bags {
    static constexpr int NUM_BAG_SLOTS=4;
    Slot backpack[4]{}, bags[4]{}, bank{};
    int getBackpackSize() const { return 4; }
    int getBagSize(int) const { return 1; }
    Slot getBackpackSlot(int i) const { return backpack[i]; }
    Slot getBagSlot(int i, int) const { return bags[i]; }
    uint32_t countItem(uint32_t id) const {
        uint32_t sum=0;
        for (const auto& group : {backpack,bags})
            for (int i=0;i<4;++i) if (group[i].item.itemId==id)
                sum+=std::max(1u,group[i].item.stackCount);
        return sum;
    }
};
struct Game {
    Bags inv;
    std::map<uint32_t,Info> catalog;
    std::map<uint32_t,float> cds;
    float total=0;
    const Bags& getInventory() const { return inv; }
    const Info* getItemInfo(uint32_t id) const {
        auto found=catalog.find(id);
        return found==catalog.end() ? nullptr : &found->second;
    }
    unsigned getPlayerLevel() const { return 40; }
    const auto& getSpellCooldowns() const { return cds; }
    const auto& getItemInfoCache() const { return catalog; }
    float getSpellCooldownTotal(unsigned) const { return total; }
};

int main() {
    Game g;
    const auto read=[&] {
        return readBeltStock(g,[](unsigned spell) {
            BeltEffect e;
            if (spell==1 || spell==3 || spell==9) e.add(30,0);
            if (spell==2 || spell==3) e.add(10,0);
            if (spell==5) e.add(30,1);
            return e;
        });
    };
    g.inv.bank={{10,99}};
    assert(read()==BeltStock{});
    g.inv.backpack[0]={{10,2}};
    assert(read().pending);
    g.catalog[10]={20,20,{{{1,0}}}};
    g.catalog[11]={30,30,{{{1,0}}}};
    g.catalog[12]={40,41,{{{2,0}}}};
    g.catalog[13]={30,40,{{{2,0}}}};
    g.inv.backpack[1]={{11,4}};
    g.inv.bags[3]={{11,7}};
    g.inv.backpack[2]={{12,5}};
    g.inv.bags[2]={{13,0}};
    auto actual=read();
    assert(!actual.pending && actual.slots[0].item==11 && actual.slots[0].count==11);
    assert(actual.slots[1].item==13 && actual.slots[1].count==1);
    g.inv.bags[0]={{14,8}};
    for (const Info& excluded : {Info{50,1,{{{3,0}}}}, Info{50,1,{{{5,0}}}},
             Info{50,1,{{{1,1}}}}, Info{50,1,{{{1,0},{2,0}}}}, Info{50,1,{{{1,0}}},0,5}})
        { g.catalog[14]=excluded; assert(read()==actual); }
    g.cds={{1,5.01f},{2,.01f},{9,99.f}};
    assert(read().slots[0].seconds==6 && read().slots[1].seconds==6);
    g.cds.erase(1);
    assert(read().slots[0].seconds==1);
    // A longer individual timer must not extend the category lockout.
    g.total=90;
    g.cds={{2,40.f}};
    assert(read().slots[0].seconds==10 && read().slots[1].seconds==40);
    g.cds[2]=29.f;
    assert(read().slots[0].seconds==0 && read().slots[1].seconds==29);
    g.total=0;
    g.cds={{7,15.f}};
    g.catalog[20]={1,1,{{{7,0,0,0}}}};
    assert(read()==actual);
    g.catalog[20].spells[0]={7,0,4,60000};
    assert(read().slots[0].seconds==15 && read().slots[1].seconds==15);
    g.cds.clear();
    assert(read()==actual);
    g.inv.bags[3]={};
    assert(read().slots[0].count==4);
    g.inv.backpack[1]={};
    assert(read().slots[0].item==10 && read().slots[0].count==2);
    g.inv.backpack[0]={};
    assert(!read().slots[0].item && !read().slots[0].count);
    std::cout<<"Belt stock: stacks, bank exclusion, rank, level, cooldowns, item removal passed\n";
}
