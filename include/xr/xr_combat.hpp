#pragma once

#include <algorithm>
#include <cstdint>

namespace wowee::xr::combat {

enum class Phase { Hidden, Waiting, Casting, Channeling, Blocked, Ready };

struct Gauge {
    Phase phase = Phase::Hidden;
    float fill = 0;
    bool ready() const { return phase == Phase::Ready; }
    bool casting() const { return phase == Phase::Casting || phase == Phase::Channeling; }
    // Reserve a conspicuous gap until the action is actually available.
    float arc() const { return ready() ? 1.0f : 0.89f * std::clamp(fill, 0.0f, 1.0f); }
};

struct Cooldown {
    bool pending = false;
    float fraction = 1;
    void wait(float remaining, float total) {
        if (remaining <= 0) return;
        pending = true;
        fraction = std::min(fraction, total > 0 ? std::clamp(1.0f - remaining / total, 0.0f, 1.0f) : 0.0f);
    }
    Gauge gauge(bool usable) const {
        if (pending) return {Phase::Waiting, fraction};
        return {usable ? Phase::Ready : Phase::Blocked, 1};
    }
};

inline Gauge swing(float progress, bool usable) {
    if (progress < 1) return {Phase::Waiting, progress};
    return {usable ? Phase::Ready : Phase::Blocked, 1};
}

inline Gauge cast(float progress, bool channel) {
    return {channel ? Phase::Channeling : Phase::Casting, channel ? 1 - progress : progress};
}

struct Signal {
    Phase previous = Phase::Hidden;
    uint64_t action = 0, target = 0;
    double until = 0;

    bool update(Gauge gauge, uint64_t nextAction, uint64_t nextTarget, double now) {
        const bool changed = action != nextAction || target != nextTarget;
        if (changed || !gauge.ready()) until = 0;
        else if (previous != Phase::Ready && previous != Phase::Hidden) until = now + 0.16;
        previous = gauge.phase;
        action = nextAction;
        target = nextTarget;
        return until > now;
    }
};

} // namespace wowee::xr::combat
