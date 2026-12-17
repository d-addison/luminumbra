#include "app/ProcgenPalettes.h"

#include "core/Log.h"
#include "luminumbra_common/components/GrazeableComponent.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "luminumbra_common/systems/PlantProcgen.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace Luminumbra::Client::App {

bool PlantVisuals::load(const std::filesystem::path& scatterSet) {
    try {
        Filesystem::ContentInput input(scatterSet);
        const auto document = nlohmann::json::parse(input);
        const auto& visuals = document.at("plant_visual");
        const auto& cover = document.at("cover");
        const auto& rows = visuals.at("species");
        if (visuals.at("schema") != "luminumbra.plant_visual.v1" ||
            cover.at("schema") != "luminumbra.cover.v1" || !rows.is_array() || rows.empty())
            throw std::invalid_argument("invalid plant visual table");

        decltype(profiles) candidate;
        for (const auto& row : rows) {
            const auto name = row.at("id").get<std::string>();
            const auto& card = cover.at("profiles").at(row.at("cover").get<std::string>());
            const auto color = card.at("variants").at(0).at("color").get<std::array<float, 3>>();
            PlantProfile profile;
            profile.part = card.at("part").get<std::string>();
            profile.soundId = card.at("sound_id").get<std::string>();
            profile.tint = {color[0], color[1], color[2]};
            profile.scale = {row.at("grazed").get<float>(),
                             row.at("recovering").get<float>(),
                             row.at("healthy").get<float>()};
            const auto& [low, mid, high] = profile.scale;
            if (name.empty() || profile.part.empty() || profile.soundId.empty() ||
                !std::all_of(
                    color.begin(), color.end(), [](float v) { return v >= 0 && v <= 1; }) ||
                !(0 < low && low < mid && mid < high && high <= 1) ||
                !candidate.emplace(luminumbra::foliage::SpeciesId16(name), profile).second)
                throw std::invalid_argument("invalid plant visual binding " + name);
        }
        enabled = visuals.value("enabled", true);
        profiles = std::move(candidate);
        return true;
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_WARN("Plant visuals: {}", error.what());
        return false;
    }
}

namespace {
namespace C = Luminumbra::Components;
namespace F = luminumbra::foliage;
using Rendering::PlantProcgenPass;

// Only the quantized appearance crosses the tick boundary. No ECS references,
// field grids, pending bite events or elapsed render time enter the mesh cache.
struct PlantSnapshot {
    std::uint64_t id;
    glm::vec3 position;
    C::PlantGenomeComponent genome;
    std::uint16_t species;
    std::uint8_t stage;
    BiomassBand band;
    bool useProfile;
    float scale;
    glm::vec3 tint;
    glm::vec3 sun;
    float season;

