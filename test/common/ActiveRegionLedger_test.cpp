#include <gtest/gtest.h>

#include "../support/ScopedAllocationObserver.h"
#include "../support/UniqueTempPath.h"

#include "luminumbra/core/Types.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/ActiveRegionLedger.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
std::size_t*& AllocationCounter() {
    static thread_local std::size_t* counter = nullptr;
    return counter;
}
std::size_t*& AllocationFailureCountdown() {
    static thread_local std::size_t* remaining = nullptr;
    return remaining;
}
class ScopedAllocationFailure {
public:
    explicit ScopedAllocationFailure(std::size_t& remaining) {
        AllocationFailureCountdown() = &remaining;
    }
    ~ScopedAllocationFailure() {
        AllocationFailureCountdown() = nullptr;
    }
    ScopedAllocationFailure(const ScopedAllocationFailure&) = delete;
    ScopedAllocationFailure& operator=(const ScopedAllocationFailure&) = delete;
};
} // namespace

void* operator new(std::size_t bytes) {
    Luminumbra::Test::ObserveAllocation();
    if (auto* remaining = AllocationFailureCountdown()) {
        if (*remaining == 0) {
            throw std::bad_alloc();
        }
        --*remaining;
    }
    if (auto* storage = std::malloc(bytes == 0 ? 1 : bytes)) {
        if (auto* counter = AllocationCounter())
            ++*counter;
        return storage;
    }
    throw std::bad_alloc();
}
void operator delete(void* storage) noexcept {
    std::free(storage);
}
void operator delete(void* storage, std::size_t) noexcept {
    std::free(storage);
}
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
    Luminumbra::Test::ObserveAllocation();
    if (auto* remaining = AllocationFailureCountdown()) {
        if (*remaining == 0) {
            return nullptr;
        }
        --*remaining;
    }
    auto* storage = std::malloc(bytes == 0 ? 1 : bytes);
    if (storage != nullptr) {
        if (auto* counter = AllocationCounter())
            ++*counter;
    }
    return storage;
}
void operator delete(void* storage, const std::nothrow_t&) noexcept {
    std::free(storage);
}

namespace {
using namespace Luminumbra::world;
using Luminumbra::Vec3;

const RegionKey kFar{10, -3};
const RegionKey kStampOwner{10, -3};

std::vector<RegionKey> ActivationKeys(const Vec3& anchor) {
    const auto regions = ActiveRegionLedger::activation_regions(anchor);
    return {regions.begin(), regions.end()};
}

ActiveRegionLedger Distant(RegionSchedulerConfig config = {10, 2, 2}) {
    ActiveRegionLedger ledger(config);
    ledger.mark_edited(kFar, WorldClock{});
    ledger.schedule(WorldClock(1)); // consume edit wake
    return ledger;
}
RegionSchedule Step(ActiveRegionLedger& ledger, std::uint64_t tick, std::uint64_t units) {
    const std::array work{RegionWork{kFar, units, 0, 0, 0}};
    return ledger.schedule(
        WorldClock(tick), {}, work, [](RegionKey) { return 0x123456789abcdef0ull; });
}
ActiveRegionLedger Reload(const ActiveRegionLedger& ledger) {
    ActiveRegionLedger restored;
    std::string error;
    EXPECT_TRUE(ActiveRegionLedger::decode(ledger.encode(), restored, error)) << error;
    return restored;
}
// Same FNV-1a 64 as the implementation's Hash(), used to re-seal hand-crafted envelopes.
std::uint64_t Fnv1a64(std::string_view bytes) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char ch : bytes) {
        const auto byte = static_cast<unsigned char>(ch);
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    return hash;
}
void Seal(std::string& bytes) {
    const auto checksum = Fnv1a64(std::string_view(bytes).substr(0, bytes.size() - 8));
    for (unsigned i = 0; i < 8; ++i)
        bytes[bytes.size() - 8 + i] = static_cast<char>((checksum >> (8 * i)) & 255);
}
// One record that has been frozen (state Frozen, frozen_at 3, fake digest).
ActiveRegionLedger FrozenLedger() {
    auto ledger = Distant({0, 1, 1});
    Step(ledger, 2, 1);
    Step(ledger, 3, 1);
    return ledger;
}
unsigned Version(std::string_view bytes) {
    return static_cast<unsigned char>(bytes[4]) |
           (static_cast<unsigned>(static_cast<unsigned char>(bytes[5])) << 8);
}
void ExpectRefused(const std::string& bytes, const char* expected) {
    auto destination = Distant();
    const auto before = destination.encode();
    std::string error;
    EXPECT_FALSE(ActiveRegionLedger::decode(bytes, destination, error));
    EXPECT_EQ(error, expected);
    EXPECT_EQ(destination.encode(), before);
}

TEST(ActiveRegionLedgerTest, RegionAddressingAndFixedDiscIgnoreHeight) {
    EXPECT_EQ(ActiveRegionLedger::region_at(Vec3(-0.1f, 0, -512.1f)), (RegionKey{-1, -2}));
    EXPECT_EQ(ActiveRegionLedger::region_at(Vec3(512, 0, 0)), (RegionKey{1, 0}));
    ActiveRegionLedger a, b;
    a.set_local_anchor(Vec3(256, 0, 256));
    b.set_local_anchor(Vec3(256, 9000, 256));
    const auto first = a.schedule(WorldClock(1));
    const auto second = b.schedule(WorldClock(1));
    EXPECT_EQ(first, second);
    EXPECT_EQ(a.records().size(), 9u);
    EXPECT_TRUE(a.records().contains({-1, -1}));
    EXPECT_FALSE(a.records().contains({-2, 0}));
    a.set_local_anchor(Vec3(10000, 0, 10000));
    a.schedule(WorldClock(2));
    EXPECT_EQ(a.records().at({0, 0}).last_proximity, 1u);
    EXPECT_EQ(a.records().at({0, 0}).first_active, 1u);
}

TEST(ActiveRegionLedgerTest, OwnedActivationWakesWithoutPersistentEdit) {
    ActiveRegionLedger ledger;
    ledger.activate_owned(kFar, WorldClock(5));
    const auto& record = ledger.records().at(kFar);
    EXPECT_FALSE(record.edited);
    EXPECT_EQ(record.last_edit, 0u);
    EXPECT_EQ(record.first_active, 5u);
    EXPECT_TRUE(record.wake_pending);
    EXPECT_EQ(Reload(ledger).encode(), ledger.encode());
    const auto before = ledger.encode();
    EXPECT_THROW(ledger.activate_owned({32768, 0}, WorldClock(5)), std::invalid_argument);
    EXPECT_THROW(ledger.activate_owned(kFar, WorldClock(4)), std::invalid_argument);
    EXPECT_EQ(ledger.encode(), before);

    auto frozen = FrozenLedger();
    const auto last_edit = frozen.records().at(kFar).last_edit;
    frozen.activate_owned(kFar, WorldClock(3));
    EXPECT_TRUE(frozen.records().at(kFar).edited);
    EXPECT_EQ(frozen.records().at(kFar).last_edit, last_edit);
    Step(frozen, 4, 1);
    EXPECT_EQ(frozen.records().at(kFar).state, RegionState::Active);
    EXPECT_FALSE(frozen.records().at(kFar).wake_pending);
}

TEST(ActiveRegionLedgerTest, OnlyCommittedOwnersEnterNextTickPreflight) {
    ActiveRegionLedger ledger;
    ledger.schedule(WorldClock(1));
    const std::array discarded{RegionKey{3, 0}};
    ASSERT_TRUE(ledger.prepare_owner_adoption(discarded));
    ASSERT_TRUE(ledger.prepare_owner_adoption({}));
    ASSERT_TRUE(ledger.prepare_energy_work({}, {}));
    ledger.commit_energy_work();
    ledger.commit_owner_adoption();
    EXPECT_TRUE(ledger.owners_since_schedule().empty());

    const std::array owners{RegionKey{1, 0}, RegionKey{2, 0}};
    ASSERT_TRUE(ledger.prepare_owner_adoption(owners));
    EXPECT_TRUE(ledger.owners_since_schedule().empty());
    // A callback independently admits both a staged and an unrelated owner.
    const RegionKey extra{4, 0};
    ledger.pin(owners.front(), true, WorldClock(1));
    ledger.mark_edited(owners.front(), WorldClock(1));
    ledger.activate_owned(extra, WorldClock(1));
    const std::array immediate{owners.front(), extra};
    EXPECT_TRUE(std::ranges::equal(ledger.owners_since_schedule(), immediate));
    ASSERT_TRUE(ledger.prepare_energy_work({}, {}));
    ledger.commit_energy_work();
    std::size_t allocations = 0;
    AllocationCounter() = &allocations;
    ledger.commit_owner_adoption();
    AllocationCounter() = nullptr;
    EXPECT_EQ(allocations, 0u);
    const std::array committed{owners.front(), extra, owners.back()};
    EXPECT_TRUE(std::ranges::equal(ledger.owners_since_schedule(), committed));

    auto restored = Reload(ledger);
    EXPECT_TRUE(restored.owners_since_schedule().empty());
    EXPECT_EQ(restored.encode(), ledger.encode());
    EXPECT_EQ(restored.canonical_bytes(), ledger.canonical_bytes());
    EXPECT_EQ(ledger.schedule(WorldClock(2)), restored.schedule(WorldClock(2)));
    EXPECT_TRUE(ledger.owners_since_schedule().empty());
}

// Preflight for the next tick reads only this list, so a thawed owner must be in it.
TEST(ActiveRegionLedgerTest, AMaterializedEditThatThawsAnOwnerEntersNextTickPreflight) {
    auto ledger = FrozenLedger();
    ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Frozen);
    ASSERT_TRUE(ledger.owners_since_schedule().empty());

    ledger.mark_materialized_edit(kFar, WorldClock(4));
    EXPECT_EQ(ledger.records().at(kFar).state, RegionState::Active);
    const std::array thawed{kFar};
    EXPECT_TRUE(std::ranges::equal(ledger.owners_since_schedule(), thawed));

    // An owner that is already active is not listed twice.
    ledger.mark_materialized_edit(kFar, WorldClock(4));
    EXPECT_TRUE(std::ranges::equal(ledger.owners_since_schedule(), thawed));
    ledger.schedule(WorldClock(5));
    EXPECT_TRUE(ledger.owners_since_schedule().empty());
}

TEST(ActiveRegionLedgerTest, SharedActivationRegionsPreserveClosedDiscAndPackedEdges) {
    const std::vector<std::pair<Vec3, std::vector<RegionKey>>> cases{
        {Vec3(256, 0, 256),
         {{-1, -1}, {-1, 0}, {-1, 1}, {0, -1}, {0, 0}, {0, 1}, {1, -1}, {1, 0}, {1, 1}}},
        {Vec3(-256, 9000, -256),
         {{-2, -2}, {-2, -1}, {-2, 0}, {-1, -2}, {-1, -1}, {-1, 0}, {0, -2}, {0, -1}, {0, 0}}},
        {Vec3(0, 0, 0),
         {{-2, -1},
          {-2, 0},
          {-1, -2},
          {-1, -1},
          {-1, 0},
          {-1, 1},
          {0, -2},
          {0, -1},
          {0, 0},
          {0, 1},
          {1, -1},
          {1, 0}}},
        {Vec3(-16777216.0f, 0, -16777216.0f),
         {{-32768, -32768}, {-32768, -32767}, {-32767, -32768}}},
        {Vec3(16777215.0f, 0, 16777215.0f), {{32766, 32767}, {32767, 32766}, {32767, 32767}}},
        {Vec3(-16777216.0f, 0, 16777215.0f), {{-32768, 32766}, {-32768, 32767}, {-32767, 32767}}}};
    for (const auto& [anchor, expected] : cases) {
        SCOPED_TRACE(::testing::Message() << anchor.x << ", " << anchor.z);
        EXPECT_EQ(ActivationKeys(anchor), expected);
        EXPECT_EQ(ActivationKeys(Vec3(anchor.x, -1e30f, anchor.z)), expected);
        ActiveRegionLedger local, replicated;
        local.set_local_anchor(anchor);
        const std::array anchors{anchor};
        const auto local_schedule = local.schedule(WorldClock(1));
        const auto replicated_schedule = replicated.schedule(WorldClock(1), anchors);
        EXPECT_EQ(local_schedule, replicated_schedule);
        EXPECT_EQ(local_schedule.due, expected);
        EXPECT_EQ(local_schedule.rejected, RegionRejections{});
        ASSERT_EQ(local.records().size(), expected.size());
        for (const auto& region : expected) {
            ASSERT_TRUE(local.records().contains(region));
            const auto& record = local.records().at(region);
            EXPECT_TRUE(record.visited);
            EXPECT_EQ(record.first_active, 1u);
            EXPECT_EQ(record.last_proximity, 1u);
        }
    }
}

TEST(ActiveRegionLedgerTest, SharedActivationRegionsRefuseInvalidAnchors) {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    for (const auto& anchor : {Vec3(16777216.0f, 0, 0),
                               Vec3(0, 0, 16777216.0f),
                               Vec3(-16777218.0f, 0, 0),
                               Vec3(0, 0, -16777218.0f),
                               Vec3(nan, 0, 0),
                               Vec3(0, nan, 0),
                               Vec3(0, 0, nan),
                               Vec3(inf, 0, 0),
                               Vec3(0, inf, 0),
                               Vec3(0, 0, inf),
                               Vec3(-inf, 0, 0),
                               Vec3(0, -inf, 0),
                               Vec3(0, 0, -inf)}) {
        EXPECT_TRUE(ActiveRegionLedger::activation_regions(anchor).empty());
    }
}

TEST(ActiveRegionLedgerTest, SharedActivationVisitsRespectCapacityAndRefreshExistingRegions) {
    ActiveRegionLedger ledger;
    // Leave one slot for a new visit and one for an already known nearby region.
    for (std::uint32_t index = 0; index < ActiveRegionLedger::kMaxRegions - 2; ++index) {
        const RegionKey distant{100 + static_cast<std::int32_t>(index / 1024u),
                                100 + static_cast<std::int32_t>(index % 1024u)};
        ledger.mark_edited(distant, WorldClock{});
    }
    ledger.mark_edited({0, 0}, WorldClock{});
    ledger.set_local_anchor(Vec3(256, 0, 256));
    const auto result = ledger.schedule(WorldClock(1));
    EXPECT_EQ(result.rejected.anchors, 0u);
    EXPECT_EQ(result.rejected.work, 0u);
    EXPECT_EQ(result.rejected.capacity, 7u);
    EXPECT_EQ(result.ledger_records, ActiveRegionLedger::kMaxRegions);
    ASSERT_EQ(ledger.records().size(), ActiveRegionLedger::kMaxRegions);
    for (const auto& region : {RegionKey{-1, -1}, RegionKey{0, 0}}) {
        ASSERT_TRUE(ledger.records().contains(region));
        EXPECT_TRUE(ledger.records().at(region).visited);
        EXPECT_EQ(ledger.records().at(region).last_proximity, 1u);
    }
    EXPECT_EQ(ledger.records().at({-1, -1}).first_active, 1u);
    EXPECT_EQ(ledger.records().at({0, 0}).first_active, 0u);
    EXPECT_FALSE(ledger.records().contains({-1, 0}));
    EXPECT_FALSE(ledger.records().contains({1, 1}));
    EXPECT_THROW(ledger.mark_edited({1, 1}, WorldClock(1)), std::length_error);
    EXPECT_NO_THROW(ledger.mark_edited({0, 0}, WorldClock(1)));
    EXPECT_EQ(ledger.records().size(), ActiveRegionLedger::kMaxRegions);
}

TEST(ActiveRegionLedgerTest, FullTickIntegerSumsAreStrictAndOrderIndependent) {
    auto a = Distant(), b = a;
    const std::array work{RegionWork{kFar, 2, 1, 1, 1}, RegionWork{kFar, 0, 0, 0, 5}};
    const std::array reversed{work[1], work[0]};
    EXPECT_EQ(a.schedule(WorldClock(2), {}, work), b.schedule(WorldClock(2), {}, reversed));
    EXPECT_EQ(a.records().at(kFar).over_hold, 0u); // equality is not over
    EXPECT_EQ(a.records().at(kFar).pressure, 10u);
    Step(a, 3, 11);
    EXPECT_EQ(a.records().at(kFar).over_hold, 1u);
    Step(a, 4, 10);
    EXPECT_EQ(a.records().at(kFar).over_hold, 0u);
    Step(a, 5, std::numeric_limits<std::uint64_t>::max());
    const std::array overflow{RegionWork{kFar, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX}};
    EXPECT_EQ(a.schedule(WorldClock(6), {}, overflow).work, UINT64_MAX);
}

TEST(ActiveRegionLedgerTest, ReductionFreezeRecoveryAndHoldsSurviveReload) {
    auto uninterrupted = Distant(), resumed = uninterrupted, repeat = uninterrupted;
    for (std::uint64_t tick = 2; tick <= 12; ++tick) {
        SCOPED_TRACE(tick);
        const auto work = tick <= 6 ? 11u : 10u;
        const auto expected = Step(uninterrupted, tick, work);
        EXPECT_EQ(Step(resumed, tick, work), expected);
        EXPECT_EQ(Step(repeat, tick, work), expected);
        EXPECT_EQ(uninterrupted.canonical_bytes(), resumed.canonical_bytes());
        resumed = Reload(resumed); // boundaries inside both hold sequences
        const auto& r = uninterrupted.records().at(kFar);
        if (tick == 3) {
            EXPECT_EQ(r.state, RegionState::Reduced);
            EXPECT_EQ(r.over_hold, 0u);
            EXPECT_EQ(r.cadence_shift, 2u);
        }
        if (tick == 5) {
            EXPECT_EQ(r.state, RegionState::Frozen);
            EXPECT_EQ(r.frozen_at, 5u);
            EXPECT_EQ(r.frozen_digest, 0x123456789abcdef0ull);
        }
        if (tick == 8) {
            EXPECT_EQ(r.state, RegionState::Reduced);
        }
        if (tick == 10) {
            EXPECT_EQ(r.state, RegionState::Active);
        }
    }
}

TEST(ActiveRegionLedgerTest, RestoringNewerClockPreservesHoldsAndFrozenSimulationState) {
    auto ledger = Distant();
    ledger.set_water_cursor(kFar, 42);
    for (std::uint64_t tick = 2; tick <= 6; ++tick) {
        Step(ledger, tick, tick < 6 ? 11 : 0);
        const auto& record = ledger.records().at(kFar);
        if (tick == 2) {
            ASSERT_EQ(record.over_hold, 1u);
        }
        if (tick == 6) {
            ASSERT_EQ(record.state, RegionState::Frozen);
            ASSERT_EQ(record.under_hold, 1u);
            ASSERT_EQ(record.frozen_digest, 0x123456789abcdef0ull);
        }
        auto loaded = Reload(ledger);
        const auto canonical_before = loaded.canonical_bytes();
        const auto tick_before = loaded.tick();
        loaded.restore_clock(WorldClock(100));
        // Reconciliation raises only the validation ceiling. The canonical tick
        // and the hash projection belong to the scheduler and must not move
        // without simulation, or recovery would rewrite an accepted state.
        EXPECT_EQ(loaded.header_tick(), 100u);
        EXPECT_EQ(loaded.tick(), tick_before);
        EXPECT_EQ(loaded.canonical_bytes(), canonical_before);
        EXPECT_EQ(loaded.records(), ledger.records());
        EXPECT_EQ(loaded.config(), ledger.config());
        EXPECT_EQ(Reload(loaded).encode(), loaded.encode());
        EXPECT_EQ(Reload(loaded).canonical_bytes(), canonical_before);
        const auto before = loaded.encode();
        EXPECT_THROW(loaded.restore_clock(WorldClock(99)), std::invalid_argument);
        EXPECT_EQ(loaded.encode(), before);
        EXPECT_THROW(loaded.schedule(WorldClock(100)), std::invalid_argument);
    }
}

TEST(ActiveRegionLedgerTest, PrioritySelectsLowestForReductionAndHighestForRecovery) {
    ActiveRegionLedger ledger({0, 1, 1});
    ledger.pin({1, 0}, true, WorldClock{});
    ledger.mark_edited({2, 0}, WorldClock{});
    const std::array anchors{Vec3(2304, 0, 2304)};
    ledger.schedule(WorldClock(1), anchors);
    // More recent proximity outranks coordinates: this group's coordinates
    // sort after the old group, so omitting/reversing age fails both loops.
    const std::array recent{Vec3(4352, 0, 4352)};
    ledger.schedule(WorldClock(2), recent);
    const std::vector<RegionKey> priority{{1, 0}, {2, 0}, {7, 7}, {7, 8}, {7, 9}, {8, 7}, {8, 8},
                                          {8, 9}, {9, 7}, {9, 8}, {9, 9}, {3, 3}, {3, 4}, {3, 5},
                                          {4, 3}, {4, 4}, {4, 5}, {5, 3}, {5, 4}, {5, 5}};
    ASSERT_EQ(ledger.records().size(), priority.size());
    ASSERT_EQ(ledger.records().at({3, 3}).last_proximity, 1u);
    ASSERT_EQ(ledger.records().at({7, 7}).last_proximity, 2u);
    ledger = Reload(ledger);
    const std::array work{RegionWork{{1, 0}, 1, 0, 0, 0}};
    std::uint64_t tick = 2;
    for (auto it = priority.rbegin(); it != priority.rend(); ++it) {
        for (const auto state : {RegionState::Reduced, RegionState::Frozen}) {
            const auto schedule =
                ledger.schedule(WorldClock(++tick), {}, work, [](RegionKey) { return 42u; });
            ASSERT_EQ(schedule.transitions.size(), 1u);
            EXPECT_EQ(schedule.transitions.front().key, *it);
            EXPECT_EQ(schedule.transitions.front().to, state);
        }
    }
    // Forced wakes with the same pin rank retain their different proximity
    // ages across reload. Current proximity would refresh both ages to zero.
    auto waking = ledger;
    waking.pin({3, 3}, true, WorldClock(tick));
    waking.pin({7, 7}, true, WorldClock(tick));
    waking = Reload(waking);
    const auto wake = waking.schedule(WorldClock(tick + 1), {}, work);
    const std::vector<RegionKey> wake_priority{{7, 7}, {3, 3}};
    ASSERT_EQ(wake.transitions.size(), wake_priority.size());
    EXPECT_EQ(wake.due, wake_priority);
    for (std::size_t i = 0; i < wake_priority.size(); ++i) {
        EXPECT_EQ(wake.transitions[i],
                  (RegionTransition{wake_priority[i], RegionState::Frozen, RegionState::Active}));
    }

    // Every region is eligible at once: recovery must choose forward priority,
    // including pin/edit rank, proximity age and coordinate tie breaks.
    for (const auto key : priority) {
        for (const auto state : {RegionState::Reduced, RegionState::Active}) {
            const auto schedule = ledger.schedule(WorldClock(++tick));
            ASSERT_EQ(schedule.transitions.size(), 1u);
            EXPECT_EQ(schedule.transitions.front().key, key);
            EXPECT_EQ(schedule.transitions.front().to, state);
        }
    }
}

