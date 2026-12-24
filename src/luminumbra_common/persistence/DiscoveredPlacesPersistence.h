#pragma once

// Saved form of DiscoveredPlaces. The format is not frozen before 1.0.
//
// Little-endian, no padding:
//   "DPL1" | u16 version (1) | u32 place_count | places in discovery order | u64 FNV-1a
//   place: u8 kind_length | kind bytes | i32 x | i32 y | i32 z | u64 tick
// A world without discoveries encodes to zero bytes and writes no member.

#include "../world/DiscoveredPlaces.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>

namespace Luminumbra::Persistence {

inline constexpr const char* kDiscoveredPlacesPath = "chunks/region/discovered-places.dpl";
inline constexpr std::uint16_t kDiscoveredPlacesFormatVersion = 1;
inline constexpr std::size_t kDiscoveredPlacesHeaderBytes = 4 + 2 + 4;
inline constexpr std::size_t kMaxDiscoveredPlacesBytes =
    kDiscoveredPlacesHeaderBytes +
    world::DiscoveredPlaces::kMaxPlaces * (1 + world::DiscoveredPlaces::kMaxKindBytes + 3 * 4 + 8) +
    8;

[[nodiscard]] std::string SerializeDiscoveredPlaces(const world::DiscoveredPlaces& places);

// Strict decode of a present member; `out` changes only on success.
[[nodiscard]] bool
DecodeDiscoveredPlaces(std::string_view bytes, world::DiscoveredPlaces& out, std::string& error);

// Reads and checks the member in a save directory. A missing member clears `out`.
// Errors start with "Corrupt discovered places:" unless the read was cancelled.
[[nodiscard]] bool ReadDiscoveredPlacesMember(const std::filesystem::path& save_dir,
                                              const std::stop_token& stop,
                                              world::DiscoveredPlaces& out,
                                              std::string& error);

} // namespace Luminumbra::Persistence
