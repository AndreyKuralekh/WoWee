// Standalone test of the wrist's view selection and screen mapping.
#include "xr/xr_wrist_map.hpp"
#include <cassert>
#include <iostream>

int main() {
    using namespace wowee::xr;
    using L = WristLayout;
    for (bool left : {false,true}) {
        WristState s;
        auto& view = s.shown;
        view.left = left;
        view.menuPixel = {1431,1022};
        const glm::vec2 size(L::width,L::height);
        assert(view.hit(view.mapCentre()/size) == L::None);
        assert(view.hit({0.5f,0.5f}) == L::None);
        assert(view.hit({-0.01f,0.12f}) == L::None);
        const auto centre = [&](L::Hit h) {
            auto k = view.key(h);
            return glm::vec2(k.x+k.z/2,k.y+k.w/2) / glm::vec2(L::width,view.strip ? L::stripHeight : L::height);
        };
        assert(view.hit(centre(L::Menu)) == L::Menu);
        assert(view.toWindow(centre(L::Menu)) == view.menuPixel);
        s.hover = view.hit(centre(L::Switch));
        assert(s.toggle(true,true) && s.strip);
        view.strip = s.strip;
        s.hover = view.hit({0.4f,0.3f});
        assert(s.hover == L::Strip);
        assert(s.toggle(false,true) && s.strip);
        assert(s.toggle(false,false) && s.strip);
        assert(!s.toggle(true,true) && s.strip);
        const glm::vec4 bar(1013,1017,661,63);
        assert(!view.clip({100,1081,650,65},{1920,1080}));
        assert(view.clip({1010.12f,961.219f,624.906f,60.4531f},{1920,1020}));
        assert(view.clippedStrip.y+view.clippedStrip.w==1020);
        assert(view.clip(bar,{1920,1080}));
        for (int i=0;i<16;++i) {
            const float u = (i+0.5f)/16;
            const glm::vec2 uv(u*L::stripWidth/L::width,0.5f);
            assert(view.hit(uv)==L::Strip);
            assert(glm::distance(view.toWindow(uv),glm::vec2(bar.x+u*bar.z,bar.y+bar.w/2))<0.001f);
        }
        s.stow(true,0.0);
        s.stow(true,0.5);
        assert(s.strip);
        s.stow(false,0.6);
        s.stow(true,0.7);
        s.stow(true,1.0);
        assert(s.strip);
        s.stow(true,1.31);
        assert(!s.strip);
        s.strip = true;
        s.hover = view.hit(centre(L::Switch));
        assert(s.toggle(true,true) && !s.strip);
    }
    std::cout << "Wrist map, menu, strip, release guard and stow passed on both hands\n";
}
