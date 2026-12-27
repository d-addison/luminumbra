#include "../fixtures/TerrainFixtureParams.h"
#include "../support/SystemConfigVariants.h"
#include "../support/UniqueTempPath.h"
#include "body/BodyStep.h"
#include "body/CollisionView.h"
#include "net/LockstepSession.h"
#include "persistence/WorldSaveService.h"
#include "replay/ReplayStream.h"
#include "systems/PhysicsSystem.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/TerrainCollision.h"
#include "world/TerrainPresetLoader.h"
#include "world/WorldStreamingState.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <filesystem>
#include <memory>
#include <string>

namespace {
namespace body = luminumbra::body;
using Luminumbra::Vec3;
using Luminumbra::Systems::PhysicsSystem;
using Luminumbra::Systems::SHIELD_WorldSystem;

struct Probe {
    const char* preset;
    int seed;
    int dry;
};

TEST(CaveCollision, RoofedFloorProbe) {
    for (const Probe probe : {Probe{"caverns", 424242, 0},
                              Probe{"caverns", 8675309, 102},
                              Probe{"caverns", 1337, 15},
                              Probe{"cave_dense", 424242, 0},
                              Probe{"cave_dense", 8675309, 23},
                              Probe{"cave_dense", 1337, 10}}) {
        SCOPED_TRACE(::testing::Message() << probe.preset << " " << probe.seed);
        const auto preset = Luminumbra::world::LoadTerrainPreset(
            std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets" /
            (std::string(probe.preset) + ".json"));
        ASSERT_TRUE(preset.ok);
        auto world =
            std::make_unique<SHIELD_WorldSystem>(nullptr, nullptr, preset.params, probe.seed);
        const auto opening = world->FindLargestSurfaceBreak(0, 0, 768);
        ASSERT_TRUE(opening.found);
        const float cx = std::floor(opening.x);
        const float cz = std::floor(opening.z);
        const float base = std::floor(world->GetTerrainHeightAt(cx, cz)) - 28;
        PhysicsSystem physics;
        physics.startup();
        physics.set_world_system(world.get());
        const std::array<body::OwnerRequest, 1> owners{{{1, {cx, base + 16, cz}}}};
        const auto outcome = physics.prepare_collision_view(owners, {}, 1);
        ASSERT_TRUE(outcome.ok());
        ASSERT_EQ(physics.freeze_collision_view(outcome.lease), body::Refusal::None);
        const auto* view = physics.collision_view(outcome.lease);
        ASSERT_NE(view, nullptr);
        int dry = 0;
        int supported = 0;
        for (int dz = -16; dz <= 16; ++dz) {
            for (int dx = -16; dx <= 16; ++dx) {
                const float x = cx + static_cast<float>(dx);
                const float z = cz + static_cast<float>(dz);
                const float height = world->GetTerrainHeightAt(x, z);
                bool roof = false;
                int air = 0;
                for (int i = 64; i >= 0; --i) {
                    const float y = base + static_cast<float>(i) * 0.5f;
                    if (world->get_density_at_from_precalculated({x, y, z}, height) >= 0) {
                        ++air;
                        continue;
                    }
                    const Vec3 feet{x, y + 0.5f, z};
                    if (roof && air >= 7 && !world->IsUnderwater(feet) &&
                        !world->IsUnderwater(feet + Vec3(0, 2.6f, 0))) {
                        ++dry;
                        const auto support = body::SampleSupport(*view, feet, 0.7f);
                        if (support.status == body::SupportStatus::Supported &&
                            std::abs(support.point.y - feet.y) <= 0.7f) {
                            ++supported;
                        }
                    }
                    roof = true;
                    air = 0;
                }
            }
        }
        RecordProperty(std::string(probe.preset) + "_" + std::to_string(probe.seed), supported);
        EXPECT_EQ(dry, probe.dry);
        EXPECT_EQ(supported, probe.dry);
    }
}

TEST(CaveCollision, PinnedCavernsWalk) {
    const auto preset = Luminumbra::world::LoadTerrainPreset(
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/caverns.json");
    ASSERT_TRUE(preset.ok);
    auto world = std::make_unique<SHIELD_WorldSystem>(nullptr, nullptr, preset.params, 8675309);
    world->set_durable_residency(true);
    PhysicsSystem physics;
    physics.startup();
    physics.set_world_system(world.get());
    const Vec3 start{-269.f, -20.5f, -672.f};
    ASSERT_TRUE(physics.create_player_controller(start));
    ASSERT_TRUE(physics.prepare_simulation_collisions({}, 1));
    for (int i = 0; i < 30; ++i)
        physics.update_player({}, false, 0, 1.0f / 60);
    ASSERT_TRUE(physics.is_player_grounded());
    const auto initial = physics.get_player_position();
    float outbound_x = initial.x;
    for (float speed : {3.f, -3.f}) {
        for (int i = 0; i < 115; ++i) {
            physics.update_player({speed, 0, 0}, false, 0, 1.0f / 60);
            const auto p = physics.get_player_position();
            ASSERT_TRUE(physics.is_player_grounded())
                << i << " " << p.x << " " << p.y << " " << p.z;
            ASSERT_FALSE(world->IsUnderwater(p));
            ASSERT_FALSE(world->IsUnderwater(p + Vec3(0, 2.6f, 0)));
            const float height = world->GetTerrainHeightAt(p.x, p.z);
            bool roof = false;
            for (int sample = 6; sample <= 128 && !roof; ++sample) {
                const auto above = p + Vec3(0, static_cast<float>(sample) * 0.5f, 0);
                roof = world->get_density_at_from_precalculated(above, height) < 0;
            }
            ASSERT_TRUE(roof) << i << " " << p.x << " " << p.y << " " << p.z;
        }
        const auto pos = physics.get_player_position();
        RecordProperty(speed > 0 ? "outbound_x" : "returned_x", std::to_string(pos.x));
        if (speed > 0) {
            outbound_x = pos.x;
            EXPECT_GT(outbound_x - initial.x, 5.f);
        } else {
            EXPECT_GT(outbound_x - pos.x, 5.f);
            EXPECT_LT(glm::distance(pos, initial), 1.f);
        }
    }
}

using Luminumbra::Chunk;
using Luminumbra::IVec3;
using Luminumbra::Persistence::WorldSaveService;

auto FlatCaveWorld(bool regional) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.height_offset = 12.5f;
    params.continental_spline = {{{-1, 0}}, {{1, 0}}};
    params.caves_enabled = false;
    auto world = std::make_unique<SHIELD_WorldSystem>(nullptr, nullptr, params, 4242);
    world->set_durable_residency(regional);
    return world;
}

auto Tunnel(SHIELD_WorldSystem& world) {
    auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
    world.GenerateChunkData(*chunk);
    for (std::size_t z = 1; z < 16; ++z)
        for (std::size_t y = 4; y <= 9; ++y)
            for (std::size_t x = 1; x < 16; ++x)
                chunk->sdf_data[x + 17 * (y + 17 * z)] = 1;
    chunk->mark_voxel_data_dirty();
    return chunk;
}

const body::PreparedCollisionView& Freeze(PhysicsSystem& physics, std::uint64_t tick) {
    const std::array<body::OwnerRequest, 1> owners{{{1, {8, 5, 8}}}};
    const auto outcome = physics.prepare_collision_view(owners, {}, tick);
    if (!outcome.ok() || physics.freeze_collision_view(outcome.lease) != body::Refusal::None)
        throw std::runtime_error("Collision preparation refused");
    const auto* view = physics.collision_view(outcome.lease);
    if (!view)
        throw std::runtime_error("Missing collision view");
    return *view;
}

TEST(CaveCollision, BuriedEditInvalidatesContactsAndReloadRestoresBits) {
    for (bool regional : {false, true}) {
        SCOPED_TRACE(regional);
        auto world = FlatCaveWorld(regional);
        auto chunk = Tunnel(*world);
        Luminumbra::WorldStreamingState disk;
        ASSERT_TRUE(disk.insert_chunk(chunk));
        const auto dir = Luminumbra::TestSupport::CreateUniqueTempDirectory("cave_collision_");
        ASSERT_TRUE(WorldSaveService{}.save_world(disk, dir));
        ASSERT_TRUE(world->adopt_streamed_chunk(chunk));
        PhysicsSystem physics;
        physics.startup();
        physics.set_world_system(world.get());
        ASSERT_TRUE(physics.add_chunk_collision(*chunk));
        const Vec3 from{8.25f, 6, 8.25f};
        const Vec3 to{8.25f, 0, 8.25f};
        const auto& view = Freeze(physics, 7);
        const auto hash = view.content_hash;
        const auto contact = body::SampleSupport(view, from);
        const auto ray = physics.audio_raycast(from, to);
        EXPECT_TRUE(ray.hit);
        EXPECT_EQ(contact.status, body::SupportStatus::Supported);
        EXPECT_NEAR(contact.point.y, ray.hit_point.y, 0.002f);
        const auto work = world->simulation_collision_layer_rebuilds();
        EXPECT_EQ(Freeze(physics, 8).content_hash, hash);
        EXPECT_EQ(world->simulation_collision_layer_rebuilds(), work);
        ASSERT_GT(world->EditTerrainVoxel({8, 3, 8}, 2, false, &physics), 0);
        const auto& dug = Freeze(physics, 8);
        EXPECT_NE(dug.content_hash, hash);
        EXPECT_EQ(world->simulation_collision_layer_rebuilds(), work + 1);
        EXPECT_LT(body::SampleSupport(dug, from).point.y, contact.point.y - 1);
        const auto removed = physics.audio_raycast(from, to);
        EXPECT_TRUE(removed.hit);
        EXPECT_LT(removed.hit_point.y, ray.hit_point.y - 1);
        ASSERT_GT(world->EditTerrainVoxel({8, 3, 8}, 2, true, &physics), 0);
        EXPECT_GT(body::SampleSupport(Freeze(physics, 8), from).point.y, contact.point.y);
        physics.shutdown();

        auto restored = FlatCaveWorld(regional);
        auto saved = WorldSaveService::read_chunk(dir, {0, 0, 0}).chunk;
        ASSERT_NE(saved, nullptr);
        ASSERT_TRUE(restored->adopt_streamed_chunk(saved));
        PhysicsSystem replay;
        replay.startup();
        replay.set_world_system(restored.get());
        ASSERT_TRUE(replay.add_chunk_collision(*saved));
        const auto& loaded = Freeze(replay, 9);
        EXPECT_EQ(loaded.content_hash, hash);
        const auto support = body::SampleSupport(loaded, from);
        EXPECT_EQ(support.id, contact.id);
        EXPECT_EQ(support.point, contact.point);
        EXPECT_EQ(replay.audio_raycast(from, to).hit_point, ray.hit_point);
        std::filesystem::remove_all(dir);
    }
}

TEST(CaveCollision, StandaloneEditedRoofBlocksStanding) {
    for (bool attached : {false, true}) {
        auto world = FlatCaveWorld(false);
        auto chunk = Tunnel(*world);
        for (std::size_t z = 1; z < 16; ++z)
            for (std::size_t y = 6; y <= 9; ++y)
                for (std::size_t x = 1; x < 16; ++x)
                    chunk->sdf_data[x + 17 * (y + 17 * z)] = -0.1f;
        PhysicsSystem physics;
        physics.startup();
        if (attached)
            physics.set_world_system(world.get());
        ASSERT_TRUE(physics.add_chunk_collision(*chunk));
        ASSERT_TRUE(physics.create_player_controller({8, 4, 8}));
        ASSERT_TRUE(physics.set_player_crouched(true));
        EXPECT_FALSE(physics.player_has_space_to_stand());
        EXPECT_FALSE(physics.set_player_crouched(false));
    }
}

TEST(CaveCollision, RoofUndersidesAndWaterDoNotSupportFeet) {
    auto world = FlatCaveWorld(true);
    auto chunk = Tunnel(*world);
    ASSERT_TRUE(world->adopt_streamed_chunk(chunk));
    PhysicsSystem physics;
    physics.startup();
    physics.set_world_system(world.get());
    const auto& view = Freeze(physics, 1);
    const auto hash = view.content_hash;
    body::GeometryGather gather;
    body::GatherGeometry(view, {{7.5f, 8, 7.5f}, {8.5f, 11, 8.5f}}, gather);
    EXPECT_FALSE(gather.blocked());
    EXPECT_FALSE(gather.triangles.empty());
    for (const auto& t : gather.triangles)
        EXPECT_LT(glm::cross(t.b - t.a, t.c - t.a).y, 0);
    const Vec3 feet{8, 4, 8};
    EXPECT_FALSE(world->IsUnderwater(feet));
    chunk->current_water_resolution.store(16);
    chunk->water_bed_mm.assign(256, 3000);
    chunk->water_depth_mm.assign(256, 4000);
    chunk->has_water_sim.store(true);
    EXPECT_TRUE(world->IsUnderwater(feet));
    EXPECT_TRUE(world->IsUnderwater(feet + Vec3(0, 2.6f, 0)));
    const auto& wet = Freeze(physics, 2);
    EXPECT_EQ(wet.content_hash, hash);
    EXPECT_EQ(body::SampleSupport(wet, feet).status, body::SupportStatus::Supported);
    EXPECT_LT(body::SampleSupport(wet, {8, 8, 8}).point.y, 4);
    EXPECT_EQ(body::SampleSupport(wet, {8, 14, 8}).point.y, 12.5f);
    EXPECT_TRUE(body::OutsideTerrain(wet, feet));
    EXPECT_FALSE(body::OutsideTerrain(wet, {8, 11, 8}));
    EXPECT_TRUE(body::OutsideTerrain(wet, {8, 14, 8}));
}

namespace net = Luminumbra::Net;
namespace replay = Luminumbra::Replay;

// A fixed 30 Hz body driver. The recorded peer and the replaying peer each
// build their own frozen view and consume a one-byte movement direction.
struct TunnelWalker {
    const body::PreparedCollisionView& view;
    body::BodyState state{};
    body::SweepShapeSet capsule{};

