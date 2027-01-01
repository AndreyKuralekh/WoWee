// Standalone test of the wrist's view selection and screen mapping.
#include "xr/xr_wrist_map.hpp"
#include "xr/xr_wrist_twist.hpp"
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
static void replaySync(bool lateMode) {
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
        LateWrist late;
        late.prepare(side,ns,anchor,joint);
        if (lateMode && !anchor.synced) b2 = {};
        const auto baseline = watchPose(lateMode ? late.anchor.joint : joint,e,true,visible ? &b2 : nullptr,ns);
        const auto aligned = watchPose(anchor.joint,e,true,visible ? &b3 : nullptr,ns);
        if (lateMode && visible && late.weight && glm::length(e) > .95f) {
            // The watch trace stores direction only. Exercise the seam on
            // a 27 cm forearm with that direction and a rigid held item.
            const glm::vec3 elbow = glm::vec3(anchor.joint[3]) + .27f * glm::mat3(anchor.joint) * e;
            DisplayArm arm;
            TwistPalette skin{};
            skin.params[0].w = 1;
            assert(arm.fit(elbow,glm::vec3(anchor.joint[3]),late.shift,late.turn,skin));
            assert(glm::distance(arm.fore*glm::vec4(elbow,1),glm::vec4(elbow,1)) < 2e-6f);
            assert(glm::distance(arm.fore*anchor.joint[3],late.anchor.joint[3]) < 2e-6f);
            assert(glm::distance(arm.hand*anchor.joint[3],late.anchor.joint[3]) < 2e-6f);
            const glm::vec4 tip(0,.1f,.8f,1);
            assert(glm::distance(arm.hand*anchor.joint*tip,late.anchor.joint*tip) < 2e-6f);

            // Send synthetic rays at both key centres and the inert map.
            const auto up = glm::cross(baseline.back,baseline.along);
            const auto start = baseline.centre + baseline.back*.35f - baseline.along*.13f;
            const WristLayout layout{};
            for (auto key : {WristLayout::Switch,WristLayout::Menu,WristLayout::None}) {
                const auto rect = layout.key(key);
                const auto point = key == WristLayout::None ? layout.mapCentre() :
                    glm::vec2(rect) + .5f * glm::vec2(rect.z,rect.w);
                const auto uv = point / glm::vec2(830,380);
                const auto dir = glm::normalize(baseline.centre - start +
                    (uv.x-.5f)*.166f*baseline.along + (.5f-uv.y)*.076f*up);
                const auto hit = start - baseline.centre + dir *
                    (glm::dot(baseline.centre-start,baseline.back)/glm::dot(dir,baseline.back));
                assert(layout.hit({.5f+glm::dot(hit,baseline.along)/.166f,
                                   .5f-glm::dot(hit,up)/.076f}) == key);
            }
        }
        for (auto r : {baseline,aligned}) {
            assert(std::abs(glm::dot(r.along,r.back)) < 1e-5f);
            for (auto v : {r.centre,r.along,r.back}) std::cout << v.x << ' ' << v.y << ' ' << v.z << ' ';
        }
        std::cout << anchor.ns << ' ' << anchor.synced;
        if (lateMode) std::cout << ' ' << late.weight << ' ' << late.mm << ' ' << late.degrees;
        std::cout << '\n';
    }
    assert(std::cin.eof());
}

