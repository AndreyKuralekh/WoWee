// Standalone test of the wrist's view selection and screen mapping.
#include "xr/xr_wrist_map.hpp"
#include <cassert>
#include <iostream>
#include <iomanip>

// Optional stdin: the three rows of targetTurn and (elbow - wrist) in
// model axes. Emit both poses relative to the joint, in metres.
static void replay() {
    using namespace wowee::xr;
    std::cout << std::setprecision(9);
    glm::mat4 m(1);
    while (std::cin >> m[0][0]) {
        for (int i = 1; i < 9; ++i) std::cin >> m[i%3][i/3];
        glm::vec3 elbow;
        std::cin >> elbow.x >> elbow.y >> elbow.z;
        assert(std::cin && glm::length(elbow) > 0);
        auto axis = watchForearm(glm::mat3(m), elbow);
        for (bool hybrid : {false, true}) {
            auto p = watchPose(m,axis,hybrid);
            assert(p.derived == hybrid);
            assert(std::abs(glm::dot(p.along,p.back)) < 1e-4f);
            for (auto v : {p.centre,p.along,p.back}) std::cout << v.x << ' ' << v.y << ' ' << v.z << ' ';
        }
        std::cout << '\n';
    }
}

// Input per frame: display time (ns), visible dial, wrist xyz, quaternion
// xyzw and solved elbow direction in wrist space. Output B and B2 for the
// very same motion so a faster hand in one recording cannot bias the test.
static void replayWatch() {
    using namespace wowee::xr;
    WatchCorrection filter;
    int64_t ns;
    bool active;
    glm::vec3 w, e;
    glm::quat q;
    std::cout << std::setprecision(9);
    while (std::cin >> ns >> active >> w.x >> w.y >> w.z >> q.x >> q.y >> q.z >> q.w >> e.x >> e.y >> e.z) {
        auto m = glm::mat4_cast(glm::normalize(q));
        m[3] = glm::vec4(w,1);
        if (!active) filter = {};
        for (auto ptr : {static_cast<WatchCorrection*>(nullptr), &filter}) {
            const auto r = watchPose(m,e,true,active ? ptr : nullptr,ns);
            assert(std::abs(glm::dot(r.along,r.back)) < 1e-5f);
            assert(std::abs(glm::length(r.centre-w) - std::hypot(.09f,.035f)) < 1e-5f);
            for (auto v : {r.centre,r.along,r.back}) std::cout << v.x << ' ' << v.y << ' ' << v.z << ' ';
        }
        std::cout << filter.filtered << '\n';
    }
    assert(std::cin.eof());
}

// display_ns ik_ns tracked map_visible side wrist_xyz wrist_xyzw elbow_xyz
// Return B2 and B3 from identical inputs, then the selected stamp and flag.
static void replaySync() {
    using namespace wowee::xr;
    WatchSync sync;
    WatchCorrection b2, b3;
    int64_t ns, ik;
    int side;
    bool tracked, visible;
    glm::vec3 w, e;
    glm::quat q;
    std::cout << std::setprecision(9);
    while (std::cin >> ns >> ik >> tracked >> visible >> side >> w.x >> w.y >> w.z
                    >> q.x >> q.y >> q.z >> q.w >> e.x >> e.y >> e.z) {
        auto joint = glm::mat4_cast(glm::normalize(q));
        joint[3] = glm::vec4(w,1);
        const auto anchor = sync.select(side,joint,tracked,ns,ik);
        if (!tracked) e = {};
        if (!anchor.synced) b3 = {};
        if (!visible) { b2 = {}; b3 = {}; }
        const auto baseline = watchPose(joint,e,true,visible ? &b2 : nullptr,ns);
        const auto aligned = watchPose(anchor.joint,e,true,visible ? &b3 : nullptr,ns);
        for (auto r : {baseline,aligned}) {
            assert(std::abs(glm::dot(r.along,r.back)) < 1e-5f);
            for (auto v : {r.centre,r.along,r.back}) std::cout << v.x << ' ' << v.y << ' ' << v.z << ' ';
        }
        std::cout << anchor.ns << ' ' << anchor.synced << '\n';
    }
    assert(std::cin.eof());
}

