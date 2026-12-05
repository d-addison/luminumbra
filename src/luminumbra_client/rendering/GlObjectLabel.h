#pragma once

#include <string>

namespace Luminumbra::Rendering::GlDebug {
// KHR_debug object identifiers that glad-less loaders cannot spell by name.
inline constexpr unsigned int kLabelBuffer = 0x82E0u;      // GL_BUFFER
inline constexpr unsigned int kLabelProgram = 0x82E2u;     // GL_PROGRAM
inline constexpr unsigned int kLabelVertexArray = 0x8074u; // GL_VERTEX_ARRAY
// Loader-independent declaration: GLenum and GLuint are unsigned int on both hosts.
// Objects must have been materialized by a bind or a direct-state-access creation.
void LabelGlObject(unsigned int identifier, unsigned int name, const std::string& label);
} // namespace Luminumbra::Rendering::GlDebug
