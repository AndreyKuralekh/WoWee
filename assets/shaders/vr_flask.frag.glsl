#version 450
layout(push_constant) uniform Flask { mat4 mvp; vec4 eyeGlow; } flask;
layout(location=0) in vec3 p;
layout(location=1) flat in vec3 n;
layout(location=2) flat in vec3 tint;
layout(location=3) flat in float part;
layout(location=0) out vec4 color;
void main() {
    vec3 v = normalize(flask.eyeGlow.xyz-p);
    vec3 normal = normalize(n);
    float facing = dot(normal,v);
    float rim = pow(1.0-clamp(facing,0.0,1.0), 3.0);
    vec3 light = normalize(vec3(-0.35,0.82,0.44));
    if (part < 0.5) {
        // A single front film. No screen-space refraction or back-face overdraw.
        if (facing <= 0.0) discard;
        vec3 ray = reflect(-v,normal);
        float band = smoothstep(.87,.99,abs(dot(ray,normalize(vec3(.27,.91,.31)))));
        float glint = pow(max(0.0,dot(ray,light)),20.0);
        float alpha = .095+.49*rim+.22*band+.43*glint;
        color = vec4(mix(tint,vec3(1),.65*band+glint*.3),min(.85,alpha));
    } else {
        float key = max(0.0,dot(normal,light));
        float pulse = flask.eyeGlow.w;
        float cap = step(1.5,part);
        float lift = smoothstep(-.045,.02,p.y);
        vec3 rgb = tint*(.41+.25*key+.26*lift+.36*cap+.60*pulse);
        rgb += vec3(.12*rim+.16*cap+.12*pulse);
        color = vec4(rgb,1);
    }
}
