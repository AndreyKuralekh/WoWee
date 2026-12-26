#pragma once

#include "core/logger.hpp"
#include "ui/widget_tree.hpp"
#include "xr/xr_system.hpp"

namespace wowee::xr {

// The first 12 names are the page's actions, followed by both extra bars.
// Regions include highlights and text. For the folded bar only the actual
// buttons may take a grip, even if two adjacent decorations overlap.
inline void updateActionRows(const ui::WidgetTree& tree, const auto& names, glm::vec4 bar,
                             float screenHeight, std::array<glm::vec4, 12>& buttons) {
    ActionRows rows;
    if (twoRowsRequested() && names.size() >= 36) {
        const float sc = tree.uiScale();
        std::array<glm::vec4, 12> slots{};
        bool extra = false;
        for (size_t i = 0; i < 36; ++i) {
            const auto* w = tree.get(names[i].id);
            if (!w || !w->visible) continue;
            if (i >= slots.size()) { extra = true; break; }
            slots[i] = {w->left * sc, screenHeight - (w->bottom + w->rectH) * sc,
                        w->rectW * sc, w->rectH * sc};
        }
        rows = ActionRows::arrange(bar, slots, extra);
        if (rows.active) buttons = slots;

        // Probe the physical centres on the two quads, without casting.
        // Empty columns must not point at any other action.
        static bool verified = false;
        if (rows.active && system().fakeHeadset() && !verified) {
            unsigned passed = 0, occupied = 0;
            for (size_t i = 0; i < slots.size(); ++i) {
                const auto& row = rows.row[i / 6];
                const float x = (static_cast<float>(i % 6) - 2.5f) * rows.pitchMetres;
                const float u = 0.5f + (x - row.offset.x) / row.size.x;
                if (u < 0 || u > 1) {
                    if (!slots[i].z) ++passed;
                    continue;
                }
                const auto pixel = row.point({u, 0.5f});
                const auto hit = tree.hitTest(pixel.x / sc, (screenHeight - pixel.y) / sc);
                if (slots[i].z > 0) {
                    ++occupied;
                    if (hit == names[i].id) ++passed;
                } else {
                    bool other = false;
                    for (size_t j = 0; j < slots.size(); ++j)
                        if (hit && hit == names[j].id) other = true;
                    if (!other) ++passed;
                }
            }
            verified = passed == slots.size();
            if (verified) LOG_INFO("VR action rows: 12/12 positions verified, visible buttons=", occupied);
        }
    }
    system().setActionButtonRects(buttons, rows);
}

} // namespace wowee::xr
