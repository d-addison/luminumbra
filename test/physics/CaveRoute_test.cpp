#include "../fixtures/CaveTunnel.h"
#include "../fixtures/TerrainFixtureParams.h"
#include "body/BodySweep.h"
#include "body/CollisionView.h"
#include "core/IntegerPrimitives.h"
#include "core/JobSystem.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/CaveRoute.h"
#include "world/TerrainCollision.h"
#include "world/TerrainPresetLoader.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace body = luminumbra::body;
namespace terrain = Luminumbra::World;
using Luminumbra::Chunk;
using Luminumbra::IVec3;
using Luminumbra::Vec3;
using Sampler = Luminumbra::Systems::SHIELD_WorldSystem;
using View = body::PreparedCollisionView;
using Route = terrain::CaveRoute;
using Access = terrain::CaveAccess;
using Json = nlohmann::json;

using CaveFixture::Collision;
using CaveFixture::Replay;
using CaveFixture::Surveys;
using CaveFixture::Tunnel;

void FloodExit(Sampler& world, int depth) {
    for (int z : {-1, 0}) {
        const auto slab = world.find_streamed_chunk({-1, 0, z});
        ASSERT_NE(slab, nullptr);
        for (std::size_t row = 0; row < 16; ++row)
            slab->water_depth_mm[row * 16] = depth;
    }
}

void Scenic(const Route& route) {
    EXPECT_EQ(route.access, Access::ScenicShaft);
    EXPECT_TRUE(route.nodes.empty());
    EXPECT_TRUE(route.edges.empty());
    EXPECT_TRUE(route.sockets.empty());
    EXPECT_TRUE(route.mounts.empty());
    EXPECT_TRUE(Json::parse(terrain::CaveRouteManifest(route)).at("dry_exits").empty());
}

void CheckWalk(const Sampler& world, const View& view, const Route& route) {
    ASSERT_EQ(route.access, Access::Walkable);
    ASSERT_GE(route.round_trip_metres(), 20.f);
    ASSERT_EQ(route.nodes.size(), route.edges.size() + 1);
    EXPECT_FALSE(route.nodes.front().roofed);
    EXPECT_TRUE(route.nodes.back().roofed);
    float distance = 0;
    for (const bool reverse : {false, true}) {
        for (std::size_t i = 0; i < route.nodes.size(); ++i) {
            const auto id = reverse ? route.nodes.size() - i - 1 : i;
            const auto& node = route.nodes[id];
            const auto support = body::SampleSupport(view, node.floor, 0.01f);
            ASSERT_EQ(support.status, body::SupportStatus::Supported);
            EXPECT_NEAR(node.floor.y, support.point.y, 0.002f);
            EXPECT_GE(support.normal.y, std::cos(glm::radians(terrain::kPlayerMaxSlopeDegrees)));
            EXPECT_GE(node.feet_y, node.floor.y);
            EXPECT_FALSE(world.IsUnderwater(node.floor));
            EXPECT_FALSE(world.IsUnderwater({node.floor.x, node.feet_y + 2.6f, node.floor.z}));
            if (i == 0)
                continue;
            const auto previous = reverse ? id + 1 : id - 1;
            const auto d = node.floor - route.nodes[previous].floor;
            const float run = std::sqrt(d.x * d.x + d.z * d.z);
            EXPECT_EQ(run, 0.5f);
            EXPECT_LE(std::abs(d.y), 0.7f);
            distance += run;
        }
    }
    EXPECT_EQ(distance, route.round_trip_metres());
    Replay(view, route);
}

