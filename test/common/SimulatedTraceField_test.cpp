#include "../support/GameSessionTestWorld.h"
#include "../support/IndexedSaveFixture.h"

#include "luminumbra/core/Types.h"
#include "luminumbra_client/app/TraceEvents.h"
#include "luminumbra_client/rendering/TraceFieldRenderMirror.h"
#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/fields/SimulatedTraceField.h"
#include "luminumbra_common/fields/TraceFieldReplication.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"
#include "luminumbra_common/net/ReplicationProtocol.h"
#include "luminumbra_common/net/SessionJoin.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/TraceFieldPersistence.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/TraceWalkers.h"
#include "luminumbra_common/world/WorldClock.h"

#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace N = Luminumbra::Net;
namespace P = Luminumbra::Persistence;
namespace W = Luminumbra::world;
using Luminumbra::JobSystem;
using Luminumbra::Vec3;
using Luminumbra::Rendering::TraceFieldRenderMirror;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::TestSupport::ReadClockTestFile;
using W::GameSession;
using W::SimulatedTraceCell;
using W::SimulatedTraceField;
using W::TraceActorKind;
using W::TraceCellKey;
using W::TraceQueryFilter;

void ConfigureSession(GameSession& session,
                      const HeadlessRoot& root,
                      JobSystem& jobs,
                      bool active_regions) {
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(active_regions);
    session.SetAetherStateEnabled(false);
    session.SetWeatherRainEnabled(false);
    if (active_regions) {
        session.SetRegionSchedulerConfig({.work_limit = 0, .hold_ticks = 8, .reduced_shift = 4});
        session.SetReplicatedSimulationAnchors({});
    }
}

std::string CompositeHash(GameSession& session) {
    const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
    if (!result.capture) {
        return {};
    }
    return result.capture->composite;
}

