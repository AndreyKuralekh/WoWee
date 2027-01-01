#pragma once

#include "core/logger.hpp"
#include "ui/widget_tree.hpp"
#include "ui/action_bar_panel.hpp"
#include "xr/xr_system.hpp"

namespace wowee::xr {

// The first 12 names are the page's actions, followed by both extra bars.
// Regions include highlights and text. For the folded bar only the actual
// buttons may take a grip, even if two adjacent decorations overlap.
inline void updateActionRows(const ui::WidgetTree& tree, const auto& names, glm::vec4& bar,
                             float screenHeight, ActionRects& buttons, int page, const auto* game) {
    ActionRows rows;
    ActionGrid grid;
    grid.page = page;
    if (names.size() >= 38) {
        const float sc = tree.uiScale();
        const auto rect = [&](size_t i) -> glm::vec4 {
            const auto* w = tree.get(names[i].id);
            if (!w || w->rectW <= 0 || w->rectH <= 0) return {};
            return {w->left * sc, screenHeight - (w->bottom + w->rectH) * sc,
                    w->rectW * sc, w->rectH * sc};
        };
        ActionRects slots{};
        bool settled = true;
        for (size_t i = 0; i < slots.size(); ++i) {
            grid.cells[i] = rect(i);
            const auto* w = tree.get(names[i].id);
            // The page command runs before the next FrameXML visibility solve.
            // Hidden grid cells retain geometry but may never load the old action.
            const auto index = ui::ActionBarPanel::actionSlotForPage(page, static_cast<int>(i));
            const bool occupied = game && index >= 0 && index < static_cast<int>(game->getActionBar().size()) &&
                                  !game->getActionBar()[index].isEmpty();
            if (w && w->visible && w->shown && occupied) slots[i] = grid.cells[i];
            else buttons[i] = {};
            if (!w || w->shown != w->visible || (occupied && !w->visible)) settled = false;
        }
        grid.up = rect(36);
        grid.down = rect(37);
        if (twoRowsRequested() && bar.z > 0) {
            bool extra = false;
            for (size_t i = 12; i < 36; ++i) {
                const auto* w = tree.get(names[i].id);
                if (w && w->visible) { extra = true; break; }
            }
            const auto fixed = grid.bounds(screenHeight);
            rows = ActionRows::arrange(fixed, grid.cells, extra);
            if (rows.active) {
                bar = fixed;
                buttons = slots;
            }
        }

        // Probe the physical centres on the two quads, without casting.
        // Empty columns must not point at any other action.
        static int verifiedPage = 0;
        if (rows.active && settled && system().fakeHeadset() && verifiedPage != page) {
            unsigned passed = 0, occupied = 0;
            for (size_t i = 0; i < slots.size(); ++i) {
                const auto& row = rows.row[i / 6];
                const float x = (static_cast<float>(i % 6) - 2.5f) * rows.pitchMetres;
                const float u = 0.5f + (x - row.offset.x) / row.size.x;
                if (u < 0 || u > 1) continue;
                const auto pixel = row.point({u, 0.5f});
                if (actionAt(grid.cells, pixel) != static_cast<int>(i) ||
                    actionAt(buttons, pixel) != (slots[i].z > 0 ? static_cast<int>(i) : -1)) continue;
                const auto hit = tree.hitTest(pixel.x / sc, (screenHeight - pixel.y) / sc);
                if (slots[i].z > 0) {
                    ++occupied;
                    if (hit == names[i].id) ++passed;
                } else {
                    bool other = false;
                    for (size_t j = 0; j < slots.size(); ++j)
                        if (j != i && hit && hit == names[j].id) other = true;
                    if (!other) ++passed;
                }
            }
            if (passed == slots.size()) {
                verifiedPage = page;
                LOG_INFO("VR action rows: 12/12 positions verified, visible buttons=", occupied, " page=", page);
            }
        }
    }
    system().setActionButtonRects(buttons, rows, grid);
}

} // namespace wowee::xr