TEST(ActiveRegionLedgerTest, NearbyRegionsStayFullCadenceAndWakeInPriorityOrder) {
    ActiveRegionLedger ledger({0, 1, 1});
    const Vec3 anchor(2304, 0, 2304);
    const std::array anchors{anchor};
    ledger.schedule(WorldClock(1), anchors);
    const std::array work{RegionWork{{4, 4}, 1, 0, 0, 0}};
    for (std::uint64_t tick = 2; tick <= 19; ++tick)
        ledger.schedule(WorldClock(tick), {}, work, [](RegionKey) { return 42u; });
    for (const auto& [key, record] : ledger.records()) {
        (void)key;
        ASSERT_EQ(record.state, RegionState::Frozen);
    }
    ledger.pin({4, 4}, true, WorldClock(19));
    ledger.mark_edited({3, 4}, WorldClock(19));
    ledger.set_local_anchor(anchor);
    ledger = Reload(ledger);
    const auto schedule = ledger.schedule(WorldClock(20), {}, work);
    const std::vector<RegionKey> priority{
        {4, 4}, {3, 4}, {3, 3}, {3, 5}, {4, 3}, {4, 5}, {5, 3}, {5, 4}, {5, 5}};
    ASSERT_EQ(schedule.transitions.size(), priority.size());
    for (std::size_t i = 0; i < priority.size(); ++i) {
        EXPECT_EQ(schedule.transitions[i],
                  (RegionTransition{priority[i], RegionState::Frozen, RegionState::Active}));
    }
    EXPECT_EQ(schedule.due, priority);
    for (std::uint64_t tick = 21; tick < 25; ++tick) {
        const auto nearby_schedule = ledger.schedule(WorldClock(tick), {}, work);
        EXPECT_TRUE(nearby_schedule.transitions.empty());
        EXPECT_EQ(nearby_schedule.due, priority);
        for (const auto& [key, record] : ledger.records()) {
            (void)key;
            EXPECT_EQ(record.state, RegionState::Active);
            EXPECT_EQ(record.over_hold, 0u);
            EXPECT_EQ(record.last_ticked, tick);
        }
    }
}

TEST(ActiveRegionLedgerTest, EditAndPinWakeFrozenRegionsAfterPersistence) {
    for (const bool pin : {false, true}) {
        auto ledger = Distant({0, 1, 1});
        Step(ledger, 2, 1);
        Step(ledger, 3, 1);
        ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Frozen);
        if (pin)
            ledger.pin(kFar, true, WorldClock(3));
        else
            ledger.mark_edited(kFar, WorldClock(3));
        auto restored = Reload(ledger);
        EXPECT_EQ(Step(restored, 4, 1), Step(ledger, 4, 1));
        EXPECT_EQ(restored.records().at(kFar).state, RegionState::Active);
    }
}

TEST(ActiveRegionLedgerTest, FrozenContentsAndCursorDoNotAdvanceAndResumeIsBounded) {
    auto ledger = Distant({0, 1, 1});
    ledger.set_water_cursor(kFar, 1234);
    Step(ledger, 2, 1);
    Step(ledger, 3, 1);
    const auto frozen = ledger.records().at(kFar);
    for (std::uint64_t tick = 4; tick < 15; ++tick) {
        const auto schedule = Step(ledger, tick, 1);
        EXPECT_TRUE(schedule.due.empty());
        const auto& r = ledger.records().at(kFar);
        EXPECT_EQ(r.last_ticked, frozen.last_ticked);
        EXPECT_EQ(r.water_cursor, 1234u);
        EXPECT_EQ(r.frozen_digest, frozen.frozen_digest);
    }
    constexpr std::uint64_t day = Luminumbra::world::WorldCalendar{}.dayLengthTicks;
    EXPECT_EQ(day, 162000u);
    EXPECT_EQ(ActiveRegionLedger::resume_window(
                  kFar, 3, WorldClock(400000, WorldCalendar::Legacy()), UINT64_MAX)
                  .elapsed_ticks,
              216000u);
    EXPECT_EQ(ActiveRegionLedger::resume_window(kFar, 3, WorldClock(day + 100000), UINT64_MAX)
                  .elapsed_ticks,
              day);
    EXPECT_EQ(
        ActiveRegionLedger::resume_window(kFar, 3, WorldClock(100000), UINT64_MAX).elapsed_ticks,
        99997u);
    EXPECT_EQ(ActiveRegionLedger::resume_window(kFar, 3, WorldClock(100000, {36000, 8}), UINT64_MAX)
                  .elapsed_ticks,
              36000u);
    EXPECT_EQ(ActiveRegionLedger::resume_window(kFar, 3, WorldClock(100000), 7).elapsed_ticks, 7u);
    EXPECT_THROW(
        {
            const auto window = ActiveRegionLedger::resume_window(kFar, 3, WorldClock(2), 7);
            ADD_FAILURE() << "Expected invalid clock rejection, received " << window.elapsed_ticks;
        },
        std::invalid_argument);
}

TEST(ActiveRegionLedgerTest, UnlimitedDefaultNeverReducesOrFreezes) {
    auto ledger = Distant(RegionSchedulerConfig{});
    for (std::uint64_t tick = 2; tick <= 100; ++tick) {
        EXPECT_TRUE(Step(ledger, tick, UINT64_MAX).transitions.empty());
        EXPECT_EQ(ledger.records().at(kFar).state, RegionState::Active);
    }
}

TEST(ActiveRegionLedgerTest, CadenceAndAbsoluteTickLimitsAreChecked) {
    auto ledger = Distant({0, 1, 3});
    Step(ledger, 2, 1);
    // Reduced cadence itself is exercised across two full periods by
    // CadenceRunsOnlyAtDerivedPhaseAndFailedFreezeLeavesLedgerIntact.
    EXPECT_THROW(Step(ledger, 2, 0), std::invalid_argument);
    EXPECT_THROW(Step(ledger, 1, 0), std::invalid_argument);
    EXPECT_THROW(ActiveRegionLedger((RegionSchedulerConfig{1, 0, 1})), std::invalid_argument);
    EXPECT_THROW(ActiveRegionLedger((RegionSchedulerConfig{1, 1, 17})), std::invalid_argument);
    EXPECT_THROW(ledger.set_local_anchor(Vec3(std::numeric_limits<float>::infinity(), 0, 0)),
                 std::invalid_argument);
    EXPECT_THROW(ledger.pin({32768, 0}, true, WorldClock(8)), std::invalid_argument);
    auto last = Distant();
    Step(last, WorldClock::kTickLimit - 1, 0);
    EXPECT_EQ(Reload(last).canonical_bytes(), last.canonical_bytes());
}

TEST(ActiveRegionLedgerTest, CanonicalLayoutAndObservationalExclusion) {
    auto ledger = Distant();
    ledger.set_local_anchor(Vec3(-0.0f, 12.5f, -256.0f));
    ledger.set_water_cursor(kFar, 42);
    ledger.set_populated(kFar, true);
    const auto bytes = ledger.encode();
    EXPECT_EQ(bytes.substr(0, 8), std::string("ARL1\x01\0\0\0", 8));
    EXPECT_EQ(bytes.size(), 56u + 104u + 8u);
    const auto canonical = ledger.canonical_bytes();
    ledger.mark_saved(WorldClock(1));
    EXPECT_NE(ledger.encode(), bytes);
    EXPECT_EQ(ledger.canonical_bytes(), canonical);
    EXPECT_EQ(Reload(ledger).encode(), ledger.encode());
    auto modified = ledger;
    modified.set_water_cursor(kFar, 43);
    EXPECT_NE(modified.canonical_bytes(), canonical);
    modified = ledger;
    modified.pin(kFar, true, WorldClock(1));
    EXPECT_NE(modified.canonical_bytes(), canonical);
    EXPECT_TRUE(ActiveRegionLedger{}.canonical_bytes().empty());
}

TEST(ActiveRegionLedgerTest, CorruptTruncatedAndFuturePayloadsRefuseTransactionally) {
    const auto good = Distant().encode();
    auto destination = Distant();
    const auto before = destination.encode();
    std::string error;
    for (std::size_t length = 0; length < good.size(); ++length) {
        EXPECT_FALSE(ActiveRegionLedger::decode(
            std::string_view(good).substr(0, length), destination, error));
        EXPECT_EQ(error, ActiveRegionLedger::kCorruptMessage);
        EXPECT_EQ(destination.encode(), before);
    }
    for (std::size_t offset = 6; offset < good.size(); ++offset) {
        auto corrupt = good;
        corrupt[offset] ^= 0x40;
        EXPECT_FALSE(ActiveRegionLedger::decode(corrupt, destination, error));
        EXPECT_EQ(error, ActiveRegionLedger::kCorruptMessage);
    }
    auto future = good;
    future[4] = 5;
    EXPECT_FALSE(ActiveRegionLedger::decode(future, destination, error));
    EXPECT_EQ(error, ActiveRegionLedger::kFutureMessage);
    EXPECT_EQ(destination.encode(), before);
    EXPECT_FALSE(ActiveRegionLedger::decode(good + "x", destination, error));
}
TEST(ActiveRegionLedgerTest, ValidChecksumsCannotHideInvalidRecordSemantics) {
    const auto good = Distant().encode();
    const auto rewrite = [](std::string bytes, std::size_t offset, unsigned char value) {
        bytes.at(offset) = static_cast<char>(value);
        const auto checksum =
            std::stoull(Luminumbra::Persistence::StableChecksum(bytes.substr(0, bytes.size() - 8)),
                        nullptr,
                        16);
        for (unsigned i = 0; i < 8; ++i)
            bytes[bytes.size() - 8 + i] = static_cast<char>((checksum >> (8 * i)) & 255);
        return bytes;
    };
    // Header reserved/ceiling/config/count; record key/flags/state/phase/hold/timestamp.
    // A ceiling below the canonical tick is refused: recovery may raise it, never lower it.
    for (const auto& [offset, value] :
         std::array<std::pair<std::size_t, unsigned char>, 12>{{{6, 1},
                                                                {16, 0},
                                                                {32, 0},
                                                                {36, 17},
                                                                {37, 2},
                                                                {52, 2},
                                                                {59, 127},
                                                                {64, 128},
                                                                {65, 3},
                                                                {68, 1},
                                                                {136, 3},
                                                                {120, 2}}}) {
        SCOPED_TRACE(offset);
        ActiveRegionLedger restored;
        std::string error;
        EXPECT_FALSE(ActiveRegionLedger::decode(rewrite(good, offset, value), restored, error));
        EXPECT_EQ(error, ActiveRegionLedger::kCorruptMessage);
    }
}

TEST(ActiveRegionLedgerTest, CadenceRunsOnlyAtDerivedPhaseAndFailedFreezeLeavesLedgerIntact) {
    auto ledger = Distant({0, 2, 3});
    Step(ledger, 2, 1);
    Step(ledger, 3, 1);
    ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Reduced);
    for (std::uint64_t tick = 4; tick < 20; ++tick) {
        // Alternate pressure so neither hold ever reaches two.
        const auto schedule = Step(ledger, tick, tick % 2);
        ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Reduced);
        EXPECT_EQ(!schedule.due.empty(), (tick & 7u) == ActiveRegionLedger::phase(kFar, 3));
    }
    const auto before = ledger.encode();
    const std::array work{RegionWork{kFar, 1, 0, 0, 0}};
    EXPECT_THROW(
        ledger.schedule(WorldClock(20),
                        {},
                        work,
                        [](RegionKey) -> std::uint64_t { throw std::runtime_error("IO failure"); }),
        std::runtime_error);
    EXPECT_EQ(ledger.encode(), before);
}

TEST(ActiveRegionLedgerTest, ValidAnchorBoundaries) {
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    const auto inf = std::numeric_limits<float>::infinity();
    EXPECT_TRUE(ActiveRegionLedger::valid_anchor(Vec3(-16777216.0f, 0, 0)));
    EXPECT_TRUE(ActiveRegionLedger::valid_anchor(Vec3(0, 0, -16777216.0f)));
    EXPECT_TRUE(ActiveRegionLedger::valid_anchor(Vec3(16777215.0f, 5, 0)));
    EXPECT_TRUE(ActiveRegionLedger::valid_anchor(Vec3(0, 5, 16777215.0f)));
    EXPECT_TRUE(ActiveRegionLedger::valid_anchor(Vec3(0, -1e30f, 0)));
    EXPECT_FALSE(ActiveRegionLedger::valid_anchor(Vec3(16777216.0f, 0, 0)));
    EXPECT_FALSE(ActiveRegionLedger::valid_anchor(Vec3(0, 0, 16777216.0f)));
    // -2^24 - 1 rounds to -2^24 in binary32; -16777218 is the next lower float.
    EXPECT_FALSE(ActiveRegionLedger::valid_anchor(Vec3(-16777218.0f, 0, 0)));
    EXPECT_FALSE(ActiveRegionLedger::valid_anchor(Vec3(0, 0, -16777218.0f)));
    EXPECT_FALSE(ActiveRegionLedger::valid_anchor(Vec3(nan, 0, 0)));
    EXPECT_FALSE(ActiveRegionLedger::valid_anchor(Vec3(0, 0, inf)));
    EXPECT_FALSE(ActiveRegionLedger::valid_anchor(Vec3(0, nan, 0)));
    EXPECT_FALSE(ActiveRegionLedger::valid_anchor(Vec3(0, -inf, 0)));
}

TEST(ActiveRegionLedgerTest, TrySetLocalAnchorDoesNotThrowAndKeepsPreviousAnchor) {
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    const auto inf = std::numeric_limits<float>::infinity();
    ActiveRegionLedger ledger;
    EXPECT_TRUE(ledger.try_set_local_anchor(Vec3(256, 0, 256)));
    EXPECT_FALSE(ledger.try_set_local_anchor(Vec3(nan, 0, 0)));
    EXPECT_FALSE(ledger.try_set_local_anchor(Vec3(inf, 0, 0)));
    const std::optional<Vec3> anchor = ledger.local_anchor();
    ASSERT_TRUE(anchor.has_value());
    if (anchor.has_value()) {
        const Vec3 position = anchor.value();
        EXPECT_EQ(position.x, 256.0f);
        EXPECT_EQ(position.z, 256.0f);
    }
}

TEST(ActiveRegionLedgerTest, AcknowledgeWorldClockRaisesOnlyTheCeiling) {
    ActiveRegionLedger ledger;
    ledger.mark_edited(kFar, WorldClock{});
    ledger.schedule(WorldClock(1));
    const auto before = ledger.canonical_bytes();
    ledger.acknowledge_world_clock(WorldClock(9));
    EXPECT_EQ(ledger.header_tick(), 9u);
    EXPECT_EQ(ledger.tick(), 1u);
    EXPECT_EQ(ledger.canonical_bytes(), before);
    ledger.acknowledge_world_clock(WorldClock(3));
    EXPECT_EQ(ledger.header_tick(), 9u);
    EXPECT_THROW(ledger.schedule(WorldClock(9)), std::invalid_argument);
    EXPECT_NO_THROW(ledger.schedule(WorldClock(10)));
}

TEST(ActiveRegionLedgerTest, InvalidSchedulerInputsAreSkippedAndCounted) {
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    const std::array anchors{Vec3(256, 0, 256), Vec3(nan, 0, 0), Vec3(0, 0, 1e30f)};
    const std::array work{RegionWork{kFar, 3, 0, 0, 0}, RegionWork{{999, 999}, 5, 0, 0, 0}};
    const std::array clean{Vec3(256, 0, 256)};

    ActiveRegionLedger ledger;
    ledger.mark_edited(kFar, WorldClock{});
    const auto first = ledger.schedule(WorldClock(1), std::span<const Vec3>(anchors), work);
    EXPECT_EQ(first.rejected.anchors, 2u);
    EXPECT_EQ(first.rejected.work, 1u);
    EXPECT_EQ(first.rejected.capacity, 0u);
    EXPECT_EQ(first.work, 3u);
    EXPECT_TRUE(ledger.records().contains({0, 0}));
    const auto next = ledger.schedule(WorldClock(2), std::span<const Vec3>(clean));
    EXPECT_EQ(next.rejected, RegionRejections{});

    ActiveRegionLedger twin;
    twin.mark_edited(kFar, WorldClock{});
    twin.schedule(WorldClock(1), std::span<const Vec3>(anchors), work);
    const auto twin_next = twin.schedule(WorldClock(2), std::span<const Vec3>(clean));
    EXPECT_EQ(next.digest, twin_next.digest);
}

TEST(ActiveRegionLedgerTest, RejectedCountsAreAppendedToTheTraceOnlyWhenNonZero) {
    const std::array nan_anchor{Vec3(std::numeric_limits<float>::quiet_NaN(), 0, 0)};
    ActiveRegionLedger a, b;
    a.mark_edited(kFar, WorldClock{});
    b.mark_edited(kFar, WorldClock{});
    const auto clean = a.schedule(WorldClock(1), std::span<const Vec3>{});
    const auto dirty = b.schedule(WorldClock(1), std::span<const Vec3>(nan_anchor));
    EXPECT_NE(clean.digest, dirty.digest);
    EXPECT_FALSE(clean.rejected.any());
    EXPECT_EQ(dirty.rejected.anchors, 1u);
    EXPECT_EQ(a.canonical_bytes(), b.canonical_bytes());
}

TEST(ActiveRegionLedgerTest, ScheduleTraceMatchesTheHandBuiltByteOracle) {
    const auto put = [](std::string& out, std::uint64_t value, unsigned width) {
        for (unsigned i = 0; i < width; ++i)
            out.push_back(static_cast<char>((value >> (i * 8)) & 255));
    };
    // Expected trace: header, tick, work, one Active region at (0,0) ticked
    // this tick, no transitions, then (only when rejected) three LE u32 counts.
    const auto oracle = [&put](bool rejected_anchor) {
        std::string trace = "region_schedule:v1:";
        put(trace, 1, 8);
        put(trace, 0, 8);
        put(trace, 1, 4);
        put(trace, 0, 4);
        put(trace, 0, 4);
        put(trace, 0, 1);
        put(trace, 1, 1);
        put(trace, 0, 4);
        if (rejected_anchor) {
            put(trace, 1, 4);
            put(trace, 0, 4);
            put(trace, 0, 4);
        }
        return Luminumbra::Persistence::StableChecksum(trace);
    };
    ActiveRegionLedger ledger;
    ledger.pin({0, 0}, true, WorldClock{});
    const auto s = ledger.schedule(WorldClock(1));
    ASSERT_EQ(s.due.size(), 1u);
    EXPECT_EQ(s.digest, oracle(false));

    const std::array nan_anchor{Vec3(std::numeric_limits<float>::quiet_NaN(), 0, 0)};
    ActiveRegionLedger rejected;
    rejected.pin({0, 0}, true, WorldClock{});
    const auto dirty = rejected.schedule(WorldClock(1), std::span<const Vec3>(nan_anchor));
    ASSERT_EQ(dirty.due.size(), 1u);
    EXPECT_EQ(dirty.rejected.anchors, 1u);
    EXPECT_EQ(dirty.digest, oracle(true));
}

TEST(ActiveRegionLedgerTest, EnvelopeIsV1WithoutFrozenHistory) {
    auto ledger = Distant({0, 1, 1});
    Step(ledger, 2, 1);
    ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Reduced);
    const auto bytes = ledger.encode();
    EXPECT_EQ(Version(bytes), 1u);
    EXPECT_EQ(bytes.size(), 56u + 104u + 8u);
    ActiveRegionLedger decoded;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(bytes, decoded, error)) << error;
    EXPECT_EQ(decoded.encode(), bytes);
}

TEST(ActiveRegionLedgerTest, EnvelopeIsV2WithProjectionExtensionAfterAFreeze) {
    const auto ledger = FrozenLedger();
    ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Frozen);
    const auto bytes = ledger.encode();
    EXPECT_EQ(Version(bytes), 2u);
    EXPECT_EQ(bytes.size(), 56u + 104u + 4u + 7u + 8u);
    // Little endian: u32 ext_len=7, u16 type=2, u32 length=1, u8 value=2.
    EXPECT_EQ(bytes.substr(bytes.size() - 19, 11),
              std::string("\x07\0\0\0\x02\0\x01\0\0\0\x02", 11));
    ActiveRegionLedger decoded;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(bytes, decoded, error)) << error;
    EXPECT_EQ(decoded.encode(), bytes);
    EXPECT_EQ(decoded.canonical_bytes(), ledger.canonical_bytes());
}

TEST(ActiveRegionLedgerTest, FrozenHistoryPersistsAfterWake) {
    auto ledger = FrozenLedger();
    ledger.pin(kFar, true, WorldClock(4));
    ledger.schedule(WorldClock(5));
    const auto& record = ledger.records().at(kFar);
    ASSERT_EQ(record.state, RegionState::Active);
    ASSERT_NE(record.frozen_at, 0u);
    const auto bytes = ledger.encode();
    EXPECT_EQ(Version(bytes), 2u);
    EXPECT_EQ(Reload(ledger).encode(), bytes);
}