SimulatedTraceField MakeSampleField() {
    SimulatedTraceField field;
    EXPECT_TRUE(field.seed_road({0.5f, 2.0f, 0.5f}, 10));
    EXPECT_TRUE(
        field.stamp_step({1.5f, 2.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 20, TraceActorKind::Player));
    EXPECT_TRUE(
        field.stamp_step({2.5f, 2.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 30, TraceActorKind::Player));
    EXPECT_TRUE(
        field.stamp_step({2.5f, 2.0f, 1.5f}, {0.0f, 0.0f, 1.0f}, 45, TraceActorKind::Creature));
    EXPECT_TRUE(field.stamp_burn({-3.5f, 2.0f, -1.5f}, 50, 100));
    EXPECT_TRUE(
        field.stamp_spill({4.5f, 2.0f, -2.5f}, 60, {0.6f, 0.0f, 0.8f}, TraceActorKind::Blood));
    return field;
}

TEST(SimulatedTraceFieldTest, EmptyFieldProducesZeroPersistenceAndHashContribution) {
    const SimulatedTraceField empty;
    EXPECT_TRUE(empty.empty());
    EXPECT_TRUE(P::SerializeTraceField(empty).empty());

    P::TraceFieldAuthorityContributor contributor;
    contributor.Refresh(empty);
    EXPECT_TRUE(contributor.canonical_state().empty());

    P::AuthorityContributorRegistry registry;
    ASSERT_TRUE(registry.Register(contributor));
    EXPECT_TRUE(registry.SerializeCanonicalState().empty());

    SimulatedTraceField decoded;
    EXPECT_TRUE(decoded.stamp_step({1.0f, 0.0f, 1.0f}, {1.0f, 0.0f, 0.0f}, 5));
    std::string error = "prior";
    ASSERT_TRUE(P::DecodeTraceField("", decoded, error));
    EXPECT_TRUE(decoded.empty());
    EXPECT_TRUE(error.empty());
}

TEST(SimulatedTraceFieldTest, CodecRoundTripIsDeterministicAndPreservesAllFields) {
    const SimulatedTraceField original = MakeSampleField();
    const std::string encoded = P::SerializeTraceField(original);
    ASSERT_FALSE(encoded.empty());
    EXPECT_EQ(encoded, P::SerializeTraceField(original));

    SimulatedTraceField restored;
    std::string error;
    ASSERT_TRUE(P::DecodeTraceField(encoded, restored, error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(original.equivalent_state(restored));
    EXPECT_EQ(P::SerializeTraceField(restored), encoded);
}

TEST(SimulatedTraceFieldTest, CodecRefusesInvalidMagicVersionChecksumAndLength) {
    const SimulatedTraceField original = MakeSampleField();
    const std::string valid = P::SerializeTraceField(original);
    ASSERT_GT(valid.size(), 24u);

    SimulatedTraceField baseline;
    ASSERT_TRUE(baseline.seed_road({9.5f, 1.0f, 9.5f}, 7));

    const auto expect_refused = [&](const std::string& candidate, const char* label) {
        SCOPED_TRACE(label);
        SimulatedTraceField target = baseline;
        std::string error;
        EXPECT_FALSE(P::DecodeTraceField(candidate, target, error));
        EXPECT_FALSE(error.empty());
        EXPECT_TRUE(target.equivalent_state(baseline));
    };

    {
        std::string bad_magic = valid;
        bad_magic[3] = 'X';
        expect_refused(bad_magic, "bad_magic");
    }
    {
        std::string bad_version = valid;
        bad_version[4] = 2;
        expect_refused(bad_version, "unsupported_version");
    }
    {
        std::string bad_checksum = valid;
        bad_checksum.back() = static_cast<char>(bad_checksum.back() ^ 0x01);
        expect_refused(bad_checksum, "corrupt_checksum");
    }
    {
        std::string bad_payload = valid;
        bad_payload[12] = static_cast<char>(bad_payload[12] ^ 0x40);
        expect_refused(bad_payload, "corrupt_payload_byte");
    }
    { expect_refused(valid.substr(0, valid.size() - 1), "truncated"); }
    { expect_refused(valid + '\0', "trailing_byte"); }
    {
        std::string framing_error;
        EXPECT_FALSE(P::ValidateTraceFieldMemberFraming("", framing_error));
        EXPECT_FALSE(framing_error.empty());
    }
}

std::string RecomputeTraceChecksum(std::string bytes) {
    constexpr std::uint64_t kFnvOffset = 14695981039346656037ull;
    constexpr std::uint64_t kFnvPrime = 1099511628211ull;
    std::uint64_t hash = kFnvOffset;
    const std::size_t body = bytes.size() - 8;
    for (std::size_t i = 0; i < body; ++i) {
        hash ^= static_cast<std::uint8_t>(bytes[i]);
        hash *= kFnvPrime;
    }
    for (unsigned i = 0; i < 8; ++i) {
        bytes[body + i] = static_cast<char>((hash >> (8u * i)) & 0xffu);
    }
    return bytes;
}

TEST(SimulatedTraceFieldTest, CodecRefusesCorruptCellSemanticsEvenWithValidChecksum) {
    SimulatedTraceField two_cells;
    ASSERT_TRUE(two_cells.stamp_step({1.5f, 1.0f, 1.5f}, {1.0f, 0.0f, 0.0f}, 10));
    ASSERT_TRUE(two_cells.stamp_step({2.5f, 1.0f, 1.5f}, {1.0f, 0.0f, 0.0f}, 11));
    const std::string valid_two = P::SerializeTraceField(two_cells);
    ASSERT_EQ(valid_two.size(), 10u + 2u * 34u + 8u);

    SimulatedTraceField one_cell;
    ASSERT_TRUE(one_cell.stamp_step({1.5f, 1.0f, 1.5f}, {1.0f, 0.0f, 0.0f}, 10));
    const std::string valid_one = P::SerializeTraceField(one_cell);
    ASSERT_EQ(valid_one.size(), 10u + 34u + 8u);

    const auto expect_refused = [&](const std::string& candidate, const char* label) {
        SCOPED_TRACE(label);
        SimulatedTraceField out;
        std::string error;
        EXPECT_FALSE(P::DecodeTraceField(candidate, out, error));
        EXPECT_FALSE(error.empty());
        EXPECT_TRUE(out.empty());
    };

    // Unsorted / swapped keys.
    {
        std::string swapped = valid_two;
        for (std::size_t i = 0; i < 34; ++i) {
            std::swap(swapped[10 + i], swapped[10 + 34 + i]);
        }
        expect_refused(RecomputeTraceChecksum(swapped), "unsorted_keys");
    }
    // Duplicate keys.
    {
        std::string dup = valid_two;
        for (std::size_t i = 0; i < 8; ++i) {
            dup[10 + 34 + i] = dup[10 + i];
        }
        expect_refused(RecomputeTraceChecksum(dup), "duplicate_keys");
    }
    // Zero flags.
    {
        std::string zero_flags = valid_one;
        zero_flags[10 + 12] = 0;
        expect_refused(RecomputeTraceChecksum(zero_flags), "zero_flags");
    }
    // Path wear above 4 (wear = 5).
    {
        std::string bad_wear = valid_one;
        bad_wear[10 + 12] = 5;
        expect_refused(RecomputeTraceChecksum(bad_wear), "wear_over_limit");
    }
    // Reserved upper flag bit set.
    {
        std::string bad_bit = valid_one;
        bad_bit[10 + 12] = static_cast<char>(0x21);
        expect_refused(RecomputeTraceChecksum(bad_bit), "reserved_flag_bit");
    }
    // Unknown actor kind.
    {
        std::string bad_actor = valid_one;
        bad_actor[10 + 13] = 99;
        expect_refused(RecomputeTraceChecksum(bad_actor), "unknown_actor_kind");
    }
    // Direction magnitude > 1.0 (dx = 1000, dz = 1000 -> sq = 2,000,000).
    {
        std::string bad_dir = valid_one;
        bad_dir[10 + 16] = static_cast<char>(1000 & 0xff);
        bad_dir[10 + 17] = static_cast<char>((1000 >> 8) & 0xff);
        expect_refused(RecomputeTraceChecksum(bad_dir), "direction_magnitude_over_unit");
    }
    // Scorch bit set without burn expiry tick.
    {
        std::string bad_scorch = valid_one;
        bad_scorch[10 + 12] = static_cast<char>(SimulatedTraceField::kScorchBit);
        expect_refused(RecomputeTraceChecksum(bad_scorch), "scorch_without_expiry");
    }
    // Burn expiry tick set without scorch bit.
    {
        std::string bad_expiry = valid_one;
        bad_expiry[10 + 26] = 1;
        expect_refused(RecomputeTraceChecksum(bad_expiry), "expiry_without_scorch");
    }
}

TEST(SimulatedTraceFieldTest,
     TrackingQueriesReturnIdenticalAgeDirectionAndFreshnessAcrossReloadAndReplay) {
    SimulatedTraceField server_field;
    ASSERT_TRUE(server_field.stamp_step(
        {10.5f, 3.0f, 20.5f}, {1.0f, 0.0f, 0.0f}, 100, TraceActorKind::Creature));
    ASSERT_TRUE(server_field.stamp_step(
        {11.5f, 3.0f, 20.5f}, {1.0f, 0.0f, 0.0f}, 120, TraceActorKind::Creature));
    ASSERT_TRUE(server_field.stamp_step(
        {12.5f, 3.0f, 20.5f}, {1.0f, 0.0f, 0.0f}, 140, TraceActorKind::Creature));
    ASSERT_TRUE(server_field.stamp_burn({14.5f, 3.0f, 20.5f}, 130, 0));

    // Different vertical layer at the same horizontal cell must not match.
    EXPECT_FALSE(server_field.query_track({12.5f, 8.0f, 20.5f}, 200).has_value());

    const auto direct = server_field.query_track({12.5f, 3.0f, 20.5f}, 240, 1000);
    ASSERT_TRUE(direct.has_value());
    if (!direct) {
        return;
    }
    EXPECT_EQ(direct->age_ticks, 100u);
    EXPECT_EQ(direct->freshness_milli, 900u);
    EXPECT_EQ(direct->dir_x_milli, 1000);
    EXPECT_EQ(direct->dir_z_milli, 0);
    EXPECT_EQ(direct->actor, TraceActorKind::Creature);
    EXPECT_EQ(direct->path_wear(), 1u);

    // Save + reload round-trip via standalone PublicationFilesystem member IO.
    const HeadlessRoot root;
    const fs::path save_dir = root.path() / "standalone-trace-save";
    const std::string encoded = P::SerializeTraceField(server_field);
    std::string io_error;
    ASSERT_TRUE(P::WriteTraceFieldMember(save_dir, encoded, io_error)) << io_error;

    std::string loaded_bytes;
    ASSERT_TRUE(P::ReadTraceFieldMember(save_dir, loaded_bytes, io_error)) << io_error;
    SimulatedTraceField replayed_field;
    ASSERT_TRUE(P::DecodeTraceField(loaded_bytes, replayed_field, io_error)) << io_error;

    TraceQueryFilter filter;
    filter.actor_filter = TraceActorKind::Creature;
    filter.max_age_ticks = 1000;

    const auto server_list =
        server_field.query_tracks_in_radius({11.5f, 3.0f, 20.5f}, 4, 240, filter);
    const auto replay_list =
        replayed_field.query_tracks_in_radius({11.5f, 3.0f, 20.5f}, 4, 240, filter);
    ASSERT_EQ(server_list.size(), 3u);
    EXPECT_EQ(server_list, replay_list);
    EXPECT_EQ(server_list[0].cell, (TraceCellKey{12, 20}));
    EXPECT_EQ(server_list[1].cell, (TraceCellKey{11, 20}));
    EXPECT_EQ(server_list[2].cell, (TraceCellKey{10, 20}));

    const auto server_freshest =
        server_field.find_freshest_track({11.5f, 3.0f, 20.5f}, 4, 240, filter);
    const auto replay_freshest =
        replayed_field.find_freshest_track({11.5f, 3.0f, 20.5f}, 4, 240, filter);
    ASSERT_TRUE(server_freshest.has_value());
    ASSERT_TRUE(replay_freshest.has_value());
    if (!server_freshest || !replay_freshest) {
        return;
    }
    EXPECT_EQ(*server_freshest, *replay_freshest);

    const auto server_dir =
        server_field.follow_trail_direction({11.5f, 3.0f, 20.5f}, 4, 240, filter);
    const auto replay_dir =
        replayed_field.follow_trail_direction({11.5f, 3.0f, 20.5f}, 4, 240, filter);
    ASSERT_TRUE(server_dir.has_value());
    ASSERT_TRUE(replay_dir.has_value());
    if (!server_dir || !replay_dir) {
        return;
    }
    EXPECT_EQ(*server_dir, *replay_dir);
    EXPECT_FLOAT_EQ(server_dir->x, 1.0f);
    EXPECT_FLOAT_EQ(server_dir->y, 0.0f);

    // Burn expires identically at regrowth deadline on both server and replay.
    const std::uint64_t expiry_tick = 130 + SimulatedTraceField::kDefaultRegrowthTicks;
    EXPECT_EQ(server_field.advance(expiry_tick - 1), 0u);
    EXPECT_EQ(replayed_field.advance(expiry_tick - 1), 0u);
    EXPECT_TRUE(server_field.query_track({14.5f, 3.0f, 20.5f}, expiry_tick - 1).has_value());
    EXPECT_EQ(server_field.advance(expiry_tick), 1u);
    EXPECT_EQ(replayed_field.advance(expiry_tick), 1u);
    EXPECT_FALSE(server_field.query_track({14.5f, 3.0f, 20.5f}, expiry_tick).has_value());
    EXPECT_FALSE(replayed_field.query_track({14.5f, 3.0f, 20.5f}, expiry_tick).has_value());
    EXPECT_TRUE(server_field.equivalent_state(replayed_field));
}

TEST(SimulatedTraceFieldTest, GameSessionSaveReloadPreservesTracesAndRefusesCorruption) {
    EXPECT_TRUE(P::member_path_allowed(P::kTraceFieldStatePath));
    for (const bool active_regions : {false, true}) {
        SCOPED_TRACE(active_regions ? "regional" : "legacy");
        const HeadlessRoot root;
        JobSystem jobs;
        jobs.startup(1);

        GameSession baseline;
        ConfigureSession(baseline, root, jobs, active_regions);
        ASSERT_TRUE(baseline.CreateWorld("Trace baseline", "4242", "default"));
        const std::string baseline_hash = CompositeHash(baseline);
        ASSERT_FALSE(baseline_hash.empty());

        const fs::path empty_save = root.path() / "empty-save";
        ASSERT_TRUE(baseline.SaveWorldStateTo(empty_save, nullptr, true));
        EXPECT_FALSE(fs::exists(empty_save / P::kTraceFieldStatePath));
        EXPECT_TRUE(P::WorldSaveService::validate_save(empty_save));

        GameSession session;
        ConfigureSession(session, root, jobs, active_regions);
        ASSERT_TRUE(session.CreateWorld("Trace world", "4242", "default"));
        EXPECT_EQ(CompositeHash(session), baseline_hash);

        ASSERT_TRUE(session.RecordTraceStep({5.5f, 2.0f, 6.5f}, {1.0f, 0.0f, 0.0f}));
        ASSERT_TRUE(session.RecordTraceBurn({7.5f, 2.0f, 6.5f}, 40));
        ASSERT_TRUE(session.RecordTraceSpill({8.5f, 2.0f, 6.5f}, {0.0f, 0.0f, 1.0f}));
        const std::string traced_hash = CompositeHash(session);
        ASSERT_FALSE(traced_hash.empty());
        EXPECT_NE(traced_hash, baseline_hash);

        const fs::path traced_save = root.path() / "traced-save";
        ASSERT_TRUE(session.SaveWorldStateTo(traced_save, nullptr, true));
        EXPECT_TRUE(fs::exists(traced_save / P::kTraceFieldStatePath));
        EXPECT_TRUE(P::WorldSaveService::validate_save(traced_save));

        // Reload into a fresh session and verify state, hash and tracking queries match.
        GameSession reloaded;
        ConfigureSession(reloaded, root, jobs, active_regions);
        ASSERT_TRUE(reloaded.CreateWorld("Trace reload target", "4242", "default"));
        ASSERT_TRUE(reloaded.LoadWorldStateFrom(traced_save)) << reloaded.GetWorldOpenError();
        EXPECT_TRUE(session.GetTraceField().equivalent_state(reloaded.GetTraceField()));
        EXPECT_EQ(CompositeHash(reloaded), traced_hash);

        const auto server_q = session.GetTraceField().query_track({5.5f, 2.0f, 6.5f}, 10);
        const auto reload_q = reloaded.GetTraceField().query_track({5.5f, 2.0f, 6.5f}, 10);
        ASSERT_TRUE(server_q.has_value());
        ASSERT_TRUE(reload_q.has_value());
        if (!server_q || !reload_q) {
            return;
        }
        EXPECT_EQ(*server_q, *reload_q);

        // Corrupt trace-field.trc on disk: validate_save and LoadWorldStateFrom must refuse
        // cleanly without modifying the live reloaded session.
        const fs::path corrupt_save = root.path() / "corrupt-save";
        fs::copy(traced_save, corrupt_save, fs::copy_options::recursive);
        {
            std::string raw = ReadClockTestFile(corrupt_save / P::kTraceFieldStatePath);
            ASSERT_FALSE(raw.empty());
            raw.back() = static_cast<char>(raw.back() ^ 0xff);
            std::ofstream out(corrupt_save / P::kTraceFieldStatePath,
                              std::ios::binary | std::ios::trunc);
            out.write(raw.data(), static_cast<std::streamsize>(raw.size()));
            ASSERT_TRUE(out.good());
        }
        std::vector<std::string> errors;
        EXPECT_FALSE(P::WorldSaveService::validate_save(corrupt_save, &errors));
        EXPECT_FALSE(reloaded.LoadWorldStateFrom(corrupt_save));
        EXPECT_TRUE(session.GetTraceField().equivalent_state(reloaded.GetTraceField()));
        EXPECT_EQ(CompositeHash(reloaded), traced_hash);

        // Clearing traces and re-saving removes stale trace-field.trc so old traces never return.
        session.GetTraceField().clear();
        ASSERT_TRUE(session.SaveWorldStateTo(traced_save, nullptr, true));
        EXPECT_FALSE(fs::exists(traced_save / P::kTraceFieldStatePath));
        EXPECT_TRUE(P::WorldSaveService::validate_save(traced_save));
        ASSERT_TRUE(reloaded.LoadWorldStateFrom(traced_save)) << reloaded.GetWorldOpenError();
        EXPECT_TRUE(reloaded.GetTraceField().empty());
        EXPECT_EQ(CompositeHash(reloaded), baseline_hash);
    }
}

// Compare the live cells independently of the codec and same_state(). A revision belongs
// to one replication stream and starts again when a save or checkpoint is decoded.
void ExpectTraceRecords(const SimulatedTraceField& expected, const SimulatedTraceField& actual) {
    ASSERT_EQ(actual.cell_count(), expected.cell_count());
    for (const auto& [key, cell] : expected.cells()) {
        SCOPED_TRACE(::testing::Message() << "cell (" << key.x << ", " << key.z << ")");
        const auto* found = actual.find_cell(key);
        ASSERT_NE(found, nullptr);
        EXPECT_EQ(found->height_mm, cell.height_mm);
        EXPECT_EQ(found->flags, cell.flags);
        EXPECT_EQ(found->actor, cell.actor);
        EXPECT_EQ(found->dir_x_milli, cell.dir_x_milli);
        EXPECT_EQ(found->dir_z_milli, cell.dir_z_milli);
        EXPECT_EQ(found->last_stamp_tick, cell.last_stamp_tick);
        EXPECT_EQ(found->burn_expiry_tick, cell.burn_expiry_tick);
    }
}

struct TraceFrame {
    std::uint64_t tick;
    SimulatedTraceField field;
    std::string composite;
    std::optional<std::uint64_t> digest;
};

TraceFrame CaptureTraceFrame(GameSession& game) {
    TraceFrame frame{game.GetSimulationTickCount(),
                     game.GetTraceField(),
                     CompositeHash(game),
                     game.CaptureSessionDigest()};
    EXPECT_FALSE(frame.composite.empty());
    EXPECT_TRUE(frame.digest.has_value());
    return frame;
}

void ExpectTraceFrame(const TraceFrame& expected, const TraceFrame& actual) {
    SCOPED_TRACE(expected.tick);
    ASSERT_EQ(actual.tick, expected.tick);
    ExpectTraceRecords(expected.field, actual.field);
    EXPECT_EQ(actual.composite, expected.composite);
    EXPECT_EQ(actual.digest, expected.digest);
}

class TraceWorldTest : public ::testing::Test {
protected:
    static constexpr auto kFade =
        SimulatedTraceField::kDefaultTrackMaxAgeTicks + SimulatedTraceField::kFadeStepTicks;
    static constexpr std::uint64_t kTicksUntilFade = 8;
    static constexpr auto kBorder = Luminumbra::CHUNK_SIZE_X;
    static constexpr float kBorderX = static_cast<float>(kBorder);
    static constexpr TraceCellKey kFadingCell{kBorder - 2, -3};
    HeadlessRoot root;
    JobSystem jobs;

    void SetUp() override {
        jobs.startup(1);
    }

    std::unique_ptr<GameSession> Fresh() {
        auto game =
            std::make_unique<GameSession>(W::OwnerContinuationOptions{.owner_continuation = true});
        ConfigureSession(*game, root, jobs, true);
        game->SetSimulatedTracesEnabled(true);
        return game;
    }

    static void WearPath(GameSession& game) {
        // Start close to a fade boundary without running thousands of empty ticks.
        const auto save = game.GetWorldSaveDir();
        const W::WorldClock clock(kFade - kTicksUntilFade - 1, game.GetWorldClock().calendar());
        auto metadata = nlohmann::json::parse(ReadClockTestFile(save / "world_info.json"));
        clock.write_metadata(metadata);
        auto ledger = game.GetActiveRegionLedger();
        ledger.restore_clock(clock);
        ASSERT_TRUE(
            P::WorldSaveService::save_metadata_and_active_regions(metadata.dump(), ledger, save));
        ASSERT_TRUE(game.LoadWorldState()) << game.GetWorldOpenError();
        game.SetReplicatedSimulationAnchors({});

        auto& field = game.GetTraceField();
        const Vec3 heading{-3.0f, 0.0f, 4.0f};
        const Vec3 faded{4.5f, 2.0f, -2.5f};
        const Vec3 older{5.5f, 2.0f, -2.5f};
        ASSERT_TRUE(field.stamp_step(faded, heading, 0));
        ASSERT_TRUE(field.stamp_step(older, heading, kFade / 2, TraceActorKind::Creature));
        ASSERT_TRUE(field.stamp_step(
            {kBorderX - 1.5f, 2.0f, -2.5f}, heading, SimulatedTraceField::kFadeStepTicks));
        ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
        ASSERT_FALSE(game.GetRegionSchedulerFault());
        ASSERT_EQ(game.GetSimulationTickCount(), kFade - kTicksUntilFade);
        ASSERT_EQ(field.find_cell({4, -3}), nullptr);
        ASSERT_NE(field.find_cell(kFadingCell), nullptr);
        const auto aged = field.query_track(older, game.GetSimulationTickCount());
        if (!aged) {
            FAIL() << "The partially faded track is missing";
        }
        EXPECT_GT(aged->freshness_milli, 0u);
        EXPECT_LT(aged->freshness_milli, 1000u);

        // Crossing back and forth leaves different wear and opposite headings at the seam.
        const Vec3 west{kBorderX - 0.5f, 2.125f, -2.25f};
        const Vec3 east{kBorderX, 2.375f, -2.625f};
        for (const auto& position : std::to_array<Vec3>({west, east, west, east, west, east})) {
            const std::pair<std::uint64_t, Vec3> mover{1, position};
            game.ObserveSimulatedTraces({&mover, 1});
        }
        ASSERT_TRUE(game.RecordTraceBurn(east, 7));
        ASSERT_TRUE(game.RecordTraceSpill({6.5f, 2.25f, -2.5f}, heading));
        ASSERT_EQ(field.cell_count(), 5u);
        const auto* left = field.find_cell({kBorder - 1, -3});
        const auto* right = field.find_cell({kBorder, -3});
        ASSERT_NE(left, nullptr);
        ASSERT_NE(right, nullptr);
        EXPECT_EQ(left->flags, 2u);
        EXPECT_EQ(right->flags, 3u | SimulatedTraceField::kScorchBit);
        EXPECT_GT(right->burn_expiry_tick, game.GetSimulationTickCount());
        EXPECT_EQ(right->dir_x_milli, 800);
        EXPECT_EQ(right->dir_z_milli, -600);
    }

    static bool Step(GameSession& game, std::uint64_t tick) {
        if (game.TickSimulation(game.GetSimulationClock().fixed_dt()) != 1 ||
            game.GetRegionSchedulerFault() || game.GetSimulationTickCount() != tick) {
            return false;
        }
        // A new step after the old print fades must extend the saved wear.
        if (tick == kFade + 1) {
            return game.RecordTraceStep({kBorderX, 2.375f, -2.625f}, {-4.0f, 0.0f, 3.0f});
        }
        return true;
    }

    void ReloadAndJoin(bool populated) {
        auto original = Fresh();
        ASSERT_TRUE(original->CreateWorld("Tracks", "4242", "default"));
        original->SetReplicatedSimulationAnchors({});
        if (populated) {
            ASSERT_NO_FATAL_FAILURE(WearPath(*original));
        }
        const auto saved = CaptureTraceFrame(*original);
        ASSERT_EQ(saved.field.empty(), !populated);
        const auto id = original->GetMetadata().worldId;
        ASSERT_TRUE(original->SaveWorld());
        const auto member = original->GetWorldSaveDir() / P::kTraceFieldStatePath;
        ASSERT_EQ(fs::exists(member), populated);
        if (populated) {
            EXPECT_EQ(ReadClockTestFile(member), P::SerializeTraceField(saved.field));
        }

        // Keep an uninterrupted reference for every tick, then close the writer before open.
        std::vector<TraceFrame> continuation;
        for (std::uint64_t offset = 1; offset <= kTicksUntilFade + 4; ++offset) {
            ASSERT_TRUE(Step(*original, saved.tick + offset));
            continuation.push_back(CaptureTraceFrame(*original));
            const auto& field = original->GetTraceField();
            if (populated) {
                EXPECT_EQ(field.find_cell(kFadingCell) != nullptr, saved.tick + offset < kFade);
            } else {
                EXPECT_TRUE(field.empty());
            }
        }
        if (populated) {
            const auto* path = original->GetTraceField().find_cell({kBorder, -3});
            ASSERT_NE(path, nullptr);
            EXPECT_EQ(path->flags & SimulatedTraceField::kPathWearMask,
                      SimulatedTraceField::kMaxPathWear);
        }
        original.reset();

        auto host = Fresh();
        ASSERT_TRUE(host->LoadWorld(id)) << host->GetWorldOpenError();
        host->SetReplicatedSimulationAnchors({});
        ASSERT_NO_FATAL_FAILURE(ExpectTraceFrame(saved, CaptureTraceFrame(*host)));
        ASSERT_NO_FATAL_FAILURE(Join(*host, saved, continuation));
    }

    void
    Join(GameSession& host, const TraceFrame& saved, const std::vector<TraceFrame>& continuation) {
        // Serve the reopened boundary even as the host advances during the handshake.
        W::RuntimeCheckpointReport report;
        const auto frozen = W::RuntimeCheckpoint::Capture(host, report);
        ASSERT_TRUE(frozen) << report.error;
        auto bytes = std::make_shared<std::string>();
        ASSERT_TRUE(frozen->Encode(*bytes, report)) << report.error;
        ASSERT_EQ(report.authority_hash, saved.composite);
        N::SessionJoinHostConfig config;
        config.fingerprint = W::RuntimeCheckpoint::Fingerprint(host);
        config.completed_tick = saved.tick;
        // No avatar is needed. Both worlds apply the same ground stamps at fixed ticks.
        N::SessionJoinHost server(config,
                                  {.checkpoint =
                                       [&](N::JoinCheckpoint& out) {
                                           out = {saved.tick, bytes};
                                           return N::JoinWork::Ready;
                                       },
                                   .spawn =
                                       [](std::uint64_t, std::vector<std::uint8_t>&) {
                                           return true;
                                       }});
        auto [outbound, inbound] = N::MakeLoopbackPair();
        ASSERT_TRUE(server.AddConnection(std::move(outbound)));
        auto candidate = Fresh();
        ASSERT_TRUE(candidate->CreateTransientWorld("Tracks", "4242", "default"));
        ASSERT_TRUE(candidate->GetTraceField().empty());
        N::SessionJoinClientConfig guest_config;
        guest_config.fingerprint = W::RuntimeCheckpoint::Fingerprint(*candidate);
        std::unique_ptr<W::RestoredCheckpointWorld> guest;
        auto next = continuation.begin();
        const auto restore = [&](std::uint64_t tick, const std::string& received) {
            guest =
                W::RuntimeCheckpoint::Restore(received, std::move(candidate), root.path(), report);
            if (!guest || tick != saved.tick) {
                return N::JoinWork::Failed;
            }
            ExpectTraceFrame(saved, CaptureTraceFrame(guest->session()));
            return N::JoinWork::Ready;
        };
        const auto apply = [&](const N::SessionTickRecord& record,
                               bool verify,
                               std::optional<std::uint64_t>& hash) {
            if (!guest || next == continuation.end() || record.tick != next->tick ||
                !Step(guest->session(), record.tick)) {
                return false;
            }
            const auto actual = CaptureTraceFrame(guest->session());
            ExpectTraceFrame(*next, actual);
            ++next;
            if (verify) {
                hash = actual.digest;
            }
            return true;
        };
        N::SessionJoinClient client(
            std::move(inbound), guest_config, {.restore = restore, .apply = apply});

        // A replication-only observer receives the same cells by delta, including removals.
        auto [sender, receiver] = N::MakeLoopbackPair();
        N::ReplicationServer publisher;
        publisher.AddClient(1, sender.get());
        N::ReplicationClient observer(1, receiver.get());
        const auto replicate = [&] {
            const auto& field = host.GetTraceField();
            const auto tick = host.GetSimulationTickCount();
            const bool changed = observer.trace_mirror().cells() != field.cells();
            EXPECT_EQ(publisher.BroadcastTraceDeltas(tick, field), changed ? 1u : 0u);
            observer.PumpInbound();
            publisher.PumpInbound();
            EXPECT_EQ(observer.trace_mirror().cells(), field.cells());
            EXPECT_EQ(publisher.BroadcastTraceDeltas(tick, field), 0u);
        };
        replicate();
        client.Poll();
        for (const auto& frame : continuation) {
            // The guest must see the fade and the next step while playing live.
            if (frame.tick == saved.tick + kTicksUntilFade) {
                ASSERT_EQ(client.phase(), N::SessionJoinPhase::Active);
                ASSERT_EQ(client.completed_tick(), host.GetSimulationTickCount());
            }
            server.Poll();
            ASSERT_EQ(server.BeginTick().tick, frame.tick);
            ASSERT_TRUE(Step(host, frame.tick));
            const auto actual = CaptureTraceFrame(host);
            ExpectTraceFrame(frame, actual);
            server.EndTick(actual.digest);
            client.Poll();
            ASSERT_NE(client.phase(), N::SessionJoinPhase::Failed)
                << report.error << N::DescribeSessionJoinRefusal(client.refusal());
            replicate();
        }
        EXPECT_EQ(client.phase(), N::SessionJoinPhase::Active);
        EXPECT_EQ(client.completed_tick(), host.GetSimulationTickCount());
        EXPECT_EQ(next, continuation.end());
    }
};

TEST_F(TraceWorldTest, BorderPathAndFadingTracksSurviveReloadAndJoin) {
    ReloadAndJoin(true);
}

TEST_F(TraceWorldTest, EmptyWorldStaysEmptyThroughReloadAndJoin) {
    ReloadAndJoin(false);
}

TEST_F(TraceWorldTest, DroppedHeadingChangesStateAndHashes) {
    auto original = Fresh();
    ASSERT_TRUE(original->CreateWorld("Tracks", "4242", "default"));
    ASSERT_NO_FATAL_FAILURE(WearPath(*original));
    const auto saved = CaptureTraceFrame(*original);
    ASSERT_TRUE(original->SaveWorld());
    const auto id = original->GetMetadata().worldId;
    const auto save = original->GetWorldSaveDir();
    original.reset();

    // Model a writer that silently defaulted one field. Both checksums must be valid
    // so that the same comparison used for the good save has to detect the loss.
    SimulatedTraceField altered;
    std::string error;
    const auto bytes = ReadClockTestFile(save / P::kTraceFieldStatePath);
    ASSERT_TRUE(P::DecodeTraceField(bytes, altered, error)) << error;
    ASSERT_NO_FATAL_FAILURE(ExpectTraceRecords(saved.field, altered));
    const TraceCellKey key{kBorder, -3};
    const auto* stored = altered.find_cell(key);
    ASSERT_NE(stored, nullptr);
    auto record = *stored;
    ASSERT_NE(record.dir_z_milli, 0);
    record.dir_z_milli = 0;
    ASSERT_TRUE(altered.upsert_cell(key, record));
    ASSERT_TRUE(Luminumbra::Test::WriteIndexedSingleton(
        save, P::kTraceFieldStatePath, P::SerializeTraceField(altered)));
    ASSERT_TRUE(P::WorldSaveService::validate_save(save));

    auto reloaded = Fresh();
    ASSERT_TRUE(reloaded->LoadWorld(id)) << reloaded->GetWorldOpenError();
    reloaded->SetReplicatedSimulationAnchors({});
    const auto changed = CaptureTraceFrame(*reloaded);
    ASSERT_EQ(changed.tick, saved.tick);
    ExpectTraceRecords(altered, changed.field);
    EXPECT_NONFATAL_FAILURE(ExpectTraceRecords(saved.field, changed.field), "dir_z_milli");
    EXPECT_NE(changed.composite, saved.composite);
    EXPECT_NE(changed.digest, saved.digest);
}

TEST(SimulatedTraceFieldTest, ReplicationSyncsLiveClientsLateJoinersAndHandlesLossAndStaleFrames) {
    SimulatedTraceField server_field;
    N::ReplicationServer server;

    auto [s1, c1] = N::MakeLoopbackPair();
    server.AddClient(1, s1.get());
    N::ReplicationClient live_client(1, c1.get());

    // Empty trace field sends zero frames.
    EXPECT_EQ(server.BroadcastTraceDeltas(1, server_field), 0u);

    // Stamp 18 trace cells across path, burn and spill.
    for (int i = 0; i < 12; ++i) {
        ASSERT_TRUE(server_field.stamp_step(
            {static_cast<float>(i) + 0.5f, 1.0f, 3.5f}, {1.0f, 0.0f, 0.0f}, 10 + i));
    }
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(server_field.stamp_burn({static_cast<float>(i) + 0.5f, 1.0f, 6.5f}, 25, 0));
    }
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(server_field.stamp_spill({static_cast<float>(i) + 0.5f, 1.0f, 9.5f}, 30));
    }

    // Small record budget forces multi-frame convergence for the live client.
    const W::TraceReplBudgets budgets{.max_records = 5, .max_bytes = 4096};
    for (std::uint64_t tick = 31; tick <= 40; ++tick) {
        (void)server.BroadcastTraceDeltas(tick, server_field, budgets);
        live_client.PumpInbound();
        server.PumpInbound();
    }
    EXPECT_TRUE(server_field.equivalent_state(live_client.trace_mirror()));
    EXPECT_EQ(server.BroadcastTraceDeltas(41, server_field, budgets), 0u);

    // Late joiner connects AFTER all traces exist and converges cleanly across budgeted frames.
    auto [s2, c2] = N::MakeLoopbackPair();
    server.AddClient(2, s2.get());
    N::ReplicationClient late_joiner(2, c2.get());
    EXPECT_TRUE(late_joiner.trace_mirror().empty());

    // Simulate a dropped first frame to prove ack-driven retransmission recovers cleanly.
    ASSERT_EQ(server.BroadcastTraceDeltas(42, server_field, budgets), 1u);
    {
        std::vector<std::uint8_t> dropped;
        ASSERT_TRUE(c2->TryReceiveFrame(dropped));
        EXPECT_FALSE(dropped.empty());
    }
    EXPECT_TRUE(late_joiner.trace_mirror().empty());
    ASSERT_NE(server.TraceAcked(2), nullptr);
    EXPECT_TRUE(server.TraceAcked(2)->empty());

    for (std::uint64_t tick = 43; tick <= 52; ++tick) {
        (void)server.BroadcastTraceDeltas(tick, server_field, budgets);
        late_joiner.PumpInbound();
        server.PumpInbound();
    }
    EXPECT_TRUE(server_field.equivalent_state(late_joiner.trace_mirror()));
    EXPECT_EQ(server.BroadcastTraceDeltas(53, server_field, budgets), 0u);

    // Tracking query answers on server, live client and late joiner match identically.
    const auto server_tracks = server_field.query_tracks_in_radius({5.5f, 1.0f, 3.5f}, 8, 60);
    EXPECT_EQ(live_client.trace_mirror().query_tracks_in_radius({5.5f, 1.0f, 3.5f}, 8, 60),
              server_tracks);
    EXPECT_EQ(late_joiner.trace_mirror().query_tracks_in_radius({5.5f, 1.0f, 3.5f}, 8, 60),
              server_tracks);

    // Burn expiry on server replicates removals to both live client and late joiner.
    const std::uint64_t expiry_tick = 25 + SimulatedTraceField::kDefaultRegrowthTicks;
    ASSERT_EQ(server_field.advance(expiry_tick), 4u);
    for (std::uint64_t tick = expiry_tick; tick <= expiry_tick + 3; ++tick) {
        (void)server.BroadcastTraceDeltas(tick, server_field, budgets);
        live_client.PumpInbound();
        late_joiner.PumpInbound();
        server.PumpInbound();
    }
    EXPECT_TRUE(server_field.equivalent_state(live_client.trace_mirror()));
    EXPECT_TRUE(server_field.equivalent_state(late_joiner.trace_mirror()));
    EXPECT_EQ(late_joiner.trace_mirror().cell_count(), 14u);

    // Stale (older-tick) TraceDelta frame must be ignored and never regress newer state.
    SimulatedTraceField stale_source;
    ASSERT_TRUE(stale_source.stamp_spill({99.5f, 1.0f, 99.5f}, 1));
    const auto stale_delta = W::BuildTraceDelta(stale_source, 5, {});
    const auto stale_frame =
        N::EncodeTraceFrame(N::ReplMessageType::TraceDelta, W::EncodeTraceDelta(stale_delta));
    ASSERT_TRUE(s2->SendFrame(stale_frame, N::FrameDelivery::Unreliable));
    late_joiner.PumpInbound();
    EXPECT_FALSE(late_joiner.trace_mirror().find_cell({99, 99}) != nullptr);
    EXPECT_TRUE(server_field.equivalent_state(late_joiner.trace_mirror()));
}

TEST(SimulatedTraceFieldTest, ReplicationRefusesMalformedFramesAndRespectsInterest) {
    SimulatedTraceField field;
    ASSERT_TRUE(field.stamp_step({1.5f, 0.0f, 1.5f}, {1.0f, 0.0f, 0.0f}, 1));
    ASSERT_TRUE(field.stamp_step({50.5f, 0.0f, 50.5f}, {0.0f, 0.0f, 1.0f}, 2));

    // Envelope type guards.
    EXPECT_TRUE(N::EncodeTraceFrame(N::ReplMessageType::Snapshot, {1, 2, 3}).empty());
    EXPECT_TRUE(N::EncodeTraceFrame(N::ReplMessageType::TraceDelta, {}).empty());

    // Truncation refusal on both delta and ack codecs.
    const auto delta_payload = W::EncodeTraceDelta(W::BuildTraceDelta(field, 10, {}));
    ASSERT_FALSE(delta_payload.empty());
    for (std::size_t cut = 1; cut < delta_payload.size(); ++cut) {
        std::vector<std::uint8_t> short_frame(
            delta_payload.begin(), delta_payload.begin() + static_cast<std::ptrdiff_t>(cut));
        W::TraceDeltaMsg decoded;
        EXPECT_FALSE(W::DecodeTraceDelta(short_frame, decoded)) << "cut=" << cut;
    }

    W::TraceDeltaMsg valid_msg;
    ASSERT_TRUE(W::DecodeTraceDelta(delta_payload, valid_msg));
    const auto ack_payload = W::EncodeTraceAck(W::MakeTraceAck(valid_msg));
    ASSERT_FALSE(ack_payload.empty());
    for (std::size_t cut = 1; cut < ack_payload.size(); ++cut) {
        std::vector<std::uint8_t> short_ack(ack_payload.begin(),
                                            ack_payload.begin() + static_cast<std::ptrdiff_t>(cut));
        W::TraceAckMsg decoded;
        EXPECT_FALSE(W::DecodeTraceAck(short_ack, decoded)) << "cut=" << cut;
    }

    // Interest filter narrows visible cells and sends removal when a cell leaves interest.
    N::ReplicationServer server;
    auto [s, c] = N::MakeLoopbackPair();
    server.AddClient(1, s.get());
    N::ReplicationClient client(1, c.get());

    const auto near_only = [](std::uint32_t) -> W::TraceInterestFilter {
        return [](TraceCellKey key) {
            return key.x < 10;
        };
    };
    ASSERT_EQ(server.BroadcastTraceDeltas(10, field, {}, near_only), 1u);
    client.PumpInbound();
    server.PumpInbound();
    EXPECT_EQ(client.trace_mirror().cell_count(), 1u);
    EXPECT_NE(client.trace_mirror().find_cell({1, 1}), nullptr);
    EXPECT_EQ(client.trace_mirror().find_cell({50, 50}), nullptr);

    const auto empty_interest = [](std::uint32_t) -> W::TraceInterestFilter {
        return [](TraceCellKey) {
            return false;
        };
    };
    ASSERT_EQ(server.BroadcastTraceDeltas(11, field, {}, empty_interest), 1u);
    client.PumpInbound();
    server.PumpInbound();
    EXPECT_TRUE(client.trace_mirror().empty());
}

TEST(SimulatedTraceFieldTest, RenderMirrorReflectsSimulatedFieldAndPreservesRenderOnlyFallback) {
    SimulatedTraceField sim;
    ASSERT_TRUE(sim.stamp_step({4.5f, 2.0f, 5.5f}, {1.0f, 0.0f, 0.0f}, 10));
    ASSERT_TRUE(sim.stamp_step({4.5f, 2.0f, 5.5f}, {1.0f, 0.0f, 0.0f}, 11));
    ASSERT_TRUE(sim.stamp_burn({6.5f, 2.0f, 5.5f}, 12, 0));
    ASSERT_TRUE(sim.stamp_spill({8.5f, 2.0f, 5.5f}, 13));

    Luminumbra::Client::TraceEvents events;
    events.bind_simulated(&sim);
    EXPECT_EQ(events.mirror.simulated_source(), &sim);

    // Local render-only observe is a no-op while bound to a simulated field.
    entt::registry registry;
    events.observe(registry, 14, Vec3{20.5f, 2.0f, 20.5f});
    events.observe(registry, 15, Vec3{21.5f, 2.0f, 20.5f});
    events.mirror.publish(15);

    EXPECT_EQ(events.mirror.sample({4.5f, 2.0f, 5.5f}), 2u);
    EXPECT_EQ(events.mirror.sample({6.5f, 2.0f, 5.5f}), TraceFieldRenderMirror::scorch);
    EXPECT_EQ(events.mirror.sample({8.5f, 2.0f, 5.5f}), TraceFieldRenderMirror::spill);
    EXPECT_EQ(events.mirror.sample({21.5f, 2.0f, 20.5f}), 0u);
    EXPECT_FLOAT_EQ(events.mirror.grass_scale({6.5f, 2.0f, 5.5f}), 0.0f);

    // Simulated burn expiration clears the mirror cell cleanly on publish.
    const std::uint64_t expiry = 12 + SimulatedTraceField::kDefaultRegrowthTicks;
    ASSERT_EQ(sim.advance(expiry), 1u);
    events.mirror.publish(expiry);
    EXPECT_EQ(events.mirror.sample({6.5f, 2.0f, 5.5f}), 0u);
    EXPECT_EQ(events.mirror.sample({4.5f, 2.0f, 5.5f}), 2u);

    // Unbinding restores render-only fallback and clears simulated cells cleanly.
    events.bind_simulated(nullptr);
    EXPECT_EQ(events.mirror.simulated_source(), nullptr);
    events.mirror.publish(expiry + 1);
    EXPECT_EQ(events.mirror.sample({4.5f, 2.0f, 5.5f}), 0u);
    EXPECT_EQ(events.mirror.sample({8.5f, 2.0f, 5.5f}), 0u);

    events.mirror.step({30.5f, 2.0f, 30.5f});
    events.mirror.publish(expiry + 2);
    EXPECT_EQ(events.mirror.sample({30.5f, 2.0f, 30.5f}), 1u);
}

TEST(SimulatedTraceFieldTest, OldRoadsStayUnderSharedTracks) {
    SimulatedTraceField sim;
    Luminumbra::Client::TraceEvents events;
    const auto roads = nlohmann::json::parse(R"({"old_roads":[[4.5,2,5.5],[9.5,2,5.5]]})");
    events.seed(roads);
    events.bind_simulated(&sim);
    std::uint64_t tick = 0;
    const auto expect = [&](unsigned first, unsigned second) {
        events.mirror.publish(++tick);
        EXPECT_EQ(events.mirror.sample({4.5f, 2.0f, 5.5f}), first);
        EXPECT_EQ(events.mirror.sample({9.5f, 2.0f, 5.5f}), second);
    };
    expect(4, 4);
    // Steps on a road leave it a road; blood shows on it and fades to the road again.
    ASSERT_TRUE(sim.stamp_step({4.5f, 2.0f, 5.5f}, {1.0f, 0.0f, 0.0f}, 1));
    ASSERT_TRUE(sim.stamp_spill({9.5f, 2.0f, 5.5f}, 1));
    expect(4, 4 | TraceFieldRenderMirror::spill);
    tick = SimulatedTraceField::kDefaultTrackMaxAgeTicks + SimulatedTraceField::kFadeStepTicks;
    (void)sim.advance(tick);
    ASSERT_TRUE(sim.empty());
    expect(4, 4);

    // A track far away shares the pixel of the first road, and gives it back.
    ASSERT_TRUE(sim.stamp_step({516.5f, 2.0f, 5.5f}, {1.0f, 0.0f, 0.0f}, tick));
    expect(0, 4);
    EXPECT_EQ(events.mirror.sample({516.5f, 2.0f, 5.5f}), 1u);
    ASSERT_TRUE(sim.erase_cell({516, 5}));
    expect(4, 4);
    // A reload replaces the whole field.
    ASSERT_TRUE(sim.stamp_step({20.5f, 2.0f, 5.5f}, {1.0f, 0.0f, 0.0f}, tick));
    events.mirror.publish(++tick);
    sim.clear();
    expect(4, 4);
    EXPECT_EQ(events.mirror.sample({20.5f, 2.0f, 5.5f}), 0u);
    events.bind_simulated(nullptr);
    expect(4, 4);

    // World entry may bind first.
    Luminumbra::Client::TraceEvents late;
    late.bind_simulated(&sim);
    late.mirror.publish(1);
    late.seed(roads);
    late.mirror.publish(2);
    EXPECT_EQ(late.mirror.sample({4.5f, 2.0f, 5.5f}), 4u);
    EXPECT_TRUE(sim.empty()) << "roads stay out of the simulation";
}

// Tracks as a played session leaves them: many cells, worn at different times.
TEST(SimulatedTraceFieldTest, SharedTracksReloadWithTheirCellsAgesAndOrder) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    GameSession session;
    ConfigureSession(session, root, jobs, false);
    ASSERT_TRUE(session.CreateWorld("Shared tracks", "4242", "default"));
    session.SetSimulatedTracesEnabled(true);
    auto& field = session.GetTraceField();
    // From the newest to the oldest, so the order of the cells is not the order of their ages.
    for (std::uint64_t i = 0; i < 40; ++i) {
        const float x = static_cast<float>(i % 8) - 3.5f, z = static_cast<float>(i / 8) - 1.5f;
        const auto actor = i % 3 == 0 ? TraceActorKind::Creature : TraceActorKind::Player;
        ASSERT_TRUE(field.stamp_step({x, 2.0f, z}, {0.6f, 0.0f, 0.8f}, 4'000 - 100 * i, actor));
    }
    ASSERT_TRUE(field.stamp_burn({30.5f, 2.0f, 0.5f}, 500, 70));
    ASSERT_TRUE(field.seed_road({31.5f, 2.0f, 0.5f}, 3));

    const fs::path save = root.path() / "shared-tracks";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    GameSession reloaded;
    ConfigureSession(reloaded, root, jobs, false);
    ASSERT_TRUE(reloaded.CreateWorld("Shared tracks reload", "4242", "default"));
    ASSERT_TRUE(reloaded.LoadWorldStateFrom(save)) << reloaded.GetWorldOpenError();
    auto& loaded = reloaded.GetTraceField();

    ASSERT_EQ(loaded.cell_count(), 42u);
    auto want = field.cells().begin();
    for (const auto& [key, cell] : loaded.cells()) {
        EXPECT_EQ(key, want->first);
        EXPECT_EQ(cell.last_stamp_tick, want->second.last_stamp_tick);
        EXPECT_EQ(cell.burn_expiry_tick, want->second.burn_expiry_tick);
        EXPECT_TRUE(cell.same_state(want->second));
        ++want;
    }
    EXPECT_EQ(loaded.query_tracks_in_radius({0.5f, 2.0f, 0.5f}, 16, 5'000),
              field.query_tracks_in_radius({0.5f, 2.0f, 0.5f}, 16, 5'000));
    EXPECT_EQ(CompositeHash(reloaded), CompositeHash(session));

    // The copy keeps fading in step with the original.
    for (std::uint64_t tick = 500; tick <= 23'000; tick += 50) {
        EXPECT_EQ(loaded.advance(tick), field.advance(tick));
        ASSERT_TRUE(loaded.equivalent_state(field)) << tick;
    }
    EXPECT_EQ(loaded.cell_count(), 1u) << "only the road is left";
}

TEST(SimulatedTraceFieldTest, AFullFieldReloadsAndForgetsTheSameTracks) {
    SimulatedTraceField field;
    const auto at = [](std::size_t i) {
        return Vec3{static_cast<float>(i % 256) + 0.5f, 2.0f, static_cast<float>(i / 256) + 0.5f};
    };
    constexpr std::uint64_t kFull = SimulatedTraceField::kMaxCells;
    for (std::uint64_t i = 0; i < kFull; ++i)
        ASSERT_TRUE(field.stamp_step(at(i), {1.0f, 0.0f, 0.0f}, kFull - i));
    const auto bytes = P::SerializeTraceField(field);
    SimulatedTraceField loaded;
    std::string error;
    ASSERT_TRUE(P::DecodeTraceField(bytes, loaded, error)) << error;
    ASSERT_EQ(loaded.cell_count(), kFull);
    for (auto* each : {&field, &loaded})
        ASSERT_TRUE(each->stamp_step(at(kFull), {1.0f, 0.0f, 0.0f}, kFull + 1));
    EXPECT_LT(loaded.cell_count(), kFull);
    EXPECT_TRUE(loaded.equivalent_state(field));

    // One cell too many, with a valid length and checksum: 34 bytes per cell after 10 of header.
    std::string over = bytes;
    std::string extra = bytes.substr(bytes.size() - 8 - 34, 34);
    extra[0] = 0; // x 255 becomes 256, which keeps the keys sorted
    extra[1] = 1;
    over.insert(over.size() - 8, extra);
    for (unsigned i = 0; i < 4; ++i)
        over[6 + i] = static_cast<char>(((kFull + 1) >> (8u * i)) & 0xffu);
    over = RecomputeTraceChecksum(over);
    const auto before = P::SerializeTraceField(loaded);
    EXPECT_FALSE(P::DecodeTraceField(over, loaded, error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(P::SerializeTraceField(loaded), before) << "a refused file changes nothing";
}

// Damage in the middle of the file, and a file cut short, both keep the world shut.
TEST(SimulatedTraceFieldTest, ASessionRefusesDamagedAndOverfullTracks) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    GameSession session;
    ConfigureSession(session, root, jobs, false);
    ASSERT_TRUE(session.CreateWorld("Damaged tracks", "4242", "default"));
    ASSERT_TRUE(session.RecordTraceStep({5.5f, 2.0f, 6.5f}, {1.0f, 0.0f, 0.0f}));
    ASSERT_TRUE(session.RecordTraceStep({6.5f, 2.0f, 6.5f}, {1.0f, 0.0f, 0.0f}));
    const fs::path save = root.path() / "good";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    const std::string good = ReadClockTestFile(save / P::kTraceFieldStatePath);
    ASSERT_GT(good.size(), 60u);
    const auto hash = CompositeHash(session);

    std::string flipped = good;
    flipped[30] = static_cast<char>(flipped[30] ^ 0x10);
    std::string overfull = good;
    overfull[8] = 2; // the count says 131,074 cells
    const std::array<std::pair<const char*, std::string>, 3> bad{
        {{"flipped", flipped},
         {"short", good.substr(0, good.size() / 2)},
         {"overfull", RecomputeTraceChecksum(overfull)}}};
    for (const auto& [name, bytes] : bad) {
        SCOPED_TRACE(name);
        const fs::path copy = root.path() / name;
        fs::copy(save, copy, fs::copy_options::recursive);
        {
            std::ofstream out(copy / P::kTraceFieldStatePath, std::ios::binary | std::ios::trunc);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            ASSERT_TRUE(out.good());
        }
        EXPECT_FALSE(P::WorldSaveService::validate_save(copy));
        EXPECT_FALSE(session.LoadWorldStateFrom(copy));
        EXPECT_EQ(CompositeHash(session), hash);
    }
}

TEST(SimulatedTraceFieldTest, SessionObserverRecordsMoversFiresAndCaughtCreatures) {
    using namespace Luminumbra::Components;
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);

    GameSession session;
    ConfigureSession(session, root, jobs, false);
    ASSERT_TRUE(session.CreateWorld("Observer traces", "9001", "default"));
    session.SetSimulatedTracesEnabled(true);

    auto& registry = session.GetRegistry();
    const auto fuel = registry.create();
    registry.emplace<TransformComponent>(fuel).position = {2.5f, 1.0f, 2.5f};
    auto& combustible = registry.emplace<CombustibleComponent>(fuel);
    combustible.set_state(BurnState::Burning);
    combustible.burn_ticks_remaining = 50;

    const auto prey = registry.create();
    registry.emplace<TransformComponent>(prey).position = {3.5f, 1.0f, 2.5f};
    registry.emplace<CreatureComponent>(prey).eaten = true;

    const std::array<std::pair<std::uint64_t, Vec3>, 1> step0{{{1u, Vec3{0.5f, 1.0f, 0.5f}}}};
    const std::array<std::pair<std::uint64_t, Vec3>, 1> step1{{{1u, Vec3{1.5f, 1.0f, 0.5f}}}};
    session.ObserveSimulatedTraces(step0);
    session.ObserveSimulatedTraces(step1);

    const auto& field = session.GetTraceField();
    const auto step_track = field.query_track({1.5f, 1.0f, 0.5f}, session.GetSimulationTickCount());
    ASSERT_TRUE(step_track.has_value());
    if (!step_track) {
        return;
    }
    EXPECT_EQ(step_track->path_wear(), 1u);
    EXPECT_EQ(step_track->dir_x_milli, 1000);
    EXPECT_EQ(step_track->dir_z_milli, 0);

    const auto burn_track = field.query_track({2.5f, 1.0f, 2.5f}, session.GetSimulationTickCount());
    ASSERT_TRUE(burn_track.has_value());
    if (!burn_track) {
        return;
    }
    EXPECT_TRUE(burn_track->has_scorch());
    EXPECT_EQ(burn_track->burn_expiry_tick,
              session.GetSimulationTickCount() + 50u + SimulatedTraceField::kDefaultRegrowthTicks);

    const auto spill_track =
        field.query_track({3.5f, 1.0f, 2.5f}, session.GetSimulationTickCount());
    ASSERT_TRUE(spill_track.has_value());
    if (!spill_track) {
        return;
    }
    EXPECT_TRUE(spill_track->has_spill());
    EXPECT_EQ(spill_track->actor, TraceActorKind::Blood);
}

TEST(SimulatedTraceFieldTest, StandaloneMemberIoRefusesNonRegularAndInvalidPayloads) {
    const HeadlessRoot root;
    const fs::path save_dir = root.path() / "io-guards";

    // Refuses writing corrupt non-empty bytes.
    std::string error;
    EXPECT_FALSE(P::WriteTraceFieldMember(save_dir, "BAD!", error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(fs::exists(save_dir / P::kTraceFieldStatePath));

    // Refuses reading a non-regular entry (directory at the member path).
    const fs::path member_path = save_dir / P::kTraceFieldStatePath;
    fs::create_directories(member_path);
    std::string loaded = "untouched";
    EXPECT_FALSE(P::ReadTraceFieldMember(save_dir, loaded, error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(loaded, "untouched");
}

TEST(SimulatedTraceFieldTest, TracksFadeOnTimeAndRoadsStay) {
    SimulatedTraceField field;
    ASSERT_TRUE(field.seed_road({0.5f, 2.0f, 0.5f}, 0));
    ASSERT_TRUE(field.stamp_step({0.5f, 2.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 0));
    ASSERT_TRUE(field.stamp_step({5.5f, 2.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 0));
    ASSERT_TRUE(field.stamp_spill({6.5f, 2.0f, 0.5f}, 0));
    constexpr auto kGone = SimulatedTraceField::kDefaultTrackMaxAgeTicks;
    EXPECT_EQ(field.advance(kGone - 1), 0u);
    EXPECT_EQ(field.cell_count(), 3u);
    (void)field.advance(kGone);
    ASSERT_EQ(field.cell_count(), 1u);
    EXPECT_EQ(field.cells().begin()->second.actor, TraceActorKind::Road);
}

// A copy that joins late or was reloaded holds the same cells but not the same past.
TEST(SimulatedTraceFieldTest, FadingDependsOnTheCellsAndNotOnTheirHistory) {
    SimulatedTraceField lived;
    for (std::uint64_t tick = 0; tick < 2'000; tick += 100) {
        const float x = static_cast<float>(tick / 100) + 0.5f;
        ASSERT_TRUE(lived.stamp_step({x, 2.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, tick));
        lived.advance(tick);
    }
    SimulatedTraceField joined;
    for (const auto& [key, cell] : lived.cells())
        ASSERT_TRUE(joined.upsert_cell(key, cell));
    ASSERT_TRUE(joined.equivalent_state(lived));
    for (std::uint64_t tick = 17'000; tick <= 21'000; ++tick) {
        lived.advance(tick);
        joined.advance(tick);
        ASSERT_TRUE(joined.equivalent_state(lived)) << tick;
    }
    EXPECT_TRUE(lived.empty());
}

TEST(SimulatedTraceFieldTest, AFullFieldForgetsItsOldestTracksAndKeepsRecording) {
    SimulatedTraceField field;
    const auto at = [](std::size_t i) {
        return Vec3{static_cast<float>(i % 256) + 0.5f, 2.0f, static_cast<float>(i / 256) + 0.5f};
    };
    for (std::size_t i = 0; i < SimulatedTraceField::kMaxCells; ++i)
        ASSERT_TRUE(field.stamp_step(at(i), {1.0f, 0.0f, 0.0f}, i));
    ASSERT_EQ(field.cell_count(), SimulatedTraceField::kMaxCells);
    const std::uint64_t now = SimulatedTraceField::kMaxCells;
    ASSERT_TRUE(field.stamp_step(at(now), {1.0f, 0.0f, 0.0f}, now));
    EXPECT_LE(field.cell_count(), SimulatedTraceField::kMaxCells);
    EXPECT_TRUE(field.query_track(at(now), now).has_value());
    EXPECT_EQ(field.find_cell({0, 0}), nullptr) << "the oldest track makes room";
    EXPECT_TRUE(field.query_track(at(now - 1), now).has_value());
    EXPECT_LT(P::SerializeTraceField(field).size(), std::size_t{3} << 20U);
}

TEST(SimulatedTraceFieldTest, ReadersLearnWhatChangedSinceTheyLooked) {
    SimulatedTraceField field;
    ASSERT_TRUE(field.stamp_step({0.5f, 2.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 1));
    const auto seen = field.generation();
    auto changes = field.changes_since(seen);
    if (!changes)
        FAIL() << "the changes are gone";
    EXPECT_TRUE(changes->empty());
    ASSERT_TRUE(field.stamp_step({9.5f, 2.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 2));
    changes = field.changes_since(seen);
    if (!changes)
        FAIL() << "the changes are gone";
    ASSERT_FALSE(changes->empty());
    EXPECT_EQ(changes->back().x, 9);
    EXPECT_FALSE(field.changes_since(field.generation() + 1).has_value());
}

TEST(SimulatedTraceFieldTest, WalkingAnimalsLeaveTracksAndRestingOnesDoNot) {
    using namespace Luminumbra::Components;
    entt::registry registry;
    const auto animal = [&](const Vec3& at, float wish) {
        const auto entity = registry.create();
        registry.emplace<TransformComponent>(entity).position = at;
        registry.emplace<CreatureComponent>(entity).wish_x = wish;
        return entity;
    };
    const auto walker = animal({0.5f, 2.0f, 0.5f}, 1.0f);
    animal({20.5f, 2.0f, 0.5f}, 0.0f);
    const auto caught = animal({30.5f, 2.0f, 0.5f}, 1.0f);
    registry.get<CreatureComponent>(caught).eaten = true;

    const luminumbra::body::BodyRegistry nobody;
    SimulatedTraceField field;
    W::TraceWalkers::Record(field, nobody, registry, 10);
    ASSERT_EQ(field.cell_count(), 1u);
    const auto& cell = field.cells().begin()->second;
    EXPECT_EQ(cell.actor, TraceActorKind::Creature);
    EXPECT_EQ(cell.dir_x_milli, 1000);
    const auto generation = field.generation();
    W::TraceWalkers::Record(field, nobody, registry, 11);
    EXPECT_EQ(field.generation(), generation) << "still the same step";
    registry.get<TransformComponent>(walker).position.x = 1.5f;
    W::TraceWalkers::Record(field, nobody, registry, 12);
    EXPECT_EQ(field.cell_count(), 2u);
}

} // namespace
