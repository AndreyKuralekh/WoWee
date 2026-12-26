#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <vector>

#include <glm/glm.hpp>

namespace wowee::game {

/// The clock paths are followed by, in seconds. Not the frame's delta time:
/// that one is capped, and a path is not longer for a slow frame.
[[nodiscard]] inline double pathClock() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// The way the server has sent a unit, as it goes along it itself
/// (AzerothCore's Movement::MoveSpline): straight from point to point unless
/// it is said to be a curve, each part taking its share of the time by its
/// length. Where the unit is follows from the clock alone.
class UnitPath {
public:
    struct Place {
        glm::vec3 position{0.0f};
        glm::vec3 heading{0.0f};  // where it is going; zero when it is not
        bool arrived = false;
    };

    /// `before` is the curve's control point ahead of the first.
    UnitPath(std::vector<glm::vec3> points, double startedAt, float duration, bool curve = false,
             bool loops = false, glm::vec3 before = glm::vec3(0.0f))
        : points_(std::move(points)), before_(before), startedAt_(startedAt),
          duration_(std::max(duration, 0.0f)), curve_(curve), loops_(loops) {
        if (points_.empty()) points_.emplace_back(0.0f);
        reach_.reserve(points_.size());
        reach_.push_back(0.0f);
        for (size_t i = 0; i + 1 < points_.size(); ++i) reach_.push_back(reach_.back() + partLength(i));
    }

    [[nodiscard]] float length() const { return reach_.back(); }
    [[nodiscard]] const glm::vec3& end() const { return points_.back(); }
    /// When it gets there; a loop never does.
    [[nodiscard]] double endsAt() const { return startedAt_ + duration_; }

    [[nodiscard]] Place at(double now) const {
        double gone = std::max(now - startedAt_, 0.0);
        if (duration_ <= 0.0f || length() <= 0.0f) return {.position = points_.back(), .arrived = true};
        if (gone >= duration_) {
            if (!loops_) return {.position = points_.back(), .arrived = true};
            gone = std::fmod(gone, static_cast<double>(duration_));
        }
        const float along = static_cast<float>(gone / duration_) * length();
        // The part it is on: the first that ends beyond, so never an empty one.
        const auto beyond = std::upper_bound(reach_.begin() + 1, reach_.end() - 1, along);
        const size_t part = static_cast<size_t>(beyond - reach_.begin()) - 1;
        const float partLen = reach_[part + 1] - reach_[part];
        const float t = partLen > 0.0f ? std::clamp((along - reach_[part]) / partLen, 0.0f, 1.0f) : 1.0f;
        if (!curve_) {
            return {.position = glm::mix(points_[part], points_[part + 1], t),
                    .heading = points_[part + 1] - points_[part]};
        }
        const Controls c = controls(part);
        return {.position = onCurve(c, t), .heading = alongCurve(c, t)};
    }

private:
    struct Controls { glm::vec3 p0, p1, p2, p3; };

    [[nodiscard]] Controls controls(size_t part) const {
        const size_t last = points_.size() - 1;
        const glm::vec3 after = part + 2 <= last ? points_[part + 2]
                              : loops_ && last > 0 ? points_[1] : points_[last];
        const glm::vec3 ahead = part > 0 ? points_[part - 1]
                              : loops_ && last > 0 ? points_[last - 1] : before_;
        return {ahead, points_[part], points_[part + 1], after};
    }
    [[nodiscard]] static glm::vec3 onCurve(const Controls& c, float t) {
        return 0.5f * (2.0f * c.p1 + (c.p2 - c.p0) * t + (2.0f * c.p0 - 5.0f * c.p1 + 4.0f * c.p2 - c.p3) * (t * t) +
                       (3.0f * c.p1 - c.p0 - 3.0f * c.p2 + c.p3) * (t * t * t));
    }
    [[nodiscard]] static glm::vec3 alongCurve(const Controls& c, float t) {
        return 0.5f * ((c.p2 - c.p0) + 2.0f * (2.0f * c.p0 - 5.0f * c.p1 + 4.0f * c.p2 - c.p3) * t +
                       3.0f * (3.0f * c.p1 - c.p0 - 3.0f * c.p2 + c.p3) * (t * t));
    }
    [[nodiscard]] float partLength(size_t part) const {
        if (!curve_) return glm::distance(points_[part], points_[part + 1]);
        // In three steps, as the server measures it: the times follow from it.
        constexpr int kSteps = 3;
        const Controls c = controls(part);
        float sum = 0.0f;
        glm::vec3 from = c.p1;
        for (int i = 1; i <= kSteps; ++i) {
            const glm::vec3 to = onCurve(c, static_cast<float>(i) / kSteps);
            sum += glm::distance(from, to);
            from = to;
        }
        return sum;
    }

    std::vector<glm::vec3> points_;
    std::vector<float> reach_;  // the way to each point
    glm::vec3 before_;
    double startedAt_;
    float duration_;
    bool curve_;
    bool loops_;
};

/// How a player goes on from the last its client said: straight ahead, or
/// round while it turns, at the speed it had. Its client says it again every
/// half second and at every change, so between two of them this is where it is.
struct UnitCourse {
    /// Longer than two of its messages apart. Unheard of for more, it stands.
    static constexpr double kLongest = 1.2;

    glm::vec3 position{0.0f};
    float yaw = 0.0f;           // canonical
    float ahead = 0.0f;         // yards a second, backwards below zero
    float left = 0.0f;
    float up = 0.0f;
    float turning = 0.0f;       // radians a second, to the left
    double at = 0.0;            // when it was there, on pathClock

    struct Place { glm::vec3 position{0.0f}; float yaw = 0.0f; };

    [[nodiscard]] bool goes() const { return ahead != 0.0f || left != 0.0f || up != 0.0f; }
    [[nodiscard]] double endsAt() const { return at + kLongest; }
    [[nodiscard]] Place where(double now) const {
        const float t = static_cast<float>(std::clamp(now - at, 0.0, kLongest));
        // Canonical yaw runs clockwise on x and y: ahead is (cos, -sin).
        const float sin0 = std::sin(yaw), cos0 = std::cos(yaw);
        const float yawNow = yaw + turning * t;
        glm::vec2 forward(cos0 * t, -sin0 * t);   // ahead, summed over the way
        if (std::abs(turning) > 1e-3f) {
            forward = {(std::sin(yawNow) - sin0) / turning, (std::cos(yawNow) - cos0) / turning};
        }
        const glm::vec2 sideways(forward.y, -forward.x);  // a quarter turn on
        const glm::vec2 way = forward * ahead + sideways * left;
        return {.position = position + glm::vec3(way, up * t), .yaw = yawNow};
    }
};

/// How a unit stands on a path and at its end.
struct PathFacing {
    enum class On { Heading, Backwards, Fixed };
    enum class End { AsItCame, Angle, Target };
    On on = On::Heading;
    End end = End::AsItCame;
    float angle = 0.0f;       // canonical yaw
    uint64_t target = 0;
};

}  // namespace wowee::game
