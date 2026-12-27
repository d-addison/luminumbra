#include "app/PlantGrowthMotion.h"
#include "app/ProcgenPalettes.h"
#include "app/WorldContentKit.h"
#include "foliage_rebuild_fixture.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CropLifecycleComponents.h"
#include "luminumbra_common/components/GrazeableComponent.h"
#include "luminumbra_common/components/MortalComponents.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "rendering/Mesh.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace M = Luminumbra::Client::App::GrowthMotion;
namespace C = Luminumbra::Components;
namespace F = luminumbra::foliage;
using Luminumbra::Client::App::KitPlantGrowth;
using Luminumbra::Client::App::KitPlantStage;
using Luminumbra::Client::App::ProcgenPlantState;
using Luminumbra::Client::App::RebakeAllPlants;
using Luminumbra::Client::App::WorldContentKit;
using Luminumbra::Rendering::PlantProcgenPass;

const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
const auto palette = root / "data/common/foliage/scatter_set.json";

// A repeatable scatter of points, so a failure names the same input every run.
std::vector<glm::vec3> Points(std::size_t count, std::uint32_t seed, float extent) {
    std::vector<glm::vec3> points;
    for (std::size_t i = 0; i < count; ++i) {
        glm::vec3 p;
        for (int axis = 0; axis < 3; ++axis) {
            seed = seed * 1664525u + 1013904223u;
            p[axis] = (static_cast<float>(seed >> 8) / 16777216.f - 0.5f) * extent;
        }
        points.push_back(p);
    }
    return points;
}

TEST(PlantGrowthMotion, RevealStartsAtRestFinishesTogetherAndNeverGoesBack) {
    for (const float order : {0.f, 0.25f, 0.5f, 1.f}) {
        EXPECT_EQ(M::Reveal(0.f, order), 0.f) << order;
        EXPECT_EQ(M::Reveal(1.f, order), 1.f) << order; // exactly, so the end is not a jump
        float last = 0;
        for (float progress = 0; progress <= 1.f; progress += 1.f / 64.f) {
            const float t = M::Reveal(progress, order);
            EXPECT_GE(t, last) << order << " " << progress;
            last = t;
        }
    }
    // A point that grows first is further along at every time before the end.
    for (const float progress : {0.1f, 0.3f, 0.5f, 0.7f})
        EXPECT_GT(M::Reveal(progress, 0.f), M::Reveal(progress, 1.f)) << progress;
}

TEST(PlantGrowthMotion, PoseFollowsTheStartPlaceAndEndsOnTheFinalPlace) {
    const glm::vec3 local{0.3f, 1.7f, -0.2f}, start{-0.1f, 0.4f, 0.5f}, root{12.f, 3.f, -7.f};
    // The kernel runs with `precise`. The host compiler may fuse a multiply and add.
    const auto same = [](const glm::vec3& a, const glm::vec3& b) {
        return glm::distance(a, b) < 1e-5f;
    };
    for (const float order : {0.f, 0.6f, 1.f}) {
        EXPECT_TRUE(
            same(M::Pose(local, start, order, 0.f, root, 0.8f), (local + start) * 0.8f + root));
        EXPECT_TRUE(same(M::Pose(local, start, order, 1.f, root, 0.8f), local * 0.8f + root));
    }
    // Without a stream the plant grows out of its root.
    EXPECT_TRUE(same(M::Pose(local, M::CollapsedStart(local), 0.5f, 0.f, root, 0.8f), root));
    EXPECT_TRUE(
        same(M::Pose(local, M::CollapsedStart(local), 0.5f, 1.f, root, 0.8f), local * 0.8f + root));
}

