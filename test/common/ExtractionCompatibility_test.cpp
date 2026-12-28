#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/core/PhaseScheduler.h"
#include "luminumbra_common/fields/EnergyFieldState.h"
#include "luminumbra_common/replay/ReplayStream.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "luminumbra_server/BalancedBodies.h"
#include "luminumbra_server/ServerWorldRunner.h"
#include "luminumbra_server/modes/ModeHelpers.h"
#include "luminumbra_server/modes/Modes.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace support = Luminumbra::TestSupport;
namespace world = Luminumbra::world;
namespace replay = Luminumbra::Replay;
using Runner = Luminumbra::Server::ServerWorldRunner;
using Json = nlohmann::json;
const fs::path kRoot = LUMINUMBRA_SOURCE_ROOT;

void CheckFixture(const std::string& name, const Json& actual) {
    const auto path = kRoot / "test/fixtures/extraction" / (name + ".json");
    const auto bytes = support::ReadClockTestFile(path);
    if (bytes.empty()) {
        ADD_FAILURE() << "Review and refresh extraction fixture " << name << "\n" << actual.dump();
        return;
    }
    const auto expected = Json::parse(bytes);
    EXPECT_TRUE(expected == actual) << "Review and refresh extraction fixture " << name << "\n"
                                    << Json::diff(expected, actual).dump(2);
}

std::string Hex(std::span<const std::uint8_t> bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    for (const auto byte : bytes) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 15]);
    }
    return result;
}

TEST(ExtractionCompatibility, PresetIdentities) {
    Json identities;
    const auto record =
        [&](const std::string& key, const Json& source, world::TerrainPresetUse use) {
            const auto effective = world::ResolveEffectivePreset(source, use);
            const auto loaded = world::LoadTerrainPresetFromJson(effective, kRoot / "data");
            ASSERT_TRUE(loaded.ok) << key;
            identities[key] = loaded.preset_content_hash;
        };
    using Use = world::TerrainPresetUse;
    for (const auto* directory : {"presets", "presets-rev6"}) {
        for (const auto& entry : fs::directory_iterator(kRoot / "worlds/atlas" / directory)) {
            const auto& path = entry.path();
            if (path.extension() != ".json" || path.filename() == "provenance.json" ||
                path.filename() == "sha256.json")
                continue;
            const auto key = std::string(directory) + "/" + path.stem().string();
            const auto source = Json::parse(support::ReadClockTestFile(path));
            record(key, source, Use::Historical);
            record(key + ".new", source, Use::NewWorld);
        }
    }
    auto old =
        Json::parse(support::ReadClockTestFile(kRoot / "worlds/atlas/presets-rev6/default.json"));
    old["generation_params"].erase("biomes");
    old["generation_params"]["features"].erase("structures_enabled");
    old["generation_params"]["features"].erase("rivers_enabled");
    for (int revision : {0, 6, 7, 8, 9}) {
        auto source = old;
        if (revision == 0)
            source.erase("schema_rev");
        else if (revision == 8)
            source = Json::parse(
                support::ReadClockTestFile(kRoot / "test/fixtures/worldgen/default-rev8.json"));
        else if (revision == 9)
            source = Json::parse(support::ReadClockTestFile(support::SourcePresetPath()));
        else
            source["schema_rev"] = revision;
        const auto key = "revision-" + std::to_string(revision);
        record(key, source, Use::Historical);
        record(key + ".new", source, Use::NewWorld);
        identities[key + ".canonical"] = world::CanonicalResolvedTerrainPresetJson(source);
    }
    EXPECT_EQ(identities["revision-0"], identities["revision-6"]);
    EXPECT_NE(identities["revision-6"], identities["revision-7"]);
    EXPECT_NE(identities["revision-6"], identities["revision-6.new"]);
    CheckFixture("presets", identities);
}

TEST(ExtractionCompatibility, FieldBytes) {
    // Two channels, one source on a sealed corner and one across a page seam.
    luminumbra::fields::EnergyFieldState field(2);
    field.SetAnchorCell(0, 0);
    field.QueueDeposit(42, -32, -32, 0, 65535);
    field.QueueDeposit(43, 0, -1, 1, 1920);
    for (std::uint64_t tick = 1; tick <= 11; ++tick)
        ASSERT_EQ(field.Tick(tick), 0u);
    ASSERT_GT(field.at_cell(-31, -32), 0u);
    ASSERT_GT(field.at_cell(-1, -1, 1), 0u);
    const auto bytes = field.SerializeRecord(11);
    CheckFixture("field", {{"canonical", field.CanonicalBytes()}, {"save", bytes}});
    luminumbra::fields::EnergyFieldState restored(2);
    ASSERT_TRUE(restored.DeserializeRecord(bytes, 11));
    restored.SetAnchorCell(0, 0);
    for (std::uint64_t tick = 12; tick <= 16; ++tick)
        ASSERT_EQ(field.Tick(tick), restored.Tick(tick));
    EXPECT_EQ(field.CanonicalBytes(), restored.CanonicalBytes());
}

