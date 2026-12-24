#include "../Program.h"
#include "../../FarWorldReplay.h"
#include "../../GBufferTargets.h"
#include "../../Shader.h"
#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "Compute.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "ProgramBinaryCache.h"
#include "ResourceTable.h"
#include "ShaderReflection.h"
#include "UiProgram.h"
#include "app/FrameAttribution.h"
#include "core/Log.h"
#include "core/Profiler.h"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
namespace Rhi {
namespace {

struct UniformNameHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view name) const noexcept {
        return std::hash<std::string_view>{}(name);
    }
};

// The first-use bit, cached locations (including -1) and layouts all retire
// with the same generation. No name-based first-use lookup on a normal bind.
struct LinkedProgram {
    AttributedGl::Program native{};
    bool graphics = false;
    std::unique_ptr<Gl::ComputeBindings> compute;
    std::optional<ReflectedLayout> reflection;
    std::optional<ExpectedLayout> expected;
    std::unordered_map<std::string, GLint, UniformNameHash, std::equal_to<>> m_uniformLocationCache;

    ~LinkedProgram() {
        if (native)
            AttributedGl::DeleteProgram(glDeleteProgram, native);
    }

    GLint getUniformLocation(std::string_view name) {
        if (const auto it = m_uniformLocationCache.find(name); it != m_uniformLocationCache.end()) {
            return it->second;
        }

        // Views need not be null-terminated. Materialize only on a cache miss.
        std::string owned_name(name);
        const GLint location = glGetUniformLocation(native, owned_name.c_str());
        m_uniformLocationCache.emplace(std::move(owned_name), location);
        return location;
    }
};

} // namespace

// One immediate device on the context thread, shared by the client and
// standalone preview paths. Slot metadata stays stable across table growth.
class ProgramRegistry {
public:
    Program adopt(std::unique_ptr<LinkedProgram> entry) {
        const auto handle = m_table.insert<ResourceKind::Program>(entry->native);
        if (!handle)
            return {};
        Program owner(handle);
        const auto index = m_table.index(*m_table.find(handle));
        if (index == m_entries.size())
            m_entries.emplace_back();
        m_entries[index] = std::move(entry);
        return owner;
    }

    // Owns a program that another device made.
    static Program foreign(ProgramHandle handle) {
        return Program(handle);
    }

    LinkedProgram* find(ProgramHandle handle) const {
        const auto* slot = m_table.find(handle);
        return slot ? m_entries[m_table.index(*slot)].get() : nullptr;
    }

    void release(ProgramHandle handle) {
        if (const auto* slot = m_table.find(handle)) {
            const auto index = m_table.index(*slot);
            m_table.retire(handle);
            if (index < m_entries.size())
                m_entries[index].reset();
        }
    }

private:
    ResourceTable m_table;
    std::vector<std::unique_ptr<LinkedProgram>> m_entries;
};

namespace {
ProgramRegistry& registry() {
    static ProgramRegistry programs;
    return programs;
}

bool checkCompileErrors(GLuint shader,
                        std::string_view type,
                        const std::string& debug_name,
                        std::string& diagnostic) {
    GLint success = GL_FALSE;
    GLint log_length = 0;
    if (type != "PROGRAM") {
        glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
        if (!success) {
            glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_length);
            std::vector<GLchar> info_log(static_cast<size_t>(std::max(log_length, 1)));
            glGetShaderInfoLog(
                shader, static_cast<GLsizei>(info_log.size()), nullptr, info_log.data());
            diagnostic = std::string(info_log.data());
            LUMINUMBRA_CORE_ERROR(
                "SHADER_COMPILATION_ERROR of type: {0} ({1})\n{2}", type, debug_name, diagnostic);
            return false;
        }
    } else {
        glGetProgramiv(shader, GL_LINK_STATUS, &success);
        if (!success) {
            glGetProgramiv(shader, GL_INFO_LOG_LENGTH, &log_length);
            std::vector<GLchar> info_log(static_cast<size_t>(std::max(log_length, 1)));
            glGetProgramInfoLog(
                shader, static_cast<GLsizei>(info_log.size()), nullptr, info_log.data());
            diagnostic = std::string(info_log.data());
            LUMINUMBRA_CORE_ERROR(
                "PROGRAM_LINKING_ERROR of type: {0} ({1})\n{2}", type, debug_name, diagnostic);
            return false;
        }
    }
    return true;
}

} // namespace

