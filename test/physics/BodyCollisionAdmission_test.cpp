// Body collision admission, stable geometry and frozen retry.
//
// Three detectors, each paired with the old seam or an explicitly broken model
// kept here as a negative assertion:
//   Coverage       a success that only says "prepared" is not coverage; the
//                  admitted set must equal an independent whole-group model.
//   StableGeometry ordered ids, the Jolt cell split, the underside and the
//                  support sample must not depend on registration order.
//   FrozenRetry    one view per tick, frozen at the read point, identical retries
//                  and no spend on refusal, in a regional and a nonregional host.
//
// Everything below uses local fixtures only: a flat synthetic world, a fixture
// medium provider and hand-built views for the pure geometry checks.

#include "../fixtures/TerrainFixtureParams.h"
#include "../support/GameSessionTestWorld.h"

#include "luminumbra/core/Types.h"
#include "luminumbra_common/body/CollisionView.h"
#include "luminumbra_common/body/MediumView.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/RockField.h"
#include "luminumbra_common/world/RockSites.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

namespace body = ::luminumbra::body;
using Luminumbra::Chunk;
using Luminumbra::IVec3;
using Luminumbra::JobSystem;
using Luminumbra::Systems::PhysicsSystem;
using Luminumbra::Systems::SHIELD_WorldSystem;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::world::GameSession;

constexpr float kChunk = 16.0f;

std::unique_ptr<SHIELD_WorldSystem> FlatWorld(bool durable) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.height_offset = 8;
    params.continental_spline = {{{-1, 0}}, {{1, 0}}};
    auto world = std::make_unique<SHIELD_WorldSystem>(nullptr, nullptr, params, 4242);
    world->set_durable_residency(durable);
    return world;
}

// A physics system attached to a flat world, in either host mode: durable
// residency on is the regional host, off is the nonregional one.
struct Rig {
    explicit Rig(bool durable)
        : world(FlatWorld(durable)) {
        physics.startup();
        physics.set_world_system(world.get());
    }
    ~Rig() {
        physics.shutdown();
    }
    std::unique_ptr<SHIELD_WorldSystem> world;
    PhysicsSystem physics;
};

glm::vec3 Centre(int cx, int cz) {
    return {static_cast<float>(cx) * kChunk + 8.0f, 16.0f, static_cast<float>(cz) * kChunk + 8.0f};
}

using Cell = std::pair<int, int>;

std::vector<body::OwnerRequest> OwnersAt(const std::vector<Cell>& cells,
                                         std::uint64_t first_token = 1) {
    std::vector<body::OwnerRequest> owners;
    for (const auto& [cx, cz] : cells) {
        owners.push_back({first_token + owners.size(), Centre(cx, cz)});
    }
    return owners;
}

// ---- the independent model ------------------------------------------------
// A sorted set of (x, z) pairs, whole groups in request order, capacity 128.
struct Model {
    std::set<Cell> columns;
    std::vector<bool> covered;
};

Model Admit(const std::vector<Cell>& cells, const std::vector<body::OwnerGroupSpan>& groups = {}) {
    Model model;
    model.covered.assign(cells.size(), false);
    std::vector<std::pair<std::size_t, std::size_t>> spans;
    std::size_t next = 0;
    const auto emit_singles = [&](std::size_t until) {
        for (; next < until; ++next) {
            spans.emplace_back(next, 1);
        }
    };
    for (const auto& group : groups) {
        emit_singles(group.first);
        spans.emplace_back(group.first, group.count);
        next = group.first + group.count;
    }
    emit_singles(cells.size());
    for (const auto& [first, count] : spans) {
        auto trial = model.columns;
        for (std::size_t i = first; i < first + count; ++i) {
            for (int dz = -1; dz <= 1; ++dz) {
                for (int dx = -1; dx <= 1; ++dx) {
                    trial.insert({cells[i].first + dx, cells[i].second + dz});
                }
            }
        }
        if (trial.size() <= 128) {
            model.columns = std::move(trial);
            for (std::size_t i = first; i < first + count; ++i) {
                model.covered[i] = true;
            }
        }
    }
    return model;
}

std::set<Cell> ColumnsOf(const body::PreparedCollisionView& view) {
    std::set<Cell> columns;
    for (std::size_t i = 0; i < view.column_count; ++i) {
        columns.insert({view.columns[i].x, view.columns[i].z});
    }
    return columns;
}

void ExpectMatchesModel(const body::PreparedCollisionView& view, const Model& model) {
    EXPECT_EQ(ColumnsOf(view), model.columns);
    ASSERT_EQ(view.owner_count, model.covered.size());
    for (std::size_t i = 0; i < model.covered.size(); ++i) {
        EXPECT_EQ(view.owners[i].state == body::OwnerState::Covered, model.covered[i]) << i;
        EXPECT_EQ(view.owners[i].blocked_edges == 0, model.covered[i]) << i;
    }
    for (std::size_t i = 1; i < view.column_count; ++i) {
        EXPECT_LT(view.columns[i - 1].id, view.columns[i].id);
    }
    EXPECT_EQ(view.content_hash, body::HashColumns({view.columns.data(), view.column_count}));
    EXPECT_EQ(view.counters.columns_admitted, view.column_count);
    EXPECT_EQ(view.counters.owners_covered + view.counters.owners_waiting, view.owner_count);
}

// The old seam: a success flag counted as full coverage, and a stale tick or
// edit accepted as current. Kept only to assert it disagrees with the model.
struct OldSeamAnswer {
    std::size_t covered = 0;
    bool accepts_stale_tick = true;
    bool accepts_stale_edit = true;
};
OldSeamAnswer OldSeam(const std::vector<Cell>& cells) {
    return {cells.size(), true, true};
}

// The Coverage detector's state in one host mode: a rig and a tick that every
// preparation advances.
struct CoverageHost {
    explicit CoverageHost(bool regional)
        : durable(regional)
        , rig(regional) {}

    body::PrepareOutcome prepare(const std::vector<Cell>& cells,
                                 const std::vector<body::OwnerGroupSpan>& groups = {}) {
        return rig.physics.prepare_collision_view(OwnersAt(cells), groups, tick++);
    }

    // Prepares and checks the view against the independent model.
    body::PrepareOutcome check(const std::vector<Cell>& cells,
                               const std::vector<body::OwnerGroupSpan>& groups = {}) {
        const auto outcome = prepare(cells, groups);
        EXPECT_EQ(outcome.refusal, body::Refusal::None);
        const auto* view = rig.physics.collision_view(outcome.lease);
        EXPECT_NE(view, nullptr);
        if (view) {
            ExpectMatchesModel(*view, Admit(cells, groups));
        }
        return outcome;
    }

    bool durable;
    Rig rig;
    std::uint64_t tick = 1;
};

// One owner: its complete 3x3 ring, nothing blocked.
void ExpectSingleOwnerRing(CoverageHost& host) {
    auto& physics = host.rig.physics;
    const auto outcome = host.check({{0, 0}});
    const auto* view = physics.collision_view(outcome.lease);
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(view->column_count, 9u);
    EXPECT_EQ(view->owners[0].state, body::OwnerState::Covered);
    EXPECT_EQ(view->counters.samples_taken, 9u);
    if (host.durable) {
        // One world, one hash: the regional publication is the same bytes.
        EXPECT_EQ(view->content_hash, physics.simulation_collision_hash());
    }
}

// 64 owners is the budget; 65 is a global refusal that invalidates.
void ExpectOwnerBudget(CoverageHost& host) {
    auto& physics = host.rig.physics;
    std::vector<Cell> same(64, Cell{3, 3});
    const auto outcome = host.check(same);
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(physics.collision_view(outcome.lease)->column_count, 9u);
    std::vector<Cell> over(65, Cell{3, 3});
    const auto refused = host.prepare(over);
    EXPECT_EQ(refused.refusal, body::Refusal::OwnerBudget);
    EXPECT_FALSE(physics.collision_lease_valid(outcome.lease));
    EXPECT_EQ(physics.collision_view(outcome.lease), nullptr);
}

// 128 columns exactly: two rows of 30 owners one chunk apart.
std::vector<Cell> FullColumnSet() {
    std::vector<Cell> full;
    for (int z = 0; z < 2; ++z) {
        for (int x = 0; x < 30; ++x) {
            full.push_back({x, z});
        }
    }
    return full;
}

void ExpectColumnBudgetExactlyFull(CoverageHost& host, const std::vector<Cell>& full) {
    auto& physics = host.rig.physics;
    const auto outcome = host.check(full);
    ASSERT_TRUE(outcome.ok());
    EXPECT_EQ(physics.collision_view(outcome.lease)->column_count, 128u);
    EXPECT_EQ(physics.collision_view(outcome.lease)->counters.owners_waiting, 0u);
}

