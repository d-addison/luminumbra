#include "../support/ActiveRegionAcceptanceWorld.h"
#include "app/ProcgenPalettes.h"
#include "app/WorldContentKit.h"
#include "foliage_rebuild_fixture.h"
#include "luminumbra_common/ai/WildlifeFoliageSystem.h"
#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/IrrigationComponents.h"
#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/components/SoilComponents.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "luminumbra_common/persistence/PlantPersistence.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/PlantGrowthSystem.h"
#include "rendering/Mesh.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
const auto palette = root / "data/common/foliage/scatter_set.json";
namespace E = Luminumbra::Ecs;
namespace C = Luminumbra::Components;
namespace F = luminumbra::foliage;
using Luminumbra::Client::App::ProcgenPlantState;
using Luminumbra::Client::App::RebakeAllPlants;
using Luminumbra::Rendering::PlantProcgenPass;

entt::entity Plant(entt::registry& registry) {
    const auto plant = registry.create();
    registry.emplace<C::PlantTag>(plant);
    registry.emplace<C::TransformComponent>(plant).position = {0, 0, 0};
    registry.emplace<C::PlantGenomeComponent>(plant).genes.fill(0.5f);
    auto& growth = registry.emplace<C::PlantGrowthComponent>(plant);
    growth.species_id = F::SpeciesId16("annual");
    growth.stage = static_cast<std::uint8_t>(C::PlantStage::Mature);
    registry.emplace<C::GrazeableComponent>(plant);
    return plant;
}

class PlantVisualTest : public FoliageTest::FoliageRebuildTest {
protected:
    entt::registry registry;
    PlantProcgenPass pass;
    ProcgenPlantState state;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(FoliageRebuildTest::SetUp());
        ASSERT_TRUE(state.live.load(palette));
        pass.init_shader(root);
        pass.init_buffers();
        ASSERT_TRUE(pass.has_buffers());
    }
    void TearDown() override {
        pass.destroy_buffers();
        pass.reset_shader();
        FoliageRebuildTest::TearDown();
    }

    std::size_t Bake() {
        return RebakeAllPlants(state, &pass, registry, state.sunDir, state.season);
    }

    // The trace keeps the growth stage and topology fixed. Inspect the actual
    // world-space vertices so a cache-key change alone cannot satisfy it.
    std::vector<PlantProcgenPass::Vertex> Vertices() const {
        auto mesh = pass.read_vertex_store();
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return mesh;
    }
    float Height() const {
        float height = 0;
        for (const auto& vertex : Vertices())
            height = std::max(height, vertex.pos.y);
        return height;
    }
};

using Trace = std::array<float, 5>;

bool FollowsGrazeAndRest(const Trace& height) {
    return height[0] > height[1] && height[1] > height[2] && height[2] > 0 &&
           height[1] == height[3] && height[0] == height[4];
}

TEST_F(PlantVisualTest, GrazeAndRestChangeTheUploadedSilhouette) {
    const auto plant = Plant(registry);
    const auto grazer = registry.create();
    registry.emplace<C::CreatureComponent>(grazer).is_predator = false;
    auto& position = registry.emplace<C::TransformComponent>(grazer).position;
    position = {1, 0, 0};
    Trace heights{}, frozen{};
    std::uint64_t tick = 0;
    std::size_t sample = 0;
    for (const auto end : {0u, 10u, 22u, 72u, 124u}) {
        if (tick == 22)
            position.x = 20;
        while (tick < end)
            luminumbra::ai::RunWildlifeFoliageOnTick(registry, ++tick);
        pass.begin_plant_frame();
        state.live.enabled = false;
        ASSERT_EQ(Bake(), 1u);
        frozen[sample] = Height();
        state.live.enabled = true;
        ASSERT_EQ(Bake(), 1u);
        ASSERT_TRUE(pass.enabled());
        heights[sample++] = Height();
        if (end == 22) {
            EXPECT_EQ(registry.get<C::GrazeableComponent>(plant).biomass, 0);
        }
    }
    EXPECT_EQ(registry.get<C::GrazeableComponent>(plant).biomass, 1);
    EXPECT_EQ(std::count(frozen.begin(), frozen.end(), frozen.front()), 5);
    EXPECT_FALSE(FollowsGrazeAndRest(frozen));
    EXPECT_TRUE(FollowsGrazeAndRest(heights))
        << "graze/rest heights " << testing::PrintToString(heights);
}

