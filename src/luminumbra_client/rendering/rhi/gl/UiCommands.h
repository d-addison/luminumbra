#pragma once

namespace Luminumbra::Rendering::Rhi {
struct UiClear;
struct UiCopy;
namespace Gl {
bool clear_ui(const UiClear& command);
bool copy_ui(const UiCopy& command);
} // namespace Gl
} // namespace Luminumbra::Rendering::Rhi
