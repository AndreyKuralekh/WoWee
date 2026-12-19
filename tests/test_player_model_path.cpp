// Which body a character wears.
//
// Gender alone does not answer it. A nonbinary character picks one of the two
// models and that choice lives on the character, so every path that loads a
// body or its skins has to be told about it.
//
// Three did not agree. The character screen's preview passed the choice, the
// world spawn took the default, and the skin textures were chosen from gender
// alone - so a nonbinary character who picked the female body saw it in the
// paper doll, a male body in the world, and would have had male skins painted
// on a female mesh. Nothing raises for any of that; it is only visible by
// looking at the character.
#include <catch_amalgamated.hpp>

#include <string>
#include <vector>

#include "game/character.hpp"
#include "core/player_model_loads.hpp"
#include "core/game_object_loads.hpp"

using wowee::game::Gender;
using wowee::game::getPlayerModelPath;
using wowee::game::Race;

namespace {

bool isFemalePath(const std::string& path) {
    return path.find("\\Female\\") != std::string::npos;
}

}  // namespace

TEST_CASE("male and female take their own body whatever the flag says",
          "[model-path]") {
    // The flag only speaks for the nonbinary case; it must not override a
    // gender that has already answered.
    CHECK_FALSE(isFemalePath(getPlayerModelPath(Race::HUMAN, Gender::MALE, false)));
    CHECK_FALSE(isFemalePath(getPlayerModelPath(Race::HUMAN, Gender::MALE, true)));
    CHECK(isFemalePath(getPlayerModelPath(Race::HUMAN, Gender::FEMALE, false)));
    CHECK(isFemalePath(getPlayerModelPath(Race::HUMAN, Gender::FEMALE, true)));
}

TEST_CASE("a nonbinary character wears the body they chose", "[model-path]") {
    CHECK(isFemalePath(getPlayerModelPath(Race::HUMAN, Gender::NONBINARY, true)));
    CHECK_FALSE(isFemalePath(getPlayerModelPath(Race::HUMAN, Gender::NONBINARY, false)));
}

TEST_CASE("the choice holds for every race", "[model-path]") {
    // A race that ignored it would put one character in the wrong body, which
    // is harder to notice than all of them being wrong.
    for (const Race race : {Race::HUMAN, Race::ORC, Race::DWARF, Race::NIGHT_ELF,
                            Race::UNDEAD, Race::TAUREN, Race::GNOME, Race::TROLL,
                            Race::BLOOD_ELF, Race::DRAENEI}) {
        INFO("race " << static_cast<int>(race));
        const std::string chose = getPlayerModelPath(race, Gender::NONBINARY, true);
        const std::string other = getPlayerModelPath(race, Gender::NONBINARY, false);
        REQUIRE_FALSE(chose.empty());
        REQUIRE_FALSE(other.empty());
        CHECK(isFemalePath(chose));
        CHECK_FALSE(isFemalePath(other));
        CHECK(chose != other);
    }
}

TEST_CASE("the path names the race it was asked for", "[model-path]") {
    CHECK(getPlayerModelPath(Race::ORC, Gender::MALE).find("Orc") != std::string::npos);
    CHECK(getPlayerModelPath(Race::TAUREN, Gender::FEMALE).find("Tauren") != std::string::npos);
}

TEST_CASE("a character carries its own answer", "[model-path]") {
    // The overload the callers with a Character in hand use; it must read the
    // same flag rather than defaulting like the two-argument form.
    wowee::game::Character ch;
    ch.race = Race::HUMAN;
    ch.gender = Gender::NONBINARY;
    ch.useFemaleModel = true;
    CHECK(isFemalePath(getPlayerModelPath(ch)));
    ch.useFemaleModel = false;
    CHECK_FALSE(isFemalePath(getPlayerModelPath(ch)));
}

TEST_CASE("remote model cache keys follow the same fallback as model paths", "[model-path]") {
    using wowee::core::playerModelKey;
    const auto fallback = playerModelKey(Race::HUMAN, Gender::MALE);
    CHECK(playerModelKey(static_cast<Race>(255), Gender::FEMALE) == fallback);
    CHECK(playerModelKey(Race::HUMAN, Gender::NONBINARY) == fallback);
    CHECK(playerModelKey(Race::HUMAN, Gender::FEMALE) != fallback);
    CHECK(playerModelKey(Race::ORC, Gender::MALE) != fallback);
}