static void testLate() {
    using namespace wowee::xr;
    const glm::vec3 elbow(.2f,.1f,.2f), wrist = elbow + glm::vec3(0,0,.27f);
    const glm::mat4 old = glm::translate(glm::mat4(1),wrist);
    auto now = glm::rotate(old,.21f,glm::vec3(0,0,1));
    now[3].x += .03f;
    const WatchAnchor prior{old,1,true};
    LateWrist late;
    late.prepare(1,12'000'000,prior,now);
    assert(late.weight == 1 && glm::distance(late.anchor.joint[3],now[3]) < 1e-6f);
    DisplayArm pose;
    TwistPalette palette{};
    palette.params[0].w = 1;
    assert(pose.fit(elbow,wrist,late.shift,late.turn,palette));
    auto check = [](glm::vec4 a, glm::vec4 b) { assert(glm::distance(a,b) < 1e-6f); };
    check(pose.fore * glm::vec4(elbow,1),glm::vec4(elbow,1));
    check(pose.fore * old[3],now[3]);
    check(pose.hand * old[3],now[3]);
    const glm::vec4 weapon(.1f,-.2f,.8f,1);
    check(pose.hand * old * weapon,now * weapon);
    assert(std::abs(palette.params[2].w - .21f) < 1e-5f);
    assert(!pose.fit(elbow,wrist,elbow-wrist,late.turn,palette));
    late.prepare(1,12'000'000,{old,1,false},now);
    assert(!late.weight);
    late.prepare(1,101'000'000,prior,now);
    assert(!late.weight);
    late.prepare(1,12'000'000,prior,glm::rotate(old,1.5f,glm::vec3(0,0,1)));
    assert(!late.weight);
    now[3].x = old[3].x + .1f;
    late.prepare(1,12'000'000,prior,now);
    assert(std::abs(late.mm-50.f)<1e-4f && std::abs(late.weight-.5f)<1e-5f);
    now[3].x += .08f;
    late.prepare(1,12'000'000,prior,now);
    assert(!late.weight);
}

static void testMeridian() {
    using namespace wowee::xr;
    MeridianMount mount;
    const glm::mat4 joint(1);
    const glm::vec3 axis(0,0,1), gaze(0,-1,0);
    auto look = [&](float d,bool open) {
        mount.place(joint,axis,{0,.059f+d,.070f},gaze,open);
        assert(mount.valid && glm::determinant(glm::mat3(mount.model))>.9999f);
    };
    look(.48f,false);
    assert(mount.open);
    WristLayout l;
    l.meridian=true;
    const auto disk=glm::vec3(mount.model * glm::vec4(0,.059f,0,1));
    const auto map=mount.sheet.centre+(l.mapCentre().x-415.f)*.0002f*mount.sheet.along;
    assert(glm::distance(map,disk)<1e-6f);
    assert(l.hit(l.mapCentre()/glm::vec2(830,380))==WristLayout::None);
    for (auto k : {WristLayout::Switch,WristLayout::Menu}) {
        const auto b=l.key(k);
        const auto uv=(glm::vec2(b)+.5f*glm::vec2(b.z,b.w))/glm::vec2(830,380);
        assert(l.hit(uv)==k);
    }
    look(.63f,true); assert(mount.open);
    look(.72f,true); assert(!mount.open);
    look(.63f,false); assert(!mount.open);
    mount.place(joint,axis,{0,-.3f,0},-gaze,true);
    assert(mount.valid && !mount.open);
    mount.place(joint,{}, {},gaze,true);
    assert(!mount.valid && !mount.open);
}

