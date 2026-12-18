#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/fields/EnergyFieldState.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/SimulationPendingState.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/replay/ReplayStream.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
namespace P = Luminumbra::Persistence;
using Luminumbra::world::GameSession;

class AuthorityHashStateTest : public testing::Test {
protected:
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    GameSession first, second;

    void SetUp() override {
        jobs.startup(1);
        for (auto* session : {&first, &second}) {
            session->SetRootPath(root.root_string());
            session->SetJobSystem(&jobs);
            session->SetActiveRegionsEnabled(true);
            session->SetAetherStateEnabled(true);
        }
        ASSERT_TRUE(first.CreateWorld("Distant", "1337", "default"));
        ASSERT_TRUE(second.LoadWorld(first.GetMetadata().worldId)) << second.GetWorldOpenError();
    }

    static std::string Hash(GameSession& session) {
        const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        EXPECT_TRUE(result.capture);
        return result.capture ? result.capture->composite : std::string{};
    }

    static void Advance(GameSession& session, int ticks) {
        // Keep the production scheduler but omit player-driven terrain and water work.
        session.SetReplicatedSimulationAnchors({});
        for (int i = 0; i < ticks; ++i) {
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            ASSERT_FALSE(session.GetRegionSchedulerFault());
        }
    }
};

TEST_F(AuthorityHashStateTest, LegacyFrozenStampIsRebuiltOnceFromAdmittedOwners) {
    using namespace Luminumbra::world;
    const RegionKey far{10, -3};
    ActiveRegionLedger ledger({0, 1, 1});
    ledger.mark_edited(far, WorldClock{});
    ledger.schedule(WorldClock(1));
    const std::array work{RegionWork{far, 1, 0, 0, 0}};
    for (std::uint64_t tick : {2u, 3u})
        ledger.schedule(WorldClock(tick), {}, work, [](RegionKey) { return 42ull; });
    ASSERT_EQ(ledger.records().at(far).state, RegionState::Frozen);
    auto bytes = ledger.encode();
    ASSERT_EQ(bytes[4], 2);
    // A v1 ledger has no projection declaration. Preserve the obsolete digest
    // and re-seal the shorter envelope independently of the production decoder.
    bytes.resize(ActiveRegionLedger::kHeaderBytes + ActiveRegionLedger::kRecordBytes);
    bytes[4] = 1;
    const auto checksum = P::fnv1a64_bytes(bytes.data(), bytes.size());
    for (unsigned i = 0; i < 8; ++i)
        bytes.push_back(static_cast<char>((checksum >> (8 * i)) & 255));
    std::string error;
    ASSERT_TRUE(ActiveRegionLedger::decode(bytes, ledger, error)) << error;
    const auto save = first.GetWorldSaveDir();
    auto metadata =
        nlohmann::json::parse(Luminumbra::TestSupport::ReadClockTestFile(save / "world_info.json"));
    WorldClock(3).write_metadata(metadata);
    ASSERT_TRUE(
        P::WorldSaveService::save_metadata_and_active_regions(metadata.dump(), ledger, save));
    ASSERT_TRUE(second.LoadWorldStateFrom(save)) << second.GetWorldOpenError();
    const auto expected = P::WorldSaveService::region_simulation_digest({}, far, {});
    EXPECT_EQ(second.GetActiveRegionLedger().records().at(far).frozen_digest, expected);
    const auto hash = Hash(second);
    ASSERT_TRUE(second.SaveWorldState());
    ASSERT_TRUE(first.LoadWorldStateFrom(save)) << first.GetWorldOpenError();
    EXPECT_EQ(first.GetActiveRegionLedger().records().at(far).frozen_digest, expected);
    EXPECT_EQ(Hash(first), hash);
}

