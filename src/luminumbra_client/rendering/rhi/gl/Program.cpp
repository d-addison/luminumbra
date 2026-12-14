#include "../Program.h"
#include "../../AttributedGl.h"
#include "../../FarWorldReplay.h"
#include "../../passes/PassGlHelpers.h"
#include "LegacyResources.h"
#include "ResourceTable.h"
#include "ShaderReflection.h"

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

} // namespace

void Program::reset() noexcept {
    if (m_handle)
        registry().release(std::exchange(m_handle, {}));
}

Program::operator bool() const {
    return registry().find(m_handle) != nullptr;
}

const ReflectedLayout& Program::reflected() const {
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
    if (auto* linked = registry().find(m_handle))
        linked->expected = layout;
}

const ExpectedLayout* declared_layout(ProgramHandle program) {
    const auto* linked = registry().find(program);
    return linked && linked->graphics && linked->expected ? &*linked->expected : nullptr;
}

void bind_program(ProgramHandle program, bool preserve_for_replay) {
    if (const auto* linked = registry().find(program)) {
        if (linked->graphics || preserve_for_replay)
            PreserveReplayObject(ReplayObjectKind::Program, linked->native);
        AttributedGl::UseProgram(glUseProgram, linked->native);
    }
}

void Program::use() const {
    bind_program(m_handle);
}

void Program::use_for_replay() const {
    bind_program(m_handle, true);
}

void Program::label(const std::string& name) const {
    if (const auto* linked = registry().find(m_handle))
        PassGl::label_gl_object(GL_PROGRAM, linked->native, name);
}

int Program::parameter_location(const char* name) const {
    const auto* linked = registry().find(m_handle);
    return linked ? glGetUniformLocation(linked->native, name) : -1;
}

u32 Gl::program_name(ProgramHandle program) {
    const auto* linked = registry().find(program);
    return linked ? linked->native.name : 0;
}

void set_uniform(ProgramHandle program, std::string_view name, bool value) {
    if (auto* linked = registry().find(program))
        glUniform1i(linked->getUniformLocation(name), static_cast<int>(value));
}

void set_uniform(ProgramHandle program, std::string_view name, int value) {
    if (auto* linked = registry().find(program))
        glUniform1i(linked->getUniformLocation(name), value);
}

void set_uniform(ProgramHandle program, std::string_view name, float value) {
    if (auto* linked = registry().find(program))
        glUniform1f(linked->getUniformLocation(name), value);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::vec2& value) {
    if (auto* linked = registry().find(program))
        glUniform2fv(linked->getUniformLocation(name), 1, &value[0]);
}

void set_uniform(ProgramHandle program, std::string_view name, float x, float y) {
    if (auto* linked = registry().find(program))
        glUniform2f(linked->getUniformLocation(name), x, y);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::vec3& value) {
    if (auto* linked = registry().find(program))
        glUniform3fv(linked->getUniformLocation(name), 1, &value[0]);
}

void set_uniform(ProgramHandle program, std::string_view name, float x, float y, float z) {
    if (auto* linked = registry().find(program))
        glUniform3f(linked->getUniformLocation(name), x, y, z);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::vec4& value) {
    if (auto* linked = registry().find(program))
        glUniform4fv(linked->getUniformLocation(name), 1, &value[0]);
}

void set_uniform(ProgramHandle program, std::string_view name, float x, float y, float z, float w) {
    if (auto* linked = registry().find(program))
        glUniform4f(linked->getUniformLocation(name), x, y, z, w);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::mat2& mat) {
    if (auto* linked = registry().find(program))
        glUniformMatrix2fv(linked->getUniformLocation(name), 1, GL_FALSE, &mat[0][0]);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::mat3& mat) {
    if (auto* linked = registry().find(program))
        glUniformMatrix3fv(linked->getUniformLocation(name), 1, GL_FALSE, &mat[0][0]);
}

void set_uniform(ProgramHandle program, std::string_view name, const glm::mat4& mat) {
    if (auto* linked = registry().find(program))
        glUniformMatrix4fv(linked->getUniformLocation(name), 1, GL_FALSE, &mat[0][0]);
}

} // namespace Rhi

} // namespace Luminumbra::Rendering
