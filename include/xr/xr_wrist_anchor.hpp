#pragma once

#include "xr/xr_action_rows.hpp"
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

// Default for the two-row HUD. Keep explicit experimental layouts and
// standalone cuff runs independent from this default.
inline bool requestPairedWrists() {
    static const bool requested = [] {
        const char* pair = std::getenv("WOWEE_VR_PAIRED");
        const char* left = std::getenv("WOWEE_VR_LEFT_RAILS");
        const char* right = std::getenv("WOWEE_VR_RIGHT_WRIST");
        const char* cuff = std::getenv("WOWEE_VR_CUFF");
        if (!twoRowsRequested() || (left && std::string_view(left)!="1") ||
            (right && std::string_view(right)!="meridian-m1")) return false;
        if (pair) return std::string_view(pair)=="1";
        return !left && !right && !(cuff && std::string_view(cuff)=="1");
    }();
    return requested;
}

inline std::string_view meridianVariant() {
    static const std::string_view variant = []() -> std::string_view {
        const char* v = std::getenv("WOWEE_VR_RIGHT_WRIST");
        if (requestPairedWrists()) return "meridian-m1";
        if (!v || !combat::singleTarget()) return {};
        const std::string_view name(v);
        if (name == "meridian-m1") return "meridian-m1";
        if (name == "meridian") return "meridian";
        return {};
    }();
    return variant;
}

inline bool meridianM1() { return meridianVariant() == "meridian-m1"; }
inline bool meridianMode() { return !meridianVariant().empty(); }

inline uint32_t wristLayerBudget = 16; // Simulator. Replaced by runtime properties on Quest.
inline bool pairedMeridian() {
    return requestPairedWrists() && wristLayerBudget >= 15;
}

inline bool leftRailsMode() {
    static const bool active = [] {
        const auto* flag = std::getenv("WOWEE_VR_LEFT_RAILS");
        return requestPairedWrists() || (flag && std::string_view(flag) == "1" && meridianM1());
    }();
    return active;
}

