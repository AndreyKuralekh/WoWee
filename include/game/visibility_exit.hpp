#pragma once

namespace wowee::game {

// Only ordinary distance streaming is eligible for a visual transition.
// Explicit destruction, phase changes at close range and large jumps must
// remove the model immediately, even when delivered in the same update.
enum class VisibilityExit { Immediate, Distant };

inline VisibilityExit rangeExit(float dx, float dy, float dz) {
    const float d2 = dx * dx + dy * dy + dz * dz;
    return d2 >= 80.0f * 80.0f && d2 <= 180.0f * 180.0f
        ? VisibilityExit::Distant : VisibilityExit::Immediate;
}

} // namespace wowee::game
