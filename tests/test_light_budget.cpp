#include <catch_amalgamated.hpp>
#include "rendering/light_budget.hpp"

#include <cmath>
#include <random>
#include <vector>

using namespace wowee::rendering;

TEST_CASE("Light budget fade runs from full to nothing at the cutoff", "[lights]") {
    CHECK(lightBudgetFade(0.0f, 100.0f) == 1.0f);
    CHECK(lightBudgetFade(80.0f, 100.0f) == 1.0f);
    CHECK(lightBudgetFade(90.0f, 100.0f) == Catch::Approx(0.5f));
    CHECK(lightBudgetFade(100.0f, 100.0f) == 0.0f);
    CHECK(lightBudgetFade(120.0f, 100.0f) == 0.0f);
    CHECK(lightBudgetFade(0.0f, 0.0f) == 1.0f);
}

TEST_CASE("No light jumps while the camera walks through a crowd of them", "[lights]") {
    constexpr size_t kBudget = 64;
    constexpr float kStep = 0.1f;  // a run at 70 frames a second
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> at(-250.0f, 250.0f);
    std::vector<std::pair<float, float>> lights(400);
    for (auto& l : lights) l = {at(rng), at(rng)};

    const auto strengths = [&](float x) {
        std::vector<float> rank;
        for (const auto& l : lights) rank.push_back(std::hypot(l.first - x, l.second));
        std::vector<float> sorted = rank;
        std::nth_element(sorted.begin(), sorted.begin() + kBudget, sorted.end());
        const float cutoff = std::min(sorted[kBudget], kLocalLightReach);
        std::vector<float> out;
        size_t lit = 0;
        for (const float r : rank) {
            out.push_back(lightBudgetFade(r, cutoff));
            if (out.back() > 0.0f) ++lit;
        }
        CHECK(lit <= kBudget);
        return out;
    };
    float worst = 0.0f;
    std::vector<float> before = strengths(-100.0f);
    for (int i = 1; i <= 2000; ++i) {
        const std::vector<float> now = strengths(-100.0f + kStep * static_cast<float>(i));
        for (size_t l = 0; l < now.size(); ++l) worst = std::max(worst, std::abs(now[l] - before[l]));
        before = now;
    }
    CHECK(worst < 0.05f);
}