TEST(ActiveRegionLedgerTest, V2RefusalMatrix) {
    const auto good = FrozenLedger().encode();
    ASSERT_EQ(Version(good), 2u);
    // Extension block: ext_len at ext, TLV type at ext+4, length at ext+6, value at ext+10.
    const std::size_t ext = good.size() - 8 - 11;
    const auto edited = [&](std::size_t offset, unsigned char value) {
        auto bytes = good;
        bytes[offset] = static_cast<char>(value);
        Seal(bytes);
        return bytes;
    };
    {
        // ext_len 0 with the TLV removed and the size adjusted.
        auto bytes = good.substr(0, ext) + std::string(4, '\0') + std::string(8, '\0');
        Seal(bytes);
        ExpectRefused(bytes, ActiveRegionLedger::kCorruptMessage);
    }
    ExpectRefused(edited(ext + 4, 1), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(edited(ext + 6, 2), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(edited(ext + 10, 1), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(edited(ext + 10, 3), ActiveRegionLedger::kProjectionMessage);
    ExpectRefused(edited(4, 5), ActiveRegionLedger::kFutureMessage);
    {
        // Duplicate type 2 with ext_len 14.
        auto bytes = good.substr(0, ext) + std::string("\x0e\0\0\0", 4) + good.substr(ext + 4, 7) +
                     good.substr(ext + 4, 7) + good.substr(good.size() - 8);
        Seal(bytes);
        ExpectRefused(bytes, ActiveRegionLedger::kCorruptMessage);
    }
    {
        // Garbage byte before the checksum, checksum re-sealed.
        auto bytes = good.substr(0, good.size() - 8) + "x" + good.substr(good.size() - 8);
        Seal(bytes);
        ExpectRefused(bytes, ActiveRegionLedger::kCorruptMessage);
    }
    ExpectRefused(good + "x", ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(good.substr(0, good.size() - 1), ActiveRegionLedger::kCorruptMessage);
    {
        // A v2 file whose records hold no frozen history but declares the projection.
        const auto plain = Distant().encode();
        auto bytes = plain.substr(0, plain.size() - 8) +
                     std::string("\x07\0\0\0\x02\0\x01\0\0\0\x02", 11) + std::string(8, '\0');
        bytes[4] = 2;
        Seal(bytes);
        ExpectRefused(bytes, ActiveRegionLedger::kCorruptMessage);
    }
}

TEST(ActiveRegionLedgerTest, V1FrozenHistoryLoadsAndRoundTripsVerbatimIncludingAfterWake) {
    for (const bool wake : {false, true}) {
        auto original = FrozenLedger();
        if (wake) {
            original.pin(kFar, true, WorldClock(4));
            original.schedule(WorldClock(5));
            ASSERT_EQ(original.records().at(kFar).state, RegionState::Active);
        }
        const auto good = original.encode();
        const std::size_t ext = good.size() - 8 - 11;
        auto bytes = good.substr(0, ext) + std::string(8, '\0');
        bytes[4] = 1;
        Seal(bytes);
        ActiveRegionLedger destination = Distant();
        std::string error;
        ASSERT_TRUE(ActiveRegionLedger::decode(bytes, destination, error)) << error;
        EXPECT_TRUE(error.empty());
        EXPECT_EQ(destination.records(), original.records());
        EXPECT_EQ(destination.canonical_bytes(), original.canonical_bytes());
        EXPECT_EQ(destination.encode(), bytes);
        EXPECT_EQ(Reload(destination).encode(), bytes);
    }
}

TEST(ActiveRegionLedgerTest, LegacyEnvelopeUpgradesOnlyAfterEveryHistoricalDigestIsRefreshed) {
    const RegionKey second{11, -3};
    auto original = FrozenLedger();
    original.mark_edited(second, WorldClock(3));
    for (std::uint64_t tick = 4; tick <= 6; ++tick)
        Step(original, tick, 1);
    ASSERT_EQ(original.records().at(second).state, RegionState::Frozen);
    const auto good = original.encode();
    auto bytes = good.substr(0, good.size() - 8 - 11) + std::string(8, '\0');
    bytes[4] = 1;
    Seal(bytes);
    ActiveRegionLedger restored;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(bytes, restored, error)) << error;

    restored.mark_edited(kFar, WorldClock(6));
    for (std::uint64_t tick = 7; tick <= 9; ++tick)
        Step(restored, tick, 1);
    ASSERT_EQ(restored.records().at(kFar).frozen_at, 9u);
    EXPECT_EQ(Version(restored.encode()), 1u);
    EXPECT_EQ(Reload(restored).canonical_bytes(), restored.canonical_bytes());

    restored.mark_edited(second, WorldClock(9));
    for (std::uint64_t tick = 10; tick <= 12; ++tick)
        Step(restored, tick, 1);
    ASSERT_EQ(restored.records().at(second).frozen_at, 12u);
    EXPECT_EQ(Version(restored.encode()), 2u);
    EXPECT_EQ(Reload(restored).encode(), restored.encode());
}

const std::uint64_t kIdle = ActiveRegionLedger::kIdleEvictionTicks;
const ActiveRegionLedger::OwnershipProbe kNobodyOwns = [](RegionKey) {
    return false;
};

TEST(ActiveRegionLedgerTest, WarmScheduleCountsAnchorAdmittedRegionWorkFromTheNextTick) {
    const Vec3 home{256, 0, 256};
    const std::array replicated{home, home};
    const RegionKey admitted{0, 0};
    const std::array work{RegionWork{admitted, 1, 2, 3, 4},
                          RegionWork{admitted, 1, 0, 0, 0},
                          RegionWork{kFar, 0, 0, 0, 0},
                          RegionWork{{999, 999}, 100, 0, 0, 0}};
    const auto digest = [](RegionKey) {
        return 42u;
    };
    for (const bool local : {false, true}) {
        ActiveRegionLedger ledger({0, 1, 1});
        ledger.pin(kFar, true, WorldClock{});
        ledger.schedule(WorldClock(1), std::span<const Vec3>{});
        if (local) {
            ledger.set_local_anchor(home);
        }
        const auto anchors = local ? std::optional<std::span<const Vec3>>{}
                                   : std::optional<std::span<const Vec3>>{replicated};
        for (const std::uint64_t tick : {2u, 3u}) {
            auto fresh = ledger;
            std::size_t allocations = 0;
            AllocationCounter() = tick == 3 ? &allocations : nullptr;
            const auto& actual = ledger.schedule(WorldClock(tick), anchors, work, digest);
            AllocationCounter() = nullptr;
            EXPECT_EQ(allocations, 0u);
            if (tick == 2) {
                // The region is first admitted by this call's anchors, so its work is
                // rejected and the distant region stays active, as on the base scheduler.
                EXPECT_EQ(actual.work, 0u);
                EXPECT_EQ(actual.rejected.work, 3u);
                EXPECT_EQ(ledger.records().at(admitted).pressure, 0u);
                EXPECT_TRUE(actual.transitions.empty());
            } else {
                EXPECT_EQ(actual.work, 11u);
                EXPECT_EQ(actual.rejected.work, 1u);
                EXPECT_EQ(ledger.records().at(admitted).pressure, 11u);
                ASSERT_EQ(actual.transitions.size(), 1u);
                EXPECT_EQ(actual.transitions.front(),
                          (RegionTransition{kFar, RegionState::Active, RegionState::Reduced}));
            }
            EXPECT_EQ(actual, fresh.schedule(WorldClock(tick), anchors, work, digest));
            EXPECT_EQ(ledger.records(), fresh.records());
            EXPECT_EQ(ledger.canonical_bytes(), fresh.canonical_bytes());
            EXPECT_EQ(ledger.encode(), fresh.encode());
        }
    }
}

TEST(ActiveRegionLedgerTest, PriorityAdmissionAllocationFailuresLeaveWarmLedgerRetryable) {
    const std::array anchors{Vec3{100, 0, 100}};
    const std::array retry_anchors{Vec3{-10240, 0, -10240}};
    bool completed = false;
    // At most 12 admitted records and two index nodes per record, plus bounded
    // vector/string growth: 128 failure positions cover this warm preparation.
    for (std::size_t failure = 0; failure < 128; ++failure) {
        ActiveRegionLedger ledger;
        ledger.activate_owned(kFar, WorldClock{});
        ledger.schedule(WorldClock(1));
        ledger.activate_owned({11, 11}, WorldClock(1));
        auto fresh = ledger;
        auto remaining = failure;
        bool refused = false;
        try {
            const ScopedAllocationFailure allocations(remaining);
            ledger.schedule(WorldClock(2), anchors);
        } catch (const std::bad_alloc&) {
            refused = true;
        }
        if (!refused) {
            completed = true;
            break;
        }
        SCOPED_TRACE(failure);
        EXPECT_EQ(ledger.records(), fresh.records());
        EXPECT_EQ(ledger.encode(), fresh.encode());
        EXPECT_EQ(ledger.canonical_bytes(), fresh.canonical_bytes());
        EXPECT_EQ(ledger.schedule(WorldClock(2), retry_anchors),
                  fresh.schedule(WorldClock(2), retry_anchors));
        EXPECT_EQ(ledger.records(), fresh.records());
        EXPECT_EQ(ledger.encode(), fresh.encode());
        EXPECT_EQ(ledger.canonical_bytes(), fresh.canonical_bytes());
    }
    EXPECT_TRUE(completed);
}

TEST(ActiveRegionLedgerTest, WorkWithoutValidAnchorsRequiresAnExistingRecord) {
    const Vec3 home{256, 0, 256};
    const std::array invalid{Vec3{std::numeric_limits<float>::quiet_NaN(), 0, 0}};
    const std::array work{RegionWork{{0, 0}, 10, 0, 0, 0}, RegionWork{kFar, 1, 0, 0, 0}};
    for (const bool empty : {false, true}) {
        ActiveRegionLedger ledger;
        ledger.pin(kFar, true, WorldClock{});
        ledger.schedule(WorldClock(1), std::span<const Vec3>{});
        ledger.set_local_anchor(home);
        auto fresh = ledger;
        const auto anchors = empty ? std::span<const Vec3>{} : std::span<const Vec3>{invalid};
        const auto actual = ledger.schedule(WorldClock(2), anchors, work);
        EXPECT_EQ(actual.work, 1u);
        EXPECT_EQ(actual.rejected.work, 1u);
        EXPECT_EQ(actual.rejected.anchors, empty ? 0u : 1u);
        EXPECT_FALSE(ledger.records().contains({0, 0}));
        EXPECT_EQ(actual, fresh.schedule(WorldClock(2), anchors, work));
        EXPECT_EQ(ledger.records(), fresh.records());
        EXPECT_EQ(ledger.canonical_bytes(), fresh.canonical_bytes());
        EXPECT_EQ(ledger.encode(), fresh.encode());
    }
}

TEST(ActiveRegionLedgerTest, WarmScheduleRetainsNodesAndMatchesFreshScratchAfterShrinkAndGrowth) {
    ActiveRegionLedger ledger({0, 1, 1});
    ledger.pin(kFar, true, WorldClock{});
    const std::array home{Vec3{256, 0, 256}};
    const std::array away{Vec3{10240, 0, 10240}};
    const auto digest = [](RegionKey) {
        return 42u;
    };
    const std::array work{RegionWork{kFar, 1, 0, 0, 0}};
    ledger.schedule(WorldClock(1), home, work);
    const auto* retained = &ledger.records().at(kFar);
    ASSERT_EQ(ledger.records().size(), 10u);
    ActiveRegionLedger away_reference;
    away_reference.pin(kFar, true, WorldClock{});
    const auto away_schedule = away_reference.schedule(WorldClock(1), away);
    ASSERT_EQ(away_reference.records().size(), 13u);
    constexpr auto idle = ActiveRegionLedger::kIdleEvictionTicks;
    for (const auto tick : {std::uint64_t{2}, std::uint64_t{3}, idle + 4, idle + 5, idle + 6}) {
        auto fresh = ledger; // Copies carry no derived scheduler scratch.
        const auto anchors =
            tick == idle + 5 ? std::span<const Vec3>(away) : std::span<const Vec3>{};
        if (tick == idle + 4) {
            EXPECT_THROW(
                ledger.schedule(WorldClock(tick),
                                anchors,
                                work,
                                digest,
                                [](RegionKey) -> bool { throw std::runtime_error("probe"); }),
                std::runtime_error);
            EXPECT_EQ(ledger.encode(), fresh.encode());
            EXPECT_EQ(ledger.records(), fresh.records());
            EXPECT_EQ(ledger.canonical_bytes(), fresh.canonical_bytes());
        }
        std::size_t allocations = 0;
        AllocationCounter() = tick == idle + 5 ? nullptr : &allocations;
        const auto& actual = ledger.schedule(WorldClock(tick), anchors, work, digest, kNobodyOwns);
        AllocationCounter() = nullptr;
        EXPECT_EQ(allocations, 0u);
        EXPECT_EQ(&ledger.records().at(kFar), retained);
        EXPECT_EQ(actual, fresh.schedule(WorldClock(tick), anchors, work, digest, kNobodyOwns));
        EXPECT_EQ(ledger.records(), fresh.records());
        EXPECT_EQ(ledger.canonical_bytes(), fresh.canonical_bytes());
        EXPECT_EQ(ledger.encode(), fresh.encode());
        if (tick == idle + 4) {
            EXPECT_EQ(ledger.records().size(), 1u);
        }
        if (tick == idle + 5) {
            EXPECT_EQ(ledger.records().size(), away_schedule.ledger_records);
        }
    }
}

// One replicated visit at tick 1 near the origin; every record it creates has last_proximity 1.
ActiveRegionLedger HomeVisit() {
    ActiveRegionLedger ledger;
    const std::array anchors{Vec3(100, 0, 100)};
    ledger.schedule(WorldClock(1), anchors);
    return ledger;
}
std::vector<RegionKey> Keys(const ActiveRegionLedger& ledger) {
    std::vector<RegionKey> keys;
    for (const auto& [key, record] : ledger.records()) {
        (void)record;
        keys.push_back(key);
    }
    return keys;
}
// Schedules an explicit empty anchor span, so nothing is visited and only retention can act.
RegionSchedule Idle(ActiveRegionLedger& ledger,
                    std::uint64_t tick,
                    const ActiveRegionLedger::OwnershipProbe& owned = {}) {
    return ledger.schedule(WorldClock(tick), std::span<const Vec3>{}, {}, {}, owned);
}

TEST(ActiveRegionLedgerTest, WarmRetentionMatchesFreshScratchForEveryOwnershipMode) {
    const RegionKey retained{0, 0};
    const RegionKey unowned{-1, 0};
    const std::array<ActiveRegionLedger::OwnershipProbe, 4> probes{
        ActiveRegionLedger::OwnershipProbe{},
        kNobodyOwns,
        [](RegionKey) { return true; },
        [retained](RegionKey key) {
            return key == retained;
        }};
    for (std::size_t mode = 0; mode < probes.size(); ++mode) {
        auto ledger = HomeVisit();
        const auto initial = ledger.records().size();
        ASSERT_TRUE(ledger.records().contains(retained));
        ASSERT_TRUE(ledger.records().contains(unowned));
        for (const auto tick : {kIdle, kIdle + 1, kIdle + 2}) {
            auto fresh = ledger;
            std::size_t allocations = 0;
            AllocationCounter() = &allocations;
            const auto& actual =
                ledger.schedule(WorldClock(tick), std::span<const Vec3>{}, {}, {}, probes[mode]);
            AllocationCounter() = nullptr;
            EXPECT_EQ(allocations, 0u);
            const bool expired = tick > kIdle;
            auto expected = initial;
            if (expired && (mode == 1 || mode == 3)) {
                expected = mode == 3 ? 1u : 0u;
            }
            EXPECT_EQ(ledger.records().size(), expected);
            EXPECT_EQ(actual.ledger_records, expected);
            EXPECT_EQ(ledger.records().contains(retained), !expired || mode != 1);
            EXPECT_EQ(ledger.records().contains(unowned), !expired || mode == 0 || mode == 2);
            EXPECT_EQ(actual, Idle(fresh, tick, probes[mode]));
            EXPECT_EQ(ledger.records(), fresh.records());
            EXPECT_EQ(ledger.canonical_bytes(), fresh.canonical_bytes());
            EXPECT_EQ(ledger.encode(), fresh.encode());
        }
    }
}

TEST(ActiveRegionLedgerTest, PartialOwnershipProbeFailureLeavesWarmLedgerUnchangedForRetry) {
    auto ledger = HomeVisit();
    Idle(ledger, kIdle);
    auto fresh = ledger;
    std::size_t calls = 0;
    const auto probe = [&calls](RegionKey) {
        if (++calls == 2) {
            throw std::runtime_error("ownership unavailable");
        }
        return false;
    };
    EXPECT_THROW(Idle(ledger, kIdle + 1, probe), std::runtime_error);
    EXPECT_EQ(calls, 2u);
    EXPECT_EQ(ledger.records(), fresh.records());
    EXPECT_EQ(ledger.canonical_bytes(), fresh.canonical_bytes());
    EXPECT_EQ(ledger.encode(), fresh.encode());
    const auto actual = Idle(ledger, kIdle + 1, kNobodyOwns);
    EXPECT_TRUE(ledger.records().empty());
    EXPECT_EQ(actual, Idle(fresh, kIdle + 1, kNobodyOwns));
    EXPECT_EQ(ledger.records(), fresh.records());
    EXPECT_EQ(ledger.canonical_bytes(), fresh.canonical_bytes());
    EXPECT_EQ(ledger.encode(), fresh.encode());
}

TEST(ActiveRegionLedgerTest, RetentionDropsOnlyIdleUnownedRecords) {
    auto ledger = HomeVisit();
    const auto visited = ledger.records().size();
    ASSERT_GT(visited, 1u);
    for (const auto& [key, record] : ledger.records()) {
        (void)key;
        ASSERT_EQ(record.last_proximity, 1u);
    }
    const auto before = Idle(ledger, 1 + kIdle - 1, kNobodyOwns);
    EXPECT_EQ(ledger.records().size(), visited);
    EXPECT_EQ(before.ledger_records, visited);
    const auto after = Idle(ledger, 1 + kIdle, kNobodyOwns);
    EXPECT_TRUE(ledger.records().empty());
    EXPECT_EQ(after.ledger_records, 0u);
}

TEST(ActiveRegionLedgerTest, RetentionKeepsPinnedEditedPopulatedWaterAndOwnedRecords) {
    auto ledger = HomeVisit();
    const auto keys = Keys(ledger);
    ASSERT_GE(keys.size(), 6u);
    // Flags use tick 2, below the idle tick, so none of them re-stamp last_proximity.
    ledger.pin(keys[0], true, WorldClock(2));
    ledger.mark_edited(keys[1], WorldClock(2));
    ledger.set_populated(keys[2], true);
    ledger.set_water_cursor(keys[3], 5);
    const RegionKey owned_key = keys[4];
    const ActiveRegionLedger::OwnershipProbe owned = [&](RegionKey key) {
        return key == owned_key;
    };
    const std::vector<RegionKey> kept(keys.begin(), keys.begin() + 5);

    const auto before = Idle(ledger, kIdle, owned);
    EXPECT_EQ(before.ledger_records, keys.size());
    const auto after = Idle(ledger, 1 + kIdle, owned);
    EXPECT_EQ(Keys(ledger), kept);
    EXPECT_EQ(after.ledger_records, kept.size());
}

TEST(ActiveRegionLedgerTest, NoProbeNeverEvicts) {
    auto ledger = HomeVisit();
    const auto visited = ledger.records().size();
    const auto schedule = Idle(ledger, 3 * kIdle);
    EXPECT_EQ(ledger.records().size(), visited);
    EXPECT_EQ(schedule.ledger_records, visited);
}

TEST(ActiveRegionLedgerTest, EvictedRegionStartsFreshWhenVisitedAgain) {
    auto ledger = HomeVisit();
    const std::uint64_t evicted_at = 1 + kIdle;
    Idle(ledger, evicted_at, kNobodyOwns);
    ASSERT_TRUE(ledger.records().empty());
    const std::array anchors{Vec3(100, 0, 100)};
    const std::uint64_t revisit = evicted_at + 4;
    ledger.schedule(WorldClock(revisit), anchors);
    ASSERT_TRUE(ledger.records().contains({0, 0}));
    const auto& record = ledger.records().at({0, 0});
    EXPECT_EQ(record.first_active, revisit);
    EXPECT_EQ(record.last_proximity, revisit);
    EXPECT_EQ(record.state, RegionState::Active);
}

TEST(ActiveRegionLedgerTest, RetentionKeepsTheLedgerBounded) {
    std::vector<Vec3> grid;
    grid.reserve(600);
    for (int i = 0; i < 600; ++i) {
        const int grid_z = (i / 30) * 2048;
        grid.emplace_back(static_cast<float>((i % 30) * 2048), 0.0f, static_cast<float>(grid_z));
    }
    ActiveRegionLedger ledger;
    ledger.schedule(WorldClock(1), std::span<const Vec3>(grid));
    EXPECT_GT(ledger.records().size(), 1000u);
    const std::array lone{Vec3(0, 0, 0)};
    const auto schedule =
        ledger.schedule(WorldClock(1 + kIdle), std::span<const Vec3>(lone), {}, {}, kNobodyOwns);
    EXPECT_LT(ledger.records().size(), 20u);
    EXPECT_EQ(schedule.ledger_records, ledger.records().size());
}

TEST(ActiveRegionLedgerTest, EvictionRoundTripsThroughEncodeDecode) {
    auto ledger = HomeVisit();
    const auto keys = Keys(ledger);
    ledger.pin(keys.front(), true, WorldClock(2));
    Idle(ledger, 1 + kIdle, kNobodyOwns);
    ASSERT_EQ(ledger.records().size(), 1u);
    const auto restored = Reload(ledger);
    EXPECT_EQ(restored.encode(), ledger.encode());
    EXPECT_EQ(restored.records(), ledger.records());
}

TEST(ActiveRegionLedgerTest, PointerRowsMatchACopyScheduledIdentically) {
    ActiveRegionLedger ledger({0, 1, 1});
    ledger.pin({1, 0}, true, WorldClock{});
    ledger.mark_edited({2, 0}, WorldClock{});
    const std::array anchors{Vec3(2304, 0, 2304)};
    ledger.schedule(WorldClock(1), anchors);
    const std::array work{RegionWork{{1, 0}, 3, 0, 0, 0}, RegionWork{{2, 0}, 5, 0, 0, 0}};
    // Unvisited work with a zero work limit degrades regions each tick.
    for (std::uint64_t tick = 2; tick <= 6; ++tick)
        ledger.schedule(WorldClock(tick), {}, work, [](RegionKey) { return 42u; });
    bool degraded = false;
    for (const auto& [key, record] : ledger.records()) {
        (void)key;
        degraded = degraded || record.state != RegionState::Active;
    }
    ASSERT_TRUE(degraded);

    auto copy = ledger;
    const std::array next{Vec3(2304, 0, 2304)};
    const auto a = ledger.schedule(WorldClock(7), next, work, [](RegionKey) { return 42u; });
    const auto b = copy.schedule(WorldClock(7), next, work, [](RegionKey) { return 42u; });
    EXPECT_EQ(a, b);
    EXPECT_EQ(a.digest, b.digest);
    EXPECT_EQ(ledger.encode(), copy.encode());
}

std::string LittleEndian(std::uint64_t value, unsigned width) {
    std::string out;
    for (unsigned i = 0; i < width; ++i)
        out.push_back(static_cast<char>((value >> (8 * i)) & 255));
    return out;
}
std::string Tlv(std::uint64_t type, std::string_view value) {
    return LittleEndian(type, 2) + LittleEndian(value.size(), 4) + std::string(value);
}
// Re-seals a version 2 envelope over the records of Distant() with the given TLV bytes.
std::string Version2With(const std::string& tlvs) {
    auto bytes = Distant().encode();
    bytes.resize(bytes.size() - 8);
    bytes[4] = 2;
    bytes += LittleEndian(tlvs.size(), 4) + tlvs + std::string(8, '\0');
    Seal(bytes);
    return bytes;
}
std::string Version3With(const std::string& tlvs, const ActiveRegionLedger& ledger = Distant()) {
    auto bytes = ledger.encode();
    bytes.resize(ActiveRegionLedger::kHeaderBytes +
                 ledger.records().size() * ActiveRegionLedger::kRecordBytes);
    bytes[4] = 3;
    bytes += LittleEndian(tlvs.size(), 4) + tlvs + std::string(8, '\0');
    Seal(bytes);
    return bytes;
}

std::string
EnergyAgePayload(std::uint32_t count, const RegionKey& owner = kFar, std::uint64_t age = 0) {
    return LittleEndian(count, 4) + LittleEndian(static_cast<std::uint32_t>(owner.x), 4) +
           LittleEndian(static_cast<std::uint32_t>(owner.z), 4) + LittleEndian(age, 8);
}

TEST(ActiveRegionLedgerTest, FoliageCompletionHasExactSparseBytesAndCanonicalHash) {
    ActiveRegionLedger ledger;
    ledger.mark_materialized_edit(kFar, WorldClock{});
    const auto tlv = Tlv(7, EnergyAgePayload(1));
    EXPECT_EQ(tlv.size(), 26u);
    EXPECT_EQ(ledger.encode(), Version3With(tlv, ledger));
    EXPECT_EQ(ledger.encode().size(),
              ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes + 4u + 26u + 8u);
    EXPECT_EQ(ledger.foliage_completion(kFar), 0u);
    EXPECT_FALSE(ledger.foliage_completion({11, -3}));
    EXPECT_EQ(Reload(ledger).encode(), ledger.encode());
    ActiveRegionLedger assigned;
    assigned = ledger;
    EXPECT_EQ(assigned.encode(), ledger.encode());

    // Identical records and header: only the exclusive stamp differs.
    ledger.mark_materialized_edit(kFar, WorldClock(8));
    const auto first = Version3With(Tlv(7, EnergyAgePayload(1, kFar, 7)), ledger);
    const auto second = Version3With(Tlv(7, EnergyAgePayload(1, kFar, 8)), ledger);
    ActiveRegionLedger earlier, later;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(first, earlier, error)) << error;
    ASSERT_TRUE(ActiveRegionLedger::decode(second, later, error)) << error;
    EXPECT_EQ(earlier.records(), later.records());
    EXPECT_NE(earlier.canonical_bytes(), later.canonical_bytes());
    EXPECT_NE(Fnv1a64(earlier.canonical_bytes()), Fnv1a64(later.canonical_bytes()));
    EXPECT_NE(earlier.encode(), later.encode());
    EXPECT_EQ(later.canonical_bytes(),
              earlier.canonical_bytes().substr(0, earlier.canonical_bytes().size() - 8) +
                  LittleEndian(8, 8));
}

TEST(ActiveRegionLedgerTest, FoliageCompletionSurvivesMoveConstructionAndMoveAssignment) {
    ActiveRegionLedger ledger;
    ledger.mark_materialized_edit(kFar, WorldClock(5));
    const auto bytes = ledger.encode();
    const auto canonical = ledger.canonical_bytes();

    ActiveRegionLedger source(ledger);
    ActiveRegionLedger moved(std::move(source));
    EXPECT_EQ(moved.foliage_completion(kFar), 5u);
    EXPECT_EQ(moved.encode(), bytes);
    EXPECT_EQ(moved.canonical_bytes(), canonical);

    ActiveRegionLedger other(ledger);
    ActiveRegionLedger move_assigned;
    move_assigned = std::move(other);
    EXPECT_EQ(move_assigned.foliage_completion(kFar), 5u);
    EXPECT_EQ(move_assigned.encode(), bytes);
    EXPECT_EQ(move_assigned.canonical_bytes(), canonical);
}

TEST(ActiveRegionLedgerTest, FoliageCompletionCombinesWithAllExistingExtensions) {
    for (const bool frozen : {false, true}) {
        const auto ledger = frozen ? FrozenLedger() : Distant();
        for (unsigned mask = 0; mask < 16; ++mask) {
            std::string tlvs;
            if (mask & 1u)
                tlvs += Tlv(1, LittleEndian(2, 8));
            if (frozen)
                tlvs += Tlv(2, std::string(1, '\x02'));
            if (mask & 2u)
                tlvs += Tlv(4, EnergyAgePayload(1));
            if (mask & 4u)
                tlvs += Tlv(5, EnergyAgePayload(1, kFar, 9));
            if (mask & 8u)
                tlvs += Tlv(6, EnergyAgePayload(1, kFar, 10));
            tlvs += Tlv(7, EnergyAgePayload(1));
            const auto bytes = Version3With(tlvs, ledger);
            ActiveRegionLedger restored;
            std::string error;
            ASSERT_TRUE(ActiveRegionLedger::decode(bytes, restored, error)) << error;
            EXPECT_EQ(restored.encode(), bytes);
            EXPECT_EQ(Reload(restored).canonical_bytes(), restored.canonical_bytes());
        }
    }
}

TEST(ActiveRegionLedgerTest, FoliageCompletionPreservesLegacyFrozenDigestProjection) {
    auto ledger = FrozenLedger();
    auto legacy = ledger.encode();
    legacy.resize(ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes + 8);
    legacy[4] = 1;
    Seal(legacy);
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(legacy, ledger, error)) << error;
    const auto digest = ledger.records().at(kFar).frozen_digest;
    ledger.mark_materialized_edit(kFar, WorldClock(3));
    EXPECT_EQ(ledger.records().at(kFar).frozen_digest, digest);
    // The exclusive register must not relabel an opaque historical digest.
    EXPECT_EQ(ledger.encode(), Version3With(Tlv(7, EnergyAgePayload(1, kFar, 3)), ledger));
    EXPECT_EQ(Reload(ledger).encode(), ledger.encode());
}

TEST(ActiveRegionLedgerTest, FoliageCompletionRefusalMatrixIsTransactional) {
    auto ledger = Distant();
    ledger.activate_owned({11, -3}, WorldClock(1));
    const auto a = EnergyAgePayload(1, kFar, 0).substr(4);
    const auto b = EnergyAgePayload(1, {11, -3}, 1).substr(4);
    const auto valid = Tlv(7, LittleEndian(2, 4) + a + b);
    ActiveRegionLedger restored;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(Version3With(valid, ledger), restored, error)) << error;
    EXPECT_EQ(restored.foliage_completion(kFar), 0u);
    EXPECT_EQ(restored.foliage_completion({11, -3}), 1u);
    EXPECT_EQ(restored.encode(), Version3With(valid, ledger));
    const std::array malformed{
        Tlv(7, LittleEndian(2, 4) + b + a),       // unsorted
        Tlv(7, LittleEndian(2, 4) + a + a),       // duplicate owner
        Tlv(7, EnergyAgePayload(1, {12, -3}, 0)), // unknown owner
        Tlv(7, EnergyAgePayload(1, kFar, 2)),     // above validation ceiling
        Tlv(7, EnergyAgePayload(1, kFar, WorldClock::kTickLimit)),
        Tlv(7, EnergyAgePayload(1, kFar, std::numeric_limits<std::uint64_t>::max())),
        Tlv(7, LittleEndian(0, 4)), // empty register must be absent
        Tlv(7, LittleEndian(ActiveRegionLedger::kMaxRegions + 1, 4)),
        Tlv(7, std::string(3, '\0')),
        Tlv(7, EnergyAgePayload(1).substr(0, 19)), // partial entry
        Tlv(7, EnergyAgePayload(1) + "x"),         // trailing byte
        valid + valid,                             // duplicate TLV
        valid + Tlv(8, LittleEndian(0, 4)),        // unknown TLV
        valid + Tlv(4, EnergyAgePayload(1)),       // out-of-order TLV
    };
    for (const auto& tlvs : malformed)
        ExpectRefused(Version3With(tlvs, ledger), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(7, EnergyAgePayload(1))), ActiveRegionLedger::kCorruptMessage);
}

