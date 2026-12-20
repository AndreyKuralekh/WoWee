#pragma once

#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>

namespace wowee::xr {

// A unit vector from the shoulder-wrist line towards the elbow. One history
// per arm, in model space. Reset on real tracking loss, not frame setup.
struct ElbowState {
    glm::vec3 bend{0.0f};
    double time = -1.0;
};

// Choose a point on the two-bone IK circle. Only swivel is free: preserve
// the reached wrist, hand rotation, shoulder and both stretched lengths.
inline glm::vec3 solveElbow(ElbowState& state, double now, int side,
                            glm::vec3 shoulder, glm::vec3 wrist, glm::vec3 pole,
                            float offset, float radius, const glm::mat3& hand) {
    const glm::vec3 axis = glm::normalize(wrist - shoulder);
    const glm::vec3 center = shoulder + axis * offset;
    const float fore = glm::length(glm::vec2(glm::length(wrist - shoulder) - offset, radius));
    const float upper = glm::length(glm::vec2(offset, radius));
    const auto project = [&](glm::vec3 v) { return v - axis * glm::dot(axis, v); };
    const glm::vec3 preferred = project(pole);
    glm::vec3 base = project(state.bend);
    const double elapsed = now - state.time;
    const bool follow = state.time >= 0 && elapsed >= 0 && elapsed < 0.25 && glm::dot(base, base) > 0.01f;
    if (!follow) {
        base = preferred;
        if (glm::dot(base, base) < 1e-5f) base = project(glm::vec3(0, 0, -1));
    }
    base = glm::normalize(base);
    const glm::vec3 tangent = glm::cross(axis, base);
    const auto turn = [&](float radians) {
        return base * std::cos(radians) + tangent * std::sin(radians);
    };
    const auto positiveSquare = [](float v) { return v > 0.0f ? v * v : 0.0f; };
    const float out = side == 0 ? 1.0f : -1.0f;
    const auto cost = [&](float radians) {
        const glm::vec3 bend = turn(radians);
        const glm::vec3 elbow = center + radius * bend;
        const glm::vec3 f = (wrist - elbow) / fore;
        // OpenXR wrist axes: -Z to knuckles, +Y out of the back of the
        // hand. Positive lateral is towards the thumb on either side.
        const float lateral = -out * glm::dot(f, hand[0]);
        const float forward = glm::dot(f, -hand[2]);
        const float palm = glm::dot(f, hand[1]);
        // Begin resisting 5-10 degrees before the screening thresholds.
        // Signed distances from the two flexion half-planes are continuous
        // even when the knuckles point back towards the elbow.
        const float deviation = positiveSquare(lateral - 0.259f) + positiveSquare(-lateral - 0.423f);
        const float flex = positiveSquare(0.423f * palm - 0.906f * forward)
                         + positiveSquare(-0.574f * palm - 0.819f * forward);
        // Keep the upper arm outside the trunk near the body. Far forward
        // the elbow may move medially, e.g. when reaching across the chest.
        const glm::vec3 u = (elbow - shoulder) / upper;
        const float inward = positiveSquare(-out * u.y - 0.34f * std::max(u.x, 0.0f));
        const float posture = 1.0f - glm::dot(preferred, bend);
        const float continuity = follow ? 1.0f - glm::dot(base, bend) : 0.0f;
        return 14.0f * deviation + 6.0f * flex + 0.72f * (1.0f - forward)
             + 12.0f * inward + 1.4f * positiveSquare(u.z - 0.28f)
             + 0.22f * posture + 0.18f * continuity;
    };

    float swivel = 0.0f;
    // Near full extension the swivel has negligible leverage. Transport
    // the previous bend plane instead of chasing noise in the pole.
    if (radius > 0.045f * fore) {
        float best = cost(0.0f);
        const auto consider = [&](float candidate) {
            const float value = cost(candidate);
            if (value < best) {
                best = value;
                swivel = candidate;
            }
        };
        float step = glm::radians(10.0f);
        for (int i = -18; i < 18; ++i) consider(step * static_cast<float>(i));
        for (int i = 0; i < 6; ++i) {
            step *= 0.5f;
            const float mid = swivel;
            consider(mid - step);
            consider(mid + step);
        }
        if (follow) {
            const float dt = static_cast<float>(elapsed);
            const float limit = glm::radians(270.0f) * dt;
            swivel = std::clamp(swivel * (1.0f - std::exp(-dt / 0.045f)), -limit, limit);
        }
    }
    state = {turn(swivel), now};
    return center + radius * state.bend;
}

} // namespace wowee::xr
