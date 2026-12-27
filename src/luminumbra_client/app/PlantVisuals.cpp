#include "app/ProcgenPalettes.h"

#include "app/WorldContentKit.h"
#include "core/Log.h"
#include "luminumbra_common/components/GrazeableComponent.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "luminumbra_common/systems/PlantProcgen.h"
#include "luminumbra_common/world/PlantCondition.h"
#include "rendering/Mesh.h"
#include "rendering/TreeLod.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <exception>
#include <optional>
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
        // The whole table or nothing: a corrupt or unknown stage table keeps the
        // previous state, as a corrupt species row does.
        luminumbra::foliage::LifeStageRules rules;
        std::string refusal;
        if (!luminumbra::foliage::ParseLifeStageRules(visuals.at("life_stages"), rules, refusal))
            throw std::invalid_argument("invalid life stages: " + refusal);
        enabled = visuals.value("enabled", true);
        profiles = std::move(candidate);
        lifeStages = std::move(rules);
        variants.clear();
        stageVariants.clear();
        drop_plans();
        growing.clear();
        growthStreamsStale = false;
        return true;
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_WARN("Plant visuals: {}", error.what());
        return false;
    }
}

void PlantVisuals::bind_variants(const WorldContentKit& kit,
                                 const std::map<std::string, Rendering::MeshPayload>& meshes) {
    decltype(variants) candidate;
    decltype(stageVariants) stageCandidate;
    // One chain from GLBs that share a deviation list. `key` seeds the signature.
    const auto build = [&](Chain& chain,
                           const std::string& key,
                           const std::vector<std::string>& glbs,
                           const std::vector<std::optional<double>>& deviations) {
        for (const auto& glb : glbs) {
            const auto& source = meshes.at(glb);
            if (source.vertices.empty() || source.indices.empty() ||
                source.indices.size() % 3 != 0 ||
                std::any_of(source.indices.begin(), source.indices.end(), [&](auto index) {
                    return index >= source.vertices.size();
                }))
                throw std::invalid_argument("invalid plant mesh " + glb);
            const auto level = chain.meshes.size();
            chain.deviation.push_back(level < deviations.size()
                                          ? static_cast<float>(deviations[level].value_or(0))
                                          : 0.f);
            auto& mesh = chain.meshes.emplace_back();
            mesh.indices = source.indices;
            mesh.vertices.reserve(source.vertices.size());
            for (const auto& v : source.vertices)
                mesh.vertices.push_back({v.pos, v.norm, v.uv, {}});
            // Only an order that covers every vertex is used. Without one the
            // client orders the points by height.
            if (source.growthOrder.size() == source.vertices.size())
                mesh.growthOrder = std::make_shared<const std::vector<float>>(source.growthOrder);
            auto hash = Core::Fnv1a64(key.data(), key.size(), Core::kFnv1a64HistoricalBasis);
            hash = Core::Fnv1a64(
                source.vertices.data(), std::span(source.vertices).size_bytes(), hash);
            mesh.signature =
                Core::Fnv1a64(source.indices.data(), std::span(source.indices).size_bytes(), hash);
        }
    };
    for (const auto& [species, profile] : profiles) {
        const auto group = kit.speciesVariants.find(profile.part);
        if (group == kit.speciesVariants.end())
            continue;
        auto& choices = candidate[species];
        auto& stages = stageCandidate[species];
        for (const auto& id : group->second) {
            const auto& part = kit.parts.at(id);
            build(choices.emplace_back(), id, part.lodGlbs, part.maxDeviationM);
            auto& staged = stages.emplace_back();
            if (!part.plantGrowth)
                continue;
            // The manifest names every stage once, so each slot is filled once.
            for (const auto& stage : part.plantGrowth->stages) {
                luminumbra::foliage::LifeStage which;
                if (!luminumbra::foliage::ParseLifeStageName(stage.stage, which))
                    throw std::invalid_argument("unknown plant stage " + stage.stage);
                auto& chain = staged.stage[static_cast<std::size_t>(which)];
                if (!chain.meshes.empty())
                    throw std::invalid_argument("repeated plant stage " + stage.stage);
                build(chain, id + "#" + stage.stage, stage.lodGlbs, stage.maxDeviationM);
            }
            staged.present = std::none_of(staged.stage.begin(),
                                          staged.stage.end(),
                                          [](const Chain& chain) { return chain.meshes.empty(); });
            if (!staged.present)
                throw std::invalid_argument("plant " + id + " lacks a life stage model");
        }
    }
    variants = std::move(candidate);
    stageVariants = std::move(stageCandidate);
    drop_plans();
    growing.clear();
    growthStreamsStale = false;
    for (auto& [id, plant] : applied)
        plant.previousLod = -1;
}

