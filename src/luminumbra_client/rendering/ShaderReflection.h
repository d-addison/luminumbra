#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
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

std::string SamplerName(SamplerType type);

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

// GL-free v1 vocabulary shared with tools/ci/shader_layout.schema.json.
// Types use GLSL spellings. A zero member count denotes a runtime storage tail.
// Policy and default bytes are authored by the manifest, never inferred from GL.
struct ShaderMember {
    std::string name;
    std::string type;
    int offset = 0;
    int count = 1;
    int array_stride = 0;
    int matrix_stride = 0;
    std::string major = "none";
    bool required = true;
    std::string reason{};
};

struct ShaderResource {
    std::string name;
    std::string kind;
    std::set<std::string> stages;
    int set = -1;
    int binding = -1;
    int gl_slot = -1;
    int count = 1;
    std::string access = "read";
    std::string scalar{};
    std::string dimension{};
    bool comparison = false;
    int block_size = 0;
    std::vector<ShaderMember> members{};
    std::vector<std::uint8_t> default_bytes{};
    bool required = true;
    std::string reason{};
};

struct ShaderStageIo {
    std::string name;
    std::string stage;
    std::string direction;
    int location = -1;
    std::string type;
    int count = 1;
    std::string interpolation = "smooth";
    bool required = true;
    std::string reason{};
};

struct ShaderLayoutV1 {
    std::string program;
    std::string variant;
    std::set<std::string> stages;
    std::vector<ShaderStageIo> io{};
    std::vector<ShaderResource> resources{};
};

struct ReflectedLayout {
    std::vector<ReflectedSampler> samplers;
    std::vector<ReflectedBlock> uniform_blocks;
    std::vector<ReflectedBlock> storage_blocks;
    std::vector<ReflectedOutput> outputs;
    std::optional<ShaderLayoutV1> abi{};
    // A linked GL program exposes endpoints and physical slots only. Compare the
    // logical bindings, interstage IO, access and defaults on the offline path.
    bool linked_gl = false;

    const ReflectedSampler* find_sampler(std::string_view name) const;
    const ReflectedBlock* find_uniform_block(std::string_view name) const;
    const ReflectedBlock* find_storage_block(std::string_view name) const;
};

struct ExpectedSampler {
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
    std::optional<ShaderLayoutV1> abi{}; // Opt in per program variant.
};

struct ValidationResult {
    bool ok = true;           // false on a hard mismatch
    bool had_warning = false; // a soft issue (an expected sampler the linker stripped)
    std::string diagnostic;   // human-readable; empty when fully clean
};

// Validate a pass's expected layout against the reflected layout.
//
// V1 requires exact agreement on every observable field. Only named declarations
// marked optional with a reason may be absent. Unmigrated layouts use the rules below.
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
