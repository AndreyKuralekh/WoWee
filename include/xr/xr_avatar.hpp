#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>

namespace wowee::xr {

// All translations here are close to the avatar, in yards on world axes.
// Keep the hand/socket chain local even when the world origin is kilometres away.
inline glm::mat4 avatarAttachment(const glm::mat3& character, const glm::mat4& bone,
                                   glm::vec3 socket, const glm::mat4& orientation, float push) {
    glm::mat4 item = glm::mat4(character) * bone *
                     glm::translate(glm::mat4(1),socket) * orientation;
    const glm::vec2 radial(item[3]);
    const float radius = glm::length(radial);
    if (push > .001f && radius > .001f)
        item[3] += glm::vec4(radial * (push/radius),0,0);
    return item;
}

struct AvatarError {
    double world = -1, local = -1;
};

// CPU estimates at the same skinned point for the two shader paths. Reference:
// evaluate the small translations and the eye rotation in double precision.
inline AvatarError avatarError(const glm::mat4& projection, const glm::mat4& view,
                               const glm::mat4& model, glm::vec3 origin, glm::vec3 eye,
                               glm::vec3 point, glm::vec2 extent) {
    const auto refEye = glm::dmat3(view) * (glm::dmat3(model)*glm::dvec3(point) +
                         glm::dvec3(origin) - glm::dvec3(eye));
    const auto ref = glm::dmat4(projection)*glm::dvec4(refEye,1);
    if (!(ref.w > .1 && std::abs(ref.x) < ref.w && std::abs(ref.y) < ref.w)) return {};
    const auto world = (projection*view)*(model*glm::vec4(point,1));
    const auto local = projection * glm::vec4(glm::mat3(view) *
                       (glm::mat3(model)*point + (origin-eye)),1);
    const auto pixels = [&](glm::vec4 clip) {
        return glm::length(glm::dvec2(extent)*.5*(glm::dvec2(clip)/double(clip.w)-glm::dvec2(ref)/ref.w));
    };
    return {pixels(world),pixels(local)};
}

} // namespace wowee::xr
