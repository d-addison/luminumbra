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
