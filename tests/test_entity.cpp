// Entity, Unit, Player, GameObject, EntityManager tests
#include <catch_amalgamated.hpp>
#include "game/entity.hpp"
#include "game/unit_course.hpp"
#include <algorithm>
#include <memory>

using namespace wowee::game;

TEST_CASE("Entity default construction", "[entity]") {
    Entity e;
    REQUIRE(e.getGuid() == 0);
    REQUIRE(e.getType() == ObjectType::OBJECT);
    REQUIRE(e.getX() == 0.0f);
    REQUIRE(e.getY() == 0.0f);
    REQUIRE(e.getZ() == 0.0f);
    REQUIRE(e.getOrientation() == 0.0f);
}

TEST_CASE("Entity GUID constructor", "[entity]") {
    Entity e(0xDEADBEEF);
    REQUIRE(e.getGuid() == 0xDEADBEEF);
}

TEST_CASE("Entity position set/get", "[entity]") {
    Entity e;
    e.setPosition(1.0f, 2.0f, 3.0f, 1.57f);
    REQUIRE(e.getX() == Catch::Approx(1.0f));
    REQUIRE(e.getY() == Catch::Approx(2.0f));
    REQUIRE(e.getZ() == Catch::Approx(3.0f));
    REQUIRE(e.getOrientation() == Catch::Approx(1.57f));
}

TEST_CASE("Entity ignores positive-duration movement without displacement",
          "[entity][movement]") {
    Entity e;
    e.setPosition(10.0f, 20.0f, 30.0f, 0.0f);

    e.startMoveTo(10.0f, 20.0f, 30.0f, 1.25f, 0.5f);

    REQUIRE_FALSE(e.isEntityMoving());
    REQUIRE_FALSE(e.isActivelyMoving());
    REQUIRE(e.getOrientation() == Catch::Approx(1.25f));
}

