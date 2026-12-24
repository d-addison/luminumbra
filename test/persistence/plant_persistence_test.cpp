// Plant v2 projection and persistence admission, including empty rosters.
#include <gtest/gtest.h>

#include <algorithm>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <entt/entt.hpp>

#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CropLifecycleComponents.h"
#include "luminumbra_common/components/DiseaseComponents.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/components/PollinationComponents.h"
#include "luminumbra_common/components/SoilComponents.h"
#include "luminumbra_common/core/WaterComponents.h"
#include "luminumbra_common/ecs/EntitySnapshot.h"
#include "luminumbra_common/persistence/PlantPersistence.h"
#include "luminumbra_common/persistence/SavedJsonAdmission.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/WorldStreamingState.h"

#include "../support/UniqueTempPath.h"
#include <filesystem>
#include <fstream>
#include <ios>
#include <system_error>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

namespace C = ::Luminumbra::Components;
namespace F = luminumbra::foliage;
namespace E = ::Luminumbra::Ecs;

// A plant with just the required components (tag + genome + growth + transform).
entt::entity barePlant(entt::registry& r, float x, std::uint8_t stage, std::uint32_t growth) {
    auto& ledger = r.ctx().emplace<Luminumbra::world::ActiveRegionLedger>();
    r.ctx().emplace<F::PlantIdentitySource>(&ledger);
    auto e = r.create();
    const auto allocated = Luminumbra::simulation::AllocateSimulationIdentity(ledger);
    if (!allocated.has_value())
        throw std::runtime_error("plant identity allocation refused");
    r.emplace<C::SimulationIdentityComponent>(e, *allocated);
    r.emplace<C::PlantTag>(e);
    r.emplace<C::TransformComponent>(e).position = Luminumbra::Vec3(x, 1.5f, -x);
    auto& gn = r.emplace<C::PlantGenomeComponent>(e);
    for (std::size_t i = 0; i < gn.genes.size(); ++i)
        gn.genes[i] = 0.1f + 0.1f * static_cast<float>((i + static_cast<std::size_t>(x)) % 8);
    auto& g = r.emplace<C::PlantGrowthComponent>(e);
    g.species_id = static_cast<std::uint16_t>(x);
    g.stage = stage;
    g.quality = 73;
    g.growth_points = growth;
    g.stress_points = growth / 4u;
    g.tended = 12;
    g.planted_tick = 100;
    g.last_tick = 100 + growth;
    return e;
}

#if !defined(_WIN32)
TEST(PlantPersistence, EmptyRosterFlushFailureKeepsTheCommittedRoster) {
    namespace SS = ::Luminumbra::Persistence;
    const auto directory = Luminumbra::TestSupport::CreateUniqueTempDirectory("plant-unlink-");
    struct Cleanup {
        const std::filesystem::path& path;
        ~Cleanup() {
            SS::WorldSaveService::set_directory_flush_failure_for_testing(-1);
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{directory};
    const auto path = SS::WorldSaveService::plant_entities_path(directory);
    entt::registry plants;
    barePlant(plants, 1.0f, 0, 5);
    ASSERT_TRUE(
        SS::WorldSaveService::save_plant_entities(F::BuildPlantEntitySnapshot(plants), directory));
    E::EntityRegistrySnapshot empty;
    empty.next_id = 2;
    for (int attempt = 0; attempt < 2; ++attempt) {
        SS::WorldSaveService::set_directory_flush_failure_for_testing(0);
        std::vector<std::string> errors;
        EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(empty, directory, &errors));
        EXPECT_TRUE(std::filesystem::exists(path));
        EXPECT_FALSE(errors.empty());
        SS::WorldSaveService::set_directory_flush_failure_for_testing(-1);
        E::EntityRegistrySnapshot retained;
        ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(retained, directory));
        ASSERT_EQ(retained.entities.size(), 1u);
    }
    EXPECT_TRUE(SS::WorldSaveService::save_plant_entities(empty, directory));
}
#endif

TEST(PlantPersistence, InvalidLastPlantLeavesRegistryAndEntitySequenceUnchanged) {
    entt::registry source;
    barePlant(source, 1.0f, 3, 500);
    barePlant(source, 2.0f, 3, 600);
    const auto original = F::BuildPlantEntitySnapshot(source);
    const std::vector<nlohmann::json> invalid_numbers = {1e38, -1, 256, 1.5, "3", nullptr, true};
    for (const auto& invalid : invalid_numbers) {
        SCOPED_TRACE(invalid.dump());
        auto snapshot = original;
        for (auto& component : snapshot.entities.back().components) {
            if (component.type == "PlantGrowth")
                component.data["stage"] = invalid;
        }
        entt::registry target;
        const auto existing = barePlant(target, 4.0f, 3, 700);
        const auto before =
            E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(target));
        EXPECT_FALSE(F::ApplyPlantEntitySnapshot(target, snapshot));
        EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(target)),
                  before);
        EXPECT_EQ(entt::to_integral(target.create()), entt::to_integral(existing) + 1u);
    }
}

TEST(PlantPersistence, EveryNumericAndBooleanProjectionIsValidatedBeforeMutation) {
    entt::registry source;
    const auto plant = barePlant(source, 1.0f, 3, 500);
    source.emplace<C::SoilFeederComponent>(plant);
    source.emplace<C::PlantHealthComponent>(plant);
    source.emplace<C::PollinationComponent>(plant);
    source.emplace<C::CropLifecycleComponent>(plant);
    const auto original = F::BuildPlantEntitySnapshot(source);
    for (std::size_t component_index = 0;
         component_index < original.entities.front().components.size();
         ++component_index) {
        const auto& data = original.entities.front().components[component_index].data;
        for (auto field = data.begin(); field != data.end(); ++field) {
            for (const bool missing : {false, true}) {
                SCOPED_TRACE(original.entities.front().components[component_index].type);
                SCOPED_TRACE(field.key());
                SCOPED_TRACE(missing);
                auto snapshot = original;
                auto& changed = snapshot.entities.front().components[component_index].data;
                if (missing)
                    changed.erase(field.key());
                else if (field.value().is_array())
                    changed[field.key()] = nlohmann::json::array({"invalid"});
                else
                    changed[field.key()] = "invalid";
                entt::registry target;
                EXPECT_FALSE(F::ApplyPlantEntitySnapshot(target, snapshot));
                EXPECT_TRUE(target.view<C::PlantTag>().empty());
                EXPECT_EQ(entt::to_integral(target.create()), 0u);
            }
        }
    }
    for (const auto& type : {"Transform",
                             "PlantGenome",
                             "PlantGrowth",
                             "SoilFeeder",
                             "PlantHealth",
                             "Pollination",
                             "CropLifecycle"}) {
        auto snapshot = original;
        const auto& components = original.entities.front().components;
        const auto found = std::find_if(
            components.begin(), components.end(), [&](const auto& c) { return c.type == type; });
        ASSERT_NE(found, components.end());
        snapshot.entities.front().components.push_back(*found);
        entt::registry target;
        EXPECT_FALSE(F::ApplyPlantEntitySnapshot(target, snapshot));
        EXPECT_EQ(entt::to_integral(target.create()), 0u);
    }
}

TEST(PlantPersistence, NumericRangeChecksPrecedeEveryProjection) {
    entt::registry source;
    const auto plant = barePlant(source, 1.0f, 3, 500);
    source.emplace<C::SoilFeederComponent>(plant);
    source.emplace<C::PlantHealthComponent>(plant);
    source.emplace<C::PollinationComponent>(plant);
    source.emplace<C::CropLifecycleComponent>(plant);
    const auto original = F::BuildPlantEntitySnapshot(source);
    for (std::size_t i = 0; i < original.entities.front().components.size(); ++i) {
        const auto& component = original.entities.front().components[i];
        for (auto field = component.data.begin(); field != component.data.end(); ++field) {
            if (field->is_boolean())
                continue;
            const std::vector<nlohmann::json> invalid =
                field->is_array()
                    ? std::vector<nlohmann::json>{nlohmann::json::array({1e38 * 10.0}),
                                                  nlohmann::json::array({nullptr})}
                : field->is_number_float()
                    ? std::vector<nlohmann::json>{1e38 * 10.0,
                                                  std::numeric_limits<double>::infinity()}
                    : std::vector<nlohmann::json>{
                          -1, 1e38, std::numeric_limits<std::uint64_t>::max()};
            for (const auto& value : invalid) {
                SCOPED_TRACE(component.type + "." + field.key());
                auto snapshot = original;
                snapshot.entities.front().components[i].data[field.key()] = value;
                entt::registry target;
                EXPECT_FALSE(F::ApplyPlantEntitySnapshot(target, snapshot));
                EXPECT_EQ(entt::to_integral(target.create()), 0u);
            }
        }
    }
}

