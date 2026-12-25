#version 450 core

// ===========================================================================
// GPU particle framework fragment stage.
//
// Forward-lit (sun + ambient + nearest point lights) emissive billboard with
// soft-particle alpha fade against the scene depth. Blended into the lit HDR
// (RGBA16F) lighting target by ParticlePass.
//
// The input interface block (VS_OUT) is the SAME block written by both
// magical_particles.vert (live vert->frag link) and magical_particles.geom
// (inventory vert->geom->frag link), so the fragment stage links in both.
// ===========================================================================

layout (location = 0) out vec4 FragColor;
layout (location = 1) out vec2 gMotionVector;

#ifdef LUMIN_DIAG_IDS
layout (location = 6) out uvec4 gDiagnosticIds;
uniform uvec4 u_diagnosticIds;
#endif

in VS_OUT {
    vec2  texCoord;
    vec4  color;
    flat float atlasLayer;
    flat uint ambientMote;
    float distanceToCamera;
    float viewDepth;
    vec3  worldPos;
    flat float streakAspect;
    flat float particleSize;
    flat float particleAngle;
    vec4  currClip;
    vec4  prevClip;
    flat uint hasMotion;
} fs_in;

uniform float u_time;
uniform vec3  u_cameraPos;
uniform vec2  u_screenSize;
uniform float u_nearPlane;
uniform float u_farPlane;

// Forward lighting.
uniform vec3  u_sunDirection;  // light travel direction
uniform vec3  u_sunColor;
uniform float u_sunIntensity;
uniform vec3  u_ambientColor;
// Nonzero when the batch is alpha-blended, zero when it is additive.
uniform int   u_alphaBlendBatch;

struct PointLight {
    vec3  position;
    vec3  color;
    float radius;
    float intensity;
};
uniform int        u_pointLightCount;
uniform PointLight u_pointLights[4];

// Scene depth for soft-particle fade.
uniform sampler2D u_sceneDepth;

// Dust reads the same shadow cascades and surface inputs as deferred lighting.
// Never sample the colour attachment we are blending into.
layout (binding = 1) uniform sampler2DArray u_shadowCascades;
layout (binding = 2) uniform sampler2D u_dustNormal;
layout (binding = 3) uniform sampler2D u_dustAlbedo;
uniform mat4 u_lightSpaceMatrices[4];
uniform vec4 u_cascadeSplits;
uniform mat4 u_dustClipToWorld;
uniform mat4 u_view;

// One nearest comparison per end of the shaft. Outside the available shadow
// data there is no evidence for direct sun, so withhold the effect.
bool dustSunlit(vec3 position, float viewDepth, float bias) {
    int layer = int(viewDepth > u_cascadeSplits.x) + int(viewDepth > u_cascadeSplits.y)
              + int(viewDepth > u_cascadeSplits.z);
    vec4 light = u_lightSpaceMatrices[layer] * vec4(position, 1.0);
    if (light.w <= 0.0 || viewDepth > u_cascadeSplits.w) return false;
    vec3 p = light.xyz / light.w * 0.5 + 0.5;
    if (any(lessThan(p, vec3(0.0))) || any(greaterThanEqual(p, vec3(1.0)))) return false;
    return p.z - bias <= textureLod(u_shadowCascades, vec3(p.xy, layer), 0.0).r;
}

float dustShaft(vec2 screenUV, float depth, float viewDepth) {
    float sun = clamp(dot(u_sunColor, vec3(0.2126, 0.7152, 0.0722)) * u_sunIntensity, 0.0, 1.0);
    // Twilight can still have nonzero sun colour after the key switches to the moon.
    if (u_sunDirection.y >= 0.0 || sun <= 0.0 ||
        !dustSunlit(fs_in.worldPos, fs_in.viewDepth, 0.0)) return 0.0;

    // Decode the view-space octahedral normal, including the lower hemisphere.
    vec2 e = textureLod(u_dustNormal, screenUV, 0.0).xy * 2.0 - 1.0;
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * (step(0.0, n.xy) * 2.0 - 1.0);
    float facing = dot(normalize(n), mat3(u_view) * -normalize(u_sunDirection));
    if (facing <= 0.0) return 0.0;
    vec4 ground = u_dustClipToWorld * vec4(screenUV * 2.0 - 1.0, depth, 1.0);
    float bias = max(0.005 * (1.0 - facing), 0.001); // lighting_pass receiver bias
    if (ground.w <= 0.0 || !dustSunlit(ground.xyz / ground.w, viewDepth, bias)) return 0.0;
    return sun * smoothstep(0.0, 0.25, facing);
}

