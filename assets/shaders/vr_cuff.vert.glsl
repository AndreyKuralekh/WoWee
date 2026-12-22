#version 450

layout(location=0) in vec3 position;
layout(location=1) in vec3 normal;
layout(location=2) in vec4 pigment; // linear base colour, gauge id (0, 1, 2)
layout(location=3) in float progress;
layout(push_constant) uniform Cuff { mat4 mvp; vec4 levels; } cuff;
layout(location=0) out vec3 n;
layout(location=1) flat out vec4 paint;
layout(location=2) out float u;

void main() {
    gl_Position = cuff.mvp * vec4(position, 1.0);
    n = normal;
    paint = pigment;
    u = progress;
}
