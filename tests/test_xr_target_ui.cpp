// Standalone C++20 test. Compile with WOWEE_VR and src/ui/widget_tree.cpp.
#include "xr/xr_target_ui.hpp"
#include "ui/widget_tree.hpp"
#include <cassert>
#include <iostream>

int main() {
    using namespace wowee::xr::combat;
    using namespace wowee::ui;
    assert(useSingleTarget("", "") && useSingleTarget("", "C") && useSingleTarget("single", "C"));
    assert(!useSingleTarget("0", "C") && !useSingleTarget("original", ""));
    for (const auto hud : {"0", "A", "B"}) {
        assert(!useSingleTarget("", hud) && !useSingleTarget("single", hud));
    }
    TargetPresentation ui;
    TargetInfo info;
    const auto show = [&](uint64_t target, uint64_t npc, bool frame = true, bool menu = false) {
        return ui.update(true, target, info, npc, frame, menu);
    };
    assert(show(0, 0) == TargetView::Original);
    assert(show(4, 0) == TargetView::Frame);
    assert(show(4, 4) == TargetView::Dialog);
    // Returning to the same speaker with a lingering dropdown.
    assert(show(4, 0) == TargetView::Frame);
    assert(show(4, 4, true, true) == TargetView::Dialog);
    assert(show(4, 0, true, true) == TargetView::Frame);
    ui.details = 4;
    assert(show(4, 4, true, true) == TargetView::Dialog);
    assert(show(5, 4) == TargetView::Frame && !ui.details);
    assert(show(5, 0, false) == TargetView::Plate);
    info.encounter = true;
    assert(show(5, 4) == TargetView::Plate);
    ui.details = 5;
    assert(show(5, 0) == TargetView::Frame);
    assert(show(6, 0, true, true) == TargetView::Plate && !ui.details);
    info.dead = true;
    assert(show(6, 0) == TargetView::Frame);
    info.dead = false;
    assert(show(6, 0, true, true) == TargetView::Frame);
    assert(show(6, 0) == TargetView::Plate);
    ui.details = 6;
    assert(ui.update(false, 6, info, 0, true, false) == TargetView::Original && !ui.details);

    WidgetTree tree;
    const auto button = [&](uint32_t parent, const char* name, float x) {
        const auto id = tree.create(WidgetKind::Frame, parent, name);
        auto* w = tree.get(id);
        w->hasBackdrop = true;
        w->width = 90;
        w->height = 70;
        w->mouseEnabled = w->wheelEnabled = true;
        Anchor a;
        a.point = a.relativePoint = "BOTTOMLEFT";
        a.x = x;
        tree.addPoint(id, a);
        return id;
    };
    const auto target = button(0, "TargetFrame", 20);
    const auto child = button(target, "TargetFramePortrait", 0);
    const auto tot = button(0, "TargetFrameToT", 150);
    const auto player = button(0, "PlayerFrame", 300);
    const auto tip = tree.create(WidgetKind::Frame, 0, "GameTooltip");
    tree.markTooltip(tip);
    tree.setTooltipOwner(tip, child);
    tree.layout(1920, 1080);
    assert(tree.hitTest(40, 30) == child && tree.hitTest(160, 20) == tot);
    for (bool hide : {true, false, true, false}) {
        (void)tree.takeVisibilityChanges();
        assert(tree.setTargetOccluded(hide));
        tree.layout(1920, 1080);
        assert(tree.get(target)->shown && tree.get(child)->visibleChain);
        const auto changes = tree.takeVisibilityChanges();
        for (const auto id : {target, child, tot}) {
            assert(tree.get(id)->visible);
            assert(std::find(changes.begin(), changes.end(), id) == changes.end());
            const auto& order = tree.drawOrder();
            assert((std::find(order.begin(), order.end(), tree.get(id)) != order.end()) == !hide);
        }
        assert(tree.hitTest(40, 30) == (hide ? 0 : child));
        assert(tree.hitTestWheel(40, 30) == (hide ? 0 : child));
        assert(tree.hitTest(160, 20) == (hide ? 0 : tot));
        assert(tree.hitTest(310, 30) == player);
        tree.hideOrphanedTooltips();
        assert(!tree.get(tip)->shown);
    }
    tree.setTargetOccluded(true);
    tree.layout(1920, 1080);
    (void)tree.takeVisibilityChanges();
    tree.get(target)->shown = false;
    tree.layout(1920, 1080);
    const auto changes = tree.takeVisibilityChanges();
    assert(std::count(changes.begin(), changes.end(), target) == 1);
    assert(!tree.get(child)->visible);
    std::cout << "Target presentation, descendants and pointer checks passed\n";
}
