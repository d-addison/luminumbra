#include "../support/GameSessionTestWorld.h"

#include "../support/IndexedSaveFixture.h"
#include "luminumbra_common/components/GrazeableComponent.h"
#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "luminumbra_common/persistence/PlantPersistence.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/SavedWorldCatalog.h"
#include "luminumbra_common/persistence/WorldSaveService.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
namespace C = Luminumbra::Components;
namespace P = Luminumbra::Persistence;
namespace T = Luminumbra::TestSupport;
using Service = P::WorldSaveService;
using Session = Luminumbra::world::GameSession;
using Snapshot = Luminumbra::Ecs::EntityRegistrySnapshot;

TEST(PlantV2, StableIdentityAndGrazingSurviveEvictionAndReplacement) {
    T::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    for (const bool regional : {false, true}) {
        SCOPED_TRACE(regional);
        Session session;
        session.SetRootPath(root.root_string());
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(regional);
        session.SetAetherStateEnabled(false);
        ASSERT_TRUE(session.CreateWorld(
            regional ? "Plant regional" : "Plant continuation", "1337", "default"));
        auto& registry = session.GetRegistry();
        const auto retired = T::ClockTestPlant(registry, {1, 0, 1});
        registry.destroy(retired);
        const auto plant = T::ClockTestPlant(registry, {2, 0, 2});
        registry.emplace<C::GrazeableComponent>(plant, 0.375f, 7u);
        const auto* id = registry.try_get<C::SimulationIdentityComponent>(plant);
        ASSERT_NE(id, nullptr);
        const auto original = id->id;
        EXPECT_EQ(original, 2u);
        const auto before = session.ComputePlantSubHash();
        const auto save = session.GetWorldSaveDir();
        ASSERT_TRUE(session.SaveWorldStateTo(save));
        ASSERT_TRUE(P::snapshot_index_exists(save));
        EXPECT_FALSE(std::filesystem::exists(Service::plant_identities_path(save)));
        registry.destroy(plant);
        const auto resident = registry.create();
        ASSERT_TRUE(session.LoadWorldStateFrom(save)) << session.GetWorldOpenError();
        EXPECT_TRUE(registry.valid(resident));
        EXPECT_EQ(session.ComputePlantSubHash(), before);
        auto plants = registry.view<C::PlantTag>();
        ASSERT_EQ(plants.size(), 1u);
        const auto restored = *plants.begin();
        EXPECT_NE(restored, plant);
        ASSERT_TRUE(registry.all_of<C::SimulationIdentityComponent>(restored));
        ASSERT_TRUE(registry.all_of<C::GrazeableComponent>(restored));
        EXPECT_EQ(registry.get<C::SimulationIdentityComponent>(restored).id, original);
        const auto& graze = registry.get<C::GrazeableComponent>(restored);
        EXPECT_EQ(graze.biomass, 0.375f);
        EXPECT_EQ(graze.last_grazed_tick, 7u);
        const auto extra = T::ClockTestPlant(registry, {3, 0, 3});
        ASSERT_TRUE(session.LoadWorldStateFrom(save));
        EXPECT_FALSE(registry.valid(extra));
        ASSERT_EQ(plants.size(), 1u);
        EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), 4u);
        registry.destroy(*plants.begin());
        ASSERT_TRUE(session.SaveWorldStateTo(save));
        T::ClockTestPlant(registry, {4, 0, 4});
        ASSERT_TRUE(session.LoadWorldStateFrom(save));
        EXPECT_TRUE(plants.empty());
        EXPECT_TRUE(registry.valid(resident));
        EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), 5u);
    }
    jobs.shutdown();
}

