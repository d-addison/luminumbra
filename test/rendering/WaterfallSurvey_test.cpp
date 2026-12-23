#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/world/MarchingCubes.h"
#include "rendering/FoliageGroundMesh.h"
#include "rendering/SceneSurvey.h"
#include "rendering/WaterfallWater.h"
#include "rendering/passes/WaterfallPass.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <iostream>
#include <optional>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using Systems::SHIELD_WorldSystem;

class WaterfallWorld : public testing::Test {
protected:
    TestSupport::HeadlessRoot root;
    JobSystem jobs;
    world::GameSession session;

    void SetUp() override {
        jobs.startup(2);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root.root_string());
        ASSERT_TRUE(session.CreateWorld("Survey", "424242", "default"));
        ASSERT_TRUE(session.FiniteHydrologyEnabled());
        ASSERT_TRUE(session.GetWorldSystem());
        session.GetWorldSystem()->debug_set_streaming_radius_cap(3);
    }
};

// Use the analytic bed only to locate the slab. Test against real full-detail
// triangles, including either side of a vertical chunk boundary.
std::optional<float> MeshHeight(const SHIELD_WorldSystem& w, Vec3 point) {
    point.y = w.GetTerrainHeightAt(point.x, point.z);
    const auto coords = SHIELD_WorldSystem::world_to_chunk_coords(point);
    for (const int offset : {0, 1, -1}) {
        const auto slab = coords + IVec3(0, offset, 0);
        Chunk chunk(slab);
        w.GenerateChunkData(chunk);
        World::MarchingCubes::PolygoniseTerrain(w, chunk, 0.0f, 1);
        const FoliageGroundMesh mesh(
            Vec3(slab * CHUNK_SIZE_X), chunk.mesh_vertices, chunk.mesh_indices);
        const auto hit = mesh.sample(point.x, point.z);
        if (hit.valid)
            return hit.height;
    }
    return std::nullopt;
}

// The all-site census runs without a camera. Regional authority can therefore
// own a parked column. Inspect it without admitting or seeding any water here.
nlohmann::json Column(const SHIELD_WorldSystem& w, const Vec3& point) {
    const auto coords = SHIELD_WorldSystem::world_to_chunk_coords({point.x, 0, point.z});
    const auto chunk = w.inspect_water_column(coords);
    if (!chunk || !chunk->has_water_sim.load())
        return nullptr;
    const int res = chunk->current_water_resolution.load();
    const auto local = point - Vec3(coords * CHUNK_SIZE_X);
    const int x = static_cast<int>(local.x * static_cast<float>(res) / CHUNK_SIZE_X);
    const int z = static_cast<int>(local.z * static_cast<float>(res) / CHUNK_SIZE_Z);
    const auto cell = static_cast<std::size_t>(z * res + x);
    return {{"depth_mm", chunk->water_depth_mm.at(cell)},
            {"surface_y", chunk->water_level_data.at(cell)},
            {"source_mm", chunk->water_src_mm.empty() ? 0 : chunk->water_src_mm.at(cell)}};
}

TEST(WaterfallSurvey, SheetFlagsSeparateLiveSupportAndSubmission) {
    EXPECT_EQ(ClassifyWaterfallSheet(12, 10, 1, 1, true, 12), WATERFALL_SHEET_HEALTHY);
    EXPECT_EQ(ClassifyWaterfallSheet(12, 10, 1, 0, true, 12), WATERFALL_NOT_DRAWN);
    EXPECT_EQ(ClassifyWaterfallSheet(12, 10, 0, 0, false), WATERFALL_SHEET_FLOATING);
    EXPECT_EQ(ClassifyWaterfallSheet(12, 10, 1, 0, false),
              WATERFALL_NOT_DRAWN | WATERFALL_SHEET_FLOATING);
}