TEST(AtlasCaveRoute, BlockedEdgeFloodAndRepair) {
    Surveys worker;
    const IVec3 origin{-16, -8, -16};
    auto closed = Tunnel(false, true);
    Scenic(*worker.run(*closed, *Collision(*closed, origin), origin));

    auto world = Tunnel(false);
    auto view = Collision(*world, origin);
    FloodExit(*world, 2000);
    Scenic(*worker.run(*world, *view, origin));
    FloodExit(*world, 0);
    const auto repaired = worker.run(*world, *view, origin);
    CheckWalk(*world, *view, *repaired);
    // Pin the complete half-metre chain across the two signed X columns.
    ASSERT_EQ(repaired->nodes.size(), 63u);
    for (std::size_t i = 0; i < repaired->nodes.size(); ++i) {
        EXPECT_EQ(repaired->nodes[i].floor.x, -15.5f + 0.5f * static_cast<float>(i));
        EXPECT_EQ(repaired->nodes[i].floor.z, repaired->nodes.front().floor.z);
    }
    const auto graph = terrain::CaveRouteManifest(*repaired);
    const auto json = Json::parse(graph);
    EXPECT_EQ(json.at("schema"), "luminumbra.cave_route.v1");
    EXPECT_EQ(json.at("dry_exits"), Json::array({0}));
    EXPECT_EQ(json.at("bidirectional_edges").size(), repaired->edges.size());
    EXPECT_EQ(json.at("nodes").size(), repaired->nodes.size());
    EXPECT_FLOAT_EQ(json.at("headroom_min_m").get<float>(), 0.1f);

    // A thin solid fits between sample centres. A point-only route would
    // miss this obstruction. Lowering a roof also fails before head contact.
    view->solid_count = 1;
    auto& blocker = view->solids.front();
    blocker.center = {-9.75f, 6, 0};
    blocker.half_extents = {0.01f, 1.f, 3.f};
    Scenic(*worker.run(*world, *view, origin));
    const float floor = repaired->nodes.front().floor.y;
    // The spherical crown clears this bar at both half-metre endpoints.
    // The middle of the edge has only 5 cm of spare clearance.
    blocker.center = {-9.75f, floor + 2.77f, 0};
    blocker.half_extents = {0.005f, 0.1f, 3.f};
    Scenic(*worker.run(*world, *view, origin));
    blocker.center.y += 0.15f;
    EXPECT_EQ(terrain::CaveRouteManifest(*worker.run(*world, *view, origin)), graph);
    view->solid_count = 0;
    EXPECT_EQ(terrain::CaveRouteManifest(*worker.run(*world, *view, origin)), graph);

    auto reversed = Tunnel(true);
    const auto reordered = worker.run(*reversed, *Collision(*reversed, origin, true), origin);
    EXPECT_EQ(terrain::CaveRouteManifest(*reordered), graph);
    EXPECT_EQ(terrain::CaveSocketManifest(*reordered), terrain::CaveSocketManifest(*repaired));
    EXPECT_EQ(terrain::CaveMountManifest(*reordered), terrain::CaveMountManifest(*repaired));
}

TEST(AtlasCaveRoute, OpenPitHasNoPassageSockets) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.peaks_amplitude = params.base_amplitude = 0;
    params.continental_spline = {{{-1, 0}}, {{1, 0}}};
    params.height_offset = 12.5f;
    auto world = std::make_unique<Sampler>(nullptr, nullptr, params, 1337);
    auto slab = std::make_shared<Chunk>(IVec3{0, 0, 0});
    world->GenerateChunkData(*slab);
    for (std::size_t z = 4; z <= 12; ++z)
        for (std::size_t x = 4; x <= 12; ++x)
            for (std::size_t y = 2; y <= 12; ++y)
                slab->sdf_data[x + 17 * (y + 17 * z)] = 1;
    slab->mark_voxel_data_dirty();
    ASSERT_TRUE(world->adopt_streamed_chunk(slab));
    Surveys worker;
    const IVec3 origin{-8, -8, -8};
    const auto view = Collision(*world, origin);
    const auto bottom = body::SampleSupport(*view, {8, 14, 8});
    ASSERT_EQ(bottom.status, body::SupportStatus::Supported);
    ASSERT_LT(bottom.point.y, 2);
    Scenic(*worker.run(*world, *view, origin));
}

