#include "app/ProcgenPalettes.h"

#include "app/WorldContentKit.h"
#include "core/Log.h"
#include "luminumbra_common/components/GrazeableComponent.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "luminumbra_common/systems/PlantProcgen.h"
#include "luminumbra_common/world/PlantCondition.h"
#include "rendering/Mesh.h"
#include "rendering/TreeLod.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <span>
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
        variants.clear();
        return true;
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_WARN("Plant visuals: {}", error.what());
        return false;
    }
}

void PlantVisuals::bind_variants(const WorldContentKit& kit,
                                 const std::map<std::string, Rendering::MeshPayload>& meshes) {
    decltype(variants) candidate;
    for (const auto& [species, profile] : profiles) {
        const auto group = kit.speciesVariants.find(profile.part);
        if (group == kit.speciesVariants.end())
            continue;
        auto& choices = candidate[species];
        for (const auto& id : group->second) {
            auto& chain = choices.emplace_back();
            const auto& part = kit.parts.at(id);
            for (const auto& glb : part.lodGlbs) {
                const auto& source = meshes.at(glb);
                if (source.vertices.empty() || source.indices.empty() ||
                    source.indices.size() % 3 != 0 ||
                    std::any_of(source.indices.begin(), source.indices.end(), [&](auto index) {
                        return index >= source.vertices.size();
                    }))
                    throw std::invalid_argument("invalid plant mesh " + glb);
                const auto level = chain.meshes.size();
                chain.deviation.push_back(
                    level < part.maxDeviationM.size()
                        ? static_cast<float>(part.maxDeviationM[level].value_or(0))
                        : 0.f);
                auto& mesh = chain.meshes.emplace_back();
                mesh.indices = source.indices;
                mesh.vertices.reserve(source.vertices.size());
                for (const auto& v : source.vertices)
                    mesh.vertices.push_back({v.pos, v.norm, v.uv, {}});
                auto hash = Core::Fnv1a64(id.data(), id.size(), Core::kFnv1a64HistoricalBasis);
                hash = Core::Fnv1a64(
                    source.vertices.data(), std::span(source.vertices).size_bytes(), hash);
                mesh.signature = Core::Fnv1a64(
                    source.indices.data(), std::span(source.indices).size_bytes(), hash);
            }
        }
    }
    variants = std::move(candidate);
    for (auto& [id, plant] : applied)
        plant.previousLod = -1;
}

namespace {
namespace C = Luminumbra::Components;
namespace F = luminumbra::foliage;
using Rendering::PlantProcgenPass;
using Rendering::Rhi::PlantScale;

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
    world::PlantCondition condition;
    float scale;
    glm::vec3 tint;
    glm::vec3 sun;
    float season;
    const PlantVisuals::Mesh* authored;
    int lodHistory;

    std::uint64_t shape() const {
        auto hash = Core::kFnv1a64HistoricalBasis;
        auto mix = [&](std::uint64_t word) {
            hash = (hash ^ word) * 1099511628211ull;
        };
        mix(id);
        if (authored)
            mix(authored->signature);
        mix(species);
        mix(useProfile);
        // Living adds nothing, so a healthy plant keeps the key it had.
        if (condition != world::PlantCondition::Living)
            mix(static_cast<std::uint64_t>(condition));
        mix(stage);
        for (const auto value : {position, tint, sun}) {
            for (int i = 0; i < 3; ++i)
                mix(std::bit_cast<std::uint32_t>(value[i]));
        }
        for (const auto gene : genome.genes)
            mix(std::bit_cast<std::uint32_t>(gene));
        mix(std::bit_cast<std::uint32_t>(season));
        return hash;
    }

    std::uint64_t signature(std::uint64_t shapeKey) const {
        const auto key = (shapeKey ^ static_cast<std::uint8_t>(band)) * 1099511628211ull;
        return (key ^ std::bit_cast<std::uint32_t>(scale)) * 1099511628211ull;
    }
};

BiomassBand Band(float biomass) {
    if (biomass < 0.25f)
        return BiomassBand::Grazed;
    if (biomass < 0.75f)
        return BiomassBand::Recovering;
    return BiomassBand::Healthy;
}

