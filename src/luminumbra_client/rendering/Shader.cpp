#include "Shader.h"
#include "FarWorldReplay.h"
#include "ProgramBinaryCache.h"
#include "ShaderSource.h"
#include "app/FrameAttribution.h"
#include "core/Log.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "passes/PassGlHelpers.h"
#include "rendering/AttributedGl.h"
#include <algorithm>
#include <atomic>
#include <exception>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {

namespace {

namespace BinaryCache = ProgramBinaryCache;

struct BinaryCacheContext {
    BinaryCache::DriverIdentity driver;
    std::filesystem::path directory;
    BinaryCache::Key key;
};

// Counts are signed GL outputs; log grammar represents invalid negative counts as zero.
void NoteUnavailable(BinaryCache::UnavailableReason reason, int count, bool count_read) noexcept {
    try {
        const int last_count = count_read ? count : BinaryCache::SessionAvailability().format_count;
        if (BinaryCache::NoteSessionUnavailable(reason, last_count)) {
            LUMINUMBRA_CORE_WARN("[shader-cache] unavailable reason={} formats={}",
                                 BinaryCache::ReasonToken(reason),
                                 std::max(count, 0));
        }
    } catch (const std::exception&) {
        // Diagnostics must preserve the optional cache's compile fallback.
    }
}

std::optional<BinaryCacheContext>
PrepareBinaryCache(BinaryCache::StageDomain domain,
                   std::string_view vertex_source,
                   std::string_view fragment_source,
                   std::span<const std::string> feedback_varyings) noexcept {
    GLint count = 0;
    bool count_read = false;
    try {
        const bool entry_points = glad_glGetString && glad_glGetIntegerv &&
                                  glad_glGetProgramBinary && glad_glProgramBinary &&
                                  glad_glProgramParameteri;
        bool enabled = false;
        bool strings = false;
        const GLubyte* vendor = nullptr;
        const GLubyte* renderer = nullptr;
        const GLubyte* version = nullptr;
        std::optional<std::filesystem::path> directory;
        // Evaluate only the inputs reached by the original early-return sequence.
        do {
            if (!entry_points) {
                break;
            }
            enabled = BinaryCache::CacheEnabledFromEnvironment();
            if (!enabled) {
                break;
            }
            vendor = glGetString(GL_VENDOR);
            renderer = glGetString(GL_RENDERER);
            version = glGetString(GL_VERSION);
            strings = vendor && renderer && version;
            if (!strings) {
                break;
            }
            glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &count);
            count_read = true;
            // Bound the driver-supplied list to 64 before allocating or querying it.
            if (count <= 0 || count > 64) {
                break;
            }
            directory = BinaryCache::ResolveCacheDirectory(BinaryCache::ReadEnvironmentPaths());
        } while (false);
        const auto reason = BinaryCache::ClassifyUnavailable(
            entry_points, enabled, strings, count, directory.has_value());
        if (reason || !directory) {
            NoteUnavailable(reason.value_or(BinaryCache::UnavailableReason::NoCacheDirectory),
                            count,
                            count_read);
            return std::nullopt;
        }
        std::vector<GLint> formats(static_cast<std::size_t>(count));
        glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, formats.data());
        BinaryCache::DriverIdentity driver{.vendor = reinterpret_cast<const char*>(vendor),
                                           .renderer = reinterpret_cast<const char*>(renderer),
                                           .version = reinterpret_cast<const char*>(version),
                                           .binary_formats = {}};
        for (const auto format : formats) {
            driver.binary_formats.push_back(static_cast<std::uint32_t>(format));
        }
        const auto key = BinaryCache::DeriveKey(
            domain, vertex_source, fragment_source, feedback_varyings, driver);
        BinaryCache::NoteSessionAvailable(count);
        return BinaryCacheContext{.driver = std::move(driver), .directory = *directory, .key = key};
    } catch (const std::exception&) {
        NoteUnavailable(BinaryCache::UnavailableReason::Exception, count, count_read);
        return std::nullopt;
    }
}