TEST(AtlasCaveRoute, LocalFramesAndReservedEnvelope) {
    Surveys worker;
    const IVec3 origin{-16, -8, -16};
    auto world = Tunnel(false);
    const auto route = worker.run(*world, *Collision(*world, origin), origin);
    ASSERT_EQ(route->access, Access::Walkable);
    ASSERT_FALSE(route->sockets.empty());
    const auto manifest = Json::parse(terrain::CaveSocketManifest(*route));
    const auto evidence = Json::parse(terrain::CaveRouteManifest(*route));
    EXPECT_EQ(manifest.at("opening_key"), evidence.at("opening_key"));
    EXPECT_FALSE(manifest.contains("nodes"));
    EXPECT_FALSE(manifest.contains("seed"));
    EXPECT_FALSE(manifest.contains("opening_m"));
    const auto& clearance = manifest.at("clearance");
    EXPECT_FLOAT_EQ(clearance.at("height_m").get<float>(), 2.7f);
    EXPECT_FLOAT_EQ(clearance.at("radius_m").get<float>(), 0.4f);
    EXPECT_EQ(clearance.at("keep_clear_base_path_m").size(), route->edges.size() * 3 + 1);
    const auto vector = [](const Json& v) {
        return Vec3(v.at(0).get<float>(), v.at(1).get<float>(), v.at(2).get<float>());
    };
    const auto& frames = manifest.at("local_sockets");
    ASSERT_EQ(frames.size(), route->sockets.size());
    for (const auto& frame : frames) {
        const auto& socket = route->sockets.at(frame.at("id").get<std::size_t>());
        const auto x = vector(frame.at("x"));
        const auto y = vector(frame.at("y"));
        const auto z = vector(frame.at("z"));
        EXPECT_NEAR(glm::length(x), 1.f, 0.0001f);
        EXPECT_NEAR(glm::distance(glm::cross(x, y), z), 0.f, 0.0001f);
        EXPECT_EQ(y, socket.normal);
        EXPECT_NEAR(
            glm::distance(vector(frame.at("origin_m")) + Vec3(origin), socket.floor), 0.f, 0.001f);
        for (const auto& node : route->nodes)
            EXPECT_GE(glm::distance(node.floor, socket.floor), 1.f);
    }
}

TEST(AtlasCaveRoute, OneCubePerStepAndStaleDepth) {
    Surveys worker;
    const IVec3 origin{-16, -8, -16};
    auto world = Tunnel(false);
    auto view = Collision(*world, origin);
    auto& survey = worker.survey;
    ASSERT_TRUE(survey.schedule(worker.jobs, 1, *world, *view, origin));
    EXPECT_FALSE(survey.schedule(worker.jobs, 2, *world, *view, origin));
    FloodExit(*world, 1200);
    EXPECT_EQ(worker.finish(*world, *view), nullptr);
    EXPECT_FALSE(survey.schedule(worker.jobs, 1, *world, *view, origin));
    view->frozen = false;
    EXPECT_FALSE(survey.schedule(worker.jobs, 2, *world, *view, origin));
    view->frozen = true;
    --view->column_count;
    EXPECT_FALSE(survey.schedule(worker.jobs, 2, *world, *view, origin));
    ++view->column_count;
    ASSERT_TRUE(survey.schedule(worker.jobs, 2, *world, *view, origin));
    const auto wet = worker.finish(*world, *view);
    ASSERT_NE(wet, nullptr);
    Scenic(*wet);
}

// Prefer funnels deep enough to intersect the noise field with a dry,
// gently descending approach. The catalogue itself does no volume sampling.
std::vector<Sampler::SurfaceBreakInfo> Catalogue(const Sampler& world) {
    std::vector<Sampler::SurfaceBreakInfo> openings;
    for (int z = -128; z < 128; ++z) {
        for (int x = -128; x < 128; ++x) {
            const auto opening = world.SurfaceBreakInCell(x, z);
            if (opening.found && !opening.shaft && opening.depth >= 10 && opening.depth <= 24 &&
                opening.radius <= 32 && opening.depth <= 0.9f * opening.radius)
                openings.push_back(opening);
        }
    }
    std::stable_sort(openings.begin(), openings.end(), [](const auto& a, const auto& b) {
        return a.x * a.x + a.z * a.z < b.x * b.x + b.z * b.z;
    });
    return openings;
}

bool Approach(const Sampler& world, const Sampler::SurfaceBreakInfo& opening, IVec3& origin) {
    const float centre = world.GetTerrainHeightAt(opening.x, opening.z);
    const int reach = static_cast<int>(std::ceil(opening.radius));
    float best = 0;
    bool found = false;
    for (const auto& dir : std::array<Luminumbra::IVec2, 4>{{{1, 0}, {0, 1}, {-1, 0}, {0, -1}}}) {
        const int x = static_cast<int>(std::floor(opening.x));
        const int z = static_cast<int>(std::floor(opening.z));
        const float rimX = static_cast<float>(x + reach * dir.x);
        const float rimZ = static_cast<float>(z + reach * dir.y);
        const float rim = world.GetTerrainHeightAt(rimX, rimZ);
        if (rim < world.WaterLevelAt(rimX, rimZ))
            continue;
        const float drop = rim - centre + opening.depth;
        const float score = std::abs(drop - 0.6f * opening.radius);
        if (!found || score < best) {
            best = score;
            found = true;
            const int offset = std::max(0, reach - 14);
            origin = {x - 16 + dir.x * offset,
                      static_cast<int>(std::ceil(rim)) - 27,
                      z - 16 + dir.y * offset};
        }
    }
    return found;
}