void PlantVisuals::PlanJob::Run(void* payload) {
    auto& job = *static_cast<PlanJob*>(payload);
    // A plan that nobody waits for any more is not made.
    if (!job.cancelled.load(std::memory_order_acquire)) {
        try {
            std::vector<glm::vec3> incoming(job.next.vertices.size());
            for (std::size_t i = 0; i < incoming.size(); ++i)
                incoming[i] = job.next.vertices[i].pos;
            static const std::vector<float> none;
            job.plan = GrowthMotion::PlanGrowth(job.pose,
                                                job.outgoingOrder,
                                                incoming,
                                                job.next.growthOrder ? *job.next.growthOrder : none,
                                                job.backward,
                                                job.next.scale);
            job.computed = true;
        } catch (const std::exception&) {
            job.computed = false; // the plant takes its new model at once
        }
    }
    job.finished.store(true, std::memory_order_release);
}

bool PlantVisuals::plan_finished(std::uint64_t plantId) const {
    const auto ticket = planning.find(plantId);
    return ticket != planning.end() && ticket->second.job->finished.load(std::memory_order_acquire);
}

void PlantVisuals::drop_plans() {
    for (auto& [id, ticket] : planning)
        ticket.job->cancelled.store(true, std::memory_order_release);
    planning.clear();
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
    F::LifeStage life;
    bool staged; // the authored model is already the size of its life stage

    std::uint16_t stageKey() const {
        return static_cast<std::uint16_t>(stage | (static_cast<unsigned>(life) << 8));
    }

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
        // Living and young plants add nothing and keep the key they had.
        if (life == F::LifeStage::Old || life == F::LifeStage::Dead)
            mix(0x100u + static_cast<std::uint64_t>(life));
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
        const auto condition = world::PlantConditionOf(registry, entity);
        const auto life = F::LifeStageOf(visuals.lifeStages,
                                         {growth.species_id,
                                          growth.stage,
                                          registry.try_get<const C::MortalComponent>(entity),
                                          registry.try_get<const C::CropLifecycleComponent>(entity),
                                          condition});
        const PlantVisuals::Mesh* authored = nullptr;
        bool staged = false;
        int history = -1;
        const auto choices = visuals.variants.find(growth.species_id);
        if (visuals.enabled && choices != visuals.variants.end()) {
            const auto& group = choices->second;
            const auto variant = SpeciesVariantIndex(id, group.size());
            const auto& chain = [&]() -> const PlantVisuals::Chain& {
                const auto stages = visuals.stageVariants.find(growth.species_id);
                if (stages != visuals.stageVariants.end() && variant < stages->second.size() &&
                    stages->second[variant].present) {
                    staged = true;
                    return stages->second[variant].stage[static_cast<std::size_t>(life)];
                }
                return group.at(variant);
            }();
            const auto distance = camera ? glm::distance(*camera, position) : 0.f;
            const auto applied = visuals.applied.find(id);
            const auto previous =
                applied == visuals.applied.end() ? -1 : applied->second.previousLod;
            const auto choice = Rendering::SelectMeshLod(
                lodView,
                distance,
                scale * F::PlantGenomeScale(genome) * (staged ? 1.f : F::PlantGrowthScale(stage)),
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
                          condition,
                          scale,
                          profile.tint,
                          sun,
                          season,
                          authored,
                          history,
                          life,
                          staged});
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
                 world::PlantCondition condition = world::PlantCondition::Living,
                 bool staged = false,
                 F::LifeStage life = F::LifeStage::Adult) {
    using G = C::PlantGene;
    constexpr auto fruiting = static_cast<float>(C::PlantStage::Fruiting);
    const float growth = std::clamp(stageF, 0.0f, fruiting);
    const auto stage = static_cast<std::uint8_t>(growth);
    // A model made for its life stage already has that stage's size.
    const float scale = plant.effScale * (staged ? 1.f : F::PlantGrowthScale(growth));
    const auto& genome = plant.genome;
    const auto rot = glm::mat3_cast(plant.rot);
    const float hue = genome.gene(G::LeafDensity);
    const float value = genome.gene(G::Hardiness);
    const glm::vec3 summer(0.11f + 0.06f * hue, 0.24f + 0.10f * value, 0.09f + 0.05f * hue);
    const glm::vec3 autumn(0.42f + 0.08f * hue, 0.19f + 0.08f * value, 0.085f);
    const auto color = profileTint ? glm::mix(summer, *profileTint, 0.35f) : summer;
    // An old plant stands in autumn colours whatever the season.
    const auto leaf =
        glm::mix(color,
                 autumn,
                 std::max(std::clamp(season, 0.0f, 1.0f), life == F::LifeStage::Old ? 0.6f : 0.0f));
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
    const float scale = F::PlantGenomeScale(plant.genome);
    PlantVisuals::LiveMesh result;
    result.shape = shape;
    result.previousLod = plant.lodHistory;
    result.signature = plant.signature(shape);
    result.scale = plant.scale;
    result.root = plant.position;
    result.stageKey = plant.stageKey();
    if (plant.authored)
        result.growthOrder = plant.authored->growthOrder;
    // A dead plant of the stage list stands withered. A dead authored model
    // already is, so it keeps its own colours.
    auto condition = plant.condition;
    if (plant.life == F::LifeStage::Dead && !plant.staged &&
        condition == world::PlantCondition::Living)
        condition = world::PlantCondition::Withered;
    if (plant.staged && condition == world::PlantCondition::Withered)
        condition = world::PlantCondition::Living;
    AppendPlant(result,
                {glm::vec3(0), glm::angleAxis(yaw, glm::vec3(0, 1, 0)), scale, plant.genome},
                static_cast<float>(plant.stage),
                plant.sun,
                plant.season,
                plant.useProfile ? &plant.tint : nullptr,
                plant.authored,
                condition,
                plant.staged,
                plant.life);
    return result;
}