TEST_CASE("Entity still interpolates meaningful movement", "[entity][movement]") {
    Entity e;
    e.setPosition(0.0f, 0.0f, 0.0f, 0.0f);

    e.startMoveTo(5.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    REQUIRE(e.isActivelyMoving());

    e.updateMovement(0.5f);
    REQUIRE(e.getX() == Catch::Approx(2.5f));
    REQUIRE(e.isActivelyMoving());
}

TEST_CASE("Entity field set/get/has", "[entity]") {
    Entity e;
    REQUIRE_FALSE(e.hasField(10));

    e.setField(10, 0xCAFE);
    REQUIRE(e.hasField(10));
    REQUIRE(e.getField(10) == 0xCAFE);

    // Overwrite
    e.setField(10, 0xBEEF);
    REQUIRE(e.getField(10) == 0xBEEF);

    // Non-existent returns 0
    REQUIRE(e.getField(999) == 0);
}

TEST_CASE("Unit construction and type", "[entity]") {
    Unit u;
    REQUIRE(u.getType() == ObjectType::UNIT);

    Unit u2(0x123);
    REQUIRE(u2.getGuid() == 0x123);
    REQUIRE(u2.getType() == ObjectType::UNIT);
}

TEST_CASE("Unit name", "[entity]") {
    Unit u;
    REQUIRE(u.getName().empty());
    u.setName("Hogger");
    REQUIRE(u.getName() == "Hogger");
}

TEST_CASE("Unit health", "[entity]") {
    Unit u;
    REQUIRE(u.getHealth() == 0);
    REQUIRE(u.getMaxHealth() == 0);

    u.setHealth(500);
    u.setMaxHealth(1000);
    REQUIRE(u.getHealth() == 500);
    REQUIRE(u.getMaxHealth() == 1000);
}

TEST_CASE("Unit power by type", "[entity]") {
    Unit u;
    u.setPowerType(0); // mana
    u.setPower(200);
    u.setMaxPower(500);

    REQUIRE(u.getPower() == 200);
    REQUIRE(u.getMaxPower() == 500);
    REQUIRE(u.getPowerByType(0) == 200);
    REQUIRE(u.getMaxPowerByType(0) == 500);

    // Set rage (type 1)
    u.setPowerByType(1, 50);
    u.setMaxPowerByType(1, 100);
    REQUIRE(u.getPowerByType(1) == 50);
    REQUIRE(u.getMaxPowerByType(1) == 100);

    // Out of bounds clamps
    REQUIRE(u.getPowerByType(7) == 0);
    REQUIRE(u.getMaxPowerByType(7) == 0);
}

TEST_CASE("Unit level, entry, displayId", "[entity]") {
    Unit u;
    REQUIRE(u.getLevel() == 1); // default
    u.setLevel(80);
    REQUIRE(u.getLevel() == 80);

    u.setEntry(1234);
    REQUIRE(u.getEntry() == 1234);

    u.setDisplayId(5678);
    REQUIRE(u.getDisplayId() == 5678);
}

TEST_CASE("Unit flags", "[entity]") {
    Unit u;
    u.setUnitFlags(0x01);
    REQUIRE(u.getUnitFlags() == 0x01);

    REQUIRE_FALSE(u.hasCreepVisibility());
    u.setVisibilityFlags(UNIT_VIS_FLAG_CREEP);
    REQUIRE(u.getVisibilityFlags() == UNIT_VIS_FLAG_CREEP);
    REQUIRE(u.hasCreepVisibility());
    u.clearCreepVisibility();
    REQUIRE_FALSE(u.hasCreepVisibility());
    REQUIRE((u.getVisibilityFlags() & UNIT_VIS_FLAG_CREEP) == 0);

    u.setDynamicFlags(0x02);
    REQUIRE(u.getDynamicFlags() == 0x02);

    u.setNpcFlags(0x04);
    REQUIRE(u.getNpcFlags() == 0x04);
    REQUIRE(u.isInteractable());

    u.setNpcFlags(0);
    REQUIRE_FALSE(u.isInteractable());
}

TEST_CASE("Corpse state uses the real dynamic dead bit", "[entity][corpse]") {
    REQUIRE(isUnitCorpseState(0, 100, 0));
    REQUIRE(isUnitCorpseState(0, 0, UNIT_DYNFLAG_DEAD));
    REQUIRE(isUnitCorpseState(0, 0, UNIT_DYNFLAG_LOOTABLE));

    REQUIRE_FALSE(isUnitCorpseState(100, 100, 0));
    // Regression: 0x08 is tapped-by-player, not dead.
    REQUIRE_FALSE(isUnitCorpseState(100, 100, UNIT_DYNFLAG_TAPPED_BY_PLAYER));
    REQUIRE(UNIT_DYNFLAG_DEAD == 0x00000020);
}

TEST_CASE("Unit faction and hostility", "[entity]") {
    Unit u;
    u.setFactionTemplate(14); // Undercity
    REQUIRE(u.getFactionTemplate() == 14);

    REQUIRE_FALSE(u.isHostile());
    u.setHostile(true);
    REQUIRE(u.isHostile());
}

TEST_CASE("Unit mount display ID", "[entity]") {
    Unit u;
    REQUIRE(u.getMountDisplayId() == 0);
    u.setMountDisplayId(14374);
    REQUIRE(u.getMountDisplayId() == 14374);
}

TEST_CASE("Player inherits Unit", "[entity]") {
    Player p(0xABC);
    REQUIRE(p.getType() == ObjectType::PLAYER);
    REQUIRE(p.getGuid() == 0xABC);

    // Player inherits Unit name - regression test for the shadowed-field fix
    p.setName("Arthas");
    REQUIRE(p.getName() == "Arthas");

    p.setLevel(80);
    REQUIRE(p.getLevel() == 80);
}

TEST_CASE("GameObject construction", "[entity]") {
    GameObject go(0x999);
    REQUIRE(go.getType() == ObjectType::GAMEOBJECT);
    REQUIRE(go.getGuid() == 0x999);

    go.setName("Mailbox");
    REQUIRE(go.getName() == "Mailbox");

    go.setEntry(42);
    REQUIRE(go.getEntry() == 42);

    go.setDisplayId(100);
    REQUIRE(go.getDisplayId() == 100);
}

TEST_CASE("EntityManager add/get/has/remove", "[entity]") {
    EntityManager mgr;
    REQUIRE(mgr.getEntityCount() == 0);

    auto unit = std::make_shared<Unit>(1);
    unit->setName("TestUnit");
    mgr.addEntity(1, unit);

    REQUIRE(mgr.getEntityCount() == 1);
    REQUIRE(mgr.hasEntity(1));
    REQUIRE_FALSE(mgr.hasEntity(2));

    auto retrieved = mgr.getEntity(1);
    REQUIRE(retrieved != nullptr);
    REQUIRE(retrieved->getGuid() == 1);

    mgr.removeEntity(1);
    REQUIRE_FALSE(mgr.hasEntity(1));
    REQUIRE(mgr.getEntityCount() == 0);
}

TEST_CASE("EntityManager clear", "[entity]") {
    EntityManager mgr;
    mgr.addEntity(1, std::make_shared<Entity>(1));
    mgr.addEntity(2, std::make_shared<Entity>(2));
    REQUIRE(mgr.getEntityCount() == 2);

    mgr.clear();
    REQUIRE(mgr.getEntityCount() == 0);
}

TEST_CASE("EntityManager null entity rejected", "[entity]") {
    EntityManager mgr;
    mgr.addEntity(1, nullptr);
    // Null should be rejected (logged warning, not stored)
    REQUIRE(mgr.getEntityCount() == 0);
}

TEST_CASE("EntityManager getEntities returns all", "[entity]") {
    EntityManager mgr;
    mgr.addEntity(10, std::make_shared<Unit>(10));
    mgr.addEntity(20, std::make_shared<Player>(20));
    mgr.addEntity(30, std::make_shared<GameObject>(30));

    const auto& all = mgr.getEntities();
    REQUIRE(all.size() == 3);
    REQUIRE(all.count(10) == 1);
    REQUIRE(all.count(20) == 1);
    REQUIRE(all.count(30) == 1);
}

TEST_CASE("EntityManager spatial query filters nearby entities", "[entity][spatial]") {
    EntityManager mgr;
    auto origin = std::make_shared<Unit>(1);
    origin->setPosition(-10.0f, -10.0f, 0.0f, 0.0f);
    auto nearby = std::make_shared<Unit>(2);
    nearby->setPosition(20.0f, 15.0f, 0.0f, 0.0f);
    auto distant = std::make_shared<Unit>(3);
    distant->setPosition(500.0f, 500.0f, 0.0f, 0.0f);
    mgr.addEntity(1, origin);
    mgr.addEntity(2, nearby);
    mgr.addEntity(3, distant);

    const auto result = mgr.getEntitiesNear(0.0f, 0.0f, 50.0f);
    REQUIRE(result.size() == 2);
    REQUIRE(std::any_of(result.begin(), result.end(), [](const auto& e) { return e->getGuid() == 1; }));
    REQUIRE(std::any_of(result.begin(), result.end(), [](const auto& e) { return e->getGuid() == 2; }));
    REQUIRE_FALSE(std::any_of(result.begin(), result.end(), [](const auto& e) { return e->getGuid() == 3; }));
}

// ── The server's paths ──────────────────────────────────────────────

namespace {
constexpr double kStart = 1000.0;
/// East ten yards, then north ten, at two yards a second.
UnitPath corner() { return {{{0, 0, 0}, {10, 0, 0}, {10, 10, 0}}, kStart, 10.0f}; }
}

TEST_CASE("a path is straight from point to point, by the clock", "[unitpath]") {
    const UnitPath path = corner();
    CHECK(path.length() == Catch::Approx(20.0f));
    CHECK(path.at(kStart - 1).position == glm::vec3(0, 0, 0));
    CHECK(path.at(kStart + 2.5).position.x == Catch::Approx(5.0f));
    CHECK(path.at(kStart + 2.5).position.y == 0.0f);  // a curve bows out here
    CHECK(path.at(kStart + 7.5).position.x == Catch::Approx(10.0f));
    CHECK(path.at(kStart + 7.5).position.y == Catch::Approx(5.0f));
    CHECK_FALSE(path.at(kStart + 9.9).arrived);
    CHECK(path.at(kStart + 10).arrived);
    CHECK(path.at(kStart + 99).position == glm::vec3(10, 10, 0));
}

TEST_CASE("a loop goes round", "[unitpath]") {
    const UnitPath loop({{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 0, 0}}, kStart, 8.0f, false, true);
    CHECK_FALSE(loop.at(kStart + 80).arrived);
    CHECK(glm::distance(loop.at(kStart + 1).position, loop.at(kStart + 81).position) < 0.01f);
}

TEST_CASE("a curve goes through its points, a doubled one too", "[unitpath]") {
    const UnitPath path({{0, 0, 0}, {0, 0, 0}, {10, 0, 0}, {10, 10, 0}}, kStart, 10.0f, true, false, {-1, 0, 0});
    CHECK(path.at(kStart).position == glm::vec3(0, 0, 0));
    float nearest = 99.0f;
    for (int i = 0; i <= 1000; ++i) {
        const auto place = path.at(kStart + i * 0.01);
        REQUIRE(std::isfinite(place.position.x));
        nearest = std::min(nearest, glm::distance(place.position, glm::vec3(10, 0, 0)));
    }
    CHECK(nearest < 0.05f);
    CHECK(path.at(kStart + 10).position == glm::vec3(10, 10, 0));
}

TEST_CASE("a unit seen half way is half way, and faces where it goes", "[unitpath]") {
    Unit e(1);
    e.setPosition(10, 5, 0, 0);
    e.followPath(corner(), {.end = PathFacing::End::Angle, .angle = 0.5f}, kStart + 7.5);
    CHECK(e.updatePath(kStart + 7.5) == 0);
    CHECK(e.getY() == Catch::Approx(5.0f));
    CHECK(e.getLatestY() == Catch::Approx(5.0f));
    CHECK(e.getOrientation() == Catch::Approx(-1.5708f));  // canonical yaw runs the other way
    e.updatePath(kStart + 10);
    CHECK(e.getOrientation() == Catch::Approx(0.5f));
}

TEST_CASE("facing on the way: fixed, backwards, a target at the end", "[unitpath]") {
    Unit e(1);
    e.setPosition(0, 0, 0, 2.0f);
    e.followPath(corner(), {.on = PathFacing::On::Fixed}, kStart);
    e.updatePath(kStart + 1);
    CHECK(e.getOrientation() == 2.0f);
    e.followPath(corner(), {.on = PathFacing::On::Backwards, .end = PathFacing::End::Target, .target = 7}, kStart);
    CHECK(e.updatePath(kStart + 1) == 0);
    CHECK(std::abs(e.getOrientation()) == Catch::Approx(3.14159f));
    CHECK(e.updatePath(kStart + 10) == 7);
    CHECK(e.updatePath(kStart + 10.1) == 0);  // once
}

TEST_CASE("a slip is made up in steps, a teleport at once", "[unitpath]") {
    Unit e(1);
    e.setPosition(-2, 0, 0, 0);
    e.followPath(corner(), {}, kStart);
    float before = e.getX();
    for (int i = 0; i <= 60; ++i) {
        e.updatePath(kStart + i / 60.0);
        CHECK(e.getX() - before < 0.3f);
        CHECK(e.getX() >= before);
        before = e.getX();
    }
    CHECK(e.getX() == Catch::Approx(2.0f));
    e.setPosition(-30, 0, 0, 0);
    e.followPath(corner(), {}, kStart);
    e.updatePath(kStart);
    CHECK(e.getX() == 0.0f);
}

TEST_CASE("steps go on over the gap between two paths, not after a stop", "[unitpath]") {
    Unit e(1);
    e.followPath(corner(), {}, kStart);
    e.updatePath(kStart + 10.06);
    CHECK_FALSE(e.isActivelyMoving());
    CHECK(e.isStriding());
    CHECK(e.getY() == 10.0f);  // and does not drift on
    for (int i = 0; i < 4; ++i) e.updatePath(kStart + 10.3);
    CHECK_FALSE(e.isStriding());
    CHECK_FALSE(e.followsPath());

    // Nor for a turn on the spot between them; one of its own takes no steps.
    e.followPath(corner(), {}, kStart);
    e.updatePath(kStart + 10.01);
    e.followPath(UnitPath({{10, 10, 0}, {10, 10, 0}}, kStart + 10.02, 0.001f), {}, kStart + 10.02);
    e.updatePath(kStart + 10.03);
    CHECK(e.isStriding());
    Unit still(2);
    still.followPath(UnitPath({{0, 0, 0}, {0, 0, 0}}, kStart, 0.001f), {}, kStart);
    still.updatePath(kStart + 0.01);
    CHECK_FALSE(still.isStriding());

    e.followPath(corner(), {}, kStart);
    e.updatePath(kStart + 5);
    e.stopAt({10, 0, 0}, {}, kStart + 5);
    e.updatePath(kStart + 5);
    CHECK_FALSE(e.isStriding());
}

TEST_CASE("the body turns to the new way over a few frames, the short way round", "[unitpath]") {
    Unit e(1);
    e.setOrientation(3.0f);
    e.turnBody(0.01f);
    CHECK(e.getBodyOrientation() == 3.0f);  // nothing to turn from yet
    e.setOrientation(-3.0f);
    e.turnBody(1.0f / 72);
    CHECK(e.getBodyOrientation() > 3.0f);
    for (int i = 0; i < 72; ++i) e.turnBody(1.0f / 72);
    CHECK(e.getBodyOrientation() == -3.0f);
}

// ── Other players, between two of their messages ────────────────────

namespace {
MovementInfo said(MovementFlags a, MovementFlags b = MovementFlags::NONE) {
    MovementInfo info{};
    info.flags = static_cast<uint32_t>(a) | static_cast<uint32_t>(b);
    return info;
}
UnitCourse course(const MovementInfo& info, float yaw = 0.0f) {
    return unitCourseFrom(info, {}, glm::vec3(0.0f), yaw, kStart);
}
}

TEST_CASE("a runner goes on at its speed, whichever way it steps", "[unitcourse]") {
    CHECK(course(said(MovementFlags::FORWARD)).where(kStart + 0.5).position.x == Catch::Approx(3.5f));
    // Canonical y is north turned over: facing a quarter left is down it.
    const auto north = course(said(MovementFlags::FORWARD), 1.5707963f).where(kStart + 0.5).position;
    CHECK(std::abs(north.x) < 0.001f);
    CHECK(north.y == Catch::Approx(-3.5f));
    const auto left = course(said(MovementFlags::STRAFE_LEFT)).where(kStart + 0.5).position;
    CHECK(left.y == Catch::Approx(-3.5f));
    CHECK(course(said(MovementFlags::BACKWARD)).where(kStart + 1).position.x == Catch::Approx(-4.5f));
    CHECK(course(said(MovementFlags::FORWARD, MovementFlags::WALKING)).where(kStart + 1).position.x == Catch::Approx(2.5f));
    const auto both = course(said(MovementFlags::FORWARD, MovementFlags::STRAFE_LEFT)).where(kStart + 1).position;
    CHECK(glm::length(both) == Catch::Approx(7.0f));  // no faster for two keys
    CHECK_FALSE(course(said(MovementFlags::FORWARD, MovementFlags::ROOT)).goes());
}

TEST_CASE("a turn on the run is an arc", "[unitcourse]") {
    const auto c = course(said(MovementFlags::FORWARD, MovementFlags::TURN_LEFT));
    glm::vec2 p(0.0f);
    for (int i = 0; i < 1000; ++i) {
        const float yaw = 3.14159265f * (i + 0.5f) / 1000.0f;
        p += glm::vec2(std::cos(yaw), -std::sin(yaw)) * 0.007f;
    }
    const auto place = c.where(kStart + 1);
    CHECK(glm::distance(glm::vec2(place.position), p) < 0.01f);
    CHECK(place.yaw == Catch::Approx(3.14159f));
}

TEST_CASE("in the air and in the water", "[unitcourse]") {
    auto jump = said(MovementFlags::FORWARD, MovementFlags::FALLING);
    jump.jumpXYSpeed = 5.0f;
    CHECK(course(jump).where(kStart + 1).position.x == Catch::Approx(5.0f));
    auto dive = said(MovementFlags::FORWARD, MovementFlags::SWIMMING);
    dive.pitch = -1.5707963f;
    const auto down = course(dive).where(kStart + 1).position;
    CHECK(down.z == Catch::Approx(-4.722222f));
    CHECK(std::abs(down.x) < 0.001f);
}

TEST_CASE("a player unheard of stops, and one that stopped is let go", "[unitcourse]") {
    Player e(1);
    e.setCourse(course(said(MovementFlags::FORWARD)), kStart);
    CHECK(e.isStriding());
    e.updateCourse(kStart + 1.0);
    CHECK(e.getX() == Catch::Approx(7.0f));
    CHECK(e.getLatestX() == Catch::Approx(7.0f));
    e.updateCourse(kStart + 5.0);
    CHECK_FALSE(e.isStriding());
    CHECK(e.getX() == Catch::Approx(7.0f * static_cast<float>(UnitCourse::kLongest)));
    e.updateCourse(kStart + 5.1);
    CHECK_FALSE(e.holdsCourse());

    e.setPosition(0.5f, 0, 0, 0);
    e.setCourse(course(said(MovementFlags::NONE), 1.0f), kStart);
    CHECK_FALSE(e.isStriding());
    CHECK(e.getX() == Catch::Approx(0.5f));  // eased back, not thrown
    e.updateCourse(kStart + 1.0);
    e.setOrientation(2.0f);
    e.updateCourse(kStart + 1.1);
    CHECK(e.getX() == 0.0f);
    CHECK(e.getOrientation() == 2.0f);
}

TEST_CASE("another message does not hold a runner for a frame", "[unitcourse]") {
    Player e(1);
    e.setCourse(course(said(MovementFlags::FORWARD)), kStart);
    e.updateCourse(kStart + 0.49);
    auto next = course(said(MovementFlags::FORWARD));
    next.position.x = 3.0f;  // half a yard short of where it was thought
    next.at = kStart + 0.5;
    e.setCourse(next, kStart + 0.5);
    CHECK(e.getX() == Catch::Approx(3.5f));
    e.updateCourse(kStart + 1.0);
    CHECK(e.getX() == Catch::Approx(6.5f));
}

TEST_CASE("a message late by chance is dated by its sender", "[unitcourse]") {
    SenderClock clock;
    CHECK(clock.sentAt(1000, 50.0) == Catch::Approx(50.0));
    CHECK(clock.sentAt(1500, 50.56) == Catch::Approx(50.502));
    CHECK(clock.sentAt(2000, 50.98) == Catch::Approx(50.98));   // quicker than ever
    CHECK(clock.sentAt(900000, 51.5) == Catch::Approx(51.5));  // another clock
}
