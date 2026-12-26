// Standalone integration test with WOWEE_VR, ImGui, logger and widget_tree.
// Set WOWEE_VR_TARGET_UI=single and WOWEE_VR_COMBAT_HUD=C before running.
#include "xr/xr_target_panel.hpp"
#include <cassert>
#include <iostream>

int main() {
    using namespace wowee::xr::combat;
    using namespace wowee::ui;
    assert(singleTarget());
    ImGui::CreateContext();
    WidgetTree tree;
    const auto frame = [&](const char* name, float x) {
        auto id = tree.create(WidgetKind::Frame, tree.root(), name);
        auto* w = tree.get(id);
        w->width = w->height = 80;
        w->mouseEnabled = w->hasBackdrop = true;
        Anchor a;
        a.point = a.relativePoint = "BOTTOMLEFT";
        a.x = x;
        tree.addPoint(id, a);
        return id;
    };
    const auto target = frame("TargetFrame", 10);
    const auto gossip = frame("GossipFrame", 200);
    const auto menu = frame("DropDownList1", 400);
    TargetPanel panel;
    Display display;
    display.target = 42;
    const auto check = [&](uint64_t speaker, bool dropdown, TargetView expected) {
        tree.get(gossip)->shown = speaker != 0;
        tree.get(menu)->shown = dropdown;
        tree.layout(1920, 1080);
        (void)tree.takeVisibilityChanges();
        if (panel.prepare(tree, display, speaker, true)) tree.layout(1920, 1080);
        assert(display.info.view == expected);
        assert(tree.get(target)->visible);
        assert(tree.hitTest(20, 20) == (expected == TargetView::Frame ? target : 0));
        for (auto id : tree.takeVisibilityChanges()) assert(id != target);
    };
    check(0, false, TargetView::Frame);
    check(42, false, TargetView::Dialog);
    check(0, false, TargetView::Frame);
    check(0, true, TargetView::Frame);
    // No waiting for the dropdown to time out on the second conversation.
    check(42, true, TargetView::Dialog);
    check(0, true, TargetView::Frame);
    check(43, true, TargetView::Frame);
    display.info.encounter = true;
    check(42, false, TargetView::Plate);
    assert(panel.canInspect);
    panel.selection.details = display.target;
    check(0, false, TargetView::Frame);
    panel.pressedTarget = display.target;
    ++display.target;
    check(0, true, TargetView::Plate);
    assert(!panel.selection.details && !panel.pressedTarget);
    ImGui::DestroyContext();
    std::cout << "Repeat dialog, target identity and details checks passed\n";
}
