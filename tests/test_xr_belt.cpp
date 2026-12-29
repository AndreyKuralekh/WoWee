// Standalone geometry and grip tests. No session, player or inventory required.
#include "xr/xr_belt.hpp"
#include <cassert>
#include <iostream>

using namespace wowee::xr;
using Event = BeltFit::Event;

// Read reconstructed wrist samples from tools/blender/replay_belt.py.
// Each segment starts with a previously recorded successful pickup.
static int replay() {
    BeltFit fit;
    BeltHand hands[2]{};
    int id, prev=-1, side;
    int64_t ns;
    glm::vec3 eyes, ahead;
    int drinks=0;
    while (std::cin >> id >> side >> ns) {
        if (side<0 || side>1) return 2;
        auto& h=hands[side];
        if (id!=prev) {
            if (prev>=0) std::cout << prev << " " << drinks << "\n";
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
        if (fit.update(hands,eyes,ahead,ns)==Event::Drink) ++drinks;
    }
    if (prev<0) return 2;
    std::cout << prev << " " << drinks << "\n";
    return 0;
}

int main(int argc, char**) {
    if (argc>1) return replay();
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
        setNeck(.11f);
        assert(tick(149)==Event::None);
        assert(tick(1)==Event::Drink && b.glow()==1.f);
        for (int i=0;i<10;++i) assert(tick()==Event::None);
        h.grip=false;
        assert(tick()==Event::Return && b.owner==-1 && !b.swallow[side]);
        h.pose=rest;
        h.pose[3].x+=.070f;
        h.grip=true;
        assert(tick()==Event::None); // no previous hover
        h.grip=false;
        h.pose=rest;
        assert(tick()==Event::None && b.nearSlot[side]==slot);
        h.pose[3].x+=.071f;
        h.grip=true;
        assert(tick()==Event::Take);
        h.grip=false;
        assert(tick()==Event::Return);
        for (int cause=0;cause<3;++cause) {
            h={rest,glm::mat4(1),true,true,false};
            assert(tick()==Event::Take);
            if (cause==0) h.grip=false;
            if (cause==1) h.valid=false;
            assert(tick(cause==2 ? 190 : 30)==(cause==0 ? Event::Return : Event::Cancel));
            assert(b.owner==-1 && b.swallow[side]==h.grip);
            h.valid=true;
            assert(tick()==Event::None);
            h.grip=false;
            tick();
        }
        b.suspend();
        h.grip=true;
        assert(tick()==Event::None && !b.shown);
    }
    std::cout << "Belt: both heights, hands, slots, input priority, cancellation, tilt and one-shot dwell passed\n";
}