float GrowthScale(float growth) {
    return 0.16f + 0.84f * (growth / static_cast<float>(C::PlantStage::Fruiting));
}

float GenomeScale(const C::PlantGenomeComponent& genome) {
    return 0.6f + 1.8f * genome.gene(C::PlantGene::MaxScale);
}

std::vector<PlantSnapshot> Snapshot(const entt::registry& registry,
                                    const PlantVisuals& visuals,
                                    const glm::vec3& sun,
                                    float season,
                                    const glm::vec3* camera,
                                    Rendering::LodView lodView) {
    const auto view = registry.view<const C::PlantTag,
                                    const C::PlantGenomeComponent,
                                    const C::PlantGrowthComponent,
                                    const C::TransformComponent>();
    std::vector<PlantSnapshot> result;
    result.reserve(view.size_hint());
    const PlantProfile fallback;
    for (const auto entity : view) {
        const auto& growth = view.get<const C::PlantGrowthComponent>(entity);
        if (growth.species_id == F::WildTreeSpecies())
            continue; // the scenery already draws this tree
        const auto* grazeable = registry.try_get<const C::GrazeableComponent>(entity);
        const bool useProfile = visuals.enabled && grazeable;
        const auto band = useProfile ? Band(grazeable->biomass) : BiomassBand::Healthy;
        const auto found = visuals.profiles.find(growth.species_id);
        const auto& profile = found == visuals.profiles.end() ? fallback : found->second;
        const auto id = F::PlantSimulationId(registry, entity);
        const auto position = view.get<const C::TransformComponent>(entity).position;
        const auto& genome = view.get<const C::PlantGenomeComponent>(entity);
        const auto stage =
            std::min(growth.stage, static_cast<std::uint8_t>(C::PlantStage::Fruiting));
        const float scale = useProfile ? profile.scale[static_cast<std::size_t>(band)] : 1.f;
        const PlantVisuals::Mesh* authored = nullptr;
        int history = -1;
        const auto choices = visuals.variants.find(growth.species_id);
        if (visuals.enabled && choices != visuals.variants.end()) {
            const auto& group = choices->second;
            const auto& chain = group.at(SpeciesVariantIndex(id, group.size()));
            const auto distance = camera ? glm::distance(*camera, position) : 0.f;
            const auto applied = visuals.applied.find(id);
            const auto previous =
                applied == visuals.applied.end() ? -1 : applied->second.previousLod;
            const auto choice =
                Rendering::SelectMeshLod(lodView,
                                         distance,
                                         scale * GenomeScale(genome) * GrowthScale(stage),
                                         chain.deviation,
                                         Rendering::SelectTreeLod(distance, {}),
                                         previous);
            history = choice.history;
            authored = &chain.meshes.at(
                std::min(static_cast<std::size_t>(choice.level), chain.meshes.size() - 1));
        }
        result.push_back({id,
                          position,
                          genome,
                          growth.species_id,
                          stage,
                          band,
                          useProfile,
                          world::PlantConditionOf(registry, entity),
                          scale,
                          profile.tint,
                          sun,
                          season,
                          authored,
                          history});
    }
    std::sort(
        result.begin(), result.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    return result;
}

// Sickness yellows a plant, and the dead stand brown or charred.
glm::vec3 Conditioned(const glm::vec3& color, world::PlantCondition condition) {
    switch (condition) {
        case world::PlantCondition::Sick:
            return glm::mix(color, glm::vec3(0.40f, 0.34f, 0.10f), 0.55f);
        case world::PlantCondition::Burning:
            return glm::mix(color, glm::vec3(0.05f, 0.035f, 0.025f), 0.6f);
        case world::PlantCondition::Withered:
            return glm::mix(color, glm::vec3(0.20f, 0.14f, 0.08f), 0.85f);
        case world::PlantCondition::Burnt:
            return glm::mix(color, glm::vec3(0.03f, 0.028f, 0.026f), 0.92f);
        case world::PlantCondition::Living:
            break;
    }
    return color;
}

// Both decoration and simulation plants use the same albedo, UV packing
// and silhouette. The live farm profile alone adds tint and a harvest cue.
void AppendPlant(PlantVisuals::Mesh& mesh,
                 const ProcgenPlantInstance& plant,
                 float stageF,
                 const glm::vec3& sun,
                 float season,
                 const glm::vec3* profileTint = nullptr,
                 const PlantVisuals::Mesh* authored = nullptr,
                 world::PlantCondition condition = world::PlantCondition::Living) {
    using G = C::PlantGene;
    constexpr auto fruiting = static_cast<float>(C::PlantStage::Fruiting);
    const float growth = std::clamp(stageF, 0.0f, fruiting);
    const auto stage = static_cast<std::uint8_t>(growth);
    const float scale = plant.effScale * GrowthScale(growth);
    const auto& genome = plant.genome;
    const auto rot = glm::mat3_cast(plant.rot);
    const float hue = genome.gene(G::LeafDensity);
    const float value = genome.gene(G::Hardiness);
    const glm::vec3 summer(0.11f + 0.06f * hue, 0.24f + 0.10f * value, 0.09f + 0.05f * hue);
    const glm::vec3 autumn(0.42f + 0.08f * hue, 0.19f + 0.08f * value, 0.085f);
    const auto color = profileTint ? glm::mix(summer, *profileTint, 0.35f) : summer;
    const auto leaf = glm::mix(color, autumn, std::clamp(season, 0.0f, 1.0f));
    const glm::vec3 bark(0.12f + 0.035f * value, 0.095f + 0.025f * value, 0.078f);

    const auto append = [&](const auto& local, std::size_t leafStart) {
        if (mesh.vertices.empty()) {
            mesh.vertices.reserve(local.vertices.size());
            mesh.indices.reserve(local.indices.size());
        }
        const auto base = static_cast<std::uint32_t>(mesh.vertices.size());
        const bool ready = condition == world::PlantCondition::Living && profileTint &&
                           stage >= static_cast<std::uint8_t>(C::PlantStage::Mature);
        for (std::size_t i = 0; i < local.vertices.size(); ++i) {
            const auto& src = local.vertices[i];
            const bool isLeaf = i >= leafStart;
            // Preserve both UV axes. The sign tags leaf (+) or bark (-) for
            // plant_procgen.vert/frag, leaving zero for the emissive markers.
            const float u = (isLeaf ? 1.0f : -1.0f) * (1.0f + src.uv.x);
            const bool cue = ready && isLeaf && ((i - leafStart) / 4) % 5 == 4;
            mesh.vertices.push_back({rot * (src.pos * scale) + plant.worldPos,
                                     glm::normalize(rot * src.normal),
                                     {u, src.uv.y},
                                     cue ? glm::vec3(0.93f, 0.55f, 0.09f)
                                         : Conditioned(isLeaf ? leaf : bark, condition)});
        }
        for (const auto index : local.indices)
            mesh.indices.push_back(base + index);
    };
    if (authored) {
        // Scatter meshes use the foliage material across the whole draw.
        append(*authored, 0);
    } else {
        const auto structure = F::GeneratePlant(genome, stage, {sun, 0.5f});
        const auto local = F::TessellatePlant(structure);
        append(local, local.vertices.size() - structure.leaves.size() * 4u);
    }
}

PlantVisuals::LiveMesh Bake(const PlantSnapshot& plant, std::uint64_t shape) {
    const auto seed =
        static_cast<std::uint32_t>(plant.id ^ ((plant.id & ~F::kLegacyPlantIdTag) >> 32));
    const float yaw = (static_cast<float>((seed * 2654435761u) >> 8) / 16777216.0f) * 6.2831853f;
    const float scale = GenomeScale(plant.genome);
    PlantVisuals::LiveMesh result;
    result.shape = shape;
    result.previousLod = plant.lodHistory;
    result.signature = plant.signature(shape);
    result.scale = plant.scale;
    result.root = plant.position;
    AppendPlant(result,
                {glm::vec3(0), glm::angleAxis(yaw, glm::vec3(0, 1, 0)), scale, plant.genome},
                static_cast<float>(plant.stage),
                plant.sun,
                plant.season,
                plant.useProfile ? &plant.tint : nullptr,
                plant.authored,
                plant.condition);
    return result;
}

struct Changes {
    std::array<PlantScale, PlantProcgenPass::kMaxChangesPerFrame> scales;
    std::size_t count = 0;
    bool rebuild = false;
};

// Merge in stable order, resuming at the first deferred ID. Reconcile against
// this tick even when resuming so a harvested plant or stale band cannot return.
void ApplyChanges(PlantVisuals& visuals,
                  PlantProcgenPass& pass,
                  std::span<const PlantSnapshot> snapshot,
                  Changes& changes) {
    auto& applied = visuals.applied;
    const auto resume = visuals.nextId;
    const auto split = std::ranges::lower_bound(snapshot, resume, {}, &PlantSnapshot::id);
    auto merge = [&](auto plant, auto last, auto current, auto end) {
        while (plant != last || current != end) {
            if (plant == last || (current != end && current->first < plant->id)) {
                if (!pass.admit_plant_change()) {
                    visuals.nextId = current->first;
                    return false;
                }
                current = applied.erase(current);
                changes.rebuild = true;
                continue;
            }
            const auto shape = plant->shape();
            const auto signature = plant->signature(shape);
            const bool exists = current != end && current->first == plant->id;
            if (!exists || current->second.signature != signature) {
                if (!pass.admit_plant_change()) {
                    visuals.nextId = plant->id;
                    return false;
                }
                if (exists && current->second.shape == shape) {
                    auto& mesh = current->second;
                    mesh.signature = signature;
                    mesh.previousLod = plant->lodHistory;
                    mesh.scale = plant->scale;
                    changes.scales[changes.count++] = {
                        mesh.first,
                        static_cast<std::uint32_t>(mesh.vertices.size()),
                        mesh.root,
                        mesh.scale};
                } else {
                    applied.insert_or_assign(current, plant->id, Bake(*plant, shape));
                    changes.rebuild = true;
                }
            } else {
                current->second.previousLod = plant->lodHistory;
            }
            if (exists)
                ++current;
            ++plant;
        }
        return true;
    };

    if (!merge(split, snapshot.end(), applied.lower_bound(resume), applied.end()))
        return;
    const auto tail = changes.count;
    if (merge(snapshot.begin(), split, applied.begin(), applied.lower_bound(resume)))
        visuals.nextId = 0;
    // Restore increasing vertex ranges after admission wrapped around the roster.
    if (tail && tail < changes.count)
        std::rotate(changes.scales.begin(),
                    changes.scales.begin() + tail,
                    changes.scales.begin() + changes.count);
}
} // namespace

