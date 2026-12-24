#include "WorldScatterContent.h"

#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "rendering/ImpostorCoverage.h"
#include "rendering/RenderPipeline.h"
#include "rendering/passes/FoliagePass.h"

#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client {

namespace {

constexpr std::uint32_t kStone = 1;
constexpr std::uint32_t kBark = 2;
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

} // namespace

std::shared_ptr<const WorldScatter> MakeWorldScatter(const Systems::SHIELD_WorldSystem& world,
                                                     const Rendering::RenderPipeline& pipeline,
                                                     std::span<const float> rock_tops,
                                                     std::span<const float> bush_tops,
                                                     glm::vec2 spawn_anchor) {
    ScatterParams params;
    params.seed = static_cast<std::uint64_t>(world.get_seed());
    params.biome_names = ScatterBiomeNames(world);
    params.spawn_anchor = spawn_anchor;
    if (const auto* foliage = pipeline.foliage())
        params.landmarks = foliage->landmark_volumes();

    const auto tree = Rendering::TreeMeshPrefix();
    params.parts.push_back({.layer = ScatterLayer::Tree,
                            .meshes = {{tree + "trunk.lmesh", kBark},
                                       {tree + "branches.lmesh", kBark},
                                       {tree + "leaves.lmesh", kLeaf}},
                            .top_m = pipeline.tree_height_bound()});
    AddPalette(params.parts, ScatterLayer::Rock, "procgen://rock_", kStone, rock_tops);
    AddPalette(params.parts, ScatterLayer::Bush, "procgen://bush_", kLeaf, bush_tops);
    return std::make_shared<const WorldScatter>(std::move(params), ScatterWorldQueries(world));
}

} // namespace Luminumbra::Client
