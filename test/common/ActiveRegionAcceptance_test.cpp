#include "../support/ActiveRegionAcceptanceWorld.h"
#include "luminumbra_client/app/TraceEvents.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/net/ReplicationProtocol.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/simulation/RegionObservation.h"
#include "luminumbra_common/world/PlayerAvatar.h"
#include "luminumbra_common/world/WorldClock.h"
#include <luminumbra/rendering/PropVariation.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {
using Luminumbra::Vec3;
using Luminumbra::TestSupport::ActiveRegionAcceptanceWorld;
using Luminumbra::TestSupport::SessionWorldHash;
using Luminumbra::world::GameSession;
using Luminumbra::world::RegionKey;
using Luminumbra::world::RegionState;
namespace P = Luminumbra::Persistence;
namespace fs = std::filesystem;

constexpr RegionKey kRemote{40, -40};

struct AcceptanceFrame {
    std::string schedule, ledger, authority;
    bool operator==(const AcceptanceFrame&) const = default;
};

void ReplayInputs(unsigned workers, bool reopen, std::vector<AcceptanceFrame>& frames) {
    ActiveRegionAcceptanceWorld fixture(workers);
    GameSession original, loaded;
    fixture.Configure(original);
    ActiveRegionAcceptanceWorld::AdoptAuthority(original);
    original.NotifyGroundObjectEdit(Vec3(20488, 0, -20472));
    original.PinActiveRegion(kRemote, true);
    auto* session = &original;
    // Twelve ticks, two chunks and exactly ten ledger records. The 512 m disc
    // at (256, 256) intersects all nine squares in [-1, 1] on each axis:
    // even the corners are only sqrt(256^2 + 256^2) m away. The remote edited
    // and pinned region adds the tenth record. No procedural jobs.
    for (std::uint64_t tick = 1; tick <= 12; ++tick) {
        SCOPED_TRACE(tick);
        // Isolate the scripted hysteresis pressure from automatic ambient work.
        // Reset only the public completed-work register, retaining fields and
        // all scheduler state; the same fixture operation runs after reopening.
        auto& scripted_ledger =
            const_cast<Luminumbra::world::ActiveRegionLedger&>(session->GetActiveRegionLedger());
        scripted_ledger.clear_completed_work();
        // Equality after tick 7 deliberately selects the under-hold path.
        session->RecordActiveRegionWork({kRemote, tick <= 7 ? 11u : 10u, 0, 0, 0});
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
        ASSERT_FALSE(session->GetRegionSchedulerFault().has_value());
        EXPECT_EQ(session->GetRegionSchedule().work, tick <= 7 ? 11u : 10u);
        const auto& ledger = session->GetActiveRegionLedger();
        ASSERT_EQ(ledger.records().size(), 10u);
        for (int x = -1; x <= 1; ++x)
            for (int z = -1; z <= 1; ++z)
                EXPECT_TRUE(ledger.records().contains(RegionKey{x, z}));
        ASSERT_TRUE(ledger.records().contains(kRemote));
        const auto& record = ledger.records().at(kRemote);
        const auto expected = tick < 3 || tick >= 11  ? RegionState::Active
                              : tick < 5 || tick >= 9 ? RegionState::Reduced
                                                      : RegionState::Frozen;
        EXPECT_EQ(record.state, expected);
        if (expected == RegionState::Frozen) {
            EXPECT_EQ(record.frozen_at, 5u);
            EXPECT_NE(record.frozen_digest, 0u);
            EXPECT_LT(record.last_ticked, record.frozen_at);
        }
        EXPECT_FALSE(session->GetRegionSchedule().digest.empty());
        // Only the reopened replay observes the panel. Compare it to the closed
        // reference on every tick, including transitions into and out of Frozen.
        if (reopen) {
            const auto snapshot = Luminumbra::simulation::ObserveRegions(
                ledger, session->GetRegionSchedule(), session->GetFieldPages());
            ASSERT_EQ(snapshot.rows.size(), 10u);
            EXPECT_EQ(snapshot.tick, tick);
            EXPECT_EQ(snapshot.active + snapshot.reduced + snapshot.frozen, 10u);
            EXPECT_EQ(snapshot.frozen, expected == RegionState::Frozen ? 1u : 0u);
            EXPECT_EQ(snapshot.rows.back().x, kRemote.x);
            EXPECT_EQ(snapshot.rows.back().last_tick, record.last_ticked);
            EXPECT_EQ(snapshot.rows.back().water_cursor, record.water_cursor);
            EXPECT_EQ(snapshot.rows.back().foliage_tick, ledger.foliage_completion(kRemote));
            EXPECT_EQ(snapshot.ambient_pages, session->GetFieldPages().page_count());
        }
        frames.push_back({session->GetRegionSchedule().digest,
                          ledger.canonical_bytes(),
                          SessionWorldHash(*session)});
        if (reopen && tick == 4) {
            // Persist an in-progress over-hold, immediately before freezing.
            EXPECT_EQ(record.over_hold, 1u);
            ASSERT_FALSE(session->GetMetadata().worldId.empty());
            ASSERT_TRUE(session->IsSimulationTickBoundary());
            // A canonical save acknowledges last_save in the live ledger as
            // well as on disk, so the complete encoding must round-trip.
            const auto save = session->GetWorldSaveDir();
            ASSERT_TRUE(session->SaveWorldState())
                << "Latest world open diagnostic: " << session->GetWorldOpenError();
            fixture.Configure(loaded);
            ASSERT_TRUE(loaded.LoadWorldStateFrom(save)) << loaded.GetWorldOpenError();
            EXPECT_EQ(loaded.GetActiveRegionLedger().encode(), ledger.encode());
            EXPECT_EQ(loaded.GetActiveRegionLedger().canonical_bytes(), frames.back().ledger);
            EXPECT_EQ(SessionWorldHash(loaded), frames.back().authority);
            session = &loaded;
        }
    }
}

