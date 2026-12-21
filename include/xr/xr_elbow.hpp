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
    glm::vec3 wrist{0.0f};
    glm::mat3 hand{1.0f};
};

// Choose a point on the two-bone IK circle. Only swivel is free: preserve
// the reached wrist, hand rotation, shoulder and both stretched lengths.
inline glm::vec3 solveElbow(ElbowState& state, double now, int side,
                            glm::vec3 shoulder, glm::vec3 wrist, glm::vec3 pole,
                            float offset, float radius, const glm::mat3& hand, bool stabilize = false,
                            bool quietElbow = false) {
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
    // Apply the extra resistance as the knuckles turn across the torso.
    // Leave overhead and forward reaches free to follow rapid hand motion.
    const float across = stabilize ? glm::smoothstep(0.2f, 0.7f, out * hand[2].y)
                                  * (1.0f - glm::smoothstep(0.0f, 0.5f, axis.z)) : 0.0f;
    const auto cost = [&](float radians, float* wristCost = nullptr) {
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
        const float strain = 14.0f * deviation + 6.0f * flex;
        if (wristCost) *wristCost = strain;
        float lift = 1.4f * positiveSquare(u.z - 0.28f);
        float travel = 0.18f * continuity;
        if (across > 0.0f) {
            // u.z is height relative to the shoulder in upper-arm lengths.
            // Prefer a low elbow when wrist limits conflict, without pinning
            // it down when the hand actually reaches overhead.
            const float low = 12.0f * positiveSquare(u.z - 0.06f)
                 + 8.0f * std::min(1.0f, strain) * positiveSquare(u.z + 0.30f);
            lift = glm::mix(lift, low, across);
            // Bias close calls towards the transported plane. No additional
            // penalty for routine small corrections (1 - cos(23 deg) ~ .08).
            travel += across * 0.25f * positiveSquare(continuity - 0.08f);
        }
        return strain + 0.72f * (1.0f - forward) + 12.0f * inward + lift
             + 0.22f * posture + travel;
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
        const float step = glm::radians(10.0f);
        for (int i = -18; i < 18; ++i) consider(step * static_cast<float>(i));
        const auto refine = [&]() {
            float delta = step;
            for (int i = 0; i < 6; ++i) {
                delta *= 0.5f;
                const float mid = swivel;
                consider(mid - delta);
                consider(mid + delta);
            }
        };
        refine();
        if (follow) {
            const float dt = static_cast<float>(elapsed);
            if (quietElbow && stabilize && side == 0 && std::abs(swivel) > glm::radians(45.0f)
                && glm::length(wrist - state.wrist) < 0.20f * fore * dt) {
                // Frobenius distance is approximately sqrt(2) times the turn in radians.
                const glm::mat3 d = hand - state.hand;
                const float rotation = glm::dot(d[0], d[0]) + glm::dot(d[1], d[1]) + glm::dot(d[2], d[2]);
                const float limit = glm::radians(30.0f) * dt;
                if (rotation < 2.0f * limit * limit) {
                    // Compare two refined minima. Crossing a worse wrist pose
                    // needs a clear gain, with no timer or extra motion filter.
                    const float farAngle = swivel, farCost = best;
                    swivel = 0.0f;
                    best = cost(0.0f);
                    consider(-step);
                    consider(step);
                    refine();
                    float nearStrain, midStrain, farStrain;
                    cost(swivel, &nearStrain);
                    cost(0.5f * farAngle, &midStrain);
                    cost(farAngle, &farStrain);
                    // Leave mild bends and transitions into a comfortable
                    // pose alone. Unit strain is about 44 degrees ulnar.
                    const float barrier = midStrain - std::max(nearStrain, farStrain);
                    if (midStrain < 1.0f || farStrain < 0.12f || barrier <= 0.0f ||
                        best - farCost > std::min(0.35f, 0.25f * barrier)) swivel = farAngle;
                }
            }
            float speed = 270.0f;
            if (across > 0.0f) {
                // Avoid chasing alternate, equally strained solutions across
                // the body. Keep the normal rate if the goal relieves strain.
                float strain = 0.0f;
                cost(swivel, &strain);
                const float conflict = std::clamp((strain - 0.12f) * 2.0f, 0.0f, 1.0f);
                speed = glm::mix(speed, 55.0f, across * conflict);
            }
            const float limit = glm::radians(speed) * dt;
            swivel = std::clamp(swivel * (1.0f - std::exp(-dt / 0.045f)), -limit, limit);
        }
    }
    state = {turn(swivel), now, wrist, hand};
    return center + radius * state.bend;
}

} // namespace wowee::xr
