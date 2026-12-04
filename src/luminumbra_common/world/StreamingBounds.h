#pragma once

#include <cstddef>
#include <limits>

namespace Luminumbra::World {
inline constexpr std::size_t kStreamingMaxActiveChunks = 8192;
inline constexpr std::size_t kDefaultParkedBytesLimit = 256u * 1024u * 1024u;
// A heightmap-only payload sizes the default count cap: a 17 by 17 float lattice.
// Water-only owners can retain fewer bytes; this is not a minimum payload size.
// SHIELD_WorldSystem checks this against the chunk dimensions without adding
// the core types dependency to every consumer of these bounds.
inline constexpr std::size_t kSmallestParkedChunkBytes = 17u * 17u * sizeof(float);
// Hard cap of 232210 parked chunks, regardless of payload size or byte limit.
// At the default 256 MiB byte limit this equals the admitted heightmap-only count.
// The world enforces this cap at every parking insertion.
inline constexpr std::size_t kMaxParkedChunks =
    kDefaultParkedBytesLimit / kSmallestParkedChunkBytes;
static_assert(kMaxParkedChunks <=
              std::numeric_limits<std::size_t>::max() - kStreamingMaxActiveChunks);
// Holds for every parked-byte limit, including 0 and limits above the default,
// because parking also enforces the count cap independently of bytes.
inline constexpr std::size_t kMaxResidentAndParkedChunks =
    kStreamingMaxActiveChunks + kMaxParkedChunks;
} // namespace Luminumbra::World