TEST_F(AuthorityHashStateTest, RegionalPlantGenomeUsesPersistentIdentity) {
    namespace C = Luminumbra::Components;
    const auto add = [](GameSession& session) {
        auto& registry = session.GetRegistry();
        const auto plant = Luminumbra::TestSupport::ClockTestPlant(registry, {5200, 0, 8});
        registry.emplace<C::PlantRegionComponent>(plant, std::uint64_t{1}, 10, 0, std::uint64_t{0});
        return plant;
    };
    const auto plant = add(first);
    (void)second.GetRegistry().create();
    ASSERT_NE(add(second), plant);
    ASSERT_EQ(Hash(first), Hash(second));
    // Distinct registry handles must not change the identity-ordered plant projection.
    ASSERT_EQ(first.ComputePlantSubHash(), second.ComputePlantSubHash());
    first.GetRegistry().get<C::PlantGenomeComponent>(plant).genes[0] = 0.25f;
    // The indexed plant projection is a complete checkpoint, so a gene edit moves both the
    // plant sub-hash and the composite hash.
    EXPECT_NE(first.ComputePlantSubHash(), second.ComputePlantSubHash());
    EXPECT_NE(Hash(first), Hash(second));
}

TEST_F(AuthorityHashStateTest, DisabledRegionsKeepTheLegacyProjection) {
    first.SetActiveRegionsEnabled(false);
    const auto baseline = Hash(first);
    first.GetSimulationEventBus().publish(4, "region.visit", "east");
    EXPECT_EQ(Hash(first), baseline);
}

TEST_F(AuthorityHashStateTest, EqualCursorsDoNotHideDifferentFutureEvents) {
    ASSERT_EQ(Hash(first), Hash(second));
    first.GetSimulationEventBus().publish(100, "region.visit", "far-east", -2);
    second.GetSimulationEventBus().publish(100, "region.visit", "far-west", -2);
    EXPECT_NE(Hash(first), Hash(second));
    second.GetSimulationEventBus().restore_pending(first.GetSimulationEventBus().pending_events(),
                                                   1);
    EXPECT_EQ(Hash(first), Hash(second));
}

TEST_F(AuthorityHashStateTest, RetainedDepositsIncludeMultiplicityAndIgnoreInsertionOrder) {
    auto& a = *first.GetEnergyFieldState();
    auto& b = *second.GetEnergyFieldState();
    ASSERT_TRUE(a.QueueRegionalDeposit(42, 201, -101, 1, 100));
    ASSERT_TRUE(a.QueueRegionalDeposit(7, -31, 99, 0, 50));
    ASSERT_TRUE(b.QueueRegionalDeposit(7, -31, 99, 0, 50));
    ASSERT_TRUE(b.QueueRegionalDeposit(42, 201, -101, 1, 100));
    ASSERT_EQ(Hash(first), Hash(second));
    ASSERT_TRUE(b.QueueRegionalDeposit(42, 201, -101, 1, 100));
    EXPECT_NE(first.ComputeAetherStateSubHash(), second.ComputeAetherStateSubHash());
    EXPECT_NE(Hash(first), Hash(second));
    ASSERT_TRUE(second.SaveWorldState());
    ASSERT_TRUE(first.LoadWorld(second.GetMetadata().worldId)) << first.GetWorldOpenError();
    EXPECT_TRUE(first.GetEnergyFieldState()->pending_deposit(2));
    EXPECT_EQ(Hash(first), Hash(second));
}