TEST(PlantPersistence, DiskRefusalsLeaveOutputAndExistingFilesUnchanged) {
    namespace P = ::Luminumbra::Persistence;
    const auto dir = Luminumbra::TestSupport::CreateUniqueTempDirectory("plant-admission-");
    struct Cleanup {
        const std::filesystem::path& path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{dir};
    entt::registry source;
    barePlant(source, 1.0f, 3, 500);
    const auto original = F::BuildPlantEntitySnapshot(source);
    ASSERT_TRUE(P::WorldSaveService::save_plant_entities(original, dir));
    auto invalid = original;
    for (auto& component : invalid.entities.front().components) {
        if (component.type == "PlantGrowth")
            component.data["stage"] = 1e38;
    }
    std::vector<std::string> errors;
    EXPECT_FALSE(P::WorldSaveService::save_plant_entities(invalid, dir, &errors));
    EXPECT_FALSE(errors.empty());
    E::EntityRegistrySnapshot loaded;
    ASSERT_TRUE(P::WorldSaveService::load_plant_entities(loaded, dir));
    const auto expected = E::SerializeEntityRegistrySnapshotJson(original);
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), expected);
    const auto path = P::WorldSaveService::plant_entities_path(dir);
    const auto invalid_bytes = E::SerializeEntityRegistrySnapshotJson(invalid);
    ASSERT_TRUE(P::WorldSaveService::write_file_durably(path, invalid_bytes));
    EXPECT_FALSE(P::WorldSaveService::load_plant_entities(loaded, dir, &errors));
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), expected);
    std::ifstream input(path, std::ios::binary);
    const std::string disk_bytes{std::istreambuf_iterator<char>(input),
                                 std::istreambuf_iterator<char>()};
    EXPECT_EQ(disk_bytes, invalid_bytes);
}

TEST(PlantPersistence, ComponentDomainsAreCheckedBeforeAnyPlantIsAdopted) {
    entt::registry source;
    barePlant(source, 1.0f, 3, 500);
    const auto last = barePlant(source, 2.0f, 3, 600);
    source.emplace<C::PlantHealthComponent>(last);
    source.emplace<C::PollinationComponent>(last);
    const auto original = F::BuildPlantEntitySnapshot(source);
    struct InvalidField {
        std::string type;
        std::string field;
        nlohmann::json value;
    };
    const std::vector<InvalidField> invalid = {
        {"PlantGrowth", "stage", C::kPlantStageCount},
        {"PlantGrowth", "stage", 255},
        {"PlantGrowth", "quality", 101},
        {"PlantHealth", "state", C::kPlantDiseaseStateCount},
        {"PlantHealth", "infection", C::kDiseaseUnitScale + 1u},
        {"PlantHealth", "resistance", C::kDiseaseUnitScale + 1u}};
    const auto expect_refused = [](const E::EntityRegistrySnapshot& snapshot) {
        entt::registry target;
        const auto existing = barePlant(target, 4.0f, 3, 700);
        const auto before =
            E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(target));
        EXPECT_FALSE(F::ValidatePlantEntitySnapshot(snapshot));
        EXPECT_FALSE(F::ApplyPlantEntitySnapshot(target, snapshot));
        EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(target)),
                  before);
        EXPECT_EQ(entt::to_integral(target.create()), entt::to_integral(existing) + 1u);
    };
    for (const auto& field : invalid) {
        SCOPED_TRACE(field.type + "." + field.field);
        auto snapshot = original;
        for (auto& component : snapshot.entities.back().components) {
            if (component.type == field.type)
                component.data[field.field] = field.value;
        }
        expect_refused(snapshot);
    }
    // Check every adopted gene in both the current and pending pollination genome.
    // The tiny excursions would round back into [0,1] if checked after float conversion.
    for (const auto& type : {"PlantGenome", "Pollination"}) {
        for (std::size_t gene = 0; gene < C::kPlantGeneCount; ++gene) {
            for (const double value : {-0.01, 1.01, 1e20, -1e-50, 1.0 + 1e-12}) {
                SCOPED_TRACE(type);
                SCOPED_TRACE(gene);
                SCOPED_TRACE(value);
                auto snapshot = original;
                for (auto& component : snapshot.entities.back().components) {
                    if (component.type == type)
                        component
                            .data[component.type == "PlantGenome" ? "genes" : "next_genome"][gene] =
                            value;
                }
                expect_refused(snapshot);
            }
        }
    }
}

TEST(PlantPersistence, EveryPlantRequiresAllCoreComponentsBeforeRegistryMutation) {
    entt::registry source;
    barePlant(source, 1.0f, 3, 500);
    barePlant(source, 2.0f, 3, 600);
    const auto original = F::BuildPlantEntitySnapshot(source);
    for (unsigned mask = 0; mask < 7; ++mask) {
        SCOPED_TRACE(mask);
        auto snapshot = original;
        auto& components = snapshot.entities.back().components;
        std::erase_if(components, [mask](const auto& component) {
            return (component.type == "Transform" && (mask & 1u) == 0) ||
                   (component.type == "PlantGenome" && (mask & 2u) == 0) ||
                   (component.type == "PlantGrowth" && (mask & 4u) == 0);
        });
        entt::registry target;
        const auto existing = barePlant(target, 4.0f, 3, 700);
        const auto before =
            E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(target));
        EXPECT_FALSE(F::ValidatePlantEntitySnapshot(snapshot));
        EXPECT_FALSE(F::ApplyPlantEntitySnapshot(target, snapshot));
        EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(target)),
                  before);
        EXPECT_EQ(entt::to_integral(target.create()), entt::to_integral(existing) + 1u);
    }
}

TEST(PlantPersistence, PartialPlantRecordsAreRefusedBeforePublicationOrAdoption) {
    namespace SS = ::Luminumbra::Persistence;
    const auto directory =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("partial-plant-records-");
    struct Cleanup {
        const std::filesystem::path& path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{directory};
    entt::registry source;
    barePlant(source, 1.0f, 3, 500);
    const auto original = F::BuildPlantEntitySnapshot(source);
    for (unsigned mask = 0; mask < 7; ++mask) {
        SCOPED_TRACE(mask);
        auto snapshot = original;
        std::erase_if(snapshot.entities.front().components, [mask](const auto& component) {
            return (component.type == "Transform" && (mask & 1u) == 0) ||
                   (component.type == "PlantGenome" && (mask & 2u) == 0) ||
                   (component.type == "PlantGrowth" && (mask & 4u) == 0);
        });
        std::vector<std::string> errors;
        EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(snapshot, directory, &errors));
        EXPECT_FALSE(errors.empty());
        EXPECT_FALSE(std::filesystem::exists(SS::WorldSaveService::plant_entities_path(directory)));
        entt::registry target;
        EXPECT_FALSE(F::ApplyPlantEntitySnapshot(target, snapshot));
        EXPECT_TRUE(target.view<C::PlantTag>().empty());
    }
}

TEST(PlantPersistence, RepresentableMaximaLoadButPartialGenomesAreRefused) {
    entt::registry source;
    const auto plant = barePlant(source, 1.0f, 3, 500);
    source.emplace<C::SoilFeederComponent>(plant);
    source.emplace<C::PlantHealthComponent>(plant);
    source.emplace<C::PollinationComponent>(plant);
    source.emplace<C::CropLifecycleComponent>(plant);
    auto snapshot = F::BuildPlantEntitySnapshot(source);
    for (auto& component : snapshot.entities.front().components) {
        if (component.type == "PlantGenome") {
            const auto complete = component.data["genes"];
            component.data["genes"] = nlohmann::json::array({0.25f});
            EXPECT_FALSE(F::ValidatePlantEntitySnapshot(snapshot));
            component.data["genes"] = complete;
            component.data["genes"][0] = 0.25f;
            component.data["genes"][1] = 0.0f;
        }
        if (component.type == "PlantGrowth") {
            component.data["stage"] = C::kPlantStageCount - 1u;
            component.data["quality"] = 100;
            component.data["species_id"] = std::numeric_limits<std::uint16_t>::max();
            component.data["growth_points"] = std::numeric_limits<std::uint32_t>::max();
            component.data["last_tick"] = Luminumbra::world::WorldClock::kTickLimit - 1;
        }
        if (component.type == "PlantHealth") {
            component.data["infection"] = C::kDiseaseUnitScale;
            component.data["resistance"] = C::kDiseaseUnitScale;
            component.data["state"] = C::kPlantDiseaseStateCount - 1u;
        }
        if (component.type == "Pollination") {
            component.data["next_genome"][0] = 0.0f;
            component.data["next_genome"][1] = 1.0f;
        }
    }
    entt::registry target;
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(target, snapshot));
    const auto restored = *target.view<C::PlantTag>().begin();
    EXPECT_EQ(target.get<C::PlantGrowthComponent>(restored).last_tick,
              Luminumbra::world::WorldClock::kTickLimit - 1);
    EXPECT_EQ(target.get<C::PlantGenomeComponent>(restored).genes[0], 0.25f);
    EXPECT_EQ(target.get<C::PlantGenomeComponent>(restored).genes[1], 0.0f);
    EXPECT_EQ(target.get<C::PlantGrowthComponent>(restored).stage, C::kPlantStageCount - 1u);
    EXPECT_EQ(target.get<C::PlantGrowthComponent>(restored).quality, 100);
    EXPECT_EQ(target.get<C::PlantHealthComponent>(restored).infection, C::kDiseaseUnitScale);
    EXPECT_EQ(target.get<C::PlantHealthComponent>(restored).resistance, C::kDiseaseUnitScale);
    EXPECT_EQ(target.get<C::PlantHealthComponent>(restored).state, C::kPlantDiseaseStateCount - 1u);
    EXPECT_EQ(target.get<C::PollinationComponent>(restored).next_genome.genes[0], 0.0f);
    EXPECT_EQ(target.get<C::PollinationComponent>(restored).next_genome.genes[1], 1.0f);
}