TEST_F(PlantVisualTest, ABurntPlantIsUploadedCharred) {
    const auto plant = Plant(registry);
    const auto brightness = [&] {
        pass.begin_plant_frame();
        EXPECT_EQ(Bake(), 1u);
        float sum = 0;
        const auto vertices = Vertices();
        for (const auto& vertex : vertices)
            sum += vertex.color.r + vertex.color.g + vertex.color.b;
        return sum / static_cast<float>(std::max<std::size_t>(vertices.size(), 1));
    };
    const float living = brightness();
    auto& fuel = registry.emplace<C::CombustibleComponent>(plant);
    EXPECT_EQ(brightness(), living) << "Fuel alone changes nothing";
    fuel.set_state(C::BurnState::Burnt);
    EXPECT_LT(brightness(), 0.5f * living);
    registry.remove<C::CombustibleComponent>(plant);
    EXPECT_EQ(brightness(), living);
}

TEST_F(PlantVisualTest, RestAfterDepletionMatchesTheUninterruptedUpload) {
    const auto plant = Plant(registry);
    registry.emplace<C::SimulationIdentityComponent>(plant, std::uint64_t{17});
    registry.emplace<C::PlantRegionComponent>(plant, C::PlantRegionComponent{17, 0, 0, 0});
    const auto grazer = registry.create();
    registry.emplace<C::CreatureComponent>(grazer).is_predator = false;
    registry.emplace<C::TransformComponent>(grazer).position = {1, 0, 0};
    ASSERT_EQ(Bake(), 1u);
    const float healthy = Height();
    ASSERT_GT(healthy, 0);

    std::uint64_t tick = 0;
    while (tick < 22)
        luminumbra::ai::RunWildlifeFoliageOnTick(registry, ++tick);
    ASSERT_EQ(registry.get<C::GrazeableComponent>(plant).biomass, 0);
    registry.destroy(grazer);
    const auto roster = F::BuildPlantEntitySnapshot(registry, std::uint64_t{18});
    std::string bytes, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(roster, bytes, error)) << error;
    E::EntityRegistrySnapshot saved;
    ASSERT_TRUE(F::DecodePlantSnapshot(bytes, saved, error)) << error;
    entt::registry restored;
    static_cast<void>(restored.create());
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(restored, saved));
    ASSERT_NE(restored.view<C::PlantTag>().front(), plant);
    ProcgenPlantState fresh;
    ASSERT_TRUE(fresh.live.load(palette));

    const auto& scale = state.live.profiles.at(F::SpeciesId16("annual")).scale;
    const std::array ends{22u, 72u, 124u};
    for (std::size_t i = 0; i < ends.size(); ++i) {
        SCOPED_TRACE(ends[i]);
        while (tick < ends[i]) {
            luminumbra::ai::RunWildlifeFoliageOnTick(registry, ++tick);
            luminumbra::ai::RunWildlifeFoliageOnTick(restored, tick);
        }
        pass.begin_plant_frame();
        ASSERT_EQ(Bake(), 1u);
        EXPECT_NEAR(Height(), healthy * scale[i], 1e-5f);
        const auto expected = Vertices();
        const auto key = pass.signature();
        // A capture can replace the shared upload between two identical snapshots.
        pass.set_plants({}, {}, 0);
        ASSERT_EQ(RebakeAllPlants(fresh, &pass, restored, fresh.sunDir, fresh.season), 1u);
        ASSERT_EQ(pass.signature(), key);
        const auto actual = Vertices();
        ASSERT_EQ(actual.size(), expected.size());
        for (std::size_t v = 0; v < actual.size(); ++v)
            ASSERT_EQ(actual[v].pos, expected[v].pos);
        pass.set_plants({}, {}, 0);
        ASSERT_EQ(Bake(), 1u);
        EXPECT_EQ(pass.signature(), key);
        EXPECT_GT(pass.index_count(), 0u);
    }
}

TEST_F(PlantVisualTest, ReloadReproducesUploadedVerticesDespiteDifferentHandles) {
    const auto plant = Plant(registry);
    registry.emplace<C::SimulationIdentityComponent>(plant, std::uint64_t{17});
    registry.emplace<C::PlantRegionComponent>(plant, C::PlantRegionComponent{17, 0, 0, 0});
    for (float biomass : {0.0f, 0.5f, 1.0f}) {
        SCOPED_TRACE(biomass);
        registry.get<C::GrazeableComponent>(plant).biomass = biomass;
        ASSERT_EQ(Bake(), 1u);
        const auto before = Vertices();
        ASSERT_FALSE(before.empty());
        const auto signature = pass.signature();
        const auto roster = F::BuildPlantEntitySnapshot(registry, std::uint64_t{18});
        std::string bytes, error;
        ASSERT_TRUE(F::EncodePlantSnapshot(roster, bytes, error)) << error;
        E::EntityRegistrySnapshot saved;
        ASSERT_TRUE(F::DecodePlantSnapshot(bytes, saved, error)) << error;
        entt::registry restored;
        static_cast<void>(restored.create());
        ASSERT_TRUE(F::ApplyPlantEntitySnapshot(restored, saved));
        ASSERT_NE(restored.view<C::PlantTag>().front(), plant);
        ProcgenPlantState fresh;
        ASSERT_TRUE(fresh.live.load(palette));
        pass.set_plants({}, {}, 0);
        ASSERT_EQ(RebakeAllPlants(fresh, &pass, restored, fresh.sunDir, fresh.season), 1u);
        const auto after = Vertices();
        EXPECT_EQ(pass.signature(), signature);
        ASSERT_EQ(before.size(), after.size());
        for (std::size_t i = 0; i < before.size(); ++i) {
            ASSERT_EQ(before[i].pos, after[i].pos);
            ASSERT_EQ(before[i].normal, after[i].normal);
            ASSERT_EQ(before[i].uv, after[i].uv);
            ASSERT_EQ(before[i].color, after[i].color);
        }
    }
}

