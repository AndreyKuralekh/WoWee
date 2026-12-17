#version 450

// Lights the air in one cell of the fog volume. See volumetric_fog.hpp.
//
// Each invocation writes, for its cell, the light the air there scatters
// toward the camera per yard (rgb) and how much of the light passing through
// it the air takes out per yard (a). It samples one point inside the cell,
// moved each frame, and blends that with the same stretch of air last frame -
// so a shadow edge between two cells resolves over a few frames instead of
// stepping from one cell to the next.

layout(local_size_x = 4, local_size_y = 4, local_size_z = 4) in;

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
    vec4 playerPos;
    vec4 playerWake;
    vec4 localLightPosRadius[64];
    vec4 localLightColorIntensity[64];
    ivec4 localLightMeta;
    vec4 volumetricParams;  // x = on, y = near, z = 1 / ln(far / near), w = slices
    mat4 rtViewProj;
    vec4 rtCameraPos;
    vec4 rtParams;
    vec4 lightOriginStep;
    uvec4 lightSlabs[48];
};

#include "light_candidates.glsli"

layout(set = 1, binding = 0) uniform VolumeParams {
    vec4 rayOrigin;      // xyz = camera position
    vec4 rayCorner[4];   // rays one yard deep through uv (0,0), (1,0), (0,1), (1,1)
    mat4 prevViewProj;
    vec4 medium;         // x = density, y = layer base, z = 1 / layer height, w = floor
    vec4 lighting;       // x = sun scatter, y = local light scatter, z = ambient scatter,
                         // w = how much of the sun's goes forward, toward the sun
    vec4 drift;          // xyz = how far the mist has blown, w = noise amount
    vec4 jitter;         // xyz = sample point inside the cell, w = history weight
    ivec4 dims;
    vec4 haze;           // x = low-sun haze (0..), the broad warm glow toward the sun
    vec4 windowColor;    // rgb = glow of a lit pane, w = its strength; y of haze = how many panes
    vec4 windowPanes[32]; // xyz = world position, w = radius
    uvec4 roomHalo;       // xy = the room lights that glow in the air all the same, a bit each
} vol;

layout(set = 1, binding = 1) uniform sampler2D uShadowDepth;
layout(set = 1, binding = 2, rgba16f) uniform writeonly image3D uCellsOut;
layout(set = 1, binding = 3) uniform sampler3D uHistory;

// How far along the view slice coordinate s lies: 0 at the near edge, the
// slice count at the far one, spaced so each slice is a fixed fraction deeper
// than the one before.
float sliceDepth(float s) {
    return volumetricParams.y * exp(s / (volumetricParams.w * volumetricParams.z));
}

vec3 rayAt(vec2 uv) {
    vec3 top = mix(vol.rayCorner[0].xyz, vol.rayCorner[1].xyz, uv.x);
    vec3 bottom = mix(vol.rayCorner[2].xyz, vol.rayCorner[3].xyz, uv.x);
    return mix(top, bottom, uv.y);
}

float hash13(vec3 p) {
    p = fract(p * 0.1031);
    p += dot(p, p.zyx + 31.32);
    return fract((p.x + p.y) * p.z);
}

float valueNoise3D(vec3 x) {
    vec3 i = floor(x);
    vec3 f = fract(x);
    vec3 u = f * f * (3.0 - 2.0 * f);
    float n000 = hash13(i);
    float n100 = hash13(i + vec3(1.0, 0.0, 0.0));
    float n010 = hash13(i + vec3(0.0, 1.0, 0.0));
    float n110 = hash13(i + vec3(1.0, 1.0, 0.0));
    float n001 = hash13(i + vec3(0.0, 0.0, 1.0));
    float n101 = hash13(i + vec3(1.0, 0.0, 1.0));
    float n011 = hash13(i + vec3(0.0, 1.0, 1.0));
    float n111 = hash13(i + vec3(1.0, 1.0, 1.0));
    return mix(mix(mix(n000, n100, u.x), mix(n010, n110, u.x), u.y),
               mix(mix(n001, n101, u.x), mix(n011, n111, u.x), u.y), u.z);
}

