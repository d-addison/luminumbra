#pragma once

#include "../../ShaderReflection.h"

#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi::Gl {
// The program must have linked successfully in the current context. Captures
// both legacy bindings and active v1 resources without changing program state.
ReflectedLayout ReflectProgramLayout(GLuint program);
} // namespace Luminumbra::Rendering::Rhi::Gl
