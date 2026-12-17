#pragma once

#include <glm/glm.hpp>
#include <span>

namespace wowee::rendering {

// Keep the box tolerance identical to the floor query in findCameraGroup.
inline constexpr float enclosureSlack = 0.5f;
inline constexpr float enclosureLift = 0.3f;

struct EnclosureBox {
    glm::vec3 low, high;

    EnclosureBox(glm::vec3 minimum, glm::vec3 maximum)
        : low(minimum - enclosureSlack), high(maximum + enclosureSlack) {}

    bool contains(const glm::vec3& p) const {
        return !(p.x < low.x || p.x > high.x || p.y < low.y || p.y > high.y ||
                 p.z < low.z || p.z > high.z);
    }
};

enum class RoomVisibility { Hidden, Visible, CheckFloor };

// A model is visible if its origin is in any visible group OR the floor
// under its raised origin belongs to a visible group. Only the last case
// needs triangles. Raise in world space, including on rotated buildings.
inline RoomVisibility classifyRoom(std::span<const EnclosureBox> boxes,
                                   const glm::mat4& inverse, const glm::vec3& world) {
    const glm::vec3 origin(inverse * glm::vec4(world, 1.0f));
    for (const auto& box : boxes)
        if (box.contains(origin)) return RoomVisibility::Visible;
    const glm::vec3 raised(inverse * glm::vec4(world + glm::vec3(0, 0, enclosureLift), 1.0f));
    for (const auto& box : boxes)
        if (box.contains(raised)) return RoomVisibility::CheckFloor;
    return RoomVisibility::Hidden;
}

} // namespace wowee::rendering
