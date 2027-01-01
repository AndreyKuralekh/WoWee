#pragma once

#include "xr/xr_wrist_anchor.hpp"
#include "core/env_flag.hpp"
#include <glm/glm.hpp>
#include <cstdlib>
#include <string_view>

namespace wowee::xr {

inline bool wristPreview() {
    return watchMode() != WatchMode::Off;
}

inline bool skipClosedAtlas() {
    static const bool enabled = core::envFlagEnabled("WOWEE_VR_SKIP_CLOSED_ATLAS", false);
    return enabled && pairedMeridian();
}

inline bool delayBracers() {
    static const bool enabled = core::envFlagEnabled("WOWEE_VR_DELAY_BRACERS", false);
    return enabled && skipClosedAtlas();
}

// F is the default delayed trial. G varies only its time and draw mask.
// The hidden control crosses the late checkpoint without issuing a draw.
struct BracerTrial {
    int64_t durationMs = 15000;
    unsigned mask = 3; // bit 0 left, bit 1 right
    bool diagnosticG = false;
    static constexpr BracerTrial parse(std::string_view value) {
        if (value == "hidden") return {30000, 0, true};
        if (value == "early") return {5000, 3, true};
        if (value == "late") return {30000, 3, true};
        if (value == "left") return {5000, 1, true};
        if (value == "right") return {5000, 2, true};
        return {};
    }
};

inline const BracerTrial& bracerTrial() {
    static const auto trial = [] {
        const char* value = std::getenv("WOWEE_VR_BRACER_TRIAL");
        return BracerTrial::parse(value ? value : "");
    }();
    return trial;
}

// H varies only the left mesh draw in the delayed G-left experiment.
enum class BracerPass { Default, Normal, Pixel, Flat };

constexpr BracerPass parseBracerPass(std::string_view value, bool delayed, BracerTrial trial) {
    if (!delayed || !trial.diagnosticG || trial.mask != 1) return BracerPass::Default;
    if (value == "normal") return BracerPass::Normal;
    if (value == "pixel") return BracerPass::Pixel;
    if (value == "flat") return BracerPass::Flat;
    return BracerPass::Default;
}

inline BracerPass bracerPass() {
    static const auto pass = [] {
        const char* value = std::getenv("WOWEE_VR_BRACER_PASS");
        return value ? parseBracerPass(value, delayBracers(), bracerTrial()) : BracerPass::Default;
    }();
    return pass;
}

// I compares two submission depths with H's unmodified left material.
enum class FrameQueueTrial { Off, Control, Single };

constexpr FrameQueueTrial parseFrameQueueTrial(std::string_view value, BracerPass pass) {
    if (pass != BracerPass::Normal) return FrameQueueTrial::Off;
    if (value == "control") return FrameQueueTrial::Control;
    if (value == "single") return FrameQueueTrial::Single;
    return FrameQueueTrial::Off;
}

inline FrameQueueTrial frameQueueTrial() {
    static const auto trial = [] {
        const char* value = std::getenv("WOWEE_VR_FRAME_QUEUE_TRIAL");
        return value ? parseFrameQueueTrial(value, bracerPass()) : FrameQueueTrial::Off;
    }();
    return trial;
}

// Count only consecutive frames with both mounts. Decide once for both
// eyes, then keep drawing normally even if either controller goes to sleep.
struct BracerDelay {
    int64_t elapsedMs = 0, lastMs = -1;
    uint64_t lastFrame = 0;
    bool reached = false;
    unsigned update(uint64_t frame, int64_t nowMs, bool both, BracerTrial trial = {}) {
        if (reached) return trial.mask;
        if (frame == lastFrame) return 0;
        if (both && lastMs >= 0 && frame == lastFrame + 1 && nowMs > lastMs)
            elapsedMs += nowMs - lastMs;
        lastMs = both ? nowMs : -1;
        lastFrame = frame;
        reached = elapsedMs >= trial.durationMs;
        return reached ? trial.mask : 0;
    }
};

// Mesh dimensions in mm (paired_model.py), live crops in pixels. The left
// page column is beside the dial, the right deck has seven equal columns.
struct PairGrid {
    static constexpr int width=133, height=40, start=98, px=6;
    static constexpr int cols=7, icon=18*px, arrows=10*px;
    static constexpr int w=width*px, h=height*px, row=h/2;
    static constexpr int spell=(w-arrows)/6, key=w/cols;
    static constexpr int x=336, top=(320-h)/2;
    static_assert(key*cols==w && spell*6+arrows==w && x+w<=1152);
    static int spellColumn(float u) {
        // Six is the page column. Ray hits on the outside edge stay in it.
        return std::clamp(int(u*w/spell),0,6);
    }
};

// Dial and deck lie on the same face of the paired_export.py mesh.
struct PairPose {
    static constexpr float height = .067f;
    WatchPose deck{}, dial{};
    bool open = false;
    void place(glm::mat4& model, bool left, glm::vec3 eye, glm::vec3 forward, bool wasOpen) {
        const float sign = left ? -1.f : 1.f;
        const glm::vec3 axis(model[0]), normal(model[1]), up(-glm::vec3(model[2]));
        const glm::vec3 wrist = glm::vec3(model[3]) - (left ? .090f : .070f)*axis;
        model[3] = glm::vec4(wrist,1);
        const auto tilted = .90630779f*normal + sign*.42261826f*up;
        const auto surface = wrist + height*tilted;
        deck = {surface+((PairGrid::start+.5f*PairGrid::width)*.001f)*axis,axis,tilted,true};
        dial = {surface+.058f*axis,axis,tilted,true};
        const glm::vec3 v = eye-dial.centre;
        const float d = glm::length(v);
        open = d>.01f && d<(wasOpen?.70f:.59f) && glm::dot(v,tilted)>d*(wasOpen?.27f:.46f)
               && -glm::dot(v,forward)>d*(wasOpen?.55f:.72f)
               && glm::dot(eye-deck.centre,tilted)>.025f;
    }
};

struct WristLayout {
    enum Hit { None, Switch, Menu, Strip, Chat, Inspect, Bags, Map, Player, Native };
    static int atlasW() { return pairedMeridian() ? 1152 : width; }
    static int atlasH() { return pairedMeridian() ? 640 : height; }
    struct Button {
        Hit kind = None;
        const char* name = nullptr;
        glm::vec2 at{};
    };
    Button buttons[14]{};
    bool paired = false, bags = false;
    PairPose hand[2]{};
    unsigned openMask() const {
        return (hand[0].deck.derived && hand[0].open ? 1u : 0u) |
               (hand[1].deck.derived && hand[1].open ? 2u : 0u);
    }
    bool needsAtlas(bool skipClosed) const {
        return !skipClosed || !paired || openMask() != 0;
    }
    glm::vec4 playerRect{}, mapRect{}, arrow[2]{};
    uint64_t target = 0;
    // WotLK PlayerFrameFlash spans x=13..255 in a 232-unit PlayerFrame.
    // Include that overhang even between flashes, plus a small filtering margin.
    // Stop at the adjacent target when the user opens target details.
    static glm::vec4 playerCutout(glm::vec4 r, float scale, glm::vec4 targetBox) {
        if (r.z<=1 || r.w<=1 || scale<=0) return {};
        const float pad = 4*scale;
        float right = r.x+r.z+23*scale+pad;
        if (targetBox.z>0 && targetBox.x>=r.x+r.z &&
            targetBox.y<r.y+r.w+pad && targetBox.y+targetBox.w>r.y-pad)
            right = std::min(right,targetBox.x);
        return {r.x-pad,r.y-pad,right-r.x+pad,r.w+2*pad};
    }
    static int cell(glm::vec2 uv) {
        if (!(uv.x>=0 && uv.x<1 && uv.y>=0 && uv.y<1)) return -1;
        return (uv.y>=.5f ? 7 : 0) + std::min(6,int(uv.x*PairGrid::cols));
    }
    // The second view keeps all original buttons at their normal size.
    static constexpr int width = 830, height = 380, stripWidth = 750, stripHeight = 72;
    bool left = false;
    bool strip = false;
    bool meridian = false, open = false;
    glm::vec2 menuPixel{};
    glm::vec4 clippedStrip{};
    bool clip(glm::vec4 bar, glm::vec2 viewport) {
        const auto start = glm::max(glm::vec2(bar),glm::vec2(0));
        const auto end = glm::min(glm::vec2(bar) + glm::vec2(bar.z,bar.w),viewport);
        clippedStrip = {start,end-start};
        return clippedStrip.z > 0 && clippedStrip.w > 0;
    }
    glm::vec2 mapCentre() const { return {left ? 650.f : meridian ? MeridianMount::mapX : 180.f, 190.f}; }
    float statusX() const { return left ? 158.f : 355.f; }
    glm::vec4 key(Hit what) const {
        if (strip) return {754, 1, 75, 70};
        return {left ? 18.f : 692.f, what == Switch ? 57.f : 201.f, 120.f, 122.f};
    }
    Hit hit(glm::vec2 uv) const {
        if (paired) { const int i=cell(uv); return i>=0 && i<14 ? buttons[i].kind : None; }
        if (uv.x < 0 || uv.x > 1 || uv.y < 0 || uv.y > 1) return None;
        auto p = uv * glm::vec2(width, strip ? stripHeight : height);
        if (strip && p.x < stripWidth) return Strip;
        for (auto h : {Switch, Menu}) {
            const auto a = key(h);
            if (p.x >= a.x && p.x < a.x + a.z && p.y >= a.y && p.y < a.y + a.w) return h;
        }
        return None;
    }
    glm::vec2 toWindow(glm::vec2 uv) const {
        if (paired) {
            const int i=cell(uv);
            return i>=0 && i<14 ? buttons[i].at : glm::vec2(0);
        }
        const auto bar = clippedStrip;
        return hit(uv) == Menu ? menuPixel :
            glm::vec2(bar) + glm::vec2(uv.x * width / stripWidth * bar.z, uv.y * bar.w);
    }
};

// Own the complete gesture locally, including a cancelled drag. Never
// synthesize an OS mouse press for this command.
inline bool directWristMenu() {
    static const bool on = [] {
        const auto* flag = std::getenv("WOWEE_VR_WRIST_MENU");
        return flag ? std::string_view(flag) == "1" : meridianM1();
    }();
    return on && wristPreview();
}

struct WristMenuInput {
    enum class Edge { None, Press, Hold, Release };
    Edge edge = Edge::None;
    bool held = false, cancelled = false, finger = false;
    glm::vec2 at{};
    unsigned serial = 0;
    WristLayout::Button command{};
    uint64_t target = 0;

