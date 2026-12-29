#version 450

layout(push_constant) uniform Cuff { mat4 mvp; vec4 levels; } cuff;
layout(location=0) in vec3 n;
layout(location=1) flat in vec4 paint;
layout(location=2) in float u;
layout(location=0) out vec4 color;

void main() {
    // A fixed, soft key in object space keeps the facets readable in the dark.
    vec3 normal = normalize(n);
    float key = max(dot(normal, normalize(vec3(-0.32, 0.79, -0.52))), 0.0);
    vec3 rgb = paint.rgb * (0.24 + 0.66 * key);
    if (paint.a > 0.5) {
        float level = paint.a < 1.5 ? cuff.levels.x : cuff.levels.y;
        float width = clamp(fwidth(u)*0.5, 0.001, 0.04);
        float lit = level <= 0.0 ? 0.0 : level >= 1.0 ? 1.0 :
                    1.0 - smoothstep(level-width, level+width, u);
        rgb = mix(vec3(0.014,0.019,0.030) + paint.rgb*0.038, rgb + paint.rgb*0.33, lit);
    }
    // Only the saturated liquid and its enamel marker catch the sip pulse.
    float liquid = smoothstep(0.08, 0.3, max(paint.r, paint.b) - 2.0 * paint.g);
    rgb += cuff.levels.z * liquid * (paint.rgb * 0.8 + 0.15);
    color = vec4(rgb, 1.0);
}