struct Changes {
    std::array<PlantScale, PlantProcgenPass::kMaxChangesPerFrame> scales;
    std::size_t count = 0;
    bool rebuild = false;
};

// Whether a stage change may play this frame. A caller that passes no time,
// a pass without the growth kernel or a plant beyond the distance snaps.
struct GrowthContext {
    float dt = -1.f;
    const glm::vec3* camera = nullptr;
    bool kernel = false;
};

// Largest number of queued jobs the pool may hold when a plan is added. Past
// it the plant takes its new model at once instead of waiting for the pool.
constexpr std::size_t kPlanQueueLimit = 64;

// Whether the new model has the same points as the one drawn, so a change of
// stage has nothing to move. A colour change alone is not growth.
bool SamePoints(const PlantVisuals::LiveMesh& old, const PlantVisuals::LiveMesh& next) {
    constexpr float kSame = 1e-4f; // metres
    if (old.vertices.size() != next.vertices.size())
        return false;
    for (std::size_t i = 0; i < old.vertices.size(); ++i) {
        const auto from = old.vertices[i].pos * old.scale + old.root;
        const auto to = next.vertices[i].pos * next.scale + next.root;
        if (glm::dot(from - to, from - to) > kSame * kSame)
            return false;
    }
    return true;
}

// A change that withers: an earlier simulation stage (a harvest), or the same
// stage turned old or dead. The simulation stage decides first; the life stage
// only breaks a tie, and a plant that recovers from old or dead grows again.
bool Withers(std::uint16_t from, std::uint16_t to) {
    const auto simFrom = from & 0xFFu, simTo = to & 0xFFu;
    if (simFrom != simTo)
        return simTo < simFrom;
    return (to >> 8) > (from >> 8);
}