TEST_F(AuthorityHashStateTest, PendingContinuationMatchesUninterruptedRun) {
    for (auto* session : {&first, &second}) {
        auto& events = session->GetSimulationEventBus();
        EXPECT_EQ(events.schedule_at(4, "region.visit", "east", 2), 0u);
        const auto cancelled = events.schedule_at(4, "region.visit", "south");
        EXPECT_EQ(
            events.schedule_after(session->GetSimulationClock(), 4, "region.visit", "west", -1),
            2u);
        EXPECT_EQ(events.schedule_at(4, "region.visit", "central", 2), 3u);
        EXPECT_EQ(events.schedule_at(12, "region.visit", "north"), 4u);
        ASSERT_TRUE(events.cancel(cancelled));
        ASSERT_NO_FATAL_FAILURE(Advance(*session, 2));
    }
    const auto pending = [](const GameSession& session) {
        return P::SimulationPendingState::capture(session.GetSimulationEventBus(), nullptr)
            .encode();
    };
    const auto before = pending(first);
    const auto checkpoint = Hash(first);
    ASSERT_EQ(checkpoint, Hash(second));
    ASSERT_TRUE(first.SaveWorldState());
    EXPECT_EQ(Hash(first), checkpoint);
    ASSERT_TRUE(first.LoadWorld(first.GetMetadata().worldId)) << first.GetWorldOpenError();
    EXPECT_EQ(Hash(first), checkpoint);
    EXPECT_EQ(pending(first), before);
    EXPECT_EQ(first.GetSimulationEventBus().pending_usage().count, 4u);
    std::vector<std::string> resumed, uninterrupted;
    first.GetSimulationEventBus().subscribe(
        [&](const auto& event) { resumed.push_back(event.payload); });
    second.GetSimulationEventBus().subscribe(
        [&](const auto& event) { uninterrupted.push_back(event.payload); });
    for (int i = 0; i < 4; ++i) {
        ASSERT_NO_FATAL_FAILURE(Advance(first, 1));
        ASSERT_NO_FATAL_FAILURE(Advance(second, 1));
        EXPECT_EQ(Hash(first), Hash(second));
    }
    EXPECT_EQ(uninterrupted, (std::vector<std::string>{"west", "east", "central"}));
    EXPECT_EQ(resumed, uninterrupted);
    EXPECT_EQ(first.GetSimulationEventBus().pending_count(), 1u);
    EXPECT_EQ(first.GetSimulationEventBus().next_sequence(), 5u);
}

TEST_F(AuthorityHashStateTest, RecordedInputReplaysConditionalAlarmOnTheSameTick) {
    namespace replay = Luminumbra::Replay;
    const auto path = (root.path() / "alarms.lrec1").string();
    replay::ReplayWriter writer;
    auto header = replay::CaptureReplayHeader(first, 0, 0);
    header.start_world_hash = Hash(first);
    ASSERT_TRUE(writer.Open(path, header));
    const auto bind = [](GameSession& session, std::vector<std::uint64_t>& fired) {
        session.GetSimulationEventBus().subscribe_when(
            [](const auto& event) { return event.topic == "alarm" && event.payload == "armed"; },
            [&](const auto&) { fired.push_back(session.GetSimulationClock().tick_count()); });
    };
    // The game interprets the input byte as a delay from the previous boundary.
    const auto apply = [](GameSession& session, const std::vector<std::uint8_t>& inputs) {
        for (const auto delay : inputs) {
            auto& bus = session.GetSimulationEventBus();
            const auto id =
                bus.schedule_after(session.GetSimulationClock(), delay, "alarm", "armed");
            ASSERT_TRUE(bus.next_sequence() > id);
        }
        ASSERT_NO_FATAL_FAILURE(Advance(session, 1));
    };
    std::vector<std::uint64_t> recorded, played;
    std::vector<std::string> hashes;
    bind(first, recorded);
    replay::RegionScheduleTrace schedule;
    for (std::uint64_t tick = 1; tick <= 4; ++tick) {
        std::vector<std::uint8_t> inputs;
        if (tick == 1)
            inputs = {4, 2};
        writer.RecordInput(tick, inputs);
        ASSERT_NO_FATAL_FAILURE(apply(first, inputs));
        schedule.emplace_back(tick, first.GetRegionSchedule().digest);
        hashes.push_back(Hash(first));
    }
    ASSERT_TRUE(writer.Finalize(4, &schedule));
    const auto contents = replay::ReadReplay(path);
    if (!contents.has_value())
        FAIL() << "Missing alarm replay";
    ASSERT_EQ(contents->header.start_world_hash, Hash(second));
    ASSERT_EQ(contents->inputs.size(), hashes.size());
    bind(second, played);
    for (const auto& input : contents->inputs) {
        ASSERT_NO_FATAL_FAILURE(apply(second, input.inputs));
        EXPECT_EQ(Hash(second), hashes.at(input.tick - 1));
    }
    EXPECT_EQ(recorded, (std::vector<std::uint64_t>{2, 4}));
    EXPECT_EQ(played, recorded);
}

