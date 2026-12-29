// Standalone geometry and grip tests. No session, player or inventory required.
#include "xr/xr_belt.hpp"
#include <cassert>
#include <iostream>

using namespace wowee::xr;
using Event = BeltFit::Event;

int main() {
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
        other={rest,true,true,false};
        assert(tick()==Event::None && b.owner==side);
        other={};
        h.pose[3]=glm::vec4(0,-.105f,-.301f,1);
        for (int i=0;i<10;++i) assert(tick()==Event::None);
        h.pose=glm::rotate(h.pose,glm::radians(90.f),glm::vec3(1,0,0));
        assert(tick()==Event::None);
        assert(tick(149)==Event::None);
        assert(tick(1)==Event::Drink);
        for (int i=0;i<10;++i) assert(tick()==Event::None);
        h.grip=false;
        assert(tick()==Event::Return && b.owner==-1 && !b.swallow[side]);
        for (int cause=0;cause<3;++cause) {
            h={rest,true,true,false};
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
