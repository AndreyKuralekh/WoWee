#pragma once

#include <algorithm>
#include <string_view>

namespace wowee::rendering {

// Independent of material opacity (stealth, ghost form). Copying the clock
// lets equipment attached after spawn join the fade at exactly the same phase.
class SpawnFade {
    float elapsed_ = 0;
    float duration_ = 0;
public:
    void start(float seconds) {
        elapsed_ = 0;
        duration_ = std::max(0.0f, seconds);
    }
    bool active() const { return elapsed_ < duration_; }
    void advance(float dt) {
        if (active() && dt > 0) elapsed_ = std::min(duration_, elapsed_ + dt);
    }
    float alpha(float target = 1.0f) const {
        if (!active()) return target;
        const float t = elapsed_ / duration_;
        return target * (t * t * (3.0f - 2.0f * t));
    }
};

inline bool isSignModel(std::string_view path) {
    // Post and pointers can be separate server objects, in different folders.
    const auto matches = [](std::string_view part, std::string_view lowercase) {
        return std::equal(part.begin(), part.end(), lowercase.begin(), lowercase.end(),
            [](char c, char expected) {
                return c == expected || (c >= 'A' && c <= 'Z' && c - 'A' + 'a' == expected);
            });
    };
    while (!path.empty()) {
        const auto end = path.find_first_of("/\\");
        if (end == path.npos || end + 1 >= path.size()) return false;
        const auto folder = path.substr(0, end);
        if (matches(folder, "signs") || matches(folder, "signposts")) return true;
        path.remove_prefix(end + 1);
    }
    return false;
}

} // namespace wowee::rendering
