// Standalone C++20 check. Link with src/ui/widget_tree.cpp.
#include "xr/xr_chat_gate.hpp"
#include <cassert>
#include <iostream>

int main() {
    using namespace wowee;
    using namespace ui;
    WidgetTree tree;
    for (const char* name : {"ChatFrame1", "ChatFrame1Tab", "ChatFrameMenuButton", "ChatFrame10EditBox", "GeneralDockManager", "CombatLogQuickButtonFrame"}) {
        const auto parent = tree.create(WidgetKind::Frame, tree.root(), name);
        const auto child = tree.create(WidgetKind::Frame, parent, "");
        const auto region = tree.create(WidgetKind::FontString, child, "");
        tree.addLinkRect({region,"item:1","test",2,3,41,53});
        assert(xr::chatPart(tree, tree.linkAt(10,10)->widget));
        assert(xr::chatPart(tree, child));
    }
    const auto quest = tree.create(WidgetKind::Frame, tree.root(), "QuestFrame");
    const auto other = tree.create(WidgetKind::FontString, quest, "");
    tree.addLinkRect({other,"quest:1","test",2,3,41,53});
    assert(!xr::chatPart(tree, tree.linkAt(10,10)->widget));
    assert(!xr::chatPart(tree, 0));
    assert(!xr::chatPart(tree, tree.root()));
    tree.get(quest)->parent = quest;
    assert(!xr::chatPart(tree, quest));
    std::cout << "Chat ancestry and overlapping link checks passed\n";
}
