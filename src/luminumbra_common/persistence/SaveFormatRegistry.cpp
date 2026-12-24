#include "SaveFormatRegistry.h"

#include "SavedInputLimits.h"
#include "SavedJsonAdmission.h"
#include "core/Crc32.h"
#include "world/FarLodStore.h"

#include <nlohmann/json.hpp>

#include <limits>
#include <utility>

namespace Luminumbra::Persistence {
namespace {

constexpr std::uint16_t kVersionMarker = 0xffff;
constexpr const char* kMajor = "format_major";
constexpr const char* kMinor = "format_minor";
constexpr const char* kChecksum = "format_crc32";

std::uint16_t ReadWord(std::string_view bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset]) |
                                      (static_cast<unsigned char>(bytes[offset + 1]) << 8));
}

void AppendWord(std::string& bytes, std::uint16_t word) {
    bytes.push_back(static_cast<char>(word & 0xffu));
    bytes.push_back(static_cast<char>(word >> 8));
}

bool UnsignedField(const nlohmann::json& document,
                   std::string_view name,
                   std::uint32_t maximum = std::numeric_limits<std::uint32_t>::max()) {
    const auto field = document.find(name);
    return field != document.end() && field->is_number_integer() &&
           (field->is_number_unsigned() || field->get<std::int64_t>() >= 0) &&
           field->get<std::uint64_t>() <= maximum;
}

bool ManifestIdentity(const nlohmann::json& document) {
    return document.is_object() && document.contains("schema") &&
           (document.at("schema") == FormatGate::kManifestSchema ||
            document.at("schema") == FormatGate::kIndexedSchema) &&
           document.contains("container") && document.at("container").is_string() &&
           document.at("container").get_ref<const std::string&>() == FormatGate::kRegionMagic &&
           UnsignedField(document, "container_version") &&
           document.at("container_version") == FormatGate::kRegionRevision &&
           UnsignedField(document, "terrainGenerationRevision") &&
           UnsignedField(document, "authorityRulesRevision");
}

bool ManifestChecksum(const nlohmann::json& document, std::uint32_t& checksum) {
    std::string compact;
    if (!BoundedJsonDump(document, SavedInputLimits::kManifestBytes, compact))
        return false;
    Core::Crc32Accumulator crc;
    crc.Update(compact.data(), compact.size());
    checksum = crc.Value();
    return true;
}

} // namespace

std::string FormatGate::CheckVersion(SaveFormatVersion stored) const {
    if (stored.major == 0)
        return kPreStableSaveMessage;
    if (!stable() || stored.major != kFrozenSaveVersion.major || version.major != stored.major ||
        stored.minor > version.minor)
        return "unsupported future save format " + std::to_string(stored.major) + "." +
               std::to_string(stored.minor);
    if (stored.minor < version.minor)
        return "save format requires a forward migration";
    return {};
}

std::string FormatGate::CheckMetadata(const nlohmann::json& document) const {
    if (!document.is_object())
        return "corrupt save format header";
    if (!document.contains(kMajor) && !document.contains(kMinor))
        return stable() ? kPreStableSaveMessage : "";
    constexpr auto maximum = std::numeric_limits<std::uint16_t>::max();
    if (!UnsignedField(document, kMajor, maximum) || !UnsignedField(document, kMinor, maximum))
        return "corrupt save format version";
    return CheckVersion(
        {document.at(kMajor).get<std::uint16_t>(), document.at(kMinor).get<std::uint16_t>()});
}

void FormatGate::Stamp(nlohmann::json& document) const {
    if (stable()) {
        document[kMajor] = version.major;
        document[kMinor] = version.minor;
    }
}

std::string
FormatGate::ReadPrefix(SaveArtifact kind, std::string_view bytes, std::uint32_t& checksum) const {
    const bool region = kind == SaveArtifact::Region;
    if (!region && kind != SaveArtifact::FarOverlay)
        return "invalid binary save artifact";
    if (!bytes.starts_with(region ? kRegionMagic : kFarMagic))
        return region ? "region file is missing the LMR1 magic"
                      : "corrupt or unknown far-LOD payload magic";
    if (bytes.size() < kLegacyPrefix)
        return region ? "truncated region file header"
                      : "corrupt far-LOD payload: truncated version";
    const auto revision = ReadWord(bytes, 4);
    const auto legacy = region ? kRegionRevision : kFarRevision;
    if (!stable()) {
        if (revision < legacy)
            return kLegacyObsoleteMessage;
        if (revision > legacy)
            return (region ? "unsupported future LMR1 container version "
                           : "unsupported future far-LOD payload version ") +
                   std::to_string(revision);
        checksum = 0;
        return {};
    }
    if (revision <= legacy)
        return kPreStableSaveMessage;
    if (revision != kVersionMarker)
        return "unsupported future binary save revision " + std::to_string(revision);
    if (bytes.size() < kStablePrefix)
        return "truncated save format version or checksum";
    if (const auto error = CheckVersion({ReadWord(bytes, 6), ReadWord(bytes, 8)}); !error.empty())
        return error;
    checksum = ReadWord(bytes, 10) | (static_cast<std::uint32_t>(ReadWord(bytes, 12)) << 16);
    return {};
}