// The next owner needs a column past 128: it waits with its blocked edge,
// while an owner inside the saturated set still advances.
void ExpectOwnerPastColumnBudgetWaits(CoverageHost& host, const std::vector<Cell>& full) {
    auto cells = full;
    cells.push_back({30, 0});
    cells.push_back({15, 0});
    const auto outcome = host.check(cells);
    const auto* view = host.rig.physics.collision_view(outcome.lease);
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(view->column_count, 128u);
    EXPECT_EQ(view->owners[60].state, body::OwnerState::Waiting);
    EXPECT_NE(view->owners[60].blocked_edges & body::kEdgeMaxX, 0);
    EXPECT_EQ(view->owners[61].state, body::OwnerState::Covered);
    // The old seam would have called all of them covered.
    EXPECT_NE(OldSeam(cells).covered, view->counters.owners_covered);
}

// Success is not coverage: 64 distant owners cover only what fits.
void ExpectSuccessIsNotCoverage(CoverageHost& host) {
    std::vector<Cell> distant;
    for (int i = 0; i < 64; ++i) {
        distant.push_back({i * 5, (i % 2) * 40});
    }
    const auto outcome = host.check(distant);
    const auto* view = host.rig.physics.collision_view(outcome.lease);
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(view->counters.owners_covered, 14u);
    EXPECT_EQ(view->counters.owners_waiting, 50u);
    EXPECT_LT(view->counters.owners_covered, OldSeam(distant).covered);
}

// Fourteen admitted rings one row apart, which leave two columns free.
std::vector<Cell> SaturatingRow() {
    std::vector<Cell> cells;
    for (int i = 0; i < 14; ++i) {
        cells.push_back({i * 5, 100});
    }
    return cells;
}

// A saturated distant ring waits intact; a covered neighbour advances.
void ExpectSaturatedRingWaits(CoverageHost& host) {
    auto cells = SaturatingRow();
    cells.push_back({100, 200}); // needs nine columns, two are free
    cells.push_back({0, 100});   // inside an admitted ring
    const auto outcome = host.check(cells);
    const auto* view = host.rig.physics.collision_view(outcome.lease);
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(view->owners[14].state, body::OwnerState::Waiting);
    EXPECT_EQ(view->owners[14].blocked_edges,
              body::kEdgeMinX | body::kEdgeMaxX | body::kEdgeMinZ | body::kEdgeMaxZ);
    EXPECT_EQ(view->owners[15].state, body::OwnerState::Covered);
}

// A group is whole or waits whole, even when one member alone would fit.
void ExpectGroupWaitsWhole(CoverageHost& host) {
    auto cells = SaturatingRow();
    cells.push_back({0, 100});   // fits alone
    cells.push_back({100, 200}); // does not
    cells.push_back({0, 100});   // an ungrouped neighbour behind them
    const std::vector<body::OwnerGroupSpan> groups{{14, 2}};
    const auto outcome = host.check(cells, groups);
    const auto* view = host.rig.physics.collision_view(outcome.lease);
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(view->owners[14].state, body::OwnerState::Waiting);
    EXPECT_EQ(view->owners[15].state, body::OwnerState::Waiting);
    // Its own ring is present, so the group holds it: every side blocked.
    EXPECT_EQ(view->owners[14].blocked_edges,
              body::kEdgeMinX | body::kEdgeMaxX | body::kEdgeMinZ | body::kEdgeMaxZ);
    EXPECT_EQ(view->owners[14].group_first, 14u);
    EXPECT_EQ(view->owners[15].group_first, 14u);
    EXPECT_EQ(view->owners[15].group_count, 2u);
    EXPECT_EQ(view->owners[16].state, body::OwnerState::Covered);
}

// Refusals are global: an invalid owner, a repeated token and bad groups
// each leave no usable view and cover nobody.
void ExpectGlobalRefusals(CoverageHost& host) {
    auto& physics = host.rig.physics;
    const auto good = host.check({{0, 0}});
    auto owners = OwnersAt({{0, 0}, {4, 4}});
    owners[1].anchor.x = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(physics.prepare_collision_view(owners, {}, host.tick).refusal,
              body::Refusal::InvalidOwner);
    EXPECT_FALSE(physics.collision_lease_valid(good.lease));
    owners = OwnersAt({{0, 0}, {4, 4}});
    owners[1].token = owners[0].token;
    EXPECT_EQ(physics.prepare_collision_view(owners, {}, host.tick).refusal,
              body::Refusal::DuplicateOwner);
    const std::vector<body::OwnerGroupSpan> overlapping{{0, 2}, {1, 1}};
    EXPECT_EQ(
        physics.prepare_collision_view(OwnersAt({{0, 0}, {4, 4}}), overlapping, host.tick).refusal,
        body::Refusal::BadGroups);
    EXPECT_GE(physics.collision_view_totals().refusals, 4u);
}

// A stale tick or edit is never current. The old seam accepted both.
void ExpectStaleTickOrEditIsNotCurrent(CoverageHost& host) {
    auto& physics = host.rig.physics;
    const auto first = host.prepare({{0, 0}});
    ASSERT_TRUE(first.ok());
    const auto next = host.prepare({{0, 0}});
    ASSERT_TRUE(next.ok());
    EXPECT_GT(next.lease.generation, first.lease.generation);
    EXPECT_FALSE(physics.collision_lease_valid(first.lease));
    EXPECT_EQ(physics.collision_view(first.lease), nullptr);
    EXPECT_TRUE(OldSeam({{0, 0}}).accepts_stale_tick);

    host.rig.world->notify_far_lod_authority_changed(IVec3(0, 0, 0));
    EXPECT_FALSE(physics.collision_lease_valid(next.lease));
    EXPECT_EQ(physics.collision_view(next.lease), nullptr);
    EXPECT_TRUE(OldSeam({{0, 0}}).accepts_stale_edit);
    // The same tick after an edit is a new generation, not the stale one.
    const auto after_edit = physics.prepare_collision_view(OwnersAt({{0, 0}}), {}, host.tick - 1);
    ASSERT_TRUE(after_edit.ok());
    EXPECT_GT(after_edit.lease.generation, next.lease.generation);
    EXPECT_NE(after_edit.lease.edit_revision, next.lease.edit_revision);
}

// Every Coverage case, in order, in one host mode. A fatal failure in any case
// stops the rest, as it would inside one test body.
void ExpectCoverageInHost(bool durable) {
    CoverageHost host(durable);
    ASSERT_NO_FATAL_FAILURE(ExpectSingleOwnerRing(host));
    // Negative coordinates, overlapping rings and a straddled chunk border.
    ASSERT_NO_FATAL_FAILURE(host.check({{-1, -1}, {-2, 0}, {-1, 0}, {5, -7}}));
    ASSERT_NO_FATAL_FAILURE(ExpectOwnerBudget(host));
    const auto full = FullColumnSet();
    ASSERT_NO_FATAL_FAILURE(ExpectColumnBudgetExactlyFull(host, full));
    ASSERT_NO_FATAL_FAILURE(ExpectOwnerPastColumnBudgetWaits(host, full));
    ASSERT_NO_FATAL_FAILURE(ExpectSuccessIsNotCoverage(host));
    ASSERT_NO_FATAL_FAILURE(ExpectSaturatedRingWaits(host));
    ASSERT_NO_FATAL_FAILURE(ExpectGroupWaitsWhole(host));
    ASSERT_NO_FATAL_FAILURE(ExpectGlobalRefusals(host));
    ASSERT_NO_FATAL_FAILURE(ExpectStaleTickOrEditIsNotCurrent(host));
}

} // namespace

TEST(BodyCollisionAdmission, Coverage) {
    for (const bool durable : {true, false}) {
        SCOPED_TRACE(durable ? "regional host" : "nonregional host");
        ASSERT_NO_FATAL_FAILURE(ExpectCoverageInHost(durable));
    }
}