void BakeProcgenPlants(ProcgenPlantState& state) {
    auto& verts = state.scatter.vertices;
    auto& indices = state.scatter.indices;
    verts.clear();
    indices.clear();
    for (const auto& plant : state.plants) {
        if (!plant.suppressed)
            AppendPlant(state.scatter, plant, state.stageF, state.sunDir, state.season);
    }
    // Key the actual upload, including seasonal colours, placement and suppressed
    // instances. Hash only on a rebake. No padding participates in the vertex stream.
    static_assert(sizeof(Rendering::PlantProcgenPass::Vertex) == 11 * sizeof(float));
    const auto hash = Core::Fnv1a64(
        verts.data(), verts.size() * sizeof(verts.front()), Core::kFnv1a64HistoricalBasis);
    state.scatter.signature =
        Core::Fnv1a64(indices.data(), indices.size() * sizeof(indices.front()), hash);
}

std::array<ProcgenPlantInstance, 5> ShowcasePlants(const glm::vec3& sunDir) {
    const glm::vec3 offsets[] = {{-5, 0, 9}, {0, 0, 12}, {5, 0, 8}, {-2.5f, 0, 6}, {2.5f, 0, 6.5f}};
    auto rng = luminumbra::core::DeterministicRng::seeded(F::kPlantSeedOffset, 7777u, 1u);
    std::array<ProcgenPlantInstance, std::size(offsets)> heroes{};
    for (std::size_t i = 0; i < heroes.size(); ++i) {
        auto& hero = heroes[i];
        hero.worldPos = offsets[i];
        hero.rot = glm::angleAxis(rng.next_unit() * 6.2831853f, glm::vec3(0, 1, 0));
        const float targetHeight = 5.5f + 1.3f * rng.next_unit();
        hero.genome = F::RandomGenome(rng);
        // At the nearest hero the top of the 45-degree frame is about 7 m
        // above spawn. Fit once at maturity so the same scale holds during growth.
        const auto mature = F::GeneratePlant(
            hero.genome, static_cast<std::uint8_t>(C::PlantStage::Fruiting), {sunDir, 0.5f});
        float height = 0.0f;
        for (const auto& branch : mature.branches)
            height = std::max(height, branch.b.y);
        hero.effScale = targetHeight / height;
    }
    return heroes;
}