TEST(ActiveRegionLedgerTest, OtherWritersNeverCreateOrReplaceFoliageCompletion) {
    for (const bool completed : {false, true}) {
        auto ledger = FrozenLedger();
        if (completed)
            ledger.mark_materialized_edit(kFar, WorldClock(3));
        const auto stamp = ledger.foliage_completion(kFar);
        ledger.mark_edited(kFar, WorldClock(4));
        ledger.activate_owned(kFar, WorldClock(4));
        ledger.wake_frozen(kFar);
        ledger.pin(kFar, true, WorldClock(4));
        ledger.schedule(WorldClock(5), std::span<const Vec3>{});
        ASSERT_TRUE(ledger.acknowledge_resume(kFar, 3));
        ledger.set_populated(kFar, true);
        ledger.set_water_cursor(kFar, 7);
        ASSERT_TRUE(ledger.set_energy_age(kFar, 1));
        ASSERT_TRUE(ledger.set_energy_ages({{kFar, 2}}));
        ASSERT_TRUE(ledger.set_water_debts({{kFar, 1}}));
        const std::array patches{ActiveRegionLedger::WaterPatch{kFar, 2, 8}};
        ActiveRegionLedger::WaterDebts scratch;
        ASSERT_TRUE(ledger.prepare_water_patch(patches, scratch));
        ledger.commit_water_patch(patches, scratch);
        const std::array work{RegionWork{kFar, 1, 0, 0, 0}};
        ledger.publish_completed_work(work);
        const std::array ages{std::pair{kFar, std::uint64_t{3}}};
        ASSERT_TRUE(ledger.prepare_energy_work(ages, work, 2));
        ledger.commit_energy_work();
        ledger.clear_completed_work();
        ledger.reset_energy_ages();
        ledger.mark_saved(WorldClock(4));
        ledger.acknowledge_world_clock(WorldClock(5));
        ledger.restore_clock(WorldClock(6));
        EXPECT_EQ(ledger.foliage_completion(kFar), stamp);
        EXPECT_EQ(Reload(ledger).foliage_completion(kFar), stamp);
    }
}

TEST(ActiveRegionLedgerTest, AbsentFoliageCompletionPreservesHistoricalBytesAndProjection) {
    const auto ledger = Distant();
    const auto bytes = ledger.encode();
    EXPECT_EQ(Version(bytes), 1u);
    EXPECT_EQ(bytes.size(),
              ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes + 8u);
    EXPECT_FALSE(ledger.foliage_completion(kFar));
    // The historical projection is the persisted payload minus its observational
    // header ceiling and per-record save stamp; no extension or marker is added.
    const auto payload = bytes.substr(8, 8) + bytes.substr(24, 88) + bytes.substr(120, 40);
    EXPECT_EQ(ledger.canonical_bytes(), "active_regions:v1:" + payload);
    EXPECT_EQ(Reload(ledger).encode(), bytes);
    const auto frozen = FrozenLedger();
    EXPECT_EQ(Version(frozen.encode()), 2u);
    EXPECT_EQ(Reload(frozen).encode(), frozen.encode());
}

TEST(ActiveRegionLedgerTest, FoliageCompletionRetainsIdleOwnerOnlyWhileResumePending) {
    ActiveRegionLedger ledger;
    ledger.activate_owned(kFar, WorldClock{});
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(
        Version3With(Tlv(7, EnergyAgePayload(1)), ledger), ledger, error))
        << error;
    ASSERT_FALSE(ledger.records().at(kFar).edited);
    const auto idle = WorldClock(ActiveRegionLedger::kIdleEvictionTicks + 1);
    const auto never_wanted = [](RegionKey) {
        return false;
    };
    // A pending resume token keeps both the record and its stamp.
    auto pending = ledger;
    const_cast<std::map<RegionKey, ActiveRegionRecord>&>(pending.records())
        .at(kStampOwner)
        .frozen_at = 1;
    pending.schedule(idle, std::span<const Vec3>{}, {}, {}, never_wanted);
    EXPECT_TRUE(pending.records().contains(kStampOwner));
    EXPECT_EQ(pending.foliage_completion(kStampOwner), 0u);
    // Once no resume is pending the stamp leaves with its idle record, never leaking it.
    ledger.schedule(idle, std::span<const Vec3>{}, {}, {}, never_wanted);
    EXPECT_FALSE(ledger.records().contains(kStampOwner));
    EXPECT_FALSE(ledger.foliage_completion(kStampOwner));
    EXPECT_EQ(Reload(ledger).encode(), ledger.encode());
}

TEST(ActiveRegionLedgerTest, PreparedFoliageCompletionPublishesOnlyAtCommit) {
    auto ledger = Distant();
    ledger.activate_owned({11, -3}, WorldClock(1));
    const auto before = ledger.encode();
    const auto canonical = ledger.canonical_bytes();
    const std::array owners{kStampOwner, RegionKey{11, -3}};
    ledger.prepare_foliage_completions(owners, WorldClock(1));
    // Nothing is observable, hashed or persisted until the commit point.
    EXPECT_FALSE(ledger.foliage_completion(kStampOwner));
    EXPECT_EQ(ledger.encode(), before);
    EXPECT_EQ(ledger.canonical_bytes(), canonical);
    ledger.commit_foliage_completions();
    EXPECT_EQ(ledger.foliage_completion(kStampOwner), 1u);
    EXPECT_EQ(ledger.foliage_completion({11, -3}), 1u);
    EXPECT_NE(ledger.encode(), before);
    EXPECT_NE(ledger.canonical_bytes(), canonical);
    EXPECT_EQ(Reload(ledger).encode(), ledger.encode());
    EXPECT_EQ(Reload(ledger).foliage_completion(kStampOwner), 1u);
    // A second commit has nothing staged and changes nothing.
    const auto committed = ledger.encode();
    ledger.commit_foliage_completions();
    EXPECT_EQ(ledger.encode(), committed);
    // A later window replaces the stamp and raises the validation ceiling.
    const std::array one{kStampOwner};
    ledger.prepare_foliage_completions(one, WorldClock(9));
    ledger.commit_foliage_completions();
    EXPECT_EQ(ledger.foliage_completion(kStampOwner), 9u);
    EXPECT_EQ(ledger.foliage_completion({11, -3}), 1u);
    EXPECT_EQ(Reload(ledger).encode(), ledger.encode());
    // Re-preparing without owners discards a staged but uncommitted stamp.
    ledger.prepare_foliage_completions(std::array{RegionKey{11, -3}}, WorldClock(12));
    ledger.prepare_foliage_completions({}, WorldClock(12));
    ledger.commit_foliage_completions();
    EXPECT_EQ(ledger.foliage_completion({11, -3}), 1u);
}

TEST(ActiveRegionLedgerTest, PreparedFoliageCompletionRefusalsAreTransactional) {
    auto ledger = FrozenLedger();
    ledger.activate_owned({11, -3}, WorldClock(3));
    const auto before = ledger.encode();
    // Unknown, frozen and out-of-range requests refuse before anything is staged.
    EXPECT_THROW(ledger.prepare_foliage_completions(std::array{RegionKey{12, -3}}, WorldClock(3)),
                 std::invalid_argument);
    EXPECT_THROW(ledger.prepare_foliage_completions(std::array{kStampOwner}, WorldClock(3)),
                 std::invalid_argument);
    EXPECT_THROW(ledger.prepare_foliage_completions(std::array{RegionKey{11, -3}},
                                                    WorldClock(WorldClock::kTickLimit)),
                 std::invalid_argument);
    EXPECT_THROW(ledger.prepare_foliage_completions(std::array{RegionKey{11, -3}, kStampOwner},
                                                    WorldClock(3)),
                 std::invalid_argument);
    ledger.commit_foliage_completions();
    EXPECT_EQ(ledger.encode(), before);
    EXPECT_FALSE(ledger.foliage_completion({11, -3}));
}

namespace {
// A pre-stamp envelope: pending resume token plus a matching nonzero edit and foliage tick.
ActiveRegionLedger PendingResumeLedger(std::uint64_t edit, std::uint64_t ticked) {
    ActiveRegionLedger ledger({10, 2, 2}, WorldClock(9));
    ledger.mark_edited(kStampOwner, WorldClock(9));
    auto& record =
        const_cast<std::map<RegionKey, ActiveRegionRecord>&>(ledger.records()).at(kStampOwner);
    record.frozen_at = 7;
    record.last_edit = edit;
    record.last_ticked = ticked;
    return ledger;
}
} // namespace

TEST(ActiveRegionLedgerTest, LedgerWithoutRegisterNeverReadsMatchingStampsAsCompletion) {
    // Legacy rule: no earlier writer materialized a foliage window, so matching nonzero
    // last_edit/last_ticked stamps of a pending resume are ordinary edits, not completion.
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 4> shapes{
        std::pair{std::uint64_t{7}, std::uint64_t{7}},
        std::pair{std::uint64_t{0}, std::uint64_t{0}},
        std::pair{std::uint64_t{0}, std::uint64_t{7}},
        std::pair{std::uint64_t{5}, std::uint64_t{7}}};
    for (const auto& [edit, ticked] : shapes) {
        SCOPED_TRACE(::testing::Message() << edit << " " << ticked);
        const auto source = PendingResumeLedger(edit, ticked);
        const auto bytes = source.encode();
        ASSERT_LT(Version(bytes), 3u);
        ActiveRegionLedger loaded;
        std::string error;
        ASSERT_TRUE(ActiveRegionLedger::decode(bytes, loaded, error)) << error;
        EXPECT_FALSE(loaded.foliage_completion(kStampOwner));
        // Reading such a ledger never invents the register.
        EXPECT_EQ(loaded.encode(), bytes);
        EXPECT_EQ(loaded.canonical_bytes(), source.canonical_bytes());
    }
}

TEST(ActiveRegionLedgerTest, PersistedRegisterIsTheOnlyCompletionEvidence) {
    auto stamped = PendingResumeLedger(7, 7);
    stamped.prepare_foliage_completions(std::array{kStampOwner}, WorldClock(9));
    stamped.commit_foliage_completions();
    EXPECT_EQ(stamped.foliage_completion(kStampOwner), 9u);
    ActiveRegionLedger loaded;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(stamped.encode(), loaded, error)) << error;
    EXPECT_EQ(loaded.foliage_completion(kStampOwner), 9u);
    EXPECT_EQ(loaded.encode(), stamped.encode());
    // A pre-register ledger gains the register only by publishing a window.
    ActiveRegionLedger legacy;
    ASSERT_TRUE(ActiveRegionLedger::decode(PendingResumeLedger(7, 7).encode(), legacy, error))
        << error;
    ASSERT_FALSE(legacy.foliage_completion(kStampOwner));
    legacy.prepare_foliage_completions(std::array{kStampOwner}, WorldClock(9));
    legacy.commit_foliage_completions();
    EXPECT_EQ(legacy.foliage_completion(kStampOwner), 9u);
    EXPECT_EQ(Reload(legacy).foliage_completion(kStampOwner), 9u);
}

TEST(ActiveRegionLedgerTest, HistoricalExtendedV2BytesPreserveEnergyAge) {
    // Fixed historical v2 bytes: Distant(), energy age zero, original checksum.
    const std::string historical(
        "\x41\x52\x4c\x31\x02\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00"
        "\x00\x00\x00\x00\x0a\x00\x00\x00\x00\x00\x00\x00\x02\x00\x00\x00\x02\x00\x00\x00"
        "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x0a\x00\x00\x00"
        "\xfd\xff\xff\xff\x02\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00"
        "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        "\x1a\x00\x00\x00\x04\x00\x14\x00\x00\x00\x01\x00\x00\x00\x0a\x00\x00\x00\xfd\xff"
        "\xff\xff\x00\x00\x00\x00\x00\x00\x00\x00\x11\x00\xdb\xdf\xc9\x73\x1e\xf8",
        198);
    auto expected = Distant();
    ASSERT_TRUE(expected.set_energy_age(kFar, 0));
    ActiveRegionLedger restored;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(historical, restored, error)) << error;
    EXPECT_EQ(restored.records(), expected.records());
    EXPECT_EQ(restored.energy_ages(), expected.energy_ages());
    EXPECT_EQ(restored.canonical_bytes(), expected.canonical_bytes());
    EXPECT_EQ(restored.encode(), expected.encode());
    EXPECT_EQ(Version(restored.encode()), 3u);
}

