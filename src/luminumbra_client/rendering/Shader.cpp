#include "Shader.h"
#include "ProgramBinaryCache.h"
#include "ShaderSource.h"
#include "app/FrameAttribution.h"
#include "core/Log.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "passes/PassGlHelpers.h"
#include "rhi/gl/ProgramBinaryCache.h"
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <unordered_set>
#include <utility>

namespace Luminumbra::Rendering {
namespace {

bool LoadShaderSourceRecursive(const std::filesystem::path& path,
                               std::unordered_set<std::string>& include_stack,
                               std::string& output,
                               std::string& diagnostic) {
    const std::filesystem::path normalized =
        Filesystem::LexicallyNormalPath(Filesystem::AbsolutePath(path));
    const std::string key = Filesystem::GenericPathString(normalized);
    if (!include_stack.insert(key).second) {
        diagnostic = "cyclic shader include: " + key;
        return false;
    }

    Filesystem::ContentInput input(normalized, std::ios::binary);
    if (!input) {
        diagnostic = "cannot open shader source: " + key;
        include_stack.erase(key);
        return false;
    }

    std::string line;
    while (std::getline(input, line)) {
        const bool has_newline = !input.eof();
        std::string_view directive(line);
        if (has_newline && directive.ends_with('\r'))
            directive.remove_suffix(1);
        constexpr std::string_view prefix = "#include \"";
        const std::size_t begin = directive.find(prefix);
        if (begin == std::string::npos) {
            output.append(line);
            if (has_newline)
                output.push_back('\n');
            continue;
        }
        const std::size_t name_begin = begin + prefix.size();
        const std::size_t name_end = directive.find('"', name_begin);
        if (begin != 0 || name_end == std::string::npos || name_end + 1 != directive.size()) {
            diagnostic = "malformed shader include in " + key + ": " + line;
            include_stack.erase(key);
            return false;
        }
        const std::filesystem::path included =
            normalized.parent_path() / line.substr(name_begin, name_end - name_begin);
        if (!LoadShaderSourceRecursive(included, include_stack, output, diagnostic)) {
            include_stack.erase(key);
            return false;
        }
        if (has_newline && !output.ends_with('\n'))
            output += line.ends_with('\r') ? "\r\n" : "\n";
    }
    include_stack.erase(key);
    return true;
}

bool LoadShaderSource(const char* path, std::string& output, std::string& diagnostic) {
    std::unordered_set<std::string> include_stack;
    return LoadShaderSourceRecursive(path, include_stack, output, diagnostic);
}

} // namespace

void LogShaderCacheSummary() {
    static std::atomic_flag logged = ATOMIC_FLAG_INIT;
    if (!logged.test_and_set(std::memory_order_relaxed)) {
        LUMINUMBRA_CORE_INFO(
            "{}",
            ProgramBinaryCache::FormatSummaryLine(ProgramBinaryCache::Counters(),
                                                  ProgramBinaryCache::SessionAvailability()));
    }
}

Rhi::Program Shader::buildProgram(const char* vertexPath, const char* fragmentPath) {
    const Luminumbra::Client::Attribution::PhaseScope phase_scope(
        Luminumbra::Client::Attribution::Phase::ShaderLoad);
    std::string vertexCode, fragmentCode;
    if (!LoadShaderSource(vertexPath, vertexCode, m_diagnostic) ||
        !LoadShaderSource(fragmentPath, fragmentCode, m_diagnostic)) {
        LUMINUMBRA_CORE_ERROR(
            "SHADER IO ERROR ({} / {}): {}", vertexPath, fragmentPath, m_diagnostic);
        return {};
    }

    const bool zero_ids =
        std::find(m_defines.begin(), m_defines.end(), "LUMIN_DIAG_ZERO_IDS 1") != m_defines.end();
    // The same lexer and retained defines apply to initial link and every reload.
    for (auto* source : {&vertexCode, &fragmentCode}) {
        auto defines = m_defines;
        if (zero_ids && source == &fragmentCode) {
            defines.emplace_back("main lumin_diagnostic_original_main");
        }
        if (!InjectShaderDefines(*source, defines, m_diagnostic)) {
            LUMINUMBRA_CORE_ERROR(
                "SHADER SOURCE ERROR ({} / {}): {}", vertexPath, fragmentPath, m_diagnostic);
            return {};
        }
    }
    if (zero_ids) {
        // Capture-only wrapper: discard still terminates the fragment, while an
        // early return from the original main still reaches the explicit zero.
        fragmentCode += "\n#undef main\n"
                        "layout(location = 6) out uvec4 lumin_diagnostic_zero;\n"
                        "void main() { lumin_diagnostic_original_main(); "
                        "lumin_diagnostic_zero = uvec4(0); }\n";
    }

    const auto label =
        "shader." + Filesystem::GenericPathString(std::filesystem::path(fragmentPath).stem());
    return Rhi::Program::graphics(
        {vertexCode, fragmentCode, m_feedback_varyings, label, m_debug_name}, m_diagnostic);
}

namespace {
std::string ReadInfoLog(GLuint object, bool program) {
    GLint length = 0;
    if (program) {
        glGetProgramiv(object, GL_INFO_LOG_LENGTH, &length);
    } else {
        glGetShaderiv(object, GL_INFO_LOG_LENGTH, &length);
    }
    if (length <= 1) {
        return {};
    }
    std::string log(std::min(static_cast<std::size_t>(length), kComputeInfoLogBytes + 1), '\0');
    GLsizei written = 0;
    if (program) {
        glGetProgramInfoLog(object, static_cast<GLsizei>(log.size()), &written, log.data());
    } else {
        glGetShaderInfoLog(object, static_cast<GLsizei>(log.size()), &written, log.data());
    }
    log.resize(written > 0 ? static_cast<std::size_t>(written) : 0);
    return log;
}
} // namespace

ComputeProgramResult CreateCachedComputeProgram(std::string_view compute_source) {
    const Luminumbra::Client::Attribution::PhaseScope shader_phase(
        Luminumbra::Client::Attribution::Phase::ShaderLoad);
    ComputeProgramResult result;
    const auto cache = Rhi::Gl::PrepareBinaryCache(
        ProgramBinaryCache::StageDomain::Compute, compute_source, {}, {});
    if (cache) {
        result.program = LoadProgramBinary(*cache);
        if (result.program != 0) {
            PassGl::label_gl_object(GL_PROGRAM, result.program, "shader.compute");
            return result;
        }
    }

    const char* code = compute_source.data();
    const auto code_length = static_cast<GLint>(compute_source.size());
    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &code, &code_length);
    {
        LUMIN_PROFILE_ZONE_N("Shader compile");
        glCompileShader(shader);
    }
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        result.failure = ComputeProgramFailure::Compile;
        result.log = ReadInfoLog(shader, false);
        glDeleteShader(shader);
        return result;
    }

    auto program = Luminumbra::Rendering::AttributedGl::CreateProgram(glCreateProgram);
    glAttachShader(program, shader);
    if (cache) {
        glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    }
    {
        LUMIN_PROFILE_ZONE_N("Shader link");
        glLinkProgram(program);
    }
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    glDeleteShader(shader);
    if (!ok) {
        result.failure = ComputeProgramFailure::Link;
        result.log = ReadInfoLog(program, true);
        Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, program);
        return result;
    }
    if (cache) {
        StoreProgramBinary(*cache, program);
    }
    PassGl::label_gl_object(GL_PROGRAM, program, "shader.compute");
    result.program = program;
    return result;
}

