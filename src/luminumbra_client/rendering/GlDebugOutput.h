#pragma once

// Direct GL diagnostics can inject driver messages and observe the same
// counters as the RHI. Startup and pass code need only the RHI interfaces.
#include "rhi/DebugOutput.h"
#include "rhi/gl/DebugOutput.h"

namespace Luminumbra::Rendering::GlDebug {
using Rhi::Gl::debug_message_router;
} // namespace Luminumbra::Rendering::GlDebug
