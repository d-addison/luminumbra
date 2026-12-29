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
#include "luminumbra_common/body/BodyMotion.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/body/CollisionView.h"
#include "luminumbra_common/systems/PhysicsSweepGather.h"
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
#include <cstdlib>
#include <limits>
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

// ----- supported motion -----------------------------------------------------------

// A 40 m floor whose top is y = 0.
body::SweepCandidate Floor() {
    return Box(1, {0, -500, 0}, {20000, 500, 20000});
}

// A terrain face from `a` with edges `p` and `q`; the normal is p x q.
body::SweepCandidate Face(std::uint16_t cell,
                          std::uint8_t face,
                          std::array<std::int64_t, 3> a,
                          body::Vec3i p,
                          body::Vec3i q) {
    body::SweepCandidate tri;
    tri.kind = body::CandidateKind::Triangle;
    tri.priority = body::Obstruction::Terrain;
    tri.target.kind = body::CandidateKind::Triangle;
    tri.target.geometry = {.kind = body::GeometryKind::TerrainFace,
                           .face = face,
                           .cell = cell,
                           .generation = 1,
                           .subshape = 0,
                           .primary = 7};
    tri.origin_mm = a;
    tri.p = p;
    tri.q = q;
    return tri;
}

body::CandidateSet SetOf(const std::vector<body::SweepCandidate>& items) {
    body::CandidateSet set;
    body::WorkBudget budget;
    for (const auto& item : items) {
        EXPECT_EQ(body::AddCandidate(set, item, budget), body::SweepFault::None);
    }
    body::FinalizeCandidates(set);
    return set;
}

struct Ticked {
    body::SweepFault fault = body::SweepFault::None;
    body::MotionResult result;
    body::WorkBudget budget;
};

Ticked Tick(body::BodyState& state,
            const body::CandidateSet& set,
            const body::SweepShapeSet& shapes,
            body::MotionRequest request = {},
            body::WorkBudget budget = {}) {
    Ticked out;
    out.budget = budget;
    out.fault = body::IntegrateAndConstrain(
        state, shapes, request, set, body::MotionProfile{}, out.budget, out.result);
    EXPECT_EQ(out.fault, out.result.fault);
    return out;
}

// Drops a body from just above `at` until it stands.
body::BodyState SettledAt(const body::CandidateSet& set,
                          const body::SweepShapeSet& shapes,
                          std::array<std::int64_t, 3> at) {
    body::BodyState state;
    state.position_mm = at;
    for (int i = 0; i < 30 && state.support.kind == body::SupportKind::None; ++i) {
        EXPECT_EQ(Tick(state, set, shapes).fault, body::SweepFault::None);
    }
    EXPECT_NE(state.support.kind, body::SupportKind::None);
    state.velocity_mm_s = {};
    return state;
}

body::SweepPose PoseOf(const body::BodyState& state) {
    return {state.position_mm, state.yaw};
}

} // namespace