int main(int argc, char** argv) {
    using namespace wowee::xr;
    if (argc == 2 && std::string_view(argv[1]) == "--replay") {
        replay();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--watch-b3") {
        replaySync();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--watch") {
        replayWatch();
        return 0;
    }
    glm::mat4 wrist(1);
    wrist[3] = {0.1f,0.2f,0.3f,1};
    const auto a = watchPose(wrist,{1,0,0},false);
    const auto b = watchPose(wrist,{1,0,0},true);
    assert(!a.derived && b.derived);
    assert(glm::distance(a.centre,glm::vec3(.1f,.235f,.39f)) < 1e-6f);
    assert(std::abs(b.along.x-std::sin(glm::radians(63.f))) < 1e-5f);
    assert(glm::distance(b.back,glm::vec3(0,1,0)) < 1e-6f);
    assert(watchPose(wrist,{},true).centre == a.centre);
    assert(watchPose(wrist,{0,0,-1},true).centre == a.centre);
    const auto rotation = glm::mat4_cast(glm::angleAxis(1.3f,glm::normalize(glm::vec3(2,1,3))));
    const auto moved = rotation*wrist;
    const auto axis = watchForearm(glm::mat3(moved),glm::vec3(rotation[0]));
    assert(glm::distance(watchPose(moved,axis,true).centre,glm::vec3(rotation*glm::vec4(b.centre,1))) < 1e-5f);
    // A single abrupt elbow change takes three equal steps. Rigid motion
    // of the wrist, even during those steps, must remain instantaneous.
    WatchCorrection f;
    constexpr int64_t tick = 14'000'000;
    const glm::vec3 forward(0,0,1), sideways(1,0,0);
    watchPose(wrist,forward,true,&f,tick);
    for (int n = 1; n <= 3; ++n) {
        const auto r = watchPose(moved,sideways,true,&f,(n+1)*tick);
        const auto expected = glm::vec3(rotation * glm::vec4(std::sin(glm::radians(n*21.f)),0,
                                                               std::cos(glm::radians(n*21.f)),0));
        assert(glm::distance(r.along,expected) < 1e-5f);
        assert(f.filtered == (n < 3));
    }
    assert(glm::distance(watchPose(wrist,forward,true,&f,4*tick+20'000'000).centre,a.centre) < 1e-6f);
    assert(!f.filtered);
    watchPose(wrist,sideways,true,&f,4*tick+21'000'000);
    assert(f.filtered);
    watchPose(wrist,{},true,&f,6*tick);
    assert(!f.filtered && !f.lastNs);
    assert(glm::distance(watchPose(wrist,sideways,true,&f,7*tick).centre,b.centre)<1e-6f);
    f = {};
    const glm::vec3 five(glm::radians(5.f),0,0);
    f.apply({},tick);
    assert(f.apply(five,2*tick) == five && !f.filtered);
    assert(f.apply(3.f*five,2*tick) == 3.f*five && !f.filtered);
    watchArms().markWrist(1,tick);
    watchArms().publish(1,axis);
    watchArms().markWrist(1,2*tick);
    watchArms().publish(0,axis);
    int64_t sampleNs = 0;
    assert(watchArms().take(1,&sampleNs) == axis && sampleNs == tick);
    assert(watchArms().take(1,&sampleNs) == glm::vec3(0) && sampleNs == 0);
    assert(watchArms().take(0) == glm::vec3(0));
    WatchSync sync;
    assert(!sync.select(1,wrist,true,tick,0).synced);
    const auto first = sync.select(1,moved,true,2*tick,tick);
    assert(first.synced && first.ns == tick && first.joint == wrist);
    const auto second = sync.select(1,wrist,true,3*tick,2*tick);
    assert(second.synced && second.joint == moved);
    // Fail closed on a stale timestamp, changing hands or losing tracking.
    assert(!sync.select(1,moved,true,4*tick,2*tick).synced);
    assert(!sync.select(0,wrist,true,5*tick,4*tick).synced);
    assert(!sync.select(0,moved,false,6*tick,5*tick).synced);
    assert(!sync.select(0,wrist,true,7*tick,5*tick).synced);
    const auto current = sync.select(0,moved,true,8*tick,8*tick);
    assert(current.synced && current.joint == moved);
    assert(!sync.select(0,wrist,true,0,0).synced);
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
