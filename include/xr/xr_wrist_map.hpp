#pragma once

#include "xr/xr_wrist_anchor.hpp"
#include <glm/glm.hpp>
#include <cstdlib>
#include <string_view>

namespace wowee::xr {

inline bool wristPreview() {
    return watchMode() != WatchMode::Off;
}

struct WristLayout {
    enum Hit { None, Switch, Menu, Strip };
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
        const auto bar = clippedStrip;
        return hit(uv) == Menu ? menuPixel :
            glm::vec2(bar) + glm::vec2(uv.x * width / stripWidth * bar.z, uv.y * bar.w);
    }
};

struct WristPicture {
    WristLayout layout;
    glm::vec4 src[2]{}, dst[2]{}; // logical UI pixels to sheet pixels
    unsigned count = 0, erase = 0;
};

struct WristState {
    WristLayout shown{};
    int64_t sampleNs = 0;
    WatchSync lateSync;
    LateWrist late;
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