void Program::reset() noexcept {
    if (auto* other = PassResources::owner(m_handle))
        other->release(m_handle);
    if (m_handle)
        registry().release(std::exchange(m_handle, {}));
}

Program::operator bool() const {
    return registry().find(m_handle) || PassResources::owner(m_handle);
}

const ReflectedLayout& Program::reflected() const {
    if (auto* other = PassResources::owner(m_handle))
        return other->reflected(m_handle);
    auto* linked = registry().find(m_handle);
    if (!linked) {
        static const ReflectedLayout empty;
        return empty;
    }
    if (!linked->reflection)
        linked->reflection = Gl::ReflectProgramLayout(linked->native);
    return *linked->reflection;
}

void Program::declare_layout(const ExpectedLayout& layout) const {
    if (auto* other = PassResources::owner(m_handle))
        return other->declare(m_handle, layout);
    if (auto* linked = registry().find(m_handle))
        linked->expected = layout;
}

const ExpectedLayout* declared_layout(ProgramHandle program) {
    if (const auto* other = PassResources::owner(program))
        return other->declared(program);
    const auto* linked = registry().find(program);
    return linked && linked->graphics && linked->expected ? &*linked->expected : nullptr;
}

void bind_program(ProgramHandle program, bool preserve_for_replay) {
    if (const auto* linked = registry().find(program)) {
        if (linked->graphics || preserve_for_replay)
            PreserveReplayObject(ReplayObjectKind::Program, linked->native);
        AttributedGl::UseProgram(glUseProgram, linked->native);
    } else if (auto* capture = GBufferDiagnosticCapture::Current()) {
        capture->use(program);
    }
}

bool prepare_compute(ProgramHandle program, ComputeLayout layout) {
    auto* other = PassResources::owner(program);
    auto* linked = registry().find(program);
    if ((!other && (!linked || linked->graphics || linked->compute)) || layout.samples.size() > 2 ||
        layout.images.size() > 2 || layout.buffers.size() > 8)
        return false;
    std::array<bool, 8> used{};
    for (const auto& slot : layout.buffers) {
        if (slot.binding >= used.size() || used[slot.binding] || !slot.min_bytes)
            return false;
        used[slot.binding] = true;
    }
    if (std::ranges::any_of(layout.constants, &std::string::empty, &ConstantSlot::name))
        return false;
    for (const auto& slot : layout.samples)
        if (std::ranges::count(layout.samples, slot.name, &SampleSlot::name) != 1)
            return false;
    if (other) {
        const auto name = layout.name;
        std::string error;
        if (other->prepare(program, std::move(layout), error))
            return true;
        LUMINUMBRA_CORE_ERROR("[shader-reflect] {} -- {}", name, error);
        return false;
    }
    // An undeclared active binding could read or overwrite a previous pass's
    // resources. A compiler may strip unused blocks from a shared layout.
    if (!linked->reflection)
        linked->reflection = Gl::ReflectProgramLayout(linked->native);
    for (const auto& block : linked->reflection->storage_blocks) {
        const auto binding = static_cast<std::size_t>(block.binding);
        if (binding >= used.size() || !used[binding])
            return false;
        used[binding] = false;
    }
    if (linked->reflection->samplers.size() != layout.samples.size())
        return false;
    if (!layout.samples.empty()) {
        ExpectedLayout expected;
        expected.pass_name = layout.name;
        for (const auto& slot : layout.samples) {
            if (!linked->reflection->find_sampler(slot.name))
                return false;
            const auto type = slot.dimension == ViewDimension::Array2D ? SamplerType::Sampler2DArray
                              : slot.dimension == ViewDimension::Volume3D ? SamplerType::Sampler3D
                                                                          : SamplerType::Sampler2D;
            expected.samplers.push_back({slot.name, type, -1});
        }
        const auto result = ValidateReflectedLayout(*linked->reflection, expected);
        if (!result.ok) {
            LUMINUMBRA_CORE_ERROR(
                "[shader-reflect] {} -- {}", expected.pass_name, result.diagnostic);
            return false;
        }
        if (result.had_warning)
            LUMINUMBRA_CORE_WARN(
                "[shader-reflect] {} -- {}", expected.pass_name, result.diagnostic);
    }
    auto bindings = std::make_unique<Gl::ComputeBindings>();
    for (const auto& slot : layout.samples) {
        bindings->sampler_locations.push_back(linked->getUniformLocation(slot.name));
        bindings->level_locations.push_back(
            slot.level_parameter.empty() ? -1 : linked->getUniformLocation(slot.level_parameter));
    }
    for (const auto& slot : layout.constants)
        bindings->constant_locations.push_back(linked->getUniformLocation(slot.name));
    bindings->layout = std::move(layout);
    linked->compute = std::move(bindings);
    return true;
}

