#pragma once

#include "../app/WorldContentKit.h"
#include "SeasonRamp.h"

#include <glm/glm.hpp>
#include <nlohmann/json_fwd.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::World {
class BiomeTable;
struct EcotopeResult;
} // namespace Luminumbra::World

namespace Luminumbra::Rendering {

struct CoverCard {
    std::string name;
    glm::vec3 color{0.35f, 0.55f, 0.2f};
    float half_width = 0.12f;
    float height = 0.4f;
    bool sways = true;
    float density_weight = 1.0f;
    bool loaded = false;
    float tip_weight = 1.0f;
    float max_slope = 0.7f;
    float route_clearance = 0.0f;
    glm::vec2 wetness{0, 1};
    std::string part;
    Client::App::PartSound sound{};
    std::optional<SeasonRamp> seasonRamp{};
    // One-based draw palette index, zero keeps the original tint. A kit cover surface page adds
    // 1024 per page; the vertex shader splits the two.
    float rampIndex = 0;
};

// Relative weights are local to their parent. Adding a variant never changes
// a key's share of the biome, or the number of candidates attempted.
struct CoverVariants {
    std::size_t first = 0;
    std::size_t count = 0;
    float variant_weight = 0;
    bool meshVariants = false;
};

struct CoverKey : CoverVariants {
    float weight = 1;
    std::shared_ptr<const Client::App::VariationSet> variation{};
    std::vector<CoverVariants> members{};

    CoverKey() = default;
    CoverKey(std::size_t start, std::size_t length, float keyWeight, float variantWeight)
        : CoverVariants{start, length, variantWeight}
        , weight(keyWeight) {}

    const CoverVariants& variants(std::uint64_t seed) const {
        if (variation)
            return members.at(variation->selectIndex(seed));
        return *this;
    }
};

struct CoverRow {
    std::vector<CoverKey> keys;
    float total = 0;
};

struct GroundCover {
    struct Anchor {
        float x{}, z{};
        std::size_t card{};
    };
    using Columns = std::map<std::pair<int, int>, std::vector<Anchor>>;
    std::optional<Columns> ecotopes;
    void bindEcotopes(const World::EcotopeResult& result);

    std::vector<CoverCard> cards;
    std::vector<std::uint32_t> packedRamps;
    std::array<CoverRow, 256> rows;
    std::shared_ptr<const World::BiomeTable> blend_table;
    bool keyed = false;
    std::uint64_t seed = 0;
    std::optional<glm::vec2> spawn;

    const CoverRow& row(std::uint8_t id) const {
        return rows[keyed ? id : 0];
    }
    static GroundCover Compile(const nlohmann::json& document,
                               const World::BiomeTable* biomes,
                               int seed,
                               std::optional<glm::vec2> spawn,
                               const Client::App::WorldContentKit* kit = nullptr,
                               const Client::App::BiomeScatterBindings* bindings = nullptr);
};

} // namespace Luminumbra::Rendering
