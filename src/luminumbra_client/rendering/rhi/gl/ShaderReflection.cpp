#include "ShaderReflection.h"

#include <array>
#include <utility>

namespace Luminumbra::Rendering {

bool IsSamplerType(GLenum type) {
    switch (type) {
        case GL_SAMPLER_1D:
        case GL_SAMPLER_2D:
        case GL_SAMPLER_3D:
        case GL_SAMPLER_CUBE:
        case GL_SAMPLER_1D_SHADOW:
        case GL_SAMPLER_2D_SHADOW:
        case GL_SAMPLER_1D_ARRAY:
        case GL_SAMPLER_2D_ARRAY:
        case GL_SAMPLER_1D_ARRAY_SHADOW:
        case GL_SAMPLER_2D_ARRAY_SHADOW:
        case GL_SAMPLER_2D_MULTISAMPLE:
        case GL_SAMPLER_2D_MULTISAMPLE_ARRAY:
        case GL_SAMPLER_CUBE_SHADOW:
        case GL_SAMPLER_BUFFER:
        case GL_SAMPLER_2D_RECT:
        case GL_SAMPLER_2D_RECT_SHADOW:
        case GL_SAMPLER_CUBE_MAP_ARRAY:
        case GL_SAMPLER_CUBE_MAP_ARRAY_SHADOW:
        case GL_INT_SAMPLER_1D:
        case GL_INT_SAMPLER_2D:
        case GL_INT_SAMPLER_3D:
        case GL_INT_SAMPLER_CUBE:
        case GL_INT_SAMPLER_1D_ARRAY:
        case GL_INT_SAMPLER_2D_ARRAY:
        case GL_INT_SAMPLER_2D_MULTISAMPLE:
        case GL_INT_SAMPLER_2D_MULTISAMPLE_ARRAY:
        case GL_INT_SAMPLER_BUFFER:
        case GL_INT_SAMPLER_2D_RECT:
        case GL_INT_SAMPLER_CUBE_MAP_ARRAY:
        case GL_UNSIGNED_INT_SAMPLER_1D:
        case GL_UNSIGNED_INT_SAMPLER_2D:
        case GL_UNSIGNED_INT_SAMPLER_3D:
        case GL_UNSIGNED_INT_SAMPLER_CUBE:
        case GL_UNSIGNED_INT_SAMPLER_1D_ARRAY:
        case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY:
        case GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE:
        case GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE_ARRAY:
        case GL_UNSIGNED_INT_SAMPLER_BUFFER:
        case GL_UNSIGNED_INT_SAMPLER_2D_RECT:
        case GL_UNSIGNED_INT_SAMPLER_CUBE_MAP_ARRAY:
            return true;
        default:
            return false;
    }
}

namespace Rhi::Gl {
ReflectedLayout ReflectProgramLayout(GLuint program) {
    ReflectedLayout layout;
    if (program == 0)
        return layout;

    // --- Active uniforms: keep only the sampler-typed ones. The default-block
    // scalar/vector uniforms are validated by the uniform setters elsewhere; the
    // resource-binding contract is the samplers + blocks. ----------------------
    GLint num_uniforms = 0;
    glGetProgramInterfaceiv(program, GL_UNIFORM, GL_ACTIVE_RESOURCES, &num_uniforms);
    const std::array<GLenum, 3> uni_props = {GL_TYPE, GL_LOCATION, GL_NAME_LENGTH};
    for (GLint i = 0; i < num_uniforms; ++i) {
        std::array<GLint, 3> vals{};
        glGetProgramResourceiv(program,
                               GL_UNIFORM,
                               static_cast<GLuint>(i),
                               static_cast<GLsizei>(uni_props.size()),
                               uni_props.data(),
                               static_cast<GLsizei>(vals.size()),
                               nullptr,
                               vals.data());
        const GLenum type = static_cast<GLenum>(vals[0]);
        if (!IsSamplerType(type))
            continue;
        const GLint location = vals[1];
        const GLint name_len = vals[2];
        if (name_len <= 0)
            continue;
        std::string name(static_cast<size_t>(name_len), '\0');
        glGetProgramResourceName(
            program, GL_UNIFORM, static_cast<GLuint>(i), name_len, nullptr, name.data());
        if (!name.empty() && name.back() == '\0')
            name.pop_back();
        // Array samplers introspect as "name[0]"; normalise to the base name so a
        // pass declares the plain identifier it wrote in the shader.
        const auto bracket = name.find('[');
        if (bracket != std::string::npos)
            name.erase(bracket);

        ReflectedSampler s;
        s.name = name;
        s.type = type;
        s.location = location;
        s.unit = 0;
        if (location >= 0) {
            // Post-link the sampler holds its layout(binding=) default, else 0.
            glGetUniformiv(program, location, &s.unit);
        }
        layout.samplers.push_back(std::move(s));
    }

    // --- Uniform blocks (UBOs). ------------------------------------------------
    GLint num_ubo = 0;
    glGetProgramInterfaceiv(program, GL_UNIFORM_BLOCK, GL_ACTIVE_RESOURCES, &num_ubo);
    const std::array<GLenum, 2> blk_props = {GL_BUFFER_BINDING, GL_NAME_LENGTH};
    for (GLint i = 0; i < num_ubo; ++i) {
        std::array<GLint, 2> vals{};
        glGetProgramResourceiv(program,
                               GL_UNIFORM_BLOCK,
                               static_cast<GLuint>(i),
                               static_cast<GLsizei>(blk_props.size()),
                               blk_props.data(),
                               static_cast<GLsizei>(vals.size()),
                               nullptr,
                               vals.data());
        const GLint binding = vals[0];
        const GLint name_len = vals[1];
        if (name_len <= 0)
            continue;
        std::string name(static_cast<size_t>(name_len), '\0');
        glGetProgramResourceName(
            program, GL_UNIFORM_BLOCK, static_cast<GLuint>(i), name_len, nullptr, name.data());
        if (!name.empty() && name.back() == '\0')
            name.pop_back();
        layout.uniform_blocks.push_back(ReflectedBlock{std::move(name), binding});
    }

    // --- Shader-storage blocks (SSBOs). ---------------------------------------
    GLint num_ssbo = 0;
    glGetProgramInterfaceiv(program, GL_SHADER_STORAGE_BLOCK, GL_ACTIVE_RESOURCES, &num_ssbo);
    for (GLint i = 0; i < num_ssbo; ++i) {
        std::array<GLint, 2> vals{};
        glGetProgramResourceiv(program,
                               GL_SHADER_STORAGE_BLOCK,
                               static_cast<GLuint>(i),
                               static_cast<GLsizei>(blk_props.size()),
                               blk_props.data(),
                               static_cast<GLsizei>(vals.size()),
                               nullptr,
                               vals.data());
        const GLint binding = vals[0];
        const GLint name_len = vals[1];
        if (name_len <= 0)
            continue;
        std::string name(static_cast<size_t>(name_len), '\0');
        glGetProgramResourceName(program,
                                 GL_SHADER_STORAGE_BLOCK,
                                 static_cast<GLuint>(i),
                                 name_len,
                                 nullptr,
                                 name.data());
        if (!name.empty() && name.back() == '\0')
            name.pop_back();
        layout.storage_blocks.push_back(ReflectedBlock{std::move(name), binding});
    }

    // --- Fragment outputs (draw-buffer / attachment slots). -------------------
    GLint num_out = 0;
    glGetProgramInterfaceiv(program, GL_PROGRAM_OUTPUT, GL_ACTIVE_RESOURCES, &num_out);
    const std::array<GLenum, 2> out_props = {GL_LOCATION, GL_NAME_LENGTH};
    for (GLint i = 0; i < num_out; ++i) {
        std::array<GLint, 2> vals{};
        glGetProgramResourceiv(program,
                               GL_PROGRAM_OUTPUT,
                               static_cast<GLuint>(i),
                               static_cast<GLsizei>(out_props.size()),
                               out_props.data(),
                               static_cast<GLsizei>(vals.size()),
                               nullptr,
                               vals.data());
        const GLint location = vals[0];
        const GLint name_len = vals[1];
        if (name_len <= 0)
            continue;
        std::string name(static_cast<size_t>(name_len), '\0');
        glGetProgramResourceName(
            program, GL_PROGRAM_OUTPUT, static_cast<GLuint>(i), name_len, nullptr, name.data());
        if (!name.empty() && name.back() == '\0')
            name.pop_back();
        layout.outputs.push_back(ReflectedOutput{std::move(name), location});
    }

    return layout;
}

} // namespace Rhi::Gl

// Forward GL queries for passes that still hold a native program.
ReflectedLayout ReflectProgramLayout(unsigned int program) {
    return Rhi::Gl::ReflectProgramLayout(program);
}

} // namespace Luminumbra::Rendering
