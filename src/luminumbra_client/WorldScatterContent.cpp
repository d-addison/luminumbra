#include "WorldScatterContent.h"

#include "GroundDressing.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/PlaceDiscovery.h"
#include "rendering/RenderPipeline.h"
#include "rendering/passes/FoliagePass.h"

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client {

namespace {

constexpr std::uint32_t kStone = 1;
constexpr std::uint32_t kLeaf = 3;

void AddPalette(std::vector<ScatterPart>& parts,
                ScatterLayer layer,
                const std::string& prefix,
                std::uint32_t material,
                std::span<const float> tops) {
    for (std::size_t i = 0; i < tops.size(); ++i) {
        parts.push_back(
            {.layer = layer, .meshes = {{prefix + std::to_string(i), material}}, .top_m = tops[i]});
    }
}

// The same meshes again, small and close by.
void AddGroundDressing(ScatterParams& params,
                       const Systems::SHIELD_WorldSystem& world,
                       std::span<const float> rock_tops,
                       std::span<const float> bush_tops,
                       const std::filesystem::path& data) {
    if (!world.biomes_enabled())
        return;
    const auto first = params.parts.size();
    AddPalette(params.parts, ScatterLayer::Dressing, "procgen://rock_", kStone, rock_tops);
    AddPalette(params.parts, ScatterLayer::Dressing, "procgen://bush_", kLeaf, bush_tops);
    GroundDressing::Parts parts;
    for (std::size_t i = first; i < params.parts.size(); ++i) {
        const auto& mesh = params.parts[i].meshes.front();
        parts.emplace(mesh.key.substr(mesh.key.rfind('/') + 1),
                      GroundDressing::Part{.index = static_cast<std::uint32_t>(i),
                                           .sink = mesh.material == kStone ? 0.3f : 0.12f});
    }
    try {
        params.dressing = [seed = params.seed,
                           ground = std::make_shared<const GroundDressing>(GroundDressing::Load(
                               data,
                               world.biome_table(),
                               std::move(parts),
                               [&world](int min_x, int min_z, int max_x, int max_z) {
                                   return world::PlacesInArea(world, min_x, min_z, max_x, max_z);
                               }))](ScatterCell cell, const ScatterQueries& queries) {
            return ground->cell(seed, cell, queries);
        };
    } catch (const std::invalid_argument& error) {
        params.parts.resize(first);
        LUMINUMBRA_CORE_ERROR("No habitat ground cover: {}", error.what());
    }
}

} // namespace

std::shared_ptr<const WorldScatter> MakeWorldScatter(const Systems::SHIELD_WorldSystem& world,
                                                     const Rendering::RenderPipeline& pipeline,
                                                     std::span<const float> rock_tops,
                                                     std::span<const float> bush_tops,
                                                     glm::vec2 spawn_anchor,
                                                     const std::filesystem::path& data,
                                                     const World::RockShapes& solid_rocks) {
    ScatterParams params;
    params.seed = static_cast<std::uint64_t>(world.get_seed());
    params.biome_names = ScatterBiomeNames(world);
    params.spawn_anchor = spawn_anchor;
    params.solid_rocks = solid_rocks;
    params.rock_rules = World::WorldRockRules(world, solid_rocks);
    if (const auto* foliage = pipeline.foliage())
        params.landmarks = foliage->landmark_volumes();

    params.parts = ScatterTreeParts(pipeline.canopy_parts(), pipeline.tree_height_bound());
    AddPalette(params.parts, ScatterLayer::Rock, "procgen://rock_", kStone, rock_tops);
    AddPalette(params.parts, ScatterLayer::Bush, "procgen://bush_", kLeaf, bush_tops);
    AddGroundDressing(params, world, rock_tops, bush_tops, data);
    return std::make_shared<const WorldScatter>(std::move(params), ScatterWorldQueries(world));
}

} // namespace Luminumbra::Client
