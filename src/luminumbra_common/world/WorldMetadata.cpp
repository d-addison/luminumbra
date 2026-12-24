#include "WorldMetadata.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <string>

namespace Luminumbra::world {

std::string ValidateWorldSeedMetadata(const nlohmann::json& metadata) {
    const bool has_version = metadata.contains("seedConversionVersion");
    const bool has_seed = metadata.contains("resolvedSeed");
    if (!has_version && !has_seed)
        return {};
    if (!has_version || !has_seed)
        return "Corrupt world metadata: incomplete seed conversion pair.";
    const auto& version = metadata.at("seedConversionVersion");
    if (!version.is_number_integer() || version < 1)
        return "Corrupt world metadata: invalid seed conversion version.";
    if (version != kSeedConversionVersion)
        return "Unsupported future seed conversion version.";
    const auto& resolved = metadata.at("resolvedSeed");
    if (!resolved.is_number_integer() || resolved < 0 ||
        resolved > std::numeric_limits<std::uint32_t>::max())
        return "Corrupt world metadata: invalid resolved seed.";
    if (!metadata.contains("seed") || !metadata.at("seed").is_string() ||
        metadata.at("seed").get_ref<const std::string&>().empty())
        return "Corrupt world metadata: versioned seed requires nonempty seed text.";
    if (resolved.get<std::uint32_t>() !=
        ResolveWorldSeed(metadata.at("seed").get_ref<const std::string&>(), kSeedConversionVersion))
        return "Corrupt world metadata: resolved seed disagrees with seed conversion.";
    return {};
}

std::string ValidateTerrainMesherRevisionMetadata(const nlohmann::json& metadata) {
    if (!metadata.is_object() || !metadata.contains("terrainMesherRevision"))
        return {};
    const auto& revision = metadata.at("terrainMesherRevision");
    if (!revision.is_number_integer() || revision < 0 ||
        revision > std::numeric_limits<std::uint32_t>::max())
        return "Corrupt world metadata: invalid terrain mesher revision.";
    return {};
}

std::uint32_t ReadTerrainMesherRevision(const nlohmann::json& metadata) {
    return ValidateTerrainMesherRevisionMetadata(metadata).empty() &&
                   metadata.contains("terrainMesherRevision")
               ? metadata.at("terrainMesherRevision").get<std::uint32_t>()
               : 0u;
}

} // namespace Luminumbra::world