TEST(PlantGrowthMotion, HalfPackingKeepsElevenBitsAndSaturatesNeverWraps) {
    for (const float value : {0.f, 1.f, -1.f, 0.5f, 2.f, -64.f, 0.0009765625f})
        EXPECT_EQ(M::FromHalf(M::ToHalf(value)), value) << value; // exactly representable
    for (const float value : {0.3f, -1.234f, 7.77f, 33.3f, -0.0123f, 100.9f}) {
        const float back = M::FromHalf(M::ToHalf(value));
        EXPECT_NEAR(back, value, std::max(std::abs(value) * 0.00049f, 6.2e-8f)) << value;
    }
    EXPECT_EQ(M::FromHalf(M::ToHalf(1e9f)), 65504.f);
    EXPECT_EQ(M::FromHalf(M::ToHalf(-1e9f)), -65504.f);
    const glm::vec3 offset{-3.25f, 8.5f, 0.125f};
    EXPECT_EQ(M::UnpackStart(M::PackStart(offset)), offset);
    EXPECT_EQ(M::PackStart(offset).zw >> 16, 0u); // the spare half stays zero
}

TEST(PlantGrowthMotion, NearestPointsAgreeWithAnExhaustiveSearchAndBreakTiesLow) {
    auto from = Points(300, 7, 6.f);
    from.push_back(from[40]); // a duplicate: the lower index must win
    from.push_back(from[40]);
    // Some targets lie well outside the box that the grid covers.
    auto to = Points(300, 99, 14.f);
    to.push_back(from[40]);
    const auto found = M::NearestPoints(from, to);
    ASSERT_EQ(found.size(), to.size());
    for (std::size_t q = 0; q < to.size(); ++q) {
        std::uint32_t best = 0;
        for (std::uint32_t i = 1; i < from.size(); ++i) {
            if (glm::dot(from[i] - to[q], from[i] - to[q]) <
                glm::dot(from[best] - to[q], from[best] - to[q]))
                best = i;
        }
        EXPECT_EQ(found[q], best) << q;
    }
    EXPECT_EQ(found.back(), 40u);
}

TEST(PlantGrowthMotion, AGrowthPlanStartsEveryPointOnTheOutgoingModelAndOrdersByHeight) {
    const auto outgoing = Points(150, 3, 2.f);
    std::vector<glm::vec3> incoming;
    for (const auto& p : Points(200, 5, 3.f))
        incoming.push_back(p + glm::vec3(0, 1.6f, 0));
    const float scale = 0.7f;
    const auto plan = M::PlanGrowth(outgoing, {}, incoming, {}, false, scale);
    ASSERT_EQ(plan.order.size(), incoming.size());
    ASSERT_EQ(plan.start.size(), incoming.size());
    float lowest = std::numeric_limits<float>::max(), highest = -lowest;
    for (const auto& p : incoming) {
        lowest = std::min(lowest, p.y);
        highest = std::max(highest, p.y);
    }
    for (std::size_t i = 0; i < incoming.size(); ++i) {
        // At progress 0 the point sits on an outgoing point, as far as halves allow.
        const auto at =
            M::Pose(incoming[i], M::UnpackStart(plan.start[i]), plan.order[i], 0.f, {}, scale);
        const auto nearest = M::NearestPoints(outgoing, std::vector{incoming[i] * scale}).front();
        EXPECT_LT(glm::distance(at, outgoing[nearest]), 0.01f) << i;
        EXPECT_NEAR(plan.order[i], (incoming[i].y - lowest) / (highest - lowest), 1e-6f);
    }
}

TEST(PlantGrowthMotion, AWitheringChangeLetsTheLastGrownPointLeaveFirst) {
    const std::vector<glm::vec3> outgoing{{0, 0, 0}, {0, 1, 0}, {0, 2, 0}};
    const std::vector<float> outgoingOrder{0.f, 0.5f, 1.f};
    const std::vector<glm::vec3> incoming{{0, 0.1f, 0}, {0, 1.9f, 0}};
    const auto plan = M::PlanGrowth(outgoing, outgoingOrder, incoming, {}, true, 1.f);
    ASSERT_EQ(plan.order.size(), 2u);
    EXPECT_FLOAT_EQ(plan.order[0], 1.f); // matched the point that grew first: moves last
    EXPECT_FLOAT_EQ(plan.order[1], 0.f); // matched the point that grew last: moves first
}

