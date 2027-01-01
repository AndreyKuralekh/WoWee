#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <string_view>

namespace wowee::xr {

// Gesture detection only. No inventory, spell or network dependencies. Metres in XR local space.
enum class BeltMode { Off, Buckle, High };
inline BeltMode beltMode() {
    static const auto mode = [] {
        const char* value = std::getenv("WOWEE_VR_BELT_FIT");
        const std::string_view name(value ? value : "");
        return name == "buckle" ? BeltMode::Buckle : name == "high" ? BeltMode::High : BeltMode::Off;
    }();
    return mode;
}

struct BeltHand {
    glm::mat4 pose{1}, wrist{1};
    bool valid = false, grip = false, blocked = false;
};

struct BeltFit {
    glm::mat4 base{1}, resting[2]{glm::mat4(1),glm::mat4(1)}, held{1};
    // The palm locates the loop. The wrist drives both the rendered bottle and the sip.
    int64_t takenAt = 0, drankAt = 0;
    float distance = 0, tilt = 0, inward = 0;
    static constexpr float leave = .077f;
    static float entryRadius() {
        static const float radius=[] {
            const auto* value=std::getenv("WOWEE_VR_BELT_GRIP_MM");
            return value && std::string_view(value)=="58" ? .058f : .075f;
        }();
        return radius;
    }
    glm::vec3 forward{0,0,-1};
    bool shown = false, initialized = false;
    bool down[2]{true,true}, swallow[2]{};
    int nearSlot[2]{-1,-1}, owner = -1, slot = -1;
    int64_t since = 0, last = 0;
    float yaw = 0;
    bool attempted = false, confirmed = false;
    static constexpr int64_t sipNs = 150'000'000;
    static constexpr int64_t staleNs = 180'000'000;
    static constexpr int64_t holdNs = 250'000'000;