TEST_F(WaterfallWorld, EveryDetectedLipAndLandingMeetsTheMesh) {
    const auto& w = *session.GetWorldSystem();
    WaterfallPass pass;
    const auto detected = DetectWaterfalls(w);
    const auto geometry = pass.build_geometry(w);
    ASSERT_FALSE(detected.empty());
    ASSERT_LE(detected.size(), 4096u);
    ASSERT_EQ(detected.size(), geometry.sites.size());
    ASSERT_EQ(geometry.vertices.size(), detected.size() * 72u);
    EXPECT_EQ(HashWaterfallSites(detected), HashWaterfallSites(geometry.sites));
    const auto selected = SelectSurveyWaterfalls(geometry.sites, [&](const auto& site) {
        return w.WaterLevelAt(site.crest.x, site.crest.z) -
               w.GetTerrainHeightAt(site.crest.x, site.crest.z);
    });
    ASSERT_EQ(selected.count, 2u);
    // Visit in baked order in a single fresh session. The separate GL check
    // visits only the selected pair, in the same order as the native survey.
    for (std::size_t i = 0; i < detected.size(); ++i) {
        SCOPED_TRACE(i);
        const auto& site = detected[i];
        const auto vertex = [&](std::size_t v) {
            const auto offset = (i * 12 + v) * 6;
            return Vec3(geometry.vertices[offset],
                        geometry.vertices[offset + 1],
                        geometry.vertices[offset + 2]);
        };
        const auto crest = (vertex(0) + vertex(5)) * 0.5f;
        const auto foot = (vertex(1) + vertex(2)) * 0.5f;
        const auto pool = (vertex(6) + vertex(8)) * 0.5f;
        const auto top = MeshHeight(w, site.crest);
        const auto bottom = MeshHeight(w, site.foot);
        ASSERT_TRUE(top.has_value());
        ASSERT_TRUE(bottom.has_value());
        const float top_y = top.value_or(0.0f);
        const float bottom_y = bottom.value_or(0.0f);
        EXPECT_NEAR(crest.x, site.crest.x, 0.001f);
        EXPECT_NEAR(crest.z, site.crest.z, 0.001f);
        EXPECT_NEAR(foot.x, site.foot.x, 0.001f);
        EXPECT_NEAR(foot.z, site.foot.z, 0.001f);
        EXPECT_NEAR(crest.y, top_y, 0.15f);
        EXPECT_NEAR(foot.y, bottom_y, 0.15f);
        EXPECT_NEAR(glm::length(pool - foot - Vec3(0, 0.10f, 0)), 0.0f, 0.001f);

        ASSERT_TRUE(AdvanceSurveyWater(session, site.crest));
        const auto wet = Column(w, site.crest);
        const auto flow = SurveyWaterfallDownstream(site);
        const bool surveyed = selected.indices[0] == i || selected.indices[1] == i;
        const nlohmann::json record{
            {"site", i},
            {"surveyed", surveyed},
            {"crest", {crest.x, crest.y, crest.z}},
            {"crest_mesh_y", top_y},
            {"foot", {foot.x, foot.y, foot.z}},
            {"foot_mesh_y", bottom_y},
            {"generated_depth_m", site.crest.y - w.GetTerrainHeightAt(crest.x, crest.z)},
            {"river_influence", w.RiverInfluenceAt(crest.x, crest.z)},
            {"lake_outlet", site.lake_outlet},
            {"session_ticks", kSurveyWaterTicks},
            {"crest_cell", wet},
            {"foot_cell", Column(w, site.foot)},
            {"upstream", Column(w, site.crest - 8.0f * flow)},
            {"downstream", Column(w, site.foot + 8.0f * flow)}};
        std::cout << "WaterfallWorld " << record.dump() << '\n';
        ASSERT_FALSE(wet.is_null());
        // A finite river can drain. The two full-depth survey picks must still
        // have water in their actual cells, without a perpetual source.
        EXPECT_EQ(wet.at("source_mm"), 0);
        if (surveyed) {
            EXPECT_GT(wet.at("depth_mm").get<int>(), 50);
        }
    }
}

TEST_F(WaterfallWorld, LakeHasLiveWaterAfterSurvey) {
    auto& w = *session.GetWorldSystem();
    // Same 81 x 81 scan around spawn as the water_body survey target.
    const Vec3 spawn(session.GetMetadata().spawnPoint);
    float depth = 0;
    Vec3 lake{};
    for (int z = -40; z <= 40; ++z) {
        for (int x = -40; x <= 40; ++x) {
            const auto p = spawn + Vec3(x * 64, 0, z * 64);
            const float level = w.WaterLevelAt(p.x, p.z);
            const float d = level - w.GetTerrainHeightAt(p.x, p.z);
            if (d > depth) {
                depth = d;
                lake = {p.x, level, p.z};
            }
        }
    }
    ASSERT_GT(depth, 0.3f);
    w.update(session.GetRegistry(), lake, session.GetPhysicsSystem());
    ASSERT_TRUE(w.EnsureSurfaceReadyNear(lake, session.GetPhysicsSystem(), 3, 2));
    w.wait_for_streaming_jobs();
    const auto before = session.GetSimulationTickCount();
    const auto unticked = LiveWaterCellAt(w, lake);
    ASSERT_TRUE(AdvanceSurveyWater(session, lake));
    w.wait_for_streaming_jobs();
    ASSERT_EQ(session.GetSimulationTickCount() - before, static_cast<unsigned>(kSurveyWaterTicks));
    const auto live = LiveWaterCellAt(w, lake);
    ASSERT_TRUE(live.has_value());
    const auto cell = live.value_or(decltype(live)::value_type{});
    EXPECT_GT(cell.depth_mm, 0);
    EXPECT_EQ(Column(w, lake).at("depth_mm"), cell.depth_mm);
    std::cout << "Survey lake (" << lake.x << ", " << lake.y << ", " << lake.z
              << ") generated_m=" << depth << " grid_before=" << unticked.has_value()
              << " live_mm=" << cell.depth_mm << '\n';
}
} // namespace
