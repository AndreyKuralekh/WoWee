// Particle density against the floor that holds a flame together.
//
// A fire is only visible because a scattering of its particles reaches open
// air, so thinning the emission does not make it smaller - below a threshold it
// disappears. m2_renderer_particles.cpp floors the rate of flame-like emitters
// for exactly that reason, and the density setting has to be applied *before*
// that floor or it takes every candle in the world out with it.
#include <catch_amalgamated.hpp>
#include "rendering/stereo_particle_bounds.hpp"

#include <algorithm>

namespace {

constexpr float kMinLiveParticles = 15.0f;

/// The emission rate an emitter ends up with, in the order the renderer applies
/// the two: the player's density first, the flame floor second.
float rateAfter(float authoredRate, float lifespan, float density, bool flameLike) {
    float rate = authoredRate * density;
    if (rate > 0.0f && lifespan > 0.0f && flameLike) {
        rate = std::max(rate, kMinLiveParticles / std::max(lifespan, 0.1f));
    }
    return rate;
}

/// How many are alive at once, which is what a flame is judged by.
float livePopulation(float rate, float lifespan) { return rate * lifespan; }

} // namespace

TEST_CASE("Turning density down thins ordinary particles", "[particles][density]") {
    const float full = rateAfter(40.0f, 0.5f, 1.0f, /*flameLike=*/false);
    const float low  = rateAfter(40.0f, 0.5f, 0.1f, /*flameLike=*/false);
    CHECK(low < full);
    CHECK(low == Catch::Approx(4.0f));
}

TEST_CASE("A candle survives the lowest density setting", "[particles][density]") {
    // CHANDELIER01 asks for 1/s over six seconds - a single speck per candle.
    // At a tenth of that it would be nothing at all; the floor is what stops it.
    const float rate = rateAfter(1.0f, 6.0f, 0.1f, /*flameLike=*/true);
    CHECK(livePopulation(rate, 6.0f) >= kMinLiveParticles);
}

TEST_CASE("A bright flame is still allowed to thin", "[particles][density]") {
    // Above the floor the setting has room to work, so a fire that emits far
    // more than the minimum does get quieter - it just cannot go below it.
    const float full = rateAfter(400.0f, 0.5f, 1.0f, /*flameLike=*/true);
    const float low  = rateAfter(400.0f, 0.5f, 0.25f, /*flameLike=*/true);
    CHECK(low < full);
    CHECK(livePopulation(low, 0.5f) >= kMinLiveParticles);
}

TEST_CASE("The floor is what makes the order matter", "[particles][density]") {
    // Flooring first and thinning second - the other way round - puts the
    // candle back below the threshold, which is the bug this order avoids.
    const float wrongWayRound =
        std::max(1.0f, kMinLiveParticles / 6.0f) * 0.1f;
    CHECK(livePopulation(wrongWayRound, 6.0f) < kMinLiveParticles);
}

TEST_CASE("Stereo point sprites keep both asymmetric eye edges", "[stereo-particles]") {
    using wowee::rendering::StereoParticleBounds;
    glm::mat4 left(1.f);
    left[2][3] = -1.f;
    left[3][3] = 0.f; // clip.w = -z
    auto right = left;
    left[3][0] = -1.f;
    right[3][0] = 1.f;
    const StereoParticleBounds bounds(left, right, 2048, 1024);
    CHECK(bounds.visible({1.8f, 0.f, -1.f}));
    CHECK(bounds.visible({-1.8f, 0.f, -1.f}));
    CHECK(bounds.visible({2.49f, 1.99f, -1.f}));
    CHECK_FALSE(bounds.visible({2.7f, 0.f, -1.f}));
    CHECK_FALSE(bounds.visible({0.f, -2.2f, -1.f}));
    CHECK_FALSE(bounds.visible({0.f, 0.f, 1.f}));
    CHECK(bounds.visible({0.f, 0.f, 0.001f}));
}

TEST_CASE("Conservative sprite culling at world coordinates and reduced resolution", "[stereo-particles]") {
    glm::mat4 projection(1.f);
    projection[2][3] = -1.f;
    projection[3][3] = 0.f;
    projection[0][0] = 1.13f;
    projection[1][1] = -0.94f;
    glm::mat4 left(1.f);
    left[3] = glm::vec4(8786.03f, -747.f, -100.f, 1.f);
    auto right = left;
    right[3][0] -= 0.065f;
    for (unsigned w : {2064u, 1444u}) {
        unsigned h = w + 128;
        const wowee::rendering::StereoParticleBounds bounds(projection * left, projection * right, w, h);
        int missed = 0, outside = 0;
        for (float depth : {0.1f, 1.f, 20.f, 80.f}) {
            for (int x = -22; x <= 22; ++x) for (int y = -22; y <= 22; ++y) {
                const glm::vec3 pos(-8786.f + x * depth * .1f, 747.f + y * depth * .1f, 100.f - depth);
                if (bounds.visible(pos)) continue;
                ++outside;
                for (const auto& eye : {left, right}) {
                    const auto p = projection * (eye * glm::vec4(pos, 1.f));
                    if (std::abs(p.x / p.w) <= 1.f + 1024.f / w &&
                        std::abs(p.y / p.w) <= 1.f + 1024.f / h) ++missed;
                }
            }
        }
        CHECK(outside > 0);
        CHECK(missed == 0);
    }
}