TEST(PlantV2, MandatoryEnvelopeAndStrictTransactionalDecode) {
    T::HeadlessRoot root;
    const auto save = root.path() / "plant-codec";
    Session session;
    auto& reg = session.GetRegistry();
    const auto first = T::ClockTestPlant(reg, {1, 0, 1});
    reg.emplace<C::GrazeableComponent>(first, 0.5f, 31u);
    T::ClockTestPlant(reg, {2, 0, 2});
    const auto snapshot = luminumbra::foliage::BuildPlantEntitySnapshot(reg);
    ASSERT_TRUE(Service::save_plant_entities(snapshot, save));
    const auto path = Service::plant_entities_path(save);
    const auto bytes = T::ReadClockTestFile(path);
    const auto document = nlohmann::json::parse(bytes);
    ASSERT_EQ(document.at("schema"), "luminumbra.plants.v2");
    EXPECT_EQ(document.at("next_id"), 3u);
    Snapshot admitted;
    ASSERT_TRUE(Service::load_plant_entities(admitted, save));
    ASSERT_EQ(admitted.entities.size(), 2u);
    const auto refuse = [&](const std::string& malformed) {
        std::ofstream(path, std::ios::binary) << malformed;
        EXPECT_FALSE(Service::load_plant_entities(admitted, save));
        ASSERT_EQ(admitted.entities.size(), 2u);
        EXPECT_EQ(admitted.entities.back().entity_id, 2u);
    };
    refuse(bytes.substr(0, bytes.size() / 2));
    for (const auto& schema : {"luminumbra.plants.v3", "luminumbra.ecs.entity_snapshot.v1"}) {
        auto invalid = document;
        invalid["schema"] = schema;
        refuse(invalid.dump());
    }
    auto invalid = document;
    invalid["entities"][1]["id"] = invalid["entities"][0]["id"];
    refuse(invalid.dump());
    refuse("{\"next_id\":3," + bytes.substr(1));
    std::filesystem::remove(path);
    EXPECT_FALSE(Service::load_plant_entities(admitted, save));
}

TEST(PlantV2, FrozenEnvelopeLoadsAcrossAuthorityRulesRevisions) {
    namespace F = luminumbra::foliage;
    T::HeadlessRoot root;
    const auto save = root.path() / "plant-revisions";
    const auto fixture = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                         "test/fixtures/active-regions/devel-off-plant-edit";
    const auto bytes = T::ExpectedRegionMember(fixture, "plant-entities.json");
    ASSERT_EQ(nlohmann::json::parse(bytes).at("authority_revision"), 24u);

    Session writer;
    writer.SetActiveRegionsEnabled(false);
    T::ClockTestPlant(writer.GetRegistry(), {8, 20, 8});
    const auto original = F::BuildPlantEntitySnapshot(writer.GetRegistry());
    ASSERT_TRUE(Service::save_plant_entities(original, save));
    ASSERT_EQ(T::ReadClockTestFile(Service::plant_entities_path(save)), bytes);

    Session reader;
    reader.SetActiveRegionsEnabled(true);
    ASSERT_NE(writer.EffectiveIdentityValues().EffectiveAuthorityRulesRevision(),
              reader.EffectiveIdentityValues().EffectiveAuthorityRulesRevision());
    Snapshot decoded;
    std::string error;
    ASSERT_TRUE(F::DecodePlantSnapshot(bytes, decoded, error)) << error;
    ASSERT_EQ(decoded.entities.size(), 1u);
    Snapshot loaded;
    ASSERT_TRUE(Service::load_plant_entities(loaded, save));
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(reader.GetRegistry(), loaded));
    EXPECT_EQ(reader.ComputePlantSubHash(), writer.ComputePlantSubHash());
}

TEST(PlantV2, UnsupportedEnvelopeRevisionsRefuseBeforeAdoption) {
    namespace F = luminumbra::foliage;
    T::HeadlessRoot root;
    const auto save = root.path() / "plant-refusal";
    Snapshot original;
    original.next_id = 7;
    ASSERT_TRUE(Service::save_plant_entities(original, save));
    const auto path = Service::plant_entities_path(save);
    auto document = nlohmann::json::parse(T::ReadClockTestFile(path));
    // The last value would look current if narrowed to 32 bits before comparison.
    for (const auto revision : {0ULL, 23ULL, 25ULL, (1ULL << 32) + 24ULL}) {
        SCOPED_TRACE(revision);
        document["authority_revision"] = revision;
        const auto bytes = document.dump();
        Snapshot retained;
        retained.next_id = 42;
        std::string error;
        EXPECT_FALSE(F::DecodePlantSnapshot(bytes, retained, error));
        EXPECT_NE(error.find("unsupported plant envelope revision"), std::string::npos) << error;
        EXPECT_EQ(retained.next_id, 42u);

        // Refresh the index so only the envelope revision can explain the refusal.
        ASSERT_TRUE(Luminumbra::Test::WriteIndexedSingleton(save, Service::kPlantPath, bytes));
        std::vector<std::string> errors;
        EXPECT_FALSE(Service::load_plant_entities(retained, save, &errors));
        ASSERT_EQ(errors.size(), 1u);
        EXPECT_EQ(errors.front(), error);
        EXPECT_EQ(retained.next_id, 42u);
    }
}