// Extinction per yard. Densest at the layer's base - the ground the camera
// stands over - thinning with height to a floor that never quite clears, and
// broken into drifting banks forty yards or so across. Thinned to nothing
// over the back two thirds of the volume's depth: this is the near air, where
// shafts can be seen, and the zone's distance fog is the haze past it.
float airDensity(vec3 p, float depth) {
    float above = max(p.z - vol.medium.y, 0.0);
    float layer = mix(vol.medium.w, 1.0, exp(-above * vol.medium.z));
    vec3 q = (p + vol.drift.xyz) / 40.0;
    float n = valueNoise3D(q) * 0.65 + valueNoise3D(q * 2.6 + 11.7) * 0.35;
    float banks = mix(1.0, 2.0 * n, vol.drift.w);
    float far = sliceDepth(volumetricParams.w);
    float near = 1.0 - smoothstep(0.35 * far, far, depth);
    return vol.medium.x * layer * banks * near;
}

// Whether the sun reaches this point, off the same shadow map the surfaces
// use. One tap and no filter: the jitter and the history do the softening.
// Fades out toward the edge of the map rather than ending on a wall of lit
// air where its coverage stops.
float sunVisibility(vec3 p) {
    if (shadowParams.x < 0.5) return 1.0;
    vec4 ls = lightSpaceMatrix * vec4(p, 1.0);
    vec3 proj = ls.xyz / ls.w;
    vec2 uv = proj.xy * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0 || proj.z < 0.0 || proj.z > 1.0) {
        return 1.0;
    }
    float stored = textureLod(uShadowDepth, uv, 0.0).r;
    float lit = (proj.z - 0.0005 <= stored) ? 1.0 : 0.0;
    vec2 edge = abs(proj.xy);
    return mix(lit, 1.0, smoothstep(0.8, 1.0, max(edge.x, edge.y)));
}

// Henyey-Greenstein, scaled so scattering evenly in every direction is 1.
float phaseHG(float cosTheta, float g) {
    float g2 = g * g;
    return (1.0 - g2) / pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1e-4), 1.5);
}

vec3 fogLight(int i, vec3 p, vec3 toCamera) {
    vec3 toLight = localLightPosRadius[i].xyz - p;
    // Negative: a light standing in a room. Its glow stays in the room: the
    // volume knows no walls, and from the street it shone through the stone.
    // Except a transport's cabin lamps: their halo shows round the ship.
    bool keepsHalo = ((i < 32 ? vol.roomHalo.x >> i : vol.roomHalo.y >> (i - 32)) & 1u) != 0u;
    if (localLightPosRadius[i].w < 0.0 && vol.haze.z < 0.5 && !keepsHalo) return vec3(0.0);
    float radius = abs(localLightPosRadius[i].w);
    float distSq = dot(toLight, toLight);
    if (radius <= 0.0 || distSq >= radius * radius) return vec3(0.0);
    float dist = sqrt(distSq);
    float attenuation = 1.0 - dist / radius;
    // Mostly forward, as off mist: the air between the eye and a lamp
    // takes its light toward the eye, so the lamp stands in a halo when
    // looked at rather than in an even ball of lit air (g 0.5, half of
    // it: a lamp looked at is about three and a half times the even glow,
    // side on about two thirds - at g 0.6 and three quarters, eight times,
    // a street's lamps were blinding at night in a headset).
    vec3 fromLight = -toLight / max(dist, 1e-3);
    float lampPhase = mix(1.0, phaseHG(dot(fromLight, toCamera), 0.5), 0.5);
    return localLightColorIntensity[i].rgb *
             (localLightColorIntensity[i].w * attenuation * attenuation * lampPhase);
}

