#pragma once

#include <filesystem>

namespace luminumbra::test {

// Write held.lmesh and its single-level held-item manifest in a temporary directory.
void WriteHeldCard(const std::filesystem::path& directory);

// Write a two-joint LMS2 quad with a bind-pose centre four units from the origin.
void WriteTwoBoneMesh(const std::filesystem::path& path,
                      bool withLods = false,
                      bool withMorph = false);

} // namespace luminumbra::test