TEST(PlantV2, StateAndConsumedCursorEnterTheCheckpoint) {
    Session session;
    auto& reg = session.GetRegistry();
    const auto empty = session.ComputePlantSubHash();
    const auto plant = T::ClockTestPlant(reg, {1, 0, 1});
    const auto bare = session.ComputePlantSubHash();
    // Independent little-endian FNV-1a pins for cursor 2, one default plant
    // (ID 1, position 1/0/1, eight 0.5 genes) and its subsequent extinction.
    EXPECT_EQ(bare, "e05a2b6d7b2557df");
    auto& grazing = reg.emplace<C::GrazeableComponent>(plant);
    const auto full = session.ComputePlantSubHash();
    EXPECT_NE(full, bare);
    grazing.biomass = 0.25f;
    EXPECT_NE(session.ComputePlantSubHash(), full);
    reg.destroy(plant);
    EXPECT_NE(session.ComputePlantSubHash(), empty);
    EXPECT_EQ(session.ComputePlantSubHash(), "c570e6a393d75ef4");
}

TEST(PlantV2, EveryParticipatingFieldAndOptInAffectsTheProjection) {
    Session session;
    auto& registry = session.GetRegistry();
    const auto plant = T::ClockTestPlant(registry, {2, 3, 4});
    const auto hash = [&] {
        return session.ComputePlantSubHash();
    };
    const auto change = [&](auto& field, const char* name) {
        SCOPED_TRACE(name);
        const auto old = field;
        const auto before = hash();
        field = old == 0 ? 1 : 0;
        EXPECT_NE(hash(), before);
        field = old;
        EXPECT_EQ(hash(), before);
    };
    const auto add = [&]<class T>() -> T& {
        const auto before = hash();
        auto& component = registry.emplace<T>(plant);
        EXPECT_NE(hash(), before);
        return component;
    };
    registry.patch<C::TransformComponent>(plant, [&](auto& transform) {
        change(transform.position.x, "x");
        change(transform.position.y, "y");
        change(transform.position.z, "z");
    });
    for (auto& gene : registry.get<C::PlantGenomeComponent>(plant).genes)
        change(gene, "genes");
    registry.patch<C::PlantGrowthComponent>(plant, [&](auto& growth) {
        change(growth.species_id, "species_id");
        change(growth.stage, "stage");
        change(growth.quality, "quality");
        change(growth.growth_points, "growth_points");
        change(growth.stress_points, "stress_points");
        change(growth.tended, "tended");
        change(growth.planted_tick, "planted_tick");
        change(growth.last_tick, "last_tick");
    });
    auto& feeder = add.operator()<C::SoilFeederComponent>();
    change(feeder.uptake, "uptake");
    change(feeder.absorbed, "absorbed");
    auto& health = add.operator()<C::PlantHealthComponent>();
    change(health.infection, "infection");
    change(health.resistance, "resistance");
    change(health.state, "state");
    change(health.infected_ticks, "infected_ticks");
    auto& pollen = add.operator()<C::PollinationComponent>();
    change(pollen.pollinated, "pollinated");
    change(pollen.last_pollen_tick, "last_pollen_tick");
    change(pollen.crosses, "crosses");
    for (auto& gene : pollen.next_genome.genes)
        change(gene, "next_genome");
    auto& crop = add.operator()<C::CropLifecycleComponent>();
    change(crop.perennial, "perennial");
    change(crop.ripe_ticks, "ripe_ticks");
    change(crop.lifespan_ticks, "lifespan_ticks");
    change(crop.generations, "generations");
    change(crop.species_id, "crop species_id");
    const auto unowned = hash();
    auto& owner = registry.emplace<C::PlantRegionComponent>(plant, 1u, 0, 0, 0u);
    EXPECT_NE(hash(), unowned);
    registry.patch<C::PlantRegionComponent>(plant, [&](auto& region) {
        change(region.owner_x, "owner_x");
        change(region.owner_z, "owner_z");
    });
    change(owner.region_stamp, "region_stamp");
    const auto untagged = hash();
    registry.emplace<C::PollinationTag>(plant);
    EXPECT_NE(hash(), untagged);
    auto& fuel = add.operator()<C::CombustibleComponent>();
    change(fuel.fuel_milli, "fuel_milli");
    change(fuel.moisture_milli, "moisture_milli");
    change(fuel.burn_state, "burn_state");
    change(fuel.burn_ticks_remaining, "burn_ticks_remaining");
    change(fuel.ignition_radius, "ignition_radius");
    auto& mortal = add.operator()<C::MortalComponent>();
    change(mortal.age_ticks, "age_ticks");
    change(mortal.lifespan_ticks, "lifespan_ticks");
    change(mortal.dead, "dead");
    auto& graze = add.operator()<C::GrazeableComponent>();
    change(graze.biomass, "biomass");
    change(graze.last_grazed_tick, "last_grazed_tick");
    change(add.operator()<C::WaterSourceComponent>().output, "output");
    auto& fire = add.operator()<C::IgnitionSourceComponent>();
    change(fire.radius, "radius");
    change(fire.intensity, "intensity");
    change(add.operator()<C::FlowingWaterSourceComponent>().flow_rate, "flow_rate");
    auto& decay = add.operator()<C::DecayComponent>();
    change(decay.decay_ticks, "decay_ticks");
    change(decay.decay_duration, "decay_duration");
    change(decay.nutrient_released_milli, "nutrient_released_milli");
    change(decay.fully_decomposed, "fully_decomposed");
    auto& emitter = add.operator()<C::FieldEmitterComponent>();
    change(emitter.channel, "channel");
    change(emitter.rate_raw_per_tick, "rate_raw_per_tick");
    change(emitter.radius_cells, "radius_cells");
    namespace F = luminumbra::foliage;
    const auto original = F::BuildPlantEntitySnapshot(registry);
    ASSERT_EQ(original.entities.front().components.size(), 17u);
    std::string payload, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(original, payload, error)) << error;
    Snapshot decoded;
    ASSERT_TRUE(F::DecodePlantSnapshot(payload, decoded, error)) << error;
    Session restored;
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(restored.GetRegistry(), decoded));
    EXPECT_EQ(restored.ComputePlantSubHash(), hash());
    const auto previous = hash();
    registry.destroy(T::ClockTestPlant(registry, {0, 0, 0}));
    EXPECT_NE(hash(), previous);
    const auto allocated = hash();
    owner.persistent_id = 2;
    registry.get<C::SimulationIdentityComponent>(plant).id = 2;
    EXPECT_NE(hash(), allocated);
}