void main() {
    ivec3 cell = ivec3(gl_GlobalInvocationID);
    if (any(greaterThanEqual(cell, vol.dims.xyz))) return;

    vec3 at = vec3(cell) + vol.jitter.xyz;
    vec2 uv = at.xy / vec2(vol.dims.xy);
    float depth = sliceDepth(at.z);
    vec3 p = vol.rayOrigin.xyz + rayAt(uv) * depth;

    float density = airDensity(p, depth);

    // The light reaching this air. Where only the sky lights it, it takes the
    // zone's fog colour, at half: shade under trees is darker than the open
    // haze, and a shaft reads against the shade beside it. Sunlight comes on
    // top, and mostly forward, as it does off mist and dust: looking at the
    // sun the air takes nineteen times the light it would scattering evenly,
    // ten degrees off it twelve, thirty degrees off two and a half, and from
    // forty five degrees on about one or less. That is where shafts are seen
    // outdoors - toward a sun low enough to look at, through whatever stands
    // in front of it.
    //
    // At night the light is the moon's (lightDir.w is how far into the night):
    // the same forward glow round its disc, a good deal fainter and cold white
    // whatever blue the zone gives its night light.
    vec3 travel = normalize(lightDir.xyz);
    float sunUp = smoothstep(0.0, 0.08, -travel.z);
    vec3 toCamera = normalize(vol.rayOrigin.xyz - p);
    float phase = mix(1.0, phaseHG(dot(travel, toCamera), 0.75), vol.lighting.w);
    vec3 light = fogColor.rgb * vol.lighting.z;
    if (sunUp > 0.0) {
        float sunVis = sunVisibility(p);
        const float kMoonScatter = 0.35;
        float moonLuma = dot(lightColor.rgb, vec3(0.2126, 0.7152, 0.0722));
        vec3 beam = mix(lightColor.rgb, moonLuma * vec3(0.82, 0.88, 1.0) * kMoonScatter, lightDir.w);
        light += beam * (sunVis * phase * sunUp * vol.lighting.x);
        // The golden hour: a sun low over the horizon lights the whole half
        // of the sky round it through a warm haze, not only a blot at the
        // sun. A wide lobe (g 0.4: four times the even glow toward the sun,
        // one and a half at forty five degrees, two thirds side on), tinted
        // toward amber, so it reads as glowing air rather than a halo - and
        // stays soft in a headset, where the sharp lobe has been cut back.
        if (vol.haze.x > 0.0) {
            vec3 warm = lightColor.rgb * vec3(1.0, 0.78, 0.52);
            light += warm * (sunVis * phaseHG(dot(travel, toCamera), 0.4) * vol.haze.x * vol.lighting.x);
        }
    }

    // Torches, braziers and lava: the same set, falloff and intensity the
    // surfaces are lit by, so the halo is where the pool of light is.
    vec3 local = vec3(0.0);
    if (lightOriginStep.w > 0.0) {
        uvec2 mask = lightCandidates(p);
        while (mask.x != 0u || mask.y != 0u) {
            int i = nextLight(mask);
            local += fogLight(i, p, toCamera);
        }
    } else {
        for (int i = 0; i < min(localLightMeta.x, 64); ++i)
            local += fogLight(i, p, toCamera);
    }
    // Windows lit from inside at night: the same halo, softer, and in the
    // fog alone. lightDir.w is the night the window glass glows by.
    if (vol.haze.y > 0.5 && lightDir.w > 0.0) {
        vec3 panes = vec3(0.0);
        for (int i = 0; i < min(int(vol.haze.y), 32); ++i) {
            vec3 toPane = vol.windowPanes[i].xyz - p;
            float radius = vol.windowPanes[i].w;
            float distSq = dot(toPane, toPane);
            if (radius <= 0.0 || distSq >= radius * radius) continue;
            float dist = sqrt(distSq);
            float attenuation = 1.0 - dist / radius;
            // The nearest pane sets the glow, evenly in every direction: summed
            // and thrown forward, a row of windows seen along the wall added up
            // to a white blaze.
            panes = max(panes, vec3(attenuation * attenuation));
        }
        local += panes * vol.windowColor.rgb * (vol.windowColor.w * lightDir.w);
    }
    // In a headset (shadowParams.w) the air right round a lamp stops short of
    // white: in the thick mist of a terrace the sum along a ray blew a lamp
    // and the wall behind it out. Below the knee a halo is left as it is.
    if (shadowParams.w > 0.5) {
        const float kHaloKnee = 0.4;
        const float kHaloRange = 0.5;
        float peak = max(local.r, max(local.g, local.b));
        if (peak > kHaloKnee) {
            local *= (kHaloKnee + kHaloRange * (1.0 - exp(-(peak - kHaloKnee) / kHaloRange))) / peak;
        }
    }
    light += local * vol.lighting.y;

    vec4 result = vec4(light * density, density);

    // The same air last frame, found by projecting this point into last
    // frame's view. Anything that falls outside it is new to the view and
    // keeps this frame's sample alone.
    if (vol.jitter.w > 0.0) {
        vec4 prevClip = vol.prevViewProj * vec4(p, 1.0);
        if (prevClip.w > 1e-3) {
            vec3 prev = vec3(prevClip.xy / prevClip.w * 0.5 + 0.5,
                             log(max(prevClip.w, volumetricParams.y) / volumetricParams.y) *
                                 volumetricParams.z);
            if (all(greaterThanEqual(prev, vec3(0.0))) && all(lessThanEqual(prev, vec3(1.0)))) {
                result = mix(result, textureLod(uHistory, prev, 0.0), vol.jitter.w);
            }
        }
    }

    imageStore(uCellsOut, cell, result);
}
