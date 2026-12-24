// Linear paint shift. The other two channels control dirt and exposed edges.
void tintProp(vec3 variation, inout vec3 albedo) {
    if (variation.x != 0.0)
        albedo *= vec3(1.0 + variation.x, 1.0, 1.0 - variation.x);
}

// Meshes without a wear bake can still identify smooth bevels where the
// interpolated normal departs from the triangle plane. Keep flat faces intact.
float propBevel(vec3 dx, vec3 dy, vec3 normal) {
    vec3 face = cross(dx, dy);
    float area = length(face);
    if (area == 0.0) return 0.0;
    float alignment = abs(dot(face / area, normalize(normal)));
    return 1.0 - smoothstep(0.6, 1.0, alignment);
}

// Neutral secondary layer for surfaces without authored wear knobs.
void applyPropPatina(vec3 variation, float edgeMask, float dirtMask,
                     inout vec3 albedo, inout float roughness) {
    float edge = variation.z * edgeMask;
    float dirt = variation.y * dirtMask * (1.0 - edge);
    albedo = mix(albedo, vec3(0.9), edge);
    roughness = mix(roughness, 0.2, edge);
    albedo *= 1.0 - dirt * vec3(0.45, 0.55, 0.65);
    roughness = min(1.0, roughness + 0.3 * dirt);
}

// Story = age, neglect, burn. Marks = flood line, damage, flags (UNORM8)
// and the placement's world-space Y shared by every part.
vec3 propWear(vec3 variation, vec3 story) {
    if (story.x == 0.0 && story.y == 0.0) {
        return variation;
    }
    vec2 gains = vec2(0.25 * story.x + 0.75 * story.y, 0.8 * story.x + 0.2 * story.y);
    variation.yz = min(vec2(1.0), variation.yz + gains);
    return variation;
}

// UV stamps stay with the part. Damage precedes repairs, and accumulated
// surface deposits and weather are composited over both.
void propStamps(vec2 uv, vec3 story, vec4 marks, inout vec3 albedo, inout float roughness) {
    if (marks.y == 0.0 && story.z == 0.0) {
        return;
    }
    vec2 p = fract(uv) - 0.5;
    float crack = abs(p.x + 0.08 * abs(fract(p.y * 4.0) - 0.5) - 0.13 * p.y);
    float split = marks.y * (1.0 - smoothstep(0.015, 0.07, crack))
                * (1.0 - smoothstep(0.25, 0.45, abs(p.y)));
    float scorch = story.z * (1.0 - smoothstep(0.16, 0.45, length(p)));
    albedo *= (1.0 - 0.85 * split) * (1.0 - 0.9 * scorch);
    roughness = min(1.0, roughness + 0.1 * split + 0.3 * scorch);
    if ((int(round(marks.z * 255.0)) & 2) != 0) {
        float patchWeight = marks.y * (1.0 - smoothstep(0.1, 0.13, max(abs(p.x), abs(p.y))));
        albedo = mix(albedo, vec3(0.72, 0.62, 0.46), patchWeight);
        roughness = mix(roughness, 0.78, patchWeight);
    }
}

float surfaceSky(vec3 position);

void propDeposits(vec3 position, float up, float ao, float metallic, vec3 story, vec4 marks,
                  inout vec3 albedo, inout float roughness) {
    if (marks.x > 0.0) {
        // A horizontal high-water mark up to two metres above placement.
        float height = position.y - marks.w - 2.0 * marks.x;
        float stain = 1.0 - smoothstep(0.025, 0.11, abs(height));
        float silt = 1.0 - smoothstep(-0.1, 0.0, height);
        albedo *= 1.0 - 0.36 * stain - vec3(0.17, 0.23, 0.31) * silt;
        roughness = min(1.0, roughness + 0.24 * stain + 0.16 * silt);
    }
    if (story.x > 0.0 || story.y > 0.0) {
        float top = clamp(up, 0.0, 1.0);
        float exposed = surfaceSky(position) * clamp(ao, 0.0, 1.0) * top * top;
        float dust = exposed * (0.12 * story.x + 0.28 * story.y);
        float moss = exposed * (0.52 * story.x + 0.32 * story.y);
        float rust = metallic * (0.54 * story.x + 0.26 * story.y);
        albedo = mix(albedo, vec3(0.46, 0.36, 0.23), dust);
        albedo = mix(albedo, vec3(0.075, 0.16, 0.045), moss);
        albedo = mix(albedo, vec3(0.36, 0.095, 0.03), rust);
        roughness = min(1.0, roughness + 0.2 * dust + 0.28 * moss + 0.4 * rust);
    }
    if (story.z > 0.0) {
        albedo *= 1.0 - 0.48 * story.z;
        roughness = min(1.0, roughness + 0.24 * story.z);
    }
}

float propHash(vec3 p) {
    p = fract(p * 0.3183099 + 0.1);
    p *= 17.0;
    return fract(p.x * p.y * p.z * (p.x + p.y + p.z));
}

float propNoise(vec3 x) {
    vec3 cell = floor(x), f = fract(x);
    f = f * f * (3.0 - 2.0 * f);
    vec4 front = vec4(propHash(cell), propHash(cell + vec3(1, 0, 0)),
                      propHash(cell + vec3(0, 1, 0)), propHash(cell + vec3(1, 1, 0)));
    vec4 back = vec4(propHash(cell + vec3(0, 0, 1)), propHash(cell + vec3(1, 0, 1)),
                     propHash(cell + vec3(0, 1, 1)), propHash(cell + vec3(1, 1, 1)));
    vec4 layer = mix(front, back, f.z);
    return mix(mix(layer.x, layer.y, f.x), mix(layer.z, layer.w, f.x), f.y);
}