TEST_CASE("remote model requests share work and bound concurrent reads", "[model-path]") {
    using wowee::core::PlayerModelLoads;
    PlayerModelLoads loads;
    std::promise<PlayerModelLoads::Model> tasks[3];
    size_t started = 0;
    auto start = [&] {
        REQUIRE(started < 3);
        return tasks[started++].get_future();
    };
    CHECK_FALSE(loads.poll(1, start));
    CHECK_FALSE(loads.poll(1, start));
    REQUIRE(started == 1);
    CHECK_FALSE(loads.poll(2, start));
    CHECK_FALSE(loads.poll(3, start));
    REQUIRE(started == 2);
    // A completed decode frees the slot before its player reaches the head.
    tasks[0].set_value(nullptr);
    CHECK_FALSE(loads.poll(3, start));
    REQUIRE(started == 3);
    auto failed = loads.poll(1, start);
    REQUIRE(failed.has_value());
    CHECK_FALSE(*failed);
}

TEST_CASE("remote decodes cannot escape a world reset", "[model-path]") {
    using wowee::core::PlayerModelLoads;
    PlayerModelLoads loads;
    std::promise<PlayerModelLoads::Model> oldWorld, newWorld;
    CHECK_FALSE(loads.poll(7, [&] { return oldWorld.get_future(); }));
    loads.discardFinished();
    loads.clear();
    oldWorld.set_value(nullptr);
    CHECK_FALSE(loads.poll(7, [&] { return newWorld.get_future(); }));
    newWorld.set_value(nullptr);
    loads.discardFinished();
    std::promise<PlayerModelLoads::Model> retry;
    CHECK_FALSE(loads.poll(7, [&] { return retry.get_future(); }));
}

namespace {
struct ObjectSpawn { uint64_t guid; uint32_t displayId; };
struct ObjectLoads {
    wowee::core::GameObjectLoads<ObjectSpawn, int> loads;
    std::deque<std::promise<int>> reads;
    std::deque<ObjectSpawn> published;
    int result = 0;
    bool add(uint64_t guid, uint32_t display, const char* path = "prop.m2") {
        return loads.enqueue({guid, display}, path, [&](const auto&) {
            return reads.emplace_back().get_future();
        });
    }
    void pump() {
        loads.publishOne([&](auto targets, int n) {
            published = std::move(targets);
            result = n;
        });
    }
};
}

TEST_CASE("game objects share one read and skip a despawned target", "[game-object]") {
    ObjectLoads q;
    CHECK(q.add(1, 5));
    CHECK(q.add(2, 5));
    CHECK(q.add(3, 5));
    CHECK(q.reads.size() == 1);
    q.loads.cancel(1);
    q.pump();
    CHECK(q.published.empty());
    q.reads.at(0).set_value(45);
    q.pump();
    REQUIRE(q.published.size() == 2);
    CHECK(q.published.front().guid == 2);
    CHECK(q.published.back().guid == 3);
    CHECK(q.loads.empty());
}

TEST_CASE("game object paths distinguish overrides and ready jobs retain slots", "[game-object]") {
    ObjectLoads q;
    CHECK(q.add(1, 5));
    CHECK(q.add(2, 5, "override.m2"));
    CHECK_FALSE(q.add(3, 6));
    q.reads.at(1).set_value(20);
    CHECK_FALSE(q.add(3, 6));
    q.pump();
    CHECK(q.result == 20);
    CHECK(q.add(3, 6));
    q.reads.at(0).set_value(10);
    q.reads.at(2).set_value(30);
    q.pump();
    CHECK(q.result == 10);
    CHECK_FALSE(q.loads.empty());
    q.pump();
    CHECK(q.result == 30);
    CHECK(q.loads.empty());
}

TEST_CASE("late object read cannot restore an old display or survive a reset", "[game-object]") {
    ObjectLoads q;
    CHECK(q.add(7, 5));
    q.loads.cancel(7);
    CHECK(q.add(7, 6));
    q.reads.at(0).set_value(1);
    q.pump();
    CHECK(q.published.empty());
    q.reads.at(1).set_value(2);
    q.pump();
    REQUIRE(q.published.size() == 1);
    CHECK(q.published.front().displayId == 6);
    CHECK(q.add(8, 6));
    q.reads.at(2).set_value(3);
    q.loads.clear();
    q.pump();
    CHECK(q.result == 2);
    CHECK(q.loads.empty());
}

