#include <catch_amalgamated.hpp>
#include "rendering/spawn_fade.hpp"

using namespace wowee::rendering;

TEST_CASE("Spawn fade keeps the stealth target independent of elapsed time", "[spawn]") {
    SpawnFade fade;
    CHECK(fade.alpha() == 1.0f);
    fade.start(0.5f);
    CHECK(fade.alpha() == 0.0f);
    fade.advance(0.125f);
    CHECK(fade.alpha() == 0.15625f);
    fade.advance(0.125f);
    CHECK(fade.alpha(0.35f) == 0.175f);
    CHECK(fade.alpha() == 0.5f);
    auto equipment = fade;
    for (float dt : {0.01f, 0.05f, 0.25f}) {
        fade.advance(dt);
        equipment.advance(dt);
        CHECK(equipment.alpha() == fade.alpha());
    }
    CHECK_FALSE(equipment.active());
    CHECK(fade.alpha(0.35f) == 0.35f);
}

TEST_CASE("Spawn fade is monotone, repeatable across eyes and restartable", "[spawn]") {
    SpawnFade fade;
    for (float dt : {1.0f/72, 1.0f/90, 1.0f/120}) {
        fade.start(0.35f);
        fade.advance(-dt);
        CHECK(fade.alpha() == 0.0f);
        for (int n = 0; n < 60; ++n) {
            const float before = fade.alpha();
            fade.advance(dt);
            const float left = fade.alpha();
            CHECK(left >= before);
            CHECK(left <= 1.0f);
            CHECK(left == fade.alpha());
        }
        CHECK_FALSE(fade.active());
        CHECK(fade.alpha() == 1.0f);
    }
    for (float duration : {0.0f, -0.5f}) {
        fade.start(duration);
        CHECK_FALSE(fade.active());
        CHECK(fade.alpha() == 1.0f);
    }
}

TEST_CASE("Only signs get the game object transition", "[spawn]") {
    CHECK(isSignModel(R"(WORLD\GENERIC\HUMAN\PASSIVE DOODADS\SIGNS\BANK01.m2)"));
    CHECK(isSignModel("world/SiGnS/weaponshop01.M2"));
    CHECK(isSignModel("World/SignPosts/StoneSignPointer01.m2"));
    CHECK(isSignModel("World/SIGNPOSTS/WoodSignPointerNice01.m2"));
    CHECK_FALSE(isSignModel("World/Designs/Door.m2"));
    CHECK_FALSE(isSignModel("World/SignsExtra/Chair.m2"));
    CHECK_FALSE(isSignModel("World/Signs/"));
    CHECK_FALSE(isSignModel("World/Mailbox.m2"));
}