TEST(PlantGrowthMotion, AHugeModelCarriesNoStartStreamAndStillGrows) {
    const std::vector<glm::vec3> outgoing{{0, 0, 0}, {0, 1, 0}};
    std::vector<glm::vec3> incoming(M::kMaxMatchedPoints + 1, glm::vec3(0, 0.5f, 0));
    incoming.back().y = 1.f;
    const auto plan = M::PlanGrowth(outgoing, {}, incoming, {}, false, 1.f);
    EXPECT_TRUE(plan.start.empty());
    ASSERT_EQ(plan.order.size(), incoming.size());
    EXPECT_FLOAT_EQ(plan.order.back(), 1.f);
    // An authored order is used as it is.
    const std::vector<float> authored{0.9f, 0.1f};
    const auto small = M::PlanGrowth(
        outgoing, {}, std::vector<glm::vec3>{{0, 0, 0}, {0, 1, 0}}, authored, false, 1.f);
    EXPECT_EQ(small.order, authored);
}

entt::entity Plant(entt::registry& registry, const char* species, C::PlantStage stage) {
    const auto plant = registry.create();
    registry.emplace<C::PlantTag>(plant);
    registry.emplace<C::TransformComponent>(plant).position = {0, 0, 0};
    registry.emplace<C::PlantGenomeComponent>(plant).genes.fill(0.5f);
    auto& growth = registry.emplace<C::PlantGrowthComponent>(plant);
    growth.species_id = F::SpeciesId16(species);
    growth.stage = static_cast<std::uint8_t>(stage);
    registry.emplace<C::GrazeableComponent>(plant);
    return plant;
}

class PlantGrowthTest : public FoliageTest::FoliageRebuildTest {
protected:
    entt::registry registry;
    PlantProcgenPass pass;
    ProcgenPlantState state;
    const glm::vec3 nearby{0, 1, 6};

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(FoliageRebuildTest::SetUp());
        ASSERT_TRUE(state.live.load(palette));
        pass.init_shader(root);
        pass.init_buffers();
        ASSERT_TRUE(pass.has_buffers());
        ASSERT_TRUE(pass.has_growth_kernel());
    }
    void TearDown() override {
        pass.destroy_buffers();
        pass.reset_shader();
        FoliageRebuildTest::TearDown();
    }

    // One frame. A negative time is a caller that does not play changes.
    void Frame(float dt, const glm::vec3* camera) {
        pass.begin_plant_frame();
        ASSERT_EQ(
            RebakeAllPlants(state, &pass, registry, state.sunDir, state.season, camera, {}, dt),
            registry.view<C::PlantTag>().size());
    }
    // The first `count` points of the store belong to the one plant in the tests.
    std::vector<PlantProcgenPass::Vertex> Shown() const {
        auto all = pass.read_vertex_store();
        const auto count = state.live.applied.begin()->second.vertices.size();
        all.resize(std::min(all.size(), count));
        return all;
    }
    // What the batch holds for the plant once its change is over.
    std::vector<glm::vec3> Final() const {
        const auto& mesh = state.live.applied.begin()->second;
        std::vector<glm::vec3> final;
        for (const auto& v : mesh.vertices)
            final.push_back(v.pos * mesh.scale + mesh.root);
        return final;
    }
};

