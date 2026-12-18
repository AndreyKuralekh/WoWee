#version 450

layout(push_constant) uniform Push {
    float particleSize;
    float pad0;
    float pad1;
    float pad2;
    vec4 particleColor;
} push;

layout(location = 0) in float vSize;
layout(location = 1) in vec2 vDir;
layout(location = 0) out vec4 outColor;

void main() {
    vec2 p = gl_PointCoord - vec2(0.5);
    if (push.pad0 > 0.5) {
        // Rain: a streak through the middle of the sprite along the drop's
        // motion on screen, slanting with the wind, at least about a pixel
        // and a half wide however small the sprite is.
        float halfWidth = max(0.04, 0.75 / vSize);
        float across = abs(dot(p, vec2(-vDir.y, vDir.x))) / halfWidth;
        if (across > 1.0) discard;
        float along = smoothstep(0.5, 0.3, abs(dot(p, vDir)));
        outColor = vec4(push.particleColor.rgb, push.particleColor.a * (1.0 - across * across) * along);
        return;
    }
    float dist = length(p);
    if (dist > 0.5) discard;
    float alpha = push.particleColor.a * smoothstep(0.5, 0.2, dist);
    outColor = vec4(push.particleColor.rgb, alpha);
}