ServerCliOptions Options(const support::HeadlessRoot& root, bool regions) {
    ServerCliOptions options;
    options.root = root.root_string();
    options.systems_config_override = luminumbra::core::SystemConfig::FromJsonString(
        regions ? R"({"sim":{"active_regions":{"enabled":true}}})"
                : R"({"sim":{"active_regions":{"enabled":false}}})");
    options.surface_radius = 0;
    options.collision_radius = 0;
    options.test_streaming_radius_cap = 1;
    options.seed = "424242";
    options.avatars = 1;
    options.ecology_roster = true;
    options.planted_roster = true;
    options.sim_budget = true;
    options.record_path = (root.path() / "host.lrec1").string();
    options.replay_path = options.record_path;
    options.artifact_path = (root.path() / "playback.json").string();
    return options;
}

Json Checkpoint(Runner& runner) {
    Luminumbra::Persistence::WorldStreamingStateSubHashes hashes;
    std::string hash;
    runner.ComputeWorldHashAndSubHashes(hash, hashes);
    return {{"tick", runner.TickCount()},
            {"world", hash},
            {"entities", hashes.entities},
            {"water", hashes.water},
            {"terrain", hashes.terrain},
            {"plants", runner.Session()->ComputePlantSubHash()},
            {"ecology", runner.ComputeEcologySubHash()}};
}

// Independent of the production graph. The fixture also pins the actual system
// completions, physics owner and authoritative state on each of these ticks.
void RecordPopulatedTick(Luminumbra::ExecutionTrace& trace, bool regions) {
    const auto record = [&](std::string_view phase, std::initializer_list<std::string_view> ids) {
        for (const auto id : ids)
            trace.record("phase", phase, id);
    };
    if (regions)
        record("HostPhysics", {"host.physics"});
    record("Activation", {"regions.sync", "regions.schedule"});
    if (regions)
        record("Ground", {"ground.objects"});
    record("Admission",
           {"containers.step",
            "creatures.regions",
            "creatures.admit",
            "creatures.coarse",
            "loose_props.block"});
    record("FieldPreparation", {"fields.prepare"});
    record("Agents",
           {"agents.animation",
            "agents.instinct",
            "agents.perception",
            "agents.scent",
            "agents.locomotion"});
    record("Creatures",
           {"hunters.decide",
            "creatures.brain",
            "creatures.seek_mates",
            "creatures.steering",
            "creatures.survival",
            "creatures.physics",
            "needs.apply",
            "health.apply",
            "bodies.step",
            "creatures.mating"});
    if (regions)
        record("RegionalClimate", {"fields.wind_weather"});
    else
        record("Climate", {"fields.wind", "fields.weather"});
    record("Fields", {"danger.strikes", "fields.aether", "fields.energy"});
    record("Foliage", {"foliage.prepare"});
    record("Growth", {"plants.irrigation", "plants.soil", "plants.growth"});
    record("Ecology", {"ecology.pollination", "ecology.disease", "ecology.crops"});
    record(
        "Wildlife",
        {"ecology.fire", "ecology.grazing", "ecology.lifespan", "ecology.alarm", "ecology.decay"});
    record("Behaviour",
           {"agents.circadian", "agents.territory", "agents.packs", "agents.migration"});
    if (!regions)
        record("LiveEvents", {"events.live"});
    record("Publication", {"regions.consumers", "foliage.publish"});
    if (regions)
        record("PublishedEvents", {"events.published"});
    record("Completion",
           {"danger.complete",
            "hearths.burn",
            "hunters.after_step",
            "loose_props.step",
            "needs.advance",
            "health.advance",
            "water.regional",
            "creatures.cleanup",
            "regions.complete",
            "fields.publish",
            "creatures.sync",
            "traces.advance",
            "terrain.destruction",
            "thrown.fly"});
}

