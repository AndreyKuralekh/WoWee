// Standalone geometry and grip tests. No session, player or inventory required.
#include "xr/xr_belt.hpp"
#include <cassert>
#include <iostream>

using namespace wowee::xr;
using Event = BeltFit::Event;

// Read reconstructed wrist samples from tools/blender/replay_belt.py.
// Each segment starts with a previously recorded successful pickup.
static int replay(bool grace, bool dry) {
    BeltFit fit;
    BeltHand hands[2]{};
    int id, prev=-1, side;
    int64_t ns;
    glm::vec3 eyes, ahead;
    int drinks=0;
    const auto report = [&] {
        std::cout << prev << " " << drinks << " " << fit.owner << "\n";
    };
    while (std::cin >> id >> side >> ns) {
        if (side<0 || side>1) return 2;
        auto& h=hands[side];
        if (id!=prev) {
            if (prev>=0) report();
            prev=id;
            drinks=0;
            fit={};
            fit.place({},glm::vec3(0,0,-1),false,.555f,0);
            hands[0]=hands[1]={};
            h.valid=true;
            h.pose=fit.resting[side];
            fit.update(hands,{},glm::vec3(0,0,-1),ns-1000000);
            h.grip=true;
        }
        for (auto* v : {&eyes,&ahead})
            for (int j=0;j<3;++j) if (!(std::cin >> (*v)[j])) return 2;
        for (int col=0;col<4;++col)
            for (int row=0;row<3;++row) if (!(std::cin >> h.wrist[col][row])) return 2;
        const auto event=fit.update(hands,eyes,ahead,ns,grace,dry);
        if (dry && (fit.confirmed || fit.remaining()!=1.f || event==Event::Drink)) return 3;
        if (event==(dry ? Event::Request : Event::Drink)) ++drinks;
    }
    if (prev<0) return 2;
    report();
    return 0;
}

