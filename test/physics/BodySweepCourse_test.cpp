// Body sweeps and supported motion on analytic courses.
//
// Two detectors, each paired with the old seam or a broken model kept here as
// a negative assertion:
//   RelativeCast  a full-speed thin wall and a corner swept by a turning
//                 secondary shape both stop, although every end pose is clear;
//                 the toi is the earlier-rounded u16, hits order by
//                 obstruction, typed target, role and shape, and pair results
//                 do not depend on input order. Candidates come from the frozen
//                 view over the same samples the Jolt heightfield uses.
//   Support       integration, sliding, steps, slopes, moving supports, roofs
//                 and work limits on courses whose answers are analytic.
//
// Everything below uses local fixtures only: hand-built views and candidates,
// a flat synthetic world and a heightfield chunk.

#include "../fixtures/TerrainFixtureParams.h"
#include "../support/GameSessionTestWorld.h"

#include "luminumbra/core/Types.h"
#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/body/CollisionView.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/TerrainCollision.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace {

namespace body = ::luminumbra::body;
using Luminumbra::Chunk;
using Luminumbra::IVec3;
using Luminumbra::Systems::PhysicsSystem;
using Luminumbra::Systems::SHIELD_WorldSystem;

// ----- fixtures ------------------------------------------------------------------

// A standing capsule: radius 300 mm, from the feet to 1.8 m.
body::SweepShapeSet Standing() {
    body::SweepShapeSet set;
    set.count = 1;
    set.shapes[0] = {.role = 0, .index = 0, .a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    return set;
}

body::SweepCandidate Box(std::uint32_t provider,
                         body::Vec3i center,
                         body::Vec3i half,
                         std::int32_t yaw = 0,
                         std::array<std::int32_t, 3> delta = {},
                         std::int32_t delta_yaw = 0) {
    body::SweepCandidate box;
    box.kind = body::CandidateKind::Box;
    box.priority = body::Obstruction::Solid;
    box.target.kind = body::CandidateKind::Box;
    box.target.geometry = body::detail::SolidId({provider, 1, 0}, 0);
    box.origin_mm = {center.x, center.y, center.z};
    box.yaw = yaw;
    box.half_mm = half;
    box.delta_mm = delta;
    box.delta_yaw = delta_yaw;
    return box;
}

body::SweepMotion Move(std::array<std::int64_t, 3> start,
                       std::array<std::int32_t, 3> delta,
                       std::int32_t yaw = 0,
                       std::int32_t delta_yaw = 0) {
    body::SweepMotion motion;
    motion.start = {start, yaw};
    motion.delta_mm = delta;
    motion.delta_yaw = delta_yaw;
    return motion;
}

body::SweepPose PoseAt(const body::SweepMotion& motion, std::uint32_t toi) {
    body::SweepPose pose = motion.start;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        pose.position_mm[axis] +=
            body::RoundDiv(static_cast<std::int64_t>(motion.delta_mm[axis]) * toi, body::kToiOne);
    }
    pose.yaw += static_cast<std::int32_t>(
        body::RoundDiv(static_cast<std::int64_t>(motion.delta_yaw) * toi, body::kToiOne));
    return pose;
}

std::int64_t SeparationAt(const body::SweepShapeSet& shapes,
                          const body::SweepPose& pose,
                          std::span<const body::SweepCandidate> candidates,
                          std::uint32_t tick_at = 0) {
    body::SweepFault fault = body::SweepFault::None;
    const auto separation = body::Separation(shapes, pose, candidates, tick_at, fault);
    EXPECT_EQ(fault, body::SweepFault::None);
    return separation;
}

body::CastResult Cast(const body::SweepShapeSet& shapes,
                      const body::SweepMotion& motion,
                      std::span<const body::SweepCandidate> candidates) {
    body::WorkBudget budget;
    body::CastResult result;
    EXPECT_EQ(body::RelativeCast(shapes, motion, candidates, budget, result),
              body::SweepFault::None);
    return result;
}

// A hand-built frozen view of chunk (0, 0) over `heights`.
std::unique_ptr<body::PreparedCollisionView> ViewOf(const std::array<float, 289>& heights) {
    auto view = std::make_unique<body::PreparedCollisionView>();
    view->valid = true;
    view->frozen = true;
    view->generation = 1;
    view->column_count = 1;
    view->columns[0].id = Chunk::calculate_id(IVec3(0, 0, 0));
    view->columns[0].heights = heights;
    return view;
}