    explicit TunnelWalker(const body::PreparedCollisionView& collision)
        : view(collision) {
        state.position_mm = {5000, 4000, 8000};
        capsule.count = 1;
        capsule.shapes[0].a = {0, 400, 0};
        capsule.shapes[0].b = {0, 2200, 0};
        capsule.shapes[0].radius = 400;
    }

    bool step(const std::vector<std::uint8_t>& command) {
        if (command.size() != 1)
            return false;
        state.velocity_mm_s[0] = command[0] == 0 ? 0 : (command[0] == 1 ? 3000 : -3000);
        body::CandidateSet candidates;
        body::WorkBudget work;
        const float x = static_cast<float>(state.position_mm[0]) / 1000;
        if (body::GatherCandidates(view, {{x - 1, 3, 7}, {x + 1, 8, 9}}, candidates, work) !=
            body::SweepFault::None)
            return false;
        body::MotionResult result;
        return body::IntegrateAndConstrain(state, capsule, {}, candidates, {}, work, result) ==
               body::SweepFault::None;
    }

    net::HashMsg checkpoint(std::uint64_t tick) const {
        const auto terrain = replay::Fnv1a64Hex(std::to_string(view.content_hash));
        const auto pose = body::DefaultPoseDigest({}, state, body::PoseBoundary::End);
        const auto entities = replay::Fnv1a64Hex(std::to_string(pose) + "|" +
                                                 std::to_string(state.support.support_id));
        const auto water = replay::Fnv1a64Hex("dry");
        return {tick, replay::Fnv1a64Hex(terrain + water + entities), terrain, water, entities};
    }
};

TEST(CaveCollision, BodyReplaysEachContactThroughLockstep) {
    const Luminumbra::TestSupport::ScopedTempFile file("layer_walk_", ".lrec1");
    const auto path = file.Path().string();
    net::LockstepConfig config;
    config.seed = 4242;
    config.system_config_identity = Luminumbra::world::GameSession{}.SystemConfigIdentity();
    config.preset_content_hash = Luminumbra::TestSupport::PresetIdentityFixtureHash();
    config.hash_cadence_ticks = 1;
    constexpr std::uint64_t ticks = 140;
    // 60 ticks each way at 3 m/s, 100 mm per tick, over a flat floor and clear
    // of the walls: the edges between floor triangles must take nothing.
    constexpr std::int64_t start_x = 5000;
    constexpr std::int64_t far_x = start_x + 60 * 100;
    {
        auto world = FlatCaveWorld(true);
        ASSERT_TRUE(world->adopt_streamed_chunk(Tunnel(*world)));
        PhysicsSystem physics;
        physics.startup();
        physics.set_world_system(world.get());
        TunnelWalker walker(Freeze(physics, 1));
        replay::ReplayWriter writer;
        replay::ReplayHeader header;
        header.seed = config.seed;
        header.seed_string = std::to_string(config.seed);
        header.preset = config.preset;
        header.start_world_hash = walker.checkpoint(0).world_hash;
        header.system_config_identity = config.system_config_identity;
        header.preset_content_hash = config.preset_content_hash;
        ASSERT_TRUE(writer.Open(path, header));
        for (std::uint64_t tick = 1; tick <= ticks; ++tick) {
            const std::uint8_t direction = tick <= 20 ? 0 : (tick <= 80 ? 1 : 2);
            writer.RecordInput(tick, {direction});
            ASSERT_TRUE(walker.step({direction}));
            if (tick >= 20) {
                ASSERT_EQ(walker.state.support.kind, body::SupportKind::Terrain) << tick;
            }
            if (tick == 80) {
                EXPECT_EQ(walker.state.position_mm[0], far_x);
            }
            writer.RecordCheckpoint(walker.checkpoint(tick));
        }
        EXPECT_EQ(walker.state.position_mm[0], start_x);
        ASSERT_TRUE(writer.Finalize(ticks));
    }
    const auto recorded = replay::ReadReplay(path);
    if (!recorded.has_value())
        FAIL() << "Missing layer walk";
    ASSERT_EQ(recorded->inputs.size(), ticks);
    ASSERT_EQ(recorded->checkpoints.size(), ticks);
    auto world = FlatCaveWorld(true);
    ASSERT_TRUE(world->adopt_streamed_chunk(Tunnel(*world)));
    PhysicsSystem physics;
    physics.startup();
    physics.set_world_system(world.get());
    TunnelWalker replayed(Freeze(physics, 1));
    net::LockstepHooks hooks;
    hooks.user = &replayed;
    hooks.apply_and_step = [](std::uint64_t, const std::vector<std::uint8_t>& input, void* user) {
        return static_cast<TunnelWalker*>(user)->step(input);
    };
    hooks.capture_hashes = [](std::uint64_t tick, net::HashMsg& out, void* user) {
        out = static_cast<TunnelWalker*>(user)->checkpoint(tick);
    };
    auto [local, peer] = net::MakeLoopbackPair();
    net::LockstepSession session(config, local.get(), hooks);
    std::swap(config.local_client_id, config.peer_client_id);
    ASSERT_TRUE(peer->SendFrame(net::EncodeHello(net::MakeLockstepHello(config))));
    ASSERT_TRUE(session.Handshake());
    for (std::size_t i = 0; i < ticks; ++i) {
        const auto& record = recorded->inputs[i];
        ASSERT_TRUE(peer->SendFrame(net::EncodeInput({record.tick, 1, record.inputs})));
        ASSERT_TRUE(peer->SendFrame(net::EncodeHash(recorded->checkpoints[i])));
        ASSERT_EQ(session.PumpTick(ticks).outcome,
                  record.tick == ticks ? net::TickOutcome::Finished : net::TickOutcome::Advanced)
            << i;
        ASSERT_EQ(session.AdmissionStatus().confirmed_hash_tick, record.tick);
    }
    EXPECT_FALSE(session.Status().desynced);
    EXPECT_EQ(replayed.state.position_mm[0], start_x);
}

TEST(CaveCollision, LayerBudgetsRefuseExcessWithoutReplacingPublishedTerrain) {
    auto world = FlatCaveWorld(true);
    PhysicsSystem physics;
    physics.startup();
    physics.set_world_system(world.get());
    const auto original = Freeze(physics, 1).content_hash;
    EXPECT_EQ(original, physics.simulation_collision_hash());
    // Each slab has sixteen horizontal crossings, 512 triangles each.
    for (int y = 0; y >= -2; --y) {
        auto slab = std::make_shared<Chunk>(IVec3(0, y, 0));
        world->GenerateChunkData(*slab);
        for (std::size_t i = 0; i < slab->sdf_data.size(); ++i)
            slab->sdf_data[i] = (i / 17 % 17) % 2 == 0 ? 1.0f : -1.0f;
        slab->mark_voxel_data_dirty();
        ASSERT_TRUE(world->adopt_streamed_chunk(slab));
        if (y == -1) {
            const auto& view = Freeze(physics, 2);
            const auto* column = body::detail::FindColumn(view, 0, 0);
            ASSERT_NE(column, nullptr);
            ASSERT_NE(column->layers, nullptr);
            EXPECT_EQ(column->layers->facets.size(), body::TerrainLayers::kFacetBudget);
            EXPECT_LE(column->layers->facets.capacity() * sizeof(body::TerrainFacet), 458752u);
        }
    }
    const auto published = physics.simulation_collision_hash();
    EXPECT_NE(published, original);
    const std::array<Vec3, 1> anchors{{{8, 5, 8}}};
    EXPECT_FALSE(physics.prepare_simulation_collisions(anchors, 3));
    EXPECT_FALSE(physics.simulation_collisions_ready());
    EXPECT_EQ(physics.simulation_collision_hash(), published);
}

TEST(CaveCollision, ColdRestoreReadsEachSlabOnceAndReconstructsTheSameJoltMesh) {
    auto world = FlatCaveWorld(true);
    auto tunnel = Tunnel(*world);
    ASSERT_TRUE(world->adopt_streamed_chunk(tunnel));
    PhysicsSystem physics;
    physics.startup();
    physics.set_world_system(world.get());
    const auto hash = Freeze(physics, 1).content_hash;
    PhysicsSystem::SimulationTerrainState terrain;
    ASSERT_TRUE(physics.capture_simulation_terrain(terrain));
    const Vec3 from{8, 6, 8};
    const Vec3 to{8, 0, 8};
    const auto hit = physics.audio_raycast(from, to);
    ASSERT_TRUE(hit.hit);
    physics.shutdown();

    auto cold = FlatCaveWorld(true);
    int reads = 0;
    cold->set_durable_chunk_loader(
        [&](const IVec3& coords) {
            ++reads;
            EXPECT_EQ(coords, tunnel->get_coords());
            return tunnel;
        },
        {});
    cold->remember_durable_chunks({tunnel->get_coords()});
    PhysicsSystem restored;
    restored.startup();
    restored.set_world_system(cold.get());
    ASSERT_TRUE(restored.restore_simulation_terrain(terrain));
    EXPECT_EQ(restored.simulation_collision_hash(), hash);
    EXPECT_EQ(restored.audio_raycast(from, to).hit_point, hit.hit_point);
    EXPECT_EQ(Freeze(restored, 2).content_hash, hash);
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(cold->simulation_collision_layer_rebuilds(), 1u);
}

TEST(CaveCollision, RenderAdmissionDoesNotRebuildUnchangedLayers) {
    auto world = FlatCaveWorld(true);
    ASSERT_TRUE(world->adopt_streamed_chunk(Tunnel(*world)));
    PhysicsSystem physics;
    physics.startup();
    physics.set_world_system(world.get());
    const auto hash = Freeze(physics, 1).content_hash;
    const auto rebuilds = world->simulation_collision_layer_rebuilds();
    auto coarse = std::make_shared<Chunk>(IVec3(0, -1, 0));
    world->GenerateChunkData(*coarse, 2);
    ASSERT_TRUE(world->adopt_streamed_chunk(coarse));
    EXPECT_EQ(Freeze(physics, 2).content_hash, hash);
    EXPECT_EQ(world->simulation_collision_layer_rebuilds(), rebuilds);
}

TEST(CaveCollision, OpenShaftDoesNotFallBackToAnInvisibleLid) {
    auto world = FlatCaveWorld(false);
    auto chunk = Tunnel(*world);
    for (std::size_t z = 6; z <= 10; ++z)
        for (std::size_t x = 6; x <= 10; ++x)
            for (std::size_t y = 0; y <= 16; ++y)
                chunk->sdf_data[x + 17 * (y + 17 * z)] = 1;
    // A generated opening can run past the bottom of the admitted band.
    // Its original upper projection must not be used as a surface here.
    auto view = std::make_unique<body::PreparedCollisionView>();
    view->valid = view->frozen = true;
    view->column_count = 1;
    auto& column = view->columns.front();
    column.heights.fill(12.5f);
    const Chunk* slab = chunk.get();
    ASSERT_TRUE(
        Luminumbra::World::BuildTerrainLayers(std::span(&slab, 1), column.heights, column.layers));
    EXPECT_EQ(body::SampleSupport(*view, {8, 14, 8}).status, body::SupportStatus::None);
    EXPECT_TRUE(body::OutsideTerrain(*view, {8, 4, 8}));
    body::GeometryGather gather;
    body::GatherGeometry(*view, {{7.5f, 0, 7.5f}, {8.5f, 15, 8.5f}}, gather);
    EXPECT_FALSE(gather.blocked());
    EXPECT_TRUE(gather.triangles.empty());
}

TEST(CaveCollision, AvatarAndCreatureUseTheSameBuriedFloor) {
    auto world = FlatCaveWorld(true);
    ASSERT_TRUE(world->adopt_streamed_chunk(Tunnel(*world)));
    PhysicsSystem physics;
    physics.startup();
    physics.set_world_system(world.get());
    const Vec3 start{5, 5, 8};
    const auto avatar = physics.create_avatar_character(start);
    ASSERT_NE(avatar, PhysicsSystem::kInvalidAvatar);
    const auto creature = physics.create_creature_avatar(start, {}, false);
    ASSERT_TRUE(physics.prepare_simulation_collisions({}, 1));
    for (int tick = 0; tick < 180; ++tick) {
        const glm::vec2 wish{tick < 60 ? 0.0f : 3.0f, 0};
        physics.set_avatar_wish_velocity(avatar, wish);
        physics.update_avatars(1.0f / 60);
        physics.step_creature_avatar(creature, wish, 1.0f / 60);
        ASSERT_EQ(physics.get_avatar_position(avatar), physics.get_avatar_position(creature));
        if (tick >= 60) {
            ASSERT_TRUE(physics.is_avatar_grounded(avatar));
            ASSERT_TRUE(physics.is_avatar_grounded(creature));
        }
    }
    EXPECT_GT(physics.get_avatar_position(avatar).x, start.x + 5);
}
} // namespace