Shader::Shader(const char* vertexPath,
               const char* fragmentPath,
               std::vector<std::string> feedback_varyings,
               std::vector<std::string> defines)
    : m_feedback_varyings(std::move(feedback_varyings))
    , m_defines(std::move(defines)) {
    m_debug_name = std::string(vertexPath) + " | " + fragmentPath;
    m_vertex_path = vertexPath;
    m_fragment_path = fragmentPath;

    m_program = buildProgram(vertexPath, fragmentPath);
    if (m_program) {
        // Keep reflection outside the shader-load timing scope.
        (void)m_program.reflected();
        ++m_program_generation;
    }
}

Shader::~Shader() = default;

void Shader::use() const {
    m_program.use();
}

bool Shader::ValidateLayout(const ExpectedLayout& expected) {
    const auto validation = ValidateReflectedLayout(Reflected(), expected);
    if (!validation.ok) {
        LUMINUMBRA_CORE_ERROR("[shader-reflect] {} -- {}", m_debug_name, validation.diagnostic);
        return false;
    }
    if (validation.had_warning)
        LUMINUMBRA_CORE_WARN("[shader-reflect] {} -- {}", m_debug_name, validation.diagnostic);
    if (m_program)
        m_program.declare_layout(expected);
    else
        m_pending_layout = std::make_unique<ExpectedLayout>(expected);
    return true;
}