AttributedGl::Program LoadProgramBinary(const BinaryCacheContext& cache) noexcept {
    AttributedGl::Program program{};
    try {
        std::vector<std::uint8_t> bytes;
        const auto path = BinaryCache::EntryPath(cache.directory, cache.key);
        const auto status = BinaryCache::ReadEntryFile(path, bytes);
        if (status == BinaryCache::ReadStatus::Missing) {
            BinaryCache::RecordMiss();
            return {};
        }
        BinaryCache::DecodedEntry entry{};
        if (status == BinaryCache::ReadStatus::Ok &&
            BinaryCache::DecodeEntry(bytes, cache.key, cache.driver.binary_formats, entry) ==
                BinaryCache::DecodeStatus::Ok) {
            program = AttributedGl::CreateProgram(glCreateProgram);
            if (program != 0) {
                PassGl::label_gl_object(GL_PROGRAM, program, "shader.cached");
                glProgramBinary(program,
                                entry.binary_format,
                                entry.payload.data(),
                                static_cast<GLsizei>(entry.payload.size()));
                GLint linked = GL_FALSE;
                glGetProgramiv(program, GL_LINK_STATUS, &linked);
                if (linked == GL_TRUE) {
                    LUMINUMBRA_CORE_TRACE("[shader-cache] hit {}",
                                          BinaryCache::KeyToHex(cache.key));
                    BinaryCache::RecordHit();
                    return program;
                }
                AttributedGl::DeleteProgram(glDeleteProgram, program);
                program = {};
            }
        }
        BinaryCache::RecordReject();
        if (status == BinaryCache::ReadStatus::Ok) {
            // Only remove content that was read but is unusable; a transient read
            // failure must not discard a valid entry another process just wrote.
            BinaryCache::RemoveEntryFile(path);
        }
    } catch (const std::exception&) {
        if (program != 0) {
            AttributedGl::DeleteProgram(glDeleteProgram, program);
        }
        BinaryCache::RecordReject();
    }
    return {};
}

void StoreProgramBinary(const BinaryCacheContext& cache, AttributedGl::Program program) noexcept {
    bool stored = false;
    try {
        GLint length = 0;
        glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
        if (length <= 0) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::ZeroLength);
            return;
        }
        if (static_cast<std::uint64_t>(length) > BinaryCache::kMaxEntryPayloadBytes) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::TooLarge);
            return;
        }
        // Driver output is bounded by the 32 MiB entry limit before allocating.
        std::vector<std::uint8_t> payload(static_cast<std::size_t>(length));
        GLsizei written = 0;
        GLenum format = 0;
        glGetProgramBinary(program, length, &written, &format, payload.data());
        if (written <= 0 || written > length) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::ShortWrite);
            return;
        }
        if (std::find(cache.driver.binary_formats.begin(),
                      cache.driver.binary_formats.end(),
                      format) == cache.driver.binary_formats.end()) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::UnlistedFormat);
            return;
        }
        payload.resize(static_cast<std::size_t>(written));
        const auto bytes = BinaryCache::EncodeEntry(cache.key, format, payload);
        if (BinaryCache::WriteEntryAtomically(cache.directory, cache.key, bytes)) {
            stored = true;
            BinaryCache::RecordStore();
            // Every later store and hot reload counts toward the budget, not only the first.
            static BinaryCache::BudgetEnforcer budget(BinaryCache::kDefaultMaxCacheBytes);
            budget.NoteStore(cache.directory, bytes.size());
        } else {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::WriteFailed);
        }
    } catch (const std::exception&) {
        // A maintenance exception after a successful store is not a skipped store.
        if (!stored) {
            BinaryCache::RecordStoreSkip(BinaryCache::StoreSkipReason::Exception);
        }
    }
}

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
        LUMINUMBRA_CORE_INFO("{}",
                             BinaryCache::FormatSummaryLine(BinaryCache::Counters(),
                                                            BinaryCache::SessionAvailability()));
    }
}

