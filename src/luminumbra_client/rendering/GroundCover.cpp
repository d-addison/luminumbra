#include "GroundCover.h"

#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/world/BiomeTable.h"
#include "luminumbra_common/world/Ecotope.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>

namespace Luminumbra::Rendering {
namespace {
using Json = nlohmann::json;
void Require(bool ok, const std::string& error) {
    if (!ok)
        throw std::invalid_argument(error);
}

float Positive(const Json& value, const char* field) {
    const float number = value.at(field).get<float>();
    Require(std::isfinite(number) && number > 0, std::string("invalid cover ") + field);
    return number;
}

CoverCard Card(const Json& node, const std::string& key) {
    CoverCard card;
    card.name = key;
    const auto color = node.at("color").get<std::array<float, 3>>();
    for (const auto channel : color)
        Require(channel >= 0 && channel <= 1, "invalid color " + key);
    card.color = {color[0], color[1], color[2]};
    card.half_width = Positive(node, "half_width");
    card.height = Positive(node, "height");
    card.seasonRamp = SeasonRamp::Parse(node);
    card.loaded = true;
    return card;
}
// A cover surface page rides in the palette index above the ramp: ramp + 1024 * page.
// The vertex shader splits them, so the instance layout and the scatter pass stay as they are.
constexpr float kPageStride = 1024;

void Append(GroundCover& table, CoverCard card, std::uint32_t page = 0) {
    if (card.seasonRamp) {
        const auto packed = card.seasonRamp->Pack();
        table.packedRamps.insert(table.packedRamps.end(), packed.begin(), packed.end());
        card.rampIndex = static_cast<float>(table.packedRamps.size() / packed.size());
    }
    card.rampIndex += kPageStride * static_cast<float>(page);
    table.cards.emplace_back(std::move(card));
}
} // namespace

std::optional<SeasonRamp> SeasonRamp::Parse(const Json& material) {
    if (!material.contains("season_ramp"))
        return std::nullopt;
    const auto& keys = material.at("season_ramp");
    Require(keys.is_array() && keys.size() == 4, "season_ramp needs four RGB keys");
    SeasonRamp ramp;
    int key = 0;
    for (const auto& rgb : keys) {
        Require(rgb.is_array() && rgb.size() == 3, "season_ramp needs RGB triples");
        int channel = 0;
        for (const auto& component : rgb) {
            Require(component.is_number(), "non-numeric season tint");
            const float value = component.get<float>();
            Require(value >= 0 && value <= 255.f / 64.f, "season tint out of range");
            ramp.keys[key][channel++] = value;
        }
        ramp.keys[key++].w = 1;
    }
    return ramp;
}

std::array<std::uint32_t, 3> SeasonRamp::Pack() const {
    std::array<std::uint32_t, 3> packed{};
    for (int key = 0; key < 4; ++key) {
        for (int channel = 0; channel < 3; ++channel) {
            const auto value = static_cast<std::uint32_t>(std::round(keys[key][channel] * 64.f));
            packed[static_cast<std::size_t>(channel)] |= value << (8 * key);
        }
    }
    return packed;
}

void GroundCover::bindEcotopes(const World::EcotopeResult& result) {
    if (!result.replacesCover) {
        ecotopes.reset();
        return;
    }
    Require(keyed, "ecotope cover requires a biome palette");
    std::map<std::string, std::vector<std::size_t>> variants;
    for (std::size_t i = 0; i < cards.size(); ++i) {
        variants[cards[i].part].push_back(i);
    }
    Columns columns;
    for (const auto& site : result.cosmetic) {
        if (site.pass != World::EcotopePass::GroundCover) {
            continue;
        }
        const auto found = variants.find(site.part);
        Require(found != variants.end(), "missing ecotope cover part " + site.part);
        const auto& choices = found->second;
        const auto card = choices[Client::App::SpeciesVariantIndex(site.seed, choices.size())];
        auto& column =
            columns[{Core::FloorDiv(site.x, CHUNK_SIZE_X), Core::FloorDiv(site.z, CHUNK_SIZE_Z)}];
        Require(column.size() <
                    static_cast<std::size_t>(World::EcotopePlacement::candidatesPerCell),
                "ecotope cover column exceeds candidate limit");
        column.push_back({static_cast<float>(site.x), static_cast<float>(site.z), card});
    }
    ecotopes = std::move(columns);
}

GroundCover GroundCover::Compile(const Json& document,
                                 const World::BiomeTable* biomes,
                                 int world_seed,
                                 std::optional<glm::vec2> route,
                                 const Client::App::WorldContentKit* kit,
                                 const Client::App::BiomeScatterBindings* bindings) {
    GroundCover table;
    // Standalone previews without a biome table retain their explicit palette.
    if (!biomes) {
        const auto& nodes = document.at("archetypes");
        Require(nodes.is_array() && !nodes.empty() && nodes.size() <= 256,
                "invalid archetype count");
        auto& row = table.rows.front();
        for (const auto& node : nodes) {
            auto card = Card(node, node.at("name").get<std::string>());
            card.sways = node.value("sways", true);
            card.tip_weight = card.sways ? 1.0f : 0.0f;
            card.density_weight = Positive(node, "density_weight");
            row.keys.push_back({table.cards.size(), 1, card.density_weight, card.density_weight});
            row.total += card.density_weight;
            Append(table, std::move(card));
        }
        return table;
    }

    const auto& cover = document.at("cover");
    Require(biomes->ok() && !biomes->empty() && cover.at("schema") == "luminumbra.cover.v1",
            "invalid cover or biome table");
    table.keyed = true;
    if (biomes->blend_width_m() > 0) {
        table.blend_table = std::make_shared<const World::BiomeTable>(*biomes);
    }
    // Reserve zero for the unseeded, standalone palette.
    table.seed = (1ull << 32) | static_cast<std::uint32_t>(world_seed);
    table.spawn = route;
    std::map<std::string, CoverKey> groups;
    std::map<std::string, std::string> profilesByPart;
    std::set<std::string> sounds;
    const auto& profiles = cover.at("profiles");
    Require(profiles.is_object() && !profiles.empty(), "missing cover profiles");
    for (const auto& [key, profile] : profiles.items()) {
        const auto part = profile.at("part").get<std::string>();
        const auto sound = profile.at("sound_id").get<std::string>();
        const auto event = profile.at("rustle").get<std::string>();
        const auto levels = profile.at("lod_count").get<std::size_t>();
        Require(!part.empty() && profilesByPart.emplace(part, key).second && !sound.empty() &&
                    sounds.insert(sound).second && !event.empty() && levels >= 1 && levels <= 4,
                "invalid cover binding " + key);
        const auto& variants = profile.at("variants");
        Require(variants.is_array() && !variants.empty() &&
                    variants.size() <= 256 - table.cards.size(),
                "invalid cover variants " + key);
        CoverKey group{table.cards.size(), variants.size(), Positive(profile, "weight"), 0};
        const std::vector<std::string>* ids = nullptr;
        if (kit && kit->speciesVariants.contains(part)) {
            ids = &kit->speciesVariants.at(part);
            // The profile owns the card shapes and the kit owns the parts. The shorter list
            // repeats, so every part is placed and every approved shape is kept.
            group.count = std::max(group.count, ids->size());
            Require(group.count <= 256 - table.cards.size(), "invalid cover variants " + key);
            group.meshVariants = true;
        }
        float clearance = 0;
        for (std::size_t i = 0; i < group.count; ++i) {
            const auto& variant = variants.at(i % variants.size());
            auto card = Card(variant, key);
            card.part = ids ? ids->at(i % ids->size()) : part;
            card.sound = {sound, event, Client::App::AcousticClass::Rustle, levels};
            card.density_weight = Positive(variant, "weight");
            group.variant_weight += card.density_weight;
            card.max_slope = Positive(variant, "max_slope");
            const auto wet = variant.at("wetness").get<std::array<float, 2>>();
            Require(card.max_slope <= 0.7f && wet[0] >= 0 && wet[0] <= wet[1] && wet[1] <= 1 &&
                        card.half_width <= 1 && card.height <= 2,
                    "invalid cover bounds " + key);
            card.wetness = {wet[0], wet[1]};
            // The fixture is a two-row card. Both vertex rows need an explicit
            // weight, including rigid ground cover whose tip weight is zero.
            Require(variant.contains("wind") && variant.at("wind").is_array() &&
                        variant.at("wind").size() == 2,
                    "missing wind weight " + key);
            const auto wind = variant.at("wind").get<std::array<float, 2>>();
            Require(wind[0] == 0 && wind[1] >= 0 && wind[1] <= 1, "invalid rooted wind " + key);
            // The vertex attribute is UNORM8. Use its representable value
            // for both packers, including the zero-wind fast path.
            card.tip_weight = std::round(wind[1] * 255.0f) / 255.0f;
            card.sways = card.tip_weight > 0;
            clearance = std::max(clearance, 1.2f * (card.half_width + 0.45f * card.height));
            std::uint32_t page = 0;
            if (kit) {
                if (const auto slot = kit->coverSlots.find(card.part);
                    slot != kit->coverSlots.end())
                    page = slot->second;
            }
            Append(table, std::move(card), page);
        }
        // Reserve room for the largest shape in the key. Reweighting the
        // variants must not add or remove anchors along the spawn route.
        for (auto i = group.first; i < table.cards.size(); ++i)
            table.cards[i].route_clearance = clearance;
        Require(std::isfinite(group.variant_weight), "variant weight overflow " + key);
        groups.emplace(key, group);
    }
    if (kit) {
        if (!bindings && !kit->scatterBindings.parts.empty()) {
            bindings = &kit->scatterBindings;
        }
        Require(!bindings || bindings->kitId == kit->kitId, "cover kit_id mismatch");
        // Resolve the part layer once. Each selected part keeps its own cards and rustle.
        for (const auto& [key, pool] : kit->variations.cover) {
            Require(groups.contains(key), "unknown cover profile " + key);
            auto& group = groups.at(key);
            group.variation = pool;
            for (const auto& entry : pool->pool) {
                Require(profilesByPart.contains(entry.part), "missing cover part " + entry.part);
                const auto& member = groups.at(profilesByPart.at(entry.part));
                const auto& card = table.cards.at(member.first);
                const auto& part = kit->parts.at(entry.part);
                Require(part.kind == "scatter" && part.soundId == card.sound.soundId &&
                            part.lodGlbs.size() == card.sound.lodCount,
                        "invalid cover part " + entry.part);
                group.members.push_back(member);
            }
        }
    }
    for (const auto& biome : biomes->biomes()) {
        auto& row = table.rows[biome.id];
        const auto& approved = cover.at("biomes").at(biome.name);
        Require(approved.is_array() && !approved.empty() &&
                    approved.size() == biome.vegetation.scatter.size(),
                "cover key count " + biome.name);
        const Client::App::BiomeContent* admitted = nullptr;
        if (kit && !kit->biomes.empty()) {
            const auto found =
                std::find_if(kit->biomes.begin(), kit->biomes.end(), [&](const auto& entry) {
                    return entry.id == biome.id;
                });
            Require(found != kit->biomes.end() && found->name == biome.name &&
                        found->scatterParts.size() == approved.size(),
                    "cover kit row mismatch " + biome.name);
            admitted = &*found;
        }
        std::set<std::string> seen;
        for (const auto& name : biome.vegetation.scatter) {
            Require(seen.insert(name).second, "duplicate cover key " + name);
            const auto index = row.keys.size();
            if (bindings) {
                Require(bindings->parts.contains(name), "unmapped cover key " + name);
            }
            const auto& anchor =
                bindings ? bindings->parts.at(name) : table.cards.at(groups.at(name).first).part;
            Require(approved.at(index) == anchor && profilesByPart.contains(anchor) &&
                        (!admitted || admitted->scatterParts.at(index) == anchor),
                    "wrong-biome plant " + name + " in " + biome.name);
            const auto& group = groups.at(profilesByPart.at(anchor));
            for (const auto& member : group.members) {
                const auto& part = table.cards.at(member.first).part;
                Require(std::find(approved.begin(), approved.end(), part) != approved.end(),
                        "wrong-biome plant " + part + " in " + biome.name);
            }
            row.keys.push_back(group);
            row.total += group.weight;
        }
        Require(std::isfinite(row.total), "key weight overflow " + biome.name);
    }
    return table;
}
} // namespace Luminumbra::Rendering
