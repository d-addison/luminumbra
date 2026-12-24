#pragma once

#include "core/EngineVersion.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace Luminumbra::World {
struct FarLodTile;
}

namespace Luminumbra::Persistence {

enum class SaveArtifact {
    Region,
    FarOverlay,
    Manifest
};

struct SaveFormatVersion {
    std::uint16_t major;
    std::uint16_t minor;
    bool operator==(const SaveFormatVersion&) const = default;
};

inline constexpr SaveFormatVersion kFrozenSaveVersion{1, 0};

enum class SaveFormatPolicy {
    Legacy,
    Stable
};
inline constexpr auto kSaveFormatPolicy = luminumbra::core::kEngineVersionNumeric.starts_with("0.")
                                              ? SaveFormatPolicy::Legacy
                                              : SaveFormatPolicy::Stable;

inline constexpr const char* kLegacyObsoleteMessage =
    "This world predates the v0.3.0 format and cannot be opened. Create a new world; migration "
    "is not supported.";
inline constexpr const char* kPreStableSaveMessage =
    "This world predates the v1.0.0 format and cannot be opened. Create a new world; migration "
    "is not supported.";

// The legacy codec revision and the stable format version are independent. The six-byte
// legacy prefix grows by two version words and a CRC. All binary fields are little-endian.
struct FormatGate {
    SaveFormatPolicy policy = kSaveFormatPolicy;
    SaveFormatVersion version = kFrozenSaveVersion;

    static constexpr std::size_t kLegacyPrefix = 6;
    static constexpr std::size_t kStablePrefix = 14;
    static constexpr std::string_view kRegionMagic = "LMR1";
    static constexpr std::string_view kFarMagic = "FSD2";
    static constexpr std::uint16_t kRegionRevision = 2;
    static constexpr std::uint16_t kFarRevision = 3;
    static constexpr const char* kManifestSchema = "luminumbra.persistence.world_manifest.v1";
    static constexpr const char* kIndexedSchema = "luminumbra.persistence.world_manifest.v2";

    [[nodiscard]] constexpr bool stable() const {
        return policy == SaveFormatPolicy::Stable;
    }
    [[nodiscard]] constexpr std::size_t prefix_size() const {
        return stable() ? kStablePrefix : kLegacyPrefix;
    }
    [[nodiscard]] std::string CheckVersion(SaveFormatVersion stored) const;
    [[nodiscard]] std::string CheckMetadata(const nlohmann::json& document) const;
    void Stamp(nlohmann::json& document) const;

    // The region reader streams the body after admitting its directory. Compare the
    // returned checksum only after the last record, before releasing any records.
    [[nodiscard]] std::string
    ReadPrefix(SaveArtifact kind, std::string_view bytes, std::uint32_t& checksum) const;
    [[nodiscard]] std::string Prefix(SaveArtifact kind, std::uint32_t checksum) const;
};

// Keep compressed records intact across reads and merges, including noncanonical LZ4 blocks.
struct RegionRecord {
    std::uint64_t id = 0;
    std::uint8_t lod_level = 0;
    std::uint8_t flags = 0;
    std::uint32_t uncompressed_size = 0;
    std::string compressed_payload;
};

// In-memory entry points share the streaming file codecs. A nonempty diagnostic leaves
// the destination unchanged. No migration callback receives a file or a live world.
class SaveFormatRegistry {
public:
    explicit SaveFormatRegistry(SaveFormatVersion version = kFrozenSaveVersion)
        : gate_{SaveFormatPolicy::Stable, version} {}

    [[nodiscard]] std::string DecodeRegion(std::string_view bytes,
                                           std::vector<RegionRecord>& records) const;
    [[nodiscard]] std::string EncodeRegion(const std::vector<RegionRecord>& records,
                                           std::string& bytes) const;
    [[nodiscard]] std::string DecodeFar(std::string_view bytes, World::FarLodTile& tile) const;
    [[nodiscard]] std::string EncodeFar(const World::FarLodTile& tile, std::string& bytes) const;
    [[nodiscard]] std::string DecodeManifest(std::string_view bytes,
                                             nlohmann::json& document) const;
    [[nodiscard]] std::string EncodeManifest(const nlohmann::json& document,
                                             std::string& bytes) const;
    [[nodiscard]] std::string CheckManifest(const nlohmann::json& document,
                                            std::string_view bytes) const;

    // Each step consumes a validated file and produces a complete next-minor file.
    // The registry verifies that output before any subsequent step or publication.
    using Migration = std::function<bool(SaveArtifact, std::string&)>;
    [[nodiscard]] bool
    RegisterMigration(std::uint16_t from_minor, std::uint16_t to_minor, const Migration& fn);
    [[nodiscard]] std::string Migrate(SaveArtifact kind,
                                      SaveFormatVersion from,
                                      std::string_view input,
                                      std::string& output) const;

private:
    [[nodiscard]] std::string Validate(SaveArtifact kind, std::string_view bytes) const;

    FormatGate gate_;
    std::map<std::uint16_t, Migration> steps_;
};

} // namespace Luminumbra::Persistence