class ActiveRegionAcceptance : public testing::TestWithParam<unsigned> {};

TEST_P(ActiveRegionAcceptance, EnabledReplayMatchesAcrossWorkers) {
    std::vector<AcceptanceFrame> reference, replay;
    ASSERT_NO_FATAL_FAILURE(ReplayInputs(1, false, reference));
    ASSERT_NO_FATAL_FAILURE(ReplayInputs(GetParam(), true, replay));
    ASSERT_EQ(reference.size(), 12u);
    EXPECT_EQ(replay, reference);
}

INSTANTIATE_TEST_SUITE_P(Workers, ActiveRegionAcceptance, testing::Values(1u, 2u, 4u));

void ExpectPinRejections(GameSession& session, const std::string& before) {
    std::uint32_t rejected_pins = 0;
    // Unpinning an unknown valid key does not create a record or reject input.
    session.PinActiveRegion({123, 456}, false);
    EXPECT_EQ(session.GetRegionInputRejections().pins, 0u);
    EXPECT_EQ(session.GetActiveRegionLedger().encode(), before);
    for (const bool x_axis : {true, false}) {
        for (const int coordinate :
             {-32769, 32768, std::numeric_limits<int>::min(), std::numeric_limits<int>::max()}) {
            const RegionKey key = x_axis ? RegionKey{coordinate, 0} : RegionKey{0, coordinate};
            // Missing-key unpins return before key validation. An invalid pin
            // is refused and counted; a later unpin is still an uncounted no-op.
            EXPECT_NO_THROW(session.PinActiveRegion(key, false));
            EXPECT_EQ(session.GetRegionInputRejections().pins, rejected_pins);
            EXPECT_EQ(session.GetActiveRegionLedger().encode(), before);
            EXPECT_NO_THROW(session.PinActiveRegion(key, true));
            ++rejected_pins;
            EXPECT_EQ(session.GetRegionInputRejections().pins, rejected_pins);
            EXPECT_EQ(session.GetActiveRegionLedger().encode(), before);
            EXPECT_NO_THROW(session.PinActiveRegion(key, false));
            EXPECT_EQ(session.GetRegionInputRejections().pins, rejected_pins);
            EXPECT_EQ(session.GetActiveRegionLedger().encode(), before);
        }
    }
    // Two axes and four invalid keys: only pin attempts count as refusals.
    EXPECT_EQ(session.GetRegionInputRejections().pins, 8u);
}