// Compile+link a fresh program from the two source files. Returns a NEW program
// name, or 0 on any IO/compile/link failure (with m_diagnostic set). Never
// touches m_id, so the caller (ctor or Reload) owns the adopt/rollback decision.
AttributedGl::Program Shader::buildProgram(const char* vertexPath, const char* fragmentPath) {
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
    const auto cache = PrepareBinaryCache(
        BinaryCache::StageDomain::Graphics, vertexCode, fragmentCode, m_feedback_varyings);
    if (cache) {
        const auto cached_program = LoadProgramBinary(*cache);
        if (cached_program != 0) {
            PassGl::label_gl_object(GL_PROGRAM, cached_program, label);
            return cached_program;
        }
    }

    const char* vShaderCode = vertexCode.c_str();
    const char* fShaderCode = fragmentCode.c_str();

    // Compile Vertex Shader
    GLuint vertex = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vertex, 1, &vShaderCode, nullptr);
    {
        LUMIN_PROFILE_ZONE_N("Shader compile");
        glCompileShader(vertex);
    }
    const bool vertex_ok = checkCompileErrors(vertex, "VERTEX");

    // Compile Fragment Shader
    GLuint fragment = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fragment, 1, &fShaderCode, nullptr);
    {
        LUMIN_PROFILE_ZONE_N("Shader compile");
        glCompileShader(fragment);
    }
    const bool fragment_ok = checkCompileErrors(fragment, "FRAGMENT");

    if (!vertex_ok || !fragment_ok) {
        glDeleteShader(vertex);
        glDeleteShader(fragment);
        return {};
    }

    // Link Program
    auto program = Luminumbra::Rendering::AttributedGl::CreateProgram(glCreateProgram);
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    if (!m_feedback_varyings.empty()) {
        std::vector<const char*> names;
        for (const auto& name : m_feedback_varyings)
            names.push_back(name.c_str());
        glTransformFeedbackVaryings(
            program, static_cast<GLsizei>(names.size()), names.data(), GL_INTERLEAVED_ATTRIBS);
    }
    if (cache) {
        glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    }
    {
        LUMIN_PROFILE_ZONE_N("Shader link");
        glLinkProgram(program);
    }
    const bool program_ok = checkCompileErrors(program, "PROGRAM");

    // Delete the shaders as they're linked into our program now and no longer necessary
    glDeleteShader(vertex);
    glDeleteShader(fragment);

    if (!program_ok) {
        Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, program);
        return {};
    }
    if (cache) {
        StoreProgramBinary(*cache, program);
    }
    PassGl::label_gl_object(GL_PROGRAM, program, label);
    return program;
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
    const auto cache =
        PrepareBinaryCache(BinaryCache::StageDomain::Compute, compute_source, {}, {});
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

    m_id = buildProgram(vertexPath, fragmentPath);
    if (m_id == 0) {
        m_valid = false;
        return;
    }

    // introspect the resource layout once at link time.
    m_reflected = ReflectProgramLayout(m_id);
    m_valid = true;
    ++m_program_generation;
}

Shader::~Shader() {
    if (m_id)
        Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, m_id);
}

void Shader::use() const {
    if (m_id) {
        PreserveReplayObject(ReplayObjectKind::Program, m_id);
        Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, m_id);
    }
}

// validate the bindings a pass adopts against the reflected layout.
bool Shader::ValidateLayout(const ExpectedLayout& expected) {
    m_expected = expected;
    m_has_expected = true;
    const ValidationResult vr = ValidateReflectedLayout(m_reflected, expected);
    if (!vr.ok) {
        LUMINUMBRA_CORE_ERROR("[shader-reflect] {} -- {}", m_debug_name, vr.diagnostic);
    } else if (vr.had_warning) {
        LUMINUMBRA_CORE_WARN("[shader-reflect] {} -- {}", m_debug_name, vr.diagnostic);
    }
    return vr.ok;
}

// rollback-safe hot reload. Build a NEW program; only adopt it
// if it compiled, linked, and (when a pass expectation is registered) still
// matches that expectation. On any failure keep the previous good program.
bool Shader::Reload() {
    if (m_vertex_path.empty() || m_fragment_path.empty()) {
        LUMINUMBRA_CORE_WARN("[shader-reload] {} has no stored source paths; cannot reload.",
                             m_debug_name);
        return false;
    }

    const auto candidate = buildProgram(m_vertex_path.c_str(), m_fragment_path.c_str());
    if (candidate == 0) {
        LUMINUMBRA_CORE_ERROR(
            "[shader-reload] {} recompile FAILED; keeping previous program (id {}). {}",
            m_debug_name,
            m_id.name,
            m_diagnostic);
        return false; // rollback: previous m_id untouched
    }

    const ReflectedLayout candidate_layout = ReflectProgramLayout(candidate);
    if (m_has_expected) {
        const ValidationResult vr = ValidateReflectedLayout(candidate_layout, m_expected);
        if (!vr.ok) {
            m_diagnostic = vr.diagnostic;
            LUMINUMBRA_CORE_ERROR("[shader-reload] {} reflected-layout MISMATCH after edit; "
                                  "ROLLING BACK to the previous good program. {}",
                                  m_debug_name,
                                  vr.diagnostic);
            Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, candidate);
            return false; // rollback: never adopt the broken layout
        }
    }

    // Adopt the new program: delete the old one, swap, refresh reflection, and
    // invalidate the uniform-location cache (locations change with relink).
    if (m_id)
        Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, m_id);
    m_id = candidate;
    m_reflected = candidate_layout;
    m_uniformLocationCache.clear();
    m_diagnostic.clear();
    m_valid = true;
    ++m_program_generation;
    LUMINUMBRA_CORE_INFO("[shader-reload] {} reloaded (id {}).", m_debug_name, m_id.name);
    return true;
}