bool Shader::Reload() {
    if (m_vertex_path.empty() || m_fragment_path.empty()) {
        LUMINUMBRA_CORE_WARN("[shader-reload] {} has no stored source paths; cannot reload.",
                             m_debug_name);
        return false;
    }

    auto candidate = buildProgram(m_vertex_path.c_str(), m_fragment_path.c_str());
    if (!candidate) {
        LUMINUMBRA_CORE_ERROR("[shader-reload] {} recompile FAILED; keeping previous program. {}",
                              m_debug_name,
                              m_diagnostic);
        return false;
    }

    const auto& reflection = candidate.reflected();
    if (const auto* expected = DeclaredLayout()) {
        const auto validation = ValidateReflectedLayout(reflection, *expected);
        if (!validation.ok) {
            m_diagnostic = validation.diagnostic;
            LUMINUMBRA_CORE_ERROR("[shader-reload] {} reflected-layout MISMATCH after edit; "
                                  "ROLLING BACK to the previous good program. {}",
                                  m_debug_name,
                                  m_diagnostic);
            return false;
        }
        candidate.declare_layout(*expected);
    }

    // Publishing replaces the program, reflection and uniform cache together.
    m_program = std::move(candidate);
    m_pending_layout.reset();
    m_diagnostic.clear();
    ++m_program_generation;
    LUMINUMBRA_CORE_INFO("[shader-reload] {} reloaded.", m_debug_name);
    return true;
}

void Shader::setBool(std::string_view name, bool value) const {
    Rhi::set_uniform(handle(), name, value);
}

void Shader::setInt(std::string_view name, int value) const {
    Rhi::set_uniform(handle(), name, value);
}

void Shader::setFloat(std::string_view name, float value) const {
    Rhi::set_uniform(handle(), name, value);
}

void Shader::setVec2(std::string_view name, const glm::vec2& value) const {
    Rhi::set_uniform(handle(), name, value);
}

void Shader::setVec2(std::string_view name, float x, float y) const {
    Rhi::set_uniform(handle(), name, x, y);
}

void Shader::setVec3(std::string_view name, const glm::vec3& value) const {
    Rhi::set_uniform(handle(), name, value);
}

void Shader::setVec3(std::string_view name, float x, float y, float z) const {
    Rhi::set_uniform(handle(), name, x, y, z);
}

void Shader::setVec4(std::string_view name, const glm::vec4& value) const {
    Rhi::set_uniform(handle(), name, value);
}

void Shader::setVec4(std::string_view name, float x, float y, float z, float w) const {
    Rhi::set_uniform(handle(), name, x, y, z, w);
}

void Shader::setMat2(std::string_view name, const glm::mat2& mat) const {
    Rhi::set_uniform(handle(), name, mat);
}

void Shader::setMat3(std::string_view name, const glm::mat3& mat) const {
    Rhi::set_uniform(handle(), name, mat);
}

void Shader::setMat4(std::string_view name, const glm::mat4& mat) const {
    Rhi::set_uniform(handle(), name, mat);
}

} // namespace Luminumbra::Rendering
