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
    bool menu = false;
    double elapsed = 0;

    bool run(game::GameHandler& game, TargetPresentation& presentation) {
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
        const bool showMenu = elapsed >= 19 && elapsed < 22;
        if (showMenu != menu) {
            menu = showMenu;
            game.runInterfaceCommand(menu ? "GameMenuFrame:Show()" : "GameMenuFrame:Hide()");
        }
        presentation.details = elapsed >= 22 && elapsed < 25 ? selected : 0;
        return true;
    }
};

} // namespace wowee::xr::combat
