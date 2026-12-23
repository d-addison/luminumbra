// GGX uses alpha = perceptual roughness squared. Add slope variance to
// alpha squared, then convert back for storage in the roughness channel.
// Two sources feed the variance. The screen-space kernel weights the
// normal's change across the pixel by twice the screen-space variance, as in
// Kaplanyan and Hoffman's filtering. Toksvig's estimate 2 (1 - L) / L uses the
// length L of a mip-filtered tangent-space texel, and shortening within 8-bit
// quantization of unit texels adds nothing. The threshold caps the sum, so it
// is also the most the filter widens a glossy surface to suppress fireflies.
// Both are graphics settings. The defaults are Filament's, a variance of 0.15
// and a threshold of 0.2, and the renderer sets them on every draw.
// Evaluate derivatives across the complete quad, before any per-pixel gate.
uniform float u_specularAaVariance = 0.15;
uniform float u_specularAaThreshold = 0.2;
float filteredRoughness(float roughness, vec3 n, float texelLength, bool mapped) {
    vec3 dx = dFdx(n), dy = dFdy(n);
    float kernel = 2.0 * u_specularAaVariance * (dot(dx, dx) + dot(dy, dy));
    float shortening = 2.0 * (1.0 - texelLength) / max(texelLength, 0.25);
    // After remapping UNORM8 to [-1, 1], rounding can shorten a unit
    // normal by at most sqrt(3) / 255. Use the same units as the estimate.
    const float lengthError = sqrt(3.0) / 255.0;
    const float quantization = 2.0 * lengthError / (1.0 - lengthError);
    float variance = clamp(kernel + max(shortening - quantization, 0.0), 0.0,
                           u_specularAaThreshold);
    if (!mapped || variance <= 0.0) return roughness;
    float alpha = roughness * roughness;
    return sqrt(sqrt(min(alpha * alpha + variance, 1.0)));
}
