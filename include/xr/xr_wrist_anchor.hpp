#pragma once

#include "xr/xr_target_ui.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string_view>

namespace wowee::xr {

enum class WatchMode { Off, Preview, Wrist, Forearm };

inline WatchMode watchMode() {
    static const auto selected = [] {
        const char* value = std::getenv("WOWEE_VR_RIGHT_WRIST");
        if (!value || !combat::singleTarget()) return WatchMode::Off;
        const std::string_view key(value);
        if (key == "wrist") return WatchMode::Wrist;
        if (key == "forearm") return WatchMode::Forearm;
        return key == "preview" ? WatchMode::Preview : WatchMode::Off;
    }();
    return selected;
}

inline bool opaqueWatch() {
    return watchMode() == WatchMode::Wrist || watchMode() == WatchMode::Forearm;
}

// This direction is expressed in the tracked wrist basis, not world or
// character space. Translation, avatar scale and locomotion cancel out.
inline glm::vec3 watchForearm(const glm::mat3& wrist, glm::vec3 toElbow) {
    const float length = glm::length(toElbow);
    return length > 0.0001f ? glm::transpose(wrist) * (toElbow / length) : glm::vec3(0);
}

struct WatchPose {
    glm::vec3 centre{}, along{}, back{};
    bool derived = false;
};

inline WatchPose watchPose(const glm::mat4& wrist, glm::vec3 forearm, bool hybrid) {
    glm::mat3 basis(wrist);
    const float len = glm::length(forearm);
    const bool use = hybrid && len > 0.95f && len < 1.05f;
    if (use) {
        // Swing the whole face from the hand's +Z toward the elbow. Preserve
        // pronation and never interpolate between frames. Fade out if folded
        // almost back on itself, where the shortest rotation is ambiguous.
        const auto v = forearm / len;
        const glm::vec3 axis(-v.y, v.x, 0);
        const float sine = glm::length(axis);
        if (sine > 1e-5f) {
            const float turn = std::min(0.70f * std::atan2(sine, v.z), glm::radians(65.f)) *
                               glm::smoothstep(-1.f, -0.50f, v.z);
            basis *= glm::mat3_cast(glm::angleAxis(turn, axis / sine));
        }
    }
    const auto back = glm::normalize(basis[1]);
    const auto along = glm::normalize(basis[2]);
    return {glm::vec3(wrist[3]) + back * 0.035f + along * 0.090f, along, back, use};
}

// Animation may run on a worker. Publish the solved segment only. Submission
// snapshots it once, so the next input pass uses exactly the displayed pose.
class WatchArms {
    std::mutex lock_;
    glm::vec3 arms_[2]{};
public:
    void publish(int side, glm::vec3 axis) {
        std::lock_guard guard(lock_);
        arms_[side] = axis;
    }
    glm::vec3 take(int side) {
        std::lock_guard guard(lock_);
        const auto result = arms_[side];
        arms_[0] = arms_[1] = glm::vec3(0);
        return result;
    }
};

inline WatchArms& watchArms() {
    static WatchArms data;
    return data;
}

} // namespace wowee::xr
