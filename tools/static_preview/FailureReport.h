#pragma once

#include <filesystem>

namespace Luminumbra::Viewport {
// Accept an inspectable output directory only when failure.json does not exist.
bool CanWriteFailureReport(const std::filesystem::path& output);
} // namespace Luminumbra::Viewport
