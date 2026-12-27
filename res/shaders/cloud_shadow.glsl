// World-space lower corner and reciprocal span of the wind-advected sheet.
layout(binding = 15) uniform sampler2D u_cloudField;
uniform vec3 u_cloudFieldMap = vec3(0.0);
uniform int u_cloudShadowEnabled = 0;
uniform float u_cloudPlaneHeight = 900.0;
uniform float u_cloudShadowStrength = 0.0;
uniform vec3 u_cloudSunDir = vec3(0.0, -1.0, 0.0);

float cloudCoverageAt(vec2 worldXZ) {
    if (u_cloudFieldMap.z <= 0.0) return 0.0;
    vec2 uv = (worldXZ - u_cloudFieldMap.xy) * u_cloudFieldMap.z;
    vec2 edge = min(uv, 1.0 - uv);
    float fade = smoothstep(0.0, 0.025, min(edge.x, edge.y));
    return fade * textureLod(u_cloudField, uv, 0.0).r;
}

float cloudShadow(vec3 worldPos) {
    if (u_cloudShadowEnabled == 0 || u_cloudShadowStrength <= 0.0) return 0.0;
    vec3 toSun = -u_cloudSunDir;
    float dh = u_cloudPlaneHeight - worldPos.y;
    if (toSun.y < 0.05 || dh <= 0.0) return 0.0;
    vec2 hitXZ = worldPos.xz + toSun.xz * (dh / toSun.y);
    return clamp(cloudCoverageAt(hitXZ) * u_cloudShadowStrength, 0.0, 1.0);
}