enum class GrowthStart {
    Settled, // the new model is shown now, with or without a growth
    Planned  // the plan is being made: the plant keeps its old model
};

// Whether a change of this plant may be played as growth now.
bool CanPlay(const PlantVisuals& visuals,
             const PlantSnapshot& plant,
             const GrowthContext& context) {
    const bool in_range = context.camera && glm::distance(*context.camera, plant.position) <=
                                                visuals.lifeStages.animateWithinMetres;
    const bool room = visuals.growing.contains(plant.id) ||
                      visuals.growing.size() < Rendering::Rhi::PlantDraw::kMaxChanges;
    return context.dt >= 0.f && context.kernel && in_range && room && visuals.jobs;
}

// Starts, keeps or ends the growth of one plant whose model is replaced. The
// pose on screen (the old model, or its growth in progress) is where the new
// model's points start, so a stage change never jumps. The matching is not done
// here: it goes to a job with copies of what it needs, and the plant keeps its
// old model until the plan is ready (`Planned`).
GrowthStart BeginGrowth(PlantVisuals& visuals,
                        const PlantSnapshot& plant,
                        const PlantVisuals::LiveMesh& old,
                        PlantVisuals::LiveMesh& next,
                        const GrowthContext& context) {
    namespace M = GrowthMotion;
    auto& growing = visuals.growing;
    const auto current = growing.find(plant.id);
    const bool had = current != growing.end();
    const bool sameModel = had && current->second.order.size() == next.vertices.size();
    const auto stop = [&] {
        if (had) {
            growing.erase(current);
            visuals.growthStreamsStale = true;
        }
        return GrowthStart::Settled;
    };
    if (old.stageKey == next.stageKey)
        // A rebake for another reason keeps the change going if the points still match.
        return sameModel || !had ? GrowthStart::Settled : stop();
    // The points are the same and only the colours differ: nothing to move. A
    // change that is already playing goes on towards the same points.
    if (SamePoints(old, next))
        return sameModel || !had ? GrowthStart::Settled : stop();
    const bool eligible = CanPlay(visuals, plant, context) && !old.vertices.empty() &&
                          !next.vertices.empty() &&
                          (!had || current->second.order.size() == old.vertices.size());
    if (!eligible)
        return stop();
    if (visuals.planning.size() >= PlantVisuals::kPlansInFlight)
        return GrowthStart::Planned; // all slots are taken; the plant is tried again
    const auto* before = had ? &current->second : nullptr;
    const auto count = old.vertices.size();
    auto job = std::make_shared<PlantVisuals::PlanJob>();
    job->pose.resize(count);
    std::vector<glm::vec3> local(count);
    const glm::vec3 shift = old.root - next.root;
    for (std::size_t i = 0; i < count; ++i) {
        local[i] = old.vertices[i].pos;
        job->pose[i] = (before ? M::Pose(local[i],
                                         before->start.empty() ? M::CollapsedStart(local[i])
                                                               : M::UnpackStart(before->start[i]),
                                         before->order[i],
                                         before->progress,
                                         glm::vec3(0),
                                         old.scale)
                               : local[i] * old.scale) +
                       shift;
    }
    if (before)
        job->outgoingOrder = before->order;
    else if (old.growthOrder && old.growthOrder->size() == count)
        job->outgoingOrder = *old.growthOrder;
    else
        job->outgoingOrder = M::HeightOrder(local);
    job->backward = Withers(old.stageKey, next.stageKey);
    const auto target = next.signature;
    job->next = std::move(next);
    if (!visuals.jobs->try_dispatch(PlantVisuals::PlanJob::Run, job, kPlanQueueLimit)) {
        // The pool is full or closed: show the new model at once.
        next = std::move(job->next);
        return stop();
    }
    visuals.planning.insert_or_assign(
        plant.id, PlantVisuals::PlanTicket{job, old.signature, target, had, visuals.planFrame});
    return GrowthStart::Planned;
}

