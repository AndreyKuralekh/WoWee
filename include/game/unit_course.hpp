#pragma once

#include "game/unit_path.hpp"
#include "game/world_packets.hpp"

#include <algorithm>
#include <cmath>

namespace wowee::game {

/// The speeds a player goes at, as the server last gave them.
struct UnitSpeeds {
    float walk = 2.5f;
    float run = 7.0f;
    float runBack = 4.5f;
    float swim = 4.722222f;
    float swimBack = 2.5f;
};

/// The course of a player from its movement message; `position` and `yaw` are
/// canonical.
[[nodiscard]] inline UnitCourse unitCourseFrom(const MovementInfo& info, const UnitSpeeds& speeds,
                                               const glm::vec3& position, float yaw, double at) {
    const auto has = [&](MovementFlags f) { return (info.flags & static_cast<uint32_t>(f)) != 0; };
    UnitCourse course{.position = position, .yaw = yaw, .at = at};
    if (has(MovementFlags::ROOT)) return course;
    const float ahead = static_cast<float>(has(MovementFlags::FORWARD)) - static_cast<float>(has(MovementFlags::BACKWARD));
    const float left = static_cast<float>(has(MovementFlags::STRAFE_LEFT)) - static_cast<float>(has(MovementFlags::STRAFE_RIGHT));
    if (ahead != 0.0f || left != 0.0f) {
        const bool swims = has(MovementFlags::SWIMMING);
        // In the air it keeps the speed it left the ground with.
        float speed = has(MovementFlags::FALLING) ? info.jumpXYSpeed
                    : swims ? (ahead < 0.0f ? speeds.swimBack : speeds.swim)
                    : has(MovementFlags::WALKING) ? speeds.walk
                    : ahead < 0.0f ? speeds.runBack : speeds.run;
        speed /= std::sqrt(ahead * ahead + left * left);
        course.ahead = ahead * speed * (swims ? std::cos(info.pitch) : 1.0f);
        course.left = left * speed;
        if (swims) course.up = ahead * speed * std::sin(info.pitch);
    }
    if (has(MovementFlags::FALLING)) return course;  // nor does it round in the air
    constexpr float kTurn = 3.14159265f;  // with the keys; the mouse says each turn
    course.turning = kTurn * (static_cast<float>(has(MovementFlags::TURN_LEFT)) - static_cast<float>(has(MovementFlags::TURN_RIGHT)));
    return course;
}

/// When a message was sent, on pathClock, from the sender's own time: how late
/// it came differs from one to the next, and a player would jerk by as much.
class SenderClock {
public:
    [[nodiscard]] double sentAt(uint32_t senderMs, double receivedAt) {
        const double offset = receivedAt - senderMs / 1000.0;
        // The quickest there was; crept up on, should the way have got longer.
        constexpr double kCreep = 0.002;
        if (!known_ || std::abs(offset - offset_) > 1.0) offset_ = offset;
        else offset_ = std::min(offset, offset_ + kCreep);
        known_ = true;
        return senderMs / 1000.0 + offset_;
    }
private:
    double offset_ = 0.0;
    bool known_ = false;
};

}  // namespace wowee::game