TEST_F(PlantGrowthTest, AStageChangeGrowsFromTheShownModelToTheExactFinalPose) {
    const auto plant = Plant(registry, "annual", C::PlantStage::Sprout);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    EXPECT_TRUE(state.live.growing.empty()); // a plant that appears does not grow in
    const auto before = Shown();
    ASSERT_FALSE(before.empty());

    registry.get<C::PlantGrowthComponent>(plant).stage =
        static_cast<std::uint8_t>(C::PlantStage::Mature);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    ASSERT_EQ(state.live.growing.size(), 1u);
    const auto& growth = state.live.growing.begin()->second;
    const auto final = Final();
    const auto shown = Shown();
    ASSERT_EQ(shown.size(), final.size());
    ASSERT_EQ(growth.order.size(), final.size());
    EXPECT_EQ(state.live.growthStats.dispatchedPlants, 1u);
    ASSERT_EQ(growth.start.size(), final.size()); // matched points: this one has a start stream
    // The memory a changing plant carries, for the report: 4 bytes of order and 8 of start place.
    RecordProperty("points_of_the_changing_plant", static_cast<int>(final.size()));
    RecordProperty("growth_stream_bytes_of_the_changing_plant",
                   static_cast<int>(state.live.growthStats.streamBytes));

    // No jump: at progress 0 every point sits on a point of the model on screen.
    float moved = 0;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        float nearest = std::numeric_limits<float>::max();
        for (const auto& old : before)
            nearest = std::min(nearest, glm::distance(shown[i].pos, old.pos));
        EXPECT_LT(nearest, 0.02f) << i;
        moved = std::max(moved, glm::distance(shown[i].pos, final[i]));
    }
    EXPECT_GT(moved, 0.05f); // and the final model is somewhere else

    // The kernel and the CPU reference agree in the middle of the change.
    ASSERT_NO_FATAL_FAILURE(Frame(2.f, &nearby));
    ASSERT_EQ(state.live.growing.size(), 1u);
    const auto& step = state.live.growing.begin()->second;
    const auto& mesh = state.live.applied.begin()->second;
    const auto middle = Shown();
    for (std::size_t i = 0; i < middle.size(); ++i) {
        const auto expect = M::Pose(mesh.vertices[i].pos,
                                    M::UnpackStart(step.start[i]),
                                    step.order[i],
                                    step.progress,
                                    mesh.root,
                                    mesh.scale);
        EXPECT_LT(glm::distance(middle[i].pos, expect), 1e-4f) << i;
    }

    // Run it out. Every frame moves, and the end is the final pose.
    int frames = 0;
    while (!state.live.growing.empty() && frames++ < 60)
        ASSERT_NO_FATAL_FAILURE(Frame(1.f, &nearby));
    ASSERT_TRUE(state.live.growing.empty());
    const auto done = Shown();
    for (std::size_t i = 0; i < done.size(); ++i)
        EXPECT_LT(glm::distance(done[i].pos, final[i]), 1e-5f) << i;
    // A change that is over costs nothing more.
    ASSERT_NO_FATAL_FAILURE(Frame(1.f, &nearby));
    EXPECT_EQ(state.live.growthStats.dispatchedPlants, 0u);
    EXPECT_EQ(state.live.growthStats.streamBytes, 0u);
    EXPECT_EQ(pass.growth_stream_bytes(), 0u); // the streams of a finished change are freed
}

TEST_F(PlantGrowthTest, AFieldAtRestNeverUploadsOrDispatchesAnyGrowthData) {
    for (int i = 0; i < 4; ++i) {
        const auto plant = Plant(registry, "annual", C::PlantStage::Mature);
        registry.get<C::TransformComponent>(plant).position = {static_cast<float>(i) * 2.f, 0, 0};
    }
    ASSERT_NO_FATAL_FAILURE(Frame(0.1f, &nearby));
    const auto store = pass.read_vertex_store();
    const auto signature = pass.signature();
    for (int i = 0; i < 5; ++i) {
        ASSERT_NO_FATAL_FAILURE(Frame(0.1f, &nearby));
        EXPECT_TRUE(state.live.growing.empty());
        EXPECT_EQ(state.live.growthStats.dispatchedPlants, 0u);
        EXPECT_EQ(state.live.growthStats.streamBytes, 0u);
        EXPECT_EQ(pass.growth_stream_bytes(), 0u); // nothing was ever uploaded
    }
    EXPECT_EQ(pass.signature(), signature);
    const auto after = pass.read_vertex_store();
    ASSERT_EQ(after.size(), store.size());
    EXPECT_EQ(std::memcmp(after.data(), store.data(), store.size() * sizeof(store.front())), 0);
}

