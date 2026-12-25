#include "../ServerWorldRunner.h"
#include "JsonArtifact.h"
#include "Modes.h"
#include "luminumbra_common/ai/CreaturePersistence.h"
#include "luminumbra_common/ai/EcologyHash.h"
#include "luminumbra_common/components/InstinctComponents.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/RockSites.h"

#include <map>
#include <stdexcept>

namespace {
using namespace Luminumbra;
namespace C = Luminumbra::Components;
namespace ai = luminumbra::ai;
using Json = nlohmann::json;
using world::GameSession;

struct Location {
    world::RegionKey region;
    C::CreatureTier tier;
};
using Locations = std::map<std::uint64_t, Location>;

Locations Observe(const entt::registry& registry) {
    Locations result;
    for (const auto entity : registry.view<const C::CreatureComponent>()) {
        const auto& owner = registry.get<C::CreatureRegionComponent>(entity);
        const auto tier = registry.get<C::CreatureCoarseComponent>(entity).tier;
        if (!result.emplace(owner.persistent_id, Location{{owner.owner_x, owner.owner_z}, tier})
                 .second)
            throw std::runtime_error("Duplicate creature identity");
    }
    return result;
}

bool Founded(const GameSession& game) {
    const auto* policy = game.GetDistantPolicy();
    if (!policy)
        return false;
    const auto& founders = policy->Founders();
    return founders && !founders->empty();
}

Json Capture(GameSession& game) {
    const auto& registry = game.GetRegistry();
    const auto snapshot = ai::BuildCreatureSnapshot(registry, {.bodies = true});
    Json state{{"tick", game.GetWorldClock().tick()},
               {"next_id", game.GetActiveRegionLedger().next_persistent_id()},
               {"ecology", ai::ComputeEcologySubHash(registry)},
               {"projection", Json::parse(ai::SerializeCreatureSnapshot(snapshot))}};
    if (Founded(game)) {
        const auto ledger = game.GetActiveRegionLedger().canonical_bytes();
        state["ledger"] = Core::Fnv1a64(ledger.data(), ledger.size(), Core::kFnv1a64StandardBasis);
    }
    return state;
}

// An authored founder list supplies the roster. The host walks between two
// regions, so animals are founded, promoted and demoted without test hooks.
void AdvanceFounded(GameSession& game, std::uint64_t end, Json& events) {
    constexpr std::uint64_t kStay = 900;
    auto& registry = game.GetRegistry();
    auto previous = Observe(registry);
    for (auto tick = game.GetWorldClock().tick() + 1; tick <= end; ++tick) {
        const bool away = (tick - 1) / kStay % 2 != 0;
        game.SetReplicatedSimulationAnchors({Vec3(away ? 1792 : 256, 0, 256)});
        if (game.TickSimulation(game.GetSimulationClock().fixed_dt()) != 1 ||
            game.GetRegionSchedulerFault() || game.GetWorldClock().tick() != tick)
            throw std::runtime_error("Incomplete populated tick " + std::to_string(tick));
        for (const auto key : game.GetRegionSchedule().activations)
            events.push_back({{"tick", tick}, {"activated", {key.x, key.z}}});
        auto current = Observe(registry);
        for (const auto& [id, before] : previous)
            if (!current.contains(id))
                throw std::runtime_error("Lost founder " + std::to_string(id));
        for (const auto& [id, now] : current) {
            Json event{{"id", id},
                       {"tick", tick},
                       {"to", {now.region.x, now.region.z}},
                       {"tier_after", now.tier}};
            const auto before = previous.find(id);
            if (before != previous.end()) {
                if (before->second.region == now.region && before->second.tier == now.tier)
                    continue;
                event["from"] = {before->second.region.x, before->second.region.z};
                event["tier_before"] = before->second.tier;
            }
            events.push_back(std::move(event));
        }
        previous.swap(current);
    }
}

// Only inputs are the initial roster, a travel request before saving and the
// returning host anchor. Observe actual owner/tier changes after each fixed step.
void Advance(GameSession& game, std::uint64_t end, std::uint64_t split, Json& events) {
    auto& registry = game.GetRegistry();
    auto previous = Observe(registry);
    if (previous.empty())
        throw std::runtime_error("Missing population");
    game.SetReplicatedSimulationAnchors({});
    for (auto tick = game.GetWorldClock().tick() + 1; tick <= end; ++tick) {
        if (tick == split) {
            for (const auto entity : registry.view<C::CreatureRegionComponent>()) {
                if (registry.get<C::CreatureRegionComponent>(entity).persistent_id ==
                    previous.begin()->first) {
                    auto& coarse = registry.get<C::CreatureCoarseComponent>(entity);
                    coarse.travel_pending = true;
                    coarse.destination_x = 1;
                    coarse.destination_z = 0;
                }
            }
        }
        if (tick == split + 4)
            game.SetReplicatedSimulationAnchors({Vec3(768, 0, 256)});
        if (game.TickSimulation(game.GetSimulationClock().fixed_dt()) != 1 ||
            game.GetRegionSchedulerFault() || game.GetWorldClock().tick() != tick)
            throw std::runtime_error("Incomplete populated tick " + std::to_string(tick));
        auto current = Observe(registry);
        if (current.empty() || current.size() != previous.size())
            throw std::runtime_error("Lost populated roster");
        for (const auto& [id, now] : current) {
            const auto& before = previous.at(id);
            if (before.region != now.region || before.tier != now.tier) {
                events.push_back({{"id", id},
                                  {"tick", tick},
                                  {"from", {before.region.x, before.region.z}},
                                  {"to", {now.region.x, now.region.z}},
                                  {"tier_before", before.tier},
                                  {"tier_after", now.tier}});
            }
        }
        previous.swap(current);
    }
}

Json RunBranch(const ServerCliOptions& options, JobSystem& jobs, bool reload) {
    const auto configure = [&](GameSession& game) {
        game.SetRootPath(options.root);
        game.SetSaveRootPath(std::filesystem::absolute(options.artifact_path).parent_path());
        game.SetJobSystem(&jobs);
        game.SetRockFieldSource(World::WorldRockFields(World::InstalledRockShapes(options.root)));
        game.SetSceneSolidSource(
            World::WorldSceneSolids(World::InstalledSolidShapes(options.root)));
        game.SetRockKitRequired(true);
        std::string error;
        if (!game.RegisterComposedGame(
                options.root,
                options.systems_config_override ? &*options.systems_config_override : nullptr,
                error))
            throw std::runtime_error(error);
        if (!game.ActiveRegionsEnabled())
            throw std::runtime_error("Populated continuation requires active regions");
    };
    Server::ThrowawaySaveDirGuard cleanup;
    auto game = std::make_unique<GameSession>();
    configure(*game);
    if (!game->CreateWorld("Populated continuation",
                           options.seed,
                           options.preset,
                           options.preset_json_override ? &*options.preset_json_override : nullptr))
        throw std::runtime_error(game->GetWorldOpenError());
    cleanup.Arm(game->GetWorldSaveDir());
    const auto world_id = game->GetMetadata().worldId;
    const bool founded = Founded(*game);
    if (!founded) {
        auto& registry = game->GetRegistry();
        const auto spawn = [&](float x) {
            const auto entity = registry.create();
            registry.emplace<C::TransformComponent>(entity).position = {x, 0, 256};
            auto& creature = registry.emplace<C::CreatureComponent>(entity);
            creature.species_id = C::CreatureSpeciesId16("grovestrider");
            registry.emplace<C::CreatureGenomeComponent>(entity).reproduce_cooldown = 17;
            if (!game->AdmitCreature(entity))
                throw std::runtime_error("Creature admission refused");
            return entity;
        };
        const auto first = spawn(511.75f);
        const auto second = spawn(450.0f);
        registry.emplace<C::SensesComponent>(first).nearest_food_source = second;
        registry.emplace<C::SensesComponent>(second).nearest_food_source = first;
    }
    const auto split = options.ticks / 2;
    Json events = Json::array();
    Json run{{"initial", Capture(*game)}};
    const auto advance = [&](std::uint64_t end) {
        if (founded)
            AdvanceFounded(*game, end, events);
        else
            Advance(*game, end, split, events);
    };
    advance(split);
    run["checkpoint"] = Capture(*game);
    if (reload) {
        if (!game->SaveWorldState())
            throw std::runtime_error("Populated checkpoint failed");
        game.reset();
        game = std::make_unique<GameSession>();
        configure(*game);
        if (!game->LoadWorld(world_id))
            throw std::runtime_error(game->GetWorldOpenError());
        run["restored"] = Capture(*game);
    }
    advance(options.ticks);
    run["final"] = Capture(*game);
    run["events"] = std::move(events);
    return run;
}
} // namespace

int RunPopulatedContinuation(const ServerCliOptions& options) try {
    if (options.artifact_path.empty() || options.ticks < 12 || options.ticks > 54000)
        throw std::invalid_argument("Supply an artifact and 12 to 54000 fixed ticks");
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    const Json evidence{{"schema", "luminumbra.populated_continuation.v1"},
                        {"tick_rate_hz", 30},
                        {"ticks", options.ticks},
                        {"uninterrupted", RunBranch(options, jobs, false)},
                        {"continued", RunBranch(options, jobs, true)}};
    std::ofstream out(options.artifact_path, std::ios::binary);
    if (!Luminumbra::Server::WriteJsonArtifact(out, evidence, options.artifact_path))
        return 1;
    const auto& continued = evidence.at("continued");
    if (continued.at("checkpoint") != continued.at("restored"))
        throw std::runtime_error("Creature projection changed during reload");
    for (const auto* point : {"initial", "checkpoint", "events", "final"})
        if (continued.at(point) != evidence.at("uninterrupted").at(point))
            throw std::runtime_error(std::string("Populated continuation diverged at ") + point);
    return 0;
} catch (const std::exception& error) {
    LUMINUMBRA_CORE_ERROR("Populated continuation failed: {}", error.what());
    return 1;
}