TEST(ActiveRegionLedgerTest, V3ExtensionsAndHistoricalV2RoundTripEveryCombination) {
    // Fifteen nonempty subsets of types 1/4/5/6, with no, projected or legacy history.
    for (unsigned history = 0; history < 3; ++history) {
        for (unsigned mask = 1; mask < 16; ++mask) {
            SCOPED_TRACE(history);
            SCOPED_TRACE(mask);
            auto ledger = history == 0 ? Distant() : FrozenLedger();
            if (history == 2) {
                auto legacy = ledger.encode();
                legacy.resize(ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes +
                              8);
                legacy[4] = 1;
                Seal(legacy);
                std::string error;
                ASSERT_TRUE(ActiveRegionLedger::decode(legacy, ledger, error)) << error;
            }
            std::string tlvs;
            if (mask & 1u) {
                std::uint64_t id = 0;
                ASSERT_TRUE(ledger.allocate_persistent_id(id));
                EXPECT_EQ(id, 1u);
                tlvs += Tlv(1, LittleEndian(2, 8));
            }
            if (history == 1)
                tlvs += Tlv(2, std::string(1, '\x02'));
            if (mask & 2u) {
                ASSERT_TRUE(ledger.set_energy_age(kFar, 0));
                tlvs += Tlv(4, EnergyAgePayload(1));
            }
            if (mask & 4u) {
                ASSERT_TRUE(ledger.set_water_debts({{kFar, 9}}));
                tlvs += Tlv(5, EnergyAgePayload(1, kFar, 9));
            }
            if (mask & 8u) {
                const std::array completed{RegionWork{kFar, 1, 2, 3, 4}};
                ledger.publish_completed_work(completed);
                tlvs += Tlv(6, EnergyAgePayload(1, kFar, 10));
            }
            const auto encoded = ledger.encode();
            ASSERT_EQ(Version(encoded), 3u);
            const auto offset = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
            EXPECT_EQ(encoded.substr(offset, encoded.size() - offset - 8),
                      LittleEndian(tlvs.size(), 4) + tlvs);
            for (const unsigned version : {2u, 3u}) {
                SCOPED_TRACE(version);
                auto bytes = encoded;
                bytes[4] = static_cast<char>(version);
                Seal(bytes);
                ActiveRegionLedger restored;
                std::string error;
                ASSERT_TRUE(ActiveRegionLedger::decode(bytes, restored, error)) << error;
                EXPECT_EQ(restored.records(), ledger.records());
                EXPECT_EQ(restored.next_persistent_id(), ledger.next_persistent_id());
                EXPECT_EQ(restored.energy_ages(), ledger.energy_ages());
                EXPECT_EQ(restored.water_debts(), ledger.water_debts());
                EXPECT_EQ(restored.completed_work(), ledger.completed_work());
                EXPECT_EQ(restored.canonical_bytes(), ledger.canonical_bytes());
                EXPECT_EQ(restored.encode(), encoded);
            }
        }
    }
}

TEST(ActiveRegionLedgerTest, V4RequiresOneImmutableCanonicalCreatureBinding) {
    const std::string identity(48, 'b');
    auto ledger = Distant();
    const auto unbound = ledger.canonical_bytes();
    EXPECT_FALSE(ledger.bind_creature_content(""));
    EXPECT_FALSE(ledger.bind_creature_content(std::string(48, 'X')));
    EXPECT_EQ(ledger.canonical_bytes(), unbound);
    ASSERT_TRUE(ledger.bind_creature_content(identity));
    EXPECT_TRUE(ledger.bind_creature_content(identity));
    EXPECT_FALSE(ledger.bind_creature_content(std::string(48, 'c')));
    EXPECT_NE(ledger.canonical_bytes(), unbound);
    const auto envelope = [](const std::string& tlvs) {
        auto bytes = Version3With(tlvs);
        bytes[4] = 4;
        Seal(bytes);
        return bytes;
    };
    const auto binding = Tlv(3, identity);
    EXPECT_EQ(ledger.encode(), envelope(binding));
    EXPECT_EQ(Reload(ledger).creature_content(), identity);
    ExpectRefused(Version3With(binding), ActiveRegionLedger::kCorruptMessage);
    for (const auto& tlvs : {std::string{},
                             binding + binding,
                             Tlv(3, identity.substr(1)),
                             Tlv(3, std::string(48, 'g')),
                             binding + Tlv(1, LittleEndian(2, 8))})
        ExpectRefused(envelope(tlvs), ActiveRegionLedger::kCorruptMessage);
    auto combined = FrozenLedger();
    ASSERT_TRUE(combined.bind_creature_content(identity));
    ASSERT_TRUE(combined.reserve_persistent_ids(2));
    ASSERT_TRUE(combined.set_energy_age(kFar, 0));
    const auto restored = Reload(combined);
    EXPECT_EQ(restored.canonical_bytes(), combined.canonical_bytes());
    EXPECT_EQ(restored.encode(), combined.encode());
}

TEST(ActiveRegionLedgerTest, ActivationHistorySurvivesEvictionAndFailedDeliveryPreparation) {
    ActiveRegionLedger ledger;
    ASSERT_TRUE(ledger.bind_creature_content(std::string(48, 'a')));
    ledger.collect_activations(true);
    ledger.activate_owned(kFar, WorldClock{});
    EXPECT_TRUE(ledger.schedule(WorldClock(1)).activations.empty());
    ledger.pin(kFar, true, WorldClock(1));
    const std::vector<RegionKey> expected{kFar};
    ASSERT_EQ(ledger.schedule(WorldClock(2)).activations, expected);
    const auto before = ledger.canonical_bytes();
    EXPECT_THROW(ledger.commit_activation(kFar, 3, [] { throw std::runtime_error("refused"); }),
                 std::runtime_error);
    EXPECT_EQ(ledger.canonical_bytes(), before);
    EXPECT_EQ(ledger.next_persistent_id(), 1u);
    ledger.commit_activation(kFar, 1, [] {});
    EXPECT_NE(ledger.canonical_bytes(), before);
    EXPECT_TRUE(ledger.schedule(WorldClock(3)).activations.empty());
    ledger.pin(kFar, false, WorldClock(3));
    constexpr auto idle = ActiveRegionLedger::kIdleEvictionTicks + 3;
    ledger.schedule(WorldClock(idle), {}, {}, {}, [](RegionKey) { return false; });
    ASSERT_TRUE(ledger.records().empty());
    auto restored = Reload(ledger);
    EXPECT_EQ(ledger.canonical_bytes(), restored.canonical_bytes());
    ASSERT_TRUE(restored.population_decided(kFar));
    restored.collect_activations(true);
    restored.mark_edited(kFar, WorldClock(idle));
    ASSERT_EQ(restored.schedule(WorldClock(idle + 1)).activations, expected);
    EXPECT_THROW(restored.commit_activation(kFar, 2, [] {}), std::invalid_argument);
    restored.commit_activation(kFar, 1, [] {});
    EXPECT_TRUE(restored.schedule(WorldClock(idle + 2)).activations.empty());
    EXPECT_EQ(restored.next_persistent_id(), 1u);

    // The final byte of the last history row is a strict pending flag.
    auto corrupt = restored.encode();
    corrupt.at(corrupt.size() - 9) = 2;
    Seal(corrupt);
    ExpectRefused(corrupt, ActiveRegionLedger::kCorruptMessage);
}

TEST(ActiveRegionLedgerTest, PendingDirectThawDeliversOnceAcrossSaveWithoutReseeding) {
    auto ledger = Distant({0, 1, 1});
    ASSERT_TRUE(ledger.bind_creature_content(std::string(48, 'a')));
    ledger.collect_activations(true);
    const std::vector<RegionKey> expected{kFar};
    ASSERT_EQ(Step(ledger, 2, 0).activations, expected);
    ledger.commit_activation(kFar, 2, [] {});
    ASSERT_TRUE(Step(ledger, 3, 1).activations.empty());
    ASSERT_TRUE(Step(ledger, 4, 1).activations.empty());
    ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Frozen);
    ledger.mark_edited(kFar, WorldClock(4));
    ASSERT_EQ(Step(ledger, 5, 1).activations, expected);
    auto resumed = Reload(ledger);
    resumed.collect_activations(true);
    ASSERT_EQ(Step(resumed, 6, 0).activations, expected);
    EXPECT_TRUE(resumed.population_decided(kFar));
    resumed.commit_activation(kFar, 2, [] {});
    EXPECT_TRUE(Step(resumed, 7, 0).activations.empty());
}

TEST(ActiveRegionLedgerTest, V4CreatureLedgerCarriesFoliageCompletions) {
    const std::string identity(48, 'b');
    auto ledger = PendingResumeLedger(7, 7);
    ASSERT_TRUE(ledger.bind_creature_content(identity));
    ledger.prepare_foliage_completions(std::array{kStampOwner}, WorldClock(9));
    ledger.commit_foliage_completions();
    const auto bytes = ledger.encode();
    EXPECT_EQ(static_cast<std::uint8_t>(bytes[4]), ActiveRegionLedger::kCreatureContentVersion);
    const auto restored = Reload(ledger);
    EXPECT_EQ(restored.creature_content(), identity);
    EXPECT_EQ(restored.foliage_completion(kStampOwner), 9u);
    EXPECT_EQ(restored.encode(), bytes);
}

TEST(ActiveRegionLedgerTest, V3RefusalMatrixLeavesDestinationUnchanged) {
    const auto allocator = Tlv(1, LittleEndian(2, 8));
    const auto projection = Tlv(2, std::string(1, '\x02'));
    const auto ages = Tlv(4, EnergyAgePayload(1));
    const auto debt = Tlv(5, EnergyAgePayload(1, kFar, 9));
    const auto completed = Tlv(6, EnergyAgePayload(1, kFar, 10));
    for (const auto type : {0u, 3u, 7u, 65535u})
        ExpectRefused(Version3With(Tlv(type, LittleEndian(2, 8))),
                      ActiveRegionLedger::kCorruptMessage);
    for (const auto& tlv : {allocator, projection, ages, debt, completed}) {
        const auto envelope = [&](const std::string& malformed) {
            return tlv == projection ? Version3With(allocator + malformed, FrozenLedger())
                                     : Version3With(malformed);
        };
        ExpectRefused(envelope(tlv + tlv), ActiveRegionLedger::kCorruptMessage);
        // Exact lengths are required, even when the outer block length is correct.
        auto short_value = tlv;
        short_value[2] = static_cast<char>(static_cast<unsigned char>(tlv[2]) - 1u);
        short_value.pop_back();
        ExpectRefused(envelope(short_value), ActiveRegionLedger::kCorruptMessage);
        auto long_value = tlv;
        long_value[2] = static_cast<char>(static_cast<unsigned char>(tlv[2]) + 1u);
        long_value += 'x';
        ExpectRefused(envelope(long_value), ActiveRegionLedger::kCorruptMessage);
    }
    for (const char value : {'\0', '\x01', '\x03'})
        ExpectRefused(Version3With(allocator + Tlv(2, std::string(1, value)), FrozenLedger()),
                      value == 3 ? ActiveRegionLedger::kProjectionMessage
                                 : ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version3With(completed + allocator), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version3With(debt + ages), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version3With(projection + allocator, FrozenLedger()),
                  ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version3With(allocator.substr(0, 5)), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version3With(allocator.substr(0, allocator.size() - 1)),
                  ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version3With(""), ActiveRegionLedger::kCorruptMessage);
    // V3 is reserved for the extended contract; a type-2-only envelope stays v2.
    auto redundant = FrozenLedger().encode();
    redundant[4] = 3;
    Seal(redundant);
    ExpectRefused(redundant, ActiveRegionLedger::kCorruptMessage);
    for (const unsigned version : {0u, 4u, 5u}) {
        auto unknown = Version3With(allocator);
        unknown[4] = static_cast<char>(version);
        Seal(unknown);
        ExpectRefused(unknown,
                      version == 5 ? ActiveRegionLedger::kFutureMessage
                                   : ActiveRegionLedger::kCorruptMessage);
    }
    const auto good = Version3With(allocator + ages + debt + completed);
    for (std::size_t size = 0; size < good.size(); ++size)
        ExpectRefused(good.substr(0, size), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(good + "x", ActiveRegionLedger::kCorruptMessage);
    auto bad_checksum = good;
    bad_checksum.back() ^= 1;
    ExpectRefused(bad_checksum, ActiveRegionLedger::kCorruptMessage);
    auto bad_block_length = good;
    bad_block_length[ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes] = 1;
    Seal(bad_block_length);
    ExpectRefused(bad_block_length, ActiveRegionLedger::kCorruptMessage);
    // Compatibility normalization must still refuse noncanonical record/header bytes.
    auto historical = Version2With(allocator);
    historical[43] = static_cast<char>(0x80); // negative-zero absent anchor X
    Seal(historical);
    ExpectRefused(historical, ActiveRegionLedger::kCorruptMessage);
}

TEST(ActiveRegionLedgerTest, EnergyAgeZeroIsDurableAndEmptyMapKeepsLegacyBytes) {
    auto ledger = Distant();
    const auto legacy = ledger.encode();
    const auto canonical = ledger.canonical_bytes();
    EXPECT_EQ(canonical.find("|energy_age:"), std::string::npos);
    EXPECT_EQ(Version(legacy), 1u);
    ASSERT_TRUE(ledger.set_energy_age(kFar, 0));
    const auto encoded = ledger.encode();
    EXPECT_EQ(encoded, Version3With(Tlv(4, EnergyAgePayload(1))));
    EXPECT_NE(ledger.canonical_bytes().find("|energy_age:"), std::string::npos);
    auto restored = Reload(ledger);
    EXPECT_EQ(restored.energy_ages(), (ActiveRegionLedger::EnergyAges{{kFar, 0}}));
    EXPECT_EQ(restored.encode(), encoded);
    EXPECT_EQ(restored.canonical_bytes(), ledger.canonical_bytes());
    restored.reset_energy_ages();
    EXPECT_EQ(restored.encode(), legacy);
    EXPECT_EQ(restored.canonical_bytes(), canonical);
    ActiveRegionLedger fresh;
    EXPECT_TRUE(fresh.energy_ages().empty());
    fresh.reset_energy_ages();
    EXPECT_TRUE(fresh.canonical_bytes().empty());
    EXPECT_EQ(fresh.encode(), ActiveRegionLedger{}.encode());
}

TEST(ActiveRegionLedgerTest, EnergyAgeSettersRefuseTransactionally) {
    auto ledger = Distant();
    ASSERT_TRUE(ledger.set_energy_age(kFar, 7));
    std::uint64_t read_age = 99;
    EXPECT_FALSE(ledger.energy_age({11, -3}, read_age));
    EXPECT_EQ(read_age, 99u);
    ASSERT_TRUE(ledger.energy_age(kFar, read_age));
    EXPECT_EQ(read_age, 7u);
    const auto before = ledger.encode();
    EXPECT_FALSE(ledger.set_energy_age({11, -3}, 9));
    EXPECT_FALSE(ledger.set_energy_age(kFar, WorldClock::kTickLimit));
    EXPECT_FALSE(ledger.set_energy_age(kFar, UINT64_MAX));
    EXPECT_FALSE(ledger.set_energy_ages({{kFar, 4}, {{11, -3}, 2}}));
    EXPECT_FALSE(ledger.set_energy_ages({{kFar, WorldClock::kTickLimit}}));
    EXPECT_EQ(ledger.encode(), before);
    ASSERT_TRUE(ledger.set_energy_ages({{kFar, WorldClock::kTickLimit - 1}}));
    EXPECT_EQ(Reload(ledger).energy_ages().at(kFar), WorldClock::kTickLimit - 1);
    ASSERT_TRUE(ledger.set_energy_ages({}));
    EXPECT_TRUE(ledger.energy_ages().empty());
}

TEST(ActiveRegionLedgerTest, EnergyAgeResealedCorruptionRefusesWithoutChangingOutput) {
    // Count zero is noncanonical even if the checksum and length are valid.
    ExpectRefused(Version2With(Tlv(4, LittleEndian(0, 4))), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(4, EnergyAgePayload(1, {11, -3}, 0))),
                  ActiveRegionLedger::kCorruptMessage);
    for (const auto age : {WorldClock::kTickLimit, UINT64_MAX})
        ExpectRefused(Version2With(Tlv(4, EnergyAgePayload(1, kFar, age))),
                      ActiveRegionLedger::kCorruptMessage);
    // Count beyond owner capacity, wrong width, duplicate TLV, unsupported identity.
    ExpectRefused(Version2With(Tlv(4, EnergyAgePayload(ActiveRegionLedger::kMaxRegions + 1))),
                  ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(4, EnergyAgePayload(1) + "x")),
                  ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(4, std::string(3, '\0'))), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(4, EnergyAgePayload(1).substr(0, 19))),
                  ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(4, EnergyAgePayload(1)) + Tlv(4, EnergyAgePayload(1))),
                  ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(5, LittleEndian(1, 8))), ActiveRegionLedger::kCorruptMessage);
}

TEST(ActiveRegionLedgerTest, EnergyAgeDuplicateAndDescendingOwnersRefuse) {
    auto ledger = Distant();
    const RegionKey other{11, -3};
    ledger.mark_edited(other, WorldClock(1));
    ASSERT_TRUE(ledger.set_energy_ages({{kFar, 0}, {other, 17}}));
    const auto good = ledger.encode();
    auto restored = Reload(ledger);
    EXPECT_EQ(restored.encode(), good);
    const auto extension = ActiveRegionLedger::kHeaderBytes + 2 * ActiveRegionLedger::kRecordBytes;
    // ext_len(4), type(2), length(4), count(4), two records each 16 bytes.
    for (const bool duplicate : {true, false}) {
        auto corrupt = good;
        const auto first = extension + 14;
        const auto second = first + 16;
        if (duplicate)
            corrupt.replace(second, 8, corrupt.substr(first, 8));
        else {
            const auto a = corrupt.substr(first, 16), b = corrupt.substr(second, 16);
            corrupt.replace(first, 16, b);
            corrupt.replace(second, 16, a);
        }
        Seal(corrupt);
        ExpectRefused(corrupt, ActiveRegionLedger::kCorruptMessage);
    }
}

TEST(ActiveRegionLedgerTest, ZeroEnergyAgeOwnsAnIdleRecordUntilExplicitReset) {
    auto ledger = HomeVisit();
    const auto owner = Keys(ledger).front();
    ASSERT_TRUE(ledger.set_energy_age(owner, 0));
    Idle(ledger, 1 + kIdle, kNobodyOwns);
    ASSERT_EQ(ledger.records().size(), 1u);
    EXPECT_TRUE(ledger.records().contains(owner));
    EXPECT_EQ(Reload(ledger).energy_ages().at(owner), 0u);
    ledger.reset_energy_ages();
    Idle(ledger, 2 + kIdle, kNobodyOwns);
    EXPECT_TRUE(ledger.records().empty());
}

TEST(ActiveRegionLedgerTest, EnergyAgeAbsencePreservesFixedEnvelopeChecksums) {
    // Hand-traced little-endian envelopes, including their FNV-1a trailers:
    // empty: 56-byte default header, no records, checksum c2eea1fd46b2c6af.
    // Distant: tick/ceiling 1, config (10,2,2), key (10,-3), edited, Active,
    // last_ticked/last_decision 1, all other record fields zero; checksum dcf271c4b8a1f655.
    // Frozen: tick/ceiling 3, config (0,1,1), same key, edited, Frozen, shift=phase=1,
    // last_ticked 1, frozen_at/last_decision 3, pressure 1, digest 123456789abcdef0,
    // all other record fields zero; type-2 TLV; checksum d6924bc3a0f53b4c.
    const auto empty_bytes = ActiveRegionLedger{}.encode();
    const auto active_bytes = Distant().encode();
    const auto frozen_bytes = FrozenLedger().encode();
    EXPECT_EQ(empty_bytes.size(), 64u);
    EXPECT_EQ(Fnv1a64(empty_bytes), 0xa9ccafb1d28bb8e4ull);
    EXPECT_EQ(active_bytes.size(), 168u);
    EXPECT_EQ(Fnv1a64(active_bytes), 0xfd5b54283aa8f432ull);
    EXPECT_EQ(frozen_bytes.size(), 179u);
    EXPECT_EQ(Fnv1a64(frozen_bytes), 0x653727d655e8db0aull);
}

TEST(ActiveRegionLedgerTest, EnergyAgeCoexistsWithProjectionInAscendingOrder) {
    auto ledger = FrozenLedger();
    ASSERT_TRUE(ledger.set_energy_age(kFar, 6));
    const auto bytes = ledger.encode();
    const auto projection_tlv = Tlv(2, std::string(1, '\x02'));
    const auto ages_tlv = Tlv(4, EnergyAgePayload(1, kFar, 6));
    const auto extensions = projection_tlv + ages_tlv;
    const auto offset = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
    EXPECT_EQ(bytes.substr(offset, bytes.size() - offset - 8),
              LittleEndian(extensions.size(), 4) + extensions);
    const auto restored = Reload(ledger);
    EXPECT_EQ(restored.encode(), bytes);
    EXPECT_EQ(restored.canonical_bytes(), ledger.canonical_bytes());
    EXPECT_EQ(restored.energy_ages().at(kFar), 6u);
    auto descending = bytes.substr(0, offset) + LittleEndian(extensions.size(), 4) + ages_tlv +
                      projection_tlv + std::string(8, '\0');
    Seal(descending);
    ExpectRefused(descending, ActiveRegionLedger::kCorruptMessage);
}

TEST(ActiveRegionLedgerTest, EnergyAgePreservesLegacyFrozenProjectionUntilRefresh) {
    auto original = FrozenLedger();
    const auto projected = original.encode();
    const auto offset = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
    auto legacy = projected.substr(0, offset) + std::string(8, '\0');
    legacy[4] = 1;
    Seal(legacy);
    ActiveRegionLedger restored;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(legacy, restored, error)) << error;
    ASSERT_TRUE(restored.set_energy_age(kFar, 0));
    const auto encoded = restored.encode();
    const auto ages_tlv = Tlv(4, EnergyAgePayload(1));
    EXPECT_EQ(Version(encoded), 3u);
    EXPECT_EQ(encoded.substr(offset, encoded.size() - offset - 8),
              LittleEndian(ages_tlv.size(), 4) + ages_tlv);
    restored = Reload(restored);
    EXPECT_EQ(restored.encode(), encoded);
    EXPECT_EQ(restored.records(), original.records());
    restored.reset_energy_ages();
    EXPECT_EQ(restored.encode(), legacy);
    EXPECT_EQ(restored.canonical_bytes(), original.canonical_bytes());

    ASSERT_TRUE(restored.set_energy_age(kFar, 0));
    restored.mark_edited(kFar, WorldClock(3));
    for (std::uint64_t tick = 4; tick <= 6; ++tick)
        Step(restored, tick, 1);
    ASSERT_EQ(restored.records().at(kFar).frozen_at, 6u);
    const auto refreshed = restored.encode();
    const auto extensions = Tlv(2, std::string(1, '\x02')) + ages_tlv;
    EXPECT_EQ(refreshed.substr(offset, refreshed.size() - offset - 8),
              LittleEndian(extensions.size(), 4) + extensions);
    EXPECT_EQ(Reload(restored).encode(), refreshed);
}

namespace {
RegionKey CapacityKey(std::uint32_t index) {
    return {static_cast<std::int32_t>(index % 1024u), static_cast<std::int32_t>(index / 1024u)};
}
} // namespace