TEST_F(PlantGrowthTest, WithoutTimeOrNearnessAStageChangeShowsAtOnce) {
    const auto plant = Plant(registry, "annual", C::PlantStage::Sprout);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    auto& stage = registry.get<C::PlantGrowthComponent>(plant).stage;
    const glm::vec3 distant{0, 1, 500};
    const std::array<std::pair<float, const glm::vec3*>, 3> cases{
        {{-1.f, &nearby}, {0.f, &distant}, {0.f, nullptr}}};
    std::uint8_t next = static_cast<std::uint8_t>(C::PlantStage::Juvenile);
    for (const auto& [dt, camera] : cases) {
        stage = next;
        ASSERT_NO_FATAL_FAILURE(Frame(dt, camera));
        EXPECT_TRUE(state.live.growing.empty()) << dt;
        EXPECT_EQ(pass.growth_stream_bytes(), 0u);
        const auto shown = Shown();
        const auto final = Final();
        for (std::size_t i = 0; i < shown.size(); ++i)
            ASSERT_LT(glm::distance(shown[i].pos, final[i]), 1e-5f) << i;
        next = next == static_cast<std::uint8_t>(C::PlantStage::Juvenile)
                   ? static_cast<std::uint8_t>(C::PlantStage::Mature)
                   : static_cast<std::uint8_t>(C::PlantStage::Juvenile);
    }
}

TEST_F(PlantGrowthTest, ASecondChangeStartsFromTheModelThatIsShownMidGrowth) {
    const auto plant = Plant(registry, "annual", C::PlantStage::Sprout);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    auto& stage = registry.get<C::PlantGrowthComponent>(plant).stage;
    stage = static_cast<std::uint8_t>(C::PlantStage::Juvenile);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    ASSERT_NO_FATAL_FAILURE(Frame(2.f, &nearby));
    ASSERT_EQ(state.live.growing.size(), 1u);
    const auto midway = Shown();
    stage = static_cast<std::uint8_t>(C::PlantStage::Mature);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    ASSERT_EQ(state.live.growing.size(), 1u);
    EXPECT_EQ(state.live.growing.begin()->second.progress, 0.f);
    const auto restart = Shown();
    for (std::size_t i = 0; i < restart.size(); ++i) {
        float nearest = std::numeric_limits<float>::max();
        for (const auto& old : midway)
            nearest = std::min(nearest, glm::distance(restart[i].pos, old.pos));
        EXPECT_LT(nearest, 0.02f) << i;
    }
}