TEST(PlantV2, CommitCannotRewindAnExtinctRosterOrReplaceItsIndex) {
    T::HeadlessRoot root;
    const auto save = root.path() / "extinct";
    Snapshot empty;
    empty.next_id = 11;
    ASSERT_TRUE(Service::save_plant_entities(empty, save));
    const auto original = T::ReadClockTestFile(Service::plant_entities_path(save));
    const auto index = T::ReadClockTestFile(P::snapshot_index_path(save));
    --empty.next_id;
    std::vector<std::string> errors;
    EXPECT_FALSE(Service::save_plant_entities(empty, save, &errors));
    ASSERT_FALSE(errors.empty());
    EXPECT_NE(errors.front().find("cursor"), std::string::npos) << errors.front();
    EXPECT_EQ(T::ReadClockTestFile(Service::plant_entities_path(save)), original);
    EXPECT_EQ(T::ReadClockTestFile(P::snapshot_index_path(save)), index);
    EXPECT_FALSE(P::journal_pending(save));
    ASSERT_TRUE(Service::load_plant_entities(empty, save));
    EXPECT_EQ(empty.next_id, 11u);
    EXPECT_TRUE(empty.entities.empty());
}

TEST(PlantV2, CodecRefusesMalformedAuthorityEvenWithoutAnIndex) {
    namespace F = luminumbra::foliage;
    Session session;
    T::ClockTestPlant(session.GetRegistry(), {0, 0, 0});
    T::ClockTestPlant(session.GetRegistry(), {1, 0, 1});
    auto snapshot = F::BuildPlantEntitySnapshot(session.GetRegistry());
    std::string payload, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(snapshot, payload, error)) << error;
    const auto doc = nlohmann::json::parse(payload);
    ASSERT_EQ(doc.dump(), payload);
    const auto refuse = [&](const std::string& bytes) {
        EXPECT_FALSE(F::DecodePlantSnapshot(bytes, snapshot, error));
        EXPECT_FALSE(error.empty());
        std::string unchanged;
        ASSERT_TRUE(F::EncodePlantSnapshot(snapshot, unchanged, error));
        EXPECT_EQ(unchanged, payload);
    };
    refuse(payload.substr(0, payload.size() - 1));
    refuse("{\"next_id\":3," + payload.substr(1));
    refuse(Luminumbra::Ecs::SerializeEntityRegistrySnapshotJson(snapshot));
    for (const auto& field : {"schema",
                              "authority_revision",
                              "order_contract",
                              "entity_count",
                              "component_count",
                              "next_id"}) {
        SCOPED_TRACE(field);
        auto invalid = doc;
        invalid[field] = 0;
        refuse(invalid.dump());
    }
    for (const auto& id :
         std::vector<nlohmann::json>{0, -1, 1, 2.0, true, 3, std::uint64_t{1} << 63}) {
        auto invalid = doc;
        invalid["entities"][1]["id"] = id;
        refuse(invalid.dump());
    }
    auto invalid = doc;
    std::swap(invalid["entities"][0], invalid["entities"][1]);
    refuse(invalid.dump());
    for (const auto& field : {"type", "version", "data"}) {
        auto changed = doc;
        changed["entities"][1]["components"][0][field] = 77u;
        refuse(changed.dump());
    }
    invalid = doc;
    auto& components = invalid["entities"][0]["components"];
    std::swap(components[0], components[1]);
    refuse(invalid.dump());
    components[1] = components[0];
    refuse(invalid.dump());
    invalid = doc;
    invalid["next_id"] = std::uint64_t{1} << 63;
    ASSERT_TRUE(F::DecodePlantSnapshot(invalid.dump(), snapshot, error)) << error;
    EXPECT_EQ(snapshot.next_id, std::uint64_t{1} << 63);
}