    std::uint64_t signature() const {
        auto hash = Core::kFnv1a64HistoricalBasis;
        auto mix = [&](std::uint64_t word) {
            hash = (hash ^ word) * 1099511628211ull;
        };
        mix(id);
        mix(species);
        mix(useProfile);
        mix(stage);
        mix(static_cast<std::uint8_t>(band));
        for (const auto value : {position, tint, sun}) {
            for (int i = 0; i < 3; ++i)
                mix(std::bit_cast<std::uint32_t>(value[i]));
        }
        for (const auto gene : genome.genes)
            mix(std::bit_cast<std::uint32_t>(gene));
        mix(std::bit_cast<std::uint32_t>(scale));
        mix(std::bit_cast<std::uint32_t>(season));
        return hash;
    }
};

BiomassBand Band(float biomass) {
    if (biomass < 0.25f)
        return BiomassBand::Grazed;
    if (biomass < 0.75f)
        return BiomassBand::Recovering;
    return BiomassBand::Healthy;
}

std::vector<PlantSnapshot> Snapshot(const entt::registry& registry,
                                    const PlantVisuals& visuals,
                                    const glm::vec3& sun,
                                    float season) {
    const auto view = registry.view<const C::PlantTag,
                                    const C::PlantGenomeComponent,
                                    const C::PlantGrowthComponent,
                                    const C::TransformComponent>();
    std::vector<PlantSnapshot> result;
    result.reserve(view.size_hint());
    const PlantProfile fallback;
    for (const auto entity : view) {
        const auto& growth = view.get<const C::PlantGrowthComponent>(entity);
        const auto* grazeable = registry.try_get<const C::GrazeableComponent>(entity);
        const bool useProfile = visuals.enabled && grazeable;
        const auto band = useProfile ? Band(grazeable->biomass) : BiomassBand::Healthy;
        const auto found = visuals.profiles.find(growth.species_id);
        const auto& profile = found == visuals.profiles.end() ? fallback : found->second;
        result.push_back(
            {F::PlantSimulationId(registry, entity),
             view.get<const C::TransformComponent>(entity).position,
             view.get<const C::PlantGenomeComponent>(entity),
             growth.species_id,
             std::min(growth.stage, static_cast<std::uint8_t>(C::PlantStage::Fruiting)),
             band,
             useProfile,
             useProfile ? profile.scale[static_cast<std::size_t>(band)] : 1.0f,
             profile.tint,
             sun,
             season});
    }
    std::sort(
        result.begin(), result.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    return result;
}

PlantVisuals::Mesh Bake(const PlantSnapshot& plant, std::uint64_t signature) {
    using G = C::PlantGene;
    const auto& genome = plant.genome;
    const auto stage = plant.stage;
    const float growF =
        0.16f + 0.84f * (static_cast<float>(stage) / static_cast<float>(C::PlantStage::Fruiting));
    const auto structure = F::GeneratePlant(genome, stage, {plant.sun, 0.5f});
    auto mesh = F::TessellatePlant(structure);
    const auto seed =
        static_cast<std::uint32_t>(plant.id ^ ((plant.id & ~F::kLegacyPlantIdTag) >> 32));
    const float yaw = (static_cast<float>((seed * 2654435761u) >> 8) / 16777216.0f) * 6.2831853f;
    const glm::mat3 rot = glm::mat3_cast(glm::angleAxis(yaw, glm::vec3(0, 1, 0)));
    const float scale = (0.6f + 1.8f * genome.gene(G::MaxScale)) * growF * plant.scale;
    const auto leafStart = mesh.vertices.size() - structure.leaves.size() * 4u;
    const float hue = genome.gene(G::LeafDensity);
    const float value = genome.gene(G::Hardiness);
    const glm::vec3 summer(0.09f + 0.10f * hue, 0.32f + 0.22f * value, 0.07f + 0.05f * hue);
    const glm::vec3 autumn(0.42f + 0.10f * hue, 0.20f + 0.10f * value, 0.05f);
    const auto color = plant.useProfile ? glm::mix(summer, plant.tint, 0.35f) : summer;
    const auto leaf = glm::mix(color, autumn, std::clamp(plant.season, 0.0f, 1.0f));
    const glm::vec3 bark(0.16f + 0.06f * value, 0.10f, 0.06f);

    PlantVisuals::Mesh result;
    result.signature = signature;
    result.vertices.reserve(mesh.vertices.size());
    // Keep the actual stage silhouette. A gold leaf in each mature cluster
    // remains visible even at zero standing mass, matching the farming HUD.
    const bool ready =
        plant.useProfile && stage >= static_cast<std::uint8_t>(C::PlantStage::Mature);
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        const auto& src = mesh.vertices[i];
        const bool isLeaf = i >= leafStart;
        const bool cue = ready && isLeaf && ((i - leafStart) / 4) % 5 == 4;
        result.vertices.push_back({rot * (src.pos * scale) + plant.position,
                                   glm::normalize(rot * src.normal),
                                   {isLeaf ? 1.0f : 0.0f, src.uv.y},
                                   cue ? glm::vec3(0.93f, 0.55f, 0.09f) : (isLeaf ? leaf : bark)});
    }
    result.indices = std::move(mesh.indices);
    return result;
}

// Merge in stable plant order. Recompute the difference from the latest tick
// on every call, so deferred work cannot resurrect a harvest or a stale band.
void ApplyChanges(PlantVisuals& visuals,
                  PlantProcgenPass& pass,
                  const std::vector<PlantSnapshot>& snapshot) {
    struct Change {
        std::uint64_t id;
        const PlantSnapshot* plant;
        std::uint64_t signature;
    };
    std::vector<Change> dirty;
    auto current = visuals.applied.begin();
    for (const auto& plant : snapshot) {
        while (current != visuals.applied.end() && current->first < plant.id) {
            dirty.push_back({current->first, nullptr, 0});
            ++current;
        }
        const auto sig = plant.signature();
        if (current == visuals.applied.end() || current->first != plant.id) {
            dirty.push_back({plant.id, &plant, sig});
        } else {
            if (current->second.signature != sig)
                dirty.push_back({plant.id, &plant, sig});
            ++current;
        }
    }
    for (; current != visuals.applied.end(); ++current)
        dirty.push_back({current->first, nullptr, 0});

    // Rotate after saturation so frequently changing low IDs cannot starve the tail.
    auto change = std::lower_bound(dirty.begin(),
                                   dirty.end(),
                                   visuals.nextId,
                                   [](const Change& c, std::uint64_t id) { return c.id < id; });
    for (std::size_t i = 0; i < dirty.size(); ++i) {
        if (change == dirty.end())
            change = dirty.begin();
        if (!pass.admit_plant_change()) {
            visuals.nextId = change->id;
            return;
        }
        if (change->plant)
            visuals.applied.insert_or_assign(change->id, Bake(*change->plant, change->signature));
        else
            visuals.applied.erase(change->id);
        ++change;
    }
    visuals.nextId = 0;
}
} // namespace

std::size_t RebakeAllPlants(ProcgenPlantState& state,
                            PlantProcgenPass* pp,
                            const entt::registry& reg,
                            const glm::vec3& sunDir,
                            float season) {
    if (!pp)
        return 0;
    const auto snapshot = Snapshot(reg, state.live, sunDir, season);
    ApplyChanges(state.live, *pp, snapshot);

    // Only admitted changes enter the batch key. Reuse the existing decoration
    // geometry and the last admitted mesh of each plant in a single upload.
    auto sig = Core::kFnv1a64HistoricalBasis ^ (state.scatterRevision * 1099511628211ull);
    std::size_t vertexCount = state.treeVerts.size(), indexCount = state.treeIndices.size();
    for (const auto& [id, mesh] : state.live.applied) {
        sig = (sig ^ mesh.signature) * 1099511628211ull;
        vertexCount += mesh.vertices.size();
        indexCount += mesh.indices.size();
    }
    if (sig == state.lastCombinedPlantSig)
        return snapshot.size();
    state.lastCombinedPlantSig = sig;
    std::vector<PlantProcgenPass::Vertex> vertices;
    std::vector<std::uint32_t> indices;
    vertices.reserve(vertexCount);
    indices.reserve(indexCount);
    vertices = state.treeVerts;
    indices = state.treeIndices;
    for (const auto& [id, mesh] : state.live.applied) {
        const auto base = static_cast<std::uint32_t>(vertices.size());
        vertices.insert(vertices.end(), mesh.vertices.begin(), mesh.vertices.end());
        for (const auto index : mesh.indices)
            indices.push_back(base + index);
    }
    pp->set_plants(vertices, indices, sig);
    pp->set_enabled(!vertices.empty());
    return snapshot.size();
}
} // namespace Luminumbra::Client::App