TEST(PlantPersistence, EmptyRosterIsEmptySnapshot) {
    entt::registry r;
    EXPECT_TRUE(F::BuildPlantEntitySnapshot(r).entities.empty());
}

TEST(PlantPersistence, RoundtripPreservesAllPlantState) {
    entt::registry a;
    // plant 0: minimal. plant 1: + soil + health. plant 2: + pollination + lifecycle.
    barePlant(a, 0.0f, static_cast<std::uint8_t>(C::PlantStage::Seed), 500);

    const auto p1 = barePlant(a, 1.0f, static_cast<std::uint8_t>(C::PlantStage::Mature), 12000);
    a.emplace<C::SoilFeederComponent>(p1, C::SoilFeederComponent{800, 4200});
    auto& h1 = a.emplace<C::PlantHealthComponent>(p1);
    h1.infection = 640;
    h1.resistance = 120;
    h1.state = static_cast<std::uint8_t>(C::PlantDiseaseState::Infected);
    h1.infected_ticks = 33;

    const auto p2 = barePlant(a, 2.0f, static_cast<std::uint8_t>(C::PlantStage::Fruiting), 18500);
    auto& pc2 = a.emplace<C::PollinationComponent>(p2);
    pc2.pollinated = true;
    pc2.last_pollen_tick = 900;
    pc2.crosses = 4;
    for (std::size_t i = 0; i < pc2.next_genome.genes.size(); ++i)
        pc2.next_genome.genes[i] = 0.05f * static_cast<float>(i + 1);
    auto& lc2 = a.emplace<C::CropLifecycleComponent>(p2);
    lc2.perennial = true;
    lc2.ripe_ticks = 77;
    lc2.lifespan_ticks = 1500;
    lc2.generations = 3;
    lc2.species_id = 2;

    // Build -> serialize -> load -> apply into a FRESH registry -> re-serialize must be byte-exact.
    std::string json, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(F::BuildPlantEntitySnapshot(a), json, error)) << error;
    E::EntityRegistrySnapshot loaded;
    ASSERT_TRUE(F::DecodePlantSnapshot(json, loaded, error)) << error;

    entt::registry b;
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(b, loaded));
    std::string restored;
    ASSERT_TRUE(
        F::EncodePlantSnapshot(F::BuildPlantEntitySnapshot(b, loaded.next_id), restored, error));
    EXPECT_EQ(restored, json);

    // Spot-check that reconstructed component values match (not just the serialized bytes).
    EXPECT_EQ(b.view<C::PlantTag>().size(), 3u);
    bool sawInfected = false, sawPerennial = false;
    for (auto e : b.view<C::PlantTag>()) {
        if (auto* h = b.try_get<C::PlantHealthComponent>(e); h && h->infection == 640) {
            sawInfected = true;
            EXPECT_EQ(h->infected_ticks, 33u);
        }
        if (auto* lc = b.try_get<C::CropLifecycleComponent>(e); lc && lc->perennial) {
            sawPerennial = true;
            EXPECT_EQ(lc->generations, 3u);
        }
    }
    EXPECT_TRUE(sawInfected) << "blighted plant's health survived the roundtrip";
    EXPECT_TRUE(sawPerennial) << "perennial lifecycle survived the roundtrip";
}

TEST(PlantPersistence, GenesSurviveFullPrecision) {
    entt::registry a;
    auto e = barePlant(a, 0.0f, 0, 0);
    auto& gn = a.get<C::PlantGenomeComponent>(e);
    gn.genes = {0.123456791f,
                0.987654328f,
                0.333333343f,
                0.0009765625f,
                0.5f,
                0.7071067691f,
                0.0f,
                0.999999940f};
    const auto saved = gn.genes;

    std::string json, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(F::BuildPlantEntitySnapshot(a), json, error)) << error;
    E::EntityRegistrySnapshot loaded;
    ASSERT_TRUE(F::DecodePlantSnapshot(json, loaded, error)) << error;
    entt::registry b;
    F::ApplyPlantEntitySnapshot(b, loaded);
    ASSERT_EQ(b.view<C::PlantTag>().size(), 1u);
    for (auto pe : b.view<C::PlantTag>())
        EXPECT_EQ(b.get<C::PlantGenomeComponent>(pe).genes, saved) << "genes survive bit-exact";
}

//  disk path: WorldSaveService writes/reads plant-entities.json byte-exact.
TEST(PlantPersistence, DiskSaveLoadByteExact) {
    namespace fs = std::filesystem;
    namespace SS = ::Luminumbra::Persistence;
    entt::registry a;
    barePlant(a, 0.0f, static_cast<std::uint8_t>(C::PlantStage::Seed), 500);
    const auto p1 = barePlant(a, 1.0f, static_cast<std::uint8_t>(C::PlantStage::Mature), 12000);
    a.emplace<C::SoilFeederComponent>(p1, C::SoilFeederComponent{800, 4200});
    const auto snap = F::BuildPlantEntitySnapshot(a);
    const std::string json = E::SerializeEntityRegistrySnapshotJson(snap);

    const fs::path dir = fs::temp_directory_path() / "lumin_plant_persist_disk";
    fs::remove_all(dir);
    std::vector<std::string> errs;
    ASSERT_TRUE(SS::WorldSaveService::save_plant_entities(snap, dir, &errs))
        << (errs.empty() ? "" : errs.front());
    E::EntityRegistrySnapshot loaded;
    ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(loaded, dir, &errs));
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), json) << "disk save->load byte-exact";
    fs::remove_all(dir);
}

TEST(PlantPersistence, EmptyRosterWritesTheConsumedCursor) {
    namespace fs = std::filesystem;
    namespace SS = ::Luminumbra::Persistence;
    const fs::path dir = fs::temp_directory_path() / "lumin_plant_persist_empty";
    fs::remove_all(dir);
    std::vector<std::string> errs;
    E::EntityRegistrySnapshot empty;
    empty.next_id = 83;
    ASSERT_TRUE(SS::WorldSaveService::save_plant_entities(empty, dir, &errs));
    EXPECT_TRUE(fs::exists(SS::WorldSaveService::plant_entities_path(dir)));
    E::EntityRegistrySnapshot loaded;
    ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(loaded, dir, &errs));
    EXPECT_TRUE(loaded.entities.empty());
    EXPECT_EQ(loaded.next_id, 83u);
    fs::remove_all(dir);
}

} // namespace

namespace {
class PlantSaveRecovery : public testing::Test {
private:
    std::filesystem::path m_directory;

protected:
    const std::filesystem::path& Directory() const {
        return m_directory;
    }
    void SetUp() override {
        m_directory = Luminumbra::TestSupport::CreateUniqueTempDirectory("plant_save_recovery_");
    }
    void TearDown() override {
        Luminumbra::Persistence::WorldSaveService::set_interrupt_before_region_replace_for_testing(
            false);
        std::error_code error;
        std::filesystem::remove_all(m_directory, error);
    }
};
} // namespace