TEST(PlantV2, EmptyIndexedRosterMakesNonRegionalEditsIncremental) {
    T::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Session session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(false);
    ASSERT_TRUE(session.CreateWorld("Initial snapshot", "1337", "default"));
    const auto save = session.GetWorldSaveDir();
    ASSERT_TRUE(Service::has_world_save(save));
    ASSERT_FALSE(Service::has_chunk_snapshot(save));
    // Even an empty roster establishes a save. Only x=0 is dirty.
    ASSERT_NO_FATAL_FAILURE(T::AdoptRegionGoldenChunk(session, 0));
    ASSERT_NO_FATAL_FAILURE(T::AdoptRegionGoldenChunk(session, 32));
    Luminumbra::world::WorldStateSaveReport report;
    ASSERT_TRUE(session.SaveWorldState(&report));
    ASSERT_EQ(report.chunks_total, 2u);
    ASSERT_EQ(report.chunks_dirty, 1u);
    const auto dirty = Service::read_chunk(save, {0, 0, 0}, true);
    ASSERT_EQ(dirty.status, Service::ChunkReadStatus::Found) << dirty.error;
    ASSERT_NE(dirty.chunk, nullptr);
    ASSERT_FALSE(dirty.chunk->heightmap_data.empty());
    EXPECT_EQ(dirty.chunk->heightmap_data.front(), 8.0f);
    EXPECT_EQ(Service::read_chunk(save, {32, 0, 0}, true).status, Service::ChunkReadStatus::Absent);
    EXPECT_NE(session.GetWorldSystem()->find_streamed_chunk({32, 0, 0}), nullptr);
    jobs.shutdown();
}

