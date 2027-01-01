#pragma once
#include "xr/xr_target_panel.hpp"
#include "ui/action_bar_panel.hpp"
#include "xr/xr_system.hpp"
#include "game/game_handler.hpp"
#include "game/entity.hpp"
#include <chrono>

namespace wowee::xr {

// Each crop has its own frame in tracking space. Keep all blits disjoint.
// Contract with paired_export.py: +X to elbow, board starts 98 mm from wrist.
inline void drawPaired(game::GameHandler& game, const game::Unit& self, const ui::WidgetTree& tree,
                       const ui::Widget* map, const ui::Widget* face, bool inspect, bool square,
                       WristPicture& pic, auto box, auto covered) {
    using W = WristLayout;
    auto& vr=system();
    auto& state=vr.wristState();
    auto& w=pic.layout;
    w.paired=true;
    w.hand[0]=state.pair[0];
    w.hand[1]=state.pair[1];
    // The simulator normally keeps the left arm raised throughout the input trial.
    // Exercise both edges before paging, without changing either physical pose.
    if (vr.fakeHeadset() && core::envFlagEnabled("WOWEE_VR_ATLAS_PROBE", false)) {
        static unsigned step = 0;
        if (delayBracers() && (state.atlasProbe.previewStep < 2 || bracerPass() != BracerPass::Default)) {
            w.hand[0].open = w.hand[1].open = false;
        } else if (step < 24) {
            w.hand[0].open = w.hand[0].open && step >= 8 && step < 16;
            w.hand[1].open = false;
            ++step;
        }
    }
    w.meridian=w.hand[1].deck.derived;
    w.open=w.hand[1].open;
    w.bags=state.bags;
    w.target=inspect?game.getTargetGuid():0;
    const auto& grid=vr.wristGrid();
    const auto window=ImGui::GetIO().DisplaySize;
    ImDrawList dl(ImGui::GetDrawListSharedData());
    dl._ResetForNewFrame();
    dl.PushClipRect({0,0},{1152,640});
    dl.PushTexture(ImGui::GetIO().Fonts->TexRef);
    constexpr ImU32 gold=IM_COL32(219,166,83,255), white=IM_COL32(255,237,192,255),
        ink=IM_COL32(10,20,32,255), jade=IM_COL32(67,232,210,255), dim=IM_COL32(89,100,107,255);
    const auto copy=[&](glm::vec4 r,glm::vec4 dst) {
        if (!(r.x>=0 && r.y>=0 && r.z>1 && r.w>1 && r.x+r.z<=window.x && r.y+r.w<=window.y)
            || pic.count>=WristPicture::capacity) return false;
        pic.src[pic.count]=r;
        pic.dst[pic.count++]=dst;
        return true;
    };
    auto text=[&](float x,float y,float size,float width,const std::string& s,ImU32 color=IM_COL32(255,237,192,255)) {
        auto* f=ImGui::GetFont();
        const float len=f->CalcTextSizeA(size,FLT_MAX,0,s.c_str()).x;
        if (len>width) size*=width/len;
        const auto b=f->CalcTextSizeA(size,FLT_MAX,0,s.c_str());
        dl.AddText(f,size,{x-b.x/2+1,y-b.y/2+2},IM_COL32_BLACK,s.c_str());
        dl.AddText(f,size,{x-b.x/2,y-b.y/2},color,s.c_str());
    };
    // The two backing quads use the opaque composite pipeline.
    dl.AddRectFilled({4,324},{316,636},ink);
    dl.AddRectFilled({84,45},{236,197},ink);
    auto inset=[](glm::vec4 p,float d) {
        return p+glm::vec4(p.z*d,p.w*d,-2*d*p.z,-2*d*p.w);
    };
    static combat::FrameRef player{"PlayerFrame"}, cluster{"MinimapCluster"};
    const bool portrait=!covered(face,"PlayerFrame") && face->externalTexture &&
                         copy(inset(box(face),.09f),{84,45,152,152});
    const bool liveMap=!covered(map,"MinimapCluster") && copy(inset(box(map),square?0.f:.04f),{4,324,312,312});
    if (auto* frame=player.get(tree); portrait && frame && frame->visible) {
        static combat::FrameRef target{"TargetFrame"};
        const auto* next=target.get(tree);
        w.playerRect=W::playerCutout(box(frame),tree.uiScale(),
                                     next && next->visible ? box(next) : glm::vec4{});
    }
    if (auto* frame=cluster.get(tree); liveMap && frame && frame->visible) w.mapRect=box(frame);
    if (!portrait) text(160,115,34,150,"Игрок");
    if (!liveMap) text(160,480,36,220,"Карта");
    dl.AddCircle({160,480},156,gold,96,5);
    dl.AddCircle({160,160},156,gold,96,5);
    for (int sx:{-1,1}) for (int sy:{-1,1}) {
        const ImVec2 corner{160+sx*76.f,121+sy*76.f};
        ImVec2 prev{160+sx*76.f,121};
        for (int i=1;i<=24;++i) {
            const float a=1.57079633f*i/24;
            const ImVec2 next{160+sx*76.f*std::cos(a),121+sy*76.f*std::sin(a)};
            dl.AddTriangleFilled(corner,prev,next,ink);
            prev=next;
        }
    }
    dl.AddCircle({160,121},76,gold,64,5);
    auto arc=[&](float r,float a,float span,float fraction,ImU32 col,float thick) {
        dl.PathArcTo({160,160},r,a,a+span*std::clamp(fraction,0.f,1.f),48);
        dl.PathStroke(col,0,thick);
    };
    auto meter=[&](bool power,uint32_t v,uint32_t limit,ImU32 color) {
        if (!limit) return;
        float a=power?.44f:2.70159f, span=power?-1.72f:1.72f;
        arc(122,a,span,1,IM_COL32(47,58,63,255),27);
        arc(122,a,span,float(v)/limit,color,23);
        const float x=power?277.f:43.f;
        dl.AddRectFilled({x-33,146},{x+33,178},ink,9);
        text(x,162,24,58,std::to_string(int(100.*v/limit))+"%");
        if (power) dl.AddCircleFilled({271,212},8,white);
        else {
            const ImVec2 ends[]={{49,201},{59,212},{49,223},{39,212}};
            dl.AddConvexPolyFilled(ends,4,white);
        }
    };
    meter(false,self.getHealth(),self.getMaxHealth(),IM_COL32(217,45,61,255));
    const auto type=self.getPowerType();
    constexpr ImU32 colors[]={0xffeb8921,0xff3037c4,0xff2778bd,0xff1a9eba,0xff519445,0xff844a84,0xffae8a17};
    if (type<7) meter(true,self.getPowerByType(type),self.getMaxPowerByType(type),colors[type]);
    dl.AddCircleFilled({160,187},32,ink);
    dl.AddCircle({160,187},31,gold,40,4);
    text(160,187,35,50,std::to_string(game.getPlayerLevel()));
    if (game.getPlayerLevel()<80 && game.getPlayerNextLevelXp()) {
        arc(141,2.16f,-1.18f,1,dim,7);
        arc(141,2.16f,-1.18f,float(game.getPlayerXp())/game.getPlayerNextLevelXp(),IM_COL32(186,111,255,255),7);
    }
    // FrameXML indexes each polarity independently, in server slot order.
    struct Aura { const game::AuraSlot* slot; int ordinal; };
    std::array<Aura,3> icons{};
    int count=0;
    for (int tier=0;tier<3;++tier) {
        int ord[2]{};
        for (const auto& a:game.getPlayerAuras()) {
            if (!a.spellId) continue;
            const bool bad=(a.flags&0x80)!=0;
            const int index=++ord[bad];
            if ((bad?0:a.durationMs>=0?1:2)!=tier) continue;
            if (count<3) icons[count]={&a,index};
            ++count;
        }
    }
    static std::array<combat::FrameRef,3> refs{};
    static std::array<std::string,3> names;
    for (int i=0;i<std::min(count,3);++i) {
        const auto& a=*icons[i].slot;
        const bool bad=(a.flags&0x80)!=0;
        const float x=102.f+58*i, y=i==1?250.f:241.f;
        const auto id=(bad?"DebuffButton":"BuffButton")+std::to_string(icons[i].ordinal);
        if (names[i]!=id) { names[i]=id; refs[i]={names[i].c_str()}; }
        auto* icon=refs[i].get(tree);
        if (!icon || !icon->visible || !copy(box(icon),{x-23,y-23,46,46}))
            text(x,y,25,42,bad?"!":"+");
        dl.AddRect({x-23,y-23},{x+23,y+23},bad?IM_COL32(255,76,62,255):gold,5,0,3);
        if (a.charges>1) text(x+13,y+12,22,24,std::to_string(a.charges));
    }
    if (count>3) text(247,239,23,42,"+"+std::to_string(count-3));
    if (state.showPlayer) {
        // Only a deliberate dial press expands the list. The native frame
        // and its context actions remain available while this is open.
        ImGui::SetNextWindowPos({window.x*.50f,window.y*.22f},ImGuiCond_Appearing,{.5f,0});
        ImGui::SetNextWindowSizeConstraints({324,0},{window.x*.55f,window.y*.5f});
        if (ImGui::Begin("Эффекты персонажа###VRPlayerEffects",&state.showPlayer,
                         ImGuiWindowFlags_AlwaysAutoResize|ImGuiWindowFlags_NoSavedSettings)) {
            if (count==0) ImGui::TextUnformatted("Нет активных эффектов");
            const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            for (bool negative:{true,false}) for (const auto& a:game.getPlayerAuras()) {
                if (!a.spellId || ((a.flags&0x80)!=0)!=negative) continue;
                const auto& title=game.getSpellName(a.spellId);
                std::string line=title.empty()?"#"+std::to_string(a.spellId):title;
                if (a.charges>1) line+=" ×"+std::to_string(a.charges);
                const int ms=a.getRemainingMs(now);
                if (ms>=0) line+="   "+std::to_string((ms+999LL)/1000)+" с";
                ImGui::TextColored(negative?ImVec4(1,.38f,.35f,1):ImVec4(.64f,.96f,.86f,1),"%s",line.c_str());
            }
        }
        ImGui::End();
    }
    // A single physical page column. The number has no separate hit target.
    w.arrow[0]=grid.up;
    w.arrow[1]=grid.down;
    using G=PairGrid;
    constexpr float half=G::icon*.5f;
    constexpr float pageX=G::x+6*G::spell+G::arrows*.5f;
    auto frame=[&](float x,float y,ImU32 colour,bool hot=false) {
        dl.AddRect({x-half-1,y-half-1},{x+half+1,y+half+1},colour,7,0,hot?6.f:3.f);
    };
    for (int row=0;row<2;++row) {
        const float y=G::top+(row+.5f)*G::row;
        for (int i=0;i<6;++i) {
            const float x=G::x+(i+.5f)*G::spell;
            const auto& r=grid.cells[6*row+i];
            const int slot=ui::ActionBarPanel::actionSlotForPage(grid.page,row*6+i);
            if (slot>=0 && slot<int(game.getActionBar().size()) && !game.getActionBar()[slot].isEmpty())
                copy(r,{std::round(x-half),y-half,G::icon,G::icon});
            frame(x,y,gold);
        }
        constexpr float r=G::arrows*.5f-2;
        dl.AddRectFilled({pageX-r,y-58},{pageX+r,y+58},IM_COL32(26,65,80,255),7);
        dl.AddRect({pageX-r,y-58},{pageX+r,y+58},gold,7,0,3);
        const float s=row?1.f:-1.f;
        for (float dx : {-16.f,16.f})
            dl.AddLine({pageX+dx,y-5*s},{pageX,y+12*s},white,6);
    }
    dl.AddCircleFilled({pageX,160},25,ink);
    dl.AddCircle({pageX,160},24,gold,40,3);
    text(pageX,160,32,40,std::to_string(grid.page));
    static combat::FrameRef widgets[]={{"CharacterMicroButton"},{"SpellbookMicroButton"},{"TalentMicroButton"},
        {"AchievementMicroButton"},{"QuestLogMicroButton"},{"SocialsMicroButton"},{"PVPMicroButton"},
        {"LFDMicroButton"},{"MainMenuMicroButton"},{"HelpMicroButton"},{"MainMenuBarBackpackButton"},
        {"CharacterBag0Slot"},{"CharacterBag1Slot"},{"CharacterBag2Slot"},{"CharacterBag3Slot"},{"KeyRingButton"}};
    constexpr int mainKeys[]={-1,8,10,0,1,2,3,-2,-3,4,5,6,7,9};
    constexpr int bagKeys[]={-1,8,10,11,12,13,14,-2,-3,15,4,5,7,9};
    for (int i=0;i<14;++i) {
        const int n=(w.bags?bagKeys:mainKeys)[i];
        const float x=G::x+(i%7+.5f)*G::key, y=320+G::top+(i/7+.5f)*G::row;
        auto& k=w.buttons[i];
        bool icon=false;
        if (n<0) {
            k.kind=n==-1?W::Chat:n==-2?W::Inspect:W::Bags;
        } else if (auto* b=widgets[n].get(tree); b && b->visible && b->rectW>1 && b->rectH>1) {
            auto r=box(b);
            if (n<10) { r.y+=18*tree.uiScale(); r.w-=18*tree.uiScale(); }
            k.at=glm::vec2(r)+.5f*glm::vec2(r.z,r.w);
            k.name=widgets[n].name;
            if (b->enabled && b->mouseEnabled) k.kind=n==8?W::Menu:W::Native;
            if (n!=8) icon=copy(r,{x-half,y-half,G::icon,G::icon});
        }
        const bool enabled=k.kind!=W::None && (k.kind!=W::Inspect || w.target);
        const bool hot=state.hot==i && enabled;
        frame(x,y,!enabled?dim:hot?jade:gold,hot);
        if (icon) continue;
        const auto fg=enabled?white:dim, accent=enabled?jade:dim;
        if (n==8) {
            for (int j=-1;j<=1;++j) dl.AddLine({x-32,y+j*21},{x+32,y+j*21},accent,8);
        } else if (n==-2) {
            dl.AddCircle({x,y},29,enabled?gold:dim,32,5);
            for (float s : {-1.f,1.f}) {
                dl.AddLine({x+s*19,y},{x+s*40,y},fg,5);
                dl.AddLine({x,y+s*19},{x,y+s*40},fg,5);
            }
            dl.AddCircleFilled({x,y},7,accent);
        } else if (n==-1) {
            dl.AddRect({x-37,y-31},{x+37,y+18},fg,10,0,5);
            dl.AddTriangleFilled({x-24,y+16},{x-5,y+16},{x-26,y+35},fg);
            for (int j=-1;j<=1;++j) dl.AddCircleFilled({x+j*18,y-6},5,accent);
        } else if (n==-3 && !w.bags) {
            // Bag clasp and handle distinguish the bank of slots from the backpack.
            dl.AddRect({x-16,y-33},{x+16,y-18},fg,5,0,5);
            dl.AddRect({x-34,y-18},{x+34,y+31},fg,8,0,5);
            dl.AddLine({x-34,y+1},{x+34,y+1},fg,4);
            dl.AddRectFilled({x-7,y-6},{x+7,y+9},accent,2);
        } else if (n==-3) {
            dl.AddLine({x-32,y},{x+33,y},accent,7);
            for (float s : {-1.f,1.f}) dl.AddLine({x-32,y},{x-5,y+s*26},accent,7);
        } else {
            // Unavailable native slot, never turn it into a different command.
            dl.AddLine({x-20,y},{x+20,y},dim,5);
        }
    }
    const auto first=dl.IdxBuffer.Size;
    dl.Flags &= ~ImDrawListFlags_AntiAliasedFill;
    for (float y:{160.f,480.f}) for (int sx:{-1,1}) for (int sy:{-1,1}) {
        const ImVec2 corner{160+sx*160.f,y+sy*160.f};
        ImVec2 prev{160+sx*159.f,y};
        dl.AddTriangleFilled(corner,prev,{corner.x,y},ink);
        for (int i=1;i<=32;++i) {
            const float a=1.57079633f*i/32;
            const ImVec2 next{160+sx*159.f*std::cos(a),y+sy*159.f*std::sin(a)};
            dl.AddTriangleFilled(corner,prev,next,ink);
            prev=next;
        }
        dl.AddTriangleFilled(corner,prev,{160,corner.y},ink);
    }
    pic.erase=unsigned(dl.IdxBuffer.Size-first);
    dl.PopTexture();
    dl.PopClipRect();
    static int previous=-1;
    const int mode=portrait+2*liveMap+4*w.hand[0].open+8*w.hand[1].open+16*w.bags;
    if (previous!=mode) {
        LOG_INFO("VR paired: player=",portrait," map=",liveMap," left=",w.hand[0].open," right=",w.hand[1].open,
                 " bags=",w.bags," auras=",count," regions=",pic.count," menu=",w.buttons[1].kind==W::Menu,
                 " front=",w.playerRect.z,"x",w.playerRect.w,",",w.mapRect.z,"x",w.mapRect.w);
        previous=mode;
    }
    if (pic.count) vr.setWristPicture(dl,pic,reinterpret_cast<VkDescriptorSet>(ImGui::GetIO().Fonts->TexRef.GetTexID()));
}

} // namespace wowee::xr