TEST_F(PlantVisualTest, SpeciesAndBandSelectTheProfileAndShareOneCoverSound) {
    F::SpeciesRegistry species;
    std::vector<std::string> errors;
    ASSERT_EQ(species.LoadFromDirectory(palette.parent_path() / "species", errors), 2u);
    ASSERT_TRUE(errors.empty());
    ASSERT_EQ(species.all().size(), state.live.profiles.size());
    const auto kit = nlohmann::json::parse(
        std::ifstream(root / "parts-library/manifests/atlas-fixture-v1.json"));
    const auto& parts = kit.at("parts");
    const auto plant = Plant(registry);
    auto& growth = registry.get<C::PlantGrowthComponent>(plant);
    auto& mass = registry.get<C::GrazeableComponent>(plant).biomass;
    for (const auto& entry : species.all()) {
        SCOPED_TRACE(entry.id);
        growth.species_id = F::SpeciesId16(entry.id);
        const auto& profile = state.live.profiles.at(growth.species_id);
        EXPECT_EQ(std::count_if(parts.begin(),
                                parts.end(),
                                [&](const auto& part) {
                                    return part.at("kind") == "scatter" &&
                                           part.at("id") == profile.part &&
                                           part.at("sound_id") == profile.soundId;
                                }),
                  1);
        mass = 0.75f;
        ASSERT_EQ(Bake(), 1u);
        const auto healthy = Height();
        mass = 0.25f;
        ASSERT_EQ(Bake(), 1u);
        EXPECT_NEAR(Height(), healthy * profile.scale[1], 1e-5f);
        const auto recovering = pass.signature();
        mass = 0.74f;
        ASSERT_EQ(Bake(), 1u);
        EXPECT_EQ(pass.signature(), recovering);
        mass = 0.24f;
        ASSERT_EQ(Bake(), 1u);
        EXPECT_NEAR(Height(), healthy * profile.scale[0], 1e-5f);
    }
    growth.species_id = F::SpeciesId16("annual");
    ASSERT_EQ(Bake(), 1u);
    const auto annual = Height();
    growth.species_id = F::SpeciesId16("perennial");
    ASSERT_EQ(Bake(), 1u);
    EXPECT_NE(Height(), annual);

    // A promoted plant can lack grazing state. Keep its original stage and
    // colors even when a cover profile exists for the species.
    registry.remove<C::GrazeableComponent>(plant);
    ASSERT_EQ(Bake(), 1u);
    const auto original = pass.signature();
    state.live.enabled = false;
    ASSERT_EQ(Bake(), 1u);
    EXPECT_EQ(pass.signature(), original);
}

TEST_F(PlantVisualTest, GrazedHarvestCueTracksReadiness) {
    const auto plant = Plant(registry);
    auto& growth = registry.get<C::PlantGrowthComponent>(plant);
    registry.get<C::GrazeableComponent>(plant).biomass = 0;
    for (const auto stage :
         {C::PlantStage::Juvenile, C::PlantStage::Mature, C::PlantStage::Fruiting}) {
        growth.stage = static_cast<std::uint8_t>(stage);
        ASSERT_EQ(Bake(), 1u);
        const auto mesh = Vertices();
        const bool gold = std::any_of(mesh.begin(), mesh.end(), [](const auto& vertex) {
            return vertex.uv.x == 1 && vertex.color == glm::vec3(0.93f, 0.55f, 0.09f);
        });
        EXPECT_EQ(gold,
                  F::Harvest(growth, registry.get<C::PlantGenomeComponent>(plant)).harvestable);
    }
}