TEST(BodyCollisionAdmission, TerrainReserveRefusalRetriesWhenThePoolFrees) {
    // Fill the Jolt body pool so the private terrain slots cannot be reserved: the
    // refusal is global, and it retries cleanly once a slot frees.
    auto world = FlatWorld(true);
    PhysicsSystem physics;
    physics.startup();
    std::vector<JPH::BodyID> spheres;
    for (std::size_t i = 0; i < 10240u; ++i) {
        const auto id =
            physics.create_dynamic_sphere({static_cast<float>(i) * 40.0f, 0, 0}, {}, 0.1f);
        if (id.IsInvalid()) {
            break;
        }
        spheres.push_back(id);
    }
    physics.set_world_system(world.get());
    const auto owners = OwnersAt({{0, 0}});
    const auto refused = physics.prepare_collision_view(owners, {}, 1);
    EXPECT_EQ(refused.refusal, body::Refusal::BodyPoolRefused);
    EXPECT_FALSE(physics.collision_lease_valid(refused.lease));
    EXPECT_EQ(physics.collision_view_totals().prepares, 0u);
    ASSERT_GE(spheres.size(), 256u);
    for (std::size_t i = 0; i < 160; ++i) {
        physics.destroy_body(spheres.back());
        spheres.pop_back();
    }
    const auto retried = physics.prepare_collision_view(owners, {}, 1);
    EXPECT_EQ(retried.refusal, body::Refusal::None);
    EXPECT_TRUE(physics.collision_lease_valid(retried.lease));
    physics.shutdown();
}

namespace {

// A hand-built frozen view of chunk (0, 0): every sample 2 m except one cell
// with four different corners, so a diagonal flip changes the surface height.
std::unique_ptr<body::PreparedCollisionView> AsymmetricView(std::array<float, 289>& heights) {
    heights.fill(2.0f);
    constexpr int cx = 3;
    constexpr int cz = 5;
    heights[static_cast<std::size_t>(cz) * 17 + cx] = 1.0f;
    heights[static_cast<std::size_t>(cz) * 17 + cx + 1] = 2.0f;
    heights[static_cast<std::size_t>(cz + 1) * 17 + cx] = 4.0f;
    heights[static_cast<std::size_t>(cz + 1) * 17 + cx + 1] = 9.0f;
    auto view = std::make_unique<body::PreparedCollisionView>();
    view->valid = true;
    view->frozen = true;
    view->generation = 1;
    view->column_count = 1;
    view->columns[0].id = Chunk::calculate_id(IVec3(0, 0, 0));
    view->columns[0].heights = heights;
    return view;
}

// The two diagonals of an asymmetric cell, as plain planes.
float HeightWithSplit(const std::array<float, 289>& h, float px, float pz, bool jolt_split) {
    const int x = static_cast<int>(std::floor(px));
    const int z = static_cast<int>(std::floor(pz));
    const float fx = px - static_cast<float>(x);
    const float fz = pz - static_cast<float>(z);
    const auto at = [&](int dx, int dz) {
        return h[static_cast<std::size_t>(z + dz) * 17 + static_cast<std::size_t>(x + dx)];
    };
    const bool main_diagonal = jolt_split;
    if (main_diagonal) {
        // Diagonal (x,z) to (x+1,z+1).
        return fz >= fx ? at(0, 0) + fx * (at(1, 1) - at(0, 1)) + fz * (at(0, 1) - at(0, 0))
                        : at(0, 0) + fx * (at(1, 0) - at(0, 0)) + fz * (at(1, 1) - at(1, 0));
    }
    // The inverted diagonal (x+1,z) to (x,z+1).
    return fx + fz <= 1.0f ? at(0, 0) + fx * (at(1, 0) - at(0, 0)) + fz * (at(0, 1) - at(0, 0))
                           : at(1, 1) + (1.0f - fx) * (at(0, 1) - at(1, 1)) +
                                 (1.0f - fz) * (at(1, 0) - at(1, 1));
}

// 1. The terrain split, against the Jolt heightfield on an asymmetric cell.
void ExpectTerrainSplitMatchesJolt() {
    std::array<float, 289> heights{};
    const auto view = AsymmetricView(heights);
    auto chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
    chunk->heightmap_data.assign(heights.begin(), heights.end());
    PhysicsSystem physics;
    physics.startup();
    ASSERT_TRUE(physics.add_chunk_collision(*chunk));
    for (const auto probe : {glm::vec2(3.2f, 5.8f), glm::vec2(3.8f, 5.2f)}) {
        SCOPED_TRACE(probe.x);
        const auto hit = physics.audio_raycast({probe.x, 20.0f, probe.y}, {probe.x, 0.0f, probe.y});
        ASSERT_TRUE(hit.hit);
        const auto support = body::SampleSupport(*view, {probe.x, 20.0f, probe.y});
        ASSERT_EQ(support.status, body::SupportStatus::Supported);
        // Jolt quantises the height samples, so allow its block step; the
        // inverted diagonal below is off by far more.
        EXPECT_NEAR(support.point.y, hit.hit_point.y, 2e-2f);
        EXPECT_NEAR(HeightWithSplit(heights, probe.x, probe.y, true), hit.hit_point.y, 2e-2f);
        // The inverted diagonal is the broken mutation: it disagrees with Jolt.
        EXPECT_GT(std::abs(HeightWithSplit(heights, probe.x, probe.y, false) - hit.hit_point.y),
                  0.5f);
    }
    physics.shutdown();
}

// The three registered solids of the registration-order check.
struct GeometrySolids {
    body::SolidDescriptor a;
    body::SolidDescriptor b;
    body::SolidDescriptor c;
};

GeometrySolids RegistrationSolids() {
    return {
        {{7, 1, 0}, {10, 20, 10}, {2, 0.5f, 2}, 0.0f, body::TraversalTag::None, {1, 0, 0}, 2.0f},
        {{7, 1, 1}, {13, 21, 10}, {1, 1, 1}, 0.5f, body::TraversalTag::Ladder, {}, 0.0f},
        {{3, 9, 0}, {8, 22, 11}, {1, 0.25f, 3}, 1.0f, body::TraversalTag::Ledge, {}, 0.0f}};
}

// 2. Reversed registration and duplicates yield identical geometry.
void RegisterInBothOrders(Rig& first, Rig& second, const GeometrySolids& solids) {
    const auto& [a, b, c] = solids;
    for (const auto& solid : {a, b, c}) {
        ASSERT_TRUE(first.physics.register_collision_solid(solid));
    }
    for (const auto& solid : {c, b, a, b, c, a}) {
        ASSERT_TRUE(second.physics.register_collision_solid(solid));
    }
    EXPECT_EQ(first.physics.collision_solid_count(), 3u);
    EXPECT_EQ(second.physics.collision_solid_count(), 3u);
}

// Prepares one owner on both peers and freezes both views, checking on the way
// that an unfrozen view refuses geometry.
void PrepareAndFreezeBoth(Rig& first,
                          Rig& second,
                          const body::PreparedCollisionView*& view_a,
                          const body::PreparedCollisionView*& view_b) {
    const auto owners = OwnersAt({{0, 0}});
    const auto lease_a = first.physics.prepare_collision_view(owners, {}, 5);
    const auto lease_b = second.physics.prepare_collision_view(owners, {}, 5);
    ASSERT_TRUE(lease_a.ok());
    ASSERT_TRUE(lease_b.ok());
    // Not frozen yet: geometry is refused, not guessed.
    body::GeometryGather early;
    body::GatherGeometry(
        *first.physics.collision_view(lease_a.lease), {{0, 0, 0}, {16, 30, 16}}, early);
    EXPECT_EQ(early.refusal, body::Refusal::NotFrozen);
    ASSERT_EQ(first.physics.freeze_collision_view(lease_a.lease), body::Refusal::None);
    ASSERT_EQ(second.physics.freeze_collision_view(lease_b.lease), body::Refusal::None);
    view_a = first.physics.collision_view(lease_a.lease);
    view_b = second.physics.collision_view(lease_b.lease);
    ASSERT_NE(view_a, nullptr);
    ASSERT_NE(view_b, nullptr);
}

void ExpectIdenticalTriangles(const body::GeometryGather& ga, const body::GeometryGather& gb) {
    EXPECT_FALSE(ga.blocked());
    ASSERT_FALSE(ga.triangles.empty());
    ASSERT_EQ(ga.triangles.size(), gb.triangles.size());
    for (std::size_t i = 0; i < ga.triangles.size(); ++i) {
        EXPECT_EQ(ga.triangles[i].id, gb.triangles[i].id);
        EXPECT_EQ(ga.triangles[i].a, gb.triangles[i].a);
        EXPECT_EQ(ga.triangles[i].b, gb.triangles[i].b);
        EXPECT_EQ(ga.triangles[i].c, gb.triangles[i].c);
        if (i > 0) {
            EXPECT_LT(ga.triangles[i - 1].id, ga.triangles[i].id);
        }
    }
}

void ExpectIdenticalFacesAndDescriptors(const body::GeometryGather& ga,
                                        const body::GeometryGather& gb) {
    ASSERT_EQ(ga.solid_faces.size(), gb.solid_faces.size());
    for (std::size_t i = 0; i < ga.solid_faces.size(); ++i) {
        EXPECT_EQ(ga.solid_faces[i].id, gb.solid_faces[i].id);
        EXPECT_EQ(ga.solid_faces[i].center, gb.solid_faces[i].center);
        EXPECT_EQ(ga.solid_faces[i].normal, gb.solid_faces[i].normal);
    }
    ASSERT_EQ(ga.descriptors.size(), gb.descriptors.size());
    std::set<std::uint8_t> tags;
    for (std::size_t i = 0; i < ga.descriptors.size(); ++i) {
        EXPECT_EQ(ga.descriptors[i].id, gb.descriptors[i].id);
        EXPECT_EQ(ga.descriptors[i].point, gb.descriptors[i].point);
        EXPECT_EQ(ga.descriptors[i].normal, gb.descriptors[i].normal);
        tags.insert(static_cast<std::uint8_t>(ga.descriptors[i].tag));
    }
    EXPECT_TRUE(tags.contains(static_cast<std::uint8_t>(body::TraversalTag::Ladder)));
    EXPECT_TRUE(tags.contains(static_cast<std::uint8_t>(body::TraversalTag::Ledge)));
}

// The broken slot-keyed model: ids follow registration order, so the two
// peers disagree. The stable key does not.
void ExpectSlotKeyedModelDisagrees(const GeometrySolids& solids) {
    const auto& [a, b, c] = solids;
    const auto slot_of = [](const std::vector<body::SolidKey>& registration,
                            const body::SolidKey& key) {
        return static_cast<std::size_t>(std::find(registration.begin(), registration.end(), key) -
                                        registration.begin());
    };
    EXPECT_NE(slot_of({a.key, b.key, c.key}, a.key), slot_of({c.key, b.key, a.key}, a.key));
    std::vector<body::SolidKey> by_key{c.key, b.key, a.key};
    std::sort(by_key.begin(), by_key.end());
    EXPECT_EQ(by_key[0], c.key);
}

std::size_t UndersideTriangles(const body::GeometryGather& gather,
                               const body::SolidDescriptor& solid) {
    std::size_t underside = 0;
    for (const auto& triangle : gather.triangles) {
        if (triangle.id.kind == body::GeometryKind::SolidFace &&
            triangle.id.subshape == solid.key.subshape &&
            triangle.id.generation == solid.key.generation &&
            triangle.id.primary == solid.key.provider &&
            (triangle.id.face == 6 || triangle.id.face == 7)) {
            ++underside;
        }
    }
    return underside;
}

// The underside is present: triangles of the -Y face exist for each solid
// an overhang or a ledge could shadow.
void ExpectUndersidesPresent(const body::GeometryGather& ga, const GeometrySolids& solids) {
    for (const auto& solid : {solids.a, solids.b, solids.c}) {
        const std::size_t underside = UndersideTriangles(ga, solid);
        EXPECT_EQ(underside, 2u) << solid.key.subshape;
        // A model that drops the underside would count zero.
        EXPECT_NE(underside, 0u);
    }
    // Solid faces name six faces each with outward normals.
    std::size_t down_faces = 0;
    for (const auto& face : ga.solid_faces) {
        if (face.id.face == 3) {
            ++down_faces;
            EXPECT_LT(face.normal.y, -0.99f);
        }
    }
    EXPECT_EQ(down_faces, 3u);
}

// Registers a moving, yawed solid on `first` and freezes a view around it.
void FreezeMovingSolidView(Rig& first, const body::PreparedCollisionView*& view_c) {
    body::SolidDescriptor moving{{9, 9, 9},
                                 {40, 20, 40},
                                 {2, 0.5f, 2},
                                 1.5707964f,
                                 body::TraversalTag::None,
                                 {1, 0, 0},
                                 2.0f};
    ASSERT_TRUE(first.physics.register_collision_solid(moving));
    const auto lease_c = first.physics.prepare_collision_view(OwnersAt({{2, 2}}), {}, 6);
    ASSERT_TRUE(lease_c.ok());
    ASSERT_EQ(first.physics.freeze_collision_view(lease_c.lease), body::Refusal::None);
    view_c = first.physics.collision_view(lease_c.lease);
    ASSERT_NE(view_c, nullptr);
}

// 3. The support sample: point, normal, local anchor and velocity at the
// contact of a moving, yawed solid.
void ExpectMovingSolidSupport(const body::PreparedCollisionView& view_c) {
    const glm::vec3 probe(41.0f, 25.0f, 39.0f);
    const auto support = body::SampleSupport(view_c, probe, 0.0f);
    ASSERT_EQ(support.status, body::SupportStatus::Supported);
    EXPECT_EQ(support.id.kind, body::GeometryKind::SolidFace);
    EXPECT_EQ(support.point, glm::vec3(41.0f, 20.5f, 39.0f));
    EXPECT_EQ(support.normal, glm::vec3(0.0f, 1.0f, 0.0f));
    // r = (1, 0.5, -1); yaw 90 degrees puts local X on -Z and local Z on +X.
    EXPECT_NEAR(support.local_anchor.x, 1.0f, 1e-5f);
    EXPECT_NEAR(support.local_anchor.y, 0.5f, 1e-5f);
    EXPECT_NEAR(support.local_anchor.z, 1.0f, 1e-5f);
    // v + omega x r about +Y: (1 + 2 * -1, 0, -(2 * 1)).
    EXPECT_NEAR(support.velocity.x, -1.0f, 1e-5f);
    EXPECT_NEAR(support.velocity.y, 0.0f, 1e-5f);
    EXPECT_NEAR(support.velocity.z, -2.0f, 1e-5f);
    // Terrain support carries zero velocity.
    const auto ground = body::SampleSupport(view_c, {40.5f, 12.0f, 41.5f}, 0.0f);
    ASSERT_EQ(ground.status, body::SupportStatus::Supported);
    EXPECT_EQ(ground.id.kind, body::GeometryKind::TerrainFace);
    EXPECT_EQ(ground.velocity, glm::vec3(0.0f));
}

// 4. Unknown space blocks, never defaults to open air.
void ExpectUnknownSpaceBlocks(const body::PreparedCollisionView& view_c) {
    EXPECT_EQ(body::SampleSupport(view_c, {900.0f, 12.0f, 900.0f}).status,
              body::SupportStatus::Unknown);
    body::GeometryGather outside;
    body::GatherGeometry(view_c, {{900, 0, 900}, {910, 30, 910}}, outside);
    EXPECT_TRUE(outside.unknown_blocked);
    EXPECT_TRUE(outside.blocked());
    EXPECT_TRUE(outside.triangles.empty());
}

} // namespace