TEST(PlantV2, ManifestRevisionRefusalPrecedesMissingPlantMember) {
    T::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Session session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateWorld("Manifest admission", "1337", "default"));
    ASSERT_NO_FATAL_FAILURE(T::AdoptRegionGoldenChunk(session, 0));
    ASSERT_TRUE(session.SaveWorldState());
    const auto save = session.GetWorldSaveDir();
    const auto id = session.GetMetadata().worldId;
    const auto path = Service::world_manifest_path(save);
    auto manifest = nlohmann::json::parse(T::ReadClockTestFile(path));
    ASSERT_EQ(manifest.erase("terrainGenerationRevision"), 1u);
    ASSERT_TRUE(Luminumbra::Test::WriteIndexedSingleton(
        save, "chunks/region/world-manifest.json", manifest.dump()));
    const auto reads = Service::region_read_count_for_testing();
    const auto revision = session.WorldRevision();
    // An intact, correctly indexed roster cannot bypass manifest admission.
    Snapshot retained;
    retained.next_id = 42;
    std::vector<std::string> errors;
    EXPECT_FALSE(Service::load_plant_entities(retained, save, &errors));
    EXPECT_EQ(errors, std::vector<std::string>{Service::kObsoleteTerrainMessage});
    EXPECT_EQ(retained.next_id, 42u);
    ASSERT_TRUE(std::filesystem::remove(Service::plant_entities_path(save)));
    const auto inspected = P::InspectSavedWorld(root.path(), id);
    ASSERT_EQ(inspected.error, Service::kObsoleteTerrainMessage);
    EXPECT_FALSE(session.LoadWorld(id));
    EXPECT_EQ(session.GetWorldOpenError(), inspected.error);
    EXPECT_EQ(session.WorldRevision(), revision);
    EXPECT_EQ(Service::region_read_count_for_testing(), reads);
    EXPECT_FALSE(std::filesystem::exists(Service::plant_entities_path(save)));
    EXPECT_EQ(T::ReadClockTestFile(path), manifest.dump());
    jobs.shutdown();
}

TEST(PlantV2, RefusePreV2WorldWithoutChangingLiveStateOrDisk) {
    T::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Session session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(false);
    session.SetAetherStateEnabled(false);
    ASSERT_TRUE(session.CreateWorld("Legacy plant refusal", "1337", "default"));
    auto& registry = session.GetRegistry();
    const auto live = T::ClockTestPlant(registry, {4, 0, 4});
    const auto hash = session.ComputePlantSubHash();
    const auto revision = session.WorldRevision();
    const auto save = session.GetWorldSaveDir();
    const auto path = Service::plant_entities_path(save);
    ASSERT_TRUE(Luminumbra::Test::MakePreIndexFixture(save));
    // A real world with zero plants used to have no plant member at all.
    for (const bool with_roster : {false, true}) {
        SCOPED_TRACE(with_roster);
        if (with_roster)
            std::ofstream(path, std::ios::binary)
                << Luminumbra::Ecs::SerializeEntityRegistrySnapshotJson(
                       luminumbra::foliage::BuildPlantEntitySnapshot(registry));
        const auto bytes = T::ReadClockTestFile(path);
        EXPECT_FALSE(session.LoadWorldStateFrom(save));
        EXPECT_NE(session.GetWorldOpenError().find("plant authority"), std::string::npos);
        EXPECT_EQ(session.WorldRevision(), revision);
        EXPECT_TRUE(registry.valid(live));
        EXPECT_EQ(session.ComputePlantSubHash(), hash);
        EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), 2u);
        EXPECT_EQ(T::ReadClockTestFile(path), bytes);
        EXPECT_EQ(std::filesystem::exists(path), with_roster);
        EXPECT_FALSE(P::snapshot_index_exists(save));
    }
    jobs.shutdown();
}

TEST(PlantV2, SavedIdCannotDisplaceAnUnrelatedResident) {
    T::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Session session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(false);
    session.SetAetherStateEnabled(false);
    ASSERT_TRUE(session.CreateWorld("Collision", "1337", "default"));
    auto& registry = session.GetRegistry();
    const auto plant = T::ClockTestPlant(registry, {1, 0, 1});
    const auto id = registry.get<C::SimulationIdentityComponent>(plant).id;
    const auto save = session.GetWorldSaveDir();
    ASSERT_TRUE(session.SaveWorldStateTo(save));
    registry.destroy(plant);
    const auto resident = registry.create();
    registry.emplace<C::SimulationIdentityComponent>(resident, id);
    const auto live = T::ClockTestPlant(registry, {0, 0, 0});
    const auto before = session.ComputePlantSubHash();
    EXPECT_FALSE(session.LoadWorldStateFrom(save));
    EXPECT_TRUE(registry.valid(live));
    EXPECT_TRUE(registry.valid(resident));
    EXPECT_EQ(session.ComputePlantSubHash(), before);
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), 3u);
    jobs.shutdown();
}

