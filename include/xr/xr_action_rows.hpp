#pragma once

#include "xr/xr_target_ui.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <array>
#include <cmath>
#include <cstdlib>
#include <string_view>

namespace wowee::xr {

// Row two uses the layer freed by the consolidated target plate in HUD C.
inline bool useTwoRows(std::string_view mode, bool singleTarget) {
    return singleTarget && (mode.empty() || mode == "2");
}

inline bool twoRowsRequested() {
    static const bool enabled = [] {
        const char* mode = std::getenv("WOWEE_VR_ACTION_ROWS");
        return useTwoRows(mode ? mode : "", combat::singleTarget());
    }();
    return enabled;
}

// X reads from elbow to fingers on the left, fingers to elbow on the
// right. Rotate within the panel plane so its normal still faces the eyes.
inline glm::quat actionPanelTilt(bool split, bool rightWrist) {
    const auto tilt = glm::angleAxis(glm::radians(-50.0f), glm::vec3(1, 0, 0));
    if (!split) return tilt;
    return tilt * glm::angleAxis(glm::radians(rightWrist ? -90.0f : 90.0f), glm::vec3(0, 0, 1));
}

using ActionRects = std::array<glm::vec4, 12>;

inline int actionAt(const ActionRects& rects, glm::vec2 p) {
    for (int i = 0; i < 12; ++i) {
        const auto& r = rects[i];
        if (r.z > 0 && p.x >= r.x && p.x < r.x + r.z && p.y >= r.y && p.y < r.y + r.w)
            return i;
    }
    return -1;
}

// Actual FrameXML anchors, including hidden buttons. The page number is a
// variable-width font string, so reserve space by the fixed arrows instead.
struct ActionGrid {
    ActionRects cells{};
    glm::vec4 up{}, down{};
    int page = 0;

    glm::vec4 bounds(float height) const {
        const auto& a = cells.front();
        if (!(a.z > 1 && up.z > 1 && down.z > 1)) return {};
        const float left = a.x - 3;
        const float top = a.y - a.w * 0.12f;
        const float right = std::max(up.x + up.z * 1.25f, down.x + down.z * 1.25f) + 3;
        const float bottom = std::min(height, a.y + a.w * 1.12f);
        return {left, top, right - left, bottom - top};
    }

    const char* miss(glm::vec2 p) const {
        if (actionAt(cells, p) >= 0) return "empty";
        return p.x >= cells.back().x + cells.back().z ? "paging" : "gap";
    }
};

// The original pixels stay in the bar sheet. Two crops share one physical
// scale, so page controls at the end of row 2 don't shrink its buttons.
struct ActionRows {
    struct Row {
        glm::vec4 source{}; // window pixels, top left + extent
        glm::vec2 offset{}; // metres from centre at size 1, +Y up
        glm::vec2 size{};

        glm::vec2 point(glm::vec2 uv) const {
            return glm::vec2(source) + uv * glm::vec2(source.z, source.w);
        }
    };
    static constexpr float kWidth = 0.30f;
    static constexpr float kGap = 0.004f;
    std::array<Row, 2> row{};
    bool active = false;
    float pitchMetres = 0;

    static ActionRows arrange(glm::vec4 bar, const std::array<glm::vec4, 12>& buttons, bool extraBars) {
        if (extraBars || !(bar.z > 1 && bar.w > 1)) return {};
        const auto centre = [&](int i) {
            const auto& b = buttons[i];
            return glm::vec2(b) + glm::vec2(b.z, b.w) * 0.5f;
        };
        const float pitch = (centre(11).x - centre(0).x) / 11;
        const float start = centre(0).x;
        // Custom layouts and partially loaded bars stay in their original form.
        if (!(pitch > 1 && bar.w < 1.6f * pitch && bar.z < 15 * pitch)) return {};
        const float split = start + 5.5f * pitch;
        for (int i = 0; i < 12; ++i) {
            const auto b = buttons[i];
            if (!(b.z > 1 && b.w > 1 && b.z <= pitch && b.x >= bar.x && b.x + b.z <= bar.x + bar.z &&
                  b.y >= bar.y && b.y + b.w <= bar.y + bar.w &&
                  std::abs(centre(i).x - start - pitch * i) < 0.08f * pitch &&
                  std::abs(centre(i).y - centre(0).y) < 0.08f * pitch)) return {};
            if (i < 6 ? b.x + b.z > split : b.x < split) return {};
        }
        const float scale = kWidth / bar.z;
        ActionRows result;
        const float mid = start + 2.5f * pitch;
        for (int i = 0; i < 2; ++i) {
            auto& r = result.row[i];
            const float left = i ? split : bar.x;
            const float width = (i ? bar.x + bar.z : split) - left;
            r.source = {left, bar.y, width, bar.w};
            r.size = {width * scale, bar.w * scale};
            r.offset = {(left + width * 0.5f - mid - i * 6 * pitch) * scale,
                        (i ? -0.5f : 0.5f) * (r.size.y + kGap)};
        }
        result.active = true;
        result.pitchMetres = pitch * scale;
        return result;
    }
};

} // namespace wowee::xr
