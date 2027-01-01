#pragma once

#include "xr/xr_combat_hud.hpp"
#include "ui/widget_tree.hpp"
#include <array>

namespace wowee::xr::combat {

// Widget names are looked up by a linear scan. Remember the ids, including
// across a UI reload, but validate each before use. Retry optional frames slowly.
struct FrameRef {
    const char* name;
    uint32_t id = 0;
    int retry = 0;
    const ui::Widget* get(const ui::WidgetTree& tree) {
        if (id) {
            const auto* w = tree.get(id);
            if (w && w->name == name) return w;
            id = 0;
        }
        const int now = ImGui::GetFrameCount();
        if (now < retry) return nullptr;
        const auto* w = tree.findByName(name);
        if (w) id = w->id;
        else retry = now + 30;
        return w;
    }
};

struct TargetPanel {
    TargetPresentation selection;
    FrameRef frame{"TargetFrame"}, dropdown{"DropDownList1"};
    std::array<FrameRef, 6> windows{{{"GossipFrame"}, {"QuestFrame"}, {"MerchantFrame"},
        {"ClassTrainerFrame"}, {"TaxiFrame"}, {"TradeFrame"}}};
    bool canInspect = false;
    bool gameMenuShown = false;
    uint64_t pressedTarget = 0;
    uint64_t lastSpeaker = 0;
    uint32_t lastWindow = 0;
    bool lastDropdown = false;

    bool prepare(ui::WidgetTree& tree, Display& display, uint64_t speaker, bool stereo) {
        const bool enabled = stereo && singleTarget();
        const auto* target = enabled && display.target ? frame.get(tree) : nullptr;
        const bool available = target && target->shown && target->rectW > 0 && target->rectH > 0;
        const auto* menu = available ? dropdown.get(tree) : nullptr;
        const ui::Widget* conversation = nullptr;
        if (enabled && display.target && !display.info.encounter) {
            for (auto& window : windows) {
                const auto* w = window.get(tree);
                if (w && w->shown && w->visible) { conversation = w; break; }
            }
        }
        const auto previous = selection.view;
        const bool dropdownOpen = menu && menu->shown && menu->visible;
        const auto windowId = conversation ? conversation->id : 0;
        const bool changedTarget = selection.previous != display.target;
        const auto view = selection.update(enabled, display.target, display.info, conversation ? speaker : 0,
                                           available, dropdownOpen);
        display.info.view = view;
        canInspect = available && (view == TargetView::Plate ||
                                   (view == TargetView::Frame && selection.details != 0));
        if (!canInspect || changedTarget) pressedTarget = 0;
        if (enabled && (previous != view || changedTarget || lastSpeaker != speaker ||
                        lastWindow != windowId || lastDropdown != dropdownOpen)) {
            const char* name = view == TargetView::Plate ? "plate" : view == TargetView::Frame ? "frame" :
                               view == TargetView::Dialog ? "dialog" : "none";
            LOG_INFO("VR target: ", name, " level=", display.info.level, " reaction=", display.info.reaction,
                     " frame=", available, " details=", selection.details != 0,
                     " guid=", display.target, " speaker=", speaker,
                     " window=", conversation ? conversation->name.c_str() : "-",
                     " dropdown=", dropdownOpen, " encounter=", display.info.encounter,
                     " inspect=", canInspect);
            lastSpeaker = speaker;
            lastWindow = windowId;
            lastDropdown = dropdownOpen;
        }
        // Trigger an immediate solve on transitions, even at the VR 1-in-3 cadence.
        return tree.setTargetOccluded(view == TargetView::Plate || view == TargetView::Dialog);
    }
};

} // namespace wowee::xr::combat