TEST_F(PlantSaveRecovery, AbandonedStagingDoesNotBlockLoadsAndIsReclaimedOnEverySave) {
    namespace SS = ::Luminumbra::Persistence;
    namespace fs = std::filesystem;
    entt::registry plants;
    barePlant(plants, 1.0f, 0, 5);
    const auto snapshot = F::BuildPlantEntitySnapshot(plants);
    E::EntityRegistrySnapshot empty;
    empty.next_id = snapshot.next_id;
    const auto abandoned = Directory() / "plant-entities.json.tmp.abandoned";
    const auto unrelated = Directory() / "unrelated.tmp.abandoned";
    for (const bool existing_roster : {false, true}) {
        for (const bool empty_roster : {false, true}) {
            SCOPED_TRACE(existing_roster);
            SCOPED_TRACE(empty_roster);
            ASSERT_TRUE(SS::WorldSaveService::save_plant_entities(
                existing_roster ? snapshot : empty, Directory()));
            ASSERT_TRUE(SS::WorldSaveService::write_file_durably(abandoned, "{partial roster"));
            ASSERT_TRUE(SS::WorldSaveService::write_file_durably(unrelated, "keep"));
            E::EntityRegistrySnapshot loaded;
            ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(loaded, Directory()));
            EXPECT_EQ(loaded.entities.empty(), !existing_roster);
            Luminumbra::WorldStreamingState chunks;
            std::vector<std::string> errors;
            SS::WorldSaveService{}.load_world(chunks, Directory(), errors);
            EXPECT_TRUE(errors.empty());
            ASSERT_TRUE(SS::WorldSaveService::validate_save(Directory()));
            ASSERT_TRUE(SS::WorldSaveService::save_plant_entities(empty_roster ? empty : snapshot,
                                                                  Directory()));
            EXPECT_FALSE(fs::exists(abandoned));
            EXPECT_TRUE(fs::exists(unrelated));
            ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(loaded, Directory()));
            EXPECT_EQ(loaded.entities.empty(), empty_roster);
        }
    }
}

TEST_F(PlantSaveRecovery, InterruptedReplacementPreservesRosterAndRetryLeavesNoRegionDebris) {
    namespace SS = ::Luminumbra::Persistence;
    namespace fs = std::filesystem;
    entt::registry plants;
    const auto plant = barePlant(plants, 1.0f, 0, 5);
    const auto original = F::BuildPlantEntitySnapshot(plants);
    ASSERT_TRUE(SS::WorldSaveService::save_plant_entities(original, Directory()));
    plants.get<C::PlantGrowthComponent>(plant).growth_points = 42;
    const auto changed = F::BuildPlantEntitySnapshot(plants);
    SS::WorldSaveService::set_interrupt_before_region_replace_for_testing(true);
    const bool saved = SS::WorldSaveService::save_plant_entities(changed, Directory());
    SS::WorldSaveService::set_interrupt_before_region_replace_for_testing(false);
    EXPECT_FALSE(saved);
    E::EntityRegistrySnapshot loaded;
    ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(loaded, Directory()));
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded),
              E::SerializeEntityRegistrySnapshotJson(original));
    ASSERT_TRUE(SS::WorldSaveService::validate_save(Directory()));
    ASSERT_TRUE(SS::WorldSaveService::save_plant_entities(changed, Directory()));
    ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(loaded, Directory()));
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded),
              E::SerializeEntityRegistrySnapshotJson(changed));
    for (const auto& entry : fs::recursive_directory_iterator(Directory()))
        EXPECT_EQ(entry.path().filename().string().find(".tmp."), std::string::npos);
    const auto unknown = SS::WorldSaveService::region_directory(Directory()) / "unknown.tmp";
    ASSERT_TRUE(SS::WorldSaveService::write_file_durably(unknown, "unknown artifact"));
    EXPECT_FALSE(SS::WorldSaveService::validate_save(Directory()));
}

TEST_F(PlantSaveRecovery, MissingIsCleanButInvalidPathsAndPayloadsPreserveTheOutput) {
    namespace SS = ::Luminumbra::Persistence;
    namespace fs = std::filesystem;
    entt::registry plants;
    barePlant(plants, 1.0f, 0, 5);
    const auto original = F::BuildPlantEntitySnapshot(plants);
    const auto expected = E::SerializeEntityRegistrySnapshotJson(original);
    auto loaded = original;
    std::vector<std::string> errors;
    ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(loaded, Directory(), &errors));
    EXPECT_TRUE(loaded.entities.empty());
    EXPECT_TRUE(errors.empty());
    errors.clear();
    loaded = original;
    ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(
        loaded, Directory() / "absent" / "nested", &errors));
    EXPECT_TRUE(loaded.entities.empty());
    EXPECT_TRUE(errors.empty());
    loaded = original;
    EXPECT_FALSE(SS::WorldSaveService::load_plant_entities(
        loaded, Directory() / std::string(512, 'x'), &errors));
    EXPECT_FALSE(errors.empty());
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), expected);
    const auto obstruction = Directory() / "not-a-directory";
    ASSERT_TRUE(SS::WorldSaveService::write_file_durably(obstruction, "occupied"));
    errors.clear();
    EXPECT_FALSE(SS::WorldSaveService::load_plant_entities(loaded, obstruction, &errors));
    EXPECT_FALSE(errors.empty());
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), expected);
    const auto path = SS::WorldSaveService::plant_entities_path(Directory());
    fs::create_directories(path);
    errors.clear();
    EXPECT_FALSE(SS::WorldSaveService::load_plant_entities(loaded, Directory(), &errors));
    EXPECT_FALSE(errors.empty());
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), expected);
    fs::remove(path);
    for (const auto& bytes :
         {std::string{}, std::string("{"), expected.substr(0, expected.size() / 2)}) {
        SCOPED_TRACE(bytes);
        ASSERT_TRUE(SS::WorldSaveService::write_file_durably(path, bytes));
        errors.clear();
        EXPECT_FALSE(SS::WorldSaveService::load_plant_entities(loaded, Directory(), &errors));
        EXPECT_FALSE(errors.empty());
        EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), expected);
    }
}

#if !defined(_WIN32)
TEST_F(PlantSaveRecovery, SymlinksIncludingDeviceAndDanglingTargetsAreRefusedBeforeReading) {
    namespace SS = ::Luminumbra::Persistence;
    namespace fs = std::filesystem;
    entt::registry plants;
    barePlant(plants, 1.0f, 0, 5);
    const auto original = F::BuildPlantEntitySnapshot(plants);
    const auto expected = E::SerializeEntityRegistrySnapshotJson(original);
    const auto path = SS::WorldSaveService::plant_entities_path(Directory());
    fs::create_directories(path.parent_path());
    const auto valid_target = Directory() / "valid-roster.json";
    ASSERT_TRUE(SS::WorldSaveService::write_file_durably(valid_target, expected));
    for (const auto& target : {valid_target, Directory() / "absent", fs::path("/dev/zero")}) {
        SCOPED_TRACE(target);
        fs::create_symlink(target, path);
        auto loaded = original;
        std::vector<std::string> errors;
        ASSERT_FALSE(SS::WorldSaveService::load_plant_entities(loaded, Directory(), &errors));
        EXPECT_FALSE(errors.empty());
        EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), expected);
        Luminumbra::WorldStreamingState chunks;
        errors.clear();
        EXPECT_FALSE(SS::WorldSaveService{}.load_world(chunks, Directory(), errors));
        EXPECT_FALSE(errors.empty());
        EXPECT_TRUE(fs::is_symlink(path));
        fs::remove(path);
    }
}

TEST_F(PlantSaveRecovery, FifoWithValidPayloadIsRefusedBeforeOpeningAStream) {
    namespace SS = ::Luminumbra::Persistence;
    entt::registry plants;
    barePlant(plants, 1.0f, 0, 5);
    const auto original = F::BuildPlantEntitySnapshot(plants);
    const auto expected = E::SerializeEntityRegistrySnapshotJson(original);
    const auto path = SS::WorldSaveService::plant_entities_path(Directory());
    std::filesystem::create_directories(path.parent_path());
    ASSERT_EQ(::mkfifo(path.c_str(), 0600), 0);
    // Keep a nonblocking reader alive so a finite valid payload survives the
    // writer's close. Even the unsafe stream reader reaches EOF without hanging.
    const int keeper = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);
    ASSERT_GE(keeper, 0);
    struct CloseReader {
        int descriptor;
        ~CloseReader() {
            ::close(descriptor);
        }
    } close_reader{keeper};
    const int writer = ::open(path.c_str(), O_WRONLY | O_NONBLOCK);
    ASSERT_GE(writer, 0);
    const auto written = ::write(writer, expected.data(), expected.size());
    const int closed = ::close(writer);
    ASSERT_EQ(written, static_cast<ssize_t>(expected.size()));
    ASSERT_EQ(closed, 0);
    auto loaded = original;
    std::vector<std::string> errors;
    EXPECT_FALSE(SS::WorldSaveService::load_plant_entities(loaded, Directory(), &errors));
    EXPECT_FALSE(errors.empty());
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), expected);
    Luminumbra::WorldStreamingState chunks;
    errors.clear();
    EXPECT_FALSE(SS::WorldSaveService{}.load_world(chunks, Directory(), errors));
    EXPECT_FALSE(errors.empty());
}
#endif

