#version 450

layout(push_constant) uniform Cuff { mat4 mvp; vec4 levels; } cuff;
layout(location=0) in vec3 n;
layout(location=1) flat in vec4 paint;
layout(location=2) in float u;
layout(location=0) out vec4 color;

// Belt plaques in millimetres. Rounded strokes stay legible in both eyes.
float stroke(vec2 p, vec2 a, vec2 b) {
    vec2 v=b-a;
    return length(p-a-v*clamp(dot(p-a,v)/dot(v,v),0.,1.));
}
float digits(vec2 p, int value) {
    const int mask[10]=int[](63,6,91,79,102,109,125,7,127,111);
    bool overflow=value>999;
    value=clamp(value,0,999);
    int count=value<10 ? 1 : value<100 ? 2 : 3;
    p.x+=5.7*float(count-1);
    int idx=clamp(int(floor(p.x/11.4+.5)),0,count-1);
    int place=count-1-idx;
    int bits=mask[(value/(place==2 ? 100 : place==1 ? 10 : 1))%10];
    p.x-=11.4*idx;
    float d=99.;
    for (int i=0;i<3;++i) {
        float y=6.*(1-i);
        if ((bits & (i==0 ? 1 : i==1 ? 64 : 8))!=0)
            d=min(d,stroke(p,vec2(-3,y),vec2(3,y)));
    }
    for (int i=0;i<4;++i) {
        float x=i<2 ? 3.5 : -3.5;
        float y=(i==0 || i==3) ? 1. : -1.;
        if ((bits & (i<2 ? 2<<i : 16<<(i-2)))!=0)
            d=min(d,stroke(p,vec2(x,.6*y),vec2(x,5.4*y)));
    }
    if (overflow && idx==2) d=min(d,min(stroke(p,vec2(7,0),vec2(12,0)),stroke(p,vec2(9.5,-2.5),vec2(9.5,2.5))));
    return d;
}
vec3 plaque(vec2 p) {
    int count=int(cuff.levels.x), seconds=int(cuff.levels.y);
    vec2 q=abs(p);
    float rim=max(max(q.x-33.,q.y-23.),(q.x+q.y-49.)*.707);
    float aa=clamp(length(fwidth(p))*.32,.18,1.3);
    if (rim>0.) discard;
    vec3 tint=cuff.levels.z<.5 ? vec3(.16,.6,1.) : vec3(1.,.21,.14);
    vec3 base=vec3(.009,.008,.013)+tint*(.04+.03*p.y/23.);
    base=mix(base,vec3(.64,.36,.105),1.-smoothstep(.45-aa,.45+aa,abs(rim+1.6)));
    base+=tint*.24*(1.-smoothstep(.2,1.1,abs(p.y)))*(1.-smoothstep(17.,26.,q.x));
    // Gold studs identify the live inventory belt, including when ready.
    if (cuff.levels.w>1.5)
        base=mix(base,vec3(1.,.68,.16),1.-smoothstep(3.-aa,3.+aa,abs(q.x-26.)+q.y));
    vec2 a=p-vec2(5,10.);
    float mark=min(stroke(a,vec2(-26,-2.8),vec2(-20,2.8)),stroke(a,vec2(-26,2.8),vec2(-20,-2.8)));
    float top=count<0 ? stroke(a,vec2(-11,0),vec2(2,0)) : min(mark,digits(a,count));
    base=mix(base,count<=0 ? vec3(.56,.51,.46) : mix(tint,vec3(1.),.62),1.-smoothstep(1.22-aa,1.22+aa,top));
    vec2 b=p-vec2(0,-10.);
    float d;
    vec3 ink;
    if (seconds<0) {
        float body=max(abs(b.x)-5.8,abs(b.y+2.5)-3.5);
        float loop=abs(length(vec2(b.x,max(0.,b.y-2.)))-3.5);
        d=min(max(body,2.5-length(b+vec2(0,2.5))),max(loop,-b.y));
        ink=vec3(1.,.54,.10);
    } else if (count<=0) {
        d=stroke(b,vec2(-6,0),vec2(6,0));
        ink=vec3(.3,.25,.21);
    } else if (seconds>0) {
        vec2 c=b+vec2(18,0);
        float clock=min(abs(length(c)-5.6),min(stroke(c,vec2(0),vec2(0,3.5)),stroke(c,vec2(0),vec2(2,-1.5))));
        d=min(clock,digits(b-vec2(5,0),seconds));
        ink=vec3(1.,.63,.15);
    } else {
        d=min(stroke(b,vec2(-7,0),vec2(-2,-4)),stroke(b,vec2(-2,-4),vec2(7,5)));
        ink=vec3(.32,.95,.55);
    }
    return mix(base,ink,1.-smoothstep(1.25-aa,1.25+aa,d));
}

void main() {
    if (cuff.levels.w>0.5) {
        color=vec4(plaque(n.xy*vec2(33.,23.)),1.);
        return;
    }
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