// Helper function to get uniform location from cache or query it if not present
GLint Shader::getUniformLocation(std::string_view name) const {
    if (const auto it = m_uniformLocationCache.find(name); it != m_uniformLocationCache.end()) {
        return it->second;
    }

    // Views need not be null-terminated. Materialize only on a cache miss.
    std::string owned_name(name);
    const GLint location = glGetUniformLocation(m_id, owned_name.c_str());
    m_uniformLocationCache.emplace(std::move(owned_name), location);
    return location;
}

// --- Uniform Setters ---
// All setters are now modified to use the caching helper function.

void Shader::setBool(std::string_view name, bool value) const {
    glUniform1i(getUniformLocation(name), (int)value);
}

void Shader::setInt(std::string_view name, int value) const {
    glUniform1i(getUniformLocation(name), value);
}

void Shader::setFloat(std::string_view name, float value) const {
    glUniform1f(getUniformLocation(name), value);
}

void Shader::setVec2(std::string_view name, const glm::vec2& value) const {
    glUniform2fv(getUniformLocation(name), 1, &value[0]);
}

void Shader::setVec2(std::string_view name, float x, float y) const {
    glUniform2f(getUniformLocation(name), x, y);
}

void Shader::setVec3(std::string_view name, const glm::vec3& value) const {
    glUniform3fv(getUniformLocation(name), 1, &value[0]);
}

void Shader::setVec3(std::string_view name, float x, float y, float z) const {
    glUniform3f(getUniformLocation(name), x, y, z);
}

void Shader::setVec4(std::string_view name, const glm::vec4& value) const {
    glUniform4fv(getUniformLocation(name), 1, &value[0]);
}

void Shader::setVec4(std::string_view name, float x, float y, float z, float w) const {
    glUniform4f(getUniformLocation(name), x, y, z, w);
}

void Shader::setMat2(std::string_view name, const glm::mat2& mat) const {
    glUniformMatrix2fv(getUniformLocation(name), 1, GL_FALSE, &mat[0][0]);
}

void Shader::setMat3(std::string_view name, const glm::mat3& mat) const {
    glUniformMatrix3fv(getUniformLocation(name), 1, GL_FALSE, &mat[0][0]);
}

void Shader::setMat4(std::string_view name, const glm::mat4& mat) const {
    glUniformMatrix4fv(getUniformLocation(name), 1, GL_FALSE, &mat[0][0]);
}

// checkCompileErrors implementation remains the same
bool Shader::checkCompileErrors(GLuint shader, const std::string& type) {
    GLint success;
    GLint log_length = 0;
    if (type != "PROGRAM") {
        glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
        if (!success) {
            glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_length);
            std::vector<GLchar> info_log(static_cast<size_t>(std::max(log_length, 1)));
            glGetShaderInfoLog(
                shader, static_cast<GLsizei>(info_log.size()), nullptr, info_log.data());
            m_diagnostic = std::string(info_log.data());
            LUMINUMBRA_CORE_ERROR("SHADER_COMPILATION_ERROR of type: {0} ({1})\n{2}",
                                  type,
                                  m_debug_name,
                                  m_diagnostic);
            return false;
        }
    } else {
        glGetProgramiv(shader, GL_LINK_STATUS, &success);
        if (!success) {
            glGetProgramiv(shader, GL_INFO_LOG_LENGTH, &log_length);
            std::vector<GLchar> info_log(static_cast<size_t>(std::max(log_length, 1)));
            glGetProgramInfoLog(
                shader, static_cast<GLsizei>(info_log.size()), nullptr, info_log.data());
            m_diagnostic = std::string(info_log.data());
            LUMINUMBRA_CORE_ERROR(
                "PROGRAM_LINKING_ERROR of type: {0} ({1})\n{2}", type, m_debug_name, m_diagnostic);
            return false;
        }
    }
    return true;
}

} // namespace Luminumbra::Rendering
