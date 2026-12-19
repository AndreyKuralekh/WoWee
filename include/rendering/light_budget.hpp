#pragma once

#include <algorithm>

namespace wowee::rendering {

// The shaders read a fixed number of point lights, the nearest ones. Cut hard
// at that number, a lamp went out at full strength when another came nearer,
// and flickered on and off when a head moved at the border. Its strength
// instead falls to nothing on the way to the distance of the first light left
// out. That distance changes smoothly as the camera moves, whichever light it
// belongs to, so this needs no timer and no memory of the frame before.

// Nothing further is gathered at all.
inline constexpr float kLocalLightReach = 300.0f;

// A light with its walls' light baked in is missed less than a street lamp:
// it counts as further off than it is.
inline constexpr float kBakedRoomRank = 2.0f;

// How much of a light is left at `rank` (its distance, weighted), when the
// first light left out stands at `cutoff`.
[[nodiscard]] inline float lightBudgetFade(float rank, float cutoff) {
    constexpr float kFullShare = 0.8f;
    const float from = cutoff * kFullShare;
    if (rank <= from) return 1.0f;
    if (rank >= cutoff) return 0.0f;
    const float t = (cutoff - rank) / (cutoff - from);
    return t * t * (3.0f - 2.0f * t);
}

} // namespace wowee::rendering
