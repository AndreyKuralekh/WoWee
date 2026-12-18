#version 450

layout(set = 0, binding = 0) uniform PerFrame {
    mat4 view;
    mat4 projection;
    mat4 lightSpaceMatrix;
    vec4 lightDir;
    vec4 lightColor;
    vec4 ambientColor;
    vec4 viewPos;
    vec4 fogColor;
    vec4 fogParams;
    vec4 shadowParams;
};

layout(push_constant) uniform Push {
    float particleSize;  // yards
    float streak;        // 1 = rain streak, 0 = round flake
    float renderHeight;  // pixels of the image drawn into
    float renderWidth;
    vec4 color;
    vec4 motion;         // xyz: wind and fall at the camera
} push;

layout(location = 0) in vec3 aPos;
layout(location = 0) out float vSize;
layout(location = 1) out vec2 vDir;

void main() {
    gl_Position = projection * view * vec4(aPos, 1.0);
    // The streak lies along the drop's motion as seen on screen: where it
    // is now and where it will be a moment later, in pixels.
    vec4 later = projection * view * vec4(aPos + push.motion.xyz * 0.02, 1.0);
    vec2 now2 = gl_Position.xy / max(gl_Position.w, 0.1);
    vec2 later2 = later.xy / max(later.w, 0.1);
    vec2 d = (later2 - now2) * vec2(push.renderWidth, push.renderHeight);
    vDir = dot(d, d) > 1e-6 ? normalize(d) : vec2(0.0, 1.0);
    // Yards to pixels at this distance: a near drop large, a far one small.
    float pixels = push.particleSize * abs(projection[1][1]) * 0.5 * push.renderHeight /
                   max(gl_Position.w, 0.1);
    vSize = clamp(pixels, 3.0, 96.0);
    gl_PointSize = vSize;
}
