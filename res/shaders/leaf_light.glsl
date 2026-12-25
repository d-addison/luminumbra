// A leaf that passes light packs the subsurface finish of static_asset.frag under its own kind
// (10). lighting_pass.frag shades it as diffuse light from the far side, and lets snow settle. The near mesh and the far
// picture share this packing, so both change at the same share.
void writeLeafLight(vec3 tint, float share, inout vec4 normalMaterial, inout vec4 authored) {
    if (share < 0.5 / 31.0) return; // The scalar has five bits: less would round to none.
    uvec4 layer = uvec4(clamp(vec4(tint, share), 0.0, 1.0) * 31.0 + 0.5);
    const uint reflectance = 6u; // F0 of 0.04 in tenths, over 15 steps.
    uint bits = layer.r | (layer.g << 5) | (layer.b << 10) | (layer.a << 15) | (reflectance << 20);
    normalMaterial.ba = vec2((bits >> 8) & 255u, bits >> 16) / 255.0;
    authored.a = 3072.0 + float((bits & 255u) * 2u);
}
