#pragma once

#include "../RenderResourceHandles.h"
#include "../ShaderReflection.h"

#include <glm/glm.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace Luminumbra::Rendering {
class Shader;
}

namespace Luminumbra::Rendering::Rhi {

// Inputs are borrowed for synchronous creation on the render thread.
struct GraphicsProgramDesc {
    const std::string& vertex;
    const std::string& fragment;
    std::span<const std::string> feedback_varyings;
    const std::string& label;
    const std::string& debug_name;
    std::string_view geometry = {};
};

// Move-only ownership of a device registry entry. Commands borrow the handle,
// never the owner. Retirement invalidates all outstanding copies of the handle.
class Program {
public:
    Program() = default;
    ~Program() {
        reset();
    }
    Program(const Program&) = delete;
    Program& operator=(const Program&) = delete;
    Program(Program&& other) noexcept
        : m_handle(std::exchange(other.m_handle, {})) {}
    Program& operator=(Program&& other) noexcept {
        if (this != &other) {
            reset();
            m_handle = std::exchange(other.m_handle, {});
        }
        return *this;
    }

    [[nodiscard]] static Program graphics(const GraphicsProgramDesc& desc, std::string& diagnostic);
    void reset() noexcept;
    explicit operator bool() const;
    ProgramHandle handle() const {
        return m_handle;
    }
    const ReflectedLayout& reflected() const;
    void use() const;
    void use_for_replay() const;
    void label(const std::string& name) const;
    // Legacy compute passes cache these indices until command migration.
    int parameter_location(const char* name) const;

private:
    friend class ProgramRegistry;
    friend class ::Luminumbra::Rendering::Shader;
    // Publish only after Shader validates the linked layout.
    void declare_layout(const ExpectedLayout& layout) const;
    explicit Program(ProgramHandle handle)
        : m_handle(handle) {}
    ProgramHandle m_handle;
};

const ExpectedLayout* declared_layout(ProgramHandle program);
void bind_program(ProgramHandle program, bool preserve_for_replay = false);

// One loose parameter on its way to a backend other than OpenGL.
using UniformWrite = std::variant<int,
                                  float,
                                  glm::vec2,
                                  glm::vec3,
                                  glm::vec4,
                                  glm::mat2,
                                  glm::mat3,
                                  glm::mat4,
                                  std::span<const Vec3>,
                                  glm::ivec3,
                                  glm::uvec4,
                                  std::span<const glm::vec2>>;
// One loose parameter as a backend other than OpenGL holds it.
struct UniformRead {
    std::string name;
    std::variant<float, glm::vec2, glm::vec3, glm::vec4, int, bool, glm::mat4> value;
};
// Every loose parameter of one program, in the form its backend keeps.
struct UniformValues {
    ProgramHandle program;
    std::vector<std::byte> values;
};
class UniformReceiver {
public:
    virtual void set_uniform(ProgramHandle, std::string_view name, const UniformWrite&) = 0;
    // The parameters of a program that are no arrays and have one of the types above.
    // Empty for a program that is gone.
    virtual std::vector<UniformRead> read_uniforms(ProgramHandle) const {
        return {};
    }
    // The parameters of all programs, so that a replay can put them back. A program that
    // was reloaded or released in between keeps what it has.
    virtual std::vector<UniformValues> save_uniforms() const {
        return {};
    }
    virtual void restore_uniforms(std::span<const UniformValues>) noexcept {}

protected:
    ~UniformReceiver() = default;
};
// Sends every set_uniform below to the receiver. Null means OpenGL. Render thread
// only. Returns the receiver that was in use.
UniformReceiver* exchange_uniform_receiver(UniformReceiver* receiver);
bool has_uniform_receiver();

// Transitional loose parameters until the per-program block migration.
// Keep overloads in definition order so Doxygen can match the handle alias.
void set_uniform(ProgramHandle program, std::string_view name, const glm::ivec3& value);
void set_uniform(ProgramHandle program, std::string_view name, std::span<const glm::vec2> values);
void set_uniform(ProgramHandle program, std::string_view name, std::span<const Vec3> values);
void set_uniform(ProgramHandle program, std::string_view name, bool value);
void set_uniform(ProgramHandle program, std::string_view name, int value);
void set_uniform(ProgramHandle program, std::string_view name, float value);
void set_uniform(ProgramHandle program, std::string_view name, const glm::vec2& value);
void set_uniform(ProgramHandle program, std::string_view name, float x, float y);
void set_uniform(ProgramHandle program, std::string_view name, const glm::vec3& value);
void set_uniform(ProgramHandle program, std::string_view name, float x, float y, float z);
void set_uniform(ProgramHandle program, std::string_view name, const glm::vec4& value);
void set_uniform(ProgramHandle program, std::string_view name, const glm::uvec4& value);
void set_uniform(ProgramHandle program, std::string_view name, float x, float y, float z, float w);
void set_uniform(ProgramHandle program, std::string_view name, const glm::mat2& mat);
void set_uniform(ProgramHandle program, std::string_view name, const glm::mat3& mat);
void set_uniform(ProgramHandle program, std::string_view name, const glm::mat4& mat);

} // namespace Luminumbra::Rendering::Rhi
