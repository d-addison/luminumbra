#pragma once

#include <cstddef>

namespace luminumbra::ai {
// Shared by policy admission and the creature snapshot codec.
inline constexpr std::size_t kMaxCreatures = 16384;
inline constexpr std::size_t kMaxCreatureString = 1024;
inline constexpr std::size_t kMaxCreatureVector = 256;
} // namespace luminumbra::ai
