#version 450
layout(push_constant) uniform Flask { mat4 mvp; vec4 eyeGlow; } flask;
layout(location=0) in vec3 position;
layout(location=1) in vec3 normal;
layout(location=2) in vec4 pigment;
layout(location=3) in float kind;
layout(location=0) out vec3 p;
layout(location=1) flat out vec3 n;
layout(location=2) flat out vec3 tint;
layout(location=3) flat out float part;
void main() {
    gl_Position = flask.mvp * vec4(position,1);
    p = position;
    n = normal;
    tint = pigment.rgb;
    part = kind;
}