    bool sample(bool over, bool down, bool touch, glm::vec2 pixel) {
        edge = Edge::None;
        if (!held) {
            if (!over || !down) return false;
            ++serial;
            held = true;
            cancelled = false;
            at = pixel;
            finger = touch;
            edge = Edge::Press;
        } else {
            if (!over || touch != finger || glm::distance(pixel,at)>1.f) cancelled = true;
            held = down;
            edge = held ? Edge::Hold : Edge::Release;
        }
        return true;
    }

    bool pairedSample(const WristLayout::Button& key, bool down, bool touch, uint64_t guid) {
        const bool valid=key.kind!=WristLayout::None && (key.kind!=WristLayout::Inspect || guid);
        if (!held) { command=key; target=guid; }
        const bool same=key.kind==command.kind && key.name==command.name &&
            (command.kind!=WristLayout::Inspect || target==guid);
        return sample(valid && same,down,touch,key.at);
    }

    bool consume(bool allowed) {
        const Edge current = edge;
        edge = Edge::None;
        if (current == Edge::None) return false;
        if (!allowed) cancelled = true;
        return current == Edge::Release && !cancelled;
    }
};

struct WristPicture {
    WristLayout layout;
    static constexpr unsigned capacity = 32;
    glm::vec4 src[capacity]{}, dst[capacity]{}; // logical UI pixels to sheet pixels
    unsigned count = 0, erase = 0;
};

struct WristState {
    // Main-thread diagnostic only. The simulator has no OpenXR submission ID.
    struct {
        uint64_t frame = 0;
        unsigned hands = 0, cuffs = 0, last = ~0u;
        bool skipped = false;
        BracerDelay delay;
        int64_t sampleStartMs = -1;
        uint64_t slotWaitNs = 0, priorWaitNs = 0, priorWaitCount = 0;
        unsigned previewStep = 0;
    } atlasProbe;
    WristLayout shown{};
    PairPose pair[2]{};
    bool bags = false, showPlayer = false, showMap = false;
    bool hidden[2]{};
    int hot = -1;
    bool paired() const { return active && shown.paired; }
    WristMenuInput menuInput, leftInput;
    bool menuVisible() const {
        return active && !shown.strip && (!shown.meridian || shown.open);
    }
    int64_t sampleNs = 0;
    WatchSync lateSync;
    LateWrist late;
    WatchSync railSync;
    WatchAnchor railAnchor;
    LeftRails rails;
    WatchPose railsShown;
    MeridianMount mount;
    MeridianStability stability;
    MeridianProjection projections[2];
    const char* stage = "no_ui";
    glm::mat4 probeWrist[2]{glm::mat4(1),glm::mat4(1)};
    bool active = false;
    bool strip = false;
    bool blocked = false;
    WristLayout::Hit hover = WristLayout::None;
    double awaySince = -1;

    bool toggle(bool pressed, bool held) {
        if (blocked) {
            if (!held) blocked = false;
            return true;
        }
        if (!pressed || hover != WristLayout::Switch) return false;
        strip = !shown.strip;
        blocked = true;
        awaySince = -1;
        return true;
    }
    void stow(bool away, double now) {
        if (!strip || !away || blocked) awaySince = -1;
        else if (awaySince < 0) awaySince = now;
        else if (now - awaySince >= 0.60) strip = false;
    }
};

} // namespace wowee::xr
