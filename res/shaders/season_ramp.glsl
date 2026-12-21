// Use the unmoving root of the instance. Eight-metre stands share a date
// across cover, mesh LODs and billboards, independent of camera and wind.
uniform float u_seasonPhase;
float standSeason(vec2 root) {
    uvec2 cell = uvec2(ivec2(floor(root / 8.0)));
    uint h = cell.x * 0x9e3779b9u + cell.y * 0x85ebca6bu;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    float variance = float(h >> 16u) / 65535.0;
    // Clock zero is summer. Keys start in spring. Advance or delay by
    // up to a quarter of the interval between consecutive keys.
    return 4.0 * fract(u_seasonPhase + 0.25 + (variance - 0.5) * 0.125);
}

vec3 seasonTint(mat4 keys, vec2 root) {
    float date = standSeason(root);
    int start = int(date) & 3;
    return mix(keys[start].rgb, keys[(start + 1) & 3].rgb, fract(date));
}
