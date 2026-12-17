#include "../support/GameSessionTestWorld.h"
#include "luminumbra_client/app/QualificationBake.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/world/FarLodStore.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

namespace {
using namespace Luminumbra;
namespace Measurement = Client::Measurement;

class QualificationBake : public testing::TestWithParam<const char*> {};

TEST_P(QualificationBake, MeasuredEditCommitsAndBakesEveryTier) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    std::ifstream input(root / "tools/perf/fixtures" / GetParam());
    const auto script = Measurement::Traversal::read(input);
    if (!script.commit_and_bake.has_value()) {
        FAIL() << "qualification script lost its commit-and-bake tick";
    }
    ASSERT_FALSE(script.actions.empty());
    TestSupport::HeadlessRoot storage;
    JobSystem jobs;
    jobs.startup(1);
    world::GameSession session;
    session.SetRootPath(root.string() + "/");
    session.SetSaveRootPath(storage.path());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(true);
    ASSERT_TRUE(session.CreateWorld("Qualification", std::to_string(script.seed), script.preset));
    auto* terrain = session.GetWorldSystem();
    ASSERT_NE(terrain, nullptr);
    EXPECT_EQ(script.contentIdentity,
              std::to_string(
                  World::ComputeTerrainParamsHash(terrain->get_params(), terrain->get_seed())));
    if (script.kind == "cave" && script.preset == "default") {
        std::ifstream poses(root / "tools/perf/qualification/recording-poses.json");
        const auto candidates = nlohmann::json::parse(poses);
        for (const auto& [name, pose] : candidates.items()) {
            const float surface =
                terrain->GetTerrainHeightAt(pose.at("x").get<float>(), pose.at("z").get<float>());
            EXPECT_GT(pose.at("y").get<float>(), surface) << name;
        }
    }
    for (const auto& action : script.actions) {
        const Vec3 position(static_cast<float>(action.position[0]),
                            static_cast<float>(action.position[1]),
                            static_cast<float>(action.position[2]));
        const auto radius = static_cast<float>(action.radius);
        ASSERT_TRUE(terrain->PrepareTerrainVoxelEdit(position, radius));
        const auto modified =
            terrain->EditTerrainVoxel(position, radius, action.name == "fill", nullptr);
        if (action.tick) {
            ASSERT_GT(modified, 0);
        }
    }
    const auto edit_frame = 399u + static_cast<unsigned>(script.actions.back().tick);
    const auto frame = 399u + static_cast<unsigned>(*script.commit_and_bake);
    const auto result = Measurement::qualification_checkpoint(
        session, script, edit_frame, frame, World::FarCaveMode::BandLimited);
    EXPECT_EQ(result.at("committed"), true);
    EXPECT_EQ(result.at("frame"), frame);
    EXPECT_EQ(result.at("edit_frame"), edit_frame);
    const auto& edit = script.actions.back();
    EXPECT_EQ(result.at("edit").at("name"), edit.name);
    EXPECT_EQ(result.at("edit").at("tick"), edit.tick);
    EXPECT_EQ(result.at("edit").at("position"), nlohmann::json(edit.position));
    EXPECT_EQ(result.at("edit").at("radius"), edit.radius);
    EXPECT_GT(result.at("generation"), result.at("previous_generation"));
    EXPECT_EQ(result.at("snapshot_digest"),
              Measurement::saved_world_digest(session.GetWorldSaveDir()));
    ASSERT_EQ(result.at("tiers").size(), World::kFarTierCount);
    for (std::size_t index = 0; index < World::kFarTierCount; ++index) {
        const auto& row = result.at("tiers").at(index);
        EXPECT_EQ(row.at("tier"), index + 1);
        EXPECT_EQ(row.at("generation"), result.at("generation"));
        EXPECT_GT(row.at("tiles"), 0);
        EXPECT_GT(row.at("bricks"), 0);
    }
}

INSTANTIATE_TEST_SUITE_P(Canonical,
                         QualificationBake,
                         testing::Values("cave.traversal",
                                         "far-cave-dense.traversal",
                                         "far-edited.traversal"));
} // namespace