TEST(ActiveRegionLedgerTest, PreparedFoliageCompletionCapacityThrowsBeforeStaging) {
    ActiveRegionLedger ledger;
    for (std::uint32_t index = 0; index + 1 < ActiveRegionLedger::kMaxRegions; ++index)
        ledger.activate_owned(CapacityKey(index), WorldClock{});
    // Six stamps cost 4 + 10 + 16*6 = 110 of the remaining 115 bytes.
    for (std::uint32_t index = 0; index < 6; ++index) {
        ledger.prepare_foliage_completions(std::array{CapacityKey(index)}, WorldClock{});
        ledger.commit_foliage_completions();
    }
    const auto before = ledger.encode();
    EXPECT_EQ(ActiveRegionLedger::kMaxFileBytes - before.size(), 5u);
    EXPECT_THROW(ledger.prepare_foliage_completions(std::array{CapacityKey(6)}, WorldClock(1)),
                 std::length_error);
    // The refusal leaves no half-staged stamp and the next commit is a no-op.
    ledger.commit_foliage_completions();
    EXPECT_FALSE(ledger.foliage_completion(CapacityKey(6)));
    EXPECT_EQ(ledger.header_tick(), 0u);
    EXPECT_EQ(ledger.encode(), before);
    // Replacing an existing stamp adds no bytes and still fits.
    EXPECT_NO_THROW(ledger.prepare_foliage_completions(std::array{CapacityKey(0)}, WorldClock{}));
    ledger.commit_foliage_completions();
    EXPECT_EQ(ledger.encode(), before);
}

TEST(ActiveRegionLedgerTest, FoliageCompletionCapacityIncludesEveryRegisterAndAdmission) {
    ActiveRegionLedger ledger;
    // At most 2^20 records, matching the existing envelope-cap regressions.
    for (std::uint32_t index = 0; index + 1 < ActiveRegionLedger::kMaxRegions; ++index)
        ledger.activate_owned(CapacityKey(index), WorldClock{});
    const auto missing = CapacityKey(ActiveRegionLedger::kMaxRegions - 1);
    EXPECT_THROW(ledger.mark_materialized_edit(missing, WorldClock(1)), std::length_error);
    EXPECT_FALSE(ledger.records().contains(missing));
    EXPECT_EQ(ledger.header_tick(), 0u);
    // Six stamps cost 4 + 10 + 16*6 = 110 of the remaining 115 bytes.
    for (std::uint32_t index = 0; index < 6; ++index)
        ledger.mark_materialized_edit(CapacityKey(index), WorldClock{});
    const auto before = ledger.encode();
    EXPECT_EQ(ActiveRegionLedger::kMaxFileBytes - before.size(), 5u);
    EXPECT_THROW(ledger.mark_materialized_edit(CapacityKey(6), WorldClock(1)), std::length_error);
    EXPECT_FALSE(ledger.foliage_completion(CapacityKey(6)));
    EXPECT_FALSE(ledger.records().at(CapacityKey(6)).edited);
    EXPECT_EQ(ledger.header_tick(), 0u);
    EXPECT_FALSE(ledger.can_activate(missing));
    EXPECT_THROW(ledger.activate_owned(missing, WorldClock{}), std::length_error);
    std::uint64_t id = 99;
    EXPECT_THROW(ledger.allocate_persistent_id(id), std::length_error);
    EXPECT_EQ(id, 99u);
    EXPECT_FALSE(ledger.set_energy_age(CapacityKey(0), 0));
    EXPECT_FALSE(ledger.set_energy_ages({{CapacityKey(0), 0}}));
    EXPECT_FALSE(ledger.set_water_debts({{CapacityKey(0), 1}}));
    const std::array patches{ActiveRegionLedger::WaterPatch{CapacityKey(0), 1, 2}};
    ActiveRegionLedger::WaterDebts scratch{{missing, 17}};
    EXPECT_FALSE(ledger.prepare_water_patch(patches, scratch));
    EXPECT_EQ(scratch, (ActiveRegionLedger::WaterDebts{{missing, 17}}));
    const std::array work{RegionWork{CapacityKey(0), 1, 0, 0, 0}};
    EXPECT_THROW(ledger.publish_completed_work(work), std::length_error);
    const std::array ages{std::pair{CapacityKey(0), std::uint64_t{0}}};
    EXPECT_FALSE(ledger.prepare_energy_work(ages, {}, 1));
    EXPECT_FALSE(ledger.prepare_energy_work({}, work, 1));
    EXPECT_FALSE(ledger.prepare_energy_work({}, {}, 2));
    EXPECT_EQ(ledger.encode(), before);
    EXPECT_NO_THROW(ledger.mark_materialized_edit(CapacityKey(0), WorldClock{}));
    EXPECT_EQ(ledger.encode(), before);
    ledger.set_local_anchor({-5120, 0, -5120});
    EXPECT_GT(ledger.schedule(WorldClock(1)).rejected.capacity, 0u);
    EXPECT_EQ(ledger.records().size(), ActiveRegionLedger::kMaxRegions - 1);
    EXPECT_LE(ledger.encode().size(), ActiveRegionLedger::kMaxFileBytes);
}

TEST(ActiveRegionLedgerTest, EnergyAgesThePersistedFileCannotHoldAreRefused) {
    EXPECT_EQ(ActiveRegionLedger::kMaxFileBytes, 109051979u);
    ActiveRegionLedger ledger;
    for (std::uint32_t index = 0; index < ActiveRegionLedger::kMaxRegions; ++index)
        ledger.mark_edited(CapacityKey(index), WorldClock{});
    ASSERT_EQ(ledger.records().size(), ActiveRegionLedger::kMaxRegions);
    // A first completion cannot fit for either an existing or a new owner.
    EXPECT_THROW(ledger.mark_materialized_edit(CapacityKey(0), WorldClock(1)), std::length_error);
    EXPECT_THROW(ledger.mark_materialized_edit({32767, 32767}, WorldClock(1)), std::length_error);
    EXPECT_FALSE(ledger.foliage_completion(CapacityKey(0)));
    EXPECT_FALSE(ledger.records().contains({32767, 32767}));
    EXPECT_EQ(ledger.header_tick(), 0u);
    // 56 + 104 * 2^20 + 4 + (6 + 4 + 16) + 8 = 109051998 > 109051979.
    EXPECT_FALSE(ledger.set_energy_age({0, 0}, 0));
    EXPECT_FALSE(ledger.set_energy_ages({{{0, 0}, 0}}));
    EXPECT_TRUE(ledger.energy_ages().empty());
    EXPECT_NO_THROW({
        const auto bytes = ledger.encode();
        (void)bytes;
    });
}

TEST(ActiveRegionLedgerTest, WaterDebtsThePersistedFileCannotHoldAreRefused) {
    ActiveRegionLedger ledger;
    for (std::uint32_t index = 0; index < ActiveRegionLedger::kMaxRegions; ++index)
        ledger.mark_edited(CapacityKey(index), WorldClock{});
    ASSERT_EQ(ledger.records().size(), ActiveRegionLedger::kMaxRegions);
    EXPECT_FALSE(ledger.set_water_debts({{{0, 0}, 1}}));
    EXPECT_TRUE(ledger.water_debts().empty());
    EXPECT_NO_THROW({
        const auto bytes = ledger.encode();
        (void)bytes;
    });
}

TEST(ActiveRegionLedgerTest, ActivationRefusesBeforeRecordsOutgrowStoredEnergyAges) {
    ActiveRegionLedger ledger;
    for (std::uint32_t index = 0; index + 1 < ActiveRegionLedger::kMaxRegions; ++index)
        ledger.mark_edited(CapacityKey(index), WorldClock{});
    ASSERT_TRUE(ledger.set_energy_age({0, 0}, 0));
    const auto before = ledger.encode();
    EXPECT_THROW(ledger.mark_edited(CapacityKey(ActiveRegionLedger::kMaxRegions - 1), WorldClock{}),
                 std::length_error);
    EXPECT_EQ(ledger.energy_ages(), (ActiveRegionLedger::EnergyAges{{{0, 0}, 0}}));
    EXPECT_EQ(ledger.records().size(), ActiveRegionLedger::kMaxRegions - 1);
    EXPECT_EQ(ledger.encode(), before);
}

TEST(ActiveRegionLedgerTest, RecordAdmissionCountsAllRetainedExtensionsAtBoundary) {
    ActiveRegionLedger ledger;
    const auto limit = ActiveRegionLedger::kMaxRegions - 1;
    for (std::uint32_t index = 0; index + 1 < limit; ++index)
        ledger.mark_edited(CapacityKey(index), WorldClock{});
    std::uint64_t id = 0;
    ASSERT_TRUE(ledger.allocate_persistent_id(id));
    ASSERT_TRUE(ledger.set_energy_age(CapacityKey(0), 7));
    ASSERT_TRUE(ledger.set_water_debts({{CapacityKey(0), 9}}));
    const std::array completed{RegionWork{CapacityKey(0), 1, 2, 3, 4}};
    ledger.publish_completed_work(completed);
    ASSERT_EQ(ledger.records().size(), limit - 1);
    EXPECT_LE(ledger.encode().size(), ActiveRegionLedger::kMaxFileBytes);
    ledger.mark_edited(CapacityKey(limit - 1), WorldClock{});
    ASSERT_EQ(ledger.records().size(), limit);
    const auto before = ledger.encode();
    EXPECT_LE(before.size(), ActiveRegionLedger::kMaxFileBytes);
    EXPECT_FALSE(ledger.can_activate(CapacityKey(limit)));
    EXPECT_THROW(ledger.activate_owned(CapacityKey(limit), WorldClock{}), std::length_error);
    EXPECT_THROW(ledger.mark_edited(CapacityKey(limit), WorldClock{}), std::length_error);
    EXPECT_THROW(ledger.pin(CapacityKey(limit), true, WorldClock{}), std::length_error);
    EXPECT_EQ(ledger.records().size(), limit);
    EXPECT_EQ(ledger.encode(), before);
    EXPECT_TRUE(ledger.can_activate(CapacityKey(0)));
    EXPECT_NO_THROW(ledger.activate_owned(CapacityKey(0), WorldClock{}));
    EXPECT_NO_THROW(ledger.mark_edited(CapacityKey(0), WorldClock{}));
    EXPECT_NO_THROW(ledger.pin(CapacityKey(0), true, WorldClock{}));
    ledger.set_local_anchor({-5120, 0, -5120});
    const auto scheduled = ledger.schedule(WorldClock(1));
    EXPECT_GT(scheduled.rejected.capacity, 0u);
    EXPECT_EQ(ledger.records().size(), limit);
    EXPECT_LE(ledger.encode().size(), ActiveRegionLedger::kMaxFileBytes);
}

TEST(ActiveRegionLedgerTest, ScheduleCarriesEnergyAgesThroughRefusalAndSuccess) {
    auto ledger = Distant();
    ASSERT_TRUE(ledger.set_energy_age(kFar, 7));
    const auto before = ledger.encode();
    EXPECT_THROW(Step(ledger, 1, 0), std::invalid_argument);
    EXPECT_EQ(ledger.energy_ages(), (ActiveRegionLedger::EnergyAges{{kFar, 7}}));
    EXPECT_EQ(ledger.encode(), before);
    Step(ledger, 2, 0);
    EXPECT_EQ(ledger.energy_ages(), (ActiveRegionLedger::EnergyAges{{kFar, 7}}));
}

TEST(ActiveRegionLedgerTest, FreezeDigestReadsOriginalEnergyAgesBeforeScheduleCommits) {
    auto ledger = Distant({0, 1, 1});
    ASSERT_TRUE(ledger.set_energy_age(kFar, 7));
    Step(ledger, 2, 1);
    ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Reduced);
    const auto before = ledger;
    const std::array work{RegionWork{kFar, 1, 0, 0, 0}};
    unsigned digest_calls = 0;
    const auto digest = [&](RegionKey key) {
        ++digest_calls;
        EXPECT_EQ(key, kFar);
        const auto age = ledger.energy_ages().at(key);
        EXPECT_EQ(age, 7u);
        EXPECT_EQ(ledger.energy_ages(), before.energy_ages());
        EXPECT_EQ(ledger.records(), before.records());
        EXPECT_EQ(ledger.canonical_bytes(), before.canonical_bytes());
        return age;
    };
    RegionSchedule schedule;
    ASSERT_NO_THROW(schedule = ledger.schedule(WorldClock(3), {}, work, digest));
    EXPECT_EQ(digest_calls, 1u);
    ASSERT_EQ(schedule.transitions.size(), 1u);
    EXPECT_EQ(schedule.transitions.front().key, kFar);
    EXPECT_EQ(schedule.transitions.front().from, RegionState::Reduced);
    EXPECT_EQ(schedule.transitions.front().to, RegionState::Frozen);
    EXPECT_EQ(ledger.records().at(kFar).state, RegionState::Frozen);
    EXPECT_EQ(ledger.records().at(kFar).frozen_at, 3u);
    EXPECT_EQ(ledger.records().at(kFar).frozen_digest, 7u);
    EXPECT_EQ(ledger.energy_ages(), before.energy_ages());
}

TEST(ActiveRegionLedgerTest, ThrowingFreezeDigestPreservesRecordsEnergyAgesAndCanonicalBytes) {
    auto ledger = Distant({0, 1, 1});
    ASSERT_TRUE(ledger.set_energy_age(kFar, 7));
    Step(ledger, 2, 1);
    ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Reduced);
    const auto before = ledger;
    const std::array work{RegionWork{kFar, 1, 0, 0, 0}};
    bool read_age = false;
    const auto digest = [&](RegionKey key) -> std::uint64_t {
        EXPECT_EQ(ledger.energy_ages().at(key), 7u);
        read_age = true;
        throw std::runtime_error("IO failure");
    };
    EXPECT_THROW(ledger.schedule(WorldClock(3), {}, work, digest), std::runtime_error);
    EXPECT_TRUE(read_age);
    EXPECT_EQ(ledger.records(), before.records());
    EXPECT_EQ(ledger.energy_ages(), before.energy_ages());
    EXPECT_EQ(ledger.canonical_bytes(), before.canonical_bytes());
    EXPECT_EQ(ledger.encode(), before.encode());
}

TEST(ActiveRegionLedgerTest, EvictedActiveDueKeysPreserveSurvivorOrderAndTrace) {
    auto ledger = HomeVisit();
    const auto keys = Keys(ledger);
    ASSERT_GE(keys.size(), 4u);
    ledger.pin(keys.back(), true, WorldClock(2));
    const std::vector<RegionKey> survivors{keys.back(), keys.front(), keys[2]};
    const RegionKey expired = keys[1];
    ASSERT_TRUE(ledger.energy_ages().empty());
    const auto& record = ledger.records().at(expired);
    ASSERT_EQ(record.state, RegionState::Active);
    ASSERT_EQ(record.last_proximity, 1u);
    ASSERT_FALSE(record.pinned);
    ASSERT_FALSE(record.edited);
    ASSERT_FALSE(record.populated);
    ASSERT_EQ(record.water_cursor, 0u);
    const std::uint64_t due_tick = record.last_proximity + kIdle;
    auto trace_reference = ledger;
    const auto unfiltered = Idle(trace_reference, due_tick);
    ASSERT_NE(std::find(unfiltered.due.begin(), unfiltered.due.end(), expired),
              unfiltered.due.end());
    ASSERT_EQ(trace_reference.records().at(expired).last_ticked, due_tick);
    const auto schedule = Idle(ledger, due_tick, [&survivors](const RegionKey& key) {
        return std::find(survivors.begin(), survivors.end(), key) != survivors.end();
    });
    EXPECT_FALSE(ledger.records().contains(expired));
    EXPECT_EQ(std::find(schedule.due.begin(), schedule.due.end(), expired), schedule.due.end());
    EXPECT_EQ(schedule.due, survivors);
    EXPECT_EQ(schedule.ledger_records, survivors.size());
    EXPECT_EQ(schedule.digest, unfiltered.digest);
    EXPECT_EQ(schedule.transitions, unfiltered.transitions);
    std::vector<RegionWork> surviving_work;
    for (const auto& key : schedule.due) {
        ASSERT_TRUE(ledger.records().contains(key));
        EXPECT_EQ(ledger.records().at(key).last_ticked, due_tick);
        surviving_work.push_back({key, 1, 0, 0, 0});
    }
    const auto next = ledger.schedule(WorldClock(due_tick + 1), {}, surviving_work);
    EXPECT_EQ(next.rejected.work, 0u);
    EXPECT_EQ(next.work, survivors.size());
    EXPECT_EQ(next.due, survivors);
    for (const auto& key : survivors) {
        EXPECT_EQ(ledger.records().at(key).pressure, 1u);
    }
}

TEST(ActiveRegionLedgerTest, EvictedActiveDueKeysCanLeaveAnEmptySchedule) {
    auto ledger = HomeVisit();
    auto trace_reference = ledger;
    const auto unfiltered = Idle(trace_reference, 1 + kIdle);
    ASSERT_FALSE(unfiltered.due.empty());
    const auto schedule = Idle(ledger, 1 + kIdle, kNobodyOwns);
    EXPECT_TRUE(ledger.records().empty());
    EXPECT_TRUE(schedule.due.empty());
    EXPECT_EQ(schedule.ledger_records, 0u);
    EXPECT_EQ(schedule.digest, unfiltered.digest);
    EXPECT_EQ(schedule.transitions, unfiltered.transitions);
}

TEST(ActiveRegionLedgerTest, LegacyFrozenHistoryRoundTripsWithGroundExtensionsUntilRefreeze) {
    const auto original = FrozenLedger();
    const auto projected = original.encode();
    auto legacy = projected.substr(0, projected.size() - 8 - 11) + std::string(8, '\0');
    legacy[4] = 1;
    Seal(legacy);
    // Allocator only, completed work only, and both extensions must preserve legacy history.
    for (const unsigned extensions : {1u, 2u, 3u}) {
        SCOPED_TRACE(extensions);
        ActiveRegionLedger restored;
        std::string error;
        ASSERT_TRUE(ActiveRegionLedger::decode(legacy, restored, error)) << error;
        std::size_t extension_bytes = 0;
        if (extensions & 1u) {
            std::uint64_t id = 0;
            ASSERT_TRUE(restored.allocate_persistent_id(id));
            EXPECT_EQ(id, 1u);
            extension_bytes += 14;
        }
        if (extensions & 2u) {
            const std::array completed{RegionWork{.key = kFar,
                                                  .region_ticks = 1,
                                                  .entity_updates = 0,
                                                  .water_cells = 0,
                                                  .page_updates = 0}};
            restored.publish_completed_work(completed);
            extension_bytes += 26;
        }
        const auto bytes = restored.encode();
        EXPECT_EQ(Version(bytes), 3u);
        // The extension contains only ground TLVs, without declaring projection 2.
        EXPECT_EQ(bytes.size(), legacy.size() + 4 + extension_bytes);
        auto reopened = Reload(restored);
        EXPECT_EQ(reopened.encode(), bytes);
        EXPECT_EQ(reopened.records(), original.records());
        EXPECT_EQ(reopened.next_persistent_id(), restored.next_persistent_id());
        EXPECT_EQ(reopened.completed_work(), restored.completed_work());
        EXPECT_EQ(reopened.canonical_bytes(), restored.canonical_bytes());

        reopened.mark_edited(kFar, WorldClock(3));
        for (std::uint64_t tick = 4; tick <= 6; ++tick)
            Step(reopened, tick, 1);
        ASSERT_EQ(reopened.records().at(kFar).frozen_at, 6u);
        EXPECT_TRUE(reopened.completed_work().empty());
        // Refreezing replaces the last historical digest and now declares projection 2.
        const std::size_t allocator_bytes = (extensions & 1u) ? 14 : 0;
        EXPECT_EQ(reopened.encode().size(), legacy.size() + 4 + allocator_bytes + 7);
        EXPECT_EQ(Reload(reopened).encode(), reopened.encode());
    }
}

TEST(ActiveRegionLedgerTest, PersistentIdsAllocateSequentiallyFromOne) {
    ActiveRegionLedger ledger;
    EXPECT_EQ(ledger.next_persistent_id(), 1u);
    std::uint64_t id = 0;
    for (std::uint64_t expected = 1; expected <= 3; ++expected) {
        ASSERT_TRUE(ledger.allocate_persistent_id(id));
        EXPECT_EQ(id, expected);
    }
    EXPECT_EQ(ledger.next_persistent_id(), 4u);
}

TEST(ActiveRegionLedgerTest, PersistentIdExhaustionRefusesWithoutChanging) {
    const auto limit = ActiveRegionLedger::kPersistentIdLimit;
    ActiveRegionLedger restored;
    std::string error;
    ASSERT_TRUE(
        ActiveRegionLedger::decode(Version2With(Tlv(1, LittleEndian(limit, 8))), restored, error))
        << error;
    EXPECT_EQ(restored.next_persistent_id(), limit);
    std::uint64_t id = 42;
    EXPECT_FALSE(restored.allocate_persistent_id(id));
    EXPECT_EQ(id, 42u);
    EXPECT_EQ(restored.next_persistent_id(), limit);
    for (const std::uint64_t refused : {limit + 1, std::uint64_t{1}, std::uint64_t{0}})
        ExpectRefused(Version2With(Tlv(1, LittleEndian(refused, 8))),
                      ActiveRegionLedger::kCorruptMessage);
}

TEST(ActiveRegionLedgerTest, PersistentIdTlvShapeIsChecked) {
    ExpectRefused(Version2With(Tlv(1, LittleEndian(5, 4))), ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(1, LittleEndian(5, 9))), ActiveRegionLedger::kCorruptMessage);
    // Duplicate, reversed and unknown TLV types.
    ExpectRefused(Version2With(Tlv(1, LittleEndian(5, 8)) + Tlv(1, LittleEndian(6, 8))),
                  ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(2, std::string(1, '\x02')) + Tlv(1, LittleEndian(5, 8))),
                  ActiveRegionLedger::kCorruptMessage);
    ExpectRefused(Version2With(Tlv(3, std::string(1, '\x01'))),
                  ActiveRegionLedger::kCorruptMessage);
    // A redundant digest projection TLV without frozen history is refused.
    ExpectRefused(Version2With(Tlv(2, std::string(1, '\x02'))),
                  ActiveRegionLedger::kCorruptMessage);
}

TEST(ActiveRegionLedgerTest, PersistentIdOnlyEnvelopeRoundTripsByteIdentical) {
    auto ledger = Distant();
    std::uint64_t id = 0;
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(ledger.allocate_persistent_id(id));
    const auto bytes = ledger.encode();
    EXPECT_EQ(Version(bytes), 3u);
    EXPECT_EQ(bytes.size(), 56u + 104u + 4u + 14u + 8u);
    ActiveRegionLedger decoded;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(bytes, decoded, error)) << error;
    EXPECT_EQ(decoded.next_persistent_id(), 4u);
    EXPECT_EQ(decoded.encode(), bytes);
}

