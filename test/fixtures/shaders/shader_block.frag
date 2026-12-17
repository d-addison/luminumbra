#version 450 core
layout(location = 0) out uvec4 pixel;

#ifdef VULKAN
layout(std140, set = 1, binding = 0)
#else
layout(std140, binding = 2)
#endif
uniform Params {
    mat3 basis;
    bool enabled;
    float gain;
    float weights[2];
};

#ifdef VULKAN
layout(std430, set = 3, binding = 0)
#else
layout(std430, binding = 2)
#endif
readonly buffer Samples {
    mat2 transform;
    float values[4];
};

void main() {
    vec3 projected = basis * vec3(1, 2, 3);
    vec2 samplePair = transform * vec2(values[0] + values[1], values[2] + values[3]);
    pixel = uvec4(projected.x + samplePair.x, projected.y + samplePair.y,
                  projected.z + weights[0] + weights[1], enabled ? gain : 0.0);
}