TEST(SimulationPendingStateTest, FirstLedgerCannotBlessUnindexedPendingBytes) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    const auto directory = root.path() / "legacy";
    const auto path = directory / "chunks/region/simulation-pending.spn";
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << "bad";
    Luminumbra::world::ActiveRegionLedger ledger;
    ledger.set_local_anchor({0, 0, 0});
    EXPECT_FALSE(P::WorldSaveService::save_active_regions(
        ledger, Luminumbra::world::WorldClock{}, directory));
    EXPECT_FALSE(std::filesystem::exists(P::WorldSaveService::active_regions_path(directory)));
    EXPECT_FALSE(P::snapshot_index_exists(directory));
}
TEST(SimulationPendingStateTest, StandaloneFirstPublicationIsIndexed) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    const auto directory = root.path() / "first";
    std::filesystem::create_directories(directory);
    // Independently framed SPN1 with a consumed sequence and empty buffers.
    std::string bytes("SPN1");
    const auto append = [&](std::uint64_t value, unsigned width) {
        for (unsigned i = 0; i < width; ++i)
            bytes.push_back(static_cast<char>((value >> (8 * i)) & 255));
    };
    append(1, 4);
    bytes += "pending_events:v1:";
    append(42, 8);
    append(0, 4);
    bytes += "pending_deposits:v1:";
    append(0, 8);
    append(P::fnv1a64_bytes(bytes.data(), bytes.size()), 8);
    constexpr auto path = "chunks/region/simulation-pending.spn";
    ASSERT_TRUE(P::WorldSaveService::write_member_bytes(directory, path, bytes, nullptr));
    P::SnapshotIndex index;
    ASSERT_TRUE(P::read_snapshot_index(directory, index, nullptr));
    const auto member = std::ranges::find(index.members, path, &P::SnapshotMember::path);
    ASSERT_NE(member, index.members.end());
    EXPECT_TRUE(member->present);
    EXPECT_EQ(member->fnv64, P::fnv1a64_bytes(bytes.data(), bytes.size()));
    EXPECT_EQ(index.generation, 1u);
    const auto before =
        Luminumbra::TestSupport::ReadClockTestFile(P::snapshot_index_path(directory));
    EXPECT_FALSE(P::WorldSaveService::write_member_bytes(directory, path, "invalid", nullptr));
    EXPECT_EQ(Luminumbra::TestSupport::ReadClockTestFile(directory / path), bytes);
    EXPECT_EQ(Luminumbra::TestSupport::ReadClockTestFile(P::snapshot_index_path(directory)),
              before);
    EXPECT_FALSE(P::journal_pending(directory));
}

