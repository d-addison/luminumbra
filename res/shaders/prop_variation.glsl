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