TEST(ActiveRegionAcceptance, SessionInputBoundsPreserveValidAuthority) {
    ActiveRegionAcceptanceWorld fixture(1);
    GameSession session;
    fixture.Configure(session);
    // Packed-world edge inputs are valid anchors but cannot fit a collision ring.
    // An explicit empty roster lets counted ticks publish them without that fallback.
    ASSERT_TRUE(session.SetHostSimulationAnchors({}));
    constexpr float limit = 16777216.0f;
    const auto infinity = std::numeric_limits<float>::infinity();
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    // Both accepted endpoints and their adjacent interior binary32 values.
    struct AcceptedPosition {
        float coordinate;
        std::int32_t region;
    };
    const std::array accepted{AcceptedPosition{-limit, -32768},
                              AcceptedPosition{std::nextafter(-limit, 0.0f), -32768},
                              AcceptedPosition{std::nextafter(limit, 0.0f), 32767}};
    for (const int axis : {0, 2}) {
        for (const auto& input : accepted) {
            Vec3 position(256, 0, 256);
            position[axis] = input.coordinate;
            const auto committed_anchor = session.GetActiveRegionLedger().local_anchor();
            session.SetLocalPlayerSimulationPosition(position, true);
            EXPECT_EQ(session.GetActiveRegionLedger().local_anchor(), committed_anchor);
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            EXPECT_EQ(session.GetActiveRegionLedger().local_anchor(), std::optional(position));
            session.NotifyGroundObjectEdit(position);
            const RegionKey key =
                axis == 0 ? RegionKey{input.region, 0} : RegionKey{0, input.region};
            ASSERT_TRUE(session.GetActiveRegionLedger().records().contains(key));
            EXPECT_TRUE(session.GetActiveRegionLedger().records().at(key).edited);
            session.PinActiveRegion(key, true);
            EXPECT_TRUE(session.GetActiveRegionLedger().records().at(key).pinned);
            session.PinActiveRegion(key, false);
            EXPECT_FALSE(session.GetActiveRegionLedger().records().at(key).pinned);
        }
    }
    const Vec3 walking(256, 0, 256);
    const auto committed_anchor = session.GetActiveRegionLedger().local_anchor();
    session.SetLocalPlayerSimulationPosition(walking, true);
    EXPECT_EQ(session.GetActiveRegionLedger().local_anchor(), committed_anchor);
    const auto before = session.GetActiveRegionLedger().encode();
    const auto authority = SessionWorldHash(session);
    // Noclip cannot replace the walking anchor, even with otherwise valid input.
    session.SetLocalPlayerSimulationPosition(Vec3(1024, 0, 1024), false);
    session.SetLocalPlayerSimulationPosition(Vec3(nan, 0, 0), false);
    EXPECT_EQ(session.GetRegionInputRejections().anchors, 0u);
    EXPECT_EQ(session.GetRegionInputRejections().edits, 0u);
    EXPECT_EQ(session.GetRegionInputRejections().pins, 0u);
    std::uint32_t rejected_anchors = 0, rejected_edits = 0;
    const auto reject_position = [&](const Vec3& position) {
        SCOPED_TRACE(testing::Message() << position.x << ',' << position.y << ',' << position.z);
        EXPECT_NO_THROW(session.SetLocalPlayerSimulationPosition(position, true));
        ++rejected_anchors;
        EXPECT_EQ(session.GetRegionInputRejections().anchors, rejected_anchors);
        EXPECT_NO_THROW(session.NotifyGroundObjectEdit(position));
        // valid_anchor rejects both finite out-of-range and non-finite positions
        // before mark_edited; each refused call increments exactly once.
        ++rejected_edits;
        EXPECT_EQ(session.GetRegionInputRejections().edits, rejected_edits);
        EXPECT_EQ(session.GetActiveRegionLedger().local_anchor(), committed_anchor);
        EXPECT_EQ(session.GetActiveRegionLedger().encode(), before);
    };
    for (const int axis : {0, 2}) {
        for (const float coordinate : {limit,
                                       std::nextafter(limit, infinity),
                                       std::nextafter(-limit, -infinity),
                                       nan,
                                       infinity,
                                       -infinity}) {
            Vec3 position(256, 0, 256);
            position[axis] = coordinate;
            reject_position(position);
        }
    }
    for (const float coordinate : {nan, infinity, -infinity}) {
        const Vec3 position(256, coordinate, 256);
        reject_position(position);
    }
    ExpectPinRejections(session, before);
    // Six finite XZ boundary refusals plus nine non-finite XYZ refusals.
    EXPECT_EQ(session.GetRegionInputRejections().anchors, 15u);
    EXPECT_EQ(session.GetRegionInputRejections().edits, 15u);
    EXPECT_EQ(session.GetActiveRegionLedger().local_anchor(), committed_anchor);
    EXPECT_EQ(session.GetActiveRegionLedger().encode(), before);
    EXPECT_EQ(SessionWorldHash(session), authority);
    EXPECT_FALSE(session.GetRegionSchedulerFault().has_value());
    // Rejected walking and noclip inputs cannot replace the pending valid input.
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    EXPECT_EQ(session.GetActiveRegionLedger().local_anchor(), std::optional(walking));
    EXPECT_EQ(session.GetRegionInputRejections().anchors, 15u);
    EXPECT_EQ(session.GetRegionInputRejections().edits, 15u);
    EXPECT_EQ(session.GetRegionInputRejections().pins, 8u);
    EXPECT_FALSE(session.GetRegionSchedulerFault().has_value());
}

