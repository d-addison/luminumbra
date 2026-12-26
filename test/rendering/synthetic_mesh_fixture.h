#pragma once

#include <filesystem>

namespace luminumbra::test {

// Write a two-joint LMS2 quad with a bind-pose centre four units from the origin.
void WriteTwoBoneMesh(const std::filesystem::path& path,
                      bool withLods = false,
                      bool withMorph = false);

} // namespace luminumbra::test
