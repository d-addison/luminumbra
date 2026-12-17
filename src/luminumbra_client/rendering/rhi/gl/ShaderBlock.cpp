#include "../ShaderBlock.h"
#include "FrameBuffers.h"
#include "LegacyResources.h"

namespace Luminumbra::Rendering::Rhi {

ShaderBlockBinding::ShaderBlockBinding(GpuFrameArena& arena,
                                       ProgramHandle program,
                                       const ShaderResource& block,
                                       std::span<const std::byte> bytes) {
    const auto name = Gl::program_name(program);
    if (!name)
        return;
    GLint current = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &current);
    if (static_cast<GLuint>(current) != name)
        return;

    const bool uniform = block.kind == "uniform_block";
    const auto allocation = arena.allocate(
        bytes.size(), uniform ? GpuFrameArena::Use::Uniform : GpuFrameArena::Use::Storage);
    if (!allocation)
        return;
    const auto buffer = Gl::buffer_name(allocation.buffer);
    if (!buffer)
        return;
    std::memcpy(allocation.data, bytes.data(), bytes.size());

    m_target = uniform ? GL_UNIFORM_BUFFER : GL_SHADER_STORAGE_BUFFER;
    m_slot = static_cast<GLuint>(block.gl_slot);
    const GLenum binding = uniform ? GL_UNIFORM_BUFFER_BINDING : GL_SHADER_STORAGE_BUFFER_BINDING;
    glGetIntegerv(binding, &m_generic);
    glGetIntegeri_v(binding, m_slot, &m_indexed);
    if (m_indexed) {
        glGetInteger64i_v(
            uniform ? GL_UNIFORM_BUFFER_START : GL_SHADER_STORAGE_BUFFER_START, m_slot, &m_start);
        glGetInteger64i_v(
            uniform ? GL_UNIFORM_BUFFER_SIZE : GL_SHADER_STORAGE_BUFFER_SIZE, m_slot, &m_size);
    }
    glBindBufferRange(m_target,
                      m_slot,
                      buffer,
                      static_cast<GLintptr>(allocation.offset),
                      static_cast<GLsizeiptr>(allocation.bytes));
}

ShaderBlockBinding::~ShaderBlockBinding() {
    if (!m_target)
        return;
    if (m_indexed && m_size > 0) {
        glBindBufferRange(m_target,
                          m_slot,
                          static_cast<GLuint>(m_indexed),
                          static_cast<GLintptr>(m_start),
                          static_cast<GLsizeiptr>(m_size));
    } else {
        glBindBufferBase(m_target, m_slot, static_cast<GLuint>(m_indexed));
    }
    glBindBuffer(m_target, static_cast<GLuint>(m_generic));
}

} // namespace Luminumbra::Rendering::Rhi