TEST_F(PlantVisualTest, ScaleOnlyTouchesTheSelectedPlantAroundItsOwnRoot) {
    using namespace Luminumbra::Client::App;
    state.plants = {ShowcasePlants(state.sunDir).front()};
    BakeProcgenPlants(state);
    ASSERT_FALSE(state.scatter.vertices.empty());
    Plant(registry);
    const auto subject = Plant(registry);
    const glm::vec3 anchor{33, 7, -15};
    registry.get<C::TransformComponent>(subject).position = anchor;
    ASSERT_EQ(Bake(), 2u);
    const auto original = Vertices();
    const auto first =
        state.scatter.vertices.size() + state.live.applied.begin()->second.vertices.size();
    ASSERT_LT(first, original.size());

    auto& mass = registry.get<C::GrazeableComponent>(subject).biomass;
    for (const float value : {0.0f, 0.5f, 1.0f}) {
        mass = value;
        ASSERT_EQ(Bake(), 2u);
        const auto actual = Vertices();
        ASSERT_EQ(actual.size(), original.size());
        const float scale = value == 0 ? 0.4f : value == 0.5f ? 0.7f : 1.0f;
        for (std::size_t i = 0; i < original.size(); ++i) {
            ASSERT_EQ(actual[i].color, original[i].color);
            ASSERT_EQ(actual[i].uv, original[i].uv);
            ASSERT_EQ(actual[i].normal, original[i].normal);
            if (i < first || value == 1) {
                ASSERT_EQ(actual[i].pos, original[i].pos);
            } else {
                const auto expected = anchor + (original[i].pos - anchor) * scale;
                ASSERT_LT(glm::length(actual[i].pos - expected), 1e-5f);
            }
        }
    }
    // A marker capture also uses this pass. An unchanged plant snapshot
    // must leave an active marker upload in place.
    pass.set_plants({original[0], original[1], original[2]}, {0, 1, 2}, 42);
    ASSERT_EQ(Bake(), 2u);
    EXPECT_EQ(pass.index_count(), 3u);
    EXPECT_EQ(pass.signature(), 42u);
}

TEST_F(PlantVisualTest, FirstFrameAdmitsAtMost256PlantsAcrossRepeatedBakes) {
    Plant(registry);
    ASSERT_EQ(Bake(), 1u);
    const auto perPlant = pass.index_count();
    ASSERT_GT(perPlant, 0u);
    for (int i = 1; i < 513; ++i)
        Plant(registry);
    ASSERT_EQ(Bake(), 513u);
    EXPECT_EQ(pass.index_count(), 256u * perPlant);
    ASSERT_EQ(Bake(), 513u);
    ASSERT_EQ(pass.index_count(), 256u * perPlant);
    for (const auto count : {512u, 513u}) {
        pass.begin_plant_frame();
        ASSERT_EQ(Bake(), 513u);
        EXPECT_EQ(pass.index_count(), count * perPlant);
    }
    // Change every band at once without changing the roster or topology.
    std::vector<std::uint64_t> full;
    for (const auto& [id, mesh] : state.live.applied)
        full.push_back(mesh.signature);
    for (const auto e : registry.view<C::GrazeableComponent>())
        registry.get<C::GrazeableComponent>(e).biomass = 0;
    for (const auto count : {256u, 512u, 513u}) {
        pass.begin_plant_frame();
        ASSERT_EQ(Bake(), 513u);
        ASSERT_EQ(Bake(), 513u);
        std::size_t changed = 0, i = 0;
        for (const auto& [id, mesh] : state.live.applied)
            changed += mesh.signature != full.at(i++) ? 1u : 0u;
        EXPECT_EQ(changed, count);
        EXPECT_EQ(pass.index_count(), 513u * perPlant);
    }
    registry.clear();
    for (const auto remaining : {257u, 1u, 0u}) {
        pass.begin_plant_frame();
        ASSERT_EQ(Bake(), 0u);
        EXPECT_EQ(pass.index_count(), remaining * perPlant);
        EXPECT_EQ(pass.enabled(), remaining > 0);
    }
}