    enum class Event { None, Take, Return, Drink, Cancel, Request };
    void drop() { owner = slot = -1; since = takenAt = drankAt = 0; attempted = confirmed = false; }
    void confirmDrink() { confirmed = true; drankAt = last; }
    void suspend() {
        drop();
        shown = initialized = false;
        nearSlot[0] = nearSlot[1] = -1;
        down[0] = down[1] = true; // require a release after lost focus
    }
    // Keep a small dead band for looking around. Lock yaw during a reach.
    void place(glm::vec3 eyes, glm::vec3 ahead, bool high, float dropMetres, float reach) {
        ahead.y = 0;
        if (glm::length(ahead) > .15f && owner < 0 && nearSlot[0] < 0 && nearSlot[1] < 0) {
            const float dir = std::atan2(-ahead.x,-ahead.z);
            if (!initialized) yaw = dir;
            const float d = std::remainder(dir-yaw,6.283185307f);
            yaw += d-glm::clamp(d,-.20f,.20f);
            initialized = true;
        }
        base = glm::rotate(glm::mat4(1),yaw,glm::vec3(0,1,0));
        forward = -glm::vec3(base[2]);
        base[3] = glm::vec4(eyes + forward*reach - glm::vec3(0,dropMetres,0),1);
        for (int i=0;i<2;++i)
            resting[i] = glm::translate(base,glm::vec3(i ? .100f : -.100f,high ? .080f : 0.f,-.232f));
        shown = true;
    }
    static glm::mat4 gripPose(glm::mat4 palm) {
        palm[3] -= .022f*palm[1]; // centre of the closed grip
        return palm;
    }
    // Wrist axes: -Y palm side, -Z fingers, +X towards the left thumb.
    static glm::mat4 carried(const glm::mat4& wrist, int side) {
        const auto centre = glm::translate(wrist, glm::vec3(0,-.065f,-.061f));
        return glm::rotate(centre, side ? 1.57079633f : -1.57079633f, glm::vec3(0,0,1));
    }
    float gripWeight() const {
        return glm::smoothstep(0.f,1.f,float(last-takenAt)/100000000.f);
    }
    float remaining() const {
        return confirmed ? 1.f-glm::smoothstep(0.f,1.f,float(last-drankAt)/450000000.f) : 1.f;
    }
    float glow() const {
        return confirmed ? 1.f-glm::smoothstep(0.f,1.f,float(last-drankAt)/420000000.f) : 0.f;
    }
    // Pose only the fingers. Preserve the arm solution and the open-hand input.
    static void curl(int side, float weight, float* bend, glm::vec3* thumb) {
        constexpr float closed[10]{.6f,.9f,1.28f,.41f,1.0f,.50f,1.0f,.60f,1.0f,.45f};
        for (int i=0;i<10;++i) bend[i]=glm::mix(bend[i],closed[i],weight);
        const float sign=side ? -1.f : 1.f;
        thumb[0]=glm::mix(thumb[0],glm::vec3(.40f*sign,-1.f,.45f),weight);
        thumb[1]=glm::mix(thumb[1],glm::vec3(-.45f*sign,-.85f,-.40f),weight);
    }
    // Return an event exactly once. A held button cannot enter a loop by sweeping past it.
    Event update(const BeltHand (&hands)[2], glm::vec3 eyes, glm::vec3 ahead, int64_t now,
                 bool gripGrace = true, bool requireReply = false) {
        Event event = Event::None;
        const bool rewind = last && now <= last;
        const int64_t gap = last && !rewind ? now-last : 0;
        // A predicted-display-time jump can preserve an existing grip only.
        // Never start a new pickup on a stale sample or count a missing sip.
        const bool stale = rewind || gap > staleNs;
        const bool expired = rewind || gap > (gripGrace ? holdNs : staleNs);
        last = now;
        for (int h=0;h<2;++h) {
            const auto& hand = hands[h];
            const bool edge = hand.grip && !down[h];
            down[h] = hand.grip;
            if (!hand.grip) swallow[h] = false;
            const int previous = nearSlot[h];
            nearSlot[h] = -1;
            if (owner == h) {
                if (!hand.valid || expired || !shown || !hand.grip) {
                    event = hand.valid && !expired && shown ? Event::Return : Event::Cancel;
                    drop();
                    continue;
                }
                held = carried(hand.wrist,h);
                const glm::vec3 axis(held[1]);
                const auto neck = glm::vec3(held[3]) + .063f*axis;
                ahead.y = 0;
                const bool horizontal = glm::length(ahead) > .2f;
                if (horizontal) ahead = glm::normalize(ahead);
                const glm::vec3 mouth = eyes + .20f*ahead - glm::vec3(0,.105f,0);
                distance = glm::length(neck-mouth);
                tilt = glm::degrees(std::acos(glm::clamp(axis.y,-1.f,1.f)));
                inward = glm::dot(axis,-ahead);
                // Restart at the stricter entry radius after a whole dwell went unseen.
                if (gripGrace && gap >= sipNs && !confirmed) since = 0;
                // Slightly wider exit band avoids resetting dwell on a noisy edge.
                const bool sip = horizontal && distance <= (since ? .115f : .100f) &&
                                 tilt >= 55.f && inward > .50f;
                if (!sip) since = 0;
                else if (!since) since = now;
                else if (!attempted && now-since >= sipNs) {
                    attempted = true;
                    event = requireReply ? Event::Request : Event::Drink;
                    if (!requireReply) confirmDrink();
                }
                continue;
            }
            if (!shown || stale || owner >= 0 || event != Event::None || !hand.valid ||
                hand.blocked || (hand.grip && !edge)) continue;
            for (int i=0;i<2;++i) {
                const auto delta = glm::vec3(hand.pose[3]-resting[i][3]);
                const float range = glm::length(delta);
                // Allow one micrometre for float rounding when subtracting XR poses.
                if (range > (i==previous ? leave : entryRadius())+1e-6f) continue;
                nearSlot[h] = i;
                if (edge) {
                    slot = i;
                    owner = h;
                    takenAt = now;
                    held = carried(hand.wrist,h);
                    swallow[h] = true;
                    nearSlot[0] = nearSlot[1] = -1;
                    event = Event::Take;
                }
                break;
            }
        }
        return event;
    }
};

// Updated by the input and render phases of the main thread. Eye workers use copies.
inline BeltFit& beltFit() { static BeltFit fit; return fit; }

} // namespace wowee::xr
