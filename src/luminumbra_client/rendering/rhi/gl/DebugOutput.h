#pragma once

#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi::Gl {

// Driver callback shared by installation and direct diagnostic message delivery.
// Records runtime health telemetry without requiring a GL context. Suppresses the
// known noisy driver ids before counting; ERROR type or HIGH severity is an error.
void GLAPIENTRY debug_message_router(GLenum source,
                                     GLenum type,
                                     GLuint id,
                                     GLenum severity,
                                     GLsizei length,
                                     const GLchar* message,
                                     const void* user_param);

} // namespace Luminumbra::Rendering::Rhi::Gl
