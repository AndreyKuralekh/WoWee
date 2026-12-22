#version 450
#extension GL_GOOGLE_include_directive : require

#define MAX_BONES 240u  // must match CharacterRenderer::MAX_BONES

// Shares ShadowPush with the other shadow passes: one combined matrix, and a
// sway slot a character has no use for.
layout(push_constant) uniform Push {
    mat4 lightSpaceModel;   // light-space * model, multiplied on the CPU
    vec4 sway;              // x enables the tracked avatar's wrist palette
} push;

layout(set = 1, binding = 0) readonly buffer BoneSSBO {
    mat4 bones[];
};

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec4 aBoneWeights;
layout(location = 2) in uvec4 aBoneIndices;
layout(location = 3) in vec2 aTexCoord;

layout(location = 0) out vec2 TexCoord;

#include "character_twist.glsli"

void main() {
    // Bone slots past the model's own count stay identity, so clamping keeps a
    // stray index harmless instead of reading past the buffer.
    uvec4 bi = min(aBoneIndices, uvec4(MAX_BONES - 1u));
    mat4 skinMat = bones[bi.x] * aBoneWeights.x
                 + bones[bi.y] * aBoneWeights.y
                 + bones[bi.z] * aBoneWeights.z
                 + bones[bi.w] * aBoneWeights.w;
    vec4 skinnedPos = skinMat * vec4(aPos, 1.0);
    if (push.sway.x > 0.5) {
        mat3 jac = mat3(skinMat);
        applyWristTwist(aPos, bi, aBoneWeights, skinnedPos.xyz, jac);
    }
    TexCoord = aTexCoord;
    gl_Position = push.lightSpaceModel * skinnedPos;
}