TEST_F(PlantSaveRecovery, EmptyRosterPublicationCanRetryButCannotRewindIds) {
    namespace SS = ::Luminumbra::Persistence;
    entt::registry plants;
    barePlant(plants, 1.0f, 0, 5);
    auto snapshot = F::BuildPlantEntitySnapshot(plants);
    ASSERT_TRUE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    EXPECT_FALSE(SS::WorldSaveService::save_plant_entities({}, Directory()));
    snapshot.entities.clear();
    SS::WorldSaveService::set_interrupt_before_region_replace_for_testing(true);
    EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    SS::WorldSaveService::set_interrupt_before_region_replace_for_testing(false);
    E::EntityRegistrySnapshot retained;
    ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(retained, Directory()));
    EXPECT_EQ(retained.entities.size(), 1u);
    ASSERT_TRUE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    ASSERT_TRUE(SS::WorldSaveService::load_plant_entities(retained, Directory()));
    EXPECT_TRUE(retained.entities.empty());
    EXPECT_EQ(retained.next_id, snapshot.next_id);
}

TEST_F(PlantSaveRecovery, ComponentDepthBoundaryRefusesBeforeCopyingAndPreservesOutput) {
    namespace SS = Luminumbra::Persistence;
    E::EntityRegistrySnapshot snapshot;
    snapshot.entities.push_back(
        {.entity_id = 1, .name = "extension", .components = {{"Future", 0}}});
    auto& data = snapshot.entities.front().components.front().data;
    // Five envelope containers precede the component's value.
    for (std::size_t depth = 0; depth < SS::SavedInputLimits::kJsonNestingDepth - 5; ++depth)
        data = nlohmann::json::array({std::move(data)});
    // The byte guard still admits the boundary. An unknown component is
    // never a legal plant, even when it fits that budget.
    const auto accepted = E::SerializeEntityRegistrySnapshotJson(snapshot);
    EXPECT_TRUE(SS::AdmitPlantComponentBytes(accepted));
    EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    data = nlohmann::json::array({std::move(data)});
    const auto excessive = E::SerializeEntityRegistrySnapshotJson(snapshot);
    EXPECT_FALSE(SS::AdmitPlantComponentBytes(excessive));
    EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    EXPECT_FALSE(std::filesystem::exists(SS::WorldSaveService::plant_entities_path(Directory())));
}

TEST_F(PlantSaveRecovery, BinaryComponentDepthBoundaryMatchesTheEncodedJson) {
    namespace SS = Luminumbra::Persistence;
    E::EntityRegistrySnapshot snapshot;
    snapshot.entities.push_back({.entity_id = 1,
                                 .name = "extension",
                                 .components = {{"Future", nlohmann::json::binary({1})}}});
    auto& data = snapshot.entities.front().components.front().data;
    // Five envelope containers and two binary-encoding containers leave 57 arrays.
    for (std::size_t depth = 0; depth < SS::SavedInputLimits::kJsonNestingDepth - 7; ++depth)
        data = nlohmann::json::array({std::move(data)});
    // The byte guard still admits the boundary. An unknown component is
    // never a legal plant, even when it fits that budget.
    const auto accepted = E::SerializeEntityRegistrySnapshotJson(snapshot);
    EXPECT_TRUE(SS::AdmitPlantComponentBytes(accepted));
    EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    data = nlohmann::json::array({std::move(data)});
    const auto excessive = E::SerializeEntityRegistrySnapshotJson(snapshot);
    EXPECT_FALSE(SS::AdmitPlantComponentBytes(excessive));
    EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    EXPECT_FALSE(std::filesystem::exists(SS::WorldSaveService::plant_entities_path(Directory())));
}

TEST_F(PlantSaveRecovery, ComponentJsonAcceptsExactLimitAndRefusesOneMoreWithoutWriting) {
    namespace SS = Luminumbra::Persistence;
    E::EntityRegistrySnapshot snapshot;
    snapshot.entities.push_back(
        {.entity_id = 1,
         .name = "extension",
         .components = {
             {"Future", std::string(SS::SavedInputLimits::kPlantComponentBytes - 2, 'x')}}});
    // The byte guard still admits the boundary. An unknown component is
    // never a legal plant, even when it fits that budget.
    const auto accepted = E::SerializeEntityRegistrySnapshotJson(snapshot);
    EXPECT_TRUE(SS::AdmitPlantComponentBytes(accepted));
    EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    snapshot.entities.front().components.front().data =
        std::string(SS::SavedInputLimits::kPlantComponentBytes - 1, 'x');
    const auto excessive = E::SerializeEntityRegistrySnapshotJson(snapshot);
    EXPECT_FALSE(SS::AdmitPlantComponentBytes(excessive));
    EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    EXPECT_FALSE(std::filesystem::exists(SS::WorldSaveService::plant_entities_path(Directory())));
}

TEST_F(PlantSaveRecovery, ComponentAggregateAcceptsExactLimitAndRefusesOneMoreByte) {
    namespace SS = Luminumbra::Persistence;
    E::EntityRegistrySnapshot snapshot;
    E::EntitySnapshotRecord entity{.entity_id = 1, .name = "extension", .components = {}};
    const auto count = SS::SavedInputLimits::kPlantComponentAggregateBytes /
                       SS::SavedInputLimits::kPlantComponentBytes;
    for (std::size_t index = 0; index < count; ++index)
        entity.components.push_back(
            {"Future" + std::to_string(index),
             std::string(SS::SavedInputLimits::kPlantComponentBytes - 2, 'x')});
    snapshot.entities.push_back(std::move(entity));
    auto bytes = E::SerializeEntityRegistrySnapshotJson(snapshot);
    EXPECT_TRUE(SS::AdmitPlantComponentBytes(bytes));
    const auto path = SS::WorldSaveService::plant_entities_path(Directory());
    ASSERT_TRUE(SS::WorldSaveService::write_file_durably(path, bytes));
    // No second large roster copy is needed to test writer refusal on aggregate+1.
    snapshot.entities.front().components.push_back({"Last", 0});
    EXPECT_FALSE(SS::WorldSaveService::save_plant_entities(snapshot, Directory()));
    {
        std::ifstream unchanged(path, std::ios::binary);
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(unchanged), {}), bytes);
    }
    const auto components_end = bytes.find("            ]");
    ASSERT_NE(components_end, std::string::npos);
    bytes.insert(components_end, ",{\"data\":0,\"type\":\"Last\"}");
    const auto count_text = "\"component_count\": " + std::to_string(count);
    const auto count_position = bytes.find(count_text);
    ASSERT_NE(count_position, std::string::npos);
    bytes.replace(
        count_position, count_text.size(), "\"component_count\": " + std::to_string(count + 1));
    EXPECT_FALSE(SS::AdmitPlantComponentBytes(bytes));
    ASSERT_TRUE(SS::WorldSaveService::write_file_durably(path, bytes));
    E::EntityRegistrySnapshot loaded;
    EXPECT_FALSE(SS::WorldSaveService::load_plant_entities(loaded, Directory()));
    EXPECT_TRUE(loaded.entities.empty());
}

TEST_F(PlantSaveRecovery, PlantFileAcceptsExact256MiBAndRefusesOneMoreBeforeParsing) {
    namespace SS = Luminumbra::Persistence;
    E::EntityRegistrySnapshot snapshot;
    snapshot.next_id = 19;
    std::string bytes, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(snapshot, bytes, error));
    bytes.resize(SS::SavedInputLimits::kPlantFileBytes, ' ');
    E::EntityRegistrySnapshot loaded;
    ASSERT_TRUE(F::DecodePlantSnapshot(bytes, loaded, error)) << error;
    EXPECT_EQ(loaded.next_id, 19u);
    bytes += ' ';
    EXPECT_FALSE(F::DecodePlantSnapshot(bytes, loaded, error));
    EXPECT_EQ(loaded.next_id, 19u);
    const auto path = SS::WorldSaveService::plant_entities_path(Directory());
    ASSERT_TRUE(SS::WorldSaveService::write_file_durably(path, bytes));
    EXPECT_FALSE(SS::WorldSaveService::load_plant_entities(loaded, Directory()));
    EXPECT_EQ(loaded.next_id, 19u);
}

