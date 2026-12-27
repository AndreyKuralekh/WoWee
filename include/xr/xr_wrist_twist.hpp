#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>

namespace wowee::xr {

// The last eight mat4 slots of the 240-slot palette are unused on this rig.
// These are draw data only. Never publish them as attachment transforms.
constexpr int kTwistFirst = 232;
struct TwistPalette {
    glm::mat4 params{0.0f};
    glm::mat4 base[3]{};
};
static_assert(sizeof(TwistPalette) == 4 * 16 * sizeof(float));

struct TwistHistory {
    double time = -1.0;
    float angle = 0;
};

struct TwistBones {
    int upper, fore, hand, half, end;
};
constexpr TwistBones kTwistBones[] = {{42, 50, 56, 57, 58}, {43, 52, 62, 60, 61}};

// Signed axial part of a rotation. Undefined when the swing is a half turn.
inline bool axialRoll(const glm::mat3& m, glm::vec3 axis, float& roll) {
    const float c = m[0][0] + m[1][1] + m[2][2] - glm::dot(axis, m * axis);
    const float s = glm::dot(axis, glm::vec3(m[1][2] - m[2][1], m[2][0] - m[0][2], m[0][1] - m[1][0]));
    if (!(c*c + s*s > 1e-8f) || !std::isfinite(c) || !std::isfinite(s)) return false;
    roll = std::atan2(s, c);
    return true;
}

// Map both endpoints exactly. Fingers and attachments receive a rigid
// transform. Only the forearm may scale along its length, about the elbow.
struct DisplayArm {
    glm::mat4 fore{1}, hand{1};
    bool fit(glm::vec3 elbow, glm::vec3 wrist, glm::vec3 shift, const glm::mat3& turn,
             TwistPalette& palette) {
        const auto a = wrist - elbow, b = a + shift;
        const float length = glm::length(a), next = glm::length(b);
        if (!(length > .001f && next > .7f * length && next < 1.3f * length)) return false;
        const auto u = a / length, v = b / next;
        const auto axis = glm::cross(u,v);
        const float sine = glm::length(axis);
        const float cosine = glm::dot(u,v);
        if (!(cosine > 0)) return false;
        const glm::mat3 swing = sine > 1e-7f ?
            glm::mat3(glm::rotate(glm::mat4(1), std::atan2(sine,cosine), axis/sine)) : glm::mat3(1);
        fore = glm::mat4(swing * (glm::mat3(1) + (next/length - 1) * glm::outerProduct(u,u)));
        fore[3] = glm::vec4(elbow - glm::mat3(fore)*elbow,1);
        hand = glm::mat4(turn);
        hand[3] = glm::vec4(wrist + shift - turn*wrist,1);
        if (palette.params[0].w) {
            float roll = 0;
            if (!axialRoll(turn * glm::transpose(swing),v,roll)) return false;
            for (auto& base : palette.base) base = fore * base;
            palette.params[2].w += roll;
            palette.params[3] = glm::vec4(v,0);
        }
        return true;
    }
};

// Reference the forearm to the posed upper arm. F * axial(F^-1 U) is U
// swung onto F's long axis, without the animation's unstable forearm roll.
inline bool makeTwistPalette(TwistPalette& out, TwistHistory& history, double now,
                             TwistBones ids, glm::vec3 restElbow, glm::vec3 restWrist,
                             glm::vec3 elbow, float stretch, const glm::mat3& upper,
                             const glm::mat3& fore, const glm::mat3& hand,
                             const glm::mat4* skin, const glm::mat4* local) {
    out.params = glm::mat4(0.0f);
    auto fail = [&] { history = {}; return false; };
    const float length = glm::length(restWrist - restElbow);
    if (!(length > 1e-4f && stretch > 0 && stretch <= 1.501f)) return fail();
    const glm::vec3 axis = (restWrist - restElbow) / length;
    const glm::vec3 direction = glm::normalize(fore * axis);
    float offset, angle;
    if (!axialRoll(glm::transpose(fore) * upper, axis, offset)) return fail();
    const glm::mat3 ref = fore * glm::mat3(glm::rotate(glm::mat4(1), offset, axis));
    if (!axialRoll(glm::transpose(ref) * hand, axis, angle)) return fail();
    constexpr float tau = 6.28318530718f;
    if (history.time >= 0 && now >= history.time && now - history.time < .25)
        angle += tau * std::round((history.angle - angle) / tau);

    const int bones[] = {ids.fore, ids.half, ids.end};
    for (int j = 0; j < 3; ++j) {
        const int i = bones[j];
        float existing = 0;
        if (j && !axialRoll(glm::mat3(local[i]), axis, existing)) return fail();
        glm::mat3 adjust(glm::rotate(glm::mat4(1), offset - existing, direction));
        // IK already lengthens the forearm, but leaves its helpers unstretched.
        if (j) adjust *= glm::mat3(1) + (stretch - 1) * glm::outerProduct(direction, direction);
        glm::mat4 base(adjust * glm::mat3(skin[i]));
        base[3] = glm::vec4(elbow + adjust * (glm::vec3(skin[i][3]) - elbow), 1);
        out.base[j] = base;
    }
    const glm::vec3 gradient = axis / (.96f * length);
    out.params[0] = glm::vec4(ids.fore, ids.half, ids.end, 1);
    out.params[1] = glm::vec4(gradient, -glm::dot(gradient, restElbow));
    out.params[2] = glm::vec4(elbow, angle);
    out.params[3] = glm::vec4(direction, 0);
    history = {now, angle};
    return true;
}

} // namespace wowee::xr