// Linearize a hardware depth-buffer sample to view-space depth (positive).
float linearize_depth(float d) {
    return (u_nearPlane * u_farPlane) /
           (u_nearPlane + d * (u_farPlane - u_nearPlane));
}

// Radial soft sprite mask (round flakes / magical sparkles).
float sprite_mask(vec2 uv) {
    float dist = length(uv - vec2(0.5));
    return 1.0 - smoothstep(0.25, 0.5, dist);
}

// streak (rain) mask. The quad was elongated along
// its local Y in the vertex stage; uv.x is the ACROSS axis (thin) and uv.y the
// ALONG axis (the streak length). A near-vertical bright filament with a soft
// cross-falloff + rounded ends so rain reads as a light translucent STREAK, not a
// dot. A faint bright head (leading end) gives the streak a directional read.
float streak_mask(vec2 uv) {
    float across = abs(uv.x - 0.5) * 2.0;            // 0 at the spine, 1 at edges
    float along  = uv.y;                              // 0..1 down the streak
    // Thin bright core across the width; soft edge so it is translucent, not hard.
    float width = 1.0 - smoothstep(0.18, 0.62, across);
    // Fade the two ends so the streak has rounded, tapered tips (no hard caps).
    float ends = smoothstep(0.0, 0.12, along) * (1.0 - smoothstep(0.86, 1.0, along));
    return width * ends;
}