std::string FormatGate::Prefix(SaveArtifact kind, std::uint32_t checksum) const {
    const bool region = kind == SaveArtifact::Region;
    if (!region && kind != SaveArtifact::FarOverlay)
        return {};
    std::string bytes(region ? kRegionMagic : kFarMagic);
    if (!stable()) {
        AppendWord(bytes, region ? kRegionRevision : kFarRevision);
        return bytes;
    }
    AppendWord(bytes, kVersionMarker);
    AppendWord(bytes, version.major);
    AppendWord(bytes, version.minor);
    AppendWord(bytes, static_cast<std::uint16_t>(checksum));
    AppendWord(bytes, static_cast<std::uint16_t>(checksum >> 16));
    return bytes;
}

std::string SaveFormatRegistry::CheckManifest(const nlohmann::json& document,
                                              std::string_view bytes) const {
    if (bytes.size() > SavedInputLimits::kManifestBytes)
        return "world manifest exceeds compatibility limit";
    if (!document.is_object() || !document.contains("schema") ||
        (document.at("schema") != FormatGate::kManifestSchema &&
         document.at("schema") != FormatGate::kIndexedSchema))
        return "corrupt or unknown world manifest schema";
    if (const auto error = gate_.CheckMetadata(document); !error.empty())
        return error;
    if (!ManifestIdentity(document) || !UnsignedField(document, kChecksum) ||
        !AdmitJsonValueDepth(document))
        return "corrupt world manifest identity or checksum";
    auto body = document;
    body.erase(kChecksum);
    std::uint32_t checksum = 0;
    if (!ManifestChecksum(body, checksum) || checksum != document.at(kChecksum))
        return "world manifest CRC mismatch";
    std::string canonical;
    if (!BoundedJsonDump(document, SavedInputLimits::kManifestBytes, canonical, 4) ||
        bytes != canonical)
        return "noncanonical world manifest";
    return {};
}

std::string SaveFormatRegistry::EncodeManifest(const nlohmann::json& document,
                                               std::string& bytes) const {
    if (const auto error = gate_.CheckVersion(gate_.version); !error.empty())
        return error;
    if (!ManifestIdentity(document) || !AdmitJsonValueDepth(document))
        return "invalid world manifest";
    auto candidate = document;
    candidate.erase(kChecksum);
    gate_.Stamp(candidate);
    std::uint32_t checksum = 0;
    if (!ManifestChecksum(candidate, checksum))
        return "invalid or oversized world manifest";
    candidate[kChecksum] = checksum;
    if (!BoundedJsonDump(candidate, SavedInputLimits::kManifestBytes, bytes, 4))
        return "invalid or oversized world manifest";
    return {};
}

std::string SaveFormatRegistry::DecodeManifest(std::string_view bytes,
                                               nlohmann::json& document) const {
    if (bytes.size() > SavedInputLimits::kManifestBytes ||
        !SavedInputLimits::JsonDepthAllowed(bytes))
        return "world manifest exceeds compatibility limit";
    auto candidate = nlohmann::json::parse(bytes, nullptr, false);
    if (const auto error = CheckManifest(candidate, bytes); !error.empty())
        return error;
    document = std::move(candidate);
    return {};
}

bool SaveFormatRegistry::RegisterMigration(std::uint16_t from_minor,
                                           std::uint16_t to_minor,
                                           Migration fn) {
    if (!fn || to_minor != from_minor + 1 || to_minor > gate_.version.minor)
        return false;
    return steps_.try_emplace(from_minor, std::move(fn)).second;
}

std::string SaveFormatRegistry::Validate(SaveArtifact kind, std::string_view bytes) const {
    switch (kind) {
        case SaveArtifact::Region: {
            std::vector<RegionRecord> records;
            return DecodeRegion(bytes, records);
        }
        case SaveArtifact::FarOverlay: {
            World::FarLodTile tile;
            return DecodeFar(bytes, tile);
        }
        case SaveArtifact::Manifest: {
            nlohmann::json document;
            return DecodeManifest(bytes, document);
        }
    }
    return "unknown save artifact";
}

std::string SaveFormatRegistry::Migrate(SaveArtifact kind,
                                        SaveFormatVersion from,
                                        std::string_view input,
                                        std::string& output) const {
    if (from.major == 0)
        return kPreStableSaveMessage;
    if (from.major != kFrozenSaveVersion.major || gate_.version.major != from.major ||
        from.minor > gate_.version.minor)
        return "unsupported future save format or downgrade";
    for (auto minor = from.minor; minor < gate_.version.minor; ++minor) {
        if (!steps_.contains(minor))
            return "missing save format migration step";
    }
    if (auto error = SaveFormatRegistry(from).Validate(kind, input); !error.empty())
        return error;
    std::string staged(input);
    while (from.minor < gate_.version.minor) {
        try {
            if (!steps_.at(from.minor)(kind, staged))
                return "save format migration failed";
        } catch (...) {
            return "save format migration failed";
        }
        ++from.minor;
        if (auto error = SaveFormatRegistry(from).Validate(kind, staged); !error.empty())
            return error;
    }
    output.swap(staged);
    return {};
}

} // namespace Luminumbra::Persistence
