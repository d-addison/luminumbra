#include "WorldMetadata.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <iomanip>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>

namespace Luminumbra::world {

std::uint32_t ResolveWorldSeed(const std::string& seedStr, std::uint32_t conversion_version) {
    if (conversion_version != 0 && conversion_version != kSeedConversionVersion)
        throw std::invalid_argument("Unsupported seed conversion version.");
    if (seedStr.empty()) {
        return std::random_device{}();
    }

    try {
        // Use std::stoull for 64-bit seed range, then cast
        return static_cast<uint32_t>(std::stoull(seedStr));
    } catch (...) {
        if (conversion_version == 0) {
            const std::hash<std::string> hasher;
            return static_cast<std::uint32_t>(hasher(seedStr));
        }
        std::uint64_t hash = UINT64_C(14695981039346656037);
        for (const char byte : seedStr) {
            hash ^= static_cast<unsigned char>(byte);
            hash *= UINT64_C(1099511628211);
        }
        return static_cast<std::uint32_t>(hash ^ (hash >> 32));
    }
}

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

std::string ValidateRockKitMetadata(const nlohmann::json& metadata) {
    if (!metadata.is_object() || !metadata.contains("rockKit"))
        return {};
    const auto& value = metadata.at("rockKit");
    if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        if (text.size() == 16 && text.find_first_not_of("0123456789abcdef") == std::string::npos &&
            text.find_first_not_of('0') != std::string::npos)
            return {};
    }
    return "Corrupt world metadata: invalid rock kit.";
}

std::uint64_t ReadRockKit(const nlohmann::json& metadata) {
    if (!metadata.is_object() || !metadata.contains("rockKit") ||
        !ValidateRockKitMetadata(metadata).empty())
        return 0;
    return std::stoull(metadata.at("rockKit").get<std::string>(), nullptr, 16);
}

std::string RockKitText(std::uint64_t digest) {
    std::ostringstream text;
    text << std::hex << std::setw(16) << std::setfill('0') << digest;
    return text.str();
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
