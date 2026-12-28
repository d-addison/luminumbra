#include "../ProgramInspection.h"
#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "../Program.h"
#include "../ReadPixels.h"
#include "LegacyResources.h"
#include "core/Log.h"

#include <algorithm>
#include <concepts>
#include <glad/glad.h>
#include <glm/gtc/type_ptr.hpp>

namespace Luminumbra::Rendering::Rhi {

std::vector<InspectedUniform> inspect_uniforms(ProgramHandle program) {
    std::vector<InspectedUniform> uniforms;
    if (const auto* receiver = current_device().uniforms()) {
        for (const auto& read : receiver->read_uniforms(program))
            std::visit(
                [&]<typename T>(const T& value) {
                    if constexpr (!std::same_as<T, glm::mat4>)
                        uniforms.push_back(InspectedUniform(program, read.name.c_str(), value));
                },
                read.value);
        return uniforms;
    }
    const GLuint native = Gl::program_name(program);
    if (!native)
        return uniforms;

    GLint count = 0, capacity = 0;
    glGetProgramiv(native, GL_ACTIVE_UNIFORMS, &count);
    glGetProgramiv(native, GL_ACTIVE_UNIFORM_MAX_LENGTH, &capacity);
    if (capacity <= 0)
        return uniforms;

    std::vector<char> name(static_cast<std::size_t>(capacity));
    for (GLint i = 0; i < count; ++i) {
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(
            native, static_cast<GLuint>(i), capacity, nullptr, &size, &type, name.data());
        if (size != 1)
            continue;
        const GLint location = glGetUniformLocation(native, name.data());
        if (location < 0)
            continue;

        UniformValue value;
        switch (type) {
            case GL_FLOAT:
                glGetUniformfv(native, location, &value.emplace<float>());
                break;
            case GL_FLOAT_VEC2:
                glGetUniformfv(native, location, &value.emplace<Vec2>(0.0f).x);
                break;
            case GL_FLOAT_VEC3:
                glGetUniformfv(native, location, &value.emplace<Vec3>(0.0f).x);
                break;
            case GL_FLOAT_VEC4:
                glGetUniformfv(native, location, &value.emplace<Vec4>(0.0f).x);
                break;
            case GL_INT:
            case GL_BOOL: {
                GLint integer = 0;
                glGetUniformiv(native, location, &integer);
                if (type == GL_BOOL)
                    value = integer != 0;
                else
                    value = integer;
                break;
            }
            default:
                continue;
        }
        uniforms.push_back(InspectedUniform(program, name.data(), value));
    }
    return uniforms;
}

bool InspectedUniform::edit(const UniformValue& replacement) const {
    if (auto* receiver = current_device().uniforms()) {
        if (m_value.index() != replacement.index())
            return false;
        const auto known = receiver->read_uniforms(m_program);
        if (std::ranges::find(known, m_name, &UniformRead::name) == known.end())
            return false;
        std::visit([&](const auto& value) { set_uniform(m_program, m_name, value); }, replacement);
        return true;
    }
    const GLuint native = Gl::program_name(m_program);
    if (!native || m_value.index() != replacement.index())
        return false;
    const GLint location = glGetUniformLocation(native, m_name.c_str());
    if (location < 0)
        return false;

    std::visit(
        [&]<typename T>(const T& value) {
            if constexpr (std::same_as<T, float>)
                glProgramUniform1f(native, location, value);
            else if constexpr (std::same_as<T, Vec2>)
                glProgramUniform2fv(native, location, 1, &value.x);
            else if constexpr (std::same_as<T, Vec3>)
                glProgramUniform3fv(native, location, 1, &value.x);
            else if constexpr (std::same_as<T, Vec4>)
                glProgramUniform4fv(native, location, 1, &value.x);
            else
                glProgramUniform1i(native, location, static_cast<GLint>(value));
        },
        replacement);
    return true;
}

bool inspect_constant(ProgramHandle program, const char* name, std::span<float> output) {
    if (const auto* receiver = current_device().uniforms()) {
        const auto known = receiver->read_uniforms(program);
        const auto found = std::ranges::find(known, name ? name : "", &UniformRead::name);
        if (found == known.end())
            return false;
        const auto copy = [&](const float* from, std::size_t count) {
            if (output.size() != count)
                return false;
            std::copy_n(from, count, output.begin());
            return true;
        };
        if (const auto* vector = std::get_if<glm::vec3>(&found->value))
            return copy(glm::value_ptr(*vector), 3);
        if (const auto* matrix = std::get_if<glm::mat4>(&found->value))
            return copy(glm::value_ptr(*matrix), 16);
        return false;
    }
    const auto native = Gl::program_name(program);
    if (!native || !name || (output.size() != 3 && output.size() != 16))
        return false;
    const GLint location = glGetUniformLocation(native, name);
    if (location < 0)
        return false;
    GLuint index = GL_INVALID_INDEX;
    glGetUniformIndices(native, 1, &name, &index);
    if (index == GL_INVALID_INDEX)
        return false;
    GLint type = 0;
    glGetActiveUniformsiv(native, 1, &index, GL_UNIFORM_TYPE, &type);
    if (type != (output.size() == 3 ? GL_FLOAT_VEC3 : GL_FLOAT_MAT4))
        return false;
    glGetUniformfv(native, location, output.data());
    return glGetError() == GL_NO_ERROR;
}

bool read_photo_pixels(Extent extent, std::span<unsigned char> destination) {
    if (without_opengl())
        return read_pixels(
            WindowBackBuffer{extent}, {0, 0, extent}, PixelFormat::RGB8, destination);
    unsigned stale_errors = 0;
    for (unsigned query = 0; query < 8; ++query) {
        if (glGetError() == GL_NO_ERROR)
            break;
        ++stale_errors;
    }
    if (stale_errors != 0)
        LUMINUMBRA_CORE_WARN("Photo readback cleared {} pre-existing GL errors", stale_errors);

    if (read_pixels(WindowBackBuffer{extent}, {0, 0, extent}, PixelFormat::RGB8, destination))
        return true;
    // read_pixels already made the first of the eight error queries.
    for (unsigned query = 1; query < 8; ++query) {
        if (glGetError() == GL_NO_ERROR)
            break;
    }
    return false;
}

} // namespace Luminumbra::Rendering::Rhi