// Distance to the nearest crack between coal blocks, in cell units.
float propCrack(vec3 p) {
    vec3 cell = floor(p), f = fract(p);
    float nearest = 8.0, second = 8.0;
    for (int index = 0; index < 27; ++index) {
        vec3 offset = vec3(index % 3, (index / 3) % 3, index / 9) - 1.0;
        vec3 id = cell + offset;
        vec3 point = offset + vec3(propHash(id), propHash(id + 19.7), propHash(id + 41.3)) - f;
        float gap = dot(point, point);
        if (gap < nearest) {
            second = nearest;
            nearest = gap;
        } else {
            second = min(second, gap);
        }
    }
    return sqrt(second) - sqrt(nearest);
}

// Live fire = char fraction, ember glow. Char joins up from patches as the
// fraction rises: zero is untouched wood and one is fully charred. Embers
// glow in the cracks of the charred part only. Returns linear emission.
vec3 propFire(vec3 position, vec2 fire, inout vec3 albedo, inout float roughness,
              inout float metallic) {
    if (fire.x <= 0.0 && fire.y <= 0.0) {
        return vec3(0.0);
    }
    // Turn the lattice off the world axes so no edge follows a wall.
    vec3 p = mat3(0.80, 0.36, -0.48, -0.60, 0.48, -0.64, 0.0, 0.80, 0.60) * position;
    float broad = propNoise(p * 3.1);
    float field = 0.55 * broad + 0.30 * propNoise(p * 8.3) + 0.15 * propNoise(p * 23.0);
    float charred = smoothstep(-0.10, 0.10, fire.x * 1.20 - 0.10 - field);
    float scorched = smoothstep(-0.30, 0.10, fire.x * 1.40 - 0.10 - field);
    float gap = charred > 0.0 ? propCrack(p * 14.0 + 0.5 * broad) : 1.0;
    // Grey ash on the block faces keeps charred wood from reading as a hole.
    vec3 coal = mix(vec3(0.018, 0.016, 0.015), vec3(0.11, 0.105, 0.10),
                    0.6 * field * smoothstep(0.05, 0.35, gap));
    albedo = mix(albedo * mix(1.0, 0.45, scorched), coal, charred);
    roughness = mix(roughness, 0.95, charred);
    metallic *= 1.0 - charred;
    float pocket = smoothstep(0.75, 0.25, propNoise(p * 2.3 + 7.0) + 0.35 - 0.5 * fire.y);
    float heat = fire.y * charred * pocket * (0.04 + 0.96 * exp(-14.0 * gap));
    return 3.0 * heat * mix(vec3(1.0, 0.11, 0.012), vec3(1.0, 0.36, 0.07), heat);
}

// Mean ground colour (linear rgb) and height (a), one texel per metre, wrapping.
layout(binding = 14) uniform sampler2D u_groundPatch;
// Viewer XZ, fade radius, skirt height in metres. A zero skirt is off.
uniform vec4 u_groundContact = vec4(0.0);

// Soil climbs the foot of a grounded prop in a ragged skirt, so walls, rocks
// and ruins stand in the ground instead of on it. Matches Contact() in
// SurfaceStateModel.h. Returns the weight; the normal is in world space.
float propContact(vec3 position, float faceUp, inout vec3 albedo, inout float roughness,
                  inout float metallic, inout vec3 normal) {
    if (u_groundContact.w <= 0.0) return 0.0;
    float size = float(textureSize(u_groundPatch, 0).x);
    vec2 uv = position.xz / size;
    vec4 ground = textureLod(u_groundPatch, uv, 0.0);
    float height = position.y - ground.a;
    // Cellars and caves lie under the surface; its soil does not reach them.
    if (height >= u_groundContact.w || height <= -2.5) return 0.0;
    float cellar = smoothstep(-2.5, -1.5, height);
    float radial = 1.0 - smoothstep(0.75, 1.0,
                                    distance(position.xz, u_groundContact.xy) / u_groundContact.z);
    vec2 texel = vec2(1.0 / size, 0.0);
    vec3 up = normalize(vec3(
        textureLod(u_groundPatch, uv - texel.xy, 0.0).a - textureLod(u_groundPatch, uv + texel.xy, 0.0).a,
        2.0,
        textureLod(u_groundPatch, uv - texel.yx, 0.0).a - textureLod(u_groundPatch, uv + texel.yx, 0.0).a));
    float ragged = 0.65 * propNoise(position * 5.3) + 0.35 * propNoise(position * 17.0);
    float band = u_groundContact.w * mix(0.35, 1.0, smoothstep(0.2, 0.8, ragged));
    float skirt = smoothstep(0.0, 1.0, 1.0 - max(height, 0.0) / band) * up.y * cellar * radial;
    // Floors and steps are walked clean. Soil gathers against what stands up.
    skirt *= 1.0 - 0.85 * smoothstep(0.5, 0.9, faceUp);
    if (skirt <= 0.0) return 0.0;
    vec3 soil = ground.rgb * mix(0.72, 1.12, propNoise(position * 31.0));
    albedo = mix(albedo, soil, skirt);
    roughness = mix(roughness, 0.92, skirt);
    metallic *= 1.0 - skirt;
    normal = normalize(mix(normal, up, skirt * smoothstep(0.0, 1.0, dot(normal, up))));
    return skirt;
}
