#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace wowee::xr::combat {

enum class Layout { Off, Arcs, Runes, Crescents };

inline Layout parseLayout(std::string_view mode) {
    if (mode.empty() || mode == "C") return Layout::Crescents;
    if (mode == "A") return Layout::Arcs;
    if (mode == "B") return Layout::Runes;
    return Layout::Off;
}

inline const char* layoutName(Layout mode) {
    switch (mode) {
    case Layout::Arcs: return "A";
    case Layout::Runes: return "B";
    case Layout::Crescents: return "C";
    default: return "off";
    }
}

enum class Phase { Hidden, Waiting, Casting, Channeling, Blocked, Ready };

struct Gauge {
    Phase phase = Phase::Hidden;
    float fill = 0;
    bool ready() const { return phase == Phase::Ready; }
    bool casting() const { return phase == Phase::Casting || phase == Phase::Channeling; }
    // Reserve a conspicuous gap until the action is actually available.
    float arc() const { return ready() ? 1.0f : 0.89f * std::clamp(fill, 0.0f, 1.0f); }
    // The true share, for a ribbon: the glyph tells readiness there, not a gap.
    float share() const { return std::clamp(fill, 0.0f, 1.0f); }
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

// Share of a resource, negative while its maximum has not arrived. Empty is 0.
inline float resource(uint32_t current, uint32_t maximum) {
    if (!maximum) return -1;
    return std::clamp(static_cast<float>(current) / static_cast<float>(maximum), 0.0f, 1.0f);
}

// Whole percent, rounded down: an unfinished wait never reads as 100.
inline int percent(float share) {
    return static_cast<int>(std::floor(std::clamp(share, 0.0f, 1.0f) * 100.0f));
}

// Appears and goes over a few frames. The values themselves are never eased.
struct Fade {
    float alpha = 0;
    float update(bool shown, float seconds) {
        const float step = std::max(seconds, 0.0f) / (shown ? 0.12f : 0.35f);
        alpha = std::clamp(alpha + (shown ? step : -step), 0.0f, 1.0f);
        return alpha;
    }
};

struct Point { float x = 0, y = 0; };

// A bracket bulging away from the middle of the panel. t runs along its
// length, 0 at the lower end and 1 at the upper; offset is across the band,
// positive to the outside.
struct Crescent {
    float centreX = 0, centreY = 0, radius = 0, half = 0, side = -1;

    // middleX is where the bulge is, height the chord, side -1 left, 1 right.
    static Crescent make(float middleX, float centreY, float height, float side) {
        constexpr float kBulge = 0.117f;  // sagitta over chord, from the sketch
        const float sagitta = height * kBulge;
        const float radius = (height * height * 0.25f + sagitta * sagitta) / (2 * sagitta);
        return {middleX - side * radius, centreY, radius, std::asin(height * 0.5f / radius), side};
    }
    Point at(float t, float offset = 0) const {
        const float angle = half * (1 - 2 * t);
        const float r = radius + offset;
        return {centreX + side * r * std::cos(angle), centreY + r * std::sin(angle)};
    }
};

} // namespace wowee::xr::combat