const Gl::ComputeBindings* Gl::compute_bindings(ProgramHandle program) {
    const auto* linked = registry().find(program);
    return linked ? linked->compute.get() : nullptr;
}

void Program::use() const {
    bind_program(m_handle);
}

void Program::use_for_replay() const {
    bind_program(m_handle, true);
}

void Program::label(const std::string& name) const {
    if (const auto* linked = registry().find(m_handle))
        Rhi::Gl::label_gl_object(GL_PROGRAM, linked->native, name);
}

int Program::parameter_location(const char* name) const {
    const auto* linked = registry().find(m_handle);
    return linked ? glGetUniformLocation(linked->native, name) : -1;
}

u32 Gl::program_name(ProgramHandle program) {
    const auto* linked = registry().find(program);
    return linked ? linked->native.name : 0;
}

Program Gl::adopt_ui_program(AttributedGl::Program program) {
    auto linked = std::make_unique<LinkedProgram>();
    linked->native = program;
    // UI programs are outside scene replay. Retain the same first-use state.
    return registry().adopt(std::move(linked));
}

Program Program::graphics(const GraphicsProgramDesc& desc, std::string& diagnostic) {
    if (auto* other = PassResources::current()) {
        Program made;
        made.m_handle = other->create_graphics(desc, diagnostic);
        if (!made.m_handle)
            LUMINUMBRA_CORE_ERROR("PROGRAM_CREATION_ERROR ({0})\n{1}", desc.debug_name, diagnostic);
        return made;
    }
    const auto& [vertexCode, fragmentCode, feedback_varyings, label, debug_name, geometryCode] =
        desc;
    auto entry = std::make_unique<LinkedProgram>();
    entry->graphics = true;
    const bool has_geometry = !geometryCode.empty();
    const auto cache = has_geometry ? std::nullopt
                                    : Gl::PrepareBinaryCache(Gl::BinaryCache::StageDomain::Graphics,
                                                             vertexCode,
                                                             fragmentCode,
                                                             feedback_varyings);
    if (cache) {
        const auto cached_program = LoadProgramBinary(*cache);
        if (cached_program != 0) {
            Rhi::Gl::label_gl_object(GL_PROGRAM, cached_program, label);
            entry->native = cached_program;
            return registry().adopt(std::move(entry));
        }
    }

    const char* vShaderCode = vertexCode.c_str();
    const char* fShaderCode = fragmentCode.c_str();

    // Compile Vertex Shader
    GLuint vertex = glCreateShader(GL_VERTEX_SHADER);
    if (!vertex) {
        diagnostic = "Could not create vertex shader";
        return {};
    }
    glShaderSource(vertex, 1, &vShaderCode, nullptr);
    {
        LUMIN_PROFILE_ZONE_N("Shader compile");
        glCompileShader(vertex);
    }
    const bool vertex_ok = checkCompileErrors(vertex, "VERTEX", debug_name, diagnostic);

    // Compile optional Geometry Shader
    GLuint geometry = 0;
    bool geometry_ok = true;
    if (has_geometry) {
        geometry = glCreateShader(GL_GEOMETRY_SHADER);
        if (!geometry) {
            glDeleteShader(vertex);
            diagnostic = "Could not create geometry shader";
            return {};
        }
        const char* gShaderCode = geometryCode.data();
        const auto gShaderLength = static_cast<GLint>(geometryCode.size());
        glShaderSource(geometry, 1, &gShaderCode, &gShaderLength);
        {
            LUMIN_PROFILE_ZONE_N("Shader compile");
            glCompileShader(geometry);
        }
        geometry_ok = checkCompileErrors(geometry, "GEOMETRY", debug_name, diagnostic);
    }

    // Compile Fragment Shader
    GLuint fragment = glCreateShader(GL_FRAGMENT_SHADER);
    if (!fragment) {
        glDeleteShader(vertex);
        if (geometry)
            glDeleteShader(geometry);
        diagnostic = "Could not create fragment shader";
        return {};
    }
    glShaderSource(fragment, 1, &fShaderCode, nullptr);
    {
        LUMIN_PROFILE_ZONE_N("Shader compile");
        glCompileShader(fragment);
    }
    const bool fragment_ok = checkCompileErrors(fragment, "FRAGMENT", debug_name, diagnostic);

    if (!vertex_ok || !geometry_ok || !fragment_ok) {
        glDeleteShader(vertex);
        if (geometry)
            glDeleteShader(geometry);
        glDeleteShader(fragment);
        return {};
    }

    // Link Program
    auto& program = entry->native;
    program = AttributedGl::CreateProgram(glCreateProgram);
    if (!program) {
        glDeleteShader(vertex);
        if (geometry)
            glDeleteShader(geometry);
        glDeleteShader(fragment);
        diagnostic = "Could not create graphics program";
        return {};
    }
    glAttachShader(program, vertex);
    if (geometry)
        glAttachShader(program, geometry);
    glAttachShader(program, fragment);
    if (!feedback_varyings.empty()) {
        std::vector<const char*> names;
        for (const auto& name : feedback_varyings)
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
    const bool program_ok = checkCompileErrors(program, "PROGRAM", debug_name, diagnostic);

    // Delete the shaders as they're linked into our program now and no longer necessary
    glDeleteShader(vertex);
    if (geometry)
        glDeleteShader(geometry);
    glDeleteShader(fragment);

    if (!program_ok) {
        return {};
    }
    if (cache) {
        StoreProgramBinary(*cache, program);
    }
    Rhi::Gl::label_gl_object(GL_PROGRAM, program, label);
    return registry().adopt(std::move(entry));
}

namespace {
UniformReceiver*& receiver() {
    static UniformReceiver* current = nullptr;
    return current;
}
bool forward(ProgramHandle program, std::string_view name, const UniformWrite& value) {
    if (receiver())
        receiver()->set_uniform(program, name, value);
    return receiver() != nullptr;
}
} // namespace

UniformReceiver* exchange_uniform_receiver(UniformReceiver* next) {
    return std::exchange(receiver(), next);
}
bool has_uniform_receiver() {
    return receiver() != nullptr;
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::ivec3& value) {
    if (forward(program, name, value))
        return;
    if (auto* linked = registry().find(program))
        glUniform3iv(linked->getUniformLocation(name), 1, &value.x);
}
void set_uniform(ProgramHandle program, std::string_view name, std::span<const glm::vec2> values) {
    if (forward(program, name, values))
        return;
    if (auto* linked = registry().find(program); linked && !values.empty())
        glUniform2fv(linked->getUniformLocation(name),
                     static_cast<GLsizei>(values.size()),
                     &values.front().x);
}

void set_uniform(ProgramHandle program, std::string_view name, std::span<const Vec3> values) {
    if (forward(program, name, values))
        return;
    if (auto* linked = registry().find(program); linked && !values.empty())
        glUniform3fv(linked->getUniformLocation(name),
                     static_cast<GLsizei>(values.size()),
                     &values.front().x);
}

void set_uniform(ProgramHandle program, std::string_view name, bool value) {
    if (forward(program, name, static_cast<int>(value)))
        return;
    if (auto* linked = registry().find(program))
        glUniform1i(linked->getUniformLocation(name), static_cast<int>(value));
}

void set_uniform(ProgramHandle program, std::string_view name, int value) {
    if (forward(program, name, value))
        return;
    if (auto* linked = registry().find(program))
        glUniform1i(linked->getUniformLocation(name), value);
}

void set_uniform(ProgramHandle program, std::string_view name, float value) {
    if (forward(program, name, value))
        return;
    if (auto* linked = registry().find(program))
        glUniform1f(linked->getUniformLocation(name), value);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::vec2& value) {
    if (forward(program, name, value))
        return;
    if (auto* linked = registry().find(program))
        glUniform2fv(linked->getUniformLocation(name), 1, &value[0]);
}

void set_uniform(ProgramHandle program, std::string_view name, float x, float y) {
    if (forward(program, name, glm::vec2(x, y)))
        return;
    if (auto* linked = registry().find(program))
        glUniform2f(linked->getUniformLocation(name), x, y);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::vec3& value) {
    if (forward(program, name, value))
        return;
    if (auto* linked = registry().find(program))
        glUniform3fv(linked->getUniformLocation(name), 1, &value[0]);
}

void set_uniform(ProgramHandle program, std::string_view name, float x, float y, float z) {
    if (forward(program, name, glm::vec3(x, y, z)))
        return;
    if (auto* linked = registry().find(program))
        glUniform3f(linked->getUniformLocation(name), x, y, z);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::vec4& value) {
    if (forward(program, name, value))
        return;
    if (auto* linked = registry().find(program))
        glUniform4fv(linked->getUniformLocation(name), 1, &value[0]);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::uvec4& value) {
    if (forward(program, name, value))
        return;
    if (auto* linked = registry().find(program))
        glUniform4uiv(linked->getUniformLocation(name), 1, &value[0]);
}

void set_uniform(ProgramHandle program, std::string_view name, float x, float y, float z, float w) {
    if (forward(program, name, glm::vec4(x, y, z, w)))
        return;
    if (auto* linked = registry().find(program))
        glUniform4f(linked->getUniformLocation(name), x, y, z, w);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::mat2& mat) {
    if (forward(program, name, mat))
        return;
    if (auto* linked = registry().find(program))
        glUniformMatrix2fv(linked->getUniformLocation(name), 1, GL_FALSE, &mat[0][0]);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::mat3& mat) {
    if (forward(program, name, mat))
        return;
    if (auto* linked = registry().find(program))
        glUniformMatrix3fv(linked->getUniformLocation(name), 1, GL_FALSE, &mat[0][0]);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::mat4& mat) {
    if (forward(program, name, mat))
        return;
    if (auto* linked = registry().find(program))
        glUniformMatrix4fv(linked->getUniformLocation(name), 1, GL_FALSE, &mat[0][0]);
}

} // namespace Rhi

