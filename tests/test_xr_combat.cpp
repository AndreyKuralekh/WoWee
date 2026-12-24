// Standalone C++20 regression tests for the VR indicators.
#include "xr/xr_combat_art.hpp"
#include "xr/xr_combat.hpp"
#include "xr/xr_combat_effects.hpp"
#include <cassert>
#include <cmath>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace wowee::xr::combat;

int main(int argc, char** argv) {
    for (float input : {0.95f, 0.99f, std::nextafter(1.0f, 0.0f)}) {
        assert(!swing(input, true).ready());
        assert(swing(input, true).arc() < 0.9f);
    }
    assert(swing(1.0f, true).ready());
    assert(swing(1.0f, false).phase == Phase::Blocked);
    assert(!cast(1.0f, false).ready());
    assert(!cast(0.0f, true).ready());
    assert(cast(0.8f, true).arc() < cast(0.2f, true).arc());
    Cooldown timer;
    timer.wait(0.01f, 1);
    timer.wait(0.5f, 2);
    assert(timer.gauge(true).fill == 0.75f);
    timer.wait(1, 0);
    assert(timer.gauge(true).phase == Phase::Waiting);
    Cooldown rounded;
    rounded.wait(1e-9f, 100);
    assert(!rounded.gauge(true).ready());
    const auto ready = Cooldown{}.gauge(true);
    const auto lock = Cooldown{}.gauge(false);
    assert(ready.arc() == 1 && lock.phase == Phase::Blocked && lock.arc() < 1);
    Signal s;
    assert(!s.update(swing(0.95f, true), 10, 1, 0));
    assert(s.update(ready, 10, 1, 0.5));  // missed last countdown frame
    assert(!s.update(ready, 10, 1, 0.7));
    assert(!s.update(lock, 10, 1, 0.8));
    assert(s.update(ready, 10, 1, 0.9));
    assert(!s.update(ready, 10, 2, 0.91));  // target changed mid-flash
    assert(!s.update(cast(0.5f, false), 10, 2, 1));
    assert(!s.update(lock, 10, 2, 1.01));  // interrupted and locked
    assert(!s.update(ready, 11, 2, 1.02)); // new action
    // Layout C: the ribbon shows the true share, only the phase says ready.
    assert(parseLayout("") == Layout::Crescents && parseLayout("A") == Layout::Arcs);
    assert(parseLayout("B") == Layout::Runes && parseLayout("C") == Layout::Crescents);
    assert(parseLayout("0") == Layout::Off && parseLayout("c") == Layout::Off);
    const float almost = std::nextafter(1.0f, 0.0f);
    for (float input : {0.0f, 0.75f, 0.95f, 0.99f, almost}) {
        assert(swing(input, true).share() == input && !swing(input, true).ready());
        assert(percent(swing(input, true).share()) < 100);
    }
    assert(percent(0.999f) == 99 && percent(1) == 100);
    assert(lock.share() == 1 && !lock.ready() && ready.share() == 1);
    assert(resource(0, 100) == 0 && resource(5, 0) < 0 && resource(200, 100) == 1);
    // First sight, and the same action back after hiding: no flash.
    Signal fresh;
    assert(!fresh.update(ready, 10, 1, 0));
    assert(!fresh.update(swing(0.99f, true), 10, 1, 1));
    assert(!fresh.update(Gauge{}, 10, 1, 1.1));
    assert(!fresh.update(ready, 10, 1, 1.2));
    assert(!fresh.update(swing(almost, true), 10, 1, 2));
    assert(fresh.update(ready, 10, 1, 2.1) && !fresh.update(ready, 10, 1, 2.27));
    Fade fade;
    assert(fade.update(true, 10) == 1 && fade.update(false, 0.1f) < 1 && fade.update(false, 10) == 0);
    // Mirrored brackets, bulging outwards, filled from below along the length.
    const auto leftArc = Crescent::make(230, 490, 590, -1), rightArc = Crescent::make(1690, 490, 590, 1);
    const auto near = [](float a, float b) { return std::abs(a - b) < 0.05f; };
    assert(near(leftArc.at(0.5f).x, 230) && near(leftArc.at(0).y, 785) && near(leftArc.at(1).y, 195));
    assert(leftArc.at(0).x > 230 && leftArc.at(0.5f, 5).x < 230);
    for (float t = 0; t < 1; t += 0.1f) {
        assert(near(leftArc.at(t).x + rightArc.at(t).x, 1920) && near(leftArc.at(t).y, rightArc.at(t).y));
        assert(leftArc.at(t + 0.1f).y < leftArc.at(t).y);
    }
    // The target's effects: mine, other debuffs, buffs; slots in order within each.
    {
        constexpr uint64_t me = 7, other = 9;
        const auto aura = [](uint32_t spell, uint8_t flags, uint64_t caster, int32_t ms, int32_t whole, uint8_t n = 0) {
            wowee::game::AuraSlot a;
            a.spellId = spell;
            a.flags = flags;
            a.casterGuid = caster;
            a.durationMs = ms;
            a.maxDurationMs = whole;
            a.charges = n;
            a.receivedAtMs = 1000;
            return a;
        };
        using Kind = Effect::Kind;
        std::vector<wowee::game::AuraSlot> auras = {aura(10, 0, other, -1, -1), aura(20, 0x80, other, 4000, 8000),
                                                    {}, aura(20, 0x80, me, 8000, 8000, 3), aura(30, 0x80, me, -1, -1)};
        const auto set = selectEffects(auras, me, 3000);
        assert(set.count == 4 && set.more == 0);
        // The same spell of two casters stays two effects.
        assert(set.shown[0].spellId == 20 && set.shown[0].kind == Kind::Mine && set.shown[0].count == 3);
        assert(near(set.shown[0].left, 0.75f) && set.shown[1].spellId == 30 && set.shown[1].left < 0);
        assert(set.shown[2].spellId == 20 && set.shown[2].kind == Kind::Debuff && near(set.shown[2].left, 0.25f));
        assert(set.shown[3].spellId == 10 && set.shown[3].kind == Kind::Buff && set.shown[3].left < 0);
        // Run out: gone before the server says so. Renewed: the same place.
        assert(selectEffects(auras, me, 5000).count == 3);
        auras[3].receivedAtMs = 4000;
        assert(selectEffects(auras, me, 4000).shown[0].left == 1 && selectEffects(auras, me, 4000).shown[0].spellId == 20);
        // Too many: the player's own keep their places, the rest are counted.
        for (uint32_t i = 0; i < 6; ++i) auras.insert(auras.begin(), aura(100 + i, 0, other, -1, -1));
        const auto crowd = selectEffects(auras, me, 1500);
        assert(crowd.count == Effects::kShown && crowd.more == 4 && crowd.shown[0].spellId == 20 &&
               crowd.shown[1].spellId == 30 && crowd.shown[2].kind == Kind::Debuff && crowd.shown[3].spellId == 105);
        // Another unit, or none known of it: nothing is left over.
        assert(selectEffects({}, me, 1500).count == 0);
        // No player yet: an aura without a caster is nobody's own.
        assert(selectEffects({aura(1, 0x80, 0, -1, -1)}, 0, 1).shown[0].kind == Kind::Debuff);
    }
    // A long name loses whole letters, Cyrillic ones too, and no space before the dots.
    {
        const auto letters = [](const std::string& text) {
            float n = 0;
            for (const char c : text) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
            return n;
        };
        assert(fitName("Волк", 4, letters) == "Волк");
        assert(fitName("Лесной паук", 10, letters) == "Лесной...");
        assert(fitName("Лесной паук", 7, letters) == "Лесн...");
        assert(fitName("", 0, letters).empty() && fitName("Волк", 1, letters) == "...");
    }
    // The art's list: whole as shipped, refused when a piece is missing or outside.
    if (argc > 1) {
        std::ifstream in(argv[1]);
        std::stringstream text;
        text << in.rdbuf();
        ArtMap art;
        assert(art.read(text));
        assert(art.at(0, Part::Full).present() && !art.at(0, Part::Ready).present() && art.at(2, Part::Lock).present());
        // Counted from the bulge: the channel starts half a width outside it.
        assert(art.at(0, Part::Full).left < -19 && art.at(0, Part::Full).left > -23);
        const std::string whole = text.str();
        const auto cut = whole.find("spell.lock ");
        std::istringstream missing(whole.substr(0, cut) + whole.substr(whole.find('\n', cut) + 1));
        assert(!art.read(missing));
        std::istringstream outside(whole + "mana.full 2000 2 138 766 0 0\n");
        assert(!art.read(outside));
        std::istringstream nothing("");
        assert(!art.read(nothing));
    }
    std::cout << "VR combat indicator checks passed\n";
}