TEST_F(PlantVisualTest, BandBurstReusesTopologyAndConvergesToLatestSnapshot) {
    std::vector<entt::entity> plants;
    for (int i = 0; i < 513; ++i)
        plants.push_back(Plant(registry));
    for (int frame = 0; frame < 3; ++frame) {
        pass.begin_plant_frame();
        ASSERT_EQ(Bake(), plants.size());
    }
    ASSERT_EQ(state.live.applied.size(), plants.size());
    const auto healthy = Height();
    const auto count = pass.index_count();
    const auto perPlant = state.live.applied.begin()->second.vertices.size();
    ASSERT_GT(perPlant, 0u);
    const auto topology =
        reinterpret_cast<std::uintptr_t>(state.live.applied.begin()->second.indices.data());
    for (const auto plant : plants)
        registry.get<C::GrazeableComponent>(plant).biomass = 0;

    for (int frame = 0; frame < 3; ++frame) {
        SCOPED_TRACE(frame);
        if (frame == 1) {
            // A deferred plant has already recovered by the next tick.
            registry.get<C::GrazeableComponent>(plants.back()).biomass = 0.5f;
        }
        pass.begin_plant_frame();
        ASSERT_EQ(Bake(), plants.size());
        ASSERT_EQ(Bake(), plants.size());
        EXPECT_EQ(pass.index_count(), count);
        EXPECT_EQ(
            reinterpret_cast<std::uintptr_t>(state.live.applied.begin()->second.indices.data()),
            topology);
        const auto mesh = Vertices();
        ASSERT_EQ(mesh.size(), perPlant * plants.size());
        for (std::size_t i = 0; i < plants.size(); ++i) {
            float height = 0;
            for (std::size_t j = 0; j < perPlant; ++j)
                height = std::max(height, mesh[i * perPlant + j].pos.y);
            float factor = 1.0f;
            if (i < 256 || (frame >= 1 && i < 512))
                factor = 0.4f;
            else if (frame == 2)
                factor = 0.7f;
            ASSERT_NEAR(height, factor * healthy, 1e-5f) << i;
        }
    }
    const auto settled = pass.signature();
    pass.begin_plant_frame();
    ASSERT_EQ(Bake(), plants.size());
    EXPECT_EQ(pass.signature(), settled);
}

// Software GL executes the GPU kernel on the calling CPU. Track that interval
// separately while still submitting every command and inspecting the result.
struct DispatchTimer {
    using Clock = std::chrono::steady_clock;
    static inline PFNGLDISPATCHCOMPUTEPROC dispatch;
    static inline Clock::duration elapsed;
    static inline unsigned groups;
    static void APIENTRY Measure(GLuint x, GLuint y, GLuint z) {
        groups += x * y * z;
        const auto start = Clock::now();
        dispatch(x, y, z);
        elapsed += Clock::now() - start;
    }
    DispatchTimer() {
        dispatch = std::exchange(glDispatchCompute, Measure);
    }
    ~DispatchTimer() {
        glDispatchCompute = dispatch;
    }
};