std::map<std::string, std::string> SaveMembers(const fs::path& save) {
    std::map<std::string, std::string> members;
    // This fixture writes at most eight members, each at most 1 MiB.
    std::size_t entries = 0;
    for (const auto& entry : fs::recursive_directory_iterator(save)) {
        if (++entries > 16)
            throw std::runtime_error("acceptance save tree exceeds bound");
        const auto relative = entry.path().lexically_relative(save);
        // Only the two known container directories are omitted. Every other
        // entry must open as a member; size and bytes use that same handle.
        if (relative == "chunks" || relative == "chunks/region")
            continue;
        Luminumbra::Filesystem::ReplacementSafeInputFile input;
        if (!input.open(entry.path()))
            throw std::runtime_error("cannot open acceptance save member");
        std::error_code error;
        const auto size = input.size(error);
        if (error || size > (1u << 20) || members.size() == 8)
            throw std::runtime_error("acceptance save member exceeds bound");
        std::string bytes(static_cast<std::size_t>(size), '\0');
        if (!input.read(bytes.data(), bytes.size()))
            throw std::runtime_error("incomplete acceptance save member");
        members.emplace(Luminumbra::Filesystem::GenericPathString(relative), std::move(bytes));
    }
    return members;
}

TEST(TraceFields, BoundedPublicationCoalescesAndDrainsBurnBursts) {
    using Luminumbra::Rendering::TraceFieldRenderMirror;
    TraceFieldRenderMirror mirror;
    for (int i = 0; i < 400; ++i) {
        const Vec3 pos(static_cast<float>(i), 1, -1);
        mirror.burn(pos, 2);
        mirror.burn(pos, 3);
        mirror.step(pos);
    }
    mirror.publish(3);
    EXPECT_EQ(mirror.updates().size(), 256u);
    EXPECT_EQ(mirror.sample({255, 1, -.1f}), 9u);
    EXPECT_EQ(mirror.sample({256, 1, -.1f}), 0u);
    mirror.publish(4);
    EXPECT_EQ(mirror.updates().size(), 144u);
    EXPECT_EQ(mirror.sample({399, 1, -.1f}), 9u);
    mirror.publish(2 + TraceFieldRenderMirror::regrowth_ticks);
    EXPECT_TRUE(mirror.updates().empty());
    mirror.publish(3 + TraceFieldRenderMirror::regrowth_ticks);
    EXPECT_EQ(mirror.updates().size(), 256u);
    mirror.publish(4 + TraceFieldRenderMirror::regrowth_ticks);
    EXPECT_EQ(mirror.updates().size(), 144u);
    for (int i = 0; i < 400; ++i)
        EXPECT_EQ(mirror.sample({static_cast<float>(i), 1, -.1f}), 1u);
}