std::unique_ptr<SHIELD_WorldSystem> FlatWorld() {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.height_offset = 8;
    params.continental_spline = {{{-1, 0}}, {{1, 0}}};
    return std::make_unique<SHIELD_WorldSystem>(nullptr, nullptr, params, 4242);
}

struct Rig {
    Rig()
        : world(FlatWorld()) {
        physics.startup();
        physics.set_world_system(world.get());
    }
    ~Rig() {
        physics.shutdown();
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;
    std::unique_ptr<SHIELD_WorldSystem> world;
    PhysicsSystem physics;
};

body::SweepBody
BodyAt(std::uint64_t id, std::array<std::int64_t, 3> start, std::array<std::int32_t, 3> delta) {
    body::SweepBody b;
    b.key = {body::BodyKind::Avatar, id, 1};
    b.shapes = Standing();
    b.start = {start, 0};
    b.delta_mm = delta;
    return b;
}

} // namespace

TEST(BodySweepCourse, RelativeCast) {
    const auto standing = Standing();

    // 1. A 10 mm wall at full speed (30 m/s, 1 m per tick).
    {
        const std::vector<body::SweepCandidate> wall{Box(1, {650, 1000, 0}, {5, 2000, 2000})};
        const auto motion = Move({0, 0, 0}, {1000, 0, 0});
        // The old discrete seam tests the end pose only, and it is clear on the far side.
        EXPECT_GT(SeparationAt(standing, PoseAt(motion, body::kToiOne), wall), body::kContactGapMm);
        EXPECT_GT(SeparationAt(standing, motion.start, wall), body::kContactGapMm);
        const auto result = Cast(standing, motion, wall);
        ASSERT_TRUE(result.hit());
        const auto& hit = result.hits.front();
        // Analytic: the capsule surface starts 345 mm from the face and closes
        // 1000 mm per cast; the hit fires at the contact gap plus the slack.
        const std::int64_t exact =
            (345 - body::kContactGapMm - body::kDistanceSlackMm) * body::kToiOne / 1000;
        EXPECT_LE(hit.toi, exact);      // rounded earlier, never later
        EXPECT_GE(hit.toi, exact - 64); // within a millimetre of travel
        EXPECT_EQ(hit.target, wall[0].target);
        EXPECT_LT(hit.normal[0], -32000); // the face points back at the body
        EXPECT_GT(hit.closing_mm, 900);
        // The certified pose does not penetrate.
        EXPECT_GE(SeparationAt(standing, PoseAt(motion, hit.toi), wall), 0);
        // The same u16 on every repetition.
        EXPECT_EQ(Cast(standing, motion, wall).hits.front(), hit);
    }

    // 2. A relative cast: the thin wall moves through a resting body.
    {
        const std::vector<body::SweepCandidate> wall{
            Box(2, {-700, 1000, 0}, {5, 2000, 2000}, 0, {1400, 0, 0})};
        const auto motion = Move({0, 0, 0}, {0, 0, 0});
        EXPECT_GT(SeparationAt(standing, motion.start, wall, body::kToiOne), body::kContactGapMm);
        const auto result = Cast(standing, motion, wall);
        ASSERT_TRUE(result.hit());
        EXPECT_GT(result.hits.front().toi, 0);
        EXPECT_LT(result.hits.front().toi, body::kToiOne / 2);
        EXPECT_GT(result.hits.front().normal[0], 32000); // pushes the body along +X
    }

    // 3. A rotating corner: only the secondary shape sweeps through a post.
    {
        body::SweepShapeSet armed = standing;
        armed.count = 2;
        armed.shapes[1] = {
            .role = 4, .index = 1, .a = {0, 1000, 900}, .b = {0, 1000, 900}, .radius = 150};
        // At 45 degrees the arm sits at (636, 1000, 636); the post stands there.
        const std::vector<body::SweepCandidate> post{Box(3, {636, 1000, 636}, {50, 1000, 50})};
        const auto motion = Move({0, 0, 0}, {0, 0, 0}, 0, body::kYawUnitsPerTurn / 4);
        EXPECT_GT(SeparationAt(armed, motion.start, post), body::kContactGapMm);
        EXPECT_GT(SeparationAt(armed, PoseAt(motion, body::kToiOne), post), body::kContactGapMm);
        EXPECT_GT(SeparationAt(standing, motion.start, post), 400); // the trunk is far away
        const auto result = Cast(armed, motion, post);
        ASSERT_TRUE(result.hit());
        const auto& hit = result.hits.front();
        EXPECT_EQ(hit.shape, 1);
        EXPECT_EQ(hit.role, 4);
        EXPECT_GT(hit.toi, body::kToiOne / 8);
        EXPECT_LT(hit.toi, body::kToiOne / 2);
        EXPECT_GE(SeparationAt(armed, PoseAt(motion, hit.toi), post), 0);

        // A rotating bar sweeps through a resting body: the obstacle's turn counts too.
        const std::vector<body::SweepCandidate> bar{
            Box(4, {0, 1000, 1200}, {1500, 50, 50}, body::kYawUnitsPerTurn / 8, {}, 23040)};
        const auto still = Move({0, 0, 0}, {0, 0, 0});
        EXPECT_GT(SeparationAt(standing, still.start, bar, 0), body::kContactGapMm);
        EXPECT_GT(SeparationAt(standing, still.start, bar, body::kToiOne), body::kContactGapMm);
        const auto swept = Cast(standing, still, bar);
        ASSERT_TRUE(swept.hit());
        EXPECT_LT(swept.hits.front().toi, body::kToiOne);
    }

    // 4. Ties order by obstruction, typed target, role and shape, in every input order.
    {
        body::SweepShapeSet twins;
        twins.count = 2;
        twins.shapes[0] = {
            .role = 3, .index = 0, .a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
        twins.shapes[1] = {
            .role = 1, .index = 1, .a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
        auto terrain_like = Box(9, {650, 1000, 0}, {5, 2000, 2000});
        terrain_like.priority = body::Obstruction::Terrain;
        std::vector<body::SweepCandidate> walls{Box(7, {650, 1000, 0}, {5, 2000, 2000}),
                                                Box(5, {650, 1000, 0}, {5, 2000, 2000}),
                                                terrain_like};
        const auto motion = Move({0, 0, 0}, {1000, 0, 0});
        const auto reference = Cast(twins, motion, walls);
        ASSERT_EQ(reference.hits.size(), 6u);
        for (const auto& hit : reference.hits) {
            EXPECT_EQ(hit.toi, reference.hits.front().toi);
        }
        // Obstruction first: the terrain-priority wall wins despite its larger provider.
        EXPECT_EQ(reference.hits[0].target, terrain_like.target);
        EXPECT_EQ(reference.hits[1].target, terrain_like.target);
        // Then the typed target: provider 5 before provider 7.
        EXPECT_EQ(reference.hits[2].target, walls[1].target);
        EXPECT_EQ(reference.hits[4].target, walls[0].target);
        // Then the own role (1 before 3), then the shape.
        EXPECT_EQ(reference.hits[2].role, 1);
        EXPECT_EQ(reference.hits[3].role, 3);
        EXPECT_EQ(reference.hits[2].shape, 1);
        std::vector<std::size_t> order{0, 1, 2};
        do {
            std::vector<body::SweepCandidate> permuted;
            for (const auto i : order) {
                permuted.push_back(walls[i]);
            }
            const auto again = Cast(twins, motion, permuted);
            EXPECT_EQ(again.hits, reference.hits);
        } while (std::next_permutation(order.begin(), order.end()));
    }

    // 5. Body pairs: the same contacts in every input order, lower key first.
    {
        std::vector<body::SweepBody> bodies{BodyAt(4, {0, 0, 0}, {600, 0, 0}),
                                            BodyAt(2, {1500, 0, 0}, {-600, 0, 0}),
                                            BodyAt(9, {0, 0, 3000}, {0, 0, -500}),
                                            BodyAt(7, {40000, 0, 0}, {0, 0, 0})};
        body::WorkBudget budget;
        body::PairResolution reference;
        ASSERT_EQ(body::ResolveBodyPairs(bodies, budget, reference), body::SweepFault::None);
        ASSERT_FALSE(reference.contacts.empty());
        EXPECT_EQ(reference.pairs_tested, 1u); // only 2 and 4 can meet; 7 and 9 stay clear
        for (const auto& contact : reference.contacts) {
            EXPECT_TRUE(std::is_lt(body::CompareKeys(contact.first, contact.second)));
        }
        EXPECT_EQ(reference.contacts.front().first.id, 2u);
        EXPECT_EQ(reference.contacts.front().second.id, 4u);
        // Two pairs meeting at the same toi order by their lower, then higher key.
        const std::vector<body::SweepBody> tied{BodyAt(14, {0, 0, 10000}, {600, 0, 0}),
                                                BodyAt(12, {1500, 0, 10000}, {-600, 0, 0}),
                                                BodyAt(4, {0, 0, 0}, {600, 0, 0}),
                                                BodyAt(2, {1500, 0, 0}, {-600, 0, 0})};
        body::WorkBudget tie_budget;
        body::PairResolution ties;
        ASSERT_EQ(body::ResolveBodyPairs(tied, tie_budget, ties), body::SweepFault::None);
        ASSERT_EQ(ties.contacts.size(), 2u);
        EXPECT_EQ(ties.contacts[0].hit.toi, ties.contacts[1].hit.toi);
        EXPECT_EQ(ties.contacts[0].first.id, 2u);
        EXPECT_EQ(ties.contacts[1].first.id, 12u);
        std::vector<std::size_t> order{0, 1, 2, 3};
        do {
            std::vector<body::SweepBody> permuted;
            for (const auto i : order) {
                permuted.push_back(bodies[i]);
            }
            body::WorkBudget fresh;
            body::PairResolution again;
            ASSERT_EQ(body::ResolveBodyPairs(permuted, fresh, again), body::SweepFault::None);
            EXPECT_EQ(again.contacts, reference.contacts);
            EXPECT_EQ(again.pairs_tested, reference.pairs_tested);
        } while (std::next_permutation(order.begin(), order.end()));

        // 64 neighbour pairs pass; the 65th stops with a count failure. Nine
        // overlapping bodies make 36 pairs on top of what the tick already spent.
        std::vector<body::SweepBody> crowd;
        for (std::uint64_t i = 0; i < 9; ++i) {
            crowd.push_back(BodyAt(
                100 + i,
                {static_cast<std::int64_t>(i % 3) * 100, 0, static_cast<std::int64_t>(i / 3) * 100},
                {}));
        }
        body::WorkBudget limited;
        limited.pairs.accepted = body::kSweepPairBudget - 36;
        body::PairResolution all;
        EXPECT_EQ(body::ResolveBodyPairs(crowd, limited, all), body::SweepFault::None);
        EXPECT_EQ(all.pairs_tested, 36u);
        EXPECT_EQ(limited.pairs.accepted, body::kSweepPairBudget);
        body::WorkBudget one_short;
        one_short.pairs.accepted = body::kSweepPairBudget - 35;
        body::PairResolution stopped;
        EXPECT_EQ(body::ResolveBodyPairs(crowd, one_short, stopped), body::SweepFault::PairBudget);
        EXPECT_EQ(stopped.pairs_tested, 35u);
        EXPECT_EQ(one_short.pairs.rejected, 1u);
    }

    // 6. Candidates over the samples the Jolt heightfield uses.
    {
        std::array<float, 289> heights{};
        for (std::size_t z = 0; z < 17; ++z) {
            for (std::size_t x = 0; x < 17; ++x) {
                heights[z * 17 + x] =
                    2.0f + 0.25f * static_cast<float>(x) + ((x == 4 && z == 6) ? 1.5f : 0.0f);
            }
        }
        auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
        chunk->heightmap_data.assign(heights.begin(), heights.end());
        std::array<float, 289> overlay = heights;
        ASSERT_TRUE(Luminumbra::World::OverlayTerrainCollision(*chunk, overlay));
        const auto view = ViewOf(overlay);
        PhysicsSystem physics;
        physics.startup();
        ASSERT_TRUE(physics.add_chunk_collision(*chunk));
        body::CandidateSet set;
        body::WorkBudget budget;
        ASSERT_EQ(
            body::GatherCandidates(*view, {{3.0f, 0.0f, 5.0f}, {6.0f, 12.0f, 8.0f}}, set, budget),
            body::SweepFault::None);
        ASSERT_GT(set.count, 0u);
        for (std::size_t i = 1; i < set.count; ++i) {
            EXPECT_TRUE(
                std::is_lt(body::CompareTargets(set.items[i - 1].target, set.items[i].target)));
        }
        for (const auto probe : {glm::vec2(4.2f, 6.7f),
                                 glm::vec2(4.8f, 6.3f),
                                 glm::vec2(3.5f, 5.5f),
                                 glm::vec2(5.9f, 7.9f)}) {
            SCOPED_TRACE(probe.x);
            const auto jolt =
                physics.audio_raycast({probe.x, 20.0f, probe.y}, {probe.x, 0.0f, probe.y});
            ASSERT_TRUE(jolt.hit);
            body::ProbeHit hit;
            body::WorkBudget probes;
            ASSERT_EQ(body::ProbeDown(set.view(),
                                      std::llround(probe.x * 1000.0f),
                                      std::llround(probe.y * 1000.0f),
                                      20000,
                                      0,
                                      0,
                                      probes,
                                      hit),
                      body::SweepFault::None);
            ASSERT_TRUE(hit.hit);
            EXPECT_NEAR(static_cast<double>(hit.y_mm) / 1000.0, jolt.hit_point.y, 2e-2);
            EXPECT_GT(hit.normal[1], 0);
        }
        physics.shutdown();

        // Outside the admitted columns the gather blocks instead of guessing.
        body::CandidateSet outside;
        EXPECT_EQ(body::GatherCandidates(
                      *view, {{15.0f, 0.0f, 5.0f}, {17.0f, 12.0f, 6.0f}}, outside, budget),
                  body::SweepFault::UnknownGeometry);
        EXPECT_EQ(outside.count, 0u);
    }

    // 7. The live wrapper: solid descriptors become analytic boxes, not Jolt bodies,
    //    and registration order does not matter.
    {
        Rig first;
        Rig second;
        const body::SolidDescriptor a{
            {7, 1, 0}, {10, 9, 10}, {2, 0.5f, 2}, 0.0f, body::TraversalTag::None, {1, 0, 0}, 2.0f};
        const body::SolidDescriptor b{
            {7, 1, 1}, {12, 9.5f, 10}, {1, 1, 1}, 0.5f, body::TraversalTag::None, {}, 0.0f};
        const body::SolidDescriptor distant{
            {3, 9, 0}, {2, 9, 2}, {0.5f, 0.5f, 0.5f}, 0.0f, body::TraversalTag::None, {}, 0.0f};
        for (const auto& solid : {a, b, distant}) {
            ASSERT_TRUE(first.physics.register_collision_solid(solid));
        }
        for (const auto& solid : {distant, b, a, b}) {
            ASSERT_TRUE(second.physics.register_collision_solid(solid));
        }
        const std::vector<body::OwnerRequest> owners{{1, {8.0f, 16.0f, 8.0f}}};
        const auto lease_a = first.physics.prepare_collision_view(owners, {}, 3);
        const auto lease_b = second.physics.prepare_collision_view(owners, {}, 3);
        ASSERT_TRUE(lease_a.ok());
        ASSERT_TRUE(lease_b.ok());
        const body::GatherBox box{{9.0f, 7.0f, 9.0f}, {11.0f, 10.0f, 11.0f}};
        body::CandidateSet early;
        body::WorkBudget budget;
        EXPECT_EQ(first.physics.gather_sweep_candidates(lease_a.lease, box, early, budget),
                  body::SweepFault::UnknownGeometry);
        ASSERT_EQ(first.physics.freeze_collision_view(lease_a.lease), body::Refusal::None);
        ASSERT_EQ(second.physics.freeze_collision_view(lease_b.lease), body::Refusal::None);
        body::CandidateSet set_a;
        body::CandidateSet set_b;
        ASSERT_EQ(first.physics.gather_sweep_candidates(lease_a.lease, box, set_a, budget),
                  body::SweepFault::None);
        ASSERT_EQ(second.physics.gather_sweep_candidates(lease_b.lease, box, set_b, budget),
                  body::SweepFault::None);
        ASSERT_EQ(set_a.count, set_b.count);
        for (std::size_t i = 0; i < set_a.count; ++i) {
            EXPECT_EQ(set_a.items[i], set_b.items[i]);
        }
        std::size_t boxes = 0;
        for (const auto& candidate : set_a.view()) {
            if (candidate.kind != body::CandidateKind::Box) {
                EXPECT_EQ(candidate.priority, body::Obstruction::Terrain);
                continue;
            }
            ++boxes;
            EXPECT_NE(candidate.target.geometry.primary, 3u); // the distant solid stays out
            if (candidate.target.geometry.subshape == 0) {
                EXPECT_EQ(candidate.origin_mm, (std::array<std::int64_t, 3>{10000, 9000, 10000}));
                EXPECT_EQ(candidate.half_mm, (body::Vec3i{2001, 501, 2001}));
                EXPECT_EQ(candidate.delta_mm, (std::array<std::int32_t, 3>{33, 0, 0}));
                EXPECT_EQ(candidate.delta_yaw, 978); // 2 rad/s over a 30 Hz tick
            }
        }
        EXPECT_EQ(boxes, 2u);
        // A stale lease blocks.
        ASSERT_TRUE(first.physics.prepare_collision_view(owners, {}, 4).ok());
        body::CandidateSet stale;
        EXPECT_EQ(first.physics.gather_sweep_candidates(lease_a.lease, box, stale, budget),
                  body::SweepFault::UnknownGeometry);
    }

    // 8. The fixed-point trigonometry and rig compile.
    {
        const auto quarter = body::RotationOf(body::kYawUnitsPerTurn / 4);
        EXPECT_EQ(quarter.c, 0);
        EXPECT_EQ(quarter.s, body::kQ30One);
        const auto eighth = body::RotationOf(body::kYawUnitsPerTurn / 8);
        EXPECT_NEAR(static_cast<double>(eighth.c) / body::kQ30One, std::sqrt(0.5), 1e-8);
        EXPECT_NEAR(static_cast<double>(eighth.s) / body::kQ30One, std::sqrt(0.5), 1e-8);
        const auto rotated = body::RotateYaw(quarter, {1000, 5, 0});
        EXPECT_EQ(rotated, (body::Vec3i{0, 5, -1000}));
        EXPECT_EQ(body::UnrotateYaw(quarter, rotated), (body::Vec3i{1000, 5, 0}));

        body::RigGeometry rig;
        rig.roles.resize(2);
        rig.roles[0].local.position = {0, 900'000, 0};
        rig.roles[1].parent = 0;
        rig.roles[1].local.position = {0, 0, 400'000};
        rig.stances.resize(1);
        body::RigShape trunk;
        trunk.kind = body::ShapeKind::Capsule;
        trunk.role = 0;
        trunk.dimensions = {300'000, 600'000, 0};
        body::RigShape shield;
        shield.kind = body::ShapeKind::Box;
        shield.role = 1;
        shield.dimensions = {300'000, 400'000, 40'000};
        body::RigShape sensor = trunk;
        sensor.sensor = true;
        rig.stances[0].shapes = {trunk, sensor, shield};
        body::SweepShapeSet compiled;
        ASSERT_EQ(body::CompileShapeSet(rig, 0, compiled), body::SweepFault::None);
        ASSERT_EQ(compiled.count, 2u);
        EXPECT_EQ(compiled.shapes[0].a, (body::Vec3i{0, 300, 0}));
        EXPECT_EQ(compiled.shapes[0].b, (body::Vec3i{0, 1500, 0}));
        EXPECT_EQ(compiled.shapes[0].radius, 300);
        EXPECT_EQ(compiled.shapes[1].a, (body::Vec3i{0, 500, 400}));
        EXPECT_EQ(compiled.shapes[1].b, (body::Vec3i{0, 1300, 400}));
        EXPECT_GE(compiled.shapes[1].radius, 303); // contains the box's 300 x 40 section
        EXPECT_EQ(compiled.shapes[1].role, 1);
        rig.stances[0].shapes.assign(9, trunk);
        EXPECT_EQ(body::CompileShapeSet(rig, 0, compiled), body::SweepFault::ShapeBudget);
    }
}