TEST_F(PlantGrowthTest, ManyChangesInOneFrameSpreadOverFramesAndAllOfThemPlay) {
    using Luminumbra::Client::App::PlantVisuals;
    // One plant first, to learn what the new model costs.
    Plant(registry, "annual", C::PlantStage::Fruiting);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    const auto points = state.live.applied.begin()->second.vertices.size();
    ASSERT_GT(points, 0u);
    // A plant above the frame budget shows at once and never plays.
    ASSERT_LE(points, PlantVisuals::kGrowthMatchBudget);
    const auto count = PlantVisuals::kGrowthMatchBudget / points + 3;
    ASSERT_LT(count, 200u);
    std::vector<entt::entity> plants;
    for (std::size_t i = 1; i < count; ++i) {
        plants.push_back(Plant(registry, "annual", C::PlantStage::Mature));
        registry.get<C::TransformComponent>(plants.back()).position = {
            static_cast<float>(i) * 3.f, 0, 0};
    }
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby)); // the new plants appear, nothing grows
    ASSERT_TRUE(state.live.growing.empty());
    for (const auto plant : plants)
        registry.get<C::PlantGrowthComponent>(plant).stage =
            static_cast<std::uint8_t>(C::PlantStage::Fruiting);
    const auto waiting = [&] {
        std::size_t result = 0;
        for (const auto& [id, mesh] : state.live.applied)
            result += (mesh.stageKey & 0xFFu) == static_cast<unsigned>(C::PlantStage::Mature);
        return result;
    };
    std::size_t before = 0;
    int frames = 0;
    while (state.live.growing.size() < plants.size() && frames < 100) {
        ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
        const auto now = state.live.growing.size();
        // A frame matches no more than the budget, and a frame always moves on.
        EXPECT_LE((now - before) * points, PlantVisuals::kGrowthMatchBudget) << frames;
        EXPECT_GT(now, before) << "the queue stalled at frame " << frames;
        if (frames++ == 0) {
            EXPECT_LT(now, plants.size());             // some had to wait ...
            EXPECT_EQ(waiting(), plants.size() - now); // ... and still show their old model
        }
        before = now;
    }
    EXPECT_EQ(state.live.growing.size(), plants.size());
    EXPECT_EQ(waiting(), 0u);
    EXPECT_GE(frames, 2);
    EXPECT_EQ(state.live.growthStats.dispatchedPlants, state.live.growing.size());
}

TEST_F(PlantGrowthTest, AgeAndDeathChangeTheLifeStageAndWildPlantsStayAtTheCap) {
    const auto annual = Plant(registry, "annual", C::PlantStage::Mature);
    auto& mortal = registry.emplace<C::MortalComponent>(annual);
    mortal.lifespan_ticks = 1000;
    mortal.age_ticks = 100;
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    EXPECT_TRUE(state.live.growing.empty());
    const auto young = state.live.applied.begin()->second.stageKey;
    const auto colours = [&] {
        std::vector<glm::vec3> result;
        for (const auto& vertex : state.live.applied.begin()->second.vertices)
            result.push_back(vertex.color);
        return result;
    };
    const auto adultColours = colours();
    mortal.age_ticks = 800; // past three quarters of the span
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    EXPECT_NE(state.live.applied.begin()->second.stageKey, young);
    EXPECT_EQ(state.live.applied.begin()->second.stageKey >> 8,
              static_cast<unsigned>(F::LifeStage::Old));
    // A generated plant keeps its points when it turns old or dies and only
    // changes colour. There is nothing to move, so nothing plays.
    EXPECT_NE(colours(), adultColours);
    EXPECT_TRUE(state.live.growing.empty());
    EXPECT_EQ(state.live.growthStats.dispatchedPlants, 0u);
    EXPECT_EQ(pass.growth_stream_bytes(), 0u);
    const auto oldColours = colours();
    mortal.dead = 1;
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    EXPECT_EQ(state.live.applied.begin()->second.stageKey >> 8,
              static_cast<unsigned>(F::LifeStage::Dead));
    EXPECT_NE(colours(), oldColours);
    EXPECT_TRUE(state.live.growing.empty());

    // A wild plant that carries only a crop clock never gets past the cap.
    entt::registry wild;
    const auto weed = Plant(wild, "wild", C::PlantStage::Fruiting);
    auto& crop = wild.emplace<C::CropLifecycleComponent>(weed);
    crop.perennial = true;
    crop.lifespan_ticks = 4800;
    crop.ripe_ticks = 4700;
    ProcgenPlantState other;
    ASSERT_TRUE(other.live.load(palette));
    pass.begin_plant_frame();
    ASSERT_EQ(RebakeAllPlants(other, &pass, wild, other.sunDir, other.season, &nearby, {}, 0.f),
              1u);
    EXPECT_EQ(other.live.applied.begin()->second.stageKey >> 8,
              static_cast<unsigned>(F::LifeStage::Adult));
}

