#pragma once

#include "xr/xr_target_ui.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <algorithm>
#include <cstdint>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string_view>

namespace wowee::xr {

enum class WatchMode { Off, Preview, Wrist, Forearm, B2, B3, B4 };

inline WatchMode watchMode() {
    static const auto selected = [] {
        const char* value = std::getenv("WOWEE_VR_RIGHT_WRIST");
        if (!value || !combat::singleTarget()) return WatchMode::Off;
        const std::string_view key(value);
        if (key == "forearm-b4") return WatchMode::B4;
        if (key == "forearm-b3") return WatchMode::B3;
        if (key == "forearm-b2") return WatchMode::B2;
        if (key == "wrist") return WatchMode::Wrist;
        if (key == "forearm") return WatchMode::Forearm;
        return key == "preview" ? WatchMode::Preview : WatchMode::Off;
    }();
    return selected;
}

inline bool opaqueWatch() {
    const auto mode = watchMode();
    return mode == WatchMode::Wrist || mode == WatchMode::Forearm || mode == WatchMode::B2 ||
           mode == WatchMode::B3 || mode == WatchMode::B4;
}

inline const char* watchLabel() {
    return watchMode() == WatchMode::B4 ? "forearm-b4" :
           watchMode() == WatchMode::B3 ? "forearm-b3" :
           watchMode() == WatchMode::B2 ? "forearm-b2" :
           watchMode() == WatchMode::Forearm ? "forearm" : "wrist";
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

// B3 keeps only the immediately preceding raw sample. Never feed a
// previously displayed (and possibly delayed) pose back into the history.
struct WatchAnchor {
    glm::mat4 joint{1};
    int64_t ns = 0;
    bool synced = false;
};

class WatchSync {
    WatchAnchor previous_{};
    int side_ = -1;
public:
    WatchAnchor select(int side, const glm::mat4& joint, bool tracked, int64_t ns, int64_t ikNs) {
        if (!tracked || ns <= 0) {
            previous_ = {};
            side_ = -1;
            return {joint, 0, false};
        }
        WatchAnchor result{joint, ns, ikNs == ns};
        if (side_ == side && ikNs > 0 && ikNs < ns && ikNs == previous_.ns)
            result = {previous_.joint, ikNs, true};
        previous_ = {joint, ns, false};
        side_ = side;
        return result;
    }
};

// B4 consumes the same two raw samples as B3. Keep the source stamp for
// auditing. Never chain a display adjustment into next frame's simulation.
struct LateWrist {
    WatchAnchor anchor{};
    int64_t displayNs = 0;
    int side = -1;
    float weight = 0, mm = 0, degrees = 0;
    glm::vec3 shift{};
    glm::mat3 turn{1};

    void prepare(int hand, int64_t ns, WatchAnchor source, const glm::mat4& current) {
        *this = {};
        anchor = source;
        displayNs = ns;
        side = hand;
        if (!source.synced || source.ns <= 0 || ns <= source.ns || ns - source.ns > 100'000'000) return;
        const auto d = glm::vec3(current[3] - source.joint[3]);
        const auto q = glm::normalize(glm::quat_cast(glm::mat3(current) * glm::transpose(glm::mat3(source.joint))));
        const float distance = glm::length(d);
        const float angle = 2.f * std::atan2(glm::length(glm::vec3(q.x,q.y,q.z)), std::abs(q.w));
        // Reject discontinuities. For fast motion, shorten both components
        // by the same fraction so that the watch never races ahead of the hand.
        if (!(distance <= .15f && angle <= glm::radians(60.f))) return;
        weight = std::min(.05f / std::max(.05f,distance),
                          glm::radians(25.f) / std::max(glm::radians(25.f),angle));
        shift = weight * d;
        turn = glm::mat3_cast(glm::slerp(glm::quat(1,0,0,0),q,weight));
        mm = weight * distance * 1000.f;
        degrees = weight * glm::degrees(angle);
        anchor.joint = glm::mat4(turn * glm::mat3(source.joint));
        anchor.joint[3] = source.joint[3] + glm::vec4(shift,0);
    }
};

// Only the local swing contributed by the elbow can be spread over three
// frames. Use increments of the raw signal, so consecutive jumps overlap
// additively and small motions of the controller always pass through.
struct WatchCorrection {
    int64_t lastNs = 0;
    glm::vec3 previous{}, carry{};
    bool filtered = false;

    glm::vec3 apply(glm::vec3 raw, int64_t ns) {
        const bool continuous = lastNs > 0 && ns > lastNs && ns - lastNs < 20'000'000;
        const auto delta = raw - previous;
        const auto jump = continuous && glm::length(delta) > glm::radians(6.f)
                            ? delta : glm::vec3(0);
        const auto remainder = continuous ? (2.f * jump + carry) / 3.f : glm::vec3(0);
        previous = raw;
        lastNs = ns;
        carry = jump;
        filtered = glm::length(remainder) > 1e-6f;
        return raw - remainder;
    }
};

inline WatchPose watchPose(const glm::mat4& wrist, glm::vec3 forearm, bool hybrid,
                           WatchCorrection* filter = nullptr, int64_t ns = 0) {
    glm::mat3 basis(wrist);
    const float len = glm::length(forearm);
    const bool use = hybrid && len > 0.95f && len < 1.05f;
    if (!use && filter) *filter = {};
    if (use) {
        // Swing the whole face from the hand's +Z toward the elbow. Preserve
        // pronation and fade out if folded
        // almost back on itself, where the shortest rotation is ambiguous.
        const auto v = forearm / len;
        const glm::vec3 axis(-v.y, v.x, 0);
        const float sine = glm::length(axis);
        glm::vec3 swing(0);
        if (sine > 1e-5f) {
            const float turn = std::min(0.70f * std::atan2(sine, v.z), glm::radians(65.f)) *
                               glm::smoothstep(-1.f, -0.50f, v.z);
            if (filter) swing = turn * (axis / sine);
            else basis *= glm::mat3_cast(glm::angleAxis(turn, axis / sine));
        }
        if (filter) {
            swing = filter->apply(swing, ns);
            const float angle = glm::length(swing);
            if (angle > 1e-6f)
                basis *= glm::mat3_cast(glm::angleAxis(std::min(angle, glm::radians(65.f)), swing / angle));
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
    int64_t trackedNs_[2]{}, solvedNs_[2]{};
public:
    // Stamp the same wrist sample that vrBeginViews cached for vrPlaceBody.
    void markWrist(int side, int64_t ns) {
        std::lock_guard guard(lock_);
        trackedNs_[side] = ns;
    }
    void publish(int side, glm::vec3 axis) {
        std::lock_guard guard(lock_);
        arms_[side] = axis;
        solvedNs_[side] = trackedNs_[side];
    }
    int64_t solvedTime(int side) {
        std::lock_guard guard(lock_);
        return solvedNs_[side];
    }
    glm::vec3 take(int side, int64_t* ns = nullptr) {
        std::lock_guard guard(lock_);
        const auto result = arms_[side];
        if (ns) *ns = solvedNs_[side];
        solvedNs_[0] = solvedNs_[1] = 0;
        arms_[0] = arms_[1] = glm::vec3(0);
        return result;
    }
};

inline WatchArms& watchArms() {
    static WatchArms data;
    return data;
}

} // namespace wowee::xr
