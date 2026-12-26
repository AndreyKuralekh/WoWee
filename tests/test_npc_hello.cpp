// When a conversation the server refused in silence is asked for again.
#include <catch_amalgamated.hpp>

#include <algorithm>

#include "game/npc_hello.hpp"

using wowee::game::NpcHello;
using Step = NpcHello::Step;

namespace {
NpcHello clickedFrom(float yards) {
    NpcHello h;
    h.guid = 1;
    h.distance = yards;
    return h;
}
NpcHello::Sight at(int64_t ms, float yards) {
    NpcHello::Sight s;
    s.sinceClickMs = s.sinceAskedMs = ms;
    s.distance = yards;
    return s;
}
}  // namespace

TEST_CASE("A click on the way to an NPC is asked again once, on getting there", "[npc_hello]") {
    NpcHello h = clickedFrom(7.3f);
    int asked = 0;
    int64_t askedAt = 0;
    Step last = Step::Wait;
    for (int64_t ms = 0; ms <= 6000 && last != Step::Silent; ms += 13) {
        auto s = at(ms, std::max(3.0f, 7.3f - 7.0f * static_cast<float>(ms) / 1000.0f));
        s.sinceAskedMs = ms - askedAt;
        last = h.next(s);
        REQUIRE(last != Step::TooFar);
        if (last == Step::AskAgain) {
            ++asked;
            askedAt = ms;
            h.askedAgain = true;
            CHECK(ms >= NpcHello::kAnswerMs);
            CHECK(ms < 600);
        }
    }
    CHECK(asked == 1);
    CHECK(last == Step::Silent);
}

TEST_CASE("Never coming up to the NPC is said, and not asked again", "[npc_hello]") {
    const NpcHello h = clickedFrom(12.0f);
    CHECK(h.next(at(1600, 12.0f)) == Step::Wait);
    CHECK(h.next(at(5000, 5.1f)) == Step::Wait);
    CHECK(h.next(at(5001, 5.1f)) == Step::TooFar);
    // Too late to be the same wish.
    CHECK(h.next(at(5001, 3.0f)) == Step::TooFar);
}

TEST_CASE("A refusal from beside the NPC is not asked again", "[npc_hello]") {
    const NpcHello h = clickedFrom(3.0f);
    CHECK(h.next(at(600, 3.0f)) == Step::Wait);
    CHECK(h.next(at(1501, 3.0f)) == Step::Silent);
}

TEST_CASE("Turning to something else drops the click", "[npc_hello]") {
    NpcHello h = clickedFrom(8.0f);
    auto s = at(1000, 3.0f);
    CHECK(h.next(s) == Step::AskAgain);
    s.stillTarget = false;
    CHECK(h.next(s) == Step::Drop);
    s = at(1000, 3.0f);
    s.npcThere = false;
    CHECK(h.next(s) == Step::Drop);
    s = at(1000, 3.0f);
    s.alive = false;
    CHECK(h.next(s) == Step::Drop);
    s = at(1000, 3.0f);
    s.inCombat = true;
    CHECK(h.next(s) == Step::Drop);
    // Clicked in a fight already going on: that is no change of mind.
    h.wasInCombat = true;
    CHECK(h.next(s) == Step::AskAgain);
}