TEST_F(PlantSaveRecovery, PreparedPlantWriteOwnsBytesAndFailedReprepareCannotPublish) {
    namespace SS = ::Luminumbra::Persistence;
    entt::registry plants;
    barePlant(plants, 1.0f, 0, 5);
    auto snapshot = F::BuildPlantEntitySnapshot(plants);
    std::string expected;
    ASSERT_TRUE(SS::WorldSaveService::prepare_plant_entities(snapshot, expected));
    const auto path = SS::WorldSaveService::plant_entities_path(Directory());
    const auto read = [&path]() {
        std::ifstream input(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    SS::WorldSaveService::PreparedPlantWrite prepared;
    EXPECT_FALSE(prepared.publish(Directory()));
    EXPECT_FALSE(std::filesystem::exists(path));
    ASSERT_TRUE(prepared.prepare(snapshot));
    snapshot.entities.front().name = "changed after preparation";
    ASSERT_TRUE(prepared.publish(Directory()));
    EXPECT_EQ(read(), expected);
    snapshot.entities.front().components.front().data =
        std::string(SS::SavedInputLimits::kPlantComponentBytes, 'x');
    EXPECT_FALSE(prepared.prepare(snapshot));
    EXPECT_FALSE(prepared.publish(Directory()));
    EXPECT_EQ(read(), expected);
    snapshot.entities.clear();
    ASSERT_TRUE(prepared.prepare(snapshot));
    ASSERT_TRUE(prepared.publish(Directory()));
    EXPECT_TRUE(std::filesystem::exists(path));
    ASSERT_TRUE(prepared.publish(Directory()));
}

namespace {
E::EntityRegistrySnapshot IdentityPlants() {
    entt::registry plants;
    const auto first = barePlant(plants, 1.0f, 3, 500);
    const auto second = barePlant(plants, 2.0f, 4, 600);
    plants.emplace<C::PlantRegionComponent>(first, C::PlantRegionComponent{17, 0, -1, 600});
    plants.emplace<C::PlantRegionComponent>(second, C::PlantRegionComponent{18, 0, -1, 700});
    plants.emplace<C::CombustibleComponent>(first, C::CombustibleComponent{900, 300, 1, 41, 2.5f});
    plants.emplace<C::MortalComponent>(first, C::MortalComponent{42, 9000, 0});
    plants.emplace<C::GrazeableComponent>(first, C::GrazeableComponent{0.25f, 21});
    plants.emplace<C::WaterSourceComponent>(first, C::WaterSourceComponent{123});
    plants.emplace<C::FlowingWaterSourceComponent>(first, 0.5f);
    plants.emplace<C::DecayComponent>(first);
    plants.emplace<C::FieldEmitterComponent>(first, 1, 15u, 2);
    plants.emplace<C::IgnitionSourceComponent>(first, C::IgnitionSourceComponent{4.0f, 0.5f});
    plants.emplace<C::SoilFeederComponent>(first);
    plants.emplace<C::PlantHealthComponent>(first);
    plants.emplace<C::CropLifecycleComponent>(first);
    plants.emplace<C::PollinationComponent>(first);
    plants.emplace<C::PollinationTag>(second);
    plants.get<C::SimulationIdentityComponent>(first).id = 17;
    plants.get<C::SimulationIdentityComponent>(second).id = 18;
    return F::BuildPlantEntitySnapshot(plants, 19);
}

nlohmann::json& IdentityData(E::EntityRegistrySnapshot& snapshot, std::string_view type) {
    auto& components = snapshot.entities.front().components;
    const auto found = std::find_if(
        components.begin(), components.end(), [&](const auto& c) { return c.type == type; });
    return found->data;
}

void ExpectIdentityRefused(const E::EntityRegistrySnapshot& snapshot) {
    EXPECT_FALSE(F::ValidatePlantEntitySnapshot(snapshot));
    entt::registry target;
    const auto existing = barePlant(target, 3.0f, 3, 100);
    const auto before = E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(target));
    EXPECT_FALSE(F::ApplyPlantEntitySnapshot(target, snapshot));
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(target)), before);
    EXPECT_EQ(entt::to_integral(target.create()), entt::to_integral(existing) + 1u);
    std::string bytes = "unchanged";
    std::vector<std::string> errors;
    EXPECT_FALSE(Luminumbra::Persistence::WorldSaveService::prepare_plant_entities(
        snapshot, bytes, &errors));
    EXPECT_EQ(bytes, "unchanged");
    EXPECT_FALSE(errors.empty());
}

void ExpectEnabledFieldRefused(const E::EntityRegistrySnapshot& original,
                               std::size_t component_index,
                               const std::string& key,
                               bool missing) {
    auto changed = original;
    auto& data = changed.entities.front().components[component_index].data;
    if (missing)
        data.erase(key);
    else
        data[key] = "invalid";
    ExpectIdentityRefused(changed);
}

void CheckIdentityRoundtrip() {
    const auto original = IdentityPlants();
    ASSERT_TRUE(F::ValidatePlantEntitySnapshot(original));
    std::string bytes, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(original, bytes, error));
    E::EntityRegistrySnapshot loaded;
    ASSERT_TRUE(F::DecodePlantSnapshot(bytes, loaded, error));
    EXPECT_TRUE(loaded.persistent_identity);
    entt::registry target;
    static_cast<void>(target.create()); // Runtime entity handles need not equal persistent IDs.
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(target, loaded));
    std::string projected;
    ASSERT_TRUE(F::EncodePlantSnapshot(
        F::BuildPlantEntitySnapshot(target, loaded.next_id), projected, error))
        << error;
    EXPECT_EQ(projected, bytes);
    for (const auto entity : target.view<C::PlantRegionComponent>()) {
        const auto& owner = target.get<C::PlantRegionComponent>(entity);
        EXPECT_NE(owner.persistent_id, entt::to_integral(entity));
        if (owner.persistent_id == 17) {
            EXPECT_TRUE(target.all_of<C::PollinationComponent>(entity));
            EXPECT_FALSE(target.all_of<C::PollinationTag>(entity));
            EXPECT_TRUE((target.all_of<C::CombustibleComponent,
                                       C::MortalComponent,
                                       C::GrazeableComponent,
                                       C::WaterSourceComponent,
                                       C::IgnitionSourceComponent>(entity)));
        } else {
            EXPECT_TRUE(target.all_of<C::PollinationTag>(entity));
            EXPECT_FALSE(target.all_of<C::PollinationComponent>(entity));
        }
    }
    // Only outgoing plants may yield their IDs during replacement.
    ASSERT_EQ(target.view<C::PlantTag>().size(), loaded.entities.size());
    const auto resident = *target.view<C::PlantTag>().begin();
    target.remove<C::PlantTag>(resident);
    EXPECT_FALSE(F::ApplyPlantEntitySnapshot(target, loaded));
    ASSERT_TRUE(target.valid(resident));
    target.emplace<C::PlantTag>(resident);
    EXPECT_TRUE(F::EncodePlantSnapshot(
        F::BuildPlantEntitySnapshot(target, loaded.next_id), projected, error));
    EXPECT_EQ(projected, bytes);
}

void CheckIdentityStructureRefusals() {
    const auto original = IdentityPlants();
    for (const auto id : {std::uint64_t{0},
                          std::uint64_t{1} << 63,
                          std::numeric_limits<std::uint64_t>::max(),
                          std::uint64_t{18}}) {
        auto changed = original;
        changed.entities.front().entity_id = id;
        ExpectIdentityRefused(changed);
    }
    for (std::size_t index = 0; index < original.entities.front().components.size(); ++index) {
        auto changed = original;
        changed.entities.front().components.push_back(changed.entities.front().components[index]);
        ExpectIdentityRefused(changed);
        changed = original;
        changed.entities.front().components[index].data["unknown"] = 0;
        ExpectIdentityRefused(changed);
        const auto& component = original.entities.front().components[index];
        for (auto field = component.data.begin(); field != component.data.end(); ++field) {
            ExpectEnabledFieldRefused(original, index, field.key(), false);
            ExpectEnabledFieldRefused(original, index, field.key(), true);
        }
    }
    for (const auto* type : {"Transform", "PlantGrowth", "PlantGenome"}) {
        auto changed = original;
        std::erase_if(changed.entities.front().components,
                      [&](const auto& c) { return c.type == type; });
        ExpectIdentityRefused(changed);
    }
    auto changed = original;
    changed.entities.back().components.push_back({"Future", nlohmann::json::object()});
    ExpectIdentityRefused(changed);
    changed = original;
    changed.next_id = 18;
    ExpectIdentityRefused(changed);
    changed = original;
    changed.entities.back().name = "extension";
    ExpectIdentityRefused(changed);
    changed = original;
    auto& marker_components = changed.entities.back().components;
    const auto marker = std::find_if(marker_components.begin(),
                                     marker_components.end(),
                                     [](const auto& c) { return c.type == "PollinationTag"; });
    marker->data = {{"invalid", true}};
    ExpectIdentityRefused(changed);
}

