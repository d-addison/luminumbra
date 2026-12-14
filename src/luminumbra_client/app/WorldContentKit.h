#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::App {

struct KitPart {
    std::string kind;
    std::string soundId;
    std::vector<std::string> lodGlbs; // Index is the contiguous LOD level.
};

struct BiomeContent {
    std::uint8_t id;
    std::string name;
    std::map<std::string, std::string> surfaceParts; // Palette slot to part ID.
    std::vector<std::string> scatterParts;           // Atlas order.
};

struct WorldContentKit {
    static constexpr int materialVersion = 1;
    static constexpr int acousticVersion = 1;
    std::string kitId;
    std::map<std::string, KitPart> parts;
    std::vector<BiomeContent> biomes; // First-match order, not indexed by biome ID.
};

// The caller supplies immutable, profile-validated GLBs keyed by snapshot basename.
// Admission verifies the exact bytes and all joins before returning any metadata.
// Throws std::invalid_argument on malformed input or a mismatched reviewed pin.
using KitGlbs = std::map<std::string, std::span<const std::uint8_t>>;
[[nodiscard]] WorldContentKit LoadWorldContentKit(std::string_view atlas,
                                                  std::string_view bindings,
                                                  std::string_view manifest,
                                                  const KitGlbs& glbs,
                                                  std::string_view expectedSha256);

} // namespace Luminumbra::Client::App