TEST(TraceFields, ExpirationsAndNewStampsShareOneFrameBudget) {
    using Luminumbra::Rendering::TraceFieldRenderMirror;
    TraceFieldRenderMirror field;
    for (int i = 0; i < 200; ++i)
        field.burn({static_cast<float>(i), 0, 0}, 1);
    field.publish(1);
    ASSERT_TRUE(field.active());
    for (int i = 0; i < 200; ++i)
        field.stain({static_cast<float>(i), 0, 1});
    field.publish(1 + TraceFieldRenderMirror::regrowth_ticks);
    EXPECT_EQ(field.updates().size(), 256u);
    EXPECT_EQ(field.sample({199, 0, 0}), 0u);
    EXPECT_EQ(field.sample({55, 0, 1}), TraceFieldRenderMirror::spill);
    EXPECT_EQ(field.sample({56, 0, 1}), 0u);
    field.publish(2 + TraceFieldRenderMirror::regrowth_ticks);
    EXPECT_EQ(field.updates().size(), 144u);
    EXPECT_EQ(field.sample({199, 0, 1}), TraceFieldRenderMirror::spill);
}

TEST(TraceFields, RoadSeedingAndTileReplacementDoNotProjectAcrossLayersOrWorldTiles) {
    Luminumbra::Client::TraceEvents events;
    events.seed(nlohmann::json::parse(R"({"old_roads":[[-0.5,4,-0.5],null,["bad",2,3],[1,2]]})"));
    auto& field = events.mirror;
    field.publish(0);
    ASSERT_EQ(field.updates().size(), 1u);
    EXPECT_EQ(field.sample({-.5f, 4, -.5f}), 4u);
    EXPECT_EQ(field.sample({-.5f, 10, -.5f}), 0u);
    EXPECT_EQ(field.sample({511.5f, 4, -.5f}), 0u);
    field.stain({511.5f, 4, -.5f});
    field.publish(1);
    EXPECT_EQ(field.sample({-.5f, 4, -.5f}), 0u);
    EXPECT_EQ(field.sample({511.5f, 4, -.5f}),
              Luminumbra::Rendering::TraceFieldRenderMirror::spill);
}

