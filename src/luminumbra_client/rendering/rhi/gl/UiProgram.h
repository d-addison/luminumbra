#pragma once
#include "../../AttributedGl.h"
#include "../Program.h"

namespace Luminumbra::Rendering::Rhi::Gl {
// Adopt a linked program from the shared embedded UI shader library.
Program adopt_ui_program(AttributedGl::Program program);
} // namespace Luminumbra::Rendering::Rhi::Gl
