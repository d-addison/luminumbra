#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {

// Shared by pass declarations, linked programs and compiled shader reflection.
// Preserve the sampled scalar type, shape and comparison semantics independently
// of the native API's type codes.
enum class SamplerType {
    Unknown,
    Sampler1D,
    Sampler2D,
    Sampler3D,
    SamplerCube,
    Sampler1DShadow,
    Sampler2DShadow,
    Sampler1DArray,
    Sampler2DArray,
    Sampler1DArrayShadow,
    Sampler2DArrayShadow,
    Sampler2DMultisample,
    Sampler2DMultisampleArray,
    SamplerCubeShadow,
    SamplerBuffer,
    Sampler2DRect,
    Sampler2DRectShadow,
    SamplerCubeArray,
    SamplerCubeArrayShadow,
    ISampler1D,
    ISampler2D,
    ISampler3D,
    ISamplerCube,
    ISampler1DArray,
    ISampler2DArray,
    ISampler2DMultisample,
    ISampler2DMultisampleArray,
    ISamplerBuffer,
    ISampler2DRect,
    ISamplerCubeArray,
    USampler1D,
    USampler2D,
    USampler3D,
    USamplerCube,
    USampler1DArray,
    USampler2DArray,
    USampler2DMultisample,
    USampler2DMultisampleArray,
    USamplerBuffer,
    USampler2DRect,
    USamplerCubeArray,
};

struct ReflectedSampler {
    std::string name;
    SamplerType type = SamplerType::Unknown;
    int unit = 0; // Explicit binding, or the post-link default.
};

struct ReflectedBlock {
    std::string name;
    int binding = 0;
};

struct ReflectedOutput {
    std::string name;
    int location = -1;
};

struct ReflectedLayout {
    std::vector<ReflectedSampler> samplers;
    std::vector<ReflectedBlock> uniform_blocks;
    std::vector<ReflectedBlock> storage_blocks;
    std::vector<ReflectedOutput> outputs;

    const ReflectedSampler* find_sampler(std::string_view name) const;
    const ReflectedBlock* find_uniform_block(std::string_view name) const;
    const ReflectedBlock* find_storage_block(std::string_view name) const;
};

// Forward GL queries until every caller holds an RHI program.
ReflectedLayout ReflectProgramLayout(unsigned int program);

struct ExpectedSampler {
    ExpectedSampler() = default;
    ExpectedSampler(std::string sampler_name, SamplerType sampler_type, int binding)
        : name(std::move(sampler_name))
        , type(sampler_type)
        , unit(binding) {}
    // Bridge pass declarations that still use native sampler constants.
    ExpectedSampler(std::string sampler_name, std::uint32_t native_type, int binding);

    std::string name; // sampler the pass binds into
    SamplerType type = SamplerType::Unknown;
    int unit = -1; // <0 => don't check the unit; >=0 => require reflected unit == this
};

struct ExpectedBlock {
    std::string name;
    int binding = -1; // <0 => don't check; >=0 => require reflected binding == this
};

struct ExpectedLayout {
    std::string pass_name; // for diagnostics ("lighting", "skybox",...)
    std::vector<ExpectedSampler> samplers;
    std::vector<ExpectedBlock> uniform_blocks;
    std::vector<ExpectedBlock> storage_blocks;
};

struct ValidationResult {
    bool ok = true;           // false only on a HARD mismatch (type / binding-point)
    bool had_warning = false; // a soft issue (an expected sampler the linker stripped)
    std::string diagnostic;   // human-readable; empty when fully clean
};

// Validate a pass's expected layout against the reflected layout.
//
// Hard failure (ok=false): an expected sampler/block is PRESENT in the program but
//   has the wrong type or a wrong binding/unit. This is the "renders garbage"
//   class and the load-time tripwire   targets.
// Soft warning (had_warning=true, ok stays true): an expected sampler is ABSENT.
//   The GL linker strips declared-but-unused uniforms, so absence alone is not
//   proof of a real bug -- we surface it but do not fail the program.
ValidationResult ValidateReflectedLayout(const ReflectedLayout& reflected,
                                         const ExpectedLayout& expected);

} // namespace Luminumbra::Rendering
