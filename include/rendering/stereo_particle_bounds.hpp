#pragma once

#include <glm/glm.hpp>
#include <cmath>

namespace wowee::rendering {

// Point sprites in m2_particle.vert.glsl are clamped to a side of 1024 px.
// The distance from the centre to the edge, in NDC, is side / viewport.
// Keep that much extra on all four sides, plus two pixels for rounding.
// Use actual per-eye matrices: asymmetric frusta cannot be replaced with
// the centre view when a sprite can be visible in just one eye.
struct StereoParticleBounds {
    glm::mat4 clip[2];
    glm::vec2 limit;

    StereoParticleBounds(const glm::mat4& left, const glm::mat4& right,
                         unsigned width, unsigned height)
        : clip{left, right}, limit(1.0f + 1028.0f / float(width ? width : 1u),
                                   1.0f + 1028.0f / float(height ? height : 1u)) {}

    bool visible(const glm::vec3& position) const {
        const glm::vec4 point(position, 1.0f);
        for (const auto& matrix : clip) {
            const glm::vec4 p = matrix * point;
            // Leave near/far clipping to Vulkan. A small margin covers
            // roundoff between the combined and separate transformations.
            if (p.w < -0.05f) continue;
            if (p.w <= 0.05f) return true;
            if (std::abs(p.x) <= p.w * limit.x + 0.05f &&
                std::abs(p.y) <= p.w * limit.y + 0.05f) return true;
        }
        return false;
    }
};

struct ParticleRecordStats {
    unsigned considered = 0, rejected = 0, written = 0, runs = 0;
};

} // namespace wowee::rendering