TEST(PlantV2, SavedPlantWithMissingProfileLoadsGrowsAndResavesIntact) {
    namespace F = luminumbra::foliage;
    F::SpeciesRegistry bundled;
    std::vector<std::string> errors;
    ASSERT_EQ(bundled.LoadFromDirectory(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                            "data/common/foliage/species",
                                        errors),
              2u);
    EXPECT_TRUE(errors.empty());
    EXPECT_EQ(bundled.Find("wheat"), nullptr);
    EXPECT_EQ(bundled.Find("oak"), nullptr);
    const auto wheat_id = F::SpeciesId16("wheat");
    const auto oak_id = F::SpeciesId16("oak");
    ASSERT_NE(wheat_id, oak_id);

    T::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Session session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(false);
    session.SetAetherStateEnabled(false);
    ASSERT_TRUE(session.CreateWorld("Missing plant profiles", "1337", "default"));
    auto& registry = session.GetRegistry();

    const auto wheat = T::ClockTestPlant(registry, {2, 0, 2});
    registry.patch<C::PlantGrowthComponent>(wheat, [&](auto& growth) {
        growth.species_id = wheat_id;
        growth.stage = static_cast<std::uint8_t>(C::PlantStage::Fruiting);
    });
    auto& wheat_life = registry.emplace<C::CropLifecycleComponent>(wheat);
    wheat_life.perennial = false;
    wheat_life.lifespan_ticks = 1u;
    wheat_life.species_id = wheat_id;
    registry.emplace<C::GrazeableComponent>(wheat, 0.75f, 3u);

    const auto oak = T::ClockTestPlant(registry, {6, 0, 6});
    registry.patch<C::PlantGrowthComponent>(oak, [&](auto& growth) {
        growth.species_id = oak_id;
        growth.tended = 200u;
    });
    auto& oak_life = registry.emplace<C::CropLifecycleComponent>(oak);
    oak_life.perennial = true;
    oak_life.lifespan_ticks = 4800u;
    oak_life.species_id = oak_id;

    const auto before = session.ComputePlantSubHash();
    const auto save = session.GetWorldSaveDir();
    ASSERT_TRUE(session.SaveWorldStateTo(save));
    registry.destroy(wheat);
    registry.destroy(oak);

    ASSERT_TRUE(session.LoadWorldStateFrom(save)) << session.GetWorldOpenError();
    EXPECT_EQ(session.ComputePlantSubHash(), before);
    ASSERT_EQ(registry.view<C::PlantTag>().size(), 2u);

    for (int i = 0; i < 2; ++i)
        ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    const auto after_tick = session.ComputePlantSubHash();
    EXPECT_NE(after_tick, before);

    bool saw_wheat_child = false;
    bool saw_oak = false;
    const auto plants = registry.view<C::PlantTag>();
    ASSERT_EQ(plants.size(), 2u);
    for (const auto entity : plants) {
        ASSERT_TRUE(registry.all_of<C::PlantGrowthComponent>(entity));
        ASSERT_TRUE(registry.all_of<C::CropLifecycleComponent>(entity));
        ASSERT_TRUE(registry.all_of<C::SimulationIdentityComponent>(entity));
        const auto& growth = registry.get<C::PlantGrowthComponent>(entity);
        const auto& life = registry.get<C::CropLifecycleComponent>(entity);
        const auto id = registry.get<C::SimulationIdentityComponent>(entity).id;
        if (growth.species_id == wheat_id) {
            saw_wheat_child = true;
            EXPECT_GT(id, 2u);
            EXPECT_EQ(life.species_id, wheat_id);
            EXPECT_FALSE(life.perennial);
            EXPECT_EQ(life.lifespan_ticks, 1u);
            EXPECT_TRUE(registry.all_of<C::GrazeableComponent>(entity));
        } else if (growth.species_id == oak_id) {
            saw_oak = true;
            EXPECT_EQ(id, 2u);
            EXPECT_EQ(life.species_id, oak_id);
            EXPECT_TRUE(life.perennial);
            EXPECT_EQ(life.lifespan_ticks, 4800u);
            EXPECT_GT(growth.growth_points, 0u);
            EXPECT_GE(growth.last_tick, 2u);
        } else {
            ADD_FAILURE() << "unexpected species_id " << growth.species_id;
        }
    }
    EXPECT_TRUE(saw_wheat_child);
    EXPECT_TRUE(saw_oak);

    ASSERT_TRUE(session.SaveWorldStateTo(save));
    ASSERT_TRUE(session.LoadWorldStateFrom(save)) << session.GetWorldOpenError();
    EXPECT_EQ(session.ComputePlantSubHash(), after_tick);
    jobs.shutdown();
}

} // namespace