TEST_F(PlantGrowthTest, AColourChangeDuringGrowthLeavesTheGrowthRunning) {
    const auto plant = Plant(registry, "annual", C::PlantStage::Sprout);
    auto& mortal = registry.emplace<C::MortalComponent>(plant);
    mortal.lifespan_ticks = 1000;
    mortal.age_ticks = 100;
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    registry.get<C::PlantGrowthComponent>(plant).stage =
        static_cast<std::uint8_t>(C::PlantStage::Mature);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    ASSERT_NO_FATAL_FAILURE(Frame(2.f, &nearby));
    ASSERT_EQ(state.live.growing.size(), 1u);
    const auto progress = state.live.growing.begin()->second.progress;
    const auto order = state.live.growing.begin()->second.order;
    ASSERT_GT(progress, 0.f);
    ASSERT_LT(progress, 1.f);

    mortal.age_ticks = 800; // turns old: the points stay, the colours change
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    EXPECT_EQ(state.live.applied.begin()->second.stageKey >> 8,
              static_cast<unsigned>(F::LifeStage::Old));
    ASSERT_EQ(state.live.growing.size(), 1u);
    EXPECT_EQ(state.live.growing.begin()->second.progress, progress); // not restarted
    EXPECT_EQ(state.live.growing.begin()->second.order, order);
}

TEST_F(PlantGrowthTest, AGrowthGoesOnWhenAnotherPlantAppearsAndTheBatchIsRebuilt) {
    const auto plant = Plant(registry, "annual", C::PlantStage::Sprout);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    registry.get<C::PlantGrowthComponent>(plant).stage =
        static_cast<std::uint8_t>(C::PlantStage::Mature);
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    ASSERT_EQ(state.live.growing.size(), 1u);
    const auto id = state.live.growing.begin()->first;
    // A plant at rest arrives, so the whole batch is uploaded again while the growth plays.
    const auto other = Plant(registry, "annual", C::PlantStage::Mature);
    registry.get<C::TransformComponent>(other).position = {9, 0, 0};
    ASSERT_NO_FATAL_FAILURE(Frame(1.f, &nearby));
    ASSERT_EQ(state.live.applied.size(), 2u);
    ASSERT_EQ(state.live.growing.size(), 1u);
    EXPECT_EQ(state.live.growthStats.dispatchedPlants, 1u);
    const auto& growth = state.live.growing.at(id);
    const auto& mesh = state.live.applied.at(id);
    const auto store = pass.read_vertex_store();
    // The live plants follow the scatter points. `first` counts in the live part.
    const auto base = state.scatter.vertices.size();
    ASSERT_GE(store.size(), base + mesh.first + mesh.vertices.size());
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        const auto expect = M::Pose(mesh.vertices[i].pos,
                                    M::UnpackStart(growth.start[i]),
                                    growth.order[i],
                                    growth.progress,
                                    mesh.root,
                                    mesh.scale);
        EXPECT_LT(glm::distance(store[base + mesh.first + i].pos, expect), 1e-4f) << i;
    }
}

// Three stage models for a part, each a fan whose height tells them apart.
struct StagedKit {
    WorldContentKit kit;
    std::map<std::string, Luminumbra::Rendering::MeshPayload> meshes;
    std::array<float, F::kLifeStageCount> height{0.2f, 0.5f, 1.f, 0.9f, 0.7f};

