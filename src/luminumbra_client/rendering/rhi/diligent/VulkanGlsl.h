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
    Mat4
};

struct UniformField {
    std::string name;
    UniformType type;
    std::uint32_t offset = 0;
    std::uint32_t count = 0; // Zero for a value that is not an array.
};

struct SamplerField {
    std::string name;
    ViewDimension dimension;
    std::uint32_t binding = 0;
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

    const UniformField* uniform(std::string_view name) const;
    const SamplerField* sampler(std::string_view name) const;
};

// Both sources must have their includes expanded already. Changes made:
//  - loose uniforms of both stages share one block, with their default values kept;
//  - samplers, varyings and a lone fragment output get explicit numbers;
//  - the vertex stage flips Y, so texture rows and gl_FragCoord match OpenGL.
// Depth is left alone: the client already clips to zero-to-one on OpenGL.
// Anything else Vulkan would reject or treat differently is refused, with the
// reason in `error`. Nothing is guessed.
std::optional<VulkanProgram>
to_vulkan(std::string_view vertex, std::string_view fragment, std::string& error);

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
