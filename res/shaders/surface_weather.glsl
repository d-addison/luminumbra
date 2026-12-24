// Linear surface response, applied once before lighting. Unbound programs
// (including the standalone preview) have zero history and no regional grid.
uniform vec4 u_surfaceHistory; // film, pore water, dry exposure, damp age
uniform vec3 u_surfaceGrid;    // first sample XZ, inverse spacing
uniform mat4 u_surfaceFilm, u_surfacePores, u_surfaceDust, u_surfaceMoss;
uniform vec4 u_surfaceRoof;    // first sample XZ, inverse spacing, enabled
uniform mat4 u_surfaceHeights;
uniform mat4 u_surfaceCatchment; // change in water and snow relative to open ground
uniform vec4 u_surfaceResponse; // retention, darkening, roughness delta, drying rate
uniform mat4 u_surfaceGround;   // rock, soil, grass, sand
uniform int u_retentionMask;
uniform float u_surfaceCold = 0.0; // 0 thawed, 1 freezing

float surfaceSample(mat4 field, vec2 cell) {
    vec2 p = clamp(cell, 0.0, 3.0);
    ivec2 a = min(ivec2(p), ivec2(2));
    vec2 t = p - vec2(a);
    vec4 row = mix(field[a.y], field[a.y + 1], t.y);
    return mix(row[a.x], row[a.x + 1], t.x);
}

float surfaceCoverage(vec2 cell) {
    vec2 edge = min(cell, vec2(3.0) - cell);
    return smoothstep(-1.0, 0.0, min(edge.x, edge.y));
}

// X is sky access through solid roofs. Y is collection near the ground:
// negative adjustments under crowns, positive adjustments in depressions.
vec2 surfacePrecipitation(vec3 position) {
    if (u_surfaceRoof.w <= 0.0) return vec2(1.0);
    vec2 cell = (position.xz - u_surfaceRoof.xy) * u_surfaceRoof.z;
    float coverage = surfaceCoverage(cell);
    float overhead = surfaceSample(u_surfaceHeights, cell) - position.y;
    float sky = 1.0 - coverage * smoothstep(0.4, 1.5, overhead);
    float ground = 1.0 - smoothstep(0.5, 2.5, -overhead);
    float collection = surfaceSample(u_surfaceCatchment, cell) * coverage * ground;
    return vec2(sky, 1.0 + collection);
}

float surfaceSky(vec3 position) {
    return surfacePrecipitation(position).x;
}

float localSnowCover(float cover, vec3 position, float up) {
    vec2 exposure = surfacePrecipitation(position);
    return clamp(cover * exposure.y, 0.0, 1.0) * exposure.x * clamp(up, 0.0, 1.0);
}

// Film, pore water, dust and damp age here, before roofs and collection.
vec4 surfaceHistoryAt(vec3 position) {
    vec4 history = u_surfaceHistory;
    if (u_surfaceGrid.z > 0.0) {
        vec2 cell = (position.xz - u_surfaceGrid.xy) * u_surfaceGrid.z;
        vec4 local = vec4(surfaceSample(u_surfaceFilm, cell), surfaceSample(u_surfacePores, cell),
                          surfaceSample(u_surfaceDust, cell), surfaceSample(u_surfaceMoss, cell));
        history = mix(history, local, surfaceCoverage(cell));
    }
    return history;
}

// Pore water freezes to frost and a standing film to ice, only under open sky.
// Same masks as SurfaceStateModel::Freeze. Snow settles on top afterwards.
void applyFrozenWater(inout vec4 material, inout float metallic, vec3 position, float up) {
    if (u_surfaceCold <= 0.0 || up <= 0.0) return;
    vec2 water = surfaceHistoryAt(position).xy;
    vec2 exposure = surfacePrecipitation(position);
    vec2 frozen = clamp(water * exposure.y, 0.0, 1.0) * exposure.x * min(up, 1.0) * u_surfaceCold;
    float ice = frozen.x * min(up, 1.0);
    material.rgb = mix(material.rgb, material.rgb * 0.55 + vec3(0.16, 0.20, 0.24), 0.7 * ice);
    material.a = mix(material.a, 0.12, ice);
    float frost = 0.6 * frozen.y * (1.0 - ice);
    material.rgb = mix(material.rgb, vec3(0.78, 0.83, 0.90), frost);
    material.a = mix(material.a, 0.78, frost);
    metallic *= 1.0 - max(0.7 * ice, frost);
}

void applySurfaceWeather(inout vec4 material, vec3 position, float up, float ao,
                         vec4 response, float mask, bool terrain) {
    vec4 history = surfaceHistoryAt(position);
    if (all(equal(history, vec4(0.0))) || up < -0.25) return;

    vec2 exposure = surfacePrecipitation(position);
    float sky = exposure.x;
    history.xy = min(history.xy * exposure.y, vec2(1.0));
    float exposed = sky * clamp(ao, 0.0, 1.0);
    float top = clamp(up, 0.0, 1.0);
    float facing = smoothstep(-0.25, 0.0, up);
    float catchment = facing * mix(0.18, 1.0, top) * sky * mix(0.35, 1.0, exposed);

    // The dry material may already be smoother than a water film.
    if (response.w <= 0.0) response = vec4(0.5, 0.30, -0.18, 0.004);
    float retention = clamp(response.x * mask, 0.0, 1.0);
    float residual = max(history.y - history.x, 0.0);
    float stored = history.x + residual / max(1.0, response.w / 0.004);
    float wet = catchment * mix(0.45 * history.x, stored, retention);
    material.rgb *= 1.0 - wet * clamp(response.y, 0.0, 0.45);
    material.a -= min(max(material.a - 0.08, 0.0), clamp(-response.z, 0.0, 0.30) * wet);

    // Pooling depends on slope before detail mapping. The dielectric BRDF
    // then supplies the specular lobe without a second screen-space glint.
    if (terrain) {
        float pool = smoothstep(0.96, 0.995, top) * smoothstep(0.72, 0.98, history.x * exposed);
        material.a = mix(material.a, min(material.a, 0.08), pool);
    }

    float dust = 0.12 * history.z * exposed * top * top * (1.0 - max(history.x, history.y));
    float moss = 0.18 * history.w * history.y * facing * (1.0 - exposed) * retention;
    material.rgb = mix(material.rgb, vec3(0.46, 0.36, 0.23), dust);
    material.rgb = mix(material.rgb, vec3(0.075, 0.16, 0.045), moss);
}