TEST_F(PlantVisualTest, SaturatedBandUpdatesStayWithinCpuBudget) {
    using Clock = DispatchTimer::Clock;
    for (int i = 0; i < 256; ++i)
        Plant(registry);
    ASSERT_EQ(Bake(), 256u);
    const float healthy = Height();
    ASSERT_GT(healthy, 0);
    const std::string renderer(reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    const bool software = renderer.find("llvmpipe") != std::string::npos ||
                          renderer.find("softpipe") != std::string::npos;
    DispatchTimer timer;
    std::array<double, 100> samples{}, total{};
    for (int frame = -6; frame < 100; ++frame) {
        const bool depleted = frame % 2 == 0;
        for (const auto e : registry.view<C::GrazeableComponent>())
            registry.get<C::GrazeableComponent>(e).biomass = depleted ? 0.0f : 1.0f;
        glFinish();
        pass.begin_plant_frame();
        const auto previous = pass.signature();
        DispatchTimer::elapsed = {};
        DispatchTimer::groups = 0;
        const auto start = Clock::now();
        const auto count = Bake();
        const auto elapsed = Clock::now() - start;
        ASSERT_EQ(count, 256u);
        ASSERT_NE(pass.signature(), previous);
        ASSERT_EQ(DispatchTimer::groups, 256u);
        if (frame >= 0) {
            const auto i = static_cast<std::size_t>(frame);
            const auto cpu = software ? elapsed - DispatchTimer::elapsed : elapsed;
            samples[i] = std::chrono::duration<double, std::micro>(cpu).count();
            total[i] = std::chrono::duration<double, std::micro>(elapsed).count();
        }
    }
    EXPECT_FLOAT_EQ(Height(), healthy);
    std::sort(samples.begin(), samples.end());
    std::sort(total.begin(), total.end());
    RecordProperty("plant_update_total_p95_us", std::to_string(total[94]));
    RecordProperty("plant_update_cpu_p95_us", std::to_string(samples[94]));
#ifdef NDEBUG
    EXPECT_LE(samples[94], 150.0) << renderer;
#endif
}

TEST_F(PlantVisualTest, SpeciesVariantsChangeGeometryButPreserveAuthorityAndSaveBytes) {
    using namespace Luminumbra::Client::App;
    Luminumbra::TestSupport::ActiveRegionAcceptanceWorld world(1);
    Luminumbra::world::GameSession session;
    world.Configure(session);
    world.AdoptAuthority(session);
    auto& reg = session.GetRegistry();
    const auto plant = Plant(reg);
    reg.patch<C::TransformComponent>(plant,
                                     [](auto& transform) { transform.position = {256, 0, 256}; });
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    const auto save = [&] {
        return E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(reg));
    };
    const auto before = session.CaptureAuthorityHashes();
    if (!before.capture.has_value()) {
        FAIL() << "missing initial authority hash capture";
    }
    const auto beforeComposite = before.capture->composite;
    ASSERT_FALSE(beforeComposite.empty());
    const auto bytes = save();
    ASSERT_FALSE(bytes.empty());
    WorldContentKit kit;
    std::map<std::string, Luminumbra::Rendering::MeshPayload> meshes;
    for (const auto* id : {"tuft", "tuft_b", "tuft_c", "tuft_d"}) {
        kit.speciesVariants["tuft"].push_back(id);
        const std::string glb = std::string(id) + ".glb";
        kit.parts[id].lodGlbs.push_back(glb);
        auto& mesh = meshes[glb];
        mesh.vertices = {{{0, 0, 0}, {0, 0, 1}, {0, 0}},
                         {{1, 0, 0}, {0, 0, 1}, {1, 0}},
                         {{0, static_cast<float>(meshes.size()), 0}, {0, 0, 1}, {0, 1}}};
        mesh.indices = {0, 1, 2};
        const auto distant = std::string(id) + "_far.glb";
        kit.parts[id].lodGlbs.push_back(distant);
        auto& coarse = meshes[distant];
        coarse = mesh;
        coarse.vertices.back().pos.y += 10.f;
    }
    const glm::vec3 distantCamera{256, 0, 1200};
    std::vector<std::uint64_t> signatures;
    for (const bool variants : {false, true, false}) {
        state.live.bind_variants(variants ? kit : WorldContentKit{}, meshes);
        pass.begin_plant_frame();
        ASSERT_EQ(RebakeAllPlants(state, &pass, reg, state.sunDir, state.season), 1u);
        signatures.push_back(pass.signature());
        if (variants) {
            const auto& id = kit.scatterPart("tuft", F::PlantSimulationId(reg, plant));
            const auto checkLevel = [&](std::size_t level) {
                const auto& src = meshes.at(kit.parts.at(id).lodGlbs.at(level));
                const auto vertices = Vertices();
                ASSERT_EQ(pass.index_count(), 3u);
                ASSERT_GE(vertices.size(), 3u);
                EXPECT_NEAR(vertices.at(2).pos.y - vertices.front().pos.y,
                            src.vertices.back().pos.y *
                                glm::length(vertices.at(1).pos - vertices.front().pos),
                            .001f);
            };
            ASSERT_NO_FATAL_FAILURE(checkLevel(0));
            pass.begin_plant_frame();
            ASSERT_EQ(
                RebakeAllPlants(state, &pass, reg, state.sunDir, state.season, &distantCamera), 1u);
            EXPECT_NE(pass.signature(), signatures.back());
            ASSERT_NO_FATAL_FAILURE(checkLevel(1));
        } else {
            EXPECT_GT(pass.index_count(), 3u);
        }
        const auto after = session.CaptureAuthorityHashes();
        if (!after.capture.has_value()) {
            FAIL() << "missing post-rebake authority hash capture";
        }
        EXPECT_EQ(after.capture->composite, beforeComposite);
        EXPECT_EQ(save(), bytes);
    }
    EXPECT_NE(signatures.front(), signatures.at(1));
    EXPECT_EQ(signatures.front(), signatures.back());
}

