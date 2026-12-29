#pragma once

#include "luminumbra_client/rendering/rhi/gl/LegacyResources.h"

#include <array>
#include <cstddef>
#include <glad/glad.h>
#include <gtest/gtest.h>
#include <string>

namespace RenderProbe {

// Resolve on each inspection. A deleted GL program can still be bound after
// its handle has retired, and its native name may eventually be reused.
[[nodiscard]] inline GLuint Program(Luminumbra::Rendering::Rhi::ProgramHandle handle) {
    return Luminumbra::Rendering::Rhi::Gl::program_name(handle);
}

// Source inspection requires a source link, since binaries have no attached shaders.
inline std::string LinkedSource(Luminumbra::Rendering::Rhi::ProgramHandle handle, GLenum stage) {
    const auto program = Program(handle);
    if (program == 0) {
        ADD_FAILURE() << "Cannot inspect a retired or empty program";
        return {};
    }
    std::array<GLuint, 3> stages{};
    GLsizei count = 0;
    glGetAttachedShaders(program, static_cast<GLsizei>(stages.size()), &count, stages.data());
    for (GLsizei i = 0; i < count; ++i) {
        const auto shader = stages[static_cast<std::size_t>(i)];
        GLint type = 0;
        glGetShaderiv(shader, GL_SHADER_TYPE, &type);
        if (static_cast<GLenum>(type) != stage) {
            continue;
        }
        GLint length = 0;
        glGetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &length);
        if (length <= 1) {
            break;
        }
        std::string source(static_cast<std::size_t>(length), '\0');
        GLsizei written = 0;
        glGetShaderSource(shader, length, &written, source.data());
        source.resize(static_cast<std::size_t>(written));
        return source;
    }
    ADD_FAILURE() << "No attached source for shader stage " << stage;
    return {};
}

} // namespace RenderProbe