TEST(BodyCollisionAdmission, BodyViewKeepsThisTicksCreatureColumns) {
    // A creature ring is admitted before the body view is reserved. The view rebuilds
    // the private terrain, so it must carry that ring for the rest of the same tick.
    Rig rig(true);
    const std::array<glm::vec3, 1> anchors{Centre(0, 0)};
    const std::array<glm::vec3, 1> creatures{Centre(20, 20)};
    const auto owners = OwnersAt({{0, 0}});
    ASSERT_TRUE(rig.physics.prepare_simulation_collisions(anchors, 1, creatures));
    ASSERT_EQ(rig.physics.simulation_collision_sample_count(), 18u);
    ASSERT_TRUE(rig.physics.prepare_collision_view(owners, {}, 1).ok());
    EXPECT_EQ(rig.physics.simulation_collision_sample_count(), 18u);

    // Candidates belong to one tick: a view for the next one does not inherit them.
    ASSERT_TRUE(rig.physics.prepare_collision_view(owners, {}, 2).ok());
    EXPECT_EQ(rig.physics.simulation_collision_sample_count(), 9u);
}

TEST(BodyCollisionAdmission, StableGeometry) {
    ASSERT_NO_FATAL_FAILURE(ExpectTerrainSplitMatchesJolt());

    Rig first(false);
    Rig second(false);
    const auto solids = RegistrationSolids();
    ASSERT_NO_FATAL_FAILURE(RegisterInBothOrders(first, second, solids));
    const body::PreparedCollisionView* view_a = nullptr;
    const body::PreparedCollisionView* view_b = nullptr;
    ASSERT_NO_FATAL_FAILURE(PrepareAndFreezeBoth(first, second, view_a, view_b));

    const body::GatherBox box{{4, 0, 4}, {14, 30, 14}};
    body::GeometryGather ga;
    body::GeometryGather gb;
    body::GatherGeometry(*view_a, box, ga);
    body::GatherGeometry(*view_b, box, gb);
    ASSERT_NO_FATAL_FAILURE(ExpectIdenticalTriangles(ga, gb));
    ASSERT_NO_FATAL_FAILURE(ExpectIdenticalFacesAndDescriptors(ga, gb));
    ExpectSlotKeyedModelDisagrees(solids);
    ExpectUndersidesPresent(ga, solids);

    const body::PreparedCollisionView* view_c = nullptr;
    ASSERT_NO_FATAL_FAILURE(FreezeMovingSolidView(first, view_c));
    ASSERT_NO_FATAL_FAILURE(ExpectMovingSolidSupport(*view_c));
    ExpectUnknownSpaceBlocks(*view_c);
}