static void testPair() {
    using namespace wowee::xr;
    using W=WristLayout;
    for (bool left : {true,false}) {
        glm::mat4 model(1.f);
        model[3].x=left?.090f:.070f;
        PairPose pose;
        pose.place(model,left,{0,.4f,0},{0,-1,0},false);
        assert(pose.open && glm::length(glm::vec3(model[3]))<1.e-6f);
        assert(glm::length(pose.deck.back-pose.dial.back)<1.e-6f);
        assert(std::abs(glm::dot(pose.deck.centre-pose.dial.centre,pose.dial.back))<1.e-6f);
        assert(std::abs(glm::dot(pose.dial.centre,pose.dial.back)-.067f)<1.e-6f);
        assert(std::abs(pose.dial.back.y-.90630779f)<1.e-6f);
        assert(std::abs(pose.dial.back.z-(left?.42261826f:-.42261826f))<1.e-6f);
        assert(std::abs(pose.dial.centre.x-.058f)<1.e-6f);
        assert(std::abs(pose.deck.centre.x-.1645f)<1.e-6f);
    }
    for (const float scale : {1.f,1.328125f,2.f}) {
        const auto frame=glm::vec4(-19,4,232,100)*scale;
        const auto crop=W::playerCutout(frame,scale,{});
        assert(crop.x<=0 && crop.y<=0 && crop.x+crop.z>236*scale);
        const auto near=W::playerCutout(frame,scale,glm::vec4(228,4,232,100)*scale);
        assert(near.x+near.z==228*scale);
        assert(W::playerCutout({},scale,{}).z==0);
    }
    for (int i=0;i<14;++i) {
        const float x=(i%7+.5f)/7;
        assert(PairGrid::spellColumn((i%7==6?128.f:(i%7+.5f)*20.5f)/133)==i%7);
        assert(W::cell({x,i<7?.25f:.75f})==i);
    }
    static_assert(PairGrid::icon==18*PairGrid::px && PairGrid::arrows==10*PairGrid::px);
    for (int x=0;x<PairGrid::w;++x) {
        const float u=(x+.5f)/PairGrid::w;
        assert(PairGrid::spellColumn(u)==std::min(6,x/123));
        assert(W::cell({u,.499f})==x/114);
        assert(W::cell({u,.5f})==7+x/114);
    }
    assert(PairGrid::spellColumn(123.f/133)==6 && PairGrid::spellColumn(1)==6);
    assert(W::cell({1,.5f})==-1 && W::cell({.1f,-.01f})==-1);
    WristMenuInput input;
    W::Button target{W::Inspect};
    assert(!input.pairedSample(target,true,false,0));
    assert(input.pairedSample(target,true,false,101));
    assert(!input.consume(true));
    assert(input.pairedSample(target,false,false,102));
    assert(!input.consume(true));
    assert(input.pairedSample(target,true,false,101));
    assert(input.pairedSample(target,false,false,101));
    assert(input.consume(true) && !input.consume(true));
    assert(input.pairedSample(target,true,false,101));
    assert(input.pairedSample({W::Chat},false,false,101));
    assert(!input.consume(true));
    std::cout<<"Paired dials, 14 commands, changed target and drag cancellation passed\n";
}

static void testMenuInput() {
    testPair();
    using namespace wowee::xr;
    WristMenuInput input;
    const glm::vec2 pos(1297,991);
    assert(!input.sample(false,true,false,pos));
    assert(!input.sample(true,false,false,pos));
    for (const bool finger : {false,true}) {
        assert(input.sample(true,true,finger,pos));
        assert(!input.consume(true));
        for (int i=0;i<90;i++) {
            assert(input.sample(true,true,finger,pos));
            assert(!input.consume(true));
        }
        assert(input.sample(true,false,finger,pos));
        assert(input.consume(true));
        assert(!input.consume(true));
        assert(!input.sample(true,false,finger,pos));
    }
    // Drag off and back, covered widget, moved layout or different source.
    for (int reason=0;reason<4;reason++) {
        assert(input.sample(true,true,false,pos));
        assert(!input.consume(true));
        assert(input.sample(reason!=0,true,reason==3,reason==2 ? pos+glm::vec2(0,61) : pos));
        assert(!input.consume(reason!=1));
        assert(input.sample(true,false,false,pos));
        assert(!input.consume(true));
    }
    assert(input.sample(true,true,false,pos));
    assert(!input.consume(true));
    assert(input.sample(true,false,false,pos));
    assert(!input.consume(false));
}