std::uint32_t Shader::Id() const {
    return Rhi::Gl::program_name(handle());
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
    if (auto* other = Rhi::PassResources::current()) {
        const auto made = other->create_compute(compute_source, result.log);
        if (!made)
            result.failure = ComputeProgramFailure::Compile;
        result.program = Rhi::ProgramRegistry::foreign(made);
        return result;
    }
    auto entry = std::make_unique<Rhi::LinkedProgram>();
    const auto cache = Rhi::Gl::PrepareBinaryCache(
        Rhi::Gl::BinaryCache::StageDomain::Compute, compute_source, {}, {});
    if (cache) {
        entry->native = LoadProgramBinary(*cache);
        if (entry->native != 0) {
            Rhi::Gl::label_gl_object(GL_PROGRAM, entry->native, "shader.compute");
            result.program = Rhi::registry().adopt(std::move(entry));
            return result;
        }
    }

    const char* code = compute_source.data();
    const auto code_length = static_cast<GLint>(compute_source.size());
    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    if (!shader) {
        result.failure = ComputeProgramFailure::Compile;
        result.log = "Could not create compute shader";
        return result;
    }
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

    auto& program = entry->native;
    program = AttributedGl::CreateProgram(glCreateProgram);
    if (!program) {
        glDeleteShader(shader);
        result.failure = ComputeProgramFailure::Link;
        result.log = "Could not create compute program";
        return result;
    }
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
        return result;
    }
    if (cache) {
        StoreProgramBinary(*cache, program);
    }
    Rhi::Gl::label_gl_object(GL_PROGRAM, program, "shader.compute");
    result.program = Rhi::registry().adopt(std::move(entry));
    return result;
}

} // namespace Luminumbra::Rendering