TEST(ActiveRegionLedgerTest, PersistentIdWithFrozenHistoryRoundTripsByteIdentical) {
    auto ledger = FrozenLedger();
    std::uint64_t id = 0;
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(ledger.allocate_persistent_id(id));
    const auto bytes = ledger.encode();
    EXPECT_EQ(Version(bytes), 3u);
    EXPECT_EQ(bytes.size(), 56u + 104u + 4u + 21u + 8u);
    // Ascending TLVs: type 1 (next id 4) then type 2 (projection 2).
    EXPECT_EQ(bytes.substr(bytes.size() - 8 - 25, 25),
              std::string("\x15\0\0\0", 4) + std::string("\x01\0\x08\0\0\0", 6) +
                  LittleEndian(4, 8) + std::string("\x02\0\x01\0\0\0\x02", 7));
    ActiveRegionLedger decoded;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(bytes, decoded, error)) << error;
    EXPECT_EQ(decoded.next_persistent_id(), 4u);
    EXPECT_EQ(decoded.encode(), bytes);
}

TEST(ActiveRegionLedgerTest, EncodeStaysVersionOneWhileNextIdIsOne) {
    const ActiveRegionLedger fresh;
    const auto bytes = fresh.encode();
    EXPECT_EQ(Version(bytes), 1u);
    EXPECT_EQ(bytes.size(), 56u + 8u);
}

TEST(ActiveRegionLedgerTest, CanonicalBytesTrackPersistentIdAndAreEmptyOnlyWhenFresh) {
    ActiveRegionLedger ledger;
    EXPECT_TRUE(ledger.canonical_bytes().empty());
    std::uint64_t id = 0;
    ASSERT_TRUE(ledger.allocate_persistent_id(id));
    const auto one = ledger.canonical_bytes();
    EXPECT_FALSE(one.empty());
    EXPECT_NE(one.find("|next_id:2"), std::string::npos);
    ASSERT_TRUE(ledger.allocate_persistent_id(id));
    EXPECT_NE(ledger.canonical_bytes(), one);
    ActiveRegionLedger restored;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(ledger.encode(), restored, error)) << error;
    EXPECT_EQ(restored.canonical_bytes(), ledger.canonical_bytes());
}

TEST(ActiveRegionLedgerTest, AllocatorOnlyLedgerIsSavedAndReloads) {
    const auto dir = Luminumbra::TestSupport::CreateUniqueTempDirectory("arl-allocator-only-");
    ActiveRegionLedger ledger;
    std::uint64_t id = 0;
    for (int i = 0; i < 4; ++i)
        ASSERT_TRUE(ledger.allocate_persistent_id(id));
    ASSERT_EQ(ledger.next_persistent_id(), 5u);
    std::vector<std::string> save_errors;
    EXPECT_TRUE(Luminumbra::Persistence::WorldSaveService::save_active_regions(
        ledger, WorldClock{}, dir, &save_errors));
    EXPECT_TRUE(save_errors.empty());
    EXPECT_TRUE(std::filesystem::exists(
        Luminumbra::Persistence::WorldSaveService::active_regions_path(dir)));
    ActiveRegionLedger restored;
    std::vector<std::string> load_errors;
    EXPECT_TRUE(Luminumbra::Persistence::WorldSaveService::load_active_regions(
        restored, dir, &load_errors));
    EXPECT_TRUE(load_errors.empty());
    EXPECT_EQ(restored.next_persistent_id(), 5u);
    std::filesystem::remove_all(dir);
}

TEST(ActiveRegionLedgerTest, CompletedWorkIsDurableConsumedOnceAndEmptyReplacesIt) {
    auto ledger = Distant();
    const auto empty = ledger.canonical_bytes();
    const std::array completed{RegionWork{kFar, 1, 2, 3, 4}};
    ledger.publish_completed_work(completed);
    EXPECT_NE(ledger.canonical_bytes(), empty);
    EXPECT_EQ(Version(ledger.encode()), 3u);
    auto restored = Reload(ledger);
    EXPECT_EQ(restored.completed_work().at(kFar), 10u);
    EXPECT_EQ(restored.schedule(WorldClock(2)).work, 10u);
    EXPECT_TRUE(restored.completed_work().empty());
    restored.publish_completed_work(completed);
    restored.publish_completed_work({});
    EXPECT_EQ(restored.schedule(WorldClock(3)).work, 0u);
    EXPECT_EQ(Version(restored.encode()), 1u);
}

TEST(ActiveRegionLedgerTest, RestoredClockGapExpiresStaleCompletedWorkOnlyAfterSuccess) {
    auto ledger = Distant();
    const std::array completed{RegionWork{kFar, 100, 0, 0, 0}};
    ledger.publish_completed_work(completed);
    ledger.restore_clock(WorldClock(3));
    const auto before = ledger.canonical_bytes();
    EXPECT_THROW(ledger.schedule(WorldClock(3)), std::invalid_argument);
    EXPECT_EQ(ledger.canonical_bytes(), before);
    EXPECT_EQ(ledger.schedule(WorldClock(4)).work, 0u);
    EXPECT_TRUE(ledger.completed_work().empty());
}

TEST(ActiveRegionLedgerTest, CompletedWorkCodecRefusesUnknownOwnerAndZeroTotalAtomically) {
    auto ledger = Distant();
    const std::array completed{RegionWork{kFar, 1, 0, 0, 0}};
    ledger.publish_completed_work(completed);
    const auto good = ledger.encode();
    const auto extension = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
    // ext_len(4), type(2), length(4), count(4), key(8), total(8), checksum(8).
    for (const bool unknown_owner : {false, true}) {
        auto bytes = good;
        if (unknown_owner)
            bytes[extension + 14] = 99;
        else
            for (std::size_t i = 0; i < 8; ++i)
                bytes[extension + 22 + i] = 0;
        Seal(bytes);
        ExpectRefused(bytes, ActiveRegionLedger::kCorruptMessage);
    }
}

TEST(ActiveRegionLedgerTest, GroundEnergyAndWaterExtensionsRoundTripInAscendingOrder) {
    auto ledger = FrozenLedger();
    std::uint64_t id = 0;
    ASSERT_TRUE(ledger.allocate_persistent_id(id));
    ASSERT_TRUE(ledger.set_energy_age(kFar, 7));
    ASSERT_TRUE(ledger.set_water_debts({{kFar, 9}}));
    const std::array completed{RegionWork{kFar, 1, 2, 3, 4}};
    ledger.publish_completed_work(completed);
    const auto extensions = Tlv(1, LittleEndian(2, 8)) + Tlv(2, std::string(1, '\x02')) +
                            Tlv(4, EnergyAgePayload(1, kFar, 7)) +
                            Tlv(5, EnergyAgePayload(1, kFar, 9)) +
                            Tlv(6, EnergyAgePayload(1, kFar, 10));
    const auto offset = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
    const auto encoded = ledger.encode();
    EXPECT_EQ(encoded.substr(offset, encoded.size() - offset - 8),
              LittleEndian(extensions.size(), 4) + extensions);
    auto descending = encoded;
    const auto reversed =
        Tlv(6, EnergyAgePayload(1, kFar, 10)) + Tlv(5, EnergyAgePayload(1, kFar, 9));
    descending.replace(offset + 4 + 14 + 7 + 26, reversed.size(), reversed);
    Seal(descending);
    ExpectRefused(descending, ActiveRegionLedger::kCorruptMessage);
    const auto loaded = Reload(ledger);
    EXPECT_EQ(loaded.encode(), encoded);
    EXPECT_EQ(loaded.next_persistent_id(), 2u);
    EXPECT_EQ(loaded.energy_ages(), ledger.energy_ages());
    EXPECT_EQ(loaded.water_debts(), ledger.water_debts());
    EXPECT_EQ(loaded.completed_work(), ledger.completed_work());
    EXPECT_EQ(loaded.canonical_bytes(), ledger.canonical_bytes());
}

TEST(ActiveRegionLedgerTest, GroundSettersRefuseTheOriginalFileCapWithoutMutation) {
    ActiveRegionLedger ledger;
    for (std::uint32_t index = 0; index < ActiveRegionLedger::kMaxRegions; ++index)
        ledger.mark_edited(CapacityKey(index), WorldClock{});
    const std::array completed{RegionWork{{0, 0}, 1, 0, 0, 0}};
    EXPECT_THROW(ledger.publish_completed_work(completed), std::length_error);
    EXPECT_TRUE(ledger.completed_work().empty());
    std::uint64_t id = 42;
    const auto visits = ledger.capacity_record_visits();
    EXPECT_THROW(ledger.allocate_persistent_id(id), std::length_error);
    EXPECT_FALSE(ledger.reserve_persistent_ids(2));
    EXPECT_FALSE(ledger.reserve_persistent_ids(ActiveRegionLedger::kPersistentIdLimit));
    EXPECT_TRUE(ledger.reserve_persistent_ids(1));
    EXPECT_EQ(ledger.capacity_record_visits(), visits);
    EXPECT_EQ(id, 42u);
    EXPECT_EQ(ledger.next_persistent_id(), 1u);
    EXPECT_TRUE(ledger.energy_ages().empty());
    EXPECT_LE(ledger.encode().size(), ActiveRegionLedger::kMaxFileBytes);
}

TEST(ActiveRegionLedgerTest, WaterDebtAbsencePreservesExactEnergyAgeEnvelopes) {
    const auto hexadecimal = [](const std::string& bytes) {
        constexpr std::string_view digits = "0123456789abcdef";
        std::string result;
        for (const char character : bytes) {
            const auto byte = static_cast<unsigned char>(character);
            result.push_back(digits[byte >> 4]);
            result.push_back(digits[byte & 15u]);
        }
        return result;
    };
    // Fixed complete envelopes, including the checksum, with only energy ages added.
    auto active = Distant();
    ASSERT_TRUE(active.set_energy_age(kFar, 0));
    EXPECT_TRUE(active.water_debts().empty());
    EXPECT_EQ(hexadecimal(active.encode()),
              "41524c3103000000010000000000000001000000000000000a000000000000000200000002000000"
              "000000000000000000000000010000000a000000fdffffff02000000000000000000000000000000"
              "00000000000000000000000000000000010000000000000000000000000000000000000000000000"
              "01000000000000000000000000000000000000000000000000000000000000000000000000000000"
              "1a000000040014000000010000000a000000fdffffff000000000000000088902af0431f545c");
    auto frozen = FrozenLedger();
    ASSERT_TRUE(frozen.set_energy_age(kFar, 6));
    EXPECT_TRUE(frozen.water_debts().empty());
    EXPECT_EQ(hexadecimal(frozen.encode()),
              "41524c31030000000300000000000000030000000000000000000000000000000100000001000000"
              "000000000000000000000000010000000a000000fdffffff02020100010000000000000000000000"
              "00000000000000000000000000000000010000000000000003000000000000000000000000000000"
              "0300000000000000010000000000000000000000000000000000000000000000f0debc9a78563412"
              "2100000002000100000002040014000000010000000a000000fdffffff0600000000000000fee072"
              "224007f48e");
}

TEST(ActiveRegionLedgerTest, ClearingWaterDebtPreservesBytesDigestsAndScheduling) {
    for (const bool with_ages : {false, true}) {
        auto baseline = Distant({0, 1, 1});
        if (with_ages) {
            ASSERT_TRUE(baseline.set_energy_age(kFar, 0));
        }
        auto cleared = baseline;
        ASSERT_TRUE(cleared.set_water_debts({{kFar, ActiveRegionLedger::kMaxWaterDebt}}));
        cleared = Reload(cleared);
        ASSERT_TRUE(cleared.set_water_debts({}));
        EXPECT_EQ(cleared.encode(), baseline.encode());
        EXPECT_EQ(cleared.canonical_bytes(), baseline.canonical_bytes());
        for (std::uint64_t tick = 2; tick <= 8; ++tick) {
            const auto units = tick < 4 ? 1u : 0u;
            EXPECT_EQ(Step(cleared, tick, units), Step(baseline, tick, units));
            EXPECT_EQ(cleared.encode(), baseline.encode());
            EXPECT_EQ(cleared.canonical_bytes(), baseline.canonical_bytes());
        }
    }
}

TEST(ActiveRegionLedgerTest, WaterDebtEnvelopeIsSparseStrictAndAtomic) {
    auto ledger = Distant();
    ASSERT_TRUE(ledger.set_water_debts({{kFar, ActiveRegionLedger::kMaxWaterDebt}}));
    const auto encoded = ledger.encode();
    EXPECT_EQ(Version(encoded), 3u);
    EXPECT_EQ(Reload(ledger).water_debts(), ledger.water_debts());
    EXPECT_NE(Reload(ledger).canonical_bytes().find("|water_debt:"), std::string::npos);
    EXPECT_FALSE(ledger.set_water_debts({{kFar, 0}}));
    EXPECT_FALSE(ledger.set_water_debts({{kFar, ActiveRegionLedger::kMaxWaterDebt + 1}}));
    EXPECT_FALSE(ledger.set_water_debts({{{9, 9}, 1}}));
    EXPECT_EQ(ledger.encode(), encoded);
    const auto offset = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
    const auto expected = Tlv(5, EnergyAgePayload(1, kFar, ActiveRegionLedger::kMaxWaterDebt));
    EXPECT_EQ(encoded.substr(offset, encoded.size() - offset - 8),
              LittleEndian(expected.size(), 4) + expected);
    for (const auto debt : {std::uint64_t{0}, ActiveRegionLedger::kMaxWaterDebt + 1}) {
        auto malformed = encoded;
        malformed.replace(offset + 22, 8, LittleEndian(debt, 8));
        Seal(malformed);
        ExpectRefused(malformed, ActiveRegionLedger::kCorruptMessage);
    }
    auto unknown = encoded;
    unknown.replace(offset + 14, 8, LittleEndian(9, 4) + LittleEndian(9, 4));
    Seal(unknown);
    ExpectRefused(unknown, ActiveRegionLedger::kCorruptMessage);
    ASSERT_TRUE(ledger.set_water_debts({}));
    EXPECT_EQ(ledger.encode(), Distant().encode());
}

TEST(ActiveRegionLedgerTest, WaterDebtMalformedCountsLengthsAndTypesRefuseAtomically) {
    auto destination = Distant();
    ASSERT_TRUE(destination.set_energy_age(kFar, 7));
    ASSERT_TRUE(destination.set_water_debts({{kFar, 9}}));
    const auto before = destination.encode();
    const auto canonical = destination.canonical_bytes();
    const auto refuse = [&](const std::string& malformed) {
        std::string error;
        EXPECT_FALSE(ActiveRegionLedger::decode(malformed, destination, error));
        EXPECT_EQ(error, ActiveRegionLedger::kCorruptMessage);
        EXPECT_EQ(destination.encode(), before);
        EXPECT_EQ(destination.canonical_bytes(), canonical);
    };
    for (const auto count : {0u, 2u, ActiveRegionLedger::kMaxRegions + 1u, UINT32_MAX}) {
        refuse(Version2With(Tlv(5, EnergyAgePayload(count, kFar, 1))));
    }
    const auto value = EnergyAgePayload(1, kFar, 1);
    for (const auto length : {0u, 3u, 19u, 21u, UINT32_MAX}) {
        refuse(Version2With(LittleEndian(5, 2) + LittleEndian(length, 4) + value));
    }
    refuse(Version2With(Tlv(5, std::string(3, '\0'))));
    refuse(Version2With(Tlv(5, value.substr(0, 19))));
    refuse(Version2With(Tlv(5, value + "x")));
    refuse(Version2With(Tlv(5, LittleEndian(0, 4))));
    refuse(Version2With(Tlv(5, value) + Tlv(5, value)));
    refuse(Version2With(Tlv(3, value)));
    refuse(Version2With(Tlv(7, value)));
    refuse(Version2With(Tlv(5, EnergyAgePayload(1, kFar, UINT64_MAX))));
    for (const auto length : {0u, 25u, 27u, UINT32_MAX}) {
        auto malformed = Version2With(Tlv(5, value));
        const auto offset = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
        malformed.replace(offset, 4, LittleEndian(length, 4));
        Seal(malformed);
        refuse(malformed);
    }
}

TEST(ActiveRegionLedgerTest, WaterDebtDuplicateAndDescendingOwnersRefuse) {
    auto ledger = Distant();
    const RegionKey other{11, -3};
    ledger.mark_edited(other, WorldClock(1));
    ASSERT_TRUE(ledger.set_water_debts({{kFar, 1}, {other, ActiveRegionLedger::kMaxWaterDebt}}));
    const auto good = ledger.encode();
    EXPECT_EQ(Reload(ledger).encode(), good);
    EXPECT_EQ(Reload(ledger).water_debts(), ledger.water_debts());
    const auto offset = ActiveRegionLedger::kHeaderBytes + 2 * ActiveRegionLedger::kRecordBytes;
    for (const bool duplicate : {true, false}) {
        auto malformed = good;
        const auto first = offset + 14;
        const auto second = first + 16;
        if (duplicate) {
            malformed.replace(second, 8, malformed.substr(first, 8));
        } else {
            const auto first_entry = malformed.substr(first, 16);
            const auto second_entry = malformed.substr(second, 16);
            malformed.replace(first, 16, second_entry);
            malformed.replace(second, 16, first_entry);
        }
        Seal(malformed);
        ExpectRefused(malformed, ActiveRegionLedger::kCorruptMessage);
    }
}

TEST(ActiveRegionLedgerTest, WaterDebtOwnsIdleRecordAndCoexistsWithOtherExtensions) {
    auto ledger = HomeVisit();
    const auto owner = Keys(ledger).front();
    ASSERT_TRUE(ledger.set_water_debts({{owner, 1}}));
    ASSERT_TRUE(ledger.set_energy_age(owner, 0));
    ledger = Reload(ledger);
    EXPECT_EQ(ledger.water_debts(), (ActiveRegionLedger::WaterDebts{{owner, 1}}));
    EXPECT_EQ(ledger.energy_ages(), (ActiveRegionLedger::EnergyAges{{owner, 0}}));
    ledger.reset_energy_ages();
    Idle(ledger, 1 + kIdle, kNobodyOwns);
    EXPECT_TRUE(ledger.records().contains(owner));
    ASSERT_EQ(ledger.records().size(), 1u);
    ASSERT_TRUE(ledger.set_water_debts({}));
    Idle(ledger, 2 + kIdle, kNobodyOwns);
    EXPECT_FALSE(ledger.records().contains(owner));

    auto frozen = FrozenLedger();
    ASSERT_TRUE(frozen.set_energy_age(kFar, 6));
    const auto without_debt = frozen.encode();
    const auto canonical_without_debt = frozen.canonical_bytes();
    ASSERT_TRUE(frozen.set_water_debts({{kFar, 1}}));
    const auto encoded = frozen.encode();
    const auto projection = Tlv(2, std::string(1, '\x02'));
    const auto ages = Tlv(4, EnergyAgePayload(1, kFar, 6));
    const auto debts = Tlv(5, EnergyAgePayload(1, kFar, 1));
    const auto extensions = projection + ages + debts;
    const auto offset = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
    EXPECT_EQ(encoded.substr(offset, encoded.size() - offset - 8),
              LittleEndian(extensions.size(), 4) + extensions);
    auto restored = Reload(frozen);
    EXPECT_EQ(restored.encode(), encoded);
    EXPECT_EQ(restored.canonical_bytes(), frozen.canonical_bytes());
    EXPECT_EQ(restored.water_debts(), frozen.water_debts());
    EXPECT_EQ(restored.energy_ages(), frozen.energy_ages());
    auto descending = encoded.substr(0, offset) + LittleEndian(extensions.size(), 4) + projection +
                      debts + ages + std::string(8, '\0');
    Seal(descending);
    ExpectRefused(descending, ActiveRegionLedger::kCorruptMessage);
    ASSERT_TRUE(restored.set_water_debts({}));
    EXPECT_EQ(restored.encode(), without_debt);
    EXPECT_EQ(restored.canonical_bytes(), canonical_without_debt);
}

TEST(ActiveRegionLedgerTest, WaterDebtPreservesLegacyFrozenProjectionUntilRefresh) {
    auto original = FrozenLedger();
    const auto projected = original.encode();
    const auto offset = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
    auto legacy = projected.substr(0, offset) + std::string(8, '\0');
    legacy[4] = 1;
    Seal(legacy);
    ActiveRegionLedger restored;
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(legacy, restored, error)) << error;
    ASSERT_TRUE(restored.set_water_debts({{kFar, 1}}));
    const auto debts = Tlv(5, EnergyAgePayload(1, kFar, 1));
    const auto encoded = restored.encode();
    EXPECT_EQ(encoded.substr(offset, encoded.size() - offset - 8),
              LittleEndian(debts.size(), 4) + debts);
    restored = Reload(restored);
    EXPECT_EQ(restored.encode(), encoded);
    EXPECT_EQ(restored.records(), original.records());
    ASSERT_TRUE(restored.set_water_debts({}));
    EXPECT_EQ(restored.encode(), legacy);
    EXPECT_EQ(restored.canonical_bytes(), original.canonical_bytes());

    ASSERT_TRUE(restored.set_water_debts({{kFar, 1}}));
    restored.mark_edited(kFar, WorldClock(3));
    for (std::uint64_t tick = 4; tick <= 6; ++tick) {
        Step(restored, tick, 1);
    }
    ASSERT_EQ(restored.records().at(kFar).frozen_at, 6u);
    const auto refreshed = restored.encode();
    const auto extensions = Tlv(2, std::string(1, '\x02')) + debts;
    EXPECT_EQ(refreshed.substr(offset, refreshed.size() - offset - 8),
              LittleEndian(extensions.size(), 4) + extensions);
    EXPECT_EQ(Reload(restored).encode(), refreshed);
}

