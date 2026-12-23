// G-buffer v2 migration codec. See docs/hdr-post.md. The authored tag is
// exact in RGBA16F. Payload bytes travel separately, never as float bits.
struct SurfaceFinish {
    uint model;
    uint payload;
};

SurfaceFinish decodeFinish(float tag, vec4 customData) {
    uint model = uint(clamp(round(tag) - 1.0, 0.0, 15.0));
    if (tag < 0.5 || model > 6u) return SurfaceFinish(0u, 0u);
    return SurfaceFinish(model, packUnorm4x8(customData));
}

float authoredTag(SurfaceFinish finish) {
    return 1.0 + float(finish.model & 15u);
}

vec3 finishF0(SurfaceFinish finish, float metallic, vec3 albedo) {
    // Standard model uses zero for the historical dielectric reflectance.
    float overrideF0 = unpackUnorm4x8(finish.payload).r;
    float dielectric = finish.model == 0u && overrideF0 > 0.0 ? overrideF0 : 0.04;
    return mix(vec3(dielectric), albedo, metallic);
}