static void testMeridianM1() {
    using namespace wowee::xr;
    MeridianStability fit;
    glm::mat4 joint(1);
    const glm::vec3 axis(0,0,1), bent = glm::normalize(glm::vec3(.15f,0,1));
    int64_t ns = 1000000000;
    assert(fit.apply(joint,axis,ns) == axis);
    const auto reduced = fit.apply(joint,bent,ns+=33333333);
    assert(glm::distance(reduced,axis)<glm::distance(bent,axis));
    assert(fit.correction>.024f && fit.correction<.0251f);
    fit = {};
    fit.apply(joint,axis,ns);
    const auto up = glm::normalize(glm::vec3(0,.15f,1));
    fit.apply(joint,up,ns+=33333333);
    assert(fit.correction>.017f && fit.correction<.0181f);
    joint[3].x = .03f;
    assert(glm::distance(fit.apply(joint,axis,ns+=33333333),axis)<1e-6f);
    for (int i=0;i<4;i++) {
        const auto target = i%2 ? axis : bent;
        assert(glm::distance(fit.apply(joint,target,ns+=33333333),target)<1e-6f);
    }
    assert(glm::distance(fit.apply(joint,bent,ns+=100000000),bent)<1e-6f);
    fit.apply(joint,{},ns);
    assert(fit.stamp==0);
    MeridianProjection eye;
    glm::mat4 id(1);
    eye.capture(id,id,id,id,id,{2000,1000});
    const glm::vec3 along(1,0,0), card(MeridianMount::sheetOffset,.059f,0);
    eye.compare(card,along,.166f);
    assert(eye.delta<.0001f && eye.worldDelta<.0001f);
    eye.compare(card+.003f*along,along,.166f);
    assert(std::abs(eye.delta-3.f)<.001f);
}

static void replayMeridian(bool direct) {
    using namespace wowee::xr;
    WatchSync sync;
    MeridianMount m;
    MeridianStability fit;
    WatchCorrection filter;
    int64_t ns,ik;
    glm::vec3 w,e,eye,forward;
    glm::quat q;
    bool tracked,visible,strip;
    std::cout<<std::setprecision(9);
    while (std::cin>>ns>>ik>>tracked>>visible>>strip>>w.x>>w.y>>w.z>>q.x>>q.y>>q.z>>q.w
                   >>e.x>>e.y>>e.z>>eye.x>>eye.y>>eye.z>>forward.x>>forward.y>>forward.z) {
        auto joint=glm::mat4_cast(glm::normalize(q));
        joint[3]=glm::vec4(w,1);
        auto prior=sync.select(1,joint,tracked,ns,ik);
        LateWrist late;
        late.prepare(1,ns,prior,joint);
        auto axis=.27f*glm::mat3(prior.joint)*e-late.shift;
        if (direct) {
            glm::vec3 observed;
            if (!(std::cin>>observed.x>>observed.y>>observed.z)) std::abort();
            if (glm::length(observed)>.95f) axis=observed;
            if (!prior.synced || glm::length(e)<.95f) fit={};
            else axis=fit.apply(late.anchor.joint,glm::normalize(axis),ns);
        }
        if (!prior.synced || glm::length(e)<.95f || strip) m={};
        else m.place(late.anchor.joint,glm::normalize(axis),eye,forward,m.open);
        if (!prior.synced || !visible) filter={};
        const auto b=watchPose(late.anchor.joint,e,true,visible ? &filter : nullptr,ns);
        std::cout<<m.valid<<' '<<m.open;
        for (auto p : {m.sheet.centre,m.sheet.back,m.sheet.along,b.centre,b.along})
            std::cout<<' '<<p.x<<' '<<p.y<<' '<<p.z;
        if (direct) std::cout<<' '<<fit.correction;
        std::cout<<'\n';
    }
    assert(std::cin.eof());
}

