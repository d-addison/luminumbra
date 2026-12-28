#pragma once

#include <cstddef>
#include <cstdint>

// Bounds shared by the creature save format and the distant policy admission. The
// policy is engine-side and must not include the creature persistence header.
namespace luminumbra::ai {

inline constexpr std::size_t kMaxCreatures = 16384;
inline constexpr std::size_t kMaxCreatureString = 1024;
inline constexpr std::size_t kMaxCreatureVector = 256;
inline constexpr std::uint32_t kMaxCreatureHealthPoints = 100'000;

} // namespace luminumbra::ai
