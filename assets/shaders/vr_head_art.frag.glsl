#version 450

layout(location = 0) in vec4 vColour;
layout(location = 1) in vec2 vUv;

layout(set = 0, binding = 0) uniform sampler2D uArt;

layout(location = 0) out vec4 outColour;

void main() {
    outColour = vColour * texture(uArt, vUv);
}
