#version 450

// Trial H: constant teal, same opaque depth and blend state as the cuff.
layout(location=0) out vec4 color;

void main() {
    color = vec4(0.06, 0.65, 0.58, 1.0);
}