TEST(SimulationPendingStateTest, LedgerCommitRechecksRetainedMemberAfterBaseline) {
    const Luminumbra::TestSupport::HeadlessRoot root;
    const auto directory = root.path() / "first";
    std::filesystem::create_directories(directory);
    {
        P::SaveTransaction initial(directory, 0, {}, &P::WorldSaveService::member_digest);
        ASSERT_TRUE(initial.begin(nullptr));
        ASSERT_TRUE(P::WorldSaveService::finalize_indexed_envelope(directory));
        ASSERT_TRUE(initial.commit(nullptr));
    }
    P::WorldSaveService::SaveFactsScope facts(directory);
    ASSERT_TRUE(facts.validate(nullptr));
    P::SaveTransaction tx(directory, 0, {}, &P::WorldSaveService::member_digest);
    ASSERT_TRUE(tx.begin(nullptr));
    Luminumbra::world::ActiveRegionLedger ledger;
    ledger.set_local_anchor({0, 0, 0});
    ASSERT_TRUE(P::WorldSaveService::save_active_regions(
        ledger, Luminumbra::world::WorldClock{}, directory));
    std::ofstream(directory / "chunks/region/simulation-pending.spn", std::ios::binary) << "bad";
    EXPECT_FALSE(tx.commit(nullptr));
    EXPECT_FALSE(std::filesystem::exists(P::WorldSaveService::active_regions_path(directory)));
}

TEST_F(AuthorityHashStateTest, RefusalDoesNotConsumeASequence) {
    auto& bus = first.GetSimulationEventBus();
    EXPECT_THROW((void)bus.publish(100, "topic", std::string(8u * 1024u * 1024u, 'x')),
                 std::length_error);
    EXPECT_EQ(bus.next_sequence(), 0u);
    EXPECT_EQ(bus.pending_count(), 0u);
}
TEST_F(AuthorityHashStateTest, FutureQueueAccountingOnlyVisitsReplacedRecords) {
    auto& bus = first.GetSimulationEventBus();
    std::vector<luminumbra::simulation::SimulationEvent> events;
    for (std::uint64_t i = 0; i < 128; ++i)
        events.push_back({100, 0, i, "topic", "xyz"});
    const auto before = bus.drain_work().replacement_records;
    auto batch = luminumbra::simulation::OrderedEventBus::prepare_pending(std::move(events), 128);
    bus.install_pending(std::move(batch));
    EXPECT_EQ(bus.pending_usage().text_bytes, 128u * 8u);
    ASSERT_NO_FATAL_FAILURE(Advance(first, 8));
    EXPECT_EQ(bus.drain_work().replacement_records - before, 128u);
    EXPECT_EQ(bus.pending_usage().count, 128u);
    bus.publish(9, "a", "b");
    bus.subscribe([](const auto& event) {
        if (event.topic == "a")
            throw std::runtime_error("injected callback failure");
    });
    EXPECT_THROW((void)bus.drain(9), std::runtime_error);
    EXPECT_EQ(bus.pending_usage().text_bytes, 128u * 8u + 2u);
    bus.drain_without_capture(9);
    EXPECT_EQ(bus.pending_usage().text_bytes, 128u * 8u);
    bus.drain_without_capture(100);
    EXPECT_EQ(bus.pending_usage().count, 0u);
    EXPECT_EQ(bus.pending_usage().text_bytes, 0u);
    EXPECT_EQ(bus.drain_work().replacement_records - before, 128u);
}

TEST(SimulationPendingStateTest, CodecPreservesBinaryPayloadAndRefusesAmbiguousOrders) {
    P::SimulationPendingState input;
    input.next_sequence = 3;
    input.events = {{5, 1, 0, "a", "one"}, {5, -1, 2, "b", std::string("a\0\xff", 3)}};
    const auto bytes = input.encode();
    P::SimulationPendingState loaded;
    std::string error;
    ASSERT_TRUE(P::SimulationPendingState::decode(bytes, loaded, error)) << error;
    ASSERT_EQ(loaded.events.size(), 2u);
    EXPECT_EQ(loaded.events.front().payload, input.events.back().payload);
    EXPECT_EQ(loaded.encode(), bytes);
    EXPECT_FALSE(P::SimulationPendingState::decode(bytes.substr(1), loaded, error));
    EXPECT_EQ(loaded.encode(), bytes);
    input.events.back().sequence = 0;
    EXPECT_THROW((void)input.encode(), std::invalid_argument);
    input.events.back().sequence = 3;
    EXPECT_THROW((void)input.encode(), std::invalid_argument);
}
} // namespace
