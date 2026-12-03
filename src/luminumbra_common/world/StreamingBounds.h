#pragma once

#include <cstddef>
#include <limits>

namespace Luminumbra::World {
inline constexpr std::size_t kStreamingMaxActiveChunks = 8192;
inline constexpr std::size_t kDefaultParkedBytesLimit = 256u * 1024u * 1024u;
// Heightmap-only terrain is the smallest parked payload: a 17 by 17 float lattice.
// SHIELD_WorldSystem checks this against the chunk dimensions without adding
// the core types dependency to every consumer of these bounds.
inline constexpr std::size_t kSmallestParkedChunkBytes = 17u * 17u * sizeof(float);
inline constexpr std::size_t kMaxParkedChunks =
    kDefaultParkedBytesLimit / kSmallestParkedChunkBytes;
static_assert(kMaxParkedChunks <=
              std::numeric_limits<std::size_t>::max() - kStreamingMaxActiveChunks);
inline constexpr std::size_t kMaxResidentAndParkedChunks =
    kStreamingMaxActiveChunks + kMaxParkedChunks;
} // namespace Luminumbra::World
