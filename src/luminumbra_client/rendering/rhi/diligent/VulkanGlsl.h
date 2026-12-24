#pragma once

#include "../../RenderResourceHandles.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Rewrites a linked pair of the engine's OpenGL shaders so Vulkan accepts them.
// The files on disk stay the only source, and OpenGL keeps compiling them as they
// are. Contains no Diligent type and compiles nothing.
namespace Luminumbra::Rendering::Rhi::DiligentBackend {

enum class UniformType {
    Float,
    Int,
    Uint,
    Bool,
    Vec2,
    Vec3,
    Vec4,
    IVec2,
    IVec3,
    IVec4,
    UVec2,
    UVec3,
    UVec4,
    Mat3,
    Mat4
};

// A member of a structure is named as OpenGL names it: u_lights[2].color.
struct UniformField {
    std::string name;
    UniformType type;
    std::uint32_t offset = 0;
    std::uint32_t count = 0;  // Zero for a value that is not an array.
    std::uint32_t stride = 0; // Bytes between array elements.
};

struct SamplerField {
    std::string name;
    ViewDimension dimension;
    std::uint32_t binding = 0;
    bool integer = false;
    std::uint32_t gl_unit = 0; // Where OpenGL looks for the texture at first.
};

// OpenGL numbers buffers and images separately, so the numbers of two kinds may
// be equal. Vulkan has one number space. Each entry keeps both.
struct BufferField {
    std::string name; // The block name.
    std::uint32_t gl_binding = 0;
    std::uint32_t binding = 0;
    bool uniform = false;
    bool read_only = false;
};
struct ImageField {
    std::string name;
    ViewDimension dimension;
    std::uint32_t gl_binding = 0;
    std::uint32_t binding = 0;
};

// A vertex attribute the program declares.
struct VertexInput {
    std::string name;
    std::string type;
    std::uint32_t location = 0;
    std::uint32_t slots = 1; // A matrix or an array takes several locations in a row.
};

struct VulkanProgram {
    // Name of the std140 block that holds what OpenGL sets as loose uniforms. A
    // stage that uses none does not declare it.
    static constexpr const char* block_name = "LuminUniforms";
    static constexpr std::uint32_t block_binding = 0;

    std::string vertex;
    std::string fragment;
    std::vector<UniformField> uniforms;
    std::vector<std::byte> defaults; // Whole block, with the declared defaults.
    std::vector<SamplerField> samplers;
    std::vector<BufferField> buffers;
    std::vector<ImageField> images;
    std::vector<VertexInput> inputs;
    std::string compute; // Only for a compute program, which has no other stage.
    // Vulkan counts instances from the first instance of the draw, OpenGL from
    // zero. The two agree only while the first instance is zero.
    bool counts_instances = false;

    const UniformField* uniform(std::string_view name) const;
    const SamplerField* sampler(std::string_view name) const;
    // Accepts an element too, such as u_samples[3]. The result starts there.
    std::optional<UniformField> locate(std::string_view name) const;
};

// Both sources must have their includes expanded already. Changes made:
//  - loose uniforms of both stages share one block, with their default values kept;
//  - samplers, buffers, images, varyings and a lone fragment output get explicit
//    numbers, and structures used by a uniform move in front of the block;
//  - #ifdef and #ifndef on names the source defines itself are resolved first;
//  - the vertex stage flips Y, so texture rows and gl_FragCoord match OpenGL;
//  - points are one pixel wide, as they are without GL_PROGRAM_POINT_SIZE.
// Depth is left alone: the client already clips to zero-to-one on OpenGL.
// Anything else Vulkan would reject or treat differently is refused, with the
// reason in `error`. Nothing is guessed.
std::optional<VulkanProgram>
to_vulkan(std::string_view vertex, std::string_view fragment, std::string& error);

// The same for a compute shader. The result has only its compute text.
std::optional<VulkanProgram> to_vulkan_compute(std::string_view source, std::string& error);

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