void CheckHandoff(const Sampler& world, const Route& route) {
    for (const auto& node : route.nodes) {
        const float h = world.GetTerrainHeightAt(node.floor.x, node.floor.z);
        for (float dy : {0.f, 1.3f, 2.7f}) {
            const Vec3 p = node.floor + Vec3(0, dy, 0);
            const auto nearDensity = world.get_density_at_from_precalculated(p, h);
            ASSERT_TRUE(std::isfinite(nearDensity));
            for (auto mode : {terrain::FarCaveMode::BandLimited, terrain::FarCaveMode::BoxFiltered})
                for (const auto pitch : {4u, 8u})
                    EXPECT_EQ(world.SamplePristineFarDensity(p, h, pitch, mode), nearDensity);
        }
    }
}

void Qualify(const char* name, int seed) {
    SCOPED_TRACE(::testing::Message() << name << " seed " << seed);
    const auto preset = Luminumbra::world::LoadTerrainPreset(
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets" /
        (std::string(name) + ".json"));
    ASSERT_TRUE(preset.ok);
    auto world = std::make_unique<Sampler>(nullptr, nullptr, preset.params, seed);
    Surveys worker;
    const auto openings = Catalogue(*world);
    ASSERT_FALSE(openings.empty());
    int cubes = 0;
    for (const auto& opening : openings) {
        IVec3 origin{};
        if (!Approach(*world, opening, origin))
            continue;
        SCOPED_TRACE(::testing::Message()
                     << "window " << origin.x << " " << origin.y << " " << origin.z);
        ++cubes;
        auto view = Collision(*world, origin);
        const auto route = worker.run(*world, *view, origin);
        if (route->access == Access::Walkable) {
            CheckWalk(*world, *view, *route);
            CheckHandoff(*world, *route);
            const auto graph = terrain::CaveRouteManifest(*route);
            const auto coords = Sampler::world_to_chunk_coords(route->nodes.back().floor);
            // Start cold so rebuilding in reverse cannot reuse the first layer cache.
            auto handoff = std::make_unique<Sampler>(nullptr, nullptr, preset.params, seed);
            auto coarse = std::make_shared<Chunk>(coords);
            handoff->GenerateChunkData(*coarse, 2);
            ASSERT_TRUE(coarse->sdf_data.empty());
            ASSERT_TRUE(handoff->adopt_streamed_chunk(coarse));
            auto farView = Collision(*handoff, origin, true);
            EXPECT_EQ(terrain::CaveRouteManifest(*worker.run(*handoff, *farView, origin)), graph);
            handoff->GenerateChunkData(*coarse, 1);
            ASSERT_FALSE(coarse->sdf_data.empty());
            auto nearView = Collision(*handoff, origin);
            EXPECT_EQ(terrain::CaveRouteManifest(*worker.run(*handoff, *nearView, origin)), graph);
            const auto digest = Luminumbra::Core::Fnv1a64(
                graph.data(), graph.size(), Luminumbra::Core::kFnv1a64StandardBasis);
            ::testing::Test::RecordProperty("graph_digest", std::to_string(digest));
            ::testing::Test::RecordProperty("surveyed_cubes", cubes);
            ::testing::Test::RecordProperty("route_m", std::to_string(route->round_trip_metres()));
            ::testing::Test::RecordProperty("opening_m", Json::parse(graph).at("opening_m").dump());
            ::testing::Test::RecordProperty("preset_hash", preset.preset_content_hash);
            ::testing::Test::RecordProperty("collision", std::to_string(route->collision));
            return;
        }
        if (cubes == 192)
            break;
    }
    FAIL() << "No dry roofed return in " << cubes << " cubes for " << name << " seed " << seed;
}

TEST(AtlasCaveRoute, Caverns424242) {
    Qualify("caverns", 424242);
}
TEST(AtlasCaveRoute, Caverns8675309) {
    Qualify("caverns", 8675309);
}
TEST(AtlasCaveRoute, Caverns1337) {
    Qualify("caverns", 1337);
}
TEST(AtlasCaveRoute, Dense424242) {
    Qualify("cave_dense", 424242);
}
TEST(AtlasCaveRoute, Dense8675309) {
    Qualify("cave_dense", 8675309);
}
TEST(AtlasCaveRoute, Dense1337) {
    Qualify("cave_dense", 1337);
}
} // namespace