namespace {

class FixtureMedium final : public body::MediumProvider {
public:
    [[nodiscard]] body::WaterSample Water(const glm::vec3&) const override {
        ++water_calls;
        return {body::FieldStatus::Present, level, {flow, 0.0f}};
    }
    [[nodiscard]] body::WindSample Wind(const glm::vec3&) const override {
        ++wind_calls;
        return {body::FieldStatus::Present, {wind, 0.0f}};
    }
    float level = 2.0f;
    float flow = 1.0f;
    float wind = 3.0f;
    mutable int water_calls = 0;
    mutable int wind_calls = 0;
};

struct SessionRig {
    SessionRig(bool regional, bool host)
        : session(host ? std::make_unique<GameSession>(
                             GameSession::AuthorityProfileOptions{
                                 .regional_water = true, .simulation_host_integration = true},
                             GameSession::AuthorityProfileTestOnly{})
                       : std::make_unique<GameSession>()) {
        jobs.startup(1);
        session->SetRootPath(root.root_string());
        session->SetJobSystem(&jobs);
        session->SetActiveRegionsEnabled(regional);
        session->SetWaterHighResEnabled(false);
        session->SetWeatherRainEnabled(false);
    }
    HeadlessRoot root;
    JobSystem jobs;
    std::unique_ptr<GameSession> session;
};

// Physics level: a refusal leaves a peer-identical retry.
void ExpectRefusedRetryMatchesPeer(Rig& refused,
                                   Rig& peer,
                                   const std::vector<body::OwnerRequest>& owners) {
    const auto settled = refused.physics.prepare_collision_view(owners, {}, 4);
    ASSERT_TRUE(settled.ok());
    const auto reused = refused.physics.prepare_collision_view(owners, {}, 4);
    EXPECT_EQ(reused.lease, settled.lease); // the same view within a tick
    EXPECT_EQ(refused.physics.collision_view_totals().reuses, 1u);
    EXPECT_EQ(refused.physics.collision_view_totals().prepares, 1u);

    // A changed owner set inside the prepared tick is refused, not substituted.
    auto moved = owners;
    moved[1].anchor.x += 64.0f;
    const auto changed = refused.physics.prepare_collision_view(moved, {}, 4);
    EXPECT_EQ(changed.refusal, body::Refusal::OwnerSetChanged);
    EXPECT_FALSE(refused.physics.collision_lease_valid(settled.lease));
    // Reusing changed anchors would hand back the old view: that is the bug.
    EXPECT_NE(body::OwnerSetId(moved, {}), body::OwnerSetId(owners, {}));

    // The identical retry equals a peer that never refused.
    const auto retry = refused.physics.prepare_collision_view(owners, {}, 4);
    const auto never = peer.physics.prepare_collision_view(owners, {}, 4);
    ASSERT_TRUE(retry.ok());
    ASSERT_TRUE(never.ok());
    const auto* a = refused.physics.collision_view(retry.lease);
    const auto* b = peer.physics.collision_view(never.lease);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(a->content_hash, b->content_hash);
    EXPECT_EQ(a->owner_set_id, b->owner_set_id);
    EXPECT_EQ(a->column_count, b->column_count);
    EXPECT_GT(retry.lease.generation, settled.lease.generation);
    EXPECT_EQ(refused.physics.collision_view_totals().refusals, 1u);
}

// Freeze once per generation: motion after the freeze waits for the next one.
void ExpectFreezeOncePerGeneration(Rig& refused, const std::vector<body::OwnerRequest>& owners) {
    const body::SolidDescriptor solid{
        {1, 1, 0}, {10, 20, 10}, {1, 1, 1}, 0.0f, body::TraversalTag::None, {}, 0.0f};
    ASSERT_TRUE(refused.physics.register_collision_solid(solid));
    const auto lease = refused.physics.prepare_collision_view(owners, {}, 5).lease;
    ASSERT_EQ(refused.physics.freeze_collision_view(lease), body::Refusal::None);
    ASSERT_TRUE(
        refused.physics.move_collision_solid(solid.key, {30, 20, 30}, 0.5f, {1, 0, 0}, 1.0f));
    ASSERT_EQ(refused.physics.freeze_collision_view(lease), body::Refusal::None);
    const auto* frozen = refused.physics.collision_view(lease);
    ASSERT_NE(frozen, nullptr);
    ASSERT_EQ(frozen->solid_count, 1u);
    EXPECT_EQ(frozen->solids[0].center, solid.center);
    EXPECT_EQ(frozen->solid_tick, 5u);
    const auto next = refused.physics.prepare_collision_view(owners, {}, 6).lease;
    ASSERT_EQ(refused.physics.freeze_collision_view(next), body::Refusal::None);
    EXPECT_EQ(refused.physics.collision_view(next)->solids[0].center, glm::vec3(30, 20, 30));
    // A stale lease can no longer freeze.
    EXPECT_EQ(refused.physics.freeze_collision_view(lease), body::Refusal::Stale);
}

void ExpectPhysicsFrozenRetryInHost(bool durable) {
    Rig refused(durable);
    Rig peer(durable);
    const auto owners = OwnersAt({{0, 0}, {2, 1}});
    ASSERT_NO_FATAL_FAILURE(ExpectRefusedRetryMatchesPeer(refused, peer, owners));
    ASSERT_NO_FATAL_FAILURE(ExpectFreezeOncePerGeneration(refused, owners));
}

// What the session-level cases carry from one step to the next.
struct SessionRetryState {
    body::PrepareOutcome reserved{};
    std::uint64_t first_hash = 0;
    std::uint64_t first_generation = 0;
    std::uint64_t medium_hash = 0;
    body::PrepareOutcome next{};
};

// The legacy preparation supplies no view; the reservation does, without
// spending a tick.
void ExpectSessionReserve(GameSession& session,
                          const std::vector<body::OwnerRequest>& owners,
                          SessionRetryState& state) {
    // The legacy preparation succeeds and supplies no view.
    EXPECT_TRUE(session.PrepareSimulationCollisions(1));
    EXPECT_EQ(session.BodyCollisionView(), nullptr);
    EXPECT_EQ(session.BodyMediumView(), nullptr);

    const auto ticks = session.GetSimulationTickCount();
    state.reserved = session.ReserveBodyView(10, owners);
    ASSERT_TRUE(state.reserved.ok());
    const auto* view = session.BodyCollisionView();
    ASSERT_NE(view, nullptr);
    EXPECT_EQ(view->owners[0].state, body::OwnerState::Covered);
    EXPECT_EQ(view->owners[1].state, body::OwnerState::Covered);
    state.first_hash = view->content_hash;
    state.first_generation = view->generation;
    EXPECT_EQ(session.GetSimulationTickCount(), ticks); // reserving spends no tick
    EXPECT_EQ(session.BodyMediumView(), nullptr);       // not frozen yet
}

// Freeze samples each covered owner once; later flow is invisible.
void ExpectSessionFreezeSamplesOnce(GameSession& session,
                                    const std::vector<body::OwnerRequest>& owners,
                                    FixtureMedium& provider,
                                    SessionRetryState& state) {
    ASSERT_EQ(session.FreezeBodyView(&provider), body::Refusal::None);
    const auto* medium = session.BodyMediumView();
    ASSERT_NE(medium, nullptr);
    EXPECT_EQ(medium->count, 2u);
    EXPECT_EQ(provider.water_calls, 2);
    EXPECT_EQ(provider.wind_calls, 2);
    EXPECT_EQ(medium->samples[0].water.level, 2.0f);
    EXPECT_EQ(medium->samples[1].wind.wind.x, 3.0f);
    state.medium_hash = medium->content_hash;
    provider.level = 9.0f;
    provider.flow = 7.0f;
    provider.wind = -5.0f;
    ASSERT_EQ(session.FreezeBodyView(&provider), body::Refusal::None);
    EXPECT_EQ(provider.water_calls, 2);
    EXPECT_EQ(session.BodyMediumView()->content_hash, state.medium_hash);
    EXPECT_EQ(session.BodyMediumView()->samples[0].water.level, 2.0f);
    // The same view within the tick: the reservation repeats as a reuse.
    const auto again = session.ReserveBodyView(10, owners);
    ASSERT_TRUE(again.ok());
    EXPECT_EQ(again.lease, state.reserved.lease);
}

// A new generation next preparation; the medium follows the new provider.
void ExpectSessionNextGeneration(GameSession& session,
                                 const std::vector<body::OwnerRequest>& owners,
                                 const FixtureMedium& provider,
                                 SessionRetryState& state) {
    state.next = session.ReserveBodyView(11, owners);
    ASSERT_TRUE(state.next.ok());
    EXPECT_GT(state.next.lease.generation, state.first_generation);
    EXPECT_EQ(session.BodyMediumView(), nullptr);
    ASSERT_EQ(session.FreezeBodyView(&provider), body::Refusal::None);
    EXPECT_EQ(session.BodyMediumView()->samples[0].water.level, 9.0f);
    EXPECT_NE(session.BodyMediumView()->content_hash, state.medium_hash);
}

// A refusal spends nothing and the identical retry matches the original.
void ExpectSessionRefusalRetry(GameSession& session,
                               const std::vector<body::OwnerRequest>& owners,
                               const SessionRetryState& state) {
    auto bad = owners;
    bad[1].anchor.y = std::numeric_limits<float>::infinity();
    bad[1].anchor.x = std::numeric_limits<float>::quiet_NaN();
    const auto avatar_ticks = session.GetSimulationTickCount();
    const auto refusal = session.ReserveBodyView(12, bad);
    EXPECT_EQ(refusal.refusal, body::Refusal::InvalidOwner);
    EXPECT_EQ(session.BodyCollisionView(), nullptr);
    EXPECT_EQ(session.BodyMediumView(), nullptr);
    EXPECT_EQ(session.GetSimulationTickCount(), avatar_ticks);
    const auto retry = session.ReserveBodyView(10 + 2, owners);
    ASSERT_TRUE(retry.ok());
    EXPECT_EQ(session.BodyCollisionView()->content_hash, state.first_hash);
    EXPECT_GT(retry.lease.generation, state.next.lease.generation);
}

// Explicit wait on missing local coverage: owners spread across worlds
// beyond the 128-column budget wait rather than advance on nothing.
void ExpectSessionCrowdWaits(GameSession& session, const glm::vec3& spawn) {
    std::vector<body::OwnerRequest> spread;
    for (std::uint64_t i = 0; i < 16; ++i) {
        spread.push_back({100 + i, spawn + glm::vec3(static_cast<float>(i) * 160.0f, 0, 0)});
    }
    const auto crowded = session.ReserveBodyView(13, spread);
    ASSERT_TRUE(crowded.ok());
    const auto* crowd = session.BodyCollisionView();
    ASSERT_NE(crowd, nullptr);
    EXPECT_EQ(crowd->counters.owners_covered, 14u);
    EXPECT_EQ(crowd->owners[14].state, body::OwnerState::Waiting);
    EXPECT_EQ(crowd->owners[15].state, body::OwnerState::Waiting);
    FixtureMedium counted;
    ASSERT_EQ(session.FreezeBodyView(&counted), body::Refusal::None);
    EXPECT_EQ(counted.water_calls, 14); // waiting owners buy no field sample
    EXPECT_EQ(session.BodyMediumView()->samples[15].water.status, body::FieldStatus::Unavailable);
}

// Host anchors join after the owners, deduplicated by bits.
void ExpectSessionHostAnchors(GameSession& session, const glm::vec3& spawn) {
    const std::vector<glm::vec3> anchors{spawn, spawn + glm::vec3(0, 0, 64)};
    ASSERT_TRUE(session.SetHostSimulationAnchors(anchors));
    const std::array<body::OwnerRequest, 1> one{body::OwnerRequest{1, spawn}};
    const auto hosted = session.ReserveBodyView(14, one);
    ASSERT_TRUE(hosted.ok());
    const auto* hosted_view = session.BodyCollisionView();
    ASSERT_NE(hosted_view, nullptr);
    ASSERT_EQ(hosted_view->owner_count, 2u);
    EXPECT_EQ(hosted_view->owners[0].token, 1u);
    EXPECT_EQ(hosted_view->owners[1].token, body::kHostAnchorTokenBit | 1u);
}

// The default session provider answers (and never throws) when freezing.
void ExpectSessionDefaultProvider(GameSession& session,
                                  const std::vector<body::OwnerRequest>& owners,
                                  bool host) {
    ASSERT_TRUE(session.ReserveBodyView(20, owners).ok());
    EXPECT_EQ(session.FreezeBodyView(), body::Refusal::None);
    ASSERT_NE(session.BodyMediumView(), nullptr);
    // The owners, plus the second host anchor when the host profile is on.
    EXPECT_EQ(session.BodyMediumView()->count, host ? 3u : 2u);
}

struct SessionMode {
    bool regional;
    bool host;
};

void ExpectSessionFrozenRetryInMode(SessionMode mode) {
    SessionRig rig(mode.regional, mode.host);
    auto& session = *rig.session;
    ASSERT_TRUE(session.CreateTransientWorld("Body view", "1337", "default"));
    const auto spawn = session.GetMetadata().spawnPoint;
    const std::vector<body::OwnerRequest> owners{{1, spawn}, {2, spawn + glm::vec3(48, 0, 0)}};
    SessionRetryState state;
    ASSERT_NO_FATAL_FAILURE(ExpectSessionReserve(session, owners, state));
    FixtureMedium provider;
    ASSERT_NO_FATAL_FAILURE(ExpectSessionFreezeSamplesOnce(session, owners, provider, state));
    ASSERT_NO_FATAL_FAILURE(ExpectSessionNextGeneration(session, owners, provider, state));
    ASSERT_NO_FATAL_FAILURE(ExpectSessionRefusalRetry(session, owners, state));
    ASSERT_NO_FATAL_FAILURE(ExpectSessionCrowdWaits(session, spawn));
    if (mode.host) {
        ASSERT_NO_FATAL_FAILURE(ExpectSessionHostAnchors(session, spawn));
    }
    ASSERT_NO_FATAL_FAILURE(ExpectSessionDefaultProvider(session, owners, mode.host));
}

} // namespace