    StagedKit() {
        kit.speciesVariants["tuft"].push_back("fan");
        auto& part = kit.parts["fan"];
        part.lodGlbs = {"fan_adult.glb"};
        KitPlantGrowth growth;
        for (std::size_t i = 0; i < F::kLifeStageCount; ++i) {
            const std::string glb =
                std::string("fan_") + std::string(F::kLifeStageNames[i]) + ".glb";
            growth.stages.push_back(
                {std::string(F::kLifeStageNames[i]), {glb}, {}, std::nullopt, {}});
            auto& mesh = meshes[glb];
            mesh.vertices = {{{0, 0, 0}, {0, 0, 1}, {0, 0}},
                             {{1, 0, 0}, {0, 0, 1}, {1, 0}},
                             {{0, height[i], 0}, {0, 0, 1}, {0, 1}}};
            mesh.indices = {0, 1, 2};
            mesh.growthOrder = {0.f, 0.f, 1.f};
        }
        part.plantGrowth = std::move(growth);
    }
};

TEST_F(PlantGrowthTest, AuthoredStageModelsFollowTheLifeStageWithoutTheGrowthScale) {
    StagedKit authored;
    state.live.bind_variants(authored.kit, authored.meshes);
    const auto plant = Plant(registry, "annual", C::PlantStage::Mature);
    auto& mortal = registry.emplace<C::MortalComponent>(plant);
    mortal.lifespan_ticks = 1000;
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    const auto height = [&] {
        const auto shown = Shown();
        return shown.at(2).pos.y - shown.at(0).pos.y;
    };
    const auto edge = [&] {
        const auto shown = Shown();
        return glm::length(shown.at(1).pos - shown.at(0).pos);
    };
    // The unit edge carries the genome and biomass scale. A stage model adds none of its own.
    const float unit = edge();
    ASSERT_GT(unit, 0.f);
    EXPECT_NEAR(height(), authored.height[2] * unit, 1e-4f);

    mortal.age_ticks = 800;
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    ASSERT_EQ(state.live.growing.size(), 1u);
    // Turning old withers: the point that grew last leaves first, by the authored
    // order of the model that was drawn.
    ASSERT_TRUE(state.live.applied.begin()->second.growthOrder);
    EXPECT_EQ(state.live.growing.begin()->second.order, (std::vector<float>{1.f, 1.f, 0.f}));
    int frames = 0;
    while (!state.live.growing.empty() && frames++ < 60)
        ASSERT_NO_FATAL_FAILURE(Frame(1.f, &nearby));
    EXPECT_NEAR(height(), authored.height[3] * unit, 1e-4f);

    // A dead model keeps its own colours instead of the withered tint.
    mortal.dead = 1;
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    frames = 0;
    while (!state.live.growing.empty() && frames++ < 60)
        ASSERT_NO_FATAL_FAILURE(Frame(1.f, &nearby));
    EXPECT_NEAR(height(), authored.height[4] * unit, 1e-4f);

    // A plant that recovers from dead grows again, in the order of its own model.
    mortal.dead = 0;
    mortal.age_ticks = 100;
    ASSERT_NO_FATAL_FAILURE(Frame(0.f, &nearby));
    ASSERT_EQ(state.live.growing.size(), 1u);
    EXPECT_EQ(state.live.growing.begin()->second.order, (std::vector<float>{0.f, 0.f, 1.f}));
}

TEST_F(PlantGrowthTest, AStageManifestWithAMissingOrUnknownStageIsRefusedWhole) {
    StagedKit authored;
    state.live.bind_variants(authored.kit, authored.meshes);
    const auto before = state.live.stageVariants;
    ASSERT_FALSE(before.empty());
    auto missing = authored;
    missing.kit.parts["fan"].plantGrowth->stages.pop_back();
    EXPECT_THROW(state.live.bind_variants(missing.kit, missing.meshes), std::invalid_argument);
    auto unknown = authored;
    unknown.kit.parts["fan"].plantGrowth->stages[1].stage = "ancient";
    EXPECT_THROW(state.live.bind_variants(unknown.kit, unknown.meshes), std::invalid_argument);
    EXPECT_EQ(state.live.stageVariants.size(), before.size()); // the old table still stands
}
} // namespace