TEST(ActiveRegionAcceptance, TraceFieldsLeaveAuthorityReplicationAndSaveBytesUnchanged) {
    ActiveRegionAcceptanceWorld fixture(1);
    GameSession control, varied;
    for (auto* session : {&control, &varied}) {
        fixture.Configure(*session, false);
        ActiveRegionAcceptanceWorld::AdoptAuthority(*session);
    }
    Luminumbra::Client::TraceEvents events;
    events.mirror.burn({8, 0, 6}, 1);
    events.mirror.stain({9, 0, 6});
    for (int i = 0; i < 3; ++i) {
        for (auto* session : {&control, &varied})
            ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
        const auto tick = varied.GetSimulationTickCount();
        events.observe(varied.GetRegistry(), tick, Vec3(static_cast<float>(i), 0, 6));
        events.mirror.publish(tick);
        ASSERT_FALSE(events.mirror.updates().empty());
    }
    EXPECT_EQ(events.mirror.sample({2, 0, 6}), 1u);
    EXPECT_EQ(Luminumbra::World::BuildEntityReplStates(varied.GetRegistry()),
              Luminumbra::World::BuildEntityReplStates(control.GetRegistry()));
    const auto baseline = control.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
    const auto actual = varied.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
    ASSERT_TRUE(baseline.capture.has_value());
    ASSERT_TRUE(actual.capture.has_value());
    if (!baseline.capture || !actual.capture)
        return;
    ASSERT_FALSE(baseline.capture->composite.empty());
    EXPECT_EQ(actual.capture->composite, baseline.capture->composite);
    const auto save = fixture.path() / "plain";
    const auto other = fixture.path() / "traced";
    ASSERT_TRUE(control.SaveWorldStateTo(save));
    ASSERT_TRUE(varied.SaveWorldStateTo(other));
    const auto members = SaveMembers(save);
    ASSERT_FALSE(members.empty());
    EXPECT_EQ(SaveMembers(other), members);
}

TEST(ActiveRegionAcceptance, PropVariationLeavesAuthorityAndSaveBytesUnchanged) {
    using namespace Luminumbra::Components;
    using namespace Luminumbra::Rendering;
    ActiveRegionAcceptanceWorld fixture(1);
    GameSession control, varied;
    const auto configure = [&](GameSession& session) {
        fixture.Configure(session, false);
        ActiveRegionAcceptanceWorld::AdoptAuthority(session);
        auto& registry = session.GetRegistry();
        const auto prop = registry.create();
        registry.emplace<TransformComponent>(prop).position = {2, 8, 3};
        registry.emplace<StaticMeshComponent>(prop).meshPath = "tin_cup";
        registry.emplace<ReplicatedComponent>(prop).network_id = 17;
        return prop;
    };
    configure(control);
    const auto prop = configure(varied);
    auto& registry = varied.GetRegistry();
    PropVariation previous{};
    for (const unsigned seed : {3u, 14u}) {
        const PropVariationRanges ranges{.25f, seed == 3 ? 1.f : .5f, .75f};
        const auto row = ranges.Sample(seed);
        ASSERT_NE(row, previous);
        previous = row;
        const auto appearance = PropAppearance::Cosmetic(ranges, seed, 43);
        registry.emplace_or_replace<PropAppearance>(prop, appearance);
        const auto& story = registry.get<PropAppearance>(prop).story;
        const auto other_client = PropAppearance::Cosmetic(ranges, seed, 43).story;
        Luminumbra::world::WorldClock first(43), second(43);
        const auto fresh = story.At(first.tick());
        EXPECT_EQ(fresh, other_client.At(second.tick()));
        first.set_tick(43 + 1800);
        EXPECT_EQ(story.At(first.tick()).neglect, fresh.neglect + 1);
        first.set_tick(43 + 5400);
        second.set_tick(43 + 5400);
        const auto aged = story.At(first.tick());
        EXPECT_EQ(aged.age, fresh.age + 1);
        EXPECT_EQ(aged.neglect, fresh.neglect + 3);
        EXPECT_EQ(aged, other_client.At(second.tick()));
        EXPECT_EQ(story.base, fresh);
        for (auto* session : {&control, &varied}) {
            ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
        }
        const auto states = Luminumbra::World::BuildEntityReplStates(control.GetRegistry());
        ASSERT_TRUE(
            std::ranges::any_of(states, [](const auto& state) { return state.entity_id == 17; }));
        const auto projected = Luminumbra::World::BuildEntityReplStates(registry);
        EXPECT_EQ(projected, states);
        const auto frame = Luminumbra::Net::EncodeSnapshot({}, states);
        ASSERT_FALSE(frame.empty());
        EXPECT_EQ(Luminumbra::Net::EncodeSnapshot({}, projected), frame);
        const auto baseline =
            control.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        const auto actual = varied.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        if (!baseline.capture.has_value() || !actual.capture.has_value()) {
            FAIL() << "missing authority capture";
            return;
        }
        ASSERT_FALSE(baseline.capture->composite.empty());
        EXPECT_EQ(actual.capture->composite, baseline.capture->composite);
        const auto save = fixture.path() / ("plain-" + std::to_string(seed));
        const auto other = fixture.path() / ("varied-" + std::to_string(seed));
        ASSERT_TRUE(control.SaveWorldStateTo(save));
        ASSERT_TRUE(varied.SaveWorldStateTo(other));
        const auto members = SaveMembers(save);
        ASSERT_FALSE(members.empty());
        EXPECT_EQ(SaveMembers(other), members);
    }
}

