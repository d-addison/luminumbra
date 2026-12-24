#pragma once

// Saved form of ExploredAreaRecord. The format is not frozen before 1.0.
//
// Little-endian, no padding:
//   "EXA1" | u16 version (1) | u8 flags (bit 0: incomplete) | u32 area_count |
//   areas ascending by (region_x, region_z, revision) | u64 FNV-1a
//   area (140 bytes): i32 region_x | i32 region_z | u32 generator revision | 128-byte column bitmap
// A world nobody has walked encodes to zero bytes and writes no member. A missing member means
// the history is unknown, not that the land is new.

#include "../world/ExploredAreaRecord.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>

namespace Luminumbra::Persistence {

inline constexpr const char* kExploredAreaPath = "chunks/region/explored-areas.exa";
inline constexpr std::uint16_t kExploredAreaFormatVersion = 1;
inline constexpr std::size_t kExploredAreaHeaderBytes = 4 + 2 + 1 + 4;
inline constexpr std::size_t kExploredAreaRecordBytes = 4 + 4 + 4 + 128;
inline constexpr std::size_t kMaxExploredAreaBytes =
    kExploredAreaHeaderBytes + world::ExploredAreaRecord::kMaxAreas * kExploredAreaRecordBytes + 8;

[[nodiscard]] std::string SerializeExploredAreas(const world::ExploredAreaRecord& record);

// Strict decode of a present member; `out` changes only on success. Refuses land made by a
// generator newer than `newest_revision`, which this build cannot reproduce.
[[nodiscard]] bool DecodeExploredAreas(std::string_view bytes,
                                       std::uint32_t newest_revision,
                                       world::ExploredAreaRecord& out,
                                       std::string& error);

// Reads and checks the member in a save directory. A missing member clears `out`.
// Errors start with "Corrupt explored areas:" unless the read was cancelled.
[[nodiscard]] bool ReadExploredAreaMember(const std::filesystem::path& save_dir,
                                          const std::stop_token& stop,
                                          std::uint32_t newest_revision,
                                          world::ExploredAreaRecord& out,
                                          std::string& error);

} // namespace Luminumbra::Persistence