void ExerciseHost(bool regions) {
    const support::HeadlessRoot root;
    const auto options = Options(root, regions);
    auto config = RunnerConfigFrom(options);
    // Playback gives every host avatar the common body, so this host must too.
    ASSERT_TRUE(Luminumbra::Server::UseDurableBodies(config));
    Json actual;
    {
        Runner runner(config, {.owner_continuation = true});
        ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
        auto& session = *runner.Session();
        ASSERT_EQ(session.SimulationHostIntegrationEnabled(), regions);
        ASSERT_EQ(runner.Avatars().size(), 1u);
        ASSERT_EQ(runner.CreatureCount(), 8u);
        ASSERT_FALSE(session.ComputePlantSubHash().empty());
        ASSERT_FALSE(runner.ComputeEcologySubHash().empty());
        auto header = runner.CaptureReplayHeader();
        if (!header.authority_boot.has_value())
            FAIL() << "Missing boot descriptor";
        const auto& boot = *header.authority_boot;
        std::vector<std::uint8_t> encoded;
        std::string error;
        ASSERT_TRUE(world::EncodeAuthorityBootDescriptor(boot, encoded, error)) << error;
        actual["boot"] = Hex(encoded);
        actual["authority"] = boot.authority_rules_revision;
        actual["identity"] = boot.system_config_identity;
        actual["preset"] = header.preset_content_hash;
        header.start_world_hash = runner.ComputeWorldHash();
        actual["start"] = header.start_world_hash;
        ASSERT_TRUE(ReplayRunnerConfigFrom(options, header).has_value());
        auto retired = header;
        if (!retired.authority_boot.has_value())
            FAIL() << "Missing boot descriptor copy";
        retired.authority_boot->authority_rules_revision = 14;
        retired.system_config_identity = regions ? "458db7209241a996" : "c9bde1ac55e9be1f";
        retired.authority_boot->system_config_identity = retired.system_config_identity;
        EXPECT_FALSE(ReplayRunnerConfigFrom(options, retired).has_value());

        replay::RegionScheduleTrace schedule;
        replay::ReplayWriter writer;
        ASSERT_TRUE(writer.Open(options.record_path, header));
        const auto* physics = session.GetPhysicsSystem();
        ASSERT_NE(physics, nullptr);
        const auto base = physics->solver_steps();
        ASSERT_EQ(session.BodyRoster().size(), 1u);
        const auto body_base = session.BodyRoster().entries().front().ledger.state().tick;
        Luminumbra::ExecutionTrace expected;
        EXPECT_EQ(session.GetSimulationScheduleTraceHash(), expected.hash());
        for (std::uint64_t tick = 1; tick <= 2; ++tick) {
            ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
            RecordPopulatedTick(expected, regions);
            EXPECT_EQ(session.GetSimulationScheduleTraceHash(), expected.hash()) << tick;
            using Stage = luminumbra::simulation::SimBudgetStage;
            const auto& budget = session.GetSimBudgetTelemetry();
            EXPECT_EQ(budget.Summarize(Stage::Creatures).work_total, 8u * tick);
            EXPECT_EQ(budget.Summarize(Stage::Crops).work_total, 6u * tick);
            EXPECT_EQ(physics->solver_steps() - base, tick);
            EXPECT_EQ(session.BodyTrace().rigid_updates, regions ? tick : 0u);
            EXPECT_EQ(session.BodyTrace().avatar_updates, regions ? tick : 0u);
            // The common body moves the one avatar, so the legacy character must not move too.
            EXPECT_EQ(physics->work_items().characters, 0u);
            ASSERT_EQ(session.BodyRoster().size(), 1u);
            EXPECT_EQ(session.BodyRoster().entries().front().ledger.state().tick - body_base, tick);
            auto state = Checkpoint(runner);
            state["solver_steps"] = physics->solver_steps() - base;
            state["session_steps"] = session.BodyTrace().rigid_updates;
            ASSERT_FALSE(session.GetSimBudgetTelemetry().StageOrder().empty());
            for (auto stage : session.GetSimBudgetTelemetry().StageOrder())
                state["phases"].push_back(
                    luminumbra::simulation::kSimBudgetStageNames[static_cast<std::size_t>(stage)]);
            if (regions) {
                state["schedule"] = session.GetRegionSchedule().digest;
                schedule.emplace_back(tick, session.GetRegionSchedule().digest);
            }
            actual["ticks"].push_back(state);
            writer.RecordInput(tick, {});
            writer.RecordCheckpoint({tick,
                                     state.at("world"),
                                     state.at("terrain"),
                                     state.at("water"),
                                     state.at("entities")});
        }
        ASSERT_TRUE(writer.Finalize(2, regions ? &schedule : nullptr));
        ASSERT_GT(runner.SaveFullSnapshot(), 0u);
        config.world_id = session.GetMetadata().worldId;
        auto callbacks = std::make_shared<int>(0);
        const std::weak_ptr<int> subscription = callbacks;
        session.GetSimulationEventBus().subscribe([callbacks](const auto&) { ++*callbacks; });
        callbacks.reset();
        ASSERT_FALSE(subscription.expired());
        ASSERT_FALSE(runner.Shutdown().save_failed);
        EXPECT_TRUE(subscription.expired());
        EXPECT_EQ(runner.Session(), nullptr);
        EXPECT_FALSE(runner.Shutdown().save_failed);
    }
    // Only fresh hosts spawn the fixture entities.
    config.ecology_roster = false;
    config.planted_roster = false;
    {
        Runner loaded(config, {.owner_continuation = true});
        ASSERT_TRUE(loaded.Boot()) << loaded.GetBootError();
        EXPECT_EQ(loaded.Session()->GetSimulationScheduleTraceHash(),
                  Luminumbra::ExecutionTrace{}.hash());
        ASSERT_EQ(loaded.TickCount(), 2u);
        ASSERT_EQ(loaded.Avatars().size(), 1u);
        actual["loaded"] = Checkpoint(loaded);
        const auto* physics = loaded.Session()->GetPhysicsSystem();
        ASSERT_NE(physics, nullptr);
        const auto base = physics->solver_steps();
        ASSERT_EQ(loaded.RunFixedTicks(1).ticks_executed, 1u);
        EXPECT_EQ(physics->solver_steps() - base, 1u);
        actual["continued"] = Checkpoint(loaded);
        ASSERT_FALSE(loaded.Shutdown().save_failed);
    }
    ASSERT_EQ(RunReplay(options), 0);
    CheckFixture(regions ? "regional" : "outer", actual);
}