TEST(ActiveRegionAcceptance, DisabledInputsLeaveHashesAndSaveMembersUnchanged) {
    ActiveRegionAcceptanceWorld fixture(1);
    GameSession control, inputs;
    for (auto* session : {&control, &inputs}) {
        fixture.Configure(*session, false);
        ActiveRegionAcceptanceWorld::AdoptAuthority(*session);
    }
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    for (std::uint64_t tick = 1; tick <= 3; ++tick) {
        inputs.SetLocalPlayerSimulationPosition(Vec3(20488, 0, -20472), true);
        inputs.SetLocalPlayerSimulationPosition(Vec3(nan, 0, 0), true);
        inputs.SetReplicatedSimulationAnchors({Vec3(256, 0, 256), Vec3(nan, 0, 0)});
        inputs.NotifyGroundObjectEdit(Vec3(20488, 0, -20472));
        inputs.NotifyGroundObjectEdit(Vec3(16777216.0f, 0, 0));
        inputs.PinActiveRegion(kRemote, true);
        inputs.PinActiveRegion({32768, 0}, false);
        inputs.RecordActiveRegionWork({kRemote, UINT64_MAX, 0, 0, 0});
        for (auto* session : {&control, &inputs}) {
            ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
        }
        EXPECT_EQ(SessionWorldHash(inputs), SessionWorldHash(control));
        EXPECT_EQ(inputs.GetActiveRegionLedger().canonical_bytes(),
                  control.GetActiveRegionLedger().canonical_bytes());
    }
    EXPECT_TRUE(inputs.GetActiveRegionLedger().records().empty());
    EXPECT_EQ(inputs.GetRegionInputRejections().anchors, 0u);
    EXPECT_EQ(inputs.GetRegionInputRejections().edits, 0u);
    EXPECT_EQ(inputs.GetRegionInputRejections().pins, 0u);
    // Land is explored without active regions too, and is saved. The control visits the same land.
    control.RecordExploredAreas(
        std::array{Vec3(20488, 0, -20472), Vec3(nan, 0, 0), Vec3(256, 0, 256)});
    EXPECT_FALSE(inputs.GetExploredAreas().empty());
    EXPECT_EQ(inputs.GetExploredAreas().areas(), control.GetExploredAreas().areas());
    const auto baseline = fixture.path() / "disabled-control";
    const auto submitted = fixture.path() / "disabled-inputs";
    ASSERT_TRUE(control.SaveWorldStateTo(baseline))
        << "Latest world open diagnostic: " << control.GetWorldOpenError();
    ASSERT_TRUE(inputs.SaveWorldStateTo(submitted))
        << "Latest world open diagnostic: " << inputs.GetWorldOpenError();
    const auto members = SaveMembers(baseline);
    ASSERT_FALSE(members.empty());
    EXPECT_EQ(SaveMembers(submitted), members);
    EXPECT_FALSE(fs::exists(P::WorldSaveService::active_regions_path(submitted)));
}
} // namespace