int main(int argc, char** argv) {
    {
        wowee::xr::BracerDelay delay;
        delay.update(1, 0, false);
        delay.update(2, 25000, true);
        delay.update(3, 30000, true);
        delay.update(4, 30100, false);
        delay.update(5, 50000, true);
        delay.update(6, 59999, true);
        delay.update(6, 60000, true);
        assert(!delay.reached && delay.elapsedMs == 14999);
        delay.update(8, 65000, true);
        assert(!delay.reached);
        assert(delay.update(9, 65001, true) == 3);
        assert(delay.reached && delay.elapsedMs == 15000);
        delay.update(10, 65002, false);
        assert(delay.reached);
    }
    {
        using namespace wowee::xr;
        const auto check = [](const char* name, int ms, unsigned mask) {
            auto trial = BracerTrial::parse(name);
            assert(trial.durationMs == ms && trial.mask == mask && trial.diagnosticG);
            BracerDelay timer;
            assert(timer.update(1, 0, true, trial) == 0);
            assert(timer.update(2, ms-1, true, trial) == 0 && !timer.reached);
            assert(timer.update(3, ms, true, trial) == mask && timer.reached);
            assert(timer.update(3, ms+1, true, trial) == mask);
            assert(timer.update(4, ms+2, false, trial) == mask);
        };
        check("early", 5000, 3);
        check("late", 30000, 3);
        check("hidden", 30000, 0);
        check("left", 5000, 1);
        check("right", 5000, 2);
        assert(!BracerTrial::parse("invalid").diagnosticG);
        constexpr auto left = BracerTrial::parse("left");
        static_assert(parseBracerPass("normal", true, left) == BracerPass::Normal);
        static_assert(parseBracerPass("pixel", true, left) == BracerPass::Pixel);
        static_assert(parseBracerPass("flat", true, left) == BracerPass::Flat);
        static_assert(parseBracerPass("", true, left) == BracerPass::Default);
        static_assert(parseBracerPass("flat", false, left) == BracerPass::Default);
        static_assert(parseBracerPass("pixel", true, BracerTrial::parse("right")) == BracerPass::Default);
        static_assert(parseBracerPass("flat", true, {}) == BracerPass::Default);
        static_assert(parseFrameQueueTrial("control", BracerPass::Normal) == FrameQueueTrial::Control);
        static_assert(parseFrameQueueTrial("single", BracerPass::Normal) == FrameQueueTrial::Single);
        static_assert(parseFrameQueueTrial("single", BracerPass::Default) == FrameQueueTrial::Off);
        static_assert(parseFrameQueueTrial("single", BracerPass::Pixel) == FrameQueueTrial::Off);
        static_assert(parseFrameQueueTrial("single", BracerPass::Flat) == FrameQueueTrial::Off);
        static_assert(parseFrameQueueTrial("unexpected", BracerPass::Normal) == FrameQueueTrial::Off);
    }
    {
        wowee::xr::WristLayout layout;
        assert(layout.needsAtlas(true)); // legacy fallback
        layout.paired = true;
        for (unsigned derived = 0; derived < 4; ++derived) {
            for (unsigned open = 0; open < 4; ++open) {
                for (unsigned i = 0; i < 2; ++i) {
                    layout.hand[i].deck.derived = (derived & (1u << i)) != 0;
                    layout.hand[i].open = (open & (1u << i)) != 0;
                }
                assert(layout.needsAtlas(false));
                assert(layout.openMask() == (open & derived));
                assert(layout.needsAtlas(true) == ((open & derived) != 0));
            }
        }
    }
    if (argc==3 && std::string_view(argv[1])=="--layout") {
        using namespace wowee::xr;
        const std::string_view expected(argv[2]);
        assert(pairedMeridian()==(expected=="paired"));
        assert(leftRailsMode()==(expected=="paired" || expected=="rails"));
        assert(meridianM1()==(expected=="paired" || expected=="rails" || expected=="m1"));
        assert(wristPreview()==(expected!="off"));
        if (expected=="paired") {
            assert(watchMode()==WatchMode::B4 && WristLayout::atlasW()==1152);
            wristLayerBudget=14;
            assert(!pairedMeridian() && leftRailsMode() && WristLayout::atlasW()==830);
        }
        return 0;
    }
    testMeridian();
    testMeridianM1();
    testMenuInput();
    if (argc==2 && (std::string_view(argv[1])=="--meridian" || std::string_view(argv[1])=="--meridian-m1")) {
        replayMeridian(std::string_view(argv[1])=="--meridian-m1");
        return 0;
    }
    testLate();
    using namespace wowee::xr;
    if (argc == 2 && std::string_view(argv[1]) == "--replay") {
        replay();
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--watch-b3") {
        replaySync(false);
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--watch-b4") {
        replaySync(true);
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