void main() {
    vec2 uv = fs_in.texCoord;
    bool isStreak = fs_in.streakAspect > 1.5;
    bool isRain = abs(fs_in.atlasLayer - 1.0) < 0.25 || isStreak;
    bool isSnow = abs(fs_in.atlasLayer - 2.0) < 0.25;
    bool isAmbientMote = fs_in.ambientMote != 0u;
    // rain-impact FOAM is tagged with a dedicated atlas
    // layer sentinel (precip_splash.json atlas_layer = 4) so it renders as a clean
    // whitish foam burst rather than a scene-tinted emissive sprite. All other
    // round (non-streak) particles (e.g. magical sparkles) keep the emissive path.
    bool isFoam = (!isStreak) && (fs_in.atlasLayer > 3.5);
    float shape = isStreak ? streak_mask(uv): sprite_mask(uv);
    if (shape <= 0.0) {
        discard;
    }

    // --- Soft-particle fade: shrink alpha where the billboard nears opaque
    // geometry, reading the G-buffer depth. ---
    vec2 screenUV = gl_FragCoord.xy / u_screenSize;
    float sceneDepthRaw = texture(u_sceneDepth, screenUV).r;
    float sceneViewDepth = linearize_depth(sceneDepthRaw);
    float softFade = clamp((sceneViewDepth - fs_in.viewDepth) / 1.5, 0.0, 1.0);

    // --- Forward lighting (the billboard faces the camera; use the toward-sun
    // half-Lambert plus ambient and nearby point lights). ---
    vec3 normal = normalize(u_cameraPos - fs_in.worldPos);
    float ndl = max(dot(normal, -normalize(u_sunDirection)), 0.0);
    vec3 lit = u_ambientColor + u_sunColor * u_sunIntensity * (0.5 + 0.5 * ndl);

    for (int i = 0; i < u_pointLightCount; ++i) {
        vec3 toLight = u_pointLights[i].position - fs_in.worldPos;
        float d = length(toLight);
        float atten = clamp(1.0 - d / max(u_pointLights[i].radius, 0.001), 0.0, 1.0);
        atten *= atten;
        lit += u_pointLights[i].color * u_pointLights[i].intensity * atten;
    }

    vec4 finalColor = fs_in.color;
    if (isAmbientMote) {
        // Clear reversed-Z depth is sky. Hosts without cascade data retain
        // neutral scattering, with no tint or sparkle.
        float skyFade = sceneDepthRaw > 0.0 ? 1.0 : 0.0;
        float distanceFade = 1.0 - smoothstep(4.0, 24.0, fs_in.distanceToCamera);
        float scatter = clamp(dot(lit, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
        finalColor.a *= shape * softFade * skyFade * distanceFade * scatter;
        finalColor.rgb = vec3(0.0);
        if (u_cascadeSplits.w > 0.0 && finalColor.a >= 0.01) {
            // A faint radial core inside the original gain envelope. All lift
            // comes from the destination. Warm it by absorbing more blue than
            // green, weighted by surface reflectance to spare dark materials.
            float core = 1.0 - smoothstep(0.0, 0.25, length(uv - 0.5));
            finalColor.a *= dustShaft(screenUV, sceneDepthRaw, sceneViewDepth) * (0.55 + 0.15 * core);
            vec3 albedo = clamp(textureLod(u_dustAlbedo, screenUV, 0.0).rgb, 0.0, 0.5);
            finalColor.rgb = -albedo * (1.0 - clamp(fs_in.color.rgb, 0.0, 1.0));
        }
    } else if (isRain || isSnow) {
        // Precipitation scatters scene light; it is not a magical emitter.
        float illumination = clamp(dot(lit, vec3(0.2126, 0.7152, 0.0722)), 0.04, 1.0);
        finalColor.rgb = (isSnow ? fs_in.color.rgb : vec3(0.82, 0.90, 1.0)) * illumination;
        finalColor.a = clamp(fs_in.color.a, 0.0, 1.0) * shape * softFade;
    } else if (isFoam) {
        // SPLASH = subtle whitish foam burst, not coloured
        // dots. The impact spray previously ran through the emissive path
        // (scene-light tint + additive HDR glow core), which painted small COLOURED
        // speckle scattered around the ground line. Now the splash is a fixed pale
        // near-white foam with a soft round mask and a low alpha, with NO scene-light
        // colour and NO additive glow -- a faint white burst on impact, nothing more.
        const vec3 kFoamColor = vec3(0.92, 0.95, 1.0);   // pale near-white foam
        // Dimmed with the scene like rain, so a splash is not a light at night.
        finalColor.rgb = kFoamColor * clamp(dot(lit, vec3(0.2126, 0.7152, 0.0722)), 0.04, 1.0);
        finalColor.a = clamp(fs_in.color.a, 0.0, 1.0) * shape * 0.5 * softFade;
    } else {
        // Emissive core: the particle is its own light source, modulated by the
        // forward-lit term so it still reads the scene's mood. (Magical sparkles.)
        finalColor.rgb *= (0.6 + 0.4 * lit);
        finalColor.rgb += fs_in.color.rgb * shape * 0.5; // HDR glow core
        finalColor.a *= shape * softFade;
    }

    if (finalColor.a < 0.01) {
        discard;
    }

    // ParticlePass blends premultiplied colour over the scene by one minus
    // source alpha. Alpha-blended batches cover the scene by their alpha and
    // additive batches keep all of it. Dust writes only nonpositive RGB and
    // negative alpha, so no channel can exceed scene * (1 + coverage).
    finalColor.rgb *= finalColor.a;
    finalColor.a = isAmbientMote ? -finalColor.a : (u_alphaBlendBatch != 0 ? finalColor.a : 0.0);
    FragColor = finalColor;

    // Emit v1 render-pixel motion vectors (previous - current, top-left right/down, unjittered).
    vec2 motion = vec2(0.0);
    if (fs_in.hasMotion != 0u && fs_in.currClip.w > 1e-5 && fs_in.prevClip.w > 1e-5) {
        vec2 currNdc = fs_in.currClip.xy / fs_in.currClip.w;
        vec2 prevNdc = fs_in.prevClip.xy / fs_in.prevClip.w;
        motion = (prevNdc - currNdc) * u_screenSize * vec2(0.5, -0.5);
    }
    gMotionVector = motion;

#ifdef LUMIN_DIAG_IDS
    gDiagnosticIds = u_diagnosticIds;
#endif
}