void CheckIdentityRanges() {
    const auto original = IdentityPlants();
    struct InvalidField {
        const char* type;
        const char* field;
        nlohmann::json value;
    };
    const InvalidField cases[] = {
        {"PlantRegion", "owner_x", -32769},
        {"PlantRegion", "owner_z", 32768u},
        {"PlantRegion", "owner_x", 1e38},
        {"PlantRegion", "owner_z", 0},
        {"PlantRegion", "region_stamp", -1},
        {"PlantRegion", "region_stamp", 99u},
        {"PlantGrowth", "planted_tick", 601u},
        {"Transform", "x", 16777216.0},
        {"Transform", "x", 0.1},
        {"Transform", "x", 1},
        {"Combustible", "fuel_milli", 1001},
        {"Combustible", "moisture_milli", 1001},
        {"Combustible", "burn_state", 3},
        {"Combustible", "burn_ticks_remaining", 1e38},
        {"Combustible", "ignition_radius", -1},
        {"Mortal", "dead", 2},
        {"Mortal", "age_ticks", -1},
        {"Grazeable", "biomass", 1.01},
        {"Grazeable", "biomass", 0.1},
        {"Grazeable", "last_grazed_tick", 1e38},
        {"WaterSource", "output", 65536},
        {"FlowingWaterSource", "flow_rate", -1.0f},
        {"Decay", "decay_ticks", 901u},
        {"Decay", "fully_decomposed", 1u},
        {"FieldEmitter", "rate_raw_per_tick", -1},
        {"FieldEmitter", "radius_cells", 32},
        {"FieldEmitter", "channel", -1},
        {"IgnitionSource", "radius", 1e38},
        {"IgnitionSource", "intensity", -1},
        {"PlantGenome", "genes", nlohmann::json::array({0.5})},
        {"PlantGenome", "genes", std::vector<double>(C::kPlantGeneCount, 0.1)},
        {"Pollination", "next_genome", nlohmann::json::array({0.5})}};
    for (const auto& invalid : cases) {
        SCOPED_TRACE(std::string(invalid.type) + "." + invalid.field);
        auto changed = original;
        IdentityData(changed, invalid.type)[invalid.field] = invalid.value;
        ExpectIdentityRefused(changed);
    }
}

void CheckIdentityParserRefusals() {
    const auto original = IdentityPlants();
    const auto before = E::SerializeEntityRegistrySnapshotJson(original);
    auto encoded = nlohmann::json::parse(before);
    for (const auto& invalid : std::vector<nlohmann::json>{-1, 1.5, 1e38, "17", nullptr, true}) {
        encoded["entities"][0]["entity_id"] = invalid;
        auto loaded = original;
        std::vector<std::string> errors;
        EXPECT_FALSE(E::LoadEntityRegistrySnapshotJson(encoded.dump(), loaded, errors));
        EXPECT_FALSE(errors.empty());
        EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), before);
    }
    encoded = nlohmann::json::parse(before);
    encoded["identity_mode"] = "unknown";
    auto loaded = original;
    std::vector<std::string> errors;
    EXPECT_FALSE(E::LoadEntityRegistrySnapshotJson(encoded.dump(), loaded, errors));
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), before);
}

void CheckRequiredIdentity() {
    entt::registry plants;
    const auto entity = barePlant(plants, 1.0f, 3, 500);
    E::EntityRegistrySnapshot loaded;
    std::string error;
    ASSERT_TRUE(F::BuildPlantEntitySnapshot(plants, loaded, error));
    const auto before = E::SerializeEntityRegistrySnapshotJson(loaded);
    plants.emplace<C::PlantRegionComponent>(entity, C::PlantRegionComponent{17, 0, -1, 600});
    EXPECT_FALSE(F::BuildPlantEntitySnapshot(plants, loaded, error));
    EXPECT_FALSE(error.empty());
    plants.remove<C::PlantRegionComponent>(entity);
    plants.remove<C::SimulationIdentityComponent>(entity);
    EXPECT_FALSE(F::BuildPlantEntitySnapshot(plants, loaded, error));
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), before);
}

void CheckIdentityBoundaryAndEmptyRoster() {
    auto snapshot = IdentityPlants();
    snapshot.next_id = Luminumbra::world::ActiveRegionLedger::kPersistentIdLimit;
    snapshot.entities.front().entity_id =
        Luminumbra::world::ActiveRegionLedger::kPersistentIdLimit - 1;
    ASSERT_TRUE(F::ValidatePlantEntitySnapshot(snapshot));
    entt::registry target;
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(target, snapshot));
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(
                  F::BuildPlantEntitySnapshot(target, snapshot.next_id)),
              E::SerializeEntityRegistrySnapshotJson(snapshot));
    entt::registry empty;
    std::string error;
    ASSERT_TRUE(F::BuildPlantEntitySnapshot(empty, snapshot, error));
    EXPECT_TRUE(snapshot.persistent_identity);
    EXPECT_TRUE(snapshot.entities.empty());
    EXPECT_TRUE(F::ApplyPlantEntitySnapshot(target, snapshot));
}
} // namespace

TEST(PlantPersistence, PersistentIdentityAndEnabledComponentsRoundTrip) {
    CheckIdentityRoundtrip();
    CheckIdentityBoundaryAndEmptyRoster();
}
TEST(PlantPersistence, PersistentIdentityRefusalsAreAtomic) {
    CheckIdentityStructureRefusals();
    CheckIdentityRanges();
    CheckIdentityParserRefusals();
}
TEST(PlantPersistence, IgnitionIntensityIsUnitBoundedWithoutRegionalOwnership) {
    for (const float intensity :
         {0.0f, 1.0f, 1.5f, -0.5f, std::numeric_limits<float>::quiet_NaN()}) {
        auto snapshot = IdentityPlants();
        IdentityData(snapshot, "IgnitionSource")["intensity"] = intensity;
        EXPECT_EQ(F::ValidatePlantEntitySnapshot(snapshot), intensity >= 0.0f && intensity <= 1.0f);
        for (auto& record : snapshot.entities) {
            std::erase_if(record.components, [](const auto& c) { return c.type == "PlantRegion"; });
        }
        EXPECT_EQ(F::ValidatePlantEntitySnapshot(snapshot), intensity >= 0.0f && intensity <= 1.0f);
    }
}
TEST(PlantPersistence, GameplayProjectionRequiresConsistentSimulationIdentity) {
    CheckRequiredIdentity();
}

TEST(PlantPersistence, MixedRegionalOwnershipHasOneCanonicalEncoding) {
    auto original = IdentityPlants();
    std::erase_if(original.entities.back().components,
                  [](const auto& component) { return component.type == "PlantRegion"; });
    std::string bytes, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(original, bytes, error));
    std::reverse(original.entities.begin(), original.entities.end());
    std::reverse(original.entities.back().components.begin(),
                 original.entities.back().components.end());
    std::string reordered;
    ASSERT_TRUE(F::EncodePlantSnapshot(original, reordered, error));
    EXPECT_EQ(bytes, reordered);
    E::EntityRegistrySnapshot loaded;
    ASSERT_TRUE(F::DecodePlantSnapshot(bytes, loaded, error));
    entt::registry plants;
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(plants, loaded));
    EXPECT_EQ(plants.view<C::PlantRegionComponent>().size(), 1u);
    EXPECT_EQ(plants.view<C::SimulationIdentityComponent>().size(), 2u);
}

