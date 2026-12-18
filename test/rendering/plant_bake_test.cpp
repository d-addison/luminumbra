#include "app/ProcgenPalettes.h"
#include "core/TimelapseVista.h"

#include <glm/gtc/matrix_transform.hpp>

#include <gtest/gtest.h>

namespace {
using namespace Luminumbra::Client::App;
using Luminumbra::Components::PlantStage;

TEST(PlantTimelapse, FirstBakeAfterWorldEntryAndEveryFollowingFrameUseCaptureIndex) {
    ProcgenPlantState state;
    constexpr auto fruiting = static_cast<float>(PlantStage::Fruiting);
    for (const int frames : {1, 60}) {
        state = {}; // finish_world_entry clears any stage set while parsing the CLI.
        for (int captured = 0; captured < frames; ++captured) {
            state.set_capture_frame(true, false, captured, frames);
            if (captured == 0)
                EXPECT_EQ(state.stageF, static_cast<float>(PlantStage::Seed));
            else
                EXPECT_FLOAT_EQ(state.stageF, fruiting * static_cast<float>(captured) / 59.0f);
        }
    }
    state.set_capture_frame(false, true, 0, 48);
    EXPECT_EQ(state.stageF, fruiting);
    EXPECT_EQ(state.season, 0.0f);
    state.set_capture_frame(false, true, 47, 48);
    EXPECT_EQ(state.stageF, fruiting);
    EXPECT_EQ(state.season, 1.0f);
}

TEST(PlantTimelapse, SeasonalColoursReachTheUploadKeyWithoutMovingGeometry) {
    ProcgenPlantState state;
    auto& hero = state.plants.emplace_back();
    hero.worldPos = {};
    hero.rot = glm::quat(1, 0, 0, 0);
    hero.effScale = 3.0f;
    hero.genome.genes.fill(0.45f);
    BakeProcgenPlants(state);
    const auto summer = state.scatter;
    ASSERT_FALSE(summer.vertices.empty());
    // Keep a live plant unchanged while the decoration tier changes.
    state.live.applied[1].signature = 1234;
    const auto summerKey = CombinedPlantSignature(state);
    EXPECT_NE(summerKey, summer.signature);
    BakeProcgenPlants(state);
    EXPECT_EQ(CombinedPlantSignature(state), summerKey);

    state.season = 1.0f;
    BakeProcgenPlants(state);
    EXPECT_NE(state.scatter.signature, summer.signature);
    EXPECT_NE(CombinedPlantSignature(state), summerKey);
    EXPECT_EQ(state.scatter.indices, summer.indices);
    ASSERT_EQ(state.scatter.vertices.size(), summer.vertices.size());
    std::size_t leaves = 0;
    for (std::size_t i = 0; i < summer.vertices.size(); ++i) {
        const auto& before = summer.vertices[i];
        const auto& after = state.scatter.vertices[i];
        ASSERT_EQ(before.pos, after.pos);
        ASSERT_EQ(before.normal, after.normal);
        ASSERT_EQ(before.uv, after.uv);
        if (before.uv.x >= 1.0f) {
            ++leaves;
            ASSERT_LT(before.color.r, before.color.g);
            ASSERT_GT(after.color.r, after.color.g);
        } else {
            ASSERT_EQ(before.color, after.color);
        }
    }
    EXPECT_GT(leaves, 0u);
    EXPECT_LT(leaves, summer.vertices.size());
}

TEST(PlantTimelapse, MatureCanopiesFitTheShowcaseCameraOnLevelGround) {
    const auto view = Luminumbra::TimelapseVista::PlantFraming({});
    const auto clip = glm::perspective(glm::radians(45.0f), 16.0f / 9.0f, 0.1f, 100.0f) *
                      glm::lookAt(view.position, view.target, glm::vec3(0, 1, 0));
    ProcgenPlantState state;
    for (const auto& hero : ShowcasePlants(state.sunDir)) {
        state.plants = {hero};
        BakeProcgenPlants(state);
        std::size_t visible = 0, leaves = 0;
        for (const auto& vertex : state.scatter.vertices) {
            if (vertex.uv.x < 1)
                continue;
            ++leaves;
            const auto p = clip * glm::vec4(vertex.pos, 1);
            if (glm::abs(p.x) < p.w && glm::abs(p.y) < p.w)
                ++visible;
        }
        EXPECT_GT(visible, leaves / 2) << "hero at " << hero.worldPos.x;
    }
}

TEST(PlantTimelapse, BakeKeepsTheUVsNeededByTheCutoutAndBark) {
    ProcgenPlantState state;
    state.plants = {ShowcasePlants(state.sunDir).front()};
    BakeProcgenPlants(state);
    bool leafLeft = false, leafRight = false, barkLeft = false, barkRight = false;
    for (const auto& vertex : state.scatter.vertices) {
        leafLeft |= vertex.uv.x == 1;
        leafRight |= vertex.uv.x == 2;
        barkLeft |= vertex.uv.x == -1;
        barkRight |= vertex.uv.x == -2;
    }
    EXPECT_TRUE(leafLeft && leafRight);
    EXPECT_TRUE(barkLeft && barkRight);
}
} // namespace