std::uint64_t CombinedPlantSignature(const ProcgenPlantState& state) {
    auto sig = state.scatter.signature;
    for (const auto& [id, mesh] : state.live.applied)
        sig = (sig ^ mesh.signature) * 1099511628211ull;
    return sig;
}

std::size_t RebakeAllPlants(ProcgenPlantState& state,
                            PlantProcgenPass* pp,
                            const entt::registry& reg,
                            const glm::vec3& sunDir,
                            float season,
                            const glm::vec3* camera,
                            Rendering::LodView lodView) {
    if (!pp)
        return 0;
    const auto snapshot = Snapshot(reg, state.live, sunDir, season, camera, lodView);
    Changes changes;
    ApplyChanges(state.live, *pp, snapshot, changes);
    const auto sig = CombinedPlantSignature(state);
    // Restore a cleared plant store, but leave an active creature or fire
    // capture in the shared pass until the plant batch itself changes.
    const bool empty = state.live.applied.empty() && state.scatter.indices.empty();
    if (sig == state.lastCombinedPlantSig && (empty || pp->index_count()))
        return snapshot.size();
    const bool sameBatch = pp->signature() == state.lastCombinedPlantSig &&
                           state.scatter.signature == state.live.uploadedScatter;
    if (sameBatch && !changes.rebuild && changes.count &&
        pp->scale_plants(std::span(changes.scales).first(changes.count), sig)) {
        state.lastCombinedPlantSig = sig;
        return snapshot.size();
    }

    // Structural edits, decoration changes and lost uploads need a fresh batch.
    state.lastCombinedPlantSig = sig;
    state.live.uploadedScatter = state.scatter.signature;
    if (state.live.applied.empty()) {
        pp->set_plants(state.scatter.vertices, state.scatter.indices, sig);
        pp->set_enabled(!state.scatter.vertices.empty());
        return snapshot.size();
    }
    std::size_t vertexCount = state.scatter.vertices.size(),
                indexCount = state.scatter.indices.size();
    for (const auto& [id, mesh] : state.live.applied) {
        vertexCount += mesh.vertices.size();
        indexCount += mesh.indices.size();
    }
    std::vector<PlantProcgenPass::Vertex> vertices;
    std::vector<std::uint32_t> indices;
    vertices.reserve(vertexCount);
    indices.reserve(indexCount);
    vertices = state.scatter.vertices;
    indices = state.scatter.indices;
    std::vector<glm::vec3> offsets;
    offsets.reserve(vertexCount - vertices.size());
    for (auto& [id, mesh] : state.live.applied) {
        const auto base = static_cast<std::uint32_t>(vertices.size());
        mesh.first = static_cast<std::uint32_t>(offsets.size());
        for (const auto& vertex : mesh.vertices) {
            offsets.push_back(vertex.pos);
            vertices.push_back(vertex);
            vertices.back().pos = vertex.pos * mesh.scale + mesh.root;
        }
        for (const auto index : mesh.indices)
            indices.push_back(base + index);
    }
    pp->set_plants(vertices, indices, sig, offsets);
    pp->set_enabled(!vertices.empty());
    return snapshot.size();
}
} // namespace Luminumbra::Client::App