namespace {
void ExpectSnapshotRecordsEqual(const E::EntityRegistrySnapshot& actual,
                                const E::EntityRegistrySnapshot& expected) {
    EXPECT_EQ(actual.persistent_identity, expected.persistent_identity);
    ASSERT_EQ(actual.entities.size(), expected.entities.size());
    for (std::size_t i = 0; i < expected.entities.size(); ++i) {
        const auto& actual_entity = actual.entities[i];
        const auto& expected_entity = expected.entities[i];
        EXPECT_EQ(actual_entity.entity_id, expected_entity.entity_id);
        EXPECT_EQ(actual_entity.name, expected_entity.name);
        ASSERT_EQ(actual_entity.components.size(), expected_entity.components.size());
        for (std::size_t j = 0; j < expected_entity.components.size(); ++j) {
            EXPECT_EQ(actual_entity.components[j].type, expected_entity.components[j].type);
            EXPECT_EQ(actual_entity.components[j].data, expected_entity.components[j].data);
        }
    }
}

void ExpectSnapshotNumberRefused(const nlohmann::json& original,
                                 const std::string& token,
                                 std::string_view field,
                                 std::string_view expected_error) {
    auto encoded = original;
    if (field == "entity_id")
        encoded["entities"].back()[field] = "invalid_number";
    else
        encoded[field] = "invalid_number";
    auto bytes = encoded.dump();
    constexpr std::string_view marker = "\"invalid_number\"";
    const auto position = bytes.find(marker);
    ASSERT_NE(position, std::string::npos);
    bytes.replace(position, marker.size(), token);
    for (const bool sort_entities : {false, true}) {
        auto retained = IdentityPlants();
        auto loaded = retained;
        std::vector<std::string> errors;
        EXPECT_FALSE(E::LoadEntityRegistrySnapshotJson(bytes, loaded, errors, sort_entities));
        ASSERT_EQ(errors.size(), 1u);
        EXPECT_EQ(errors.front(), expected_error);
        ExpectSnapshotRecordsEqual(loaded, retained);
    }
}

void CheckSnapshotIdRefusal(const std::string& token) {
    for (const bool persistent_identity : {false, true}) {
        auto snapshot = IdentityPlants();
        snapshot.persistent_identity = persistent_identity;
        const auto encoded =
            nlohmann::json::parse(E::SerializeEntityRegistrySnapshotJson(snapshot));
        ExpectSnapshotNumberRefused(
            encoded, token, "entity_id", "entity ID must be an unsigned integer");
    }
}
} // namespace

TEST(PlantPersistence, SnapshotParserRefusesNegativeEntityIdsAtomically) {
    CheckSnapshotIdRefusal("-1");
    CheckSnapshotIdRefusal("-0");
}

TEST(PlantPersistence, SnapshotParserRefusesFractionalEntityIdsAtomically) {
    CheckSnapshotIdRefusal("1.5");
}

TEST(PlantPersistence, SnapshotParserRefusesExponentEntityIdsAtomically) {
    CheckSnapshotIdRefusal("1e30");
    CheckSnapshotIdRefusal("1e0");
}

TEST(PlantPersistence, SnapshotParserRefusesOutOfRangeEntityIdsAtomically) {
    CheckSnapshotIdRefusal("18446744073709551616");
}

TEST(PlantPersistence, SnapshotParserRefusesNonNumericEntityIdsAtomically) {
    for (const auto* token : {"null", "true", "\"17\"", "[]", "{}"}) {
        SCOPED_TRACE(token);
        CheckSnapshotIdRefusal(token);
    }
}

TEST(PlantPersistence, SnapshotParserRequiresUnsignedCountsAtomically) {
    for (const bool persistent_identity : {false, true}) {
        const E::EntityRegistrySnapshot empty{.entities = {},
                                              .persistent_identity = persistent_identity};
        const auto encoded = nlohmann::json::parse(E::SerializeEntityRegistrySnapshotJson(empty));
        for (const auto* field : {"entity_count", "component_count"}) {
            SCOPED_TRACE(field);
            for (const auto* token : {"-1",
                                      "-0",
                                      "0.5",
                                      "0e0",
                                      "1e30",
                                      "18446744073709551616",
                                      "null",
                                      "true",
                                      "\"0\"",
                                      "[]",
                                      "{}"}) {
                SCOPED_TRACE(token);
                ExpectSnapshotNumberRefused(
                    encoded, token, field, std::string(field) + " must be an unsigned integer");
            }
            ExpectSnapshotNumberRefused(
                encoded,
                "18446744073709551615",
                field,
                std::string("loaded ") +
                    (std::string_view(field) == "entity_count" ? "entity" : "component") +
                    " count does not match " + field);
        }
    }
}

TEST(PlantPersistence, SnapshotParserPreservesLegacyAndSharedAllocatorRecordsAndBytes) {
    entt::registry plants;
    barePlant(plants, 1.0f, 0, 5);
    barePlant(plants, 2.0f, 1, 10);
    auto generic = F::BuildPlantEntitySnapshot(plants);
    generic.persistent_identity = false;
    for (auto snapshot : {generic, IdentityPlants()}) {
        for (const bool empty : {false, true}) {
            if (empty)
                snapshot.entities.clear();
            const auto bytes = E::SerializeEntityRegistrySnapshotJson(snapshot);
            for (const bool sort_entities : {false, true}) {
                E::EntityRegistrySnapshot loaded;
                std::vector<std::string> errors;
                ASSERT_TRUE(
                    E::LoadEntityRegistrySnapshotJson(bytes, loaded, errors, sort_entities));
                EXPECT_TRUE(errors.empty());
                auto expected = snapshot;
                E::SortEntityRegistrySnapshot(expected);
                ExpectSnapshotRecordsEqual(loaded, expected);
                EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), bytes);
            }
        }
    }
}

TEST(PlantPersistence, SnapshotParserPreservesFullUnsignedIdRange) {
    for (const bool persistent_identity : {false, true}) {
        E::EntityRegistrySnapshot snapshot;
        snapshot.persistent_identity = persistent_identity;
        for (const auto id : {std::uint64_t{0},
                              std::uint64_t{1} << 32,
                              std::numeric_limits<std::uint64_t>::max()}) {
            snapshot.entities.push_back({.entity_id = id, .name = "extension", .components = {}});
        }
        const auto bytes = E::SerializeEntityRegistrySnapshotJson(snapshot);
        E::EntityRegistrySnapshot loaded;
        std::vector<std::string> errors;
        ASSERT_TRUE(E::LoadEntityRegistrySnapshotJson(bytes, loaded, errors));
        EXPECT_TRUE(errors.empty());
        ExpectSnapshotRecordsEqual(loaded, snapshot);
        EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(loaded), bytes);
    }
}

TEST(PlantPersistence, PhysicalAndIrrigationSourcesBothRoundTrip) {
    entt::registry original;
    const auto entity = barePlant(original, 0, 0, 0);
    const auto legacy =
        E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(original));
    original.emplace<C::WaterSourceComponent>(entity).output = 65535;
    original.emplace<C::FlowingWaterSourceComponent>(entity).flow_rate = .375f;
    EXPECT_NE(E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(original)),
              legacy);
    Luminumbra::world::ActiveRegionLedger ledger;
    ledger.mark_edited({0, 0}, Luminumbra::world::WorldClock{});
    std::uint64_t id = 0;
    ASSERT_TRUE(ledger.allocate_persistent_id(id));
    original.emplace<C::PlantRegionComponent>(entity).persistent_id = id;
    original.get<C::PlantGrowthComponent>(entity).last_tick = 0;
    original.get<C::PlantGrowthComponent>(entity).planted_tick = 0;
    auto snapshot = F::BuildPlantEntitySnapshot(original);
    std::string error;
    ASSERT_TRUE(F::ValidatePlantEntitySnapshot(snapshot, ledger, {}, error)) << error;
    const auto bytes = E::SerializeEntityRegistrySnapshotJson(snapshot);
    original.get<C::FlowingWaterSourceComponent>(entity).flow_rate = .75f;
    EXPECT_NE(E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(original)), bytes);
    E::EntityRegistrySnapshot loaded;
    std::string payload;
    ASSERT_TRUE(F::EncodePlantSnapshot(snapshot, payload, error));
    ASSERT_TRUE(F::DecodePlantSnapshot(payload, loaded, error));
    entt::registry restored;
    F::ApplyPlantEntitySnapshot(restored, loaded);
    EXPECT_EQ(E::SerializeEntityRegistrySnapshotJson(
                  F::BuildPlantEntitySnapshot(restored, loaded.next_id)),
              bytes);
    for (const auto plant : restored.view<C::PlantTag>()) {
        EXPECT_EQ(restored.get<C::WaterSourceComponent>(plant).output, 65535);
        EXPECT_EQ(restored.get<C::FlowingWaterSourceComponent>(plant).flow_rate, .375f);
    }
    for (const std::uint64_t bits : {0x3ec00000ull, 0x7fc00000ull, 0xbf800000ull, 0x100000000ull}) {
        auto extended = snapshot;
        extended.entities.front().components.push_back(
            {"WaterFlowSource", {{"flow_rate_bits", bits}}});
        EXPECT_FALSE(F::ValidatePlantEntitySnapshot(extended, ledger, {}, error));
    }
}