inline WatchMode watchMode() {
    static const auto selected = [] {
        const char* value = std::getenv("WOWEE_VR_RIGHT_WRIST");
        if (meridianMode()) return WatchMode::B4;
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
    return meridianM1() ? "meridian-m1" : meridianMode() ? "meridian" :
           watchMode() == WatchMode::B4 ? "forearm-b4" :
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

// Dampen only the forearm direction relative to the moving wrist. The
// controller itself is never averaged. Limit drift at the strap's far edge
// (82 mm from the joint) to 2.05 mm, below the measured 401 clearance.
struct MeridianStability {
    static constexpr float limit = .025f;
    int64_t stamp = 0, movingNs = 0;
    glm::vec3 local{}, position{};
    glm::quat rotation{1,0,0,0};
    float correction = 0;

    glm::vec3 apply(const glm::mat4& joint, glm::vec3 arm, int64_t ns) {
        if (!(glm::length(arm) > .9f) || ns <= 0) {
            *this = {};
            return arm;
        }
        const glm::mat3 basis(joint);
        const auto raw = glm::normalize(glm::transpose(basis)*arm);
        const auto q = glm::normalize(glm::quat_cast(basis));
        const glm::vec3 p(joint[3]);
        const float dt = float(ns-stamp)*1e-9f;
        correction = 0;
        if (stamp && dt > 0 && dt <= .075f && glm::dot(raw,local) > .94f) {
            const float speed = glm::distance(p,position)/dt;
            const auto turn = q*glm::conjugate(rotation);
            const float spin = 2.f*glm::length(glm::vec3(turn.x,turn.y,turn.z))/dt;
            // Stay rigid through a fast reach and its stop. Ease damping
            // back in only after the reading pose has settled.
            if (speed >= .12f || spin >= glm::radians(40.f)) movingNs = ns;
            const float settled = movingNs ? glm::smoothstep(.14f,.22f,float(ns-movingNs)*1e-9f) : 1.f;
            const float hold = settled*(1.f-glm::smoothstep(.04f,.12f,speed))*
                               (1.f-glm::smoothstep(.25f,glm::radians(40.f),spin));
            const float error = glm::distance(local,raw);
            const float weight = hold*std::min(std::exp(-dt/.055f),limit/std::max(limit,error));
            auto delta = weight*(local-raw);
            // The far edge of the card is 204 mm from the joint. Allow
            // less inward pitch there, keeping the card clear during a run.
            const auto back = watchPose(glm::mat4(1),raw,true).back;
            const auto outward = back - raw*glm::dot(back,raw);
            if (glm::length(outward) > .45f) {
                const auto n = glm::normalize(outward);
                delta -= n*std::min(0.f,glm::dot(delta,n)+.018f);
            }
            local = glm::normalize(raw+delta);
            correction = glm::distance(local,raw);
        } else {
            local = raw;
            movingNs = 0;
        }
        position = p;
        rotation = q;
        stamp = ns;
        return basis*local;
    }
};

// Project both paths through the same eye. The reference comes from the
// submitted layer, not the centre that was used to position the mesh.
struct MeridianProjection {
    glm::mat4 tracking{1};
    glm::vec4 drawn{}, legacy{};
    glm::vec2 halfPixels{};
    float delta = -1, worldDelta = -1;

    void capture(const glm::mat4& projection, const glm::mat4& view,
                 const glm::mat4& model, const glm::mat4& worldView,
                 const glm::mat4& world, glm::vec2 extent, float height=.059f) {
        const glm::vec4 hub(0,height,0,1);
        tracking = projection*view;
        drawn = (projection*(view*model))*hub;
        legacy = (projection*(worldView*(world*model)))*hub;
        halfPixels = extent*.5f;
    }
    void compare(glm::vec3 centre, glm::vec3 along, float width) {
        const auto map = centre + along * (width*(162.f/830.f-.5f));
        const auto ref = tracking*glm::vec4(map,1);
        if (!(ref.w>.001f && drawn.w>.001f && legacy.w>.001f)) return;
        const auto error = [&](glm::vec4 p) {
            return glm::length(halfPixels*(glm::vec2(p)/p.w-glm::vec2(ref)/ref.w));
        };
        delta = error(drawn);
        worldDelta = error(legacy);
    }
};

// One pose for the physical dial, OpenXR sheet and the next input pass.
// The exported GLB has +X towards the elbow, +Y out of the wrist, -Z up
// the face. Work in tracking metres to avoid large world-coordinate errors.
// LeftRails401.glb is Y-up, local +X towards the fingers. Use a single
// tracking-space transform for the accessory and both interactive rows.
struct LeftRails {
    glm::mat4 model{1};
    WatchPose sheet{};
    bool place(const WatchAnchor& wrist, glm::vec3 towardElbow) {
        *this = {};
        if (!wrist.synced || !(glm::length(towardElbow) > .9f)) return false;
        const auto along = glm::normalize(towardElbow);
        // Transport the whole basis, including roll. Projecting the hand
        // normal directly onto the arm loses the frame at a deep wrist bend.
        const glm::vec3 from(wrist.joint[2]);
        const float cosine = glm::dot(from,along);
        if (!(cosine > -.95f)) return false;
        const auto swing = glm::normalize(glm::quat(1.f+cosine,glm::cross(from,along)));
        const auto top = glm::cross(swing*glm::vec3(wrist.joint[1]), -along);
        if (!(glm::length(top) > .9f)) return false;
        const auto normal = glm::normalize(glm::cross(-along,top));
        const auto origin = glm::vec3(wrist.joint[3]) + .090f * along;
        model = glm::mat4(glm::vec4(-along,0),glm::vec4(normal,0),
                          glm::vec4(-glm::normalize(top),0),glm::vec4(origin,1));
        sheet = {origin + .064f*normal, along, normal, true};
        return true;
    }
};

struct MeridianMount {
    static constexpr float mapX = 162.f;
    static constexpr float sheetOffset = (415.f - mapX) * .0002f;
    glm::mat4 model{1};
    WatchPose sheet{};
    bool valid = false, open = false;

    void place(const glm::mat4& joint, glm::vec3 towardElbow, glm::vec3 eye,
               glm::vec3 forward, bool wasOpen) {
        *this = {};
        if (!(glm::length(towardElbow) > .9f)) return;
        const auto axis = glm::normalize(towardElbow);
        const auto local = glm::transpose(glm::mat3(joint)) * axis;
        const auto face = watchPose(joint,local,true);
        const auto transverse = glm::cross(face.back,axis);
        if (!(glm::length(transverse) > .45f)) return;
        const auto up = glm::normalize(transverse);
        const auto normal = glm::cross(axis,up);
        const glm::vec3 origin = glm::vec3(joint[3]) + .070f*axis;
        const auto disk = origin + .059f*normal;
        const auto centre = disk + sheetOffset*axis;
        const auto toHead = eye - disk;
        const float distance = glm::length(toHead);
        if (!(distance > .01f && distance < 3.f)) return;
        const auto view = toHead / distance;
        model = glm::mat4(glm::vec4(axis,0),glm::vec4(normal,0),glm::vec4(-up,0),glm::vec4(origin,1));
        sheet = {centre,axis,normal,true};
        valid = true;
        // Hysteresis only on the visibility decision, never smooth controller motion.
        open = distance < (wasOpen ? .70f : .59f) &&
               glm::dot(view,normal) > (wasOpen ? .27f : .46f) &&
               -glm::dot(view,forward) > (wasOpen ? .55f : .72f);
    }
};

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
