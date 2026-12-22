#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <cmath>

namespace wowee::xr {

struct ShoulderState {
    glm::vec2 angles{0.0f};
    double time = -1.0;
};

// Rotate the animated clavicle about its root before the two-bone arm solve.
// +X forward, +Y left, +Z up. Never move the tracked target or the chest.
inline glm::mat3 shoulderTurn(ShoulderState& state, double now, int side,
                              glm::vec3 collar, glm::vec3 toTarget, float armLength,
                              const glm::mat3& hand) {
    const float out = side == 0 ? 1.0f : -1.0f;
    if (armLength < 1e-4f || out * collar.y < 0.08f * armLength ||
        glm::length(collar) > 0.5f * armLength) {
        state = {};
        return glm::mat3(1.0f);
    }

    const glm::vec3 reach = toTarget / armLength;
    // Require forward reach as well as an inward hand. Turning a controller
    // while the arm hangs at the side must not roll the shoulder forward.
    const float inward = glm::smoothstep(0.2f, 0.8f, out * hand[2].y);
    const float across = inward * glm::smoothstep(0.08f, 0.60f, reach.x);
    const float forward = glm::smoothstep(0.65f, 1.05f, reach.x);
    const float overhead = glm::smoothstep(0.15f, 0.90f, reach.z);
    const glm::vec2 goal = glm::radians(glm::vec2(
        glm::mix(std::max(28.0f * across, 10.0f * forward), 0.0f, overhead),
        16.0f * overhead));
    const double elapsed = now - state.time;
    if (state.time < 0.0 || elapsed < 0.0 || elapsed >= 0.25) {
        state.angles = goal;
    } else {
        const float dt = static_cast<float>(elapsed);
        const glm::vec2 change = (goal - state.angles) * (1.0f - std::exp(-dt / 0.060f));
        const float limit = glm::radians(160.0f) * dt;
        state.angles += change * std::min(1.0f, limit / std::max(glm::length(change), 1e-7f));
    }
    state.time = now;

    const glm::mat3 yaw(glm::rotate(glm::mat4(1.0f), -out * state.angles.x, glm::vec3(0, 0, 1)));
    const glm::vec3 moved = yaw * collar;
    const glm::vec3 liftAxis = glm::normalize(glm::vec3(moved.y, -moved.x, 0.0f));
    return glm::mat3(glm::rotate(glm::mat4(1.0f), state.angles.y, liftAxis)) * yaw;
}

} // namespace wowee::xr
