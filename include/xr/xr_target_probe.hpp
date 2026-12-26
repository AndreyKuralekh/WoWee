#pragma once

#include "game/game_handler.hpp"
#include "xr/xr_target_panel.hpp"
#include <chrono>

namespace wowee::xr::combat {

// Explicit simulator trial on the local test realm. Select one nearby friendly
// creature, without interacting or attacking. Only the panel sees a combat state.
struct TargetTrial {
    using Clock = std::chrono::steady_clock;
    Clock::time_point start{};
    uint64_t selected = 0;
    bool finished = false;
    double elapsed = 0;
    unsigned step = 0;
    unsigned phase = 0;
    ImVec2 cursor{};
    bool aimed = false;

    // Exercise FrameXML and ImGui through the same down/up events as a ray.
    // Only aim at known live button rectangles, never at a fixed screen point.
    void aimAtMenu(const ui::WidgetTree& tree, bool open) {
        if (!selected || finished || open || (step != 0 && step != 2) ||
            elapsed < (step == 0 ? 19.0 : 24.5)) return;
        const auto* button = tree.findByName("MainMenuMicroButton");
        if (!button || !button->visible || button->rectH <= 18) return;
        const float x = button->left + button->rectW * 0.5f;
        const float y = button->bottom + (button->rectH - 18) * 0.5f;
        if (tree.hitTest(x, y) != button->id) return;
        cursor = {x * tree.uiScale(), ImGui::GetIO().DisplaySize.y - y * tree.uiScale()};
        aimed = true;
    }

    void aimAtCommand() {
        if (!selected || finished || (step != 1 && step != 3) ||
            elapsed < (step == 1 ? 21.5 : 25.5)) return;
        const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        cursor = {(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
        aimed = true;
    }

    void sendInput() {
        if (!aimed && !phase) return;
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(cursor.x, cursor.y);
        if (phase == 1 && aimed && !finished) io.AddMouseButtonEvent(0, true);
        if (phase == 2) {
            io.AddMouseButtonEvent(0, false);
            LOG_INFO("VR target trial: release step=", step, " x=", cursor.x, " y=", cursor.y);
            ++step;
        }
        phase = (phase + 1) % 3;
        aimed = false;
    }

    bool run(game::GameHandler& game) {
        if (finished) return true;
        if (!game.isInWorld() || !singleTarget() || !system().fakeHeadset()) return false;
        static const bool enabled = core::envFlagEnabled("WOWEE_VR_TARGET_PROBE") &&
            core::envFlagEnabled("WOWEE_VR_UI_PROBE") && std::getenv("WOWEE_VR_WRIST_CAPTURE");
        if (!enabled) return false;
        if (start == Clock::time_point{}) start = Clock::now();
        elapsed = std::chrono::duration<double>(Clock::now() - start).count();
        if (elapsed < 14) return false;
        if (game.isInCombat() || game.isAutoAttacking() || game.getTargetGuid() != selected) {
            finished = true;
            return true;
        }
        if (!selected) {
            const auto& p = game.movementInfoRef();
            float closest = 25;
            for (const auto& [id, entity] : game.getEntityManager().getEntities()) {
                if (!entity || entity->getType() != game::ObjectType::UNIT) continue;
                const auto& unit = static_cast<const game::Unit&>(*entity);
                if (!unit.getHealth() || !unit.getDisplayId() || unit.isHostile()) continue;
                const float dist = glm::distance(glm::vec3(p.x, p.y, p.z),
                    glm::vec3(unit.getLatestX(), unit.getLatestY(), unit.getLatestZ()));
                if (dist < closest) { selected = id; closest = dist; }
            }
            if (selected) game.setTarget(selected);
            if (!selected || game.getTargetGuid() != selected) {
                LOG_WARNING("VR target trial: no selectable NPC");
                finished = true;
                return true;
            }
        }
        if (elapsed >= 28) {
            game.clearTarget();
            finished = true;
            return true;
        }
        return true;
    }
};

} // namespace wowee::xr::combat
