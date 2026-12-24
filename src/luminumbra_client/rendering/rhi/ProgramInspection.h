#pragma once

#include "../RenderResourceHandles.h"

#include <span>
#include <string>
#include <variant>
#include <vector>

namespace Luminumbra::Rendering::Rhi {

using UniformValue = std::variant<float, Vec2, Vec3, Vec4, int, bool>;

// A snapshot belongs to one linked generation. Editing never binds the program
// or redirects a stale snapshot to a replacement with the same uniform name.
class InspectedUniform {
public:
    const std::string& name() const {
        return m_name;
    }
    const UniformValue& value() const {
        return m_value;
    }
    [[nodiscard]] bool edit(const UniformValue& replacement) const;

private:
    friend std::vector<InspectedUniform> inspect_uniforms(ProgramHandle);
    InspectedUniform(ProgramHandle program, const char* name, const UniformValue& value)
        : m_program(program)
        , m_name(name)
        , m_value(value) {}

    ProgramHandle m_program;
    std::string m_name;
    UniformValue m_value;
};

[[nodiscard]] std::vector<InspectedUniform> inspect_uniforms(ProgramHandle program);

// Report-time constants are read from the requested linked generation only.
// The output must exactly match a vec3 or column-major mat4.
[[nodiscard]] bool
inspect_constant(ProgramHandle program, const char* name, std::span<float> output);

struct Extent;
// Interactive photos alone discard stale errors before inspecting the back buffer.
[[nodiscard]] bool read_photo_pixels(Extent extent, std::span<unsigned char> destination);

} // namespace Luminumbra::Rendering::Rhi
