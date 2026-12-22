#pragma once

#include "core/env_flag.hpp"
#include "ui/widget_tree.hpp"
#include "xr/xr_system.hpp"

namespace wowee::xr {

inline bool protectChat() {
    static const bool enabled = core::envFlagEnabled("WOWEE_VR_CHAT_READONLY", true);
    return enabled && (system().sessionRunning() || system().fakeHeadset());
}

// Floating tabs and the dock can be siblings of the scrolling text.
// Anonymous link regions and scrollbar parts inherit their owner's policy.
inline bool chatPart(const ui::WidgetTree& tree, uint32_t id) {
    for (unsigned depth = 0; id && depth < 64; ++depth) {
        const auto* w = tree.get(id);
        if (!w) break;
        const std::string_view name = w->name;
        if (name.starts_with("ChatFrame") || name.starts_with("GeneralDockManager") ||
            name.starts_with("ChatMenu") || name.starts_with("CombatLogQuickButtonFrame") ||
            name == "ChatEditBox" || name == "ChatAlertFrame") return true;
        id = w->parent;
    }
    return false;
}

inline bool chatLocked(const ui::WidgetTree& tree, uint32_t focus) {
    if (!protectChat()) return false;
    const auto* box = tree.get(focus);
    return !(box && box->editFocused && box->isEditBox && chatPart(tree, focus));
}

} // namespace wowee::xr
