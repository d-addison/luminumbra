#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace Luminumbra::Rendering::Rhi::Gl::CallGuard {

// Fills the OpenGL function table for a process that has no OpenGL context. Every function
// then does nothing, and its first use is logged as an error: some code still goes around the
// device. Loading a real context replaces the table.
[[nodiscard]] bool install();

// The functions used since install(), in the order of their first use.
std::vector<std::string> used();

} // namespace Luminumbra::Rendering::Rhi::Gl::CallGuard