TEST_F(PlantVisualTest, SpeciesVariantsRespectErrorDrivenLodProjectionAndPreset) {
    using namespace Luminumbra::Client::App;
    using namespace Luminumbra::Rendering;
    using luminumbra::core::GraphicsPreset;
    Luminumbra::TestSupport::ActiveRegionAcceptanceWorld world(1);
    Luminumbra::world::GameSession session;
    world.Configure(session);
    world.AdoptAuthority(session);
    auto& reg = session.GetRegistry();
    const auto plant = Plant(reg);
    reg.patch<C::TransformComponent>(plant,
                                     [](auto& transform) { transform.position = {256, 0, 256}; });
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    WorldContentKit kit;
    std::map<std::string, MeshPayload> meshes;
    for (const auto* id : {"tuft", "tuft_b", "tuft_c", "tuft_d"}) {
        kit.speciesVariants["tuft"].push_back(id);
        const std::string glb = std::string(id) + ".glb";
        kit.parts[id].lodGlbs.push_back(glb);
        auto& mesh = meshes[glb];
        mesh.vertices = {{{0, 0, 0}, {0, 0, 1}, {0, 0}},
                         {{1, 0, 0}, {0, 0, 1}, {1, 0}},
                         {{0, static_cast<float>(meshes.size()), 0}, {0, 0, 1}, {0, 1}}};
        mesh.indices = {0, 1, 2};
        const auto distant = std::string(id) + "_far.glb";
        kit.parts[id].lodGlbs.push_back(distant);
        auto& coarse = meshes[distant];
        coarse = mesh;
        coarse.vertices.back().pos.y += 10.f;
    }
    state.live.bind_variants(kit, meshes);
    pass.begin_plant_frame();
    ASSERT_EQ(RebakeAllPlants(state, &pass, reg, state.sunDir, state.season), 1u);
    const auto& id = kit.scatterPart("tuft", F::PlantSimulationId(reg, plant));
    const auto checkLevel = [&](std::size_t level) {
        const auto& src = meshes.at(kit.parts.at(id).lodGlbs.at(level));
        const auto vertices = Vertices();
        ASSERT_EQ(pass.index_count(), 3u);
        ASSERT_GE(vertices.size(), 3u);
        EXPECT_NEAR(vertices.at(2).pos.y - vertices.front().pos.y,
                    src.vertices.back().pos.y *
                        glm::length(vertices.at(1).pos - vertices.front().pos),
                    .001f);
    };
    // Use the rendered unit edge to account for genotype, stage and biomass.
    const auto vertices = Vertices();
    ASSERT_GE(vertices.size(), 3u);
    const float scale = glm::length(vertices.at(1).pos - vertices.front().pos);
    ASSERT_GT(scale, 0.f);
    kit.parts.at(id).maxDeviationM = {std::nullopt, .1};
    state.live.bind_variants(kit, meshes);
    const glm::vec3 camera{256, 0, 256 + 10 * scale};
    const auto draw = [&](float projectionY, GraphicsPreset preset, std::size_t level) {
        const auto view = LodView::FromProjection(400, projectionY, LodPolicy::ForPreset(preset));
        pass.begin_plant_frame();
        ASSERT_EQ(RebakeAllPlants(state, &pass, reg, state.sunDir, state.season, &camera, view),
                  1u);
        ASSERT_NO_FATAL_FAILURE(checkLevel(level));
    };
    for (int repeat = 0; repeat < 2; ++repeat) {
        ASSERT_NO_FATAL_FAILURE(draw(1, GraphicsPreset::Low, 1));
        ASSERT_NO_FATAL_FAILURE(draw(2, GraphicsPreset::Low, 0));
        ASSERT_NO_FATAL_FAILURE(draw(1, GraphicsPreset::Ultra, 0));
    }
}

TEST_F(PlantVisualTest, ToggleLeavesFieldsGrazingAndReplayHashesIdentical) {
    using Luminumbra::Persistence::StableChecksum;
    struct Checkpoint {
        std::string soil, irrigation, plants, streamed, chunk, replay;
        float hunger;
        bool operator==(const Checkpoint&) const = default;
    };
    enum class Mode {
        Absent,
        Disabled,
        Enabled,
        Toggle
    };
    auto replay = [&](Mode mode, std::vector<Checkpoint>& trace) {
        Luminumbra::TestSupport::ActiveRegionAcceptanceWorld world(1);
        Luminumbra::world::GameSession session;
        world.Configure(session);
        world.AdoptAuthority(session);
        auto& reg = session.GetRegistry();
        const auto plant = Plant(reg);
        reg.patch<C::TransformComponent>(
            plant, [](auto& transform) { transform.position = {256, 0, 256}; });
        // Start one bite above the boundary. A single bite followed by one
        // tick of rest crosses it in both directions at the default rates.
        reg.get<C::GrazeableComponent>(plant).biomass = 0.295f;
        reg.emplace<C::SoilFeederComponent>(plant);
        reg.emplace<C::WaterSourceComponent>(plant).output = 80;
        const auto grazer = Luminumbra::simulation::CreateSimulationParticipant(reg);
        auto& creature = reg.emplace<C::CreatureComponent>(grazer);
        creature.is_predator = false;
        creature.hunger = 0.8f;
        reg.emplace<C::TransformComponent>(grazer).position = {257, 0, 256};
        ProcgenPlantState visuals;
        ASSERT_TRUE(visuals.live.load(palette));
        const auto plants = [&] {
            return E::SerializeEntityRegistrySnapshotJson(F::BuildPlantEntitySnapshot(reg));
        };
        for (int tick = 1; tick <= 2; ++tick) {
            if (tick == 2) {
                reg.patch<C::TransformComponent>(
                    grazer, [](auto& transform) { transform.position.x += 20; });
            }
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            ASSERT_FALSE(session.GetRegionSchedulerFault())
                << session.GetRegionSchedulerFault()->message;
            const auto& pages = session.GetFieldPages();
            ASSERT_FALSE(pages.soil().empty());
            ASSERT_FALSE(pages.irrigation().empty());
            const auto before = pages.serialize();
            const auto roster = plants();
            if (mode != Mode::Absent) {
                pass.begin_plant_frame();
                visuals.live.enabled = mode == Mode::Enabled || (mode == Mode::Toggle && tick == 2);
                ASSERT_EQ(RebakeAllPlants(visuals, &pass, reg, visuals.sunDir, visuals.season), 1u);
                ASSERT_GT(pass.index_count(), 0u);
            }
            EXPECT_EQ(pages.serialize(), before);
            EXPECT_EQ(plants(), roster);
            const auto& grazing = reg.get<C::GrazeableComponent>(plant);
            EXPECT_EQ(grazing.last_grazed_tick, 1u);
            if (tick == 1) {
                EXPECT_LT(grazing.biomass, 0.25f);
            } else {
                EXPECT_GT(grazing.biomass, 0.25f);
            }
            const auto hashes = session.CaptureAuthorityHashes();
            if (!hashes.capture)
                FAIL() << "Expected authority hashes";
            ASSERT_FALSE(hashes.capture->composite.empty());
            trace.push_back({StableChecksum(pages.soil().records()),
                             StableChecksum(pages.irrigation().records()),
                             StableChecksum(plants()),
                             hashes.capture->streamed,
                             hashes.capture->chunk,
                             hashes.capture->composite,
                             reg.get<C::CreatureComponent>(grazer).hunger});
        }
    };
    std::vector<Checkpoint> on, off, toggled, absent;
    ASSERT_NO_FATAL_FAILURE(replay(Mode::Absent, absent));
    ASSERT_NO_FATAL_FAILURE(replay(Mode::Enabled, on));
    const auto response = pass.signature();
    ASSERT_NO_FATAL_FAILURE(replay(Mode::Disabled, off));
    EXPECT_NE(pass.signature(), response);
    ASSERT_EQ(on.size(), 2u);
    EXPECT_NE(on.front().plants, on.back().plants);
    EXPECT_NE(on.front().replay, on.back().replay);
    ASSERT_NO_FATAL_FAILURE(replay(Mode::Toggle, toggled));
    EXPECT_EQ(pass.signature(), response);
    EXPECT_EQ(on, off);
    EXPECT_EQ(on, toggled);
    EXPECT_EQ(on, absent);
}