enum class PlanState {
    None,    // no plan for this change
    Pending, // the plan is being made, or is made and waits for its group
    Ready,   // the plan is made and can be applied
    Expired  // the plan took too long: the plant takes its new model at once
};

// Once per frame, before the plans are looked at plant by plant: dates the plans
// that have just finished, drops the ones that took too long, and decides
// whether this frame applies the finished plans. They go together, so that a
// field of plants that change at once rebuilds the batch and the growth streams
// once per group and not once per plan. The group is applied when no plan is
// still being made, or when the oldest finished one has waited long enough.
void AgePlans(PlantVisuals& visuals) {
    const auto frame = ++visuals.planFrame;
    std::size_t pending = 0;
    std::uint64_t oldest = 0; // the frame the longest waiting finished plan was seen
    for (auto& [id, ticket] : visuals.planning) {
        if (ticket.expired)
            continue;
        if (ticket.job->finished.load(std::memory_order_acquire)) {
            if (!ticket.ready)
                ticket.ready = frame;
            oldest = oldest ? std::min(oldest, ticket.ready) : ticket.ready;
        } else if (frame - ticket.started >= PlantVisuals::kPlanDeadlineFrames) {
            ticket.expired = true;
            ticket.job->cancelled.store(true, std::memory_order_release);
        } else {
            ++pending;
        }
    }
    visuals.takePlans =
        oldest && (pending == 0 || frame - oldest >= PlantVisuals::kReadyWaitFrames);
}

// What the plan of this plant says about the change that the snapshot shows
// now. A plan made for another change, or one that cannot play any more, is
// dropped here, so the plant never takes it.
PlanState CheckPlan(PlantVisuals& visuals,
                    const PlantSnapshot& plant,
                    const PlantVisuals::LiveMesh* old,
                    std::uint64_t signature,
                    const GrowthContext& context) {
    const auto found = visuals.planning.find(plant.id);
    if (found == visuals.planning.end())
        return PlanState::None;
    auto& ticket = found->second;
    // The growth the plan started from must still be the one that plays.
    const bool current = old && ticket.base == old->signature && ticket.target == signature &&
                         ticket.grew == visuals.growing.contains(plant.id) &&
                         CanPlay(visuals, plant, context);
    if (!current) {
        ticket.job->cancelled.store(true, std::memory_order_release);
        visuals.planning.erase(found);
        return PlanState::None;
    }
    if (ticket.expired)
        return PlanState::Expired; // the caller drops the ticket when it applies the plant
    return visuals.takePlans && ticket.job->finished.load(std::memory_order_acquire)
               ? PlanState::Ready
               : PlanState::Pending;
}

// Takes the new model of a plant whose plan is ready, and starts its growth.
PlantVisuals::LiveMesh TakePlan(PlantVisuals& visuals, const PlantSnapshot& plant) {
    const auto ticket = visuals.planning.find(plant.id);
    const auto job = std::move(ticket->second.job);
    visuals.planning.erase(ticket);
    auto next = std::move(job->next);
    const auto current = visuals.growing.find(plant.id);
    const bool valid = job->computed && job->plan.order.size() == next.vertices.size();
    if (!valid) {
        // No plan: the plant takes its new model at once.
        if (current != visuals.growing.end()) {
            visuals.growing.erase(current);
            visuals.growthStreamsStale = true;
        }
        return next;
    }
    PlantVisuals::Growth growth;
    growth.order = std::move(job->plan.order);
    growth.start = std::move(job->plan.start);
    growth.seconds = visuals.lifeStages.growSeconds[static_cast<std::size_t>(next.stageKey >> 8)];
    visuals.growing.insert_or_assign(plant.id, std::move(growth));
    visuals.growthStreamsStale = true;
    return next;
}

