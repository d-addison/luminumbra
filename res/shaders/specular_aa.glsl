// GGX uses alpha = perceptual roughness squared. Add slope variance to
// alpha squared, then convert back for storage in the roughness channel.
// Two sources feed the variance. The screen-space kernel weights the
// normal's change across the pixel by 0.3, as in Kaplanyan and Hoffman's
// filtering with Filament's default variance of 0.15. Toksvig's estimate
// 2 (1 - L) / L uses the length L of a mip-filtered tangent-space texel, and
// shortening within 8-bit quantization of unit texels adds nothing. The sum is
// capped at Filament's default threshold of 0.2.
// Evaluate derivatives across the complete quad, before any per-pixel gate.
float filteredRoughness(float roughness, vec3 n, float texelLength, bool mapped) {
    vec3 dx = dFdx(n), dy = dFdy(n);
    float kernel = 0.3 * (dot(dx, dx) + dot(dy, dy));
    float shortening = 2.0 * (1.0 - texelLength) / max(texelLength, 0.25);
    float variance = clamp(kernel + max(shortening - 0.012, 0.0), 0.0, 0.2);
    if (!mapped || variance <= 0.0) return roughness;
    float alpha = roughness * roughness;
    return sqrt(sqrt(min(alpha * alpha + variance, 1.0)));
}