int main(int argc, char** argv) {
    const bool small=argc>1 && std::string_view(argv[1])=="--small";
    if (argc>1 && !small) return replay(std::string_view(argv[1])!="--legacy",std::string_view(argv[1])=="--live-dry");
    assert(BeltFit::entryRadius()==(small ? .058f : .075f));
    const glm::vec3 head(0), ahead(0,0,-1);
    for (bool high : {false,true}) for (int side : {0,1}) for (int slot : {0,1}) {
        BeltFit b;
        b.place(head,ahead,high,.555f,0);
        auto rest = b.resting[slot];
        assert(std::abs(rest[3].y + (high ? .475f : .555f)) < 1e-6f);
        assert(rest[3].x == (slot ? .1f : -.1f));
        BeltHand hands[2];
        auto& h = hands[side];
        h.valid = true;
        h.pose = rest;
        int64_t t=0;
        const auto tick = [&](int ms=30) {
            t += int64_t(ms)*1000000;
            return b.update(hands,head,ahead,t);
        };
        assert(tick()==Event::None && b.nearSlot[side]==slot);
        b.place(head,glm::vec3(1,0,0),high,.555f,0);
        assert(b.resting[slot]==rest);
        h.blocked=true;
        h.grip=true;
        assert(tick()==Event::None && !b.swallow[side]);
        h.blocked=false;
        assert(tick()==Event::None);
        h.grip=false;
        tick();
        h.pose[3].x+=.11f;
        h.grip=true;
        assert(tick()==Event::None);
        h.pose=rest;
        assert(tick()==Event::None);
        h.grip=false;
        tick();
        h.grip=true;
        assert(tick()==Event::Take && b.slot==slot && b.swallow[side]);
        auto& other=hands[1-side];
        other={rest,glm::mat4(1),true,true,false};
        assert(tick()==Event::None && b.owner==side);
        other={};
        const float sign=side ? -1.f : 1.f;
        h.wrist=glm::rotate(glm::mat4(1),sign*glm::radians(90.f),glm::vec3(0,0,1));
        const auto setNeck=[&](float dx) {
            h.wrist[3]=glm::vec4(0,0,0,1);
            const auto model=BeltFit::carried(h.wrist,side);
            h.wrist[3]=glm::vec4(dx,-.105f,-.2f,1)-model[3]-.063f*model[1];
            h.wrist[3].w=1;
        };
        setNeck(0.f); // upright inspection
        for (int i=0;i<10;++i) assert(tick()==Event::None);
        assert(b.gripWeight()==1.f && b.glow()==0.f);
        h.wrist=glm::rotate(glm::mat4(1),glm::radians(90.f),glm::vec3(1,0,0))*h.wrist;
        setNeck(.11f);
        for (int i=0;i<10;++i) assert(tick()==Event::None);
        setNeck(.09f);
        assert(tick()==Event::None);
        setNeck(.12f);
        assert(tick(150)==Event::None && b.since==0);
        setNeck(.09f);
        assert(tick()==Event::None);
        const auto beforeGap = b;
        const auto beforeTime = t;
        auto pending=b;
        assert(pending.update(hands,head,ahead,t+100000000,true,true)==Event::None);
        assert(pending.update(hands,head,ahead,t+166000000,true,true)==Event::Request);
        assert(pending.update(hands,head,ahead,t+266000000,true,true)==Event::None);
        assert(pending.attempted && !pending.confirmed && pending.remaining()==1.f);
        pending.confirmDrink();
        assert(pending.update(hands,head,ahead,t+366000000,true,true)==Event::None);
        assert(pending.confirmed && pending.remaining()<1.f);
        for (int64_t gap : {150'000'000,180'000'000,181'910'000,190'104'000,250'000'000}) {
            b=beforeGap;
            t=beforeTime+gap;
            assert(b.update(hands,head,ahead,t)==Event::None);
            assert(b.owner==side && b.slot==slot && b.swallow[side] && b.since==t);
            assert(b.remaining()==1.f && !b.confirmed);
            assert(tick(149)==Event::None);
            assert(tick(1)==Event::Drink);
            const auto drank=b.drankAt;
            assert(tick(190)==Event::None && b.owner==side && b.drankAt==drank);
            assert(b.remaining()>0 && b.remaining()<1.f);
            assert(tick(250)==Event::None && tick(10)==Event::None && b.remaining()==0.f);
            assert(tick(190)==Event::None && b.confirmed && b.remaining()==0.f);
        }
        for (int64_t gap : {-1,0,250'000'001}) {
            b=beforeGap;
            assert(b.update(hands,head,ahead,beforeTime+gap)==Event::Cancel && b.owner==-1);
        }
        b=beforeGap;
        assert(b.update(hands,head,ahead,beforeTime+190'000'000,false)==Event::Cancel);
        b=beforeGap;
        t=beforeTime;
        setNeck(.11f);
        assert(tick(190)==Event::None && !b.since && b.owner==side);
        b=beforeGap;
        t=beforeTime;
        assert(tick(149)==Event::None);
        assert(tick(1)==Event::Drink && b.glow()==1.f);
        for (int i=0;i<10;++i) assert(tick()==Event::None);
        h.grip=false;
        assert(tick()==Event::Return && b.owner==-1 && !b.swallow[side]);
        h.pose=rest;
        // Approach without a prior hover. Include the near misses seen in Quest.
        for (float mm : {56.f,59.f,71.f,75.f,75.1f,76.f,93.f}) {
            h.pose=rest;
            h.pose[3].x+=.12f;
            assert(tick()==Event::None && b.nearSlot[side]==-1);
            h.pose=rest;
            h.pose[3].x+=mm/1000.f;
            h.grip=true;
            const bool take=mm<=(small ? 58.f : 75.f);
            assert(tick()==(take ? Event::Take : Event::None));
            assert(b.owner==(take ? side : -1));
            h.grip=false;
            assert(tick()==(take ? Event::Return : Event::None));
        }
        h.pose=rest;
        assert(tick()==Event::None && b.nearSlot[side]==slot);
        h.pose[3].x+=.076f;
        h.grip=true;
        assert(tick()==Event::Take);
        h.grip=false;
        assert(tick()==Event::Return);
        for (int cause=0;cause<4;++cause) {
            h={rest,glm::mat4(1),true,true,false};
            assert(tick()==Event::Take);
            if (cause==0) h.grip=false;
            if (cause==1) h.valid=false;
            if (cause==3) b.shown=false;
            assert(tick(cause==2 ? 251 : 190)==(cause==0 ? Event::Return : Event::Cancel));
            b.shown=true;
            assert(b.owner==-1 && b.swallow[side]==h.grip);
            h.valid=true;
            assert(tick()==Event::None);
            h.grip=false;
            tick();
        }
        h.grip=true;
        assert(tick(190)==Event::None && b.owner==-1);
        assert(tick()==Event::None && b.owner==-1);
        h.grip=false;
        tick();
        h.grip=true;
        assert(tick()==Event::Take);
        b.suspend();
        assert(b.owner==-1);
        h.grip=true;
        assert(tick()==Event::None && !b.shown);
    }
    std::cout << "Belt: both heights, hands, slots, input priority, grip gaps, cancellation, tilt and one-shot dwell passed\n";
}
