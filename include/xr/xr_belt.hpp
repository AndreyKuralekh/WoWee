#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <string_view>

namespace wowee::xr {

// Practice only. No inventory, spell or network dependencies. Metres in XR local space.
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
    glm::mat4 pose{1};
    bool valid = false, grip = false, blocked = false;
};

struct BeltFit {
    glm::mat4 base{1}, resting[2]{glm::mat4(1),glm::mat4(1)}, held{1};
    glm::mat3 pickup{1};
    glm::vec3 forward{0,0,-1};
    bool shown = false, initialized = false;
    bool down[2]{true,true}, swallow[2]{};
    int nearSlot[2]{-1,-1}, owner = -1, slot = -1;
    int64_t since = 0, last = 0;
    float yaw = 0;
    bool confirmed = false;

    enum class Event { None, Take, Return, Drink, Cancel };
    void drop() { owner = slot = -1; since = 0; confirmed = false; }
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
    glm::mat4 carried(const glm::mat4& pose) const {
        glm::mat4 model(glm::mat3(pose)*pickup);
        model[3] = glm::vec4(glm::vec3(pose[3]) + glm::vec3(model[1])*.018f,1);
        return model;
    }
    // Return an event exactly once. A held button cannot enter a loop by sweeping past it.
    Event update(const BeltHand (&hands)[2], glm::vec3 eyes, glm::vec3 ahead, int64_t now) {
        Event event = Event::None;
        const bool stale = last && (now <= last || now-last > 180000000);
        last = now;
        for (int h=0;h<2;++h) {
            const auto& hand = hands[h];
            const bool edge = hand.grip && !down[h];
            down[h] = hand.grip;
            if (!hand.grip) swallow[h] = false;
            const int previous = nearSlot[h];
            nearSlot[h] = -1;
            if (owner == h) {
                if (!hand.valid || stale || !shown || !hand.grip) {
                    event = hand.valid && !stale && shown ? Event::Return : Event::Cancel;
                    drop();
                    continue;
                }
                held = carried(hand.pose);
                const glm::vec3 axis(held[1]);
                const auto neck = glm::vec3(held[3]) + .063f*axis;
                ahead.y = 0;
                const bool horizontal = glm::length(ahead) > .2f;
                if (horizontal) ahead = glm::normalize(ahead);
                const glm::vec3 mouth = eyes + .20f*ahead - glm::vec3(0,.105f,0);
                const bool sip = horizontal && glm::length(neck-mouth) <= .080f &&
                                 axis.y < .57357644f && glm::dot(axis,-ahead) > .55f;
                if (!sip) since = 0;
                else if (!since) since = now;
                else if (!confirmed && now-since >= 150000000) {
                    event = Event::Drink;
                    confirmed = true;
                }
                continue;
            }
            if (!shown || stale || owner >= 0 || event != Event::None || !hand.valid ||
                hand.blocked || (hand.grip && !edge)) continue;
            for (int i=0;i<2;++i) {
                const auto delta = glm::vec3(hand.pose[3]-resting[i][3]);
                const float range = glm::length(delta);
                if (range > (i==previous ? .077f : .058f)) continue;
                nearSlot[h] = i;
                if (edge && range <= .058f) {
                    slot = i;
                    owner = h;
                    pickup = glm::transpose(glm::mat3(hand.pose))*glm::mat3(resting[i]);
                    held = carried(hand.pose);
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
