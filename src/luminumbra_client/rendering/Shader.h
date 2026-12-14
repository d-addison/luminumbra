#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <glad/glad.h>
#include <glm/glm.hpp>
#include <string>
#include <string_view>
#include <unordered_map> // Added for the cache
#include <vector>

#include "AttributedGl.h"
#include "ShaderReflection.h" // reflect resource layout at load time

namespace Luminumbra::Rendering {

// Compute programs share the vertex+fragment program-binary cache (statistics, entry
// format, size budget). They are keyed by a stage marker plus the source text, so a compute
// program can never share an entry with a vertex+fragment program of the same text.
enum class ComputeProgramFailure {
    None,
    Compile,
    Link
};
struct ComputeProgramResult {
    AttributedGl::Program program{};
    ComputeProgramFailure failure = ComputeProgramFailure::None;
    // Driver info log of the failed stage, at most kComputeInfoLogBytes characters.
    std::string log;
};
inline constexpr std::size_t kComputeInfoLogBytes = 2047;
// Loads the linked binary from the cache when it is enabled and usable. A miss, a rejected
// binary or a disabled cache compiles and links from source and, when the cache is enabled,
// stores the binary. On failure `program` is 0 and `failure` and `log` describe the stage;
// the caller decides what to log. Must run on the GL context thread.
ComputeProgramResult CreateCachedComputeProgram(std::string_view compute_source);

class Shader {
public:
    Shader(const char* vertexPath,
           const char* fragmentPath,
           std::vector<std::string> feedback_varyings = {},
           std::vector<std::string> defines = {});
    ~Shader();

    void use() const;
    bool IsValid() const {
        return m_valid && m_id != 0;
    }
    GLuint Id() const {
        return m_id;
    }
    // Changes only after successful program adoption, including initial link.
    std::uint64_t ProgramGeneration() const {
        return m_program_generation;
    }
    const std::string& DebugName() const {
        return m_debug_name;
    }
    const std::string& Diagnostic() const {
        return m_diagnostic;
    }
    //  (live shader authoring): the stored source paths, exposed so the
    // auto-reload watcher can mtime-poll them. Empty for non-file-backed programs.
    const std::string& VertexPath() const {
        return m_vertex_path;
    }
    const std::string& FragmentPath() const {
        return m_fragment_path;
    }

    // ---: shader-resource reflection + layout validation --------
    // The resource layout introspected from the linked program (samplers / UBO /
    // SSBO / outputs). Empty until a successful link.
    const ReflectedLayout& Reflected() const {
        return m_reflected;
    }

    // Validate the bindings a PASS adopts (declared as an ExpectedLayout) against
    // the reflected layout. A hard mismatch (wrong sampler type, wrong binding
    // point) is logged at ERROR and returns false -- a load-time tripwire for the
    // "renders garbage" class. Absence-only (the linker stripped an unused
    // sampler) is logged at WARN and returns true. The expected layout is
    // remembered so a later hot-reload re-validates against it and
    // rolls back on mismatch.
    [[nodiscard]] bool ValidateLayout(const ExpectedLayout& expected);

    // Draw validation uses the same declaration as hot reload. The pass must
    // discard the program on a failed ValidateLayout call.
    const ExpectedLayout* DeclaredLayout() const {
        return m_has_expected ? &m_expected : nullptr;
    }

    //  hot-reload safety: recompile+relink from the stored source paths
    // into a SEPARATE program, reflect it, and (if an expected layout was
    // registered) re-validate. Only on full success is the new program swapped in
    // and the old one deleted; on ANY failure (IO / compile / link / reflected-
    // layout mismatch) the new program is discarded and the previous good program
    // is KEPT -- never adopt a broken program. Returns true iff a swap happened.
    bool Reload();

    void setBool(std::string_view name, bool value) const;
    void setInt(std::string_view name, int value) const;
    void setFloat(std::string_view name, float value) const;
    void setVec2(std::string_view name, const glm::vec2& value) const;
    void setVec2(std::string_view name, float x, float y) const;
    void setVec3(std::string_view name, const glm::vec3& value) const;
    void setVec3(std::string_view name, float x, float y, float z) const;
    void setVec4(std::string_view name, const glm::vec4& value) const;
    void setVec4(std::string_view name, float x, float y, float z, float w) const;
    void setMat2(std::string_view name, const glm::mat2& mat) const;
    void setMat3(std::string_view name, const glm::mat3& mat) const;
    void setMat4(std::string_view name, const glm::mat4& mat) const;

private:
    std::vector<std::string> m_feedback_varyings;
    std::vector<std::string> m_defines;
    std::uint64_t m_program_generation = 0;
    bool checkCompileErrors(GLuint shader, const std::string& type);
    GLint getUniformLocation(std::string_view name) const; // Helper to use the cache

    // Single compile+link path shared by the ctor and Reload. Reads the two
    // source files, compiles+links, and returns a NEW program name (0 on any
    // failure; m_diagnostic holds the reason). Does NOT touch m_id -- the caller
    // decides whether to adopt it, which is what makes rollback safe.
    AttributedGl::Program buildProgram(const char* vertexPath, const char* fragmentPath);

    AttributedGl::Program m_id{};
    bool m_valid = false;
    std::string m_debug_name;
    std::string m_diagnostic;
    struct UniformNameHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view name) const noexcept {
            return std::hash<std::string_view>{}(name);
        }
    };
    // Own keys across caller lifetimes; cache hits accept views without allocating.
    mutable std::unordered_map<std::string, GLint, UniformNameHash, std::equal_to<>>
        m_uniformLocationCache;

    // stored source paths (for Reload), the reflected resource
    // layout, and the optional pass-declared expectation re-checked on reload.
    std::string m_vertex_path;
    std::string m_fragment_path;
    ReflectedLayout m_reflected;
    ExpectedLayout m_expected;
    bool m_has_expected = false;
};

} // namespace Luminumbra::Rendering