TEST_F(PlantVisualTest, SavedPlantWithMissingProfileRendersWithFallbackProfile) {
    // The bundled scatter_set.json carries only annual and perennial; pack species stay absent.
    const auto wheat_id = F::SpeciesId16("wheat");
    const auto oak_id = F::SpeciesId16("oak");
    ASSERT_FALSE(state.live.profiles.contains(wheat_id));
    ASSERT_FALSE(state.live.profiles.contains(oak_id));

    const auto plant = Plant(registry);
    registry.emplace<C::SimulationIdentityComponent>(plant, std::uint64_t{17});
    registry.emplace<C::PlantRegionComponent>(plant, C::PlantRegionComponent{17, 0, 0, 0});
    registry.get<C::PlantGrowthComponent>(plant).species_id = wheat_id;

    const auto roster = F::BuildPlantEntitySnapshot(registry, std::uint64_t{18});
    std::string bytes, error;
    ASSERT_TRUE(F::EncodePlantSnapshot(roster, bytes, error)) << error;
    E::EntityRegistrySnapshot saved;
    ASSERT_TRUE(F::DecodePlantSnapshot(bytes, saved, error)) << error;
    entt::registry restored;
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(restored, saved));
    const auto plants = restored.view<C::PlantTag>();
    ASSERT_EQ(plants.size(), 1u);
    const auto entity = plants.front();
    ASSERT_TRUE(restored.all_of<C::PlantGrowthComponent>(entity));
    ASSERT_TRUE(restored.all_of<C::GrazeableComponent>(entity));
    ASSERT_EQ(restored.get<C::PlantGrowthComponent>(entity).species_id, wheat_id);

    const Luminumbra::Client::App::PlantProfile fallback;
    auto& mass = restored.get<C::GrazeableComponent>(entity).biomass;
    mass = 1.0f;
    pass.begin_plant_frame();
    ASSERT_EQ(RebakeAllPlants(state, &pass, restored, state.sunDir, state.season), 1u);
    const float healthy = Height();
    ASSERT_GT(healthy, 0.0f);

    mass = 0.5f;
    pass.begin_plant_frame();
    ASSERT_EQ(RebakeAllPlants(state, &pass, restored, state.sunDir, state.season), 1u);
    EXPECT_NEAR(Height(), healthy * fallback.scale[1], 1e-5f);

    mass = 0.0f;
    pass.begin_plant_frame();
    ASSERT_EQ(RebakeAllPlants(state, &pass, restored, state.sunDir, state.season), 1u);
    EXPECT_NEAR(Height(), healthy * fallback.scale[0], 1e-5f);
}
} // namespace
