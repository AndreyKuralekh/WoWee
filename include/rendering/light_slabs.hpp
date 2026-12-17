#pragma once

#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace wowee::rendering {

// Each coordinate selects one of 32 slabs per axis. Intersecting the
// three bitsets gives a conservative list of light AABBs for a fragment.
// The outer slabs extend to infinity: no distance cutoff at the grid edge.
struct alignas(16) LightSlabs {
    glm::vec4 originStep{}; // xyz origin, w inverse width (0 disables)
    glm::uvec4 bits[48]{};  // two adjacent 64-bit masks per std140 slot

    static int slab(float value) {
        return static_cast<int>(std::clamp(value, 0.0f, 31.0f));
    }

    void build(const glm::vec3& eye, const glm::vec4* lights, uint32_t count) {
        originStep = glm::vec4(0);
        for (int a = 0; a < 3; ++a) if (!std::isfinite(eye[a])) return;
        constexpr float step = 0.125f;
        originStep = glm::vec4(glm::floor(eye * step) / step, step);
        for (auto& pair : bits) pair = glm::uvec4(0);
        for (uint32_t i = 0; i < std::min(count, 64u); ++i) {
            // Negative radii mark room lights. Keep original indices and
            // include boundary points despite CPU / GPU roundoff.
            for (int c = 0; c < 4; ++c) {
                if (!std::isfinite(lights[i][c])) { originStep.w = 0; return; }
            }
            const float radius = std::abs(lights[i].w) + 0.05f;
            for (int axis = 0; axis < 3; ++axis) {
                const float p = lights[i][axis] - originStep[axis];
                const int first = slab((p - radius) * step + 16.f);
                const int last = slab((p + radius) * step + 16.f);
                for (int j = first; j <= last; ++j)
                    bits[axis * 16 + j / 2][2 * (j & 1) + (i >> 5)] |= 1u << (i & 31);
            }
        }
    }
};
static_assert(sizeof(LightSlabs) == 49 * 16);

} // namespace wowee::rendering
