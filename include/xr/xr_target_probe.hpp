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
    unsigned pageStep = 0;
    bool paging = false;

    // Exercise FrameXML and ImGui through the same down/up events as a ray.
    // Only aim at known live button rectangles, never at a fixed screen point.
    void aimAtMenu(const ui::WidgetTree& tree, bool open) {
        // The disposable profile starts at page 1. Step forwards twice and
        // back twice through actual arrow clicks before the target trial.
        if (elapsed >= 6 && elapsed < 13 && !finished && !open && system().fakeHeadset() && twoRowsRequested() &&
            pageStep < 4 && elapsed >= 6.0 + pageStep * 1.5) {
            const auto* arrow = tree.findByName(pageStep < 2 ? "ActionBarUpButton" : "ActionBarDownButton");
            if (!arrow || !arrow->visible) return;
            const float x = arrow->left + arrow->rectW * 0.5f;
            const float y = arrow->bottom + arrow->rectH * 0.5f;
            if (tree.hitTest(x, y) != arrow->id) return;
            cursor = {x * tree.uiScale(), ImGui::GetIO().DisplaySize.y - y * tree.uiScale()};
            paging = aimed = true;
            return;
        }
        if (!selected || finished || open || (step != 0 && step != 2) ||
            elapsed < (step == 0 ? 19.0 : 24.5)) return;
        if (directWristMenu() && !system().wristState().menuVisible()) return;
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
        auto& pair=system().wristState();
        // During the isolated wrist trial the simulated ray owns the page
        // and dial clicks. Don't leave the desktop cursor over the popup
        // that the trial just opened. Keep normal input arbitration intact.
        if (elapsed > 3 && elapsed < 18.8 && !finished && system().fakeHeadset() &&
            core::envFlagEnabled("WOWEE_VR_ATLAS_PROBE", false))
            ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        // Only the explicitly enabled, isolated simulator trial sets elapsed.
        // Exercise the very same local press/release ownership as XR input.
        if (!aimed && !phase && elapsed>0 && !finished && system().fakeHeadset() && pair.paired()) {
            static unsigned trial=0;
            constexpr double times[]={4.8,5.5,11.5,13.4,17.7,18.4};
            if (trial<6 && elapsed>=times[trial]) {
                auto& input=trial<2?pair.leftInput:pair.menuInput;
                const auto key=trial<2?WristLayout::Button{WristLayout::Player}:
                    pair.shown.buttons[trial<4?8:7];
                if (key.kind==WristLayout::Inspect && !pair.shown.target) return;
                if (input.pairedSample(key,!input.held,false,pair.shown.target) && !input.held) ++trial;
                return;
            }
        }
        if (!aimed && !phase) return;
        auto& io = ImGui::GetIO();
        // Replay the observed 61-pixel displacement. The actual details
        // command still uses normal ImGui mouse input.
        const bool wrist = directWristMenu() && !paging && (step==0 || step==2);
        const bool pageKey=paging && pair.paired();
        if (pageKey) {
            const int r=pageStep<2?0:1;
            const auto& rect=pair.shown.arrow[r];
            const WristLayout::Button key{WristLayout::Native,r?"ActionBarDownButton":"ActionBarUpButton",
                                         glm::vec2(rect)+glm::vec2(rect.z,rect.w)*.5f};
            pair.leftInput.pairedSample(key,phase==1,false,0);
        } else if (wrist) {
            auto& state = system().wristState();
            io.AddMousePosEvent(cursor.x,cursor.y-61.f);
            if (pair.paired()) state.menuInput.pairedSample(pair.shown.buttons[1],phase==1,false,0);
            else state.menuInput.sample(aimed && !finished && state.menuVisible(),phase==1,
                                   false,state.shown.menuPixel);
        } else {
            io.AddMousePosEvent(cursor.x, cursor.y);
            if (phase == 1 && aimed && !finished) io.AddMouseButtonEvent(0, true);
        }
        if (phase == 2) {
            if (!wrist && !pageKey) io.AddMouseButtonEvent(0, false);
            if (paging) {
                LOG_INFO("VR paging trial: release step=", pageStep, " x=", cursor.x, " y=", cursor.y);
                ++pageStep;
                paging = false;
            } else {
                LOG_INFO("VR target trial: release step=", step, " x=", cursor.x, " y=", cursor.y);
                ++step;
            }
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
        if (delayBracers() && core::envFlagEnabled("WOWEE_VR_ATLAS_PROBE", false) &&
            system().wristState().atlasProbe.previewStep < 3) return false;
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