TEST(ActiveRegionLedgerTest, ResumeAcknowledgementClearsOnlyMatchingThawedStampOnce) {
    auto ledger = FrozenLedger();
    const auto frozen = ledger.records().at(kFar).frozen_at;
    ASSERT_GT(frozen, 0u);
    const auto still_frozen = ledger.encode();
    EXPECT_FALSE(ledger.acknowledge_resume(kFar, frozen));
    EXPECT_EQ(ledger.encode(), still_frozen);
    // pin advances the header ceiling; scheduling needs the next absolute tick.
    ledger.pin(kFar, true, WorldClock(ledger.tick()));
    Step(ledger, 4, 0);
    ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Active);
    const auto thawed = ledger.encode();
    EXPECT_FALSE(ledger.acknowledge_resume(kFar, 0));
    EXPECT_FALSE(ledger.acknowledge_resume(kFar, frozen + 1));
    EXPECT_EQ(ledger.encode(), thawed);
    ASSERT_TRUE(ledger.acknowledge_resume(kFar, frozen));
    EXPECT_EQ(Reload(ledger).records().at(kFar).frozen_at, 0u);
    EXPECT_EQ(Reload(ledger).records().at(kFar).last_ticked, ledger.tick());
    const auto committed = ledger.encode();
    EXPECT_FALSE(ledger.acknowledge_resume(kFar, frozen));
    EXPECT_FALSE(ledger.acknowledge_resume({8, 8}, frozen));
    EXPECT_EQ(ledger.encode(), committed);
    auto restored = Reload(ledger);
    EXPECT_FALSE(restored.acknowledge_resume(kFar, frozen));
    EXPECT_EQ(restored.encode(), committed);
}

TEST(ActiveRegionLedgerTest, ResumeAcknowledgementCommitsWindowBetweenReducedDuePhases) {
    auto ledger = FrozenLedger();
    const auto frozen = ledger.records().at(kFar).frozen_at;
    const auto thaw_tick = ActiveRegionLedger::phase(kFar, 1) == 0 ? 5u : 4u;
    const auto schedule = Step(ledger, thaw_tick, 0);
    ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Reduced);
    ASSERT_TRUE(schedule.due.empty());
    ASSERT_LT(ledger.records().at(kFar).last_ticked, thaw_tick);
    const auto before = ledger.encode();
    EXPECT_FALSE(ledger.acknowledge_resume(kFar, frozen + 1));
    EXPECT_EQ(ledger.encode(), before);
    ASSERT_TRUE(ledger.acknowledge_resume(kFar, frozen));
    const auto restored = Reload(ledger);
    EXPECT_EQ(restored.records().at(kFar).last_ticked, thaw_tick);
    EXPECT_EQ(restored.records().at(kFar).frozen_at, 0u);
    EXPECT_EQ(restored.tick(), thaw_tick);
    const auto committed = ledger.encode();
    EXPECT_FALSE(ledger.acknowledge_resume(kFar, frozen));
    EXPECT_EQ(ledger.encode(), committed);
}

TEST(ActiveRegionLedgerTest, CombinedExtensionsShareTheFileCapAndRefuseAtomically) {
    ActiveRegionLedger ledger;
    for (std::uint32_t index = 0; index + 1 < ActiveRegionLedger::kMaxRegions; ++index)
        ledger.mark_edited(CapacityKey(index), WorldClock{});
    const auto first = CapacityKey(0), second = CapacityKey(1), third = CapacityKey(2);
    const ActiveRegionLedger::EnergyAges ages{{first, 1}, {second, 2}, {third, 3}};
    const ActiveRegionLedger::WaterDebts debts{{first, 4}, {second, 5}};
    ASSERT_TRUE(ledger.set_energy_ages(ages));
    ASSERT_TRUE(ledger.set_water_debts(debts));
    std::uint64_t id = 42;
    const auto visits = ledger.capacity_record_visits();
    EXPECT_THROW(ledger.allocate_persistent_id(id), std::length_error);
    const auto before_reservation = ledger.encode();
    EXPECT_FALSE(ledger.reserve_persistent_ids(2));
    EXPECT_EQ(ledger.encode(), before_reservation);
    EXPECT_FALSE(ledger.prepare_energy_work({}, {}, 2));
    EXPECT_EQ(ledger.encode(), before_reservation);
    EXPECT_EQ(ledger.capacity_record_visits(), visits);
    EXPECT_EQ(id, 42u);
    EXPECT_EQ(ledger.next_persistent_id(), 1u);
    EXPECT_EQ(ledger.energy_ages(), ages);
    EXPECT_EQ(ledger.water_debts(), debts);

    ASSERT_TRUE(ledger.set_energy_ages({{first, 1}, {second, 2}}));
    ASSERT_TRUE(ledger.allocate_persistent_id(id));
    const std::array completed{RegionWork{first, 1, 0, 0, 0}};
    EXPECT_THROW(ledger.publish_completed_work(completed), std::length_error);
    EXPECT_TRUE(ledger.completed_work().empty());
    EXPECT_EQ(ledger.water_debts(), debts);

    ASSERT_TRUE(ledger.set_water_debts({}));
    const std::array two_completed{RegionWork{first, 1, 0, 0, 0}, RegionWork{second, 2, 0, 0, 0}};
    ledger.publish_completed_work(two_completed);
    EXPECT_FALSE(ledger.set_water_debts({{first, 4}}));
    EXPECT_TRUE(ledger.water_debts().empty());
    EXPECT_FALSE(ledger.set_energy_age(third, 3));
    EXPECT_FALSE(ledger.set_energy_ages(ages));
    EXPECT_EQ(ledger.energy_ages(), (ActiveRegionLedger::EnergyAges{{first, 1}, {second, 2}}));
    EXPECT_EQ(ledger.completed_work(),
              (std::map<RegionKey, std::uint64_t>{{first, 1}, {second, 2}}));
    EXPECT_EQ(ledger.next_persistent_id(), 2u);
    EXPECT_LE(ledger.encode().size(), ActiveRegionLedger::kMaxFileBytes);
}

TEST(ActiveRegionLedgerTest, WaterPatchPreflightsDistinctPendingOwnersAndAdoptionAtomically) {
    ActiveRegionLedger ledger;
    for (std::uint32_t index = 0; index + 3 < ActiveRegionLedger::kMaxRegions; ++index) {
        ledger.mark_edited(CapacityKey(index), WorldClock{});
    }
    const std::array adopted{RegionKey{-3, 0}, RegionKey{-2, 0}, RegionKey{-1, 0}};
    ASSERT_TRUE(ledger.prepare_owner_adoption(adopted));
    ledger.mark_edited({-4, 0}, WorldClock{});
    ASSERT_EQ(ledger.records().size(), ActiveRegionLedger::kMaxRegions - 2);
    ActiveRegionLedger::WaterDebts adoption_scratch{{CapacityKey(20), 11}};
    const auto adoption_bytes = ledger.encode();
    const std::array adoption_work{RegionWork{.key = CapacityKey(0), .region_ticks = 1}};
    EXPECT_FALSE(ledger.prepare_water_patch({}, adoption_scratch, adoption_work));
    EXPECT_EQ(adoption_scratch, (ActiveRegionLedger::WaterDebts{{CapacityKey(20), 11}}));
    EXPECT_EQ(ledger.encode(), adoption_bytes);
    ASSERT_TRUE(ledger.prepare_owner_adoption({}));
    const auto first = CapacityKey(0);
    ASSERT_TRUE(ledger.set_energy_age(first, 1));
    ASSERT_TRUE(ledger.reserve_persistent_ids(2));
    const std::array patch{ActiveRegionLedger::WaterPatch{.key = first, .debt = 7, .cursor = 2}};
    ActiveRegionLedger::WaterDebts scratch{{CapacityKey(20), 11}};
    const auto scratch_before = scratch;
    const auto bytes = ledger.encode();
    const auto visits = ledger.capacity_record_visits();
    std::vector<RegionWork> pending;
    for (std::uint32_t index = 0; index < 8; ++index) {
        pending.push_back({.key = CapacityKey(index), .entity_updates = 1});
    }
    // Two unused record slots leave 219 bytes for extensions and the checksum envelope.
    ASSERT_TRUE(ledger.prepare_water_patch(patch, scratch, pending));
    EXPECT_EQ(scratch, (ActiveRegionLedger::WaterDebts{{first, 7}}));
    scratch = scratch_before;
    pending.push_back({.key = first,
                       .region_ticks = std::numeric_limits<std::uint64_t>::max(),
                       .entity_updates = 1,
                       .water_cells = std::numeric_limits<std::uint64_t>::max(),
                       .page_updates = 1});
    pending.push_back({.key = CapacityKey(8)});
    EXPECT_TRUE(ledger.prepare_water_patch(patch, scratch, pending));
    scratch = scratch_before;
    pending.push_back({.key = CapacityKey(8), .water_cells = 1});
    EXPECT_FALSE(ledger.prepare_water_patch(patch, scratch, pending));
    EXPECT_EQ(scratch, scratch_before);
    EXPECT_EQ(ledger.encode(), bytes);
    pending.pop_back();
    pending.push_back({.key = {-1, 0}});
    EXPECT_FALSE(ledger.prepare_water_patch(patch, scratch, pending));
    EXPECT_EQ(scratch, scratch_before);
    EXPECT_EQ(ledger.encode(), bytes);
    EXPECT_TRUE(ledger.prepare_water_patch(patch, scratch));
    const std::array zero_work{RegionWork{.key = first}};
    EXPECT_TRUE(ledger.prepare_water_patch(patch, scratch, zero_work));
    pending.back().water_cells = 1;
    scratch = scratch_before;
    EXPECT_FALSE(ledger.prepare_water_patch(patch, scratch, pending));
    EXPECT_EQ(scratch, scratch_before);
    EXPECT_EQ(ledger.encode(), bytes);

    // A pending reduction cannot bypass the retained committed-completion envelope.
    std::vector<RegionWork> committed;
    for (std::uint32_t index = 0; index < 10; ++index) {
        committed.push_back({.key = CapacityKey(index), .page_updates = 1});
    }
    ASSERT_TRUE(ledger.prepare_energy_work({}, committed));
    ledger.commit_energy_work();
    const auto committed_bytes = ledger.encode();
    EXPECT_FALSE(ledger.prepare_water_patch(patch, scratch));
    EXPECT_FALSE(ledger.prepare_water_patch(patch, scratch, zero_work));
    EXPECT_EQ(scratch, scratch_before);
    EXPECT_EQ(ledger.encode(), committed_bytes);
    ASSERT_TRUE(ledger.prepare_energy_work({}, {}));
    ledger.commit_energy_work();

    const std::array adoption{RegionKey{-1, 0}};
    const std::array three_owners{RegionWork{.key = first, .region_ticks = 1},
                                  RegionWork{.key = CapacityKey(1), .water_cells = 1},
                                  RegionWork{.key = CapacityKey(2), .page_updates = 1}};
    ASSERT_TRUE(ledger.prepare_water_patch(patch, scratch, three_owners));
    ASSERT_TRUE(ledger.prepare_owner_adoption(adoption));
    scratch = scratch_before;
    EXPECT_FALSE(ledger.prepare_water_patch(patch, scratch, three_owners));
    EXPECT_EQ(scratch, scratch_before);
    EXPECT_EQ(ledger.encode(), bytes);
    EXPECT_TRUE(ledger.prepare_water_patch(patch, scratch, std::span(three_owners).first(2)));
    // An admitted callback owner must not be counted twice by the staged adoption.
    ledger.mark_edited(adoption.front(), WorldClock{});
    EXPECT_TRUE(ledger.prepare_water_patch(patch, scratch, std::span(three_owners).first(2)));
    EXPECT_EQ(ledger.capacity_record_visits(), visits);
}

TEST(ActiveRegionLedgerTest,
     FrozenCapacityAccountingSurvivesCopiesMovesAcknowledgementAndEviction) {
    for (const auto digest : {std::uint64_t{0}, std::uint64_t{7}}) {
        ActiveRegionLedger ledger({0, 1, 1});
        ledger.activate_owned(kFar, WorldClock{});
        const auto freeze = [digest](RegionKey) {
            return digest;
        };
        for (std::uint64_t tick = 1; tick <= 3; ++tick) {
            const std::array work{RegionWork{kFar, 1, 0, 0, 0}};
            ledger.schedule(WorldClock(tick), std::span<const Vec3>{}, work, freeze);
        }
        ASSERT_EQ(ledger.records().at(kFar).state, RegionState::Frozen);
        ASSERT_EQ(Version(ledger.encode()), 2u);
        EXPECT_GT(ledger.capacity_record_visits(), 0u);
        const auto frozen_bytes = ledger.encode();
        ActiveRegionLedger copied(ledger);
        ActiveRegionLedger assigned;
        assigned = ledger;
        ActiveRegionLedger moved(std::move(copied));
        ActiveRegionLedger move_assigned;
        move_assigned = std::move(assigned);
        for (const auto* candidate : {&ledger, &moved, &move_assigned}) {
            EXPECT_EQ(candidate->encode(), frozen_bytes);
            EXPECT_EQ(Reload(*candidate).encode(), frozen_bytes);
        }
        // Reset moved-from ledgers before reuse; their destination retains the history.
        copied = ActiveRegionLedger{};
        assigned = ActiveRegionLedger{};
        EXPECT_EQ(copied.encode(), ActiveRegionLedger{}.encode());
        EXPECT_EQ(assigned.encode(), ActiveRegionLedger{}.encode());

        // A zero digest can lose its last history at acknowledgement. A nonzero
        // digest must continue declaring the projection until its owner is evicted.
        ledger.activate_owned(kFar, WorldClock(3));
        ledger.schedule(WorldClock(4), std::span<const Vec3>{});
        ASSERT_TRUE(ledger.acknowledge_resume(kFar, 3));
        EXPECT_EQ(Version(ledger.encode()), digest == 0 ? 1u : 2u);
        EXPECT_EQ(Reload(ledger).encode(), ledger.encode());

        const auto nobody_owns = [](RegionKey) {
            return false;
        };
        for (auto* candidate : {&ledger, &moved, &move_assigned}) {
            candidate->schedule(WorldClock(4 + ActiveRegionLedger::kIdleEvictionTicks),
                                std::span<const Vec3>{},
                                {},
                                freeze,
                                nobody_owns);
            EXPECT_TRUE(candidate->records().empty());
            EXPECT_EQ(Version(candidate->encode()), 1u);
            EXPECT_EQ(Reload(*candidate).encode(), candidate->encode());
        }
    }
}

} // namespace

namespace {
TEST(ActiveRegionLedgerTest, PinBoundariesOnBothAxes) {
    ActiveRegionLedger ledger;
    const WorldClock clock;
    for (const auto key :
         std::array<RegionKey, 4>{{{-32768, 0}, {32767, 0}, {0, -32768}, {0, 32767}}}) {
        ledger.pin(key, true, clock);
        ASSERT_TRUE(ledger.records().contains(key));
        EXPECT_TRUE(ledger.records().at(key).pinned);
    }
    const auto before = ledger.encode();
    for (const auto key :
         std::array<RegionKey, 4>{{{-32769, 0}, {32768, 0}, {0, -32769}, {0, 32768}}}) {
        EXPECT_THROW(ledger.pin(key, true, clock), std::invalid_argument);
        EXPECT_EQ(ledger.encode(), before);
    }
}

TEST(ActiveRegionLedgerTest, EvictedActiveDueKeysAreFilteredBeforePublishingSurvivingWork) {
    auto ledger = HomeVisit();
    const auto keys = Keys(ledger);
    ASSERT_GE(keys.size(), 4u);
    // Rank puts the pinned final key first, so survivor order differs from map order.
    ledger.pin(keys.back(), true, WorldClock(2));
    const std::vector<RegionKey> survivors{keys.back(), keys.front(), keys[2]};
    const RegionKey expired = keys[1];
    const auto& record = ledger.records().at(expired);
    ASSERT_EQ(record.state, RegionState::Active);
    ASSERT_EQ(record.last_proximity, 1u);
    ASSERT_FALSE(record.pinned);
    ASSERT_FALSE(record.edited);
    ASSERT_FALSE(record.populated);
    ASSERT_EQ(record.water_cursor, 0u);
    ASSERT_TRUE(ledger.completed_work().empty());
    ASSERT_TRUE(ledger.energy_ages().empty());

    const std::uint64_t due_tick = record.last_proximity + kIdle;
    // With no probe, every Active record is due; this is also the pre-eviction trace oracle.
    auto trace_reference = ledger;
    const auto unfiltered = Idle(trace_reference, due_tick);
    ASSERT_NE(std::find(unfiltered.due.begin(), unfiltered.due.end(), expired),
              unfiltered.due.end());
    ASSERT_EQ(trace_reference.records().at(expired).last_ticked, due_tick);

    const auto schedule = Idle(ledger, due_tick, [&survivors](RegionKey key) {
        return std::find(survivors.begin(), survivors.end(), key) != survivors.end();
    });
    EXPECT_FALSE(ledger.records().contains(expired));
    EXPECT_EQ(std::find(schedule.due.begin(), schedule.due.end(), expired), schedule.due.end());
    EXPECT_EQ(schedule.due, survivors);
    EXPECT_EQ(schedule.ledger_records, survivors.size());
    EXPECT_EQ(schedule.digest, unfiltered.digest);
    EXPECT_EQ(schedule.transitions, unfiltered.transitions);

    std::vector<RegionWork> completed;
    for (const auto key : schedule.due) {
        ASSERT_TRUE(ledger.records().contains(key));
        EXPECT_EQ(ledger.records().at(key).last_ticked, due_tick);
        completed.push_back({key, 1, 0, 0, 0});
    }
    ASSERT_NO_THROW(ledger.publish_completed_work(completed));
    ASSERT_EQ(ledger.completed_work().size(), survivors.size());
    for (const auto key : survivors)
        EXPECT_EQ(ledger.completed_work().at(key), 1u);
}

TEST(ActiveRegionLedgerTest, FrozenRetentionKeepsOwnedRecordsAndEvictsThemWhenReleased) {
    ActiveRegionLedger ledger({0, 4, 1});
    ledger.set_local_anchor(Vec3(0));
    ledger.schedule(WorldClock(1));
    const auto keys = Keys(ledger);
    const std::array pressure{RegionWork{keys.front(), 1, 0, 0, 0}};
    for (std::uint64_t tick = 2; tick <= 1 + 2 * keys.size() * ledger.config().hold_ticks; ++tick) {
        ledger.schedule(WorldClock(tick), std::span<const Vec3>{}, pressure, [](RegionKey) {
            return std::uint64_t{0};
        });
    }
    ASSERT_GT(keys.size(), 1u);
    const auto owner = keys.front();
    const auto before = Idle(ledger, kIdle, kNobodyOwns);
    EXPECT_EQ(Keys(ledger), keys);
    EXPECT_TRUE(before.due.empty());
    const auto retained = Idle(ledger, 1 + kIdle, [owner](RegionKey key) { return key == owner; });
    ASSERT_EQ(Keys(ledger), (std::vector<RegionKey>{owner}));
    EXPECT_EQ(retained.ledger_records, 1u);
    EXPECT_TRUE(retained.due.empty());
    EXPECT_EQ(ledger.records().at(owner).state, RegionState::Frozen);
    EXPECT_EQ(Reload(ledger).records(), ledger.records());
    const auto released = Idle(ledger, 2 + kIdle, kNobodyOwns);
    EXPECT_TRUE(ledger.records().empty());
    EXPECT_EQ(released.ledger_records, 0u);
    EXPECT_TRUE(released.due.empty());
}

TEST(ActiveRegionLedgerTest, EnergyAgeCoexistsInAscendingAllocatorProjectionWorkEnvelope) {
    auto ledger = FrozenLedger();
    std::uint64_t id = 0;
    ASSERT_TRUE(ledger.allocate_persistent_id(id));
    ASSERT_TRUE(ledger.set_energy_age(kFar, 6));
    const std::array completed{RegionWork{kFar, 1, 2, 3, 4}};
    ledger.publish_completed_work(completed);
    const auto bytes = ledger.encode();
    const auto extensions = Tlv(1, LittleEndian(2, 8)) + Tlv(2, std::string(1, '\x02')) +
                            Tlv(4, EnergyAgePayload(1, kFar, 6)) +
                            Tlv(6, EnergyAgePayload(1, kFar, 10));
    const auto offset = ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes;
    EXPECT_EQ(bytes.substr(offset, bytes.size() - offset - 8),
              LittleEndian(extensions.size(), 4) + extensions);
    auto restored = Reload(ledger);
    EXPECT_EQ(restored.encode(), bytes);
    EXPECT_EQ(restored.energy_ages().at(kFar), 6u);
    EXPECT_EQ(restored.completed_work().at(kFar), 10u);
    EXPECT_EQ(ActiveRegionLedger::kMaxFileBytes,
              ActiveRegionLedger::kHeaderBytes +
                  ActiveRegionLedger::kMaxRegions * ActiveRegionLedger::kRecordBytes + 4u + 7u +
                  8u);
}

TEST(ActiveRegionLedger, ReusedInternalScheduleStoragePreservesPriorityTraceAndRollback) {
    ActiveRegionLedger reused({10, 1, 2}), fresh({10, 1, 2});
    for (auto* ledger : {&reused, &fresh}) {
        ledger->mark_edited({10, 0}, WorldClock{});
        ledger->mark_edited({-10, 0}, WorldClock{});
        ledger->pin({10, 0}, true, WorldClock{});
    }
    const std::array work{RegionWork{{-10, 0}, 20, 0, 0, 0}};
    const auto digest = [](RegionKey) {
        return std::uint64_t{123};
    };
    // Initial wakes keep both active; overload then freezes the edited region at tick 3
    // and the pinned region at tick 5. The pinned region's Reduced phase is 3 modulo 4.
    const std::array<std::vector<RegionKey>, 8> due_by_tick{{
        {{10, 0}, {-10, 0}},
        {{10, 0}},
        {{10, 0}},
        {},
        {},
        {},
        {},
        {},
    }};
    for (std::uint64_t tick = 1; tick <= 8; ++tick) {
        SCOPED_TRACE(tick);
        const auto actual = reused.schedule(WorldClock(tick), {}, work, digest, {});
        const auto expected = fresh.schedule(WorldClock(tick), {}, work, digest);
        EXPECT_EQ(actual, expected);
        EXPECT_EQ(reused.encode(), fresh.encode());
        EXPECT_EQ(actual.due, due_by_tick.at(tick - 1));
    }
    const auto before = reused.encode();
    EXPECT_THROW(reused.schedule(WorldClock(8), {}, work, digest, {}), std::invalid_argument);
    EXPECT_EQ(reused.encode(), before);
    EXPECT_EQ(reused.schedule(WorldClock(9), {}, work, digest, {}),
              fresh.schedule(WorldClock(9), {}, work, digest));
}
} // namespace
