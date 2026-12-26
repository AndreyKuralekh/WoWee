#pragma once

#include "xr/xr_combat.hpp"
#include <cstdlib>
#include <string_view>

namespace wowee::xr::combat {

inline bool useSingleTarget(std::string_view ui, std::string_view hud) {
    return (ui.empty() || ui == "single") && parseLayout(hud) == Layout::Crescents;
}

inline bool singleTarget() {
    static const bool enabled = [] {
        const char* ui = std::getenv("WOWEE_VR_TARGET_UI");
        const char* hud = std::getenv("WOWEE_VR_COMBAT_HUD");
        return useSingleTarget(ui ? ui : "", hud ? hud : "");
    }();
    return enabled;
}

enum class TargetView { Original, Frame, Plate, Dialog };

struct TargetInfo {
    TargetView view = TargetView::Original;
    uint32_t level = 0;
    int reaction = 4;
    int rank = 0;
    uint64_t portrait = 0;
    bool encounter = false;
    bool dead = false;
    bool sample = false;
};

struct TargetPresentation {
    uint64_t details = 0;
    uint64_t previous = 0;
    TargetView view = TargetView::Original;

    TargetView update(bool active, uint64_t target, const TargetInfo& info, uint64_t speaker,
                      bool frameAvailable, bool menuOpen) {
        const bool same = target == previous;
        previous = active ? target : 0;
        if (!active || target != details || !frameAvailable) details = 0;
        if (!active || !target) return view = TargetView::Original;
        // An open conversation with this unit supersedes a lingering dropdown
        // (including unrelated menus) and the explicitly expanded portrait.
        if (speaker == target && !info.encounter) return view = TargetView::Dialog;
        if (details || (same && menuOpen && view == TargetView::Frame && frameAvailable))
            return view = TargetView::Frame;
        if (info.dead || (!info.encounter && frameAvailable)) return view = TargetView::Frame;
        return view = TargetView::Plate;
    }
};

} // namespace wowee::xr::combat
