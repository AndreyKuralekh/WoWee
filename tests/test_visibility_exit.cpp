#include <catch_amalgamated.hpp>
#include "core/departing_visuals.hpp"
#include "game/visibility_exit.hpp"
#include "rendering/spawn_fade.hpp"
#include <limits>

using namespace std::chrono_literals;
using wowee::core::DepartingVisuals;
using Kind = DepartingVisuals::Kind;

TEST_CASE("Only ordinary distant range packets are eligible for a visual exit") {
    using namespace wowee::game;
    CHECK(rangeExit(0, 0, 0) == VisibilityExit::Immediate);
    CHECK(rangeExit(79, 0, 0) == VisibilityExit::Immediate);
    CHECK(rangeExit(-64, 48, 0) == VisibilityExit::Distant);
    CHECK(rangeExit(103.47f, 0, 0) == VisibilityExit::Distant);
    CHECK(rangeExit(0, -145, 1) == VisibilityExit::Distant);
    CHECK(rangeExit(0, 180, 0) == VisibilityExit::Distant);
    CHECK(rangeExit(0, 180, 10) == VisibilityExit::Immediate);
    CHECK(rangeExit(3000, 0, 0) == VisibilityExit::Immediate);
    CHECK(rangeExit(std::numeric_limits<float>::quiet_NaN(), 0, 0) == VisibilityExit::Immediate);
}

TEST_CASE("Exit begins at current opacity and retires rider and mount together") {
    DepartingVisuals visuals;
    const DepartingVisuals::Clock::time_point start{};
    wowee::rendering::SpawnFade incoming;
    incoming.start(0.5f);
    incoming.advance(0.25f);
    visuals.add({1, Kind::Creature, 17, incoming.alpha(0.7f), 19, 0.8f}, start);
    int draws = 0, removed = 0;
    float rider = 0, mount = 0;
    auto tick = [&](auto elapsed) {
        visuals.update([&](const auto& item, float factor) {
            ++draws;
            rider = item.alpha * factor;
            mount = item.mountAlpha * factor;
        }, [&](const auto& item) {
            ++removed;
            CHECK(item.id == 17);
            CHECK(item.mount == 19);
        }, start + elapsed);
    };
    tick(0ms);
    CHECK(rider == 0.35f);
    tick(125ms);
    CHECK(rider == 0.175f);
    CHECK(mount == 0.4f);
    tick(249ms);
    CHECK(rider < 0.001f);
    CHECK(removed == 0);
    tick(250ms);
    tick(2s);
    CHECK(draws == 3);
    CHECK(removed == 1);
    CHECK(visuals.empty());
}

TEST_CASE("Re-entry cancels only the old visual and world reset drains the rest once") {
    DepartingVisuals visuals;
    const DepartingVisuals::Clock::time_point start{};
    visuals.add({101, Kind::Sign, 7, 1.0f}, start);
    visuals.add({102, Kind::Creature, 7, 1.0f}, start);
    std::vector<uint64_t> removed;
    auto remove = [&](const auto& item) { removed.push_back(item.guid); };
    visuals.cancel(101, remove);
    visuals.cancel(101, remove);
    REQUIRE(removed.size() == 1);
    CHECK(removed.front() == 101);
    visuals.clear(remove);
    visuals.clear(remove);
    REQUIRE(removed.size() == 2);
    CHECK(removed.back() == 102);
    CHECK(visuals.empty());
    visuals.add({101, Kind::Sign, 8, 1.0f}, start);
    visuals.update([](const auto&, float) { FAIL("Expired sign was drawn"); }, remove, start + 1s);
    CHECK(removed.size() == 3);
    CHECK(visuals.empty());
}

TEST_CASE("A small static sign outlasts a moving character without affecting its retirement") {
    DepartingVisuals visuals;
    const DepartingVisuals::Clock::time_point start{};
    visuals.add({1, Kind::Creature, 17, 1.0f}, start);
    visuals.add({2, Kind::Sign, 18, 0.75f}, start);
    float alpha = 0.75f;
    std::vector<uint64_t> removed;
    auto tick = [&](auto elapsed) {
        visuals.update([&](const auto& item, float factor) {
            CHECK(item.kind == Kind::Sign);
            CHECK(item.alpha * factor <= alpha);
            alpha = item.alpha * factor;
        }, [&](const auto& item) { removed.push_back(item.guid); }, start + elapsed);
    };
    tick(250ms);
    REQUIRE(removed.size() == 1);
    CHECK(removed[0] == 1);
    CHECK(alpha > 0.5f);
    tick(400ms);
    CHECK(alpha == 0.375f);
    tick(799ms);
    CHECK(alpha < 0.001f);
    CHECK_FALSE(visuals.empty());
    tick(800ms);
    REQUIRE(removed.size() == 2);
    CHECK(removed[1] == 2);
    CHECK(visuals.empty());
}
