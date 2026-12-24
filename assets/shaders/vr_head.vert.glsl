#version 450

// The sheet fixed to the head: triangles already in clip space, each corner
// with its colour and, for a picture with a texture, its place there.

layout(location = 0) in vec2 inPosition;
layout(location = 1) in vec4 inColour;
layout(location = 2) in vec2 inUv;

layout(location = 0) out vec4 vColour;
layout(location = 1) out vec2 vUv;

void main() {
    vColour = inColour;
    vUv = inUv;
    gl_Position = vec4(inPosition, 0.0, 1.0);
}
