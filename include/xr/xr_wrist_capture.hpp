#pragma once

#include <glm/glm.hpp>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace wowee::pipeline { struct M2Model; }

namespace wowee::xr {

// Diagnostic only. The renderer clears armReach every frame, so track actual
// source changes at the input site, independently of the IK result.
void wristCaptureInput(int side, bool tracked, bool fake, bool controller);

// Tag wrist rows with the predicted display time, return microseconds from
// the first in-world pose, or a negative value before recording starts.
int64_t wristCaptureFrame(int64_t displayTime);

struct WristSample {
    int side, upper, fore, hand;
    float stretch;
    glm::vec3 shoulder, elbow, wrist, target;
    glm::mat3 foreTurn, handTurn, targetTurn;
    const pipeline::M2Model& model;
    const std::unordered_set<uint16_t>& geosets;
    const std::vector<int>& descendants;
    const std::vector<glm::mat4>& skin;
    const std::vector<glm::mat4>& locals;
    glm::vec3 baseShoulder, collarVector;
    int clavicle;
};

void captureWristPose(const WristSample& sample);

} // namespace wowee::xr