// A 10 mm wall at full speed (30 m/s, 1 m per tick).
TEST(BodySweepCourse, RelativeCastThinWallAtFullSpeed) {
    const auto standing = Standing();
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

// A relative cast: the thin wall moves through a resting body.
TEST(BodySweepCourse, RelativeCastMovingWall) {
    const auto standing = Standing();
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

// A rotating corner: only the secondary shape sweeps through a post.
TEST(BodySweepCourse, RelativeCastTurningCorner) {
    const auto standing = Standing();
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

// Ties order by obstruction, typed target, role and shape, in every input order.
TEST(BodySweepCourse, RelativeCastTieOrder) {
    body::SweepShapeSet twins;
    twins.count = 2;
    twins.shapes[0] = {.role = 3, .index = 0, .a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    twins.shapes[1] = {.role = 1, .index = 1, .a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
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

// Body pairs: the same contacts in every input order, lower key first.
TEST(BodySweepCourse, RelativeCastBodyPairs) {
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

// Candidates over the samples the Jolt heightfield uses.
TEST(BodySweepCourse, RelativeCastHeightfieldCandidates) {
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
    ASSERT_EQ(body::GatherCandidates(*view, {{3.0f, 0.0f, 5.0f}, {6.0f, 12.0f, 8.0f}}, set, budget),
              body::SweepFault::None);
    ASSERT_GT(set.count, 0u);
    for (std::size_t i = 1; i < set.count; ++i) {
        EXPECT_TRUE(std::is_lt(body::CompareTargets(set.items[i - 1].target, set.items[i].target)));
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
    EXPECT_EQ(
        body::GatherCandidates(*view, {{15.0f, 0.0f, 5.0f}, {17.0f, 12.0f, 6.0f}}, outside, budget),
        body::SweepFault::UnknownGeometry);
    EXPECT_EQ(outside.count, 0u);
}

// The live wrapper: solid descriptors become analytic boxes, not Jolt bodies,
// and registration order does not matter.
TEST(BodySweepCourse, RelativeCastLiveSolids) {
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
    EXPECT_EQ(Luminumbra::Systems::gather_sweep_candidates(
                  first.physics, lease_a.lease, box, early, budget),
              body::SweepFault::UnknownGeometry);
    ASSERT_EQ(first.physics.freeze_collision_view(lease_a.lease), body::Refusal::None);
    ASSERT_EQ(second.physics.freeze_collision_view(lease_b.lease), body::Refusal::None);
    body::CandidateSet set_a;
    body::CandidateSet set_b;
    ASSERT_EQ(Luminumbra::Systems::gather_sweep_candidates(
                  first.physics, lease_a.lease, box, set_a, budget),
              body::SweepFault::None);
    ASSERT_EQ(Luminumbra::Systems::gather_sweep_candidates(
                  second.physics, lease_b.lease, box, set_b, budget),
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
    EXPECT_EQ(Luminumbra::Systems::gather_sweep_candidates(
                  first.physics, lease_a.lease, box, stale, budget),
              body::SweepFault::UnknownGeometry);
}

// The fixed-point trigonometry and rig compile.
TEST(BodySweepCourse, RelativeCastTrigonometryAndRig) {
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
    EXPECT_EQ(compiled.shapes[1].a, (body::Vec3i{0, 900, 400}));
    EXPECT_EQ(compiled.shapes[1].b, compiled.shapes[1].a);
    EXPECT_EQ(compiled.shapes[1].half_mm, (body::Vec3i{300, 400, 40}));
    EXPECT_EQ(compiled.shapes[1].radius, 0);
    EXPECT_EQ(compiled.shapes[1].role, 1);
    rig.stances[0].shapes.assign(9, trunk);
    EXPECT_EQ(body::CompileShapeSet(rig, 0, compiled), body::SweepFault::ShapeBudget);
}

// The signed remainder: 31 mm/s for 30 ticks is exactly 31 mm either way,
// carried one millimetre at a time with the leftover kept per tick.
TEST(BodySweepCourse, SupportSignedRemainder) {
    using body::SweepFault;
    const auto standing = Standing();
    const auto floor = SetOf({Floor()});
    for (const std::int32_t speed : {31, -31}) {
        SCOPED_TRACE(speed);
        auto state = SettledAt(floor, standing, {0, 20, 0});
        const auto start = state.position_mm;
        ASSERT_EQ(state.position_residual, (std::array<std::int32_t, 3>{}));
        for (int tick = 1; tick <= 30; ++tick) {
            state.velocity_mm_s = {speed, 0, 0};
            const auto t = Tick(state, floor, standing);
            ASSERT_EQ(t.fault, SweepFault::None);
            EXPECT_TRUE(t.result.grounded);
            EXPECT_TRUE(t.result.contacts.empty());
            EXPECT_EQ(state.position_residual[0], tick < 30 ? (speed > 0 ? tick : -tick) : 0);
        }
        EXPECT_EQ(state.position_mm[0] - start[0], speed);
        EXPECT_EQ(state.position_mm[1], start[1]);
        EXPECT_EQ(state.velocity_mm_s[0], speed);
    }
}

// Checked wide arithmetic at 30 Hz, each at its last safe point and one
// past it. A refused tick names its reason and changes nothing.
TEST(BodySweepCourse, SupportCheckedArithmetic) {
    using body::SweepFault;
    const auto standing = Standing();
    const body::CandidateSet empty;
    // The largest per-cast displacement, with the largest remainder.
    constexpr auto kFastest =
        static_cast<std::int32_t>((body::kTickDivisor * (body::kSweepLocalRangeMm / 2)) + 29);
    body::BodyState state;
    state.velocity_mm_s = {kFastest, 0, -kFastest};
    ASSERT_EQ(Tick(state, empty, standing).fault, SweepFault::None);
    EXPECT_EQ(state.position_mm[0], body::kSweepLocalRangeMm / 2);
    EXPECT_EQ(state.position_mm[2], -body::kSweepLocalRangeMm / 2);
    EXPECT_EQ(state.position_residual[0], 29);
    EXPECT_EQ(state.position_residual[2], -29);
    EXPECT_EQ(state.position_mm[1], -10); // gravity: -327 / 30
    EXPECT_EQ(state.position_residual[1], -27);

    state = {};
    state.velocity_mm_s = {kFastest + 1, 0, 0};
    const auto before = state;
    EXPECT_EQ(Tick(state, empty, standing).fault, SweepFault::OutOfRange);
    EXPECT_EQ(state.position_mm, before.position_mm);
    EXPECT_EQ(state.position_residual, before.position_residual);

    // The world range: the sum may reach it, not pass it.
    state = {};
    state.position_mm = {body::kSweepWorldRangeMm - 100, 0, 0};
    state.velocity_mm_s = {3000, 0, 0};
    ASSERT_EQ(Tick(state, empty, standing).fault, SweepFault::None);
    EXPECT_EQ(state.position_mm[0], body::kSweepWorldRangeMm);

    state = {};
    state.position_mm = {body::kSweepWorldRangeMm - 99, 0, 0};
    state.velocity_mm_s = {3000, 0, 0};
    auto overflow = Tick(state, empty, standing);
    EXPECT_EQ(overflow.fault, SweepFault::ArithmeticOverflow);
    EXPECT_EQ(state.position_mm[0], body::kSweepWorldRangeMm - 99);
    EXPECT_EQ(overflow.result.passes, 0);

    // Gravity may take the velocity to the int32 floor (whose displacement
    // is then beyond one cast) but not past it.
    constexpr std::int32_t kLowest = std::numeric_limits<std::int32_t>::min();
    state = {};
    state.velocity_mm_s = {0, kLowest + body::kGravityPerTickMmS, 0};
    EXPECT_EQ(Tick(state, empty, standing).fault, SweepFault::OutOfRange);
    EXPECT_EQ(state.position_mm, (std::array<std::int64_t, 3>{}));
    state = {};
    state.velocity_mm_s = {0, kLowest + body::kGravityPerTickMmS - 1, 0};
    const auto falling = state;
    EXPECT_EQ(Tick(state, empty, standing).fault, SweepFault::ArithmeticOverflow);
    EXPECT_EQ(state.position_mm, falling.position_mm);
    EXPECT_EQ(state.velocity_mm_s, falling.velocity_mm_s);
}

// Steps: 350 mm is climbed with three clear casts; 351 mm is a wall.
TEST(BodySweepCourse, SupportSteps) {
    using body::SweepFault;
    const auto standing = Standing();
    for (const std::int64_t rise : {350, 351}) {
        SCOPED_TRACE(rise);
        const auto course = SetOf({Floor(), Box(2, {3000, rise - 500, 0}, {2000, 500, 2000})});
        auto state = SettledAt(course, standing, {640, 20, 0});
        const auto ground_y = state.position_mm[1];
        bool stepped = false;
        bool on_top = false;
        for (int tick = 0; tick < 20; ++tick) {
            state.velocity_mm_s = {3000, 0, 0};
            const auto t = Tick(state, course, standing);
            ASSERT_EQ(t.fault, SweepFault::None) << "tick " << tick;
            if (t.result.stepped) {
                EXPECT_EQ(t.result.step_casts, 3) << "tick " << tick;
                stepped = true;
            }
            on_top = on_top || (t.result.grounded && state.position_mm[1] >= rise &&
                                state.position_mm[1] <= rise + 10);
            EXPECT_GE(SeparationAt(standing, PoseOf(state), course.view(), body::kToiOne), -2)
                << "tick " << tick;
        }
        if (rise == 350) {
            EXPECT_TRUE(stepped);
            EXPECT_TRUE(on_top);
            EXPECT_GT(state.position_mm[0], 1300);
        } else {
            EXPECT_FALSE(stepped);
            EXPECT_FALSE(on_top);
            EXPECT_LE(state.position_mm[0], 700); // the capsule front at the face
            EXPECT_GE(state.position_mm[0], 690);
            EXPECT_EQ(state.position_mm[1], ground_y);
        }
    }
}

// A low edge meets the round bottom of the capsule with a walkable normal. It
// is a step, so a sprint keeps its velocity over it; under a roof that leaves
// no step headroom it is not.
TEST(BodySweepCourse, LowKerbKeepsTheSprint) {
    using body::SweepFault;
    constexpr std::int32_t kSprint = 6000;
    auto wide = Standing();
    auto narrow = Standing();
    narrow.shapes[0].a.y = 150;
    narrow.shapes[0].radius = 150;
    for (const auto& shapes : {wide, narrow}) {
        for (const std::int64_t rise : {2, 5, 10, 20, 40}) {
            for (const std::int64_t offset : {0, 37, 90, 151}) {
                SCOPED_TRACE(::testing::Message() << "radius " << shapes.shapes[0].radius
                                                  << " rise " << rise << " offset " << offset);
                const auto course =
                    SetOf({Floor(), Box(2, {2000, rise - 500, 0}, {300, 500, 2000})});
                auto state = SettledAt(course, shapes, {offset, 20, 0});
                const auto ground_y = state.position_mm[1];
                state.velocity_mm_s = {kSprint, 0, 0};
                std::int64_t top = ground_y;
                for (int tick = 0; tick < 20; ++tick) {
                    const auto x = state.position_mm[0];
                    const auto step = Tick(state, course, shapes);
                    ASSERT_EQ(step.fault, SweepFault::None);
                    EXPECT_EQ(state.velocity_mm_s[0], kSprint) << "tick " << tick;
                    EXPECT_GE(state.position_mm[0] - x, kSprint / 30 - 10) << "tick " << tick;
                    EXPECT_NE(state.support.kind, body::SupportKind::None) << "tick " << tick;
                    top = std::max(top, state.position_mm[1]);
                }
                EXPECT_NEAR(static_cast<double>(top - ground_y), static_cast<double>(rise), 2);
                EXPECT_NEAR(static_cast<double>(state.position_mm[1] - ground_y), 0, 2);
            }
        }
    }

    // The step's clearance still holds: 100 mm above the head is no headroom.
    const auto roofed = SetOf({Floor(),
                               Box(2, {2000, -480, 0}, {300, 500, 2000}),
                               Box(3, {2000, 2400, 0}, {4000, 500, 2000})});
    auto state = SettledAt(roofed, wide, {0, 20, 0});
    state.velocity_mm_s = {kSprint, 0, 0};
    for (int tick = 0; tick < 12; ++tick) {
        const auto step = Tick(state, roofed, wide);
        ASSERT_EQ(step.fault, SweepFault::None);
        EXPECT_FALSE(step.result.stepped);
    }
}

// The face of a slope is followed, never stepped.
TEST(BodySweepCourse, SlopeFaceIsNotAnEdge) {
    const auto standing = Standing();
    for (const std::int64_t rise : {400, 2000, 3900}) {
        SCOPED_TRACE(rise);
        const auto course =
            SetOf({Floor(),
                   Face(1, 0, {1000, 0, -2000}, {0, 0, 4000}, {4000, rise, 0}),
                   Face(1, 1, {1000, 0, 2000}, {4000, rise, 0}, {4000, rise, -4000})});
        auto state = SettledAt(course, standing, {0, 20, 0});
        for (int tick = 0; tick < 30; ++tick) {
            state.velocity_mm_s = {3000, 0, 0};
            const auto step = Tick(state, course, standing);
            ASSERT_EQ(step.fault, body::SweepFault::None);
            EXPECT_EQ(step.result.step_casts, 0) << "tick " << tick;
        }
        EXPECT_GT(state.position_mm[1], rise / 10);
    }
}

// Same split as the analytic ramp, under the SDF contact rules. The vertical
// riser also exercises the full capsule rise and the obstructed roof case.
TEST(BodySweepCourse, LayeredStepSlopeAndHeadroom) {
    const auto standing = Standing();
    const auto layer = [](body::SweepCandidate face) {
        face.target.geometry.generation = body::kLayerGeneration;
        return face;
    };
    for (const std::int64_t rise : {700, 701}) {
        for (bool roof : {false, true}) {
            SCOPED_TRACE(::testing::Message() << rise << " " << roof);
            std::vector<body::SweepCandidate> faces{
                Floor(),
                layer(Face(1, 0, {1000, 0, -2000}, {0, 0, 4000}, {0, rise, 0})),
                layer(Face(1, 1, {1000, 0, 2000}, {0, rise, 0}, {0, rise, -4000})),
                layer(Face(2, 0, {1000, rise, -2000}, {0, 0, 4000}, {4000, 0, 0})),
                layer(Face(2, 1, {1000, rise, 2000}, {4000, 0, 0}, {4000, 0, -4000}))};
            if (roof)
                faces.push_back(
                    layer(Face(3, 0, {-4000, 2000, -4000}, {10000, 0, 0}, {0, 0, 10000})));
            const auto course = SetOf(faces);
            auto state = SettledAt(course, standing, {640, 20, 0});
            bool climbed = false;
            for (int tick = 0; tick < 20; ++tick) {
                state.velocity_mm_s = {3000, 0, 0};
                const auto step = Tick(state, course, standing);
                ASSERT_EQ(step.fault, body::SweepFault::None);
                climbed |= step.result.stepped;
            }
            EXPECT_EQ(climbed, rise == 700 && !roof);
            EXPECT_EQ(state.position_mm[0] > 1300, rise == 700 && !roof);
        }
    }
    for (const std::int64_t rise : {4700, 4800}) {
        const auto course =
            SetOf({Floor(),
                   layer(Face(1, 0, {1000, 0, -2000}, {0, 0, 4000}, {4000, rise, 0})),
                   layer(Face(1, 1, {1000, 0, 2000}, {4000, rise, 0}, {4000, rise, -4000}))});
        auto state = SettledAt(course, standing, {0, 20, 0});
        for (int tick = 0; tick < 30; ++tick) {
            state.velocity_mm_s = {3000, 0, 0};
            ASSERT_EQ(Tick(state, course, standing).fault, body::SweepFault::None);
        }
        // A 4 m run at 50 degrees rises 4.767 m.
        EXPECT_EQ(state.position_mm[1] > 800, rise == 4700);
    }
}

// Slopes: 45 degrees is walkable (inclusive), 45.6 degrees is not and
// is never climbed by pushing into it.
TEST(BodySweepCourse, SupportSlopes) {
    using body::SweepFault;
    const auto standing = Standing();
    for (const std::int64_t rise : {4000, 4080}) {
        SCOPED_TRACE(rise);
        // A ramp from x = 1000 rising along +x over a 4 m run.
        const auto course =
            SetOf({Floor(),
                   Face(1, 0, {1000, 0, -2000}, {0, 0, 4000}, {4000, rise, 0}),
                   Face(1, 1, {1000, 0, 2000}, {4000, rise, 0}, {4000, rise, -4000})});
        EXPECT_EQ(body::Walkable(body::NormalQ15(body::Cross({0, 0, 4000}, {4000, rise, 0}))),
                  rise == 4000);
        auto state = SettledAt(course, standing, {0, 20, 0});
        std::int64_t highest = state.position_mm[1];
        for (int tick = 0; tick < 30; ++tick) {
            state.velocity_mm_s = {3000, 0, 0};
            const auto t = Tick(state, course, standing);
            ASSERT_EQ(t.fault, SweepFault::None) << "tick " << tick;
            highest = std::max(highest, state.position_mm[1]);
            EXPECT_GE(SeparationAt(standing, PoseOf(state), course.view(), body::kToiOne), -2)
                << "tick " << tick;
        }
        if (rise == 4000) {
            EXPECT_GT(highest, 800);
            EXPECT_EQ(state.support.kind, body::SupportKind::Terrain);
            EXPECT_TRUE(body::Walkable(state.support.normal));
        } else {
            // A step onto the slope is refused at its steep landing.
            EXPECT_LT(highest, 50);
            EXPECT_EQ(state.support.kind, body::SupportKind::Rigid); // still on the floor
            EXPECT_LE(state.position_mm[0], 1000);
        }
    }
}

// A roof: the up cast of a step finds it, and a posture that does not
// fit under it is refused as a whole; without the roof both are accepted.
TEST(BodySweepCourse, SupportRoof) {
    using body::SweepFault;
    const auto standing = Standing();
    const auto floor = SetOf({Floor()});
    const auto step = Box(2, {3000, -150, 0}, {2000, 500, 2000});
    const auto roof = Box(3, {0, 2500, 0}, {6000, 500, 6000}); // underside at 2000
    const auto course = SetOf({Floor(), step, roof});
    auto state = SettledAt(course, standing, {640, 20, 0});
    for (int tick = 0; tick < 10; ++tick) {
        state.velocity_mm_s = {3000, 0, 0};
        const auto t = Tick(state, course, standing);
        ASSERT_EQ(t.fault, SweepFault::None) << "tick " << tick;
        EXPECT_FALSE(t.result.stepped) << "tick " << tick;
    }
    EXPECT_LE(state.position_mm[0], 700);
    EXPECT_LT(state.position_mm[1], 50);

    body::SweepShapeSet crouched;
    crouched.count = 1;
    crouched.shapes[0] = {.role = 0, .index = 0, .a = {0, 300, 0}, .b = {0, 900, 0}, .radius = 300};
    const auto low_roof =
        SetOf({Floor(), Box(3, {0, 2000, 0}, {6000, 500, 6000})}); // underside 1500
    auto low = SettledAt(low_roof, crouched, {0, 20, 0});
    const auto before = low;
    const auto refused = Tick(low, low_roof, crouched, {.delta_yaw = 0, .expand_to = &standing});
    EXPECT_EQ(refused.fault, SweepFault::None);
    EXPECT_TRUE(refused.result.expansion_refused);
    EXPECT_FALSE(refused.result.expanded);
    EXPECT_EQ(low.position_mm, before.position_mm);
    EXPECT_EQ(refused.budget.casts.accepted, 2U); // the support cast and the fit test

    auto open = SettledAt(floor, crouched, {0, 20, 0});
    const auto accepted = Tick(open, floor, crouched, {.delta_yaw = 0, .expand_to = &standing});
    EXPECT_EQ(accepted.fault, SweepFault::None);
    EXPECT_TRUE(accepted.result.expanded);
    EXPECT_FALSE(accepted.result.expansion_refused);
}

// A moving, turning platform carries the body by its anchor: no drift
// past 2 mm and no penetration past 2 mm over 120 ticks.
TEST(BodySweepCourse, SupportMovingPlatform) {
    using body::SweepFault;
    const auto standing = Standing();
    auto platform = SetOf({Box(4, {0, -100, 0}, {3000, 100, 3000})});
    auto state = SettledAt(platform, standing, {1000, 20, 500});
    ASSERT_EQ(state.support.kind, body::SupportKind::Rigid);
    const body::Vec3i centre0{0, -100, 0};
    const body::Vec3i local = body::UnrotateYaw(
        body::RotationOf(0),
        body::Vec3i{state.position_mm[0], state.position_mm[1], state.position_mm[2]} - centre0);
    const std::array<std::int32_t, 3> delta{30, 0, -10};
    constexpr std::int32_t kTurn = 256; // one degree per tick
    auto& deck = platform.items[0];
    deck.delta_mm = delta;
    deck.delta_yaw = kTurn;
    const std::int32_t yaw0 = state.yaw;
    for (int tick = 1; tick <= 120; ++tick) {
        const auto t = Tick(state, platform, standing);
        ASSERT_EQ(t.fault, SweepFault::None) << "tick " << tick;
        EXPECT_TRUE(t.result.grounded) << "tick " << tick;
        // The platform's pose at the end of this tick starts the next.
        for (std::size_t axis = 0; axis < 3; ++axis) {
            deck.origin_mm[axis] += delta[axis];
        }
        deck.yaw = (deck.yaw + kTurn) % body::kYawUnitsPerTurn;
        const body::Vec3i centre{deck.origin_mm[0], deck.origin_mm[1], deck.origin_mm[2]};
        const body::Vec3i expected = centre + body::RotateYaw(body::RotationOf(deck.yaw), local);
        EXPECT_LE(std::llabs(state.position_mm[0] - expected.x), 2) << "tick " << tick;
        EXPECT_LE(std::llabs(state.position_mm[1] - expected.y), 2) << "tick " << tick;
        EXPECT_LE(std::llabs(state.position_mm[2] - expected.z), 2) << "tick " << tick;
        EXPECT_EQ(state.yaw, (yaw0 + tick * kTurn) % body::kYawUnitsPerTurn) << "tick " << tick;
        EXPECT_GE(SeparationAt(standing, PoseOf(state), platform.view(), 0), -2) << "tick " << tick;
    }
}

// A slab that moves reaches a body that does not, and takes it along without
// overlap and without giving it speed.
TEST(BodySweepCourse, AdvancingSolidPushesIdleBody) {
    const auto standing = Standing();
    auto scene = SetOf({Floor(), Box(5, {-600, 1000, 0}, {100, 900, 2000})});
    auto state = SettledAt(scene, standing, {0, 20, 0});
    auto& slab = scene.items[1];
    slab.delta_mm = {50, 0, 0};
    for (int tick = 1; tick <= 30; ++tick) {
        const auto t = Tick(state, scene, standing);
        ASSERT_EQ(t.fault, body::SweepFault::None) << "tick " << tick;
        EXPECT_TRUE(t.result.grounded) << "tick " << tick;
        EXPECT_GE(SeparationAt(standing, PoseOf(state), scene.view(), body::kToiOne), -2)
            << "tick " << tick;
        slab.origin_mm[0] += 50;
    }
    // The slab's face ends at 1000 and the body's radius is 300.
    EXPECT_GE(state.position_mm[0], 1300 - 2);
    EXPECT_LE(state.position_mm[0], 1300 + body::kContactGapMm + body::kDistanceSlackMm);
    EXPECT_EQ(state.velocity_mm_s[0], 0);
}

// The same slab never drives the body through a wall behind it.
TEST(BodySweepCourse, AdvancingSolidStopsAtAWall) {
    const auto standing = Standing();
    auto scene = SetOf({Floor(),
                        Box(5, {-600, 1000, 0}, {100, 900, 2000}),
                        Box(6, {600, 1000, 0}, {100, 900, 2000})});
    auto state = SettledAt(scene, standing, {0, 20, 0});
    auto& slab = scene.items[1];
    slab.delta_mm = {50, 0, 0};
    for (int tick = 1; tick <= 12; ++tick) {
        ASSERT_EQ(Tick(state, scene, standing).fault, body::SweepFault::None) << "tick " << tick;
        EXPECT_LE(state.position_mm[0], 500 - 300 + 2) << "tick " << tick;
        slab.origin_mm[0] += 50;
    }
}

// A body that falls onto a rising lift lands on it in that tick.
TEST(BodySweepCourse, RisingLiftCatchesAFall) {
    const auto standing = Standing();
    auto lift = SetOf({Box(4, {0, -100, 0}, {3000, 100, 3000})});
    body::BodyState state;
    state.position_mm = {0, 400, 0};
    auto& deck = lift.items[0];
    deck.delta_mm = {0, 20, 0};
    for (int tick = 1; tick <= 20; ++tick) {
        ASSERT_EQ(Tick(state, lift, standing).fault, body::SweepFault::None) << "tick " << tick;
        EXPECT_GE(SeparationAt(standing, PoseOf(state), lift.view(), body::kToiOne), -2)
            << "tick " << tick;
        deck.origin_mm[1] += 20;
    }
    EXPECT_EQ(state.support.kind, body::SupportKind::Rigid);
    EXPECT_GE(state.position_mm[1], 400 - 2);
    EXPECT_LE(state.position_mm[1], 400 + body::kContactGapMm + body::kDistanceSlackMm);
}

// Idle on the floor for 120 ticks: no drift, no sinking, the contact ages.
TEST(BodySweepCourse, SupportIdle) {
    using body::SweepFault;
    const auto standing = Standing();
    const auto floor = SetOf({Floor()});
    auto state = SettledAt(floor, standing, {0, 20, 0});
    const auto start = state.position_mm;
    for (int tick = 1; tick <= 120; ++tick) {
        const auto t = Tick(state, floor, standing);
        ASSERT_EQ(t.fault, SweepFault::None);
        EXPECT_TRUE(t.result.grounded);
        for (std::size_t axis = 0; axis < 3; ++axis) {
            EXPECT_LE(std::llabs(state.position_mm[axis] - start[axis]), 2) << "tick " << tick;
        }
        EXPECT_GE(SeparationAt(standing, PoseOf(state), floor.view(), body::kToiOne), -2);
    }
    EXPECT_GE(state.support.contact_age_ticks, 120);
}

// A wall that goes away: progress within two eligible ticks.
TEST(BodySweepCourse, SupportRemovedWall) {
    using body::SweepFault;
    const auto standing = Standing();
    const auto floor = SetOf({Floor()});
    const auto walled = SetOf({Floor(), Box(5, {1250, 1500, 0}, {250, 1500, 2000})});
    auto state = SettledAt(walled, standing, {0, 20, 0});
    for (int tick = 0; tick < 12; ++tick) {
        state.velocity_mm_s = {3000, 0, 0};
        ASSERT_EQ(Tick(state, walled, standing).fault, SweepFault::None);
    }
    const auto pinned = state.position_mm[0];
    EXPECT_LE(pinned, 700);
    EXPECT_GE(pinned, 690);
    for (int tick = 0; tick < 2; ++tick) {
        state.velocity_mm_s = {3000, 0, 0};
        ASSERT_EQ(Tick(state, floor, standing).fault, SweepFault::None);
    }
    EXPECT_GE(state.position_mm[0], pinned + 100);
}

// Work limits per full body per tick: exactly the limit passes, one more
// stops the body at its last certified position with the reason.
TEST(BodySweepCourse, SupportWorkLimits) {
    using body::SweepFault;
    const auto standing = Standing();
    const auto floor = SetOf({Floor()});
    const auto start = SettledAt(floor, standing, {0, 20, 0});
    const auto moving = [&] {
        auto s = start;
        s.velocity_mm_s = {3000, 0, 0};
        return s;
    };
    // Passes: a free move takes one.
    body::WorkBudget budget;
    budget.passes.accepted = body::kSweepPassBudget - 1;
    auto state = moving();
    EXPECT_EQ(Tick(state, floor, standing, {}, budget).fault, SweepFault::None);
    budget.passes.accepted = body::kSweepPassBudget;
    state = moving();
    EXPECT_EQ(Tick(state, floor, standing, {}, budget).fault, SweepFault::PassBudget);
    EXPECT_EQ(state.position_mm, start.position_mm);
    EXPECT_EQ(state.support, start.support);

    // Casts: the pass and the support cast.
    budget = {};
    budget.casts.accepted = body::kSweepCastBudget - 2;
    state = moving();
    EXPECT_EQ(Tick(state, floor, standing, {}, budget).fault, SweepFault::None);
    budget.casts.accepted = body::kSweepCastBudget - 1;
    state = moving();
    EXPECT_EQ(Tick(state, floor, standing, {}, budget).fault, SweepFault::CastBudget);
    EXPECT_EQ(state.position_mm[0], start.position_mm[0] + 100); // the certified pass
    EXPECT_EQ(state.support.kind, body::SupportKind::None);

    // Probes: this step takes three (its start, its landing, and the
    // support on the edge it lands on).
    const auto course = SetOf({Floor(), Box(2, {3000, -150, 0}, {2000, 500, 2000})});
    const auto near = SettledAt(course, standing, {640, 20, 0});
    state = near;
    state.velocity_mm_s = {3000, 0, 0};
    const auto free_step = Tick(state, course, standing);
    ASSERT_EQ(free_step.fault, SweepFault::None);
    ASSERT_TRUE(free_step.result.stepped);
    EXPECT_EQ(free_step.result.step_casts, 3);
    EXPECT_EQ(free_step.budget.probes.accepted, 3U);
    const auto landed = state.position_mm;
    EXPECT_GT(landed[1], 100);
    for (const std::uint32_t used : {3U, 2U, 1U}) {
        SCOPED_TRACE(used);
        budget = {};
        budget.probes.accepted = body::kSweepProbeBudget - used;
        state = near;
        state.velocity_mm_s = {3000, 0, 0};
        const auto t = Tick(state, course, standing, {}, budget);
        if (used == 3) {
            EXPECT_EQ(t.fault, SweepFault::None);
            EXPECT_EQ(state.position_mm, landed);
            EXPECT_EQ(state.support.kind, body::SupportKind::Rigid);
            continue;
        }
        EXPECT_EQ(t.fault, SweepFault::ProbeBudget);
        EXPECT_EQ(state.support.kind, body::SupportKind::None);
        if (used == 2) {
            // The edge probe: the certified landing stands.
            EXPECT_EQ(state.position_mm[0], landed[0]);
            EXPECT_GT(state.position_mm[1], 100);
        } else {
            // The landing probe: stopped at the contact.
            EXPECT_LE(state.position_mm[0], 700);
            EXPECT_GT(state.position_mm[0], near.position_mm[0]);
            EXPECT_LT(state.position_mm[1], 50);
        }
    }

    // A pass budget hit at a wall stops at the contact.
    const auto walled = SetOf({Floor(), Box(5, {1250, 1500, 0}, {250, 1500, 2000})});
    const auto by_wall = SettledAt(walled, standing, {640, 20, 0});
    budget = {};
    budget.passes.accepted = body::kSweepPassBudget - 1;
    state = by_wall;
    state.velocity_mm_s = {3000, 0, 1500};
    const auto blocked = Tick(state, walled, standing, {}, budget);
    EXPECT_EQ(blocked.fault, SweepFault::PassBudget);
    EXPECT_EQ(blocked.result.passes, 1);
    ASSERT_EQ(blocked.result.contacts.size(), 1U);
    EXPECT_EQ(blocked.result.contacts[0].target, walled.items[1].target);
    EXPECT_LE(state.position_mm[0], 700);
    EXPECT_GE(state.position_mm[0], 690);
    EXPECT_EQ(state.support.kind, body::SupportKind::None);

    // Candidates: 128 are accepted; the 129th refuses the set and the body
    // does not move on a partial one.
    body::CandidateSet crowd;
    body::WorkBudget gather;
    ASSERT_EQ(body::AddCandidate(crowd, Floor(), gather), SweepFault::None);
    for (std::uint32_t i = 1; i < body::kSweepCandidateBudget; ++i) {
        ASSERT_EQ(body::AddCandidate(
                      crowd,
                      Box(100 + i, {0, -5000 - 10 * static_cast<std::int64_t>(i), 0}, {5, 5, 5}),
                      gather),
                  SweepFault::None);
    }
    body::FinalizeCandidates(crowd);
    state = moving();
    EXPECT_EQ(Tick(state, crowd, standing).fault, SweepFault::None);
    EXPECT_EQ(state.position_mm[0], start.position_mm[0] + 100);
    EXPECT_EQ(body::AddCandidate(crowd, Box(99, {0, 5000, 0}, {5, 5, 5}), gather),
              SweepFault::CandidateOverflow);
    EXPECT_EQ(crowd.fault, SweepFault::CandidateOverflow);
    state = moving();
    EXPECT_EQ(Tick(state, crowd, standing).fault, SweepFault::CandidateOverflow);
    EXPECT_EQ(state.position_mm, start.position_mm);
    EXPECT_EQ(state.support, start.support);
}