TEST_CASE("another ship waits through the read and every incremental upload", "[game-object]") {
    using wowee::core::wmoDisplayPending;
    struct Read { uint32_t displayId; };
    struct Upload { Read result; };
    std::deque<Read> reads{{3015}};
    std::deque<Upload> uploads;
    CHECK(wmoDisplayPending(3015, reads, uploads));
    CHECK_FALSE(wmoDisplayPending(7546, reads, uploads));
    uploads.push_back({reads.front()});
    reads.clear();
    CHECK(wmoDisplayPending(3015, reads, uploads));
    reads.push_back({7546});
    CHECK(wmoDisplayPending(7546, reads, uploads));
    CHECK(wmoDisplayPending(3015, reads, uploads));
    uploads.clear();
    CHECK_FALSE(wmoDisplayPending(3015, reads, uploads));
}

TEST_CASE("player skin decodes keep race and gender above all appearance bits", "[player-skin]") {
    using namespace wowee::core;
    PlayerAssetLoads<int> loads;
    const auto a = playerSkinKey(4, 0, 0xffffffff);
    const auto b = playerSkinKey(4, 1, 0xffffffff);
    const auto c = playerSkinKey(1, 0, 0xffffffff);
    CHECK(a != b);
    CHECK(a != c);
    CHECK(a != playerSkinKey(4, 0, 0xfffffffe));
    std::promise<int> first, second;
    CHECK_FALSE(loads.poll(a, [&] { return first.get_future(); }));
    CHECK_FALSE(loads.poll(b, [&] { return second.get_future(); }));
    second.set_value(2);
    CHECK(loads.poll(b, [&] { return second.get_future(); }) == 2);
    loads.discardFinished();
    first.set_value(1);
    CHECK(loads.poll(a, [&] { return first.get_future(); }) == 1);
}

TEST_CASE("two ships share a cold transport part but keep separate template cursors", "[transport-part]") {
    using namespace wowee::core;
    GameObjectLoads<TransportPartRequest, int> loads;
    std::promise<int> part;
    unsigned reads = 0, uploads = 0;
    const auto submit = [&](const auto&) { ++reads; return part.get_future(); };
    std::vector<PendingTransportDoodadBatch> batches{
        {1, 55, 71, 207, 208}, {2, 55, 72, 207, 208}};
    for (auto& b : batches)
        b.waiting = loads.enqueue({b.guid, b.instanceId, 17, b.nextIndex, "sail.m2"}, "sail.m2", submit);
    REQUIRE(reads == 1);
    auto publish = [&](const auto& targets, int result) {
        publishTransportPart(batches, targets, [&](const auto& target) {
            ++uploads;
            CHECK(target.displayId == 17);
            return result == 42;
        });
    };
    loads.publishOne(publish);
    CHECK(uploads == 0);
    CHECK(batches[0].waiting);
    part.set_value(42);
    loads.publishOne(publish);
    CHECK(uploads == 1);
    for (const auto& b : batches) {
        CHECK_FALSE(b.waiting);
        CHECK(b.nextIndex == 207);
    }
}

TEST_CASE("a late transport read cannot advance a replacement ship or a later template", "[transport-part]") {
    using namespace wowee::core;
    std::vector<PendingTransportDoodadBatch> batches{
        {1, 55, 81, 3, 9, 2, true}, {2, 55, 72, 4, 9, 3, true}};
    std::vector<TransportPartRequest> requests{
        {1, 71, 17, 3, "wheel.m2"}, {2, 72, 17, 3, "wheel.m2"}};
    unsigned uploads = 0;
    const auto fail = [&](const auto&) { ++uploads; return false; };
    publishTransportPart(batches, requests, fail);
    CHECK(uploads == 0);
    CHECK(batches[0].waiting);
    CHECK(batches[1].waiting);
    requests[1].index = 4;
    publishTransportPart(batches, requests, fail);
    CHECK(uploads == 1);
    CHECK(batches[0].nextIndex == 3);
    CHECK(batches[1].nextIndex == 5);
    CHECK_FALSE(batches[1].waiting);
    CHECK(batches[1].spawnedDoodads == 3);
}

TEST_CASE("despawning a ship during a shared read only cancels its own part", "[transport-part]") {
    using namespace wowee::core;
    GameObjectLoads<TransportPartRequest, int> loads;
    std::promise<int> part;
    const auto submit = [&](const auto&) { return part.get_future(); };
    REQUIRE(loads.enqueue({1, 71, 17, 0, "lamp.m2"}, "lamp.m2", submit));
    REQUIRE(loads.enqueue({2, 72, 17, 1, "lamp.m2"}, "lamp.m2", submit));
    loads.cancel(1);
    part.set_value(42);
    loads.publishOne([](const auto& targets, int) {
        REQUIRE(targets.size() == 1);
        CHECK(targets.front().instanceId == 72);
    });
    CHECK(loads.empty());
}