TEST(BodyCollisionAdmission, FrozenRetry) {
    // Physics level, both host modes: a refusal leaves a peer-identical retry.
    for (const bool durable : {true, false}) {
        SCOPED_TRACE(durable ? "regional host" : "nonregional host");
        ASSERT_NO_FATAL_FAILURE(ExpectPhysicsFrozenRetryInHost(durable));
    }

    // Session level, both host modes plus a host profile with host anchors.
    for (const auto mode :
         {SessionMode{true, false}, SessionMode{false, false}, SessionMode{true, true}}) {
        SCOPED_TRACE(::testing::Message() << "regional=" << mode.regional << " host=" << mode.host);
        ASSERT_NO_FATAL_FAILURE(ExpectSessionFrozenRetryInMode(mode));
    }
}

namespace {

// ---- kit rocks -------------------------------------------------------------

using Luminumbra::World::ChooseRock;
using Luminumbra::World::RockField;
using Luminumbra::World::RockShapes;

RockShapes TestRocks() {
    body::RockShape shape;
    shape.part = "slab";
    shape.solids.push_back({.kind = body::RockSolid::Kind::Box,
                            .center = {0, 1, 0},
                            .half_extents = {1, 1, 0.5f},
                            .points = {}});
    shape.bottom = 0;
    shape.height = 2;
    return std::make_shared<const std::vector<body::RockShape>>(std::vector{shape});
}

// A terrain point of column (0, 0) that the kit takes.
glm::vec3 RockPoint(const RockShapes& shapes, float height, int skip = 0) {
    for (int i = 0; i < 400; ++i) {
        const glm::vec3 point{4.0f + static_cast<float>(i % 20) * 0.4f,
                              height,
                              4.0f + static_cast<float>(i / 20) * 0.4f};
        if (ChooseRock(point, *shapes) && skip-- == 0)
            return point;
    }
    throw std::runtime_error("no kit rock");
}

std::shared_ptr<const RockField> FieldOf(const RockShapes& shapes, std::vector<glm::vec3> points) {
    return std::make_shared<const RockField>(
        shapes, [points = std::move(points)](int, int) { return points; });
}

const body::PreparedCollisionView& FrozenView(PhysicsSystem& physics, std::uint64_t tick) {
    const auto owners = OwnersAt({{0, 0}});
    const auto outcome = physics.prepare_collision_view(owners, {}, tick);
    if (!outcome.ok() || physics.freeze_collision_view(outcome.lease) != body::Refusal::None)
        throw std::runtime_error("collision preparation refused");
    return *physics.collision_view(outcome.lease);
}

TEST(KitRocks, AFieldKeepsItsColumnAndIgnoresScatterOrder) {
    const auto shapes = TestRocks();
    std::vector<glm::vec3> points;
    for (int i = 0; i < 12; ++i)
        points.push_back(RockPoint(shapes, 8, i));
    auto shuffled = points;
    std::ranges::reverse(shuffled);
    shuffled.push_back(points.front());                        // asked for twice
    shuffled.push_back(points.front() + glm::vec3(160, 0, 0)); // another column
    const auto first = FieldOf(shapes, points)->column(0, 0);
    const auto second = FieldOf(shapes, shuffled)->column(0, 0);
    ASSERT_TRUE(first && second);
    EXPECT_EQ(first->poses.size(), points.size());
    EXPECT_EQ(second->poses.size(), points.size());
    EXPECT_EQ(first->digest, second->digest);
    EXPECT_EQ(FieldOf(shapes, points)->column(3, 3), nullptr);

    auto moved = points;
    moved.front().y += 0.5f;
    EXPECT_NE(FieldOf(shapes, moved)->column(0, 0)->digest, first->digest);

    // Other proxies are another kit, even at the same places.
    auto wider = *shapes;
    wider.front().solids.front().half_extents.x = 2;
    const auto other = std::make_shared<const std::vector<body::RockShape>>(wider);
    EXPECT_NE(FieldOf(other, points)->shapes_digest(), FieldOf(shapes, points)->shapes_digest());
    EXPECT_NE(FieldOf(other, points)->column(0, 0)->digest, first->digest);

    // A dense scatter has a fixed limit.
    std::vector<glm::vec3> dense;
    for (int i = 0; i < 1024; ++i)
        dense.push_back({static_cast<float>(i % 32) * 0.5f, 8, static_cast<float>(i / 32) * 0.5f});
    EXPECT_EQ(FieldOf(shapes, dense)->column(0, 0)->poses.size(), RockField::kMaxPerColumn);
}

TEST(KitRocks, RocksBlockRaysAndBodiesInBothHosts) {
    const auto shapes = TestRocks();
    for (const bool durable : {false, true}) {
        SCOPED_TRACE(durable);
        Rig rig(durable);
        const auto ground = FrozenView(rig.physics, 1).columns[0].heights[0];
        const auto point = RockPoint(shapes, ground);
        const auto chosen = ChooseRock(point, *shapes);
        if (!chosen) {
            FAIL() << "no rock was chosen";
        }
        const auto& choice = *chosen;
        const auto top = static_cast<float>(ground - choice.sink + 2 * choice.scale);

        Rig rocky(durable);
        rocky.world->set_rock_field(FieldOf(shapes, {point}));
        const auto& view = FrozenView(rocky.physics, 1);
        ASSERT_EQ(view.solid_count, 1u);
        const auto& solid = view.solids[0];
        EXPECT_NE(solid.key.provider & body::kRockProvider, 0u);
        EXPECT_NEAR(solid.center.x, point.x, 1e-4f);
        EXPECT_NEAR(solid.center.z, point.z, 1e-4f);
        EXPECT_NEAR(solid.center.y + solid.half_extents.y, top, 1e-4f);
        EXPECT_NEAR(solid.half_extents.x, choice.scale, 1e-4f);

        if (!durable) {
            Chunk chunk(IVec3(0, static_cast<int>(std::floor(ground / 16)), 0));
            rocky.world->GenerateChunkData(chunk, 1);
            ASSERT_TRUE(rocky.physics.add_chunk_collision(chunk));
        }
        const auto hit = rocky.physics.audio_raycast({point.x, 40, point.z}, {point.x, 0, point.z});
        ASSERT_TRUE(hit.hit);
        EXPECT_NEAR(hit.hit_point.y, top, 0.01f);
        // The rock is turned with its model: a corner of the box is solid, the space beside
        // the short side is not.
        const auto across = static_cast<float>(choice.scale);
        const glm::vec2 along{std::cos(static_cast<float>(choice.yaw)),
                              -std::sin(static_cast<float>(choice.yaw))};
        const auto at = [&](glm::vec2 offset) {
            const glm::vec3 probe{point.x + offset.x, 40, point.z + offset.y};
            return rocky.physics.audio_raycast(probe, {probe.x, 0, probe.z}).hit_point.y;
        };
        EXPECT_NEAR(at(along * (across * 0.8f)), top, 0.01f);
        EXPECT_NEAR(at(glm::vec2(-along.y, along.x) * (across * 0.8f)), ground, 0.05f);
    }
}

// The same source that the client and the dedicated server give their sessions.
TEST(KitRocks, WalkingIntoAScatteredRockIsBlockedInBothHosts) {
    const auto shapes = TestRocks();
    const auto source = Luminumbra::World::WorldRockFields(shapes);
    ASSERT_TRUE(source);

    // A rock with its approach inside one column.
    std::optional<glm::vec3> rock;
    body::RockPose pose;
    glm::ivec2 home{0};
    {
        const auto world = FlatWorld(false);
        const auto field = source(*world);
        for (int z = -32; z < 32 && !rock; ++z) {
            for (int x = -32; x < 32 && !rock; ++x) {
                const auto column = field->column(x, z);
                if (!column || column->poses.size() != 1)
                    continue;
                const auto& at = column->poses.front().origin;
                if (at.x > 5 && at.x < 11 && at.z > 3 && at.z < 13) {
                    rock = glm::vec3{at.x + static_cast<float>(x) * kChunk,
                                     at.y,
                                     at.z + static_cast<float>(z) * kChunk};
                    home = {x, z};
                    pose = column->poses.front();
                }
            }
        }
    }
    ASSERT_TRUE(rock);

    // Walks 7 m along +X from 4 m before the rock. A capsule may slide round a slab that stands
    // at an angle, so the rock blocks when the walker's axis never gets inside its footprint.
    struct Walk {
        float past = 0;       // end, relative to the rock's centre
        float outside = 1e9f; // least distance from the axis to the footprint, negative inside
    };
    const auto clearance = [&](const glm::vec3& at) {
        const auto& half = shapes->front().solids.front().half_extents;
        const glm::dvec2 offset{at.x - rock->x, at.z - rock->z};
        const double c = std::cos(pose.yaw), s = std::sin(pose.yaw);
        const double along = std::abs(c * offset.x - s * offset.y) - half.x * pose.scale;
        const double across = std::abs(s * offset.x + c * offset.y) - half.z * pose.scale;
        return static_cast<float>(std::max(along, across));
    };
    const auto walk = [&](bool durable, bool avatar, bool rocks) {
        Rig rig(durable);
        if (rocks)
            rig.world->set_rock_field(source(*rig.world));
        const auto ground = rig.world->GetTerrainHeightAt(rock->x, rock->z);
        if (durable) {
            const auto owners = OwnersAt({{home.x, home.y}});
            const auto outcome = rig.physics.prepare_collision_view(owners, {}, 1);
            if (!outcome.ok() ||
                rig.physics.freeze_collision_view(outcome.lease) != body::Refusal::None)
                throw std::runtime_error("collision preparation refused");
        } else {
            Chunk chunk(IVec3(home.x, static_cast<int>(std::floor(ground / kChunk)), home.y));
            rig.world->GenerateChunkData(chunk, 1);
            if (!rig.physics.add_chunk_collision(chunk))
                throw std::runtime_error("no chunk collision");
        }
        const glm::vec3 start{rock->x - 4, ground + 0.05f, rock->z};
        // A durable host prepares its collisions before every tick, and again after an owner joins.
        const auto prepare = [&](std::uint64_t tick) {
            if (!rig.physics.prepare_simulation_collisions(std::span(&start, 1), tick))
                throw std::runtime_error("no simulation collisions");
        };
        prepare(1);
        constexpr float kStep = 1.0f / 30.0f;
        Walk result;
        const auto note = [&](const glm::vec3& at) {
            result.past = at.x - rock->x;
            result.outside = std::min(result.outside, clearance(at));
        };
        if (avatar) {
            const auto index = rig.physics.create_avatar_character(start);
            if (index == PhysicsSystem::kInvalidAvatar)
                throw std::runtime_error("no avatar");
            rig.physics.set_avatar_wish_velocity(index, {3, 0});
            for (int i = 0; i < 70; ++i) {
                prepare(static_cast<std::uint64_t>(i) + 2);
                rig.physics.update_avatars(kStep);
                note(rig.physics.get_avatar_position(index));
            }
        } else {
            if (!rig.physics.create_player_controller(start))
                throw std::runtime_error("no player");
            for (int i = 0; i < 70; ++i) {
                rig.physics.update_player({3, 0, 0}, false, 0, kStep);
                note(rig.physics.get_player_position());
            }
        }
        return result;
    };
    for (const auto& [durable, avatar] : {std::pair{false, false}, {false, true}, {true, true}}) {
        SCOPED_TRACE(testing::Message() << "durable " << durable << ", avatar " << avatar);
        const auto open = walk(durable, avatar, false);
        EXPECT_GT(open.past, 1.0f);
        EXPECT_LT(open.outside, -0.3f);
        const auto blocked = walk(durable, avatar, true);
        EXPECT_GT(blocked.outside, 0.25f);
        EXPECT_LT(blocked.past, open.past - 0.5f);
    }
}

TEST(KitRocks, HashesChangeOnlyWithARockAndPeersAgree) {
    const auto shapes = TestRocks();
    Rig plain(true), empty(true), left(true), right(true);
    const auto ground = FrozenView(plain.physics, 1).columns[0].heights[0];
    const auto point = RockPoint(shapes, ground);
    empty.world->set_rock_field(FieldOf(shapes, {}));
    left.world->set_rock_field(FieldOf(shapes, {point}));
    right.world->set_rock_field(FieldOf(shapes, {point, point}));
    const auto hash = FrozenView(plain.physics, 1).content_hash;
    EXPECT_EQ(FrozenView(empty.physics, 1).content_hash, hash);
    const auto rocky = FrozenView(left.physics, 1).content_hash;
    EXPECT_NE(rocky, hash);
    EXPECT_EQ(FrozenView(right.physics, 1).content_hash, rocky);
}

TEST(KitRocks, RestoredTerrainKeepsItsRocks) {
    const auto shapes = TestRocks();
    Rig source(true), target(true), probe(true);
    const auto ground = FrozenView(probe.physics, 1).columns[0].heights[0];
    const auto point = RockPoint(shapes, ground);
    source.world->set_rock_field(FieldOf(shapes, {point}));
    target.world->set_rock_field(FieldOf(shapes, {point}));
    (void)FrozenView(source.physics, 1);
    const glm::vec3 from{point.x, 40, point.z}, to{point.x, 0, point.z};
    const auto hit = source.physics.audio_raycast(from, to);
    ASSERT_TRUE(hit.hit);
    EXPECT_GT(hit.hit_point.y, ground + 1);
    PhysicsSystem::SimulationTerrainState terrain;
    ASSERT_TRUE(source.physics.capture_simulation_terrain(terrain));
    ASSERT_TRUE(target.physics.restore_simulation_terrain(terrain));
    EXPECT_EQ(target.physics.simulation_collision_hash(),
              source.physics.simulation_collision_hash());
    EXPECT_EQ(target.physics.audio_raycast(from, to).hit_point, hit.hit_point);
}

TEST(KitRocks, GameSolidsComeFirstAndKeysStaySorted) {
    const auto shapes = TestRocks();
    Rig rig(true);
    const auto ground = FrozenView(rig.physics, 1).columns[0].heights[0];
    std::vector<glm::vec3> points;
    for (int i = 0; i < 20; ++i)
        points.push_back(RockPoint(shapes, ground, i));
    rig.world->set_rock_field(FieldOf(shapes, points));
    for (std::uint32_t i = 0; i < 60; ++i)
        ASSERT_TRUE(rig.physics.register_collision_solid({.key = {.provider = 7, .subshape = i}}));
    // The rock provider bit belongs to the engine.
    EXPECT_FALSE(rig.physics.register_collision_solid({.key = {.provider = body::kRockProvider}}));
    const auto& view = FrozenView(rig.physics, 2);
    ASSERT_EQ(view.solid_count, body::kViewSolidBudget);
    const auto solids = std::span(view.solids).first(view.solid_count);
    EXPECT_TRUE(std::ranges::is_sorted(solids, {}, &body::SolidDescriptor::key));
    EXPECT_EQ(std::ranges::count_if(solids, [](const auto& s) { return s.key.provider == 7; }), 60);
}

TEST(KitRocks, EveryProxyShapeBecomesASolid) {
    using Kind = body::RockSolid::Kind;
    const std::vector<body::RockSolid> solids{
        {.kind = Kind::Sphere, .center = {0, 1, 0}, .radius = 1, .points = {}},
        {.kind = Kind::Capsule,
         .center = {0, 1.5f, 0},
         .radius = 0.5f,
         .half_height = 1,
         .points = {}},
        {.kind = Kind::Hull, .points = {{-1, 0, -1}, {1, 0, -1}, {0, 0, 1}, {0, 2, 0}}},
        // Flat: Jolt refuses the hull, so its bounding box stands in.
        {.kind = Kind::Hull, .points = {{-1, 1, -1}, {1, 1, -1}, {1, 1, 1}, {-1, 1, 1}}}};
    const std::array<float, 4> tops{2, 3, 2, 1};
    const auto jolt = Luminumbra::Systems::acquire_jolt_runtime_lease();
    for (std::size_t i = 0; i < solids.size(); ++i) {
        SCOPED_TRACE(i);
        body::ViewColumn column;
        column.heights.fill(0);
        auto rocks = std::make_shared<body::ColumnRocks>();
        rocks->shapes = std::make_shared<const std::vector<body::RockShape>>(
            std::vector{body::RockShape{.part = "rock", .solids = {solids[i]}}});
        rocks->poses.push_back({.origin = {8, 0, 8}});
        column.rocks = rocks;
        const auto shape = PhysicsSystem::build_terrain_shape(column);
        ASSERT_FALSE(shape.HasError());
        // Jolt's local bounds are relative to the center of mass.
        const auto& solid = *shape.Get();
        EXPECT_NEAR(
            solid.GetCenterOfMass().GetY() + solid.GetLocalBounds().mMax.GetY(), tops[i], 0.06f);
        const auto box = body::BoxOf(solids[i]);
        EXPECT_NEAR(box.center.y + box.half_extents.y, tops[i], 1e-5f);
    }
}

// A session host with seed 1337 trapped on a 1 mm sliver: it passed the degeneracy test on its
// exact corners, and was flat in the quantized ones that Jolt collides with.
TEST(TerrainShape, DropsASliverThatIsFlatOnceQuantizedAndKeepsThinGround) {
    const auto jolt = Luminumbra::Systems::acquire_jolt_runtime_lease();
    const auto facet = [](std::array<std::array<std::uint16_t, 3>, 3> millimetres) {
        body::TerrainFacet result;
        result.y = -10;
        result.vertices = millimetres;
        return result;
    };
    auto layers = std::make_shared<body::TerrainLayers>();
    // Cell (5, 5): a metre long and 2 mm wide, and 1 mm by 2 mm. Cell (3, 15): the sliver.
    layers->facets = {facet({{{0, 0, 0}, {1000, 0, 0}, {0, 0, 2}}}),
                      facet({{{0, 0, 500}, {1, 0, 500}, {0, 0, 502}}}),
                      facet({{{0, 0, 999}, {1, 0, 1000}, {0, 0, 1000}}})};
    constexpr std::size_t thin_cell = 5 * 16 + 5;
    constexpr std::size_t sliver_cell = 15 * 16 + 3;
    layers->replaced.set(thin_cell);
    layers->replaced.set(sliver_cell);
    for (std::size_t cell = 0; cell < layers->offsets.size(); ++cell)
        layers->offsets[cell] = cell <= thin_cell ? 0 : cell <= sliver_cell ? 2 : 3;
    body::ViewColumn column;
    column.heights.fill(0);
    column.layers = layers;
    const auto shape = PhysicsSystem::build_terrain_shape(column);
    ASSERT_FALSE(shape.HasError());

    JPH::Shape::GetTrianglesContext context;
    shape.Get()->GetTrianglesStart(context,
                                   JPH::AABox::sBiggest(),
                                   shape.Get()->GetCenterOfMass(),
                                   JPH::Quat::sIdentity(),
                                   JPH::Vec3::sReplicate(1.0f));
    std::array<JPH::Float3, 3 * JPH::Shape::cGetTrianglesMinTrianglesRequested> corners;
    int ground = 0;
    int below = 0;
    while (const int count = shape.Get()->GetTrianglesNext(
               context, JPH::Shape::cGetTrianglesMinTrianglesRequested, corners.data())) {
        for (std::size_t t = 0; t < static_cast<std::size_t>(count); ++t) {
            const JPH::Vec3 a(corners[3 * t]);
            const JPH::Vec3 b(corners[3 * t + 1]);
            const JPH::Vec3 c(corners[3 * t + 2]);
            // Jolt's own threshold for a face normal.
            EXPECT_FALSE((b - a).Cross(c - a).IsNearZero());
            ++(a.GetY() < -5.0f ? below : ground);
        }
    }
    EXPECT_EQ(ground, 2 * (256 - 2));
    EXPECT_EQ(below, 2);
}

} // namespace
