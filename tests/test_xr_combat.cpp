// Standalone C++20 regression tests for the VR indicators.
#include "xr/xr_combat.hpp"
#include <cassert>
#include <cmath>
#include <iostream>

using namespace wowee::xr::combat;

int main() {
    for (float input : {0.95f, 0.99f, std::nextafter(1.0f, 0.0f)}) {
        assert(!swing(input, true).ready());
        assert(swing(input, true).arc() < 0.9f);
    }
    assert(swing(1.0f, true).ready());
    assert(swing(1.0f, false).phase == Phase::Blocked);
    assert(!cast(1.0f, false).ready());
    assert(!cast(0.0f, true).ready());
    assert(cast(0.8f, true).arc() < cast(0.2f, true).arc());
    Cooldown timer;
    timer.wait(0.01f, 1);
    timer.wait(0.5f, 2);
    assert(timer.gauge(true).fill == 0.75f);
    timer.wait(1, 0);
    assert(timer.gauge(true).phase == Phase::Waiting);
    Cooldown rounded;
    rounded.wait(1e-9f, 100);
    assert(!rounded.gauge(true).ready());
    const auto ready = Cooldown{}.gauge(true);
    const auto lock = Cooldown{}.gauge(false);
    assert(ready.arc() == 1 && lock.phase == Phase::Blocked && lock.arc() < 1);
    Signal s;
    assert(!s.update(swing(0.95f, true), 10, 1, 0));
    assert(s.update(ready, 10, 1, 0.5));  // missed last countdown frame
    assert(!s.update(ready, 10, 1, 0.7));
    assert(!s.update(lock, 10, 1, 0.8));
    assert(s.update(ready, 10, 1, 0.9));
    assert(!s.update(ready, 10, 2, 0.91));  // target changed mid-flash
    assert(!s.update(cast(0.5f, false), 10, 2, 1));
    assert(!s.update(lock, 10, 2, 1.01));  // interrupted and locked
    assert(!s.update(ready, 11, 2, 1.02)); // new action
    std::cout << "VR combat indicator checks passed\n";
}
