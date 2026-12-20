// Standalone C++20 replay for tools/blender/check_shoulder.py.
#include "xr_elbow.hpp"
#include "xr_shoulder.hpp"
#include <cassert>
#include <iomanip>
#include <iostream>

using namespace wowee::xr;

static void selfTest() {
    const glm::vec3 collar(-0.02f, 0.15f, -0.02f);
    const glm::vec3 front(0.4f, -0.12f, 0.0f);
    const glm::mat3 hand(glm::rotate(glm::mat4(1.0f), glm::radians(-90.0f), glm::vec3(1, 0, 0)));
    ShoulderState state;
    auto pose = [&](double t, glm::vec3 target) {
        return shoulderTurn(state, t, 0, collar, target, 0.6f, hand) * collar;
    };
    const auto forward = pose(0, front);
    assert(forward.x > collar.x && std::abs(glm::length(forward) - glm::length(collar)) < 1e-6f);
    assert(glm::length(pose(0, -front) - forward) < 1e-6f);
    pose(0.01, -front);
    assert(state.angles.x >= glm::radians(26.39f));
    assert(glm::length(pose(0.3, -front) - collar) < 1e-6f);
    assert(pose(0.6, glm::vec3(0, 0, 0.6f)).z > collar.z);
    state = {};
    assert(glm::length(pose(0.61, front) - forward) < 1e-6f);
    const auto bad = shoulderTurn(state, 1, 0, -collar, front, 0.6f, hand);
    assert(state.time < 0 && bad == glm::mat3(1.0f));
}

int main() {
    selfTest();
    ShoulderState shoulder[2];
    ElbowState elbow[2][2];
    int side, reset;
    double t;
    float a, b;
    glm::vec3 s, collar, target;
    glm::mat3 hand;
    auto read = [](glm::vec3& v) { std::cin >> v.x >> v.y >> v.z; };
    auto write = [](glm::vec3 v) { std::cout << v.x << ' ' << v.y << ' ' << v.z << ' '; };
    std::cout << std::setprecision(9);
    while (std::cin >> side >> t >> reset >> a >> b) {
        read(s);
        read(collar);
        read(target);
        for (int i = 0; i < 3; ++i) read(hand[i]);
        if (!std::cin || side < 0 || side > 1 || a <= 0 || b <= 0) return 1;
        auto& state = shoulder[side];
        if (reset) state = {};
        const auto turn = shoulderTurn(state, t, side, collar, target - s, a+b, hand);
        assert(std::abs(glm::determinant(turn) - 1.0f) < 1e-5f);
        const auto pole = glm::normalize(glm::vec3(-0.35f, side ? -0.6f : 0.6f, -1.0f));
        for (int mode = 0; mode < 2; ++mode) {
            auto& swivel = elbow[mode][side];
            if (reset) swivel = {};
            const auto base = mode ? s + (turn * collar - collar) : s;
            const float d = glm::length(target - base);
            if (d < 1e-4f) return 2;
            const float stretch = std::clamp(d / (a + b), 1.0f, 1.5f);
            const float u = a * stretch, f = b * stretch;
            const float reach = std::clamp(d, std::abs(u - f) + 1e-4f, (u + f) * 0.9999f);
            const float c = (u*u + reach*reach - f*f) / (2.0f*u*reach);
            const auto wrist = base + ((target - base) / d) * reach;
            const auto p = solveElbow(swivel, t, side, base, wrist, pole, u*c,
                                      u*std::sqrt(std::max(0.0f, 1.0f-c*c)), hand, true);
            assert(std::abs(glm::length(p - base) - u) < 1e-5f);
            assert(std::abs(glm::length(p - wrist) - f) < 1e-5f);
            write(base);
            write(p);
            write(wrist);
        }
        std::cout << '\n';
    }
    return std::cin.eof() ? 0 : 3;
}
