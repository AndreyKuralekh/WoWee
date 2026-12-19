#include <catch_amalgamated.hpp>
#include "rendering/spell_model_loads.hpp"

#include <array>
#include <cmath>

using wowee::rendering::DeferredSpellEffects;
using wowee::rendering::SpellModelLoads;

TEST_CASE("spell layers share reads and ready uploads are limited to one per frame", "[spell-load]") {
    std::array<std::promise<int>, 3> jobs;
    size_t submitted = 0;
    auto start = [&](const std::string&) { return jobs.at(submitted++).get_future(); };
    std::vector<int> published;
    auto publish = [&](uint32_t, const std::string&, std::future<int>& future) {
        published.push_back(future.get());
    };
    SpellModelLoads<int> loads;
    loads.request(1, "hands", start);
    loads.request(1, "hands", start);
    loads.request(2, "chest", start);
    loads.request(3, "impact", start);
    loads.publishOne(start, publish);
    CHECK(published.empty());
    CHECK(submitted == 2);
    CHECK(loads.pending(3));
    jobs[1].set_value(2);
    loads.publishOne(start, publish);
    CHECK(submitted == 3);
    CHECK_FALSE(loads.pending(2));
    jobs[0].set_value(1);
    jobs[2].set_value(3);
    loads.publishOne(start, publish);
    CHECK(published == std::vector<int>{2, 1});
    loads.publishOne(start, publish);
    CHECK(published == std::vector<int>{2, 1, 3});
}

TEST_CASE("map reset rejects an old read even when a new spell reuses its ID", "[spell-load]") {
    std::array<std::promise<int>, 3> jobs;
    size_t submitted = 0;
    auto start = [&](const std::string&) { return jobs.at(submitted++).get_future(); };
    std::vector<int> published;
    auto publish = [&](uint32_t, const std::string&, std::future<int>& future) {
        published.push_back(future.get());
    };
    SpellModelLoads<int> loads;
    loads.request(1, "cast", start);
    loads.request(2, "chest", start);
    loads.request(3, "queued", start);
    loads.reset();
    CHECK_FALSE(loads.pending(1));
    CHECK_FALSE(loads.pending(3));
    loads.request(1, "cast", start);
    jobs[0].set_value(10);
    jobs[1].set_value(20);
    loads.publishOne(start, publish);
    CHECK(published.empty());
    CHECK(loads.pending(1));
    jobs[2].set_value(11);
    loads.publishOne(start, publish);
    CHECK(published == std::vector<int>{11});
}

TEST_CASE("interrupts cancel only precasts and map changes cancel every pending effect", "[spell-load]") {
    DeferredSpellEffects effects;
    std::vector<int> played;
    effects.add(7, true, 0, [&](float) { played.push_back(1); });
    effects.add(7, false, 0, [&](float) { played.push_back(2); });
    effects.add(8, false, 0, [&](float) { played.push_back(3); });
    effects.cancelPrecasts();
    effects.update(0.01f, [](uint32_t id) { return id == 8; });
    CHECK(played == std::vector<int>{2});
    effects.clear();
    effects.update(0.01f, [](uint32_t) { return false; });
    CHECK(played == std::vector<int>{2});
}

TEST_CASE("deferred kits preserve age and can wait for a second layer", "[spell-load]") {
    DeferredSpellEffects effects;
    float elapsed = 0;
    effects.add(1, true, 0, [&](float age) {
        effects.add(2, true, age, [&](float total) { elapsed = total; });
    });
    effects.update(0.03f, [](uint32_t) { return true; });
    effects.update(0.02f, [](uint32_t) { return false; });
    CHECK(elapsed == 0);
    effects.update(0.01f, [](uint32_t) { return false; });
    CHECK(std::abs(elapsed - 0.06f) < 1e-6f);
}
