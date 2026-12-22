// Standalone C++20 test. Feed rows from a local wrist capture via the replay script.
#include "xr_elbow.hpp"
#include <cassert>
#include <iomanip>
#include <iostream>
#include <string_view>

using namespace wowee::xr;

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    const bool quiet = argc == 2 && std::string_view(argv[1]) == "--quiet";
    const bool stable = quiet || (argc == 2 && std::string_view(argv[1]) == "--stable");
    if (argc > 1 && !stable) return 2;
    const glm::vec3 pole = glm::normalize(glm::vec3(-0.35f, 0.6f, -1.0f));
    ElbowState arm;
    const glm::mat3 neutral(1.0f);
    const glm::vec3 origin(0);
    const auto check = [&](double t, glm::vec3 direction, float radius) {
        const auto p = solveElbow(arm, t, 0, origin, direction, pole, 0.5f, radius, neutral, stable, quiet);
        assert(std::abs(glm::length(p - direction * 0.5f) - radius) < 1e-5f);
        assert(std::abs(glm::dot(arm.bend, direction)) < 1e-5f);
        return p;
    };
    const auto first = check(0, pole, 0.3f);
    check(0.01, pole, 0.0f);
    check(0.02, -pole, 0.005f);
    assert(glm::length(check(0.27, pole, 0.3f) - first) < 1e-5f);
    arm = {};
    assert(glm::length(check(0.28, pole, 0.3f) - first) < 1e-5f);
    ElbowState state[2];
    int side, reset;
    double t;
    glm::vec3 s, e, w;
    glm::mat3 hand;
    auto read = [](glm::vec3& v) { std::cin >> v.x >> v.y >> v.z; };
    std::cout << std::setprecision(9);
    while (std::cin >> side >> t >> reset) {
        read(s);
        read(e);
        read(w);
        for (int i = 0; i < 3; ++i) read(hand[i]);
        if (!std::cin || side < 0 || side > 1) return 1;
        const auto axis = glm::normalize(w - s);
        const float offset = glm::dot(e - s, axis);
        const float radius = glm::length(e - s - axis * offset);
        const auto hint = glm::normalize(glm::vec3(-0.35f, side ? -0.6f : 0.6f, -1.0f));
        if (reset) state[side] = {};
        const auto p = solveElbow(state[side], t, side, s, w, hint, offset, radius, hand, stable, quiet);
        assert(std::abs(glm::length(p - s) - glm::length(e - s)) < 1e-5f);
        assert(std::abs(glm::length(p - w) - glm::length(e - w)) < 1e-5f);
        std::cout << p.x << ' ' << p.y << ' ' << p.z << '\n';
    }
    return std::cin.eof() ? 0 : 2;
}
