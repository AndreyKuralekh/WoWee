#pragma once

#include "xr/xr_system.hpp"
#include "xr/xr_paired_display.hpp"
#include "core/logger.hpp"
#include "game/game_handler.hpp"
#include "game/entity.hpp"
#include "ui/widget_tree.hpp"
#include <imgui.h>
#include <cmath>

namespace wowee::xr {

// Validate against the live FrameXML tree at the wrist's own pixel, even
// if SDL has moved the desktop cursor away from the virtual pointer.
inline bool takeWristMenu(game::GameHandler& game, ui::WidgetTree& tree, bool busy,
                          combat::TargetPanel& target, glm::vec2& at, WristMenuInput& input) {
    auto& state=system().wristState();
    using Edge = WristMenuInput::Edge;
    const auto edge = input.edge;
    if (edge == Edge::None) return false;
    const auto& io = ImGui::GetIO();
    const float scale = tree.uiScale();
    const auto hit = tree.hitTest(input.at.x/scale,(io.DisplaySize.y-input.at.y)/scale);
    const auto* widget = tree.get(hit);
    const auto kind=input.command.kind;
    using W=WristLayout;
    const bool custom=kind!=W::None && kind!=W::Menu && kind!=W::Native;
    const bool available=kind!=W::Inspect ||
        (target.canInspect && input.target && input.target==game.getTargetGuid());
    const bool valid=!busy && game.isInWorld() && available &&
        (kind==W::None || state.paired()) && (custom || (widget && widget->visible &&
            widget->enabled && widget->mouseEnabled &&
            widget->name==(input.command.name?input.command.name:"MainMenuMicroButton")));
    at=input.at;
    const bool click = input.consume(valid);
    if (edge != Edge::Hold) {
        LOG_INFO(kind==W::None || kind==W::Menu ? "VR wrist menu: id=" : "VR paired key: id=", input.serial, " source=", input.finger ? "finger" : "ray",
                 " edge=", edge == Edge::Press ? "down" : "up",
                 " wrist=",input.at.x,",",input.at.y," imgui=",io.MousePos.x,",",io.MousePos.y,
                 " hit=",hit," busy=",busy," cancelled=",input.cancelled," click=",click,
                 " guid=",game.getTargetGuid()," cmd=",int(kind)," name=",input.command.name?input.command.name:"-");
    }
    if (!click || !custom) return click;
    if (kind==W::Chat) game.runInterfaceCommand("GameMenuFrame:Hide() ChatFrame_OpenChat(\"\")");
    if (kind==W::Inspect) target.selection.details=target.selection.details?0:input.target;
    if (kind==W::Bags) state.bags=!state.bags;
    if (kind==W::Player) state.showPlayer=!state.showPlayer;
    if (kind==W::Map) state.showMap=!state.showMap;
    LOG_INFO("VR paired command: kind=",int(kind)," details=",target.selection.details,
             " player=",state.showPlayer," map=",state.showMap," bags=",state.bags);
    return false;
}

// Render just the trim and live gauges. The map (including markers), portrait
// and legacy strip are copied underneath from this frame's actual interface.
inline void drawWrist(game::GameHandler& game, const ui::Widget* map, const ui::Widget* face,
                      const ui::Widget* menu, const ui::WidgetTree& tree, glm::vec4 bar, bool square, bool probe, bool inspect) {
    auto& vr = system();
    auto& state = vr.wristState();
    state.stage = "menu_missing";
    if (!menu || !menu->visible || menu->rectH <= 18 || bar.z <= 0 || bar.w <= 0) return;
    const auto self = std::dynamic_pointer_cast<game::Unit>(game.getEntityManager().getEntity(game.getPlayerGuid()));
    if (!self) { state.stage = "player_missing"; return; }
    const float scale = tree.uiScale();
    const float h = ImGui::GetIO().DisplaySize.y;
    // Reject an unrelated frame covering the centre of the dial. Do not
    // sample a window over the player's portrait either.
    const auto covered = [&](const ui::Widget* w, const char* root) {
        if (!w || !w->visible) return true;
        auto id = tree.hitTest(w->left+w->rectW/2, w->bottom+w->rectH/2);
        if (!id) return false;
        for (int i = 0; i < 24 && id; ++i) {
            const auto* owner = tree.get(id);
            if (!owner || owner == w || owner->name == root || owner->name == "UIParent" ||
                owner->name == "WorldFrame") return false;
            id = owner->parent;
            if (const auto* parent = tree.get(id); parent && parent->name == "UIParent") break;
        }
        return true;
    };
    const auto box = [&](const ui::Widget* w) {
        return glm::vec4(w->left * scale, h - (w->bottom + w->rectH) * scale, w->rectW * scale, w->rectH * scale);
    };
    WristPicture pic;
    auto& layout = pic.layout;
    layout.left = !vr.rightHandPoints();
    layout.strip = state.strip;
    state.stage = "menu_clip";
    if (!layout.clip(bar,{ImGui::GetIO().DisplaySize.x,h})) return;
    layout.menuPixel = {(menu->left + menu->rectW * 0.5f) * scale,
                        h - (menu->bottom + (menu->rectH - 18) * 0.5f) * scale};
    if (pairedMeridian() && vr.leftRailsWanted() && (state.pair[0].deck.derived || state.pair[1].deck.derived)) {
        drawPaired(game,*self,tree,map,face,inspect,square,pic,box,covered);
        return;
    }
    if (probe && vr.fakeHeadset() && !pairedMeridian()) {
        static const double start = ImGui::GetTime();
        const double t = ImGui::GetTime() - start;
        layout.strip = t >= 5 && t < 9;
        if (t >= 9 && t < 13) layout.left = !layout.left;
    }
    layout.meridian = state.mount.valid && !layout.strip && !layout.left;
    layout.open = layout.meridian && state.mount.open;
    const int mode = layout.strip ? 2 : covered(map,"MinimapCluster") || map->rectW < 16 || map->rectH < 16 ? 0 :
                     layout.left ? 3 : 1;
    static int lastMode = -1;
    if (lastMode != mode) {
        LOG_INFO("VR wrist map: view=", mode == 2 ? "strip" : mode == 3 ? "left" : mode ? "right" : "fallback",
                 " level=", game.getPlayerLevel(), " power=", int(self->getPowerType()),
                 " portrait=", face && face->visible && face->externalTexture ? 1 : 0);
        lastMode = mode;
    }
    if (!mode) { state.stage = "map_unavailable"; return; }

    ImDrawList dl(ImGui::GetDrawListSharedData());
    dl._ResetForNewFrame();
    dl.PushClipRect({0,0}, {830,380});
    dl.PushTexture(ImGui::GetIO().Fonts->TexRef);
    constexpr auto brass = IM_COL32(204,161,94,255), light = IM_COL32(255,233,183,255);
    constexpr auto ink = IM_COL32(14,24,29,255);
    const auto text = [&](float x, float y, float size, float maxWidth, const std::string& s) {
        auto* font = ImGui::GetFont();
        const float width = font->CalcTextSizeA(size, FLT_MAX, 0, s.c_str()).x;
        if (width > maxWidth) size *= maxWidth / width;
        const auto bounds = font->CalcTextSizeA(size, FLT_MAX, 0, s.c_str());
        const float l = x - bounds.x * 0.5f, t = y - bounds.y * 0.5f;
        dl.AddText(font, size, {l+1,t+2}, IM_COL32(0,0,0,240), s.c_str());
        dl.AddText(font, size, {l,t}, light, s.c_str());
    };
    const auto key = [&](WristLayout::Hit k, const char* title) {
        const auto r = layout.key(k);
        const float x = r.x+r.z/2, y = r.y+r.w/2;
        const bool hot = state.hover == k;
        dl.AddRectFilled({r.x,r.y},{r.x+r.z,r.y+r.w},hot ? IM_COL32(42,93,101,255) : IM_COL32(58,46,33,255),10);
        dl.AddRect({r.x,r.y},{r.x+r.z,r.y+r.w},hot ? light : brass,10,0,hot ? 5.f : 3.f);
        if (!layout.strip) {
            for (int i = -1; i <= 1; ++i) {
                const float row = y-16+i*14;
                if (k == WristLayout::Menu) dl.AddLine({x-23,row},{x+23,row},light,5);
                else for (int j : {-1,1}) dl.AddCircleFilled({x+j*9,row},4.7f,light);
            }
        }
        text(x,y+(layout.strip ? 0 : 30),layout.strip ? 20.f : 27.f,r.z-10,title);
    };
    // Cover the corners of the square blit, preserving transparent borders.
    const auto dial = [&](glm::vec4 src, float x, float y, float r, bool round) {
        pic.src[pic.count] = src;
        pic.dst[pic.count++] = {x-r,y-r,2*r,2*r};
        if (!round) {
            dl.AddRect({x-r,y-r},{x+r,y+r},brass,0,0,5);
            return;
        }
        const auto flags = dl.Flags;
        dl.Flags &= ~ImDrawListFlags_AntiAliasedFill;
        for (int sx : {-1,1}) for (int sy : {-1,1}) {
            const ImVec2 corner{x+sx*r,y+sy*r};
            ImVec2 prev{x+sx*r,y};
            for (int i=1; i<=24; ++i) {
                const float a = 1.57079633f * i / 24;
                ImVec2 p{x+sx*r*std::cos(a),y+sy*r*std::sin(a)};
                dl.AddTriangleFilled(corner,prev,p,ink);
                prev = p;
            }
        }
        dl.Flags = flags;
        dl.AddCircle({x,y},r,brass,96,6);
        dl.AddCircle({x,y},r+5,IM_COL32(116,81,46,255),96,2);
    };
    if (layout.strip) {
        pic.src[0] = layout.clippedStrip;
        pic.dst[0] = {0,0,WristLayout::stripWidth,WristLayout::stripHeight};
        pic.count = 1;
        key(WristLayout::Switch,"Карта");
    } else {
        const auto c = layout.mapCentre();
        if (opaqueWatch())
            dl.AddRectFilled({c.x-156,c.y-156},{c.x+156,c.y+156},ink);
        // Match HeadPicture's two backing quads. Portrait art can have alpha too.
        if (layout.meridian) dl.AddRectFilled({361,37},{463,139},ink);
        const float edge = layout.meridian ? 347.f : 3.f;
        dl.AddRect({edge,3},{827,377},brass,10,0,5);
        dl.AddRect({edge+7,10},{820,370},IM_COL32(94,75,45,255),8,0,2);
        const auto inset = [&](glm::vec4 area, float fraction) {
            return area + fraction * glm::vec4(area.z,area.w,-2*area.z,-2*area.w);
        };
        dial(inset(box(map),square ? 0.f : 0.04f),c.x,c.y,156,layout.meridian || !square);
        const float x = layout.statusX();
        if (!covered(face,"PlayerFrame") && face->externalTexture && face->rectW > 4 && face->rectH > 4)
            dial(inset(box(face),0.09f),x+57,88,51,true);
        else dl.AddCircle({x+57,88},51,brass,48,4);
        text(x+216,65,38,189,game::entityDisplayName(self));
        text(x+216,109,28,184,"Ур. " + std::to_string(game.getPlayerLevel()));
        const auto meter = [&](float y, float height, const char* label, uint32_t value, uint32_t max, ImU32 color) {
            if (!max) return;
            const float f = std::min(1.f,float(value)/max);
            dl.AddRectFilled({x,y},{x+316,y+height},IM_COL32(4,9,14,255),7);
            if (f > 0) dl.AddRectFilled({x,y},{x+316*f,y+height},color,6);
            dl.AddRect({x,y},{x+316,y+height},brass,7,0,2);
            const float size = height > 44 ? 29 : 23;
            text(x+95,y+height/2,size,178,label);
            text(x+264,y+height/2,size,90,std::to_string(int(100*f))+"%");
        };
        meter(162,56,"Здоровье",self->getHealth(),self->getMaxHealth(),IM_COL32(175,39,50,255));
        const auto type = self->getPowerType();
        constexpr const char* labels[] = {"Мана","Ярость","Тонус","Энергия","Счастье","Руны","Сила рун"};
        constexpr ImU32 colors[] = {0xffb76418,0xff2228a8,0xff2778bd,0xff1a9eba,0xff519445,0xff844a84,0xffae8a17};
        if (type < 7) meter(230,56,labels[type],self->getPowerByType(type),self->getMaxPowerByType(type),colors[type]);
        if (game.getPlayerLevel() < 80)
            meter(300,38,"Опыт",game.getPlayerXp(),game.getPlayerNextLevelXp(),IM_COL32(109,54,155,255));
        key(WristLayout::Switch,"Панель");
        key(WristLayout::Menu,"Меню");
    }
    if (layout.meridian) {
        // A single OpenXR layer. Cut away the rectangle around the round
        // map so the real metal bezel and the space to the card stay visible.
        const auto first = dl.IdxBuffer.Size;
        const auto c = layout.mapCentre();
        dl.Flags &= ~ImDrawListFlags_AntiAliasedFill;
        for (int sx : {-1,1}) for (int sy : {-1,1}) {
            const ImVec2 corner{sx<0 ? 0.f : 344.f,sy<0 ? 0.f : 380.f};
            ImVec2 prev{c.x+sx*159.f,c.y};
            dl.AddTriangleFilled(corner,prev,{corner.x,c.y},ink);
            for (int i=1; i<=32; ++i) {
                const float a = 1.57079633f*i/32;
                const ImVec2 next{c.x+sx*159.f*std::cos(a),c.y+sy*159.f*std::sin(a)};
                dl.AddTriangleFilled(corner,prev,next,ink);
                prev = next;
            }
            dl.AddTriangleFilled(corner,prev,{c.x,corner.y},ink);
        }
        pic.erase = static_cast<unsigned>(dl.IdxBuffer.Size-first);
    }
    dl.PopTexture();
    dl.PopClipRect();
    vr.setWristPicture(dl,pic,reinterpret_cast<VkDescriptorSet>(ImGui::GetIO().Fonts->TexRef.GetTexID()));
}

} // namespace wowee::xr
