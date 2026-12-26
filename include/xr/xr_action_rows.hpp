#pragma once

#include "xr/xr_target_ui.hpp"
#include <glm/glm.hpp>
#include <array>
#include <cmath>
#include <cstdlib>
#include <string_view>

namespace wowee::xr {

inline bool twoRowsRequested() {
    static const bool enabled = [] {
        const char* mode = std::getenv("WOWEE_VR_ACTION_ROWS");
        return mode && std::string_view(mode) == "2" && combat::singleTarget();
    }();
    return enabled;
}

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
        // Empty actions have no visible FrameXML button. Keep their columns
        // empty, without inventing clickable rectangles or renumbering spells.
        int first = 0, last = 11;
        while (first < 12 && buttons[first].z == 0) ++first;
        while (last >= 0 && buttons[last].z == 0) --last;
        if (first >= 6 || last < 6) return {};
        const float pitch = (centre(last).x - centre(first).x) / (last - first);
        const float start = centre(first).x - first * pitch;
        // Custom layouts and partially loaded bars stay in their original form.
        if (!(pitch > 1 && bar.w < 1.6f * pitch && bar.z < 15 * pitch)) return {};
        const float split = start + 5.5f * pitch;
        for (int i = 0; i < 12; ++i) {
            const auto b = buttons[i];
            if (b.z == 0 && b.w == 0) continue;
            if (!(b.z > 1 && b.w > 1 && b.z <= pitch && b.x >= bar.x && b.x + b.z <= bar.x + bar.z &&
                  b.y >= bar.y && b.y + b.w <= bar.y + bar.w &&
                  std::abs(centre(i).x - start - pitch * i) < 0.08f * pitch &&
                  std::abs(centre(i).y - centre(first).y) < 0.08f * pitch)) return {};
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