// Merge in stable order, resuming at the first deferred ID. Reconcile against
// this tick even when resuming so a harvested plant or stale band cannot return.
// A plant whose plan is not ready is passed over, so it never holds up the ones
// behind it.
void ApplyChanges(PlantVisuals& visuals,
                  PlantProcgenPass& pass,
                  std::span<const PlantSnapshot> snapshot,
                  Changes& changes,
                  const GrowthContext& growth) {
    auto& applied = visuals.applied;
    AgePlans(visuals);
    const auto resume = visuals.nextId;
    const auto split = std::ranges::lower_bound(snapshot, resume, {}, &PlantSnapshot::id);
    auto merge = [&](auto plant, auto last, auto current, auto end) {
        while (plant != last || current != end) {
            if (plant == last || (current != end && current->first < plant->id)) {
                if (!pass.admit_plant_change()) {
                    visuals.nextId = current->first;
                    return false;
                }
                if (const auto plan = visuals.planning.find(current->first);
                    plan != visuals.planning.end()) {
                    plan->second.job->cancelled.store(true, std::memory_order_release);
                    visuals.planning.erase(plan);
                }
                if (visuals.growing.erase(current->first))
                    visuals.growthStreamsStale = true;
                current = applied.erase(current);
                changes.rebuild = true;
                continue;
            }
            const auto shape = plant->shape();
            const auto signature = plant->signature(shape);
            const bool exists = current != end && current->first == plant->id;
            const auto plan =
                CheckPlan(visuals, *plant, exists ? &current->second : nullptr, signature, growth);
            const bool rebuilt = exists && current->second.shape != shape;
            // A plant that waits keeps its old model and costs nothing this frame.
            if (plan == PlanState::Pending ||
                (plan == PlanState::None && rebuilt &&
                 visuals.planning.size() >= PlantVisuals::kPlansInFlight &&
                 current->second.signature != signature &&
                 current->second.stageKey != plant->stageKey() &&
                 CanPlay(visuals, *plant, growth))) {
                ++current;
                ++plant;
                continue;
            }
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
                    auto next =
                        plan == PlanState::Ready ? TakePlan(visuals, *plant) : Bake(*plant, shape);
                    if (plan == PlanState::Expired) {
                        // No plan in time: the new model shows now, without a growth.
                        visuals.planning.erase(plant->id);
                        if (visuals.growing.erase(plant->id))
                            visuals.growthStreamsStale = true;
                    } else if (plan != PlanState::Ready && exists &&
                               BeginGrowth(visuals, *plant, current->second, next, growth) ==
                                   GrowthStart::Planned) {
                        // The old model stays up until the plan is ready.
                        ++current;
                        ++plant;
                        continue;
                    }
                    applied.insert_or_assign(current, plant->id, std::move(next));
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

namespace {
// Plays the stage changes that are under way. A field at rest has none, so it
// returns first and touches neither stream nor kernel.
void StepGrowth(ProcgenPlantState& state, PlantProcgenPass& pass, float dt) {
    namespace M = GrowthMotion;
    auto& visuals = state.live;
    auto& stats = visuals.growthStats;
    stats.dispatchedPlants = 0;
    if (visuals.growing.empty()) {
        stats = {};
        // The streams of a change that is over give their memory back.
        if (pass.growth_stream_bytes())
            pass.release_growth_streams();
        return;
    }
    // A failed upload or dispatch leaves the final pose that the batch already
    // holds, so the plants simply stop moving.
    const auto abandon = [&](const char* why) {
        LUMINUMBRA_CORE_WARN("Plant growth stopped: {}", why);
        visuals.growing.clear();
        visuals.growthStreamsStale = false;
        stats = {};
    };
    // A plant whose next change is being planned stands still, so the plan
    // starts from the pose it is applied to.
    for (auto& [id, growth] : visuals.growing) {
        if (!visuals.planning.contains(id))
            growth.progress = std::min(1.f, growth.progress + std::max(dt, 0.f) / growth.seconds);
    }
    if (visuals.growthStreamsStale) {
        std::vector<float> order;
        std::vector<std::uint32_t> words;
        for (auto& [id, growth] : visuals.growing) {
            growth.orderFirst = static_cast<std::uint32_t>(order.size());
            order.insert(order.end(), growth.order.begin(), growth.order.end());
            growth.startFirst = M::kNoStream;
            if (growth.start.empty())
                continue;
            growth.startFirst = static_cast<std::uint32_t>(words.size() / 2);
            for (const auto& point : growth.start) {
                words.push_back(point.xy);
                words.push_back(point.zw);
            }
        }
        if (!pass.set_growth_streams(order, words))
            return abandon("streams were refused");
        stats.orderPoints = order.size();
        stats.startPoints = words.size() / 2;
        stats.streamBytes = pass.growth_stream_bytes();
        visuals.growthStreamsStale = false;
    }
    std::vector<Rendering::Rhi::PlantGrow> records;
    records.reserve(visuals.growing.size());
    for (const auto& [id, growth] : visuals.growing) {
        const auto mesh = visuals.applied.find(id);
        if (mesh == visuals.applied.end() || mesh->second.vertices.size() != growth.order.size())
            return abandon("a plant left the batch");
        records.push_back({mesh->second.first,
                           static_cast<std::uint32_t>(mesh->second.vertices.size()),
                           mesh->second.root,
                           mesh->second.scale,
                           growth.progress,
                           growth.orderFirst,
                           growth.startFirst});
    }
    if (!pass.grow_plants(records))
        return abandon("the kernel was refused");
    stats.dispatchedPlants = records.size();
    // A change that reached 1 was just written at its final pose. The batch
    // keeps that pose from here on.
    for (auto it = visuals.growing.begin(); it != visuals.growing.end();) {
        if (it->second.progress >= 1.f) {
            it = visuals.growing.erase(it);
            visuals.growthStreamsStale = true;
        } else {
            ++it;
        }
    }
}

std::size_t
Compose(ProcgenPlantState& state, PlantProcgenPass* pp, std::size_t plants, Changes& changes) {
    const auto sig = CombinedPlantSignature(state);
    // Restore a cleared plant store, but leave an active creature or fire
    // capture in the shared pass until the plant batch itself changes.
    const bool empty = state.live.applied.empty() && state.scatter.indices.empty();
    if (sig == state.lastCombinedPlantSig && (empty || pp->index_count()))
        return plants;
    const bool sameBatch = pp->signature() == state.lastCombinedPlantSig &&
                           state.scatter.signature == state.live.uploadedScatter;
    if (sameBatch && !changes.rebuild && changes.count &&
        pp->scale_plants(std::span(changes.scales).first(changes.count), sig)) {
        state.lastCombinedPlantSig = sig;
        return plants;
    }

    // Structural edits, decoration changes and lost uploads need a fresh batch.
    state.lastCombinedPlantSig = sig;
    state.live.uploadedScatter = state.scatter.signature;
    if (state.live.applied.empty()) {
        pp->set_plants(state.scatter.vertices, state.scatter.indices, sig);
        pp->set_enabled(!state.scatter.vertices.empty());
        return plants;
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
    return plants;
}
} // namespace

std::size_t RebakeAllPlants(ProcgenPlantState& state,
                            PlantProcgenPass* pp,
                            const entt::registry& reg,
                            const glm::vec3& sunDir,
                            float season,
                            const glm::vec3* camera,
                            Rendering::LodView lodView,
                            float deltaSeconds) {
    if (!pp)
        return 0;
    const auto snapshot = Snapshot(reg, state.live, sunDir, season, camera, lodView);
    Changes changes;
    ApplyChanges(
        state.live, *pp, snapshot, changes, {deltaSeconds, camera, pp->has_growth_kernel()});
    const auto plants = Compose(state, pp, snapshot.size(), changes);
    StepGrowth(state, *pp, deltaSeconds);
    return plants;
}
} // namespace Luminumbra::Client::App
