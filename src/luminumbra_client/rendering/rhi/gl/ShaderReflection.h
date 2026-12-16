#pragma once

#include "../../ShaderReflection.h"

#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi::Gl {
// The program must have linked successfully in the current context.
ReflectedLayout ReflectProgramLayout(GLuint program);
} // namespace Luminumbra::Rendering::Rhi::Gl
