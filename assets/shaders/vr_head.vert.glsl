#version 450

// The sheet fixed to the head: triangles already in clip space, each corner
// with its colour.

layout(location = 0) in vec2 inPosition;
layout(location = 1) in vec4 inColour;

layout(location = 0) out vec4 vColour;

void main() {
    vColour = inColour;
    gl_Position = vec4(inPosition, 0.0, 1.0);
}