TEST(ExtractionCompatibility, OuterPhysics) {
    ExerciseHost(false);
}
TEST(ExtractionCompatibility, RegionalPhysics) {
    ExerciseHost(true);
}

TEST(ExtractionCompatibility, CrossBorderMaterialChangesTerrainAfterReload) {
    using Luminumbra::MaterialType;
    const auto capture = [](MaterialType material, Json& result) {
        const support::HeadlessRoot root;
        Luminumbra::Server::ServerWorldRunnerConfig config;
        config.root_path = root.root_string();
        config.heavy_snapshot = true;
        config.surface_radius = 1;
        config.collision_radius = 1;
        config.test_streaming_radius_cap = 2;
        Runner original(config, {.owner_continuation = true});
        ASSERT_TRUE(original.Boot()) << original.GetBootError();
        const auto edits = original.ApplyTerrainEdits(material);
        result["before_paint"] = edits.fill.terrain;
        result["painted"] = edits.material.terrain;
        ASSERT_EQ(original.RunFixedTicks(2).ticks_executed, 2u);
        ASSERT_GT(original.SaveFullSnapshot(), 0u);
        config.world_id = original.Session()->GetMetadata().worldId;
        ASSERT_FALSE(config.world_id.empty());
        result["saved"] = Checkpoint(original);

        Runner loaded(config, {.owner_continuation = true});
        ASSERT_TRUE(loaded.Boot()) << loaded.GetBootError();
        ASSERT_EQ(loaded.TickCount(), 2u);
        result["loaded"] = Checkpoint(loaded);
        EXPECT_EQ(result.at("saved").at("terrain"), result.at("loaded").at("terrain"));
        ASSERT_EQ(loaded.RunFixedTicks(1).ticks_executed, 1u);
        result["continued"] = Checkpoint(loaded);
        const auto samples = edits.Observe(*loaded.Session());
        EXPECT_EQ(samples, edits.material.samples);
        result["sdf"] = samples.sdf;
        result["materials"] = samples.materials;
    };

    Json stone;
    Json soil;
    ASSERT_NO_FATAL_FAILURE(capture(MaterialType::Stone, stone));
    ASSERT_NO_FATAL_FAILURE(capture(MaterialType::Soil, soil));
    EXPECT_EQ(stone.at("before_paint"), soil.at("before_paint"));
    EXPECT_EQ(stone.at("sdf"), soil.at("sdf"));
    EXPECT_NE(stone.at("materials"), soil.at("materials"));
    EXPECT_NE(stone.at("painted"), soil.at("painted"));
    for (const auto* stage : {"saved", "loaded", "continued"}) {
        SCOPED_TRACE(stage);
        EXPECT_NE(stone.at(stage).at("terrain"), soil.at(stage).at("terrain"));
        EXPECT_NE(stone.at(stage).at("world"), soil.at(stage).at("world"));
    }
}
} // namespace
