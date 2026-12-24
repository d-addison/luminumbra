#include "../support/IndexedAuthoritySnapshot.h"
#include "../support/IndexedSaveFixture.h"
#include <gtest/gtest.h>

#include "../support/UniqueTempPath.h"
#include "../support/WorldgenTestData.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/LogDispatcherSink.h"

#include "luminumbra_client/app/RenderConfiguration.h"
#include "luminumbra_client/app/SessionExit.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/SavedWorldCatalog.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/replay/RegionScheduleTrace.h"
#include "luminumbra_server/modes/ModeHelpers.h"
#include "luminumbra_server/modes/Modes.h"
#include "luminumbra_server/modes/SmokeArtifact.h"
#include <stdexcept>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <spdlog/sinks/ostream_sink.h>

namespace {
namespace fs = std::filesystem;
using Luminumbra::Persistence::WorldSaveService;
using Luminumbra::world::GameSession;
constexpr Luminumbra::world::RegionKey kFaultRegion{40, -40};
constexpr std::uint64_t kFaultTick = 3;

std::string ReadHostFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream contents;
    contents << input.rdbuf();
    return contents.str();
}

void WriteHostFile(const fs::path& path, const std::string& contents) {
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << contents;
    ASSERT_TRUE(output.good());
}

void InstallHostFields(GameSession& session, std::uint64_t seed) {
    if (!session.ActiveRegionsEnabled())
        return;
    session.PinActiveRegion({0, 0}, true);
    ASSERT_TRUE(session.SaveWorld());
    Luminumbra::world::FieldPageState fields;
    ASSERT_TRUE(fields.activate_region({0, 0}, seed, 0));
    const auto directory = session.GetWorldSaveDir();
    ASSERT_TRUE(Luminumbra::Test::PublishIndexedSave(
        directory, [&] { return WorldSaveService::save_field_pages(fields, directory); }));
    ASSERT_TRUE(session.LoadWorldState());
    ASSERT_EQ(session.GetFieldPages().serialize(), fields.serialize());
}

void ExpectHostFields(const GameSession& session, const std::string& expected) {
    EXPECT_EQ(session.GetFieldPages().canonical_bytes(), expected);
}

// Use the existing GameSession seam: pressure makes a pinned distant region
// freeze, whose built-in digest provider throws on a corrupt durable region.
// Reloading a valid ledger supplies the small test policy to an already booted
// runner; no private members or synthetic fault reports are used.
void ArmHostFault(GameSession& session) {
    ASSERT_TRUE(session.ActiveRegionsEnabled());
    ASSERT_EQ(session.GetSimulationTickCount(), 0u);
    ASSERT_TRUE(session.SaveWorldState());
    Luminumbra::world::ActiveRegionLedger ledger({1, 1, 1});
    ledger.set_local_anchor(session.GetMetadata().spawnPoint);
    ASSERT_TRUE(WorldSaveService::save_active_regions(
        ledger, session.GetWorldClock(), session.GetWorldSaveDir()));
    ASSERT_TRUE(session.LoadWorldState());
    session.PinActiveRegion(kFaultRegion, true);
    ASSERT_TRUE(session.GetActiveRegionLedger().records().contains(kFaultRegion));
    session.GetSimulationEventBus().subscribe([&session](const auto& event) {
        // Consumers publish completed work for the following schedule.
        if (event.tick == kFaultTick - 2 || event.tick == kFaultTick - 1)
            session.RecordActiveRegionWork({kFaultRegion, 5, 0, 0, 0});
    });
    for (std::uint64_t tick = 1; tick <= kFaultTick + 1; ++tick)
        session.GetSimulationEventBus().publish(tick, "fault-test-work", "");
    WriteHostFile(WorldSaveService::region_file_path(
                      session.GetWorldSaveDir(), kFaultRegion.x, kFaultRegion.z),
                  "not a region file");
}

void RemoveHostFaultFile(const GameSession& session) {
    // As in the GameSession regression, remove only the injected corrupt file
    // after the provider has thrown. Recovery saves validate durable files.
    ASSERT_TRUE(fs::remove(WorldSaveService::region_file_path(
        session.GetWorldSaveDir(), kFaultRegion.x, kFaultRegion.z)));
}

std::string LiveAuthoritativeContents(GameSession& session) {
    Luminumbra::WorldStreamingState state;
    Luminumbra::TestSupport::CaptureIndexedAuthority(session, state);
    return Luminumbra::Persistence::ComputeRegionContentHash(state);
}

void DirtyHostChunk(GameSession& session) {
    for (const auto& chunk : session.GetWorldSystem()->snapshot_streamed_chunks()) {
        if (chunk && !chunk->sdf_data.empty()) {
            chunk->sdf_data.front() = 1234.5f;
            chunk->mark_sdf_loaded_or_edited();
            chunk->mark_voxel_data_dirty();
            return;
        }
    }
    // Regional boot can retain only water-owned columns whose saved terrain is
    // regenerable. Supply a CPU terrain edit so recovery still owes a real write.
    auto* world = session.GetWorldSystem();
    ASSERT_NE(world, nullptr);
    const auto coords = world->world_to_chunk_coords(session.GetMetadata().spawnPoint);
    const auto existing = world->find_streamed_chunk(coords);
    // Preserve any canonical water owner already resident at this identity.
    const auto chunk = existing ? existing : std::make_shared<Luminumbra::Chunk>(coords);
    world->GenerateChunkData(*chunk);
    ASSERT_FALSE(chunk->sdf_data.empty());
    chunk->sdf_data.front() = 1234.5f;
    chunk->mark_sdf_loaded_or_edited();
    chunk->mark_voxel_data_dirty();
    chunk->set_state(Luminumbra::ChunkState::Idle);
    if (!existing) {
        ASSERT_TRUE(world->adopt_streamed_chunk(chunk));
    }
}

struct PreparationReads;
void InstallPreparationRefusal(Luminumbra::Server::ServerWorldRunner& runner,
                               const std::shared_ptr<PreparationReads>& reads,
                               bool after_first_tick);

struct HostFaultObservation {
    bool inject_fault = true;
    bool explicit_shutdown = false;
    bool recovery_saved = false;
    std::uint64_t ticks = 0;
    std::uint64_t frames = 0;
    std::size_t availability_ticks = 0;
    fs::path save_dir;
    std::string expected_contents;
    std::string expected_fields;
    std::string fault_message;
    std::string metadata_at_shutdown;
    // Script only the mode/runner boundary; real preparation is exercised below.
    std::uint64_t refused_calls = 0;
    std::uint64_t refusals_remaining = 0;
    std::uint64_t calls = 0;
    std::uint64_t refuse_call = 0;
    std::uint64_t hash_captures = 0;
    std::uint64_t snapshots = 0;
    bool permanent_refusal = false;
    bool terminal_report = false;
    bool complete_fault_report = false;
    bool partial_report = false;
    std::shared_ptr<PreparationReads> preparation;
    // Runs after the last tick and before the shutdown save.
    std::function<void(GameSession&)> before_shutdown;
};

// GTest runs these cases sequentially within this executable. Each fixture
// owns its observation and isolated runtime root; no shared machine files change.
HostFaultObservation*& HostObservation() {
    static HostFaultObservation* observation = nullptr;
    return observation;
}
} // namespace

namespace Luminumbra::Server {
// Compile the shipping mode bodies below against this test-only adapter. Only
// setup, removal of injected corruption and observations wrap the real runner;
// Unscripted RunFixedTicks, fault reporting and Shutdown/save execute production
// code. Scripted reports isolate the shipping modes' retry and completion decisions.
class SchedulerFaultTestRunner : public ServerWorldRunner {
public:
    using ServerWorldRunner::ServerWorldRunner;

    bool Boot() {
        if (!ServerWorldRunner::Boot())
            return false;
        HostObservation()->save_dir = Session()->GetWorldSaveDir();
        if (HostObservation()->inject_fault) {
            ArmHostFault(*Session());
            if (testing::Test::HasFatalFailure())
                return false;
            DirtyHostChunk(*Session());
        }
        if (HostObservation()->preparation) {
            InstallPreparationRefusal(*this, HostObservation()->preparation, true);
        }
        return !testing::Test::HasFatalFailure();
    }

    ServerTickReport RunFixedTicks(std::uint64_t count) {
        auto& observation = *HostObservation();
        ++observation.calls;
        if (observation.permanent_refusal || observation.refusals_remaining != 0 ||
            observation.calls == observation.refuse_call) {
            ++observation.refused_calls;
            if (observation.refusals_remaining != 0) {
                --observation.refusals_remaining;
            }
            ServerTickReport refused;
            refused.region_fault = observation.terminal_report;
            if (observation.complete_fault_report) {
                refused.ticks_executed = count;
            } else if (observation.partial_report && count != 0) {
                refused.ticks_executed = count - 1;
            }
            return refused;
        }
        const auto report = ServerWorldRunner::RunFixedTicks(count);
        HostObservation()->ticks += report.ticks_executed;
        HostObservation()->frames += report.frames_executed;
        HostObservation()->availability_ticks = AvailabilityTrace().size();
        if (report.region_fault && HostObservation()->fault_message.empty()) {
            HostObservation()->fault_message = report.region_fault_message;
            EXPECT_TRUE(Session()->GetRegionSchedulerFault().has_value());
            EXPECT_EQ(Session()->GetSimulationTickCount(), kFaultTick);
            RemoveHostFaultFile(*Session());
            HostObservation()->expected_contents = LiveAuthoritativeContents(*Session());
            HostObservation()->expected_fields = Session()->GetFieldPages().canonical_bytes();
            EXPECT_FALSE(Session()->GetFieldPages().empty());
        }
        return report;
    }

    std::string ComputeWorldHash() {
        ++HostObservation()->hash_captures;
        return ServerWorldRunner::ComputeWorldHash();
    }

    void ComputeWorldHashAndSubHashes(std::string& hash,
                                      Persistence::WorldStreamingStateSubHashes& sub,
                                      ServerTickTiming* timing = nullptr) {
        ++HostObservation()->hash_captures;
        ServerWorldRunner::ComputeWorldHashAndSubHashes(hash, sub, timing);
    }

    std::size_t SaveFullSnapshot() {
        ++HostObservation()->snapshots;
        return ServerWorldRunner::SaveFullSnapshot();
    }

    ServerShutdownResult Shutdown(world::WorldStateSaveReport* requested_report = nullptr) {
        // Capture before the destructor can save: removing RunServer's explicit
        // Shutdown must fail even though the real runner also saves on destruction.
        HostObservation()->explicit_shutdown = true;
        if (HostObservation()->before_shutdown) {
            HostObservation()->before_shutdown(*Session());
        }
        world::WorldStateSaveReport report;
        const ServerShutdownResult result = ServerWorldRunner::Shutdown(&report);
        if (requested_report) {
            *requested_report = report;
        }
        HostObservation()->recovery_saved = report.saved;
        HostObservation()->metadata_at_shutdown =
            ReadHostFile(HostObservation()->save_dir / "world_info.json");
        return result;
    }
};
} // namespace Luminumbra::Server

// Headers are included above before substitution. Keep the mode control flow
// verbatim so deleting its fault branch, Finalize guard or explicit shutdown
// changes the behavior under test. Rename every included entry point: the
// unadapted Replay.cpp is also linked for the identity roundtrip regressions.
#define ServerWorldRunner SchedulerFaultTestRunner
#define RunRecord RunSchedulerFaultRecord
#define RunReplay RunSchedulerFaultReplay
#define RunMutateReplayFixture RunSchedulerFaultMutateReplayFixture
#define RunServer RunSchedulerFaultServer
#define RunSmoke RunSchedulerFaultSmoke
#define RunHeavy RunSchedulerFaultHeavy
#include "../../src/luminumbra_server/modes/Heavy.cpp"
#include "../../src/luminumbra_server/modes/Replay.cpp"
#include "../../src/luminumbra_server/modes/Server.cpp"
#include "../../src/luminumbra_server/modes/Smoke.cpp"
#undef RunHeavy
#undef RunSmoke
#undef RunServer
#undef RunMutateReplayFixture
#undef RunReplay
#undef RunRecord
#undef ServerWorldRunner
// The existing target links Replay.cpp directly; compile smoke's production
// artifact writer here so the included shipping mode has its normal verdict.
#include "../../src/luminumbra_server/modes/SmokeArtifact.cpp"

namespace {
class HostSchedulerFault : public testing::Test {
protected:
    fs::path root;
    HostFaultObservation observation;
    std::ostringstream log_output;
    std::shared_ptr<spdlog::sinks::ostream_sink_mt> log_sink;

    void SetUp() override {
        root = Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_host_fault_");
        fs::create_directories(root / "worlds/atlas/presets");
        fs::copy_file(fs::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/default.json",
                      root / "worlds/atlas/presets/default.json");
        Luminumbra::TestSupport::CopyWorldgenTestData(LUMINUMBRA_SOURCE_ROOT, root);
        WriteHostFile(root / "data/common/systems.json",
                      R"({"sim":{"active_regions":{"enabled":true}}})");
        log_sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(log_output);
        log_sink->set_pattern("%v");
        Log::GetDispatcherSink()->Attach(log_sink);
        HostObservation() = &observation;
    }

    void TearDown() override {
        WorldSaveService::set_interrupt_before_region_replace_for_testing(false);
        HostObservation() = nullptr;
        Log::GetDispatcherSink()->Detach(log_sink);
        std::error_code error;
        if (!root.empty())
            fs::remove_all(root, error);
    }

    ServerCliOptions Options() const {
        ServerCliOptions options;
        options.root = root.generic_string() + "/";
        options.seed = "1337";
        options.ticks = kFaultTick + 5;
        options.surface_radius = 1;
        options.collision_radius = 1;
        options.test_streaming_radius_cap = 1;
        options.availability_trace = true;
        options.record_path = (root / "recording.lrec").string();
        return options;
    }

    void ExpectRecoveryWorld(const fs::path& directory,
                             const std::string& expected_contents,
                             const std::string& expected_fields) {
        ASSERT_TRUE(WorldSaveService::validate_save(directory));
        Luminumbra::WorldStreamingState saved;
        std::vector<std::string> errors;
        ASSERT_TRUE(WorldSaveService{}.load_world(saved, directory, errors));
        EXPECT_FALSE(saved.empty());
        EXPECT_EQ(Luminumbra::Persistence::ComputeRegionContentHash(saved), expected_contents);
        Luminumbra::world::WorldClock saved_clock;
        bool requires_regions = false;
        ASSERT_TRUE(WorldSaveService::read_clock_metadata(
            directory, saved_clock, requires_regions, &errors));
        EXPECT_TRUE(requires_regions);
        EXPECT_EQ(saved_clock.tick(), kFaultTick);
        Luminumbra::world::ActiveRegionLedger saved_ledger;
        ASSERT_TRUE(
            WorldSaveService::load_active_regions(saved_ledger, directory, &errors, saved_clock));
        EXPECT_EQ(saved_ledger.header_tick(), kFaultTick);
        EXPECT_EQ(saved_ledger.records().at(kFaultRegion).last_save, kFaultTick);
        Luminumbra::world::FieldPageState saved_fields;
        ASSERT_TRUE(WorldSaveService::load_field_pages(saved_fields, directory, &errors));
        // Recovery persists authority committed before the fault, including ambient pages.
        EXPECT_FALSE(saved_fields.empty());
        EXPECT_EQ(saved_fields.canonical_bytes(), expected_fields);
    }
};

struct PreparationReads {
    std::uint64_t refusals = 0;
    std::uint64_t calls = 0;
};

// A distant registered body needs committed terrain without streaming that
// column into the render set. An incomplete heightmap refuses preparation but
// remains a readable, correctly identified record, so it cannot latch a fault.
void InstallPreparationRefusal(Luminumbra::Server::ServerWorldRunner& runner,
                               const std::shared_ptr<PreparationReads>& reads,
                               bool after_first_tick) {
    auto* session = runner.Session();
    auto* world = session->GetWorldSystem();
    auto* physics = session->GetPhysicsSystem();
    world->set_durable_residency(true);
    constexpr int kColumn = 10000;
    constexpr float kCentre = static_cast<float>(kColumn * Luminumbra::CHUNK_SIZE_X + 8);
    const float height = world->GetTerrainHeightAt(kCentre, kCentre);
    const Luminumbra::IVec3 coords(
        kColumn, static_cast<int>(std::floor(height / Luminumbra::CHUNK_SIZE_Y)), kColumn);
    ASSERT_FALSE(
        physics->create_dynamic_sphere({kCentre, height + 4, kCentre}, {}, 0.2f).IsInvalid());
    const auto arm = [world, physics, reads, coords, height] {
        physics->clear_simulation_collisions();
        world->set_durable_residency(true);
        world->remember_durable_chunks({coords});
        world->set_durable_chunk_loader(
            [reads, height](const Luminumbra::IVec3& requested) {
                ++reads->calls;
                const bool refused = reads->refusals != 0;
                if (refused) {
                    --reads->refusals;
                }
                auto chunk = std::make_shared<Luminumbra::Chunk>(requested);
                chunk->set_state(Luminumbra::ChunkState::Meshing);
                // One bounded collision column: either partial or the full 17x17 lattice.
                constexpr std::size_t kSamples =
                    (Luminumbra::CHUNK_SIZE_X + 1) * (Luminumbra::CHUNK_SIZE_Z + 1);
                chunk->heightmap_data.assign(refused ? 1u : kSamples, height);
                chunk->mark_sdf_loaded_or_edited();
                return chunk;
            },
            nullptr);
    };
    if (after_first_tick) {
        session->GetSimulationEventBus().subscribe([arm](const auto& event) {
            if (event.tick == 1) {
                arm();
            }
        });
        session->GetSimulationEventBus().publish(1, "preparation-retry", "");
    } else {
        arm();
    }
}

// The armed durable chunk has no region file, so a regional chunk-slot capture
// would latch a scheduler fault. Observe resident state and runtime sub-hashes only.
std::string ResidentStateHash(Luminumbra::Server::ServerWorldRunner& runner) {
    // Compare the complete admitted work, including batches due after the last tick.
    // Hash capture only observes; the host's streaming barrier publishes explicitly.
    runner.Session()->GetWorldSystem()->wait_for_streaming_jobs();
    const auto result = runner.Session()->CaptureAuthorityHashes(
        {}, Luminumbra::Persistence::AuthorityCaptureParts::StreamedAndSubHashes);
    EXPECT_EQ(result.status, Luminumbra::Persistence::AuthorityCaptureStatus::Ready);
    if (!result.capture) {
        return {};
    }
    const auto& sub = result.capture->sub;
    return result.capture->streamed + "|" + sub.terrain + "|" + sub.mesh + "|" + sub.water + "|" +
           sub.wind + "|" + sub.weather + "|" + sub.aether + "|" + sub.aether_state;
}

TEST_F(HostSchedulerFault, BatchPreparationRetryPreservesCompleteRunAndTraceIndices) {
    for (const bool after_first_tick : {false, true}) {
        std::string expected_hash;
        std::vector<std::pair<std::uint64_t, std::string>> expected_trace;
        for (const std::uint64_t refusals : {0u, 1u}) {
            auto options = Options();
            options.ticks = 2;
            options.water_smoke = true;
            options.moving = true;
            auto reads = std::make_shared<PreparationReads>();
            reads->refusals = refusals;
            Luminumbra::Server::ServerWorldRunner runner(RunnerConfigFrom(options));
            ASSERT_TRUE(runner.Boot());
            ASSERT_NO_FATAL_FAILURE(InstallPreparationRefusal(runner, reads, after_first_tick));
            const auto report = runner.RunFixedTicks(options.ticks);
            ASSERT_FALSE(report.region_fault);
            ASSERT_EQ(report.ticks_executed, options.ticks);
            EXPECT_EQ(report.frames_executed, options.ticks);
            EXPECT_EQ(reads->calls, refusals + 1);
            EXPECT_EQ(runner.Session()->GetSimulationTickCount(), options.ticks);
            ASSERT_EQ(runner.AvailabilityTrace().size(), options.ticks);
            EXPECT_EQ(runner.AvailabilityTrace().front().first, 1u);
            EXPECT_EQ(runner.AvailabilityTrace().back().first, options.ticks);
            if (refusals == 0) {
                expected_hash = ResidentStateHash(runner);
                EXPECT_FALSE(expected_hash.empty());
                expected_trace = runner.AvailabilityTrace();
            } else {
                EXPECT_EQ(ResidentStateHash(runner), expected_hash);
                EXPECT_EQ(runner.AvailabilityTrace(), expected_trace);
            }
        }
    }
}

TEST_F(HostSchedulerFault, PermanentPreparationRefusalIsBoundedAndLeavesTheTickPending) {
    for (const bool after_first_tick : {false, true}) {
        auto options = Options();
        options.ticks = 2;
        auto reads = std::make_shared<PreparationReads>();
        reads->refusals = std::numeric_limits<std::uint64_t>::max();
        Luminumbra::Server::ServerWorldRunner runner(RunnerConfigFrom(options));
        ASSERT_TRUE(runner.Boot());
        ASSERT_NO_FATAL_FAILURE(InstallPreparationRefusal(runner, reads, after_first_tick));
        EXPECT_EQ(runner.RunFixedTicks(0).ticks_executed, 0u);
        EXPECT_EQ(reads->calls, 0u);
        const auto before = ResidentStateHash(runner);
        EXPECT_FALSE(before.empty());
        const auto refused = runner.RunFixedTicks(options.ticks);
        const std::uint64_t advanced = after_first_tick ? 1u : 0u;
        EXPECT_FALSE(refused.region_fault);
        EXPECT_EQ(refused.ticks_executed, advanced);
        EXPECT_EQ(refused.frames_executed, advanced);
        EXPECT_EQ(reads->calls, options.ticks + 1);
        EXPECT_EQ(runner.Session()->GetSimulationTickCount(), advanced);
        EXPECT_EQ(runner.AvailabilityTrace().size(), advanced);
        if (!after_first_tick) {
            EXPECT_EQ(ResidentStateHash(runner), before);
        }
        reads->refusals = 0;
        const auto resumed = runner.RunFixedTicks(options.ticks - advanced);
        EXPECT_FALSE(resumed.region_fault);
        EXPECT_EQ(resumed.ticks_executed, options.ticks - advanced);
    }
}

TEST_F(HostSchedulerFault, PreparationReadFaultIsTerminalBeforeAnyTickIsConsumed) {
    Luminumbra::Server::ServerWorldRunner runner(RunnerConfigFrom(Options()));
    ASSERT_TRUE(runner.Boot());
    auto* session = runner.Session();
    auto* world = session->GetWorldSystem();
    constexpr int kColumn = 10000;
    constexpr float kCentre = static_cast<float>(kColumn * Luminumbra::CHUNK_SIZE_X + 8);
    const float height = world->GetTerrainHeightAt(kCentre, kCentre);
    const Luminumbra::IVec3 coords(
        kColumn, static_cast<int>(std::floor(height / Luminumbra::CHUNK_SIZE_Y)), kColumn);
    ASSERT_TRUE(world->durable_residency());
    ASSERT_FALSE(session->GetPhysicsSystem()
                     ->create_dynamic_sphere({kCentre, height + 4, kCentre}, {}, 0.2f)
                     .IsInvalid());
    // Retain GameSession's real loader and fault callback; the missing committed
    // record must latch its terminal fault during collider preparation itself.
    world->remember_durable_chunks({coords});
    const auto faulted = runner.RunFixedTicks(2);
    ASSERT_TRUE(faulted.region_fault);
    ASSERT_TRUE(session->GetRegionSchedulerFault().has_value());
    EXPECT_FALSE(faulted.region_fault_message.empty());
    EXPECT_EQ(faulted.ticks_executed, 0u);
    EXPECT_EQ(faulted.frames_executed, 0u);
    EXPECT_EQ(session->GetSimulationTickCount(), 0u);
    const auto latched = runner.RunFixedTicks(2);
    EXPECT_TRUE(latched.region_fault);
    EXPECT_EQ(latched.region_fault_message, faulted.region_fault_message);
    EXPECT_EQ(latched.ticks_executed, 0u);
}

TEST_F(HostSchedulerFault, ModulesStopOnceWhileTheirWorldExistsWhenAHostCloses) {
    struct Hooks {
        int starts = 0;
        int stops = 0;
        bool world_at_stop = false;
    };
    const auto attach = [](GameSession& session, Hooks& hooks) {
        Luminumbra::world::SessionModule module;
        module.state = &hooks;
        module.start = [](void* state, GameSession&, Luminumbra::ModuleRegistry&) noexcept {
            ++static_cast<Hooks*>(state)->starts;
            return true;
        };
        module.stop = [](void* state, GameSession& closing) noexcept {
            auto& self = *static_cast<Hooks*>(state);
            ++self.stops;
            self.world_at_stop = closing.GetWorldSystem() != nullptr;
        };
        ASSERT_EQ(session.RegisterModule("game", std::move(module)),
                  Luminumbra::world::SessionModuleResult::Ok);
    };
    observation.inject_fault = false;
    Hooks server;
    {
        Luminumbra::Server::ServerWorldRunner runner(RunnerConfigFrom(Options()));
        ASSERT_TRUE(runner.Boot());
        ASSERT_NO_FATAL_FAILURE(attach(*runner.Session(), server));
        EXPECT_EQ(runner.RunFixedTicks(2).ticks_executed, 2u);
        EXPECT_EQ(server.stops, 0);
        runner.Shutdown();
        EXPECT_EQ(server.stops, 1);
    }
    EXPECT_EQ(server.starts, 1);
    EXPECT_EQ(server.stops, 1) << "destroying the runner must not stop the module again";
    EXPECT_TRUE(server.world_at_stop);
    Hooks dropped;
    {
        // A host that leaves without a shutdown call must not leave callbacks either.
        Luminumbra::Server::ServerWorldRunner runner(RunnerConfigFrom(Options()));
        ASSERT_TRUE(runner.Boot());
        ASSERT_NO_FATAL_FAILURE(attach(*runner.Session(), dropped));
    }
    EXPECT_EQ(dropped.stops, 1);
    EXPECT_TRUE(dropped.world_at_stop);
}

TEST_F(HostSchedulerFault, ServerRetriesPreparationAfterPartialProgressBeforeCompleteExit) {
    observation.inject_fault = false;
    observation.preparation = std::make_shared<PreparationReads>();
    observation.preparation->refusals = 1;
    auto server_options = Options();
    server_options.ticks = 2;
    EXPECT_EQ(RunSchedulerFaultServer(server_options), 0);
    EXPECT_EQ(observation.calls, 1u);
    EXPECT_EQ(observation.ticks, server_options.ticks);
    EXPECT_EQ(observation.frames, server_options.ticks);
    EXPECT_EQ(observation.availability_ticks, server_options.ticks);
    EXPECT_EQ(observation.preparation->calls, 2u);
    EXPECT_TRUE(observation.explicit_shutdown);
}

TEST_F(HostSchedulerFault, RecordRetriesWithoutDuplicatingUnconsumedInputs) {
    observation.inject_fault = false;
    observation.refusals_remaining = 1;
    auto record_options = Options();
    record_options.ticks = 1;
    ASSERT_EQ(RunSchedulerFaultRecord(record_options), 0);
    EXPECT_EQ(observation.refused_calls, 1u);
    EXPECT_EQ(observation.ticks, 1u);
    const auto recording = Luminumbra::Replay::ReadReplay(record_options.record_path);
    ASSERT_TRUE(recording.has_value());
    if (!recording.has_value()) {
        return;
    }
    ASSERT_EQ(recording->inputs.size(), 1u);
    EXPECT_EQ(recording->inputs.front().tick, 1u);
    EXPECT_EQ(recording->tick_count, 1u);
    Luminumbra::Replay::RegionScheduleTrace trace;
    std::string error;
    ASSERT_TRUE(
        Luminumbra::Replay::ReadRegionScheduleTrace(record_options.record_path, 1, trace, error));
    ASSERT_EQ(trace.size(), 1u);
    EXPECT_EQ(trace.front().first, 1u);
}

TEST_F(HostSchedulerFault, PermanentRecordRefusalPreservesThePublishedPair) {
    observation.inject_fault = false;
    observation.permanent_refusal = true;
    auto record_options = Options();
    record_options.ticks = 1;
    WriteHostFile(record_options.record_path, "previous replay");
    WriteHostFile(record_options.record_path + ".regions.json", "previous trace");
    EXPECT_EQ(RunSchedulerFaultRecord(record_options), 1);
    EXPECT_EQ(observation.calls, record_options.ticks + 1);
    EXPECT_EQ(observation.ticks, 0u);
    EXPECT_EQ(ReadHostFile(record_options.record_path), "previous replay");
    EXPECT_EQ(ReadHostFile(record_options.record_path + ".regions.json"), "previous trace");
}

TEST_F(HostSchedulerFault, ReplayRetriesTheSameInputAndStopsOnExhaustionOrFault) {
    observation.inject_fault = false;
    auto replay_options = Options();
    replay_options.ticks = 1;
    ASSERT_EQ(RunSchedulerFaultRecord(replay_options), 0);
    replay_options.replay_path = replay_options.record_path;
    for (const int outcome : {0, 1, 2}) {
        observation = {};
        observation.inject_fault = false;
        observation.refusals_remaining = 1;
        observation.permanent_refusal = outcome == 1;
        observation.terminal_report = outcome == 2;
        EXPECT_EQ(RunSchedulerFaultReplay(replay_options), outcome == 0 ? 0 : 1);
        EXPECT_EQ(observation.calls, outcome == 2 ? 1u : 2u);
        EXPECT_EQ(observation.ticks, outcome == 0 ? 1u : 0u);
    }
}

TEST_F(HostSchedulerFault, SmokeNeverCapturesAnIncompleteOrFaultedRun) {
    for (const int outcome : {0, 1, 2}) {
        observation = {};
        observation.inject_fault = false;
        observation.permanent_refusal = true;
        observation.terminal_report = outcome == 2;
        observation.complete_fault_report = outcome == 2;
        observation.partial_report = outcome == 1;
        auto options = Options();
        options.ticks = 2;
        const auto result = RunSmokeOnce(options, "refused");
        EXPECT_FALSE(result.ok);
        EXPECT_TRUE(result.world_hash.empty());
        EXPECT_EQ(observation.hash_captures, 0u);
        EXPECT_TRUE(observation.explicit_shutdown);
        EXPECT_FALSE(fs::exists(observation.save_dir));
    }
}

TEST_F(HostSchedulerFault, HeavyNeverSnapshotsOrComparesAnIncompleteOrFaultedRun) {
    for (const std::uint64_t refused_call : {1u, 2u, 3u}) {
        for (const int outcome : {0, 1, 2}) {
            observation = {};
            observation.inject_fault = false;
            observation.refuse_call = refused_call;
            observation.terminal_report = outcome == 2;
            observation.complete_fault_report = outcome == 2;
            observation.partial_report = outcome == 1;
            auto options = Options();
            options.ticks = 2;
            options.heavy_resim = 2;
            EXPECT_EQ(RunSchedulerFaultHeavy(options), 1);
            EXPECT_EQ(observation.calls, refused_call);
            EXPECT_EQ(observation.snapshots, refused_call == 1 ? 0u : 1u);
            EXPECT_EQ(observation.hash_captures, refused_call == 1 ? 0u : 2u);
        }
    }
}

TEST_F(HostSchedulerFault, SmokeComparesOnlyTwoCompleteRuns) {
    for (const std::uint64_t refused_call : {1u, 2u}) {
        observation = {};
        observation.inject_fault = false;
        observation.refuse_call = refused_call;
        auto options = Options();
        // Seed both smoke seam endpoints so the first complete run reaches
        // the separately injected second refusal.
        options.ticks = 18;
        options.artifact_path = (root / "smoke.json").string();
        WriteHostFile(options.artifact_path, "previous complete artifact");
        EXPECT_EQ(RunSchedulerFaultSmoke(options), 1);
        EXPECT_EQ(observation.calls, refused_call);
        EXPECT_EQ(ReadHostFile(options.artifact_path), "previous complete artifact");
    }
}

TEST_F(HostSchedulerFault, ServerSavesTheFaultedWorldBeforeReturningExitThree) {
    const auto options = Options();
    EXPECT_EQ(RunSchedulerFaultServer(options), 3);
    EXPECT_EQ(observation.ticks, kFaultTick);
    EXPECT_EQ(observation.frames, kFaultTick);
    // No streaming/trace publication after the faulting tick, including when a
    // later loop iteration would catch the already latched fault.
    EXPECT_EQ(observation.availability_ticks, kFaultTick - 1);
    ASSERT_FALSE(observation.fault_message.empty());
    ASSERT_TRUE(observation.explicit_shutdown);
    ASSERT_TRUE(observation.recovery_saved);
    const auto metadata = nlohmann::json::parse(observation.metadata_at_shutdown);
    EXPECT_EQ(metadata.at("simulationTick"), kFaultTick);
    EXPECT_EQ(metadata.at("seed"), "1337");
    EXPECT_EQ(metadata.at("name"), "Headless Server World");
    ASSERT_NO_FATAL_FAILURE(ExpectRecoveryWorld(
        observation.save_dir, observation.expected_contents, observation.expected_fields));
}

TEST_F(HostSchedulerFault, ServerReportsAFailedShutdownSave) {
    observation.inject_fault = false;
    observation.before_shutdown = [](GameSession& session) {
        DirtyHostChunk(session);
        WorldSaveService::set_interrupt_before_region_replace_for_testing(true);
    };
    auto server_options = Options();
    server_options.ticks = 2;
    EXPECT_EQ(RunSchedulerFaultServer(server_options), 1);
    EXPECT_EQ(observation.ticks, server_options.ticks);
    EXPECT_TRUE(observation.explicit_shutdown);
    EXPECT_FALSE(observation.recovery_saved);
    EXPECT_NE(log_output.str().find("could not save the world at shutdown"), std::string::npos);
}

TEST_F(HostSchedulerFault, ServerExitsThreeWhenTheFirstFaultComesAfterTheLastTick) {
    observation.inject_fault = false;
    observation.before_shutdown = [](GameSession& session) {
        ASSERT_FALSE(session.GetRegionSchedulerFault());
        // A remembered durable chunk without a region file refuses the hash capture.
        auto* world = session.GetWorldSystem();
        world->set_durable_residency(true);
        world->remember_durable_chunks({{4096, 0, 4096}});
        (void)session.ComputeChunkStateHash();
        ASSERT_TRUE(session.GetRegionSchedulerFault());
    };
    auto server_options = Options();
    server_options.ticks = 2;
    EXPECT_EQ(RunSchedulerFaultServer(server_options), 3);
    EXPECT_EQ(observation.ticks, server_options.ticks);
    EXPECT_TRUE(observation.explicit_shutdown);
}

TEST_F(HostSchedulerFault, RecordFaultAbortsWithoutPublishingReplayOrRegionTrace) {
    const auto options = Options();
    EXPECT_EQ(RunSchedulerFaultRecord(options), 1);
    ASSERT_FALSE(observation.fault_message.empty());
    EXPECT_EQ(observation.ticks, kFaultTick);
    EXPECT_EQ(observation.frames, kFaultTick);
    EXPECT_EQ(observation.availability_ticks, kFaultTick - 1);
    EXPECT_FALSE(fs::exists(options.record_path));
    EXPECT_FALSE(fs::exists(options.record_path + ".regions.json"));
    const auto diagnostic =
        "record: region scheduler fault at tick 3: " + observation.fault_message +
        "; recording aborted";
    EXPECT_NE(log_output.str().find(diagnostic), std::string::npos);
}

TEST_F(HostSchedulerFault, RecordFaultPreservesAnExistingReplayAndTraceByteForByte) {
    const auto options = Options();
    Luminumbra::Replay::ReplayHeader header;
    header.seed_string = "1337";
    header.seed = 1337;
    header.preset = "default";
    Luminumbra::Replay::ReplayWriter writer;
    ASSERT_TRUE(writer.Open(options.record_path, header));
    writer.RecordInput(1, {});
    ASSERT_TRUE(writer.Finalize(1));
    ASSERT_TRUE(Luminumbra::Replay::ReadReplay(options.record_path).has_value());
    std::string error;
    ASSERT_TRUE(Luminumbra::Replay::WriteRegionScheduleTrace(
        options.record_path, {{1, "0123456789abcdef"}}, error))
        << error;
    const auto previous_replay = ReadHostFile(options.record_path);
    const auto previous_trace = ReadHostFile(options.record_path + ".regions.json");
    EXPECT_EQ(RunSchedulerFaultRecord(options), 1);
    ASSERT_FALSE(observation.fault_message.empty());
    EXPECT_EQ(ReadHostFile(options.record_path), previous_replay);
    EXPECT_EQ(ReadHostFile(options.record_path + ".regions.json"), previous_trace);
    const auto diagnostic =
        "record: region scheduler fault at tick 3: " + observation.fault_message +
        "; recording aborted";
    EXPECT_NE(log_output.str().find(diagnostic), std::string::npos);
}

TEST_F(HostSchedulerFault, HealthyRecordPublishesACompleteReplayAndRegionTrace) {
    observation.inject_fault = false;
    auto options = Options();
    options.ticks = 2;
    ASSERT_EQ(RunSchedulerFaultRecord(options), 0);
    const auto recording = Luminumbra::Replay::ReadReplay(options.record_path);
    ASSERT_TRUE(recording.has_value());
    if (recording) {
        EXPECT_EQ(recording.value().tick_count, options.ticks);
    }
    Luminumbra::Replay::RegionScheduleTrace trace;
    std::string error;
    ASSERT_TRUE(Luminumbra::Replay::ReadRegionScheduleTrace(
        options.record_path, options.ticks, trace, error))
        << error;
    ASSERT_EQ(trace.size(), options.ticks);
    EXPECT_EQ(trace.front().first, 1u);
    EXPECT_EQ(trace.back().first, options.ticks);
}

TEST_F(HostSchedulerFault, RefusedTracePublicationPreservesExistingReplay) {
    observation.inject_fault = false;
    auto record_options = Options();
    record_options.ticks = 1;
    WriteHostFile(record_options.record_path, "existing replay");
    const auto companion = fs::path(record_options.record_path + ".regions.json");
    fs::create_directory(companion);
    WriteHostFile(companion / "retained", "existing trace entry");
    EXPECT_EQ(RunSchedulerFaultRecord(record_options), 1);
    EXPECT_EQ(ReadHostFile(record_options.record_path), "existing replay");
    EXPECT_EQ(ReadHostFile(companion / "retained"), "existing trace entry");
}

TEST_F(HostSchedulerFault, RefusedStaleTraceRemovalPreservesExistingReplay) {
    observation.inject_fault = false;
    WriteHostFile(root / "data/common/systems.json",
                  R"({"sim":{"active_regions":{"enabled":false}}})");
    auto record_options = Options();
    record_options.ticks = 1;
    WriteHostFile(record_options.record_path, "existing replay");
    const auto companion = fs::path(record_options.record_path + ".regions.json");
    fs::create_directory(companion);
    WriteHostFile(companion / "retained", "existing trace entry");
    EXPECT_EQ(RunSchedulerFaultRecord(record_options), 1);
    EXPECT_NE(log_output.str().find("cannot remove stale region schedule trace"),
              std::string::npos);
    EXPECT_EQ(ReadHostFile(record_options.record_path), "existing replay");
    EXPECT_EQ(ReadHostFile(companion / "retained"), "existing trace entry");
}

struct RecordPublicationObservation {
    fs::path replay;
    bool replay_refused = false;
    bool old_trace_present_before_commit = false;
    bool refuse_replay = true;
};
RecordPublicationObservation*& RecordPublication() {
    static RecordPublicationObservation* observation = nullptr;
    return observation;
}
void ObserveRecordPublication(const char* step, const fs::path& path) {
    auto* observation = RecordPublication();
    if (!observation)
        return;
    if (std::string_view(step) == "output-close" && path == observation->replay) {
        observation->old_trace_present_before_commit =
            ReadHostFile(fs::path(observation->replay.string() + ".regions.json")) ==
            "existing trace";
    }
    if (std::string_view(step) != "output-publish")
        return;
    if (path == observation->replay && observation->refuse_replay) {
        observation->replay_refused = true;
        throw std::runtime_error("replay publication refused");
    }
    if (path == fs::path(observation->replay.string() + ".regions.json")) {
        EXPECT_EQ(ReadHostFile(observation->replay), "existing replay");
    }
}
class ScopedRecordPublication {
public:
    explicit ScopedRecordPublication(RecordPublicationObservation& observation) {
        RecordPublication() = &observation;
        Luminumbra::Persistence::set_snapshot_step_hook_for_testing(ObserveRecordPublication);
    }
    ~ScopedRecordPublication() {
        Luminumbra::Persistence::set_snapshot_step_hook_for_testing(nullptr);
        RecordPublication() = nullptr;
    }
};

TEST_F(HostSchedulerFault, ReplayRefusalRestoresPreviousPairByteForByte) {
    observation.inject_fault = false;
    auto record_options = Options();
    record_options.ticks = 1;
    WriteHostFile(record_options.record_path, "existing replay");
    WriteHostFile(record_options.record_path + ".regions.json", "existing trace");
    RecordPublicationObservation publication{record_options.record_path, false, false, true};
    const ScopedRecordPublication control(publication);
    EXPECT_EQ(RunSchedulerFaultRecord(record_options), 1);
    EXPECT_TRUE(publication.old_trace_present_before_commit);
    EXPECT_TRUE(publication.replay_refused);
    EXPECT_EQ(ReadHostFile(record_options.record_path), "existing replay");
    EXPECT_EQ(ReadHostFile(record_options.record_path + ".regions.json"), "existing trace");
}

TEST_F(HostSchedulerFault, SuccessfulRecordStagesBothBeforeReplacingExistingPair) {
    observation.inject_fault = false;
    auto record_options = Options();
    record_options.ticks = 1;
    WriteHostFile(record_options.record_path, "existing replay");
    WriteHostFile(record_options.record_path + ".regions.json", "existing trace");
    RecordPublicationObservation publication{record_options.record_path, false, false, false};
    const ScopedRecordPublication control(publication);
    ASSERT_EQ(RunSchedulerFaultRecord(record_options), 0);
    EXPECT_TRUE(publication.old_trace_present_before_commit);
    const auto replay = Luminumbra::Replay::ReadReplay(record_options.record_path);
    ASSERT_TRUE(replay.has_value());
    if (!replay.has_value())
        return;
    EXPECT_EQ(replay->tick_count, 1u);
    Luminumbra::Replay::RegionScheduleTrace trace;
    std::string error;
    ASSERT_TRUE(
        Luminumbra::Replay::ReadRegionScheduleTrace(record_options.record_path, 1, trace, error));
    ASSERT_EQ(trace.size(), 1u);
}

TEST_F(HostSchedulerFault, ReplayRefusalRestoresRemovedStaleTrace) {
    observation.inject_fault = false;
    WriteHostFile(root / "data/common/systems.json",
                  R"({"sim":{"active_regions":{"enabled":false}}})");
    auto record_options = Options();
    record_options.ticks = 1;
    WriteHostFile(record_options.record_path, "existing replay");
    WriteHostFile(record_options.record_path + ".regions.json", "existing trace");
    RecordPublicationObservation publication{record_options.record_path, false, false, true};
    const ScopedRecordPublication control(publication);
    EXPECT_EQ(RunSchedulerFaultRecord(record_options), 1);
    EXPECT_TRUE(publication.replay_refused);
    EXPECT_EQ(ReadHostFile(record_options.record_path), "existing replay");
    EXPECT_EQ(ReadHostFile(record_options.record_path + ".regions.json"), "existing trace");
}

TEST_F(HostSchedulerFault, ClientFaultRequestsQuitAndSavesStateBeforeSpawnMetadata) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    GameSession session({}, GameSession::AuthorityProfileTestOnly{});
    session.SetJobSystem(&jobs);
    session.SetRootPath(root.generic_string() + "/");
    session.SetActiveRegionsEnabled(true);
    ASSERT_TRUE(session.CreateWorld("Client fault", "1337", "default"));
    ASSERT_NO_FATAL_FAILURE(ArmHostFault(session));
    // Headless client needs no streamed terrain: a dirty CPU chunk supplies the
    // recovery-save obligation without constructing a renderer or window.
    auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0, 0, 0));
    chunk->set_state(Luminumbra::ChunkState::Meshing);
    chunk->heightmap_data = {731.0f};
    chunk->mark_sdf_loaded_or_edited();
    chunk->mark_voxel_data_dirty();
    ASSERT_TRUE(session.GetWorldSystem()->adopt_streamed_chunk(chunk));
    bool quit_requested = false;
    Luminumbra::Client::PollSessionFault(session, [&] { quit_requested = true; });
    EXPECT_FALSE(quit_requested);
    for (std::uint64_t tick = 1; tick <= kFaultTick; ++tick)
        ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_TRUE(session.GetRegionSchedulerFault().has_value());
    const auto expected_fields = session.GetFieldPages().canonical_bytes();
    Luminumbra::Client::PollSessionFault(session, [&] { quit_requested = true; });
    ASSERT_TRUE(quit_requested);
    EXPECT_NE(log_output.str().find("; saving and quitting"), std::string::npos);
    // The injected corrupt file also refuses saving. Keep the client's existing
    // failure policy: retain pending state and never report a successful save.
    bool failed_spawn_captured = false;
    Luminumbra::Client::SaveSessionOnExit(
        &session,
        true,
        [&] { failed_spawn_captured = true; },
        [] { FAIL() << "A failed state save must not be reported as successful"; });
    EXPECT_TRUE(failed_spawn_captured);
    EXPECT_TRUE(quit_requested);
    EXPECT_EQ(session.GetFieldPages().canonical_bytes(), expected_fields);
    ASSERT_NO_FATAL_FAILURE(RemoveHostFaultFile(session));
    const auto expected_contents = LiveAuthoritativeContents(session);
    const auto directory = session.GetWorldSaveDir();
    bool spawn_updated = false;
    bool saved_reported = false;
    const Luminumbra::Vec3 exit_spawn(19.0f, 23.0f, -17.0f);
    Luminumbra::Client::SaveSessionOnExit(
        &session,
        true,
        [&] {
            // The complete save must still be pending when the spawn is captured.
            EXPECT_TRUE(chunk->is_voxel_data_dirty());
            session.SetSpawnPoint(exit_spawn);
            spawn_updated = true;
        },
        [&] {
            EXPECT_TRUE(spawn_updated);
            const auto metadata =
                nlohmann::json::parse(ReadHostFile(directory / "world_info.json"));
            EXPECT_EQ(metadata.at("spawnPoint").at("x"), exit_spawn.x);
            EXPECT_EQ(metadata.at("spawnPoint").at("y"), exit_spawn.y);
            EXPECT_EQ(metadata.at("spawnPoint").at("z"), exit_spawn.z);
            saved_reported = true;
        });
    EXPECT_TRUE(spawn_updated);
    EXPECT_TRUE(saved_reported);
    // GLFW loop exit and renderer reader draining remain NEEDS-NATIVE. This
    // test covers the production quit/save decisions without simulating a window.
    ASSERT_NO_FATAL_FAILURE(ExpectRecoveryWorld(directory, expected_contents, expected_fields));
}

TEST_F(HostSchedulerFault, CapturePersistencePolicy) {
    for (const bool capture_active : {false, true}) {
        for (const int exit_code : {0, 2, 3}) {
            for (const bool scenario_failed : {false, true}) {
                for (const bool content_refused : {false, true}) {
                    const bool allowed = Luminumbra::Client::SessionPersistenceAllowed(
                        capture_active, exit_code, scenario_failed, content_refused);
                    if (capture_active && (exit_code != 0 || scenario_failed || content_refused)) {
                        EXPECT_FALSE(allowed);
                    } else {
                        EXPECT_TRUE(allowed);
                    }
                }
            }
        }
    }
}

TEST_F(HostSchedulerFault, RefusedCapturePreservesReplacementSave) {
    namespace Measurement = Luminumbra::Client::Measurement;
    // Exercise both persistence modes through the public session/save APIs.
    for (const bool active_regions : {false, true}) {
        Luminumbra::JobSystem jobs;
        jobs.startup(1);
        std::filesystem::path directory;
        std::map<std::filesystem::path, std::string> replacement;
        const auto contents = [&] {
            std::map<std::filesystem::path, std::string> files;
            for (const auto& entry : fs::recursive_directory_iterator(directory)) {
                if (entry.is_regular_file())
                    files.emplace(entry.path().lexically_relative(directory),
                                  ReadHostFile(entry.path()));
            }
            return files;
        };
        {
            GameSession session;
            session.SetJobSystem(&jobs);
            session.SetRootPath(root.generic_string() + "/");
            session.SetActiveRegionsEnabled(active_regions);
            ASSERT_TRUE(session.CreateWorld("Capture original", "1337", "default"));
            ASSERT_TRUE(session.SaveWorld());
            directory = session.GetWorldSaveDir();
            const auto recorded = Measurement::saved_world_digest(directory);
            const auto metadata_path = directory / "world_info.json";
            auto metadata = nlohmann::json::parse(ReadHostFile(metadata_path));
            metadata["name"] = "Capture replaced";
            metadata["spawnPoint"]["x"] = 321.0f;
            const auto stamp = fs::last_write_time(metadata_path);
            ASSERT_TRUE(Luminumbra::Persistence::WorldSaveService::save_metadata(
                metadata.dump(4) + "\n", directory));
            fs::last_write_time(metadata_path, stamp);
            ASSERT_TRUE(
                Luminumbra::Persistence::InspectSavedWorld(root, session.GetMetadata().worldId)
                    .error.empty());
            ASSERT_EQ(session.GetMetadata().name, "Capture original");
            replacement = contents();
            bool refused = false;
            try {
                const Measurement::VerifiedSaveSnapshot snapshot(
                    directory, recorded, session.GetMetadata().worldId);
            } catch (const std::runtime_error& error) {
                EXPECT_STREQ(error.what(), "workload saved authority changed before reload");
                refused = true;
            }
            ASSERT_TRUE(refused);
            // The client records this refusal as scenario_failed before shutdown.
            const bool allowed =
                Luminumbra::Client::SessionPersistenceAllowed(true, 0, refused, false);
            Luminumbra::Client::SaveSessionOnExit(
                &session,
                allowed,
                [] { FAIL() << "A refused capture must not update spawn metadata"; },
                [] { FAIL() << "A refused capture must not report a save"; });
            EXPECT_EQ(contents(), replacement);
        }
        // Destruction also leaves every file and byte of the refused save intact.
        EXPECT_EQ(contents(), replacement);
        jobs.shutdown();
    }
}

TEST_F(HostSchedulerFault, VerifiedSnapshotLoadsOriginalAfterLiveSaveReplacement) {
    namespace Measurement = Luminumbra::Client::Measurement;
    for (const bool active_regions : {false, true}) {
        Luminumbra::JobSystem jobs;
        jobs.startup(1);
        {
            GameSession session;
            session.SetJobSystem(&jobs);
            session.SetRootPath(root.generic_string() + "/");
            session.SetActiveRegionsEnabled(active_regions);
            ASSERT_TRUE(session.CreateWorld("Snapshot original", "1337", "default"));
            ASSERT_NO_FATAL_FAILURE(InstallHostFields(session, 1337));
            ASSERT_TRUE(session.SaveWorld());
            const auto directory = session.GetWorldSaveDir();
            const auto recorded = Measurement::saved_world_digest(directory);
            const auto id = session.GetMetadata().worldId;
            const auto authority = LiveAuthoritativeContents(session);
            const auto fields = session.GetFieldPages().canonical_bytes();
            const Measurement::VerifiedSaveSnapshot snapshot(directory, recorded, id);
            ASSERT_NO_FATAL_FAILURE(InstallHostFields(session, 7331));
            const auto replacement_fields = session.GetFieldPages().canonical_bytes();
            const auto metadata_path = directory / "world_info.json";
            auto metadata = nlohmann::json::parse(ReadHostFile(metadata_path));
            metadata["name"] = "Snapshot replaced";
            ASSERT_TRUE(Luminumbra::Persistence::WorldSaveService::save_metadata(
                metadata.dump(4) + "\n", directory));
            const auto replacement = ReadHostFile(metadata_path);
            ASSERT_TRUE(session.LoadWorldFrom(id, snapshot.root()));
            EXPECT_EQ(session.GetMetadata().name, "Snapshot original");
            EXPECT_EQ(session.GetWorldSaveDir(), directory);
            EXPECT_EQ(LiveAuthoritativeContents(session), authority);
            ASSERT_NO_FATAL_FAILURE(ExpectHostFields(session, fields));
            EXPECT_EQ(ReadHostFile(metadata_path), replacement);
            // Normal callers still read the configured live root.
            ASSERT_TRUE(session.LoadWorld(id));
            EXPECT_EQ(session.GetMetadata().name, "Snapshot replaced");
            ASSERT_NO_FATAL_FAILURE(ExpectHostFields(session, replacement_fields));
        }
        jobs.shutdown();
    }
}

TEST_F(HostSchedulerFault, ClientMetadataSaveFailureSuppressesSuccessAndAllowsRetry) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    GameSession session({}, GameSession::AuthorityProfileTestOnly{});
    session.SetJobSystem(&jobs);
    session.SetRootPath(root.generic_string() + "/");
    session.SetActiveRegionsEnabled(true);
    ASSERT_TRUE(session.CreateWorld("Client metadata failure", "1337", "default"));
    ASSERT_NO_FATAL_FAILURE(ArmHostFault(session));
    auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0, 0, 0));
    chunk->set_state(Luminumbra::ChunkState::Meshing);
    chunk->heightmap_data = {731.0f};
    chunk->mark_sdf_loaded_or_edited();
    chunk->mark_voxel_data_dirty();
    ASSERT_TRUE(session.GetWorldSystem()->adopt_streamed_chunk(chunk));
    for (std::uint64_t tick = 1; tick <= kFaultTick; ++tick)
        ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    const auto fault_optional = session.GetRegionSchedulerFault();
    ASSERT_TRUE(fault_optional.has_value());
    if (!fault_optional.has_value())
        return;
    const auto& fault = fault_optional.value();
    const auto expected_fields = session.GetFieldPages().canonical_bytes();
    const auto expect_consistent_session = [&] {
        const auto& current_fault = session.GetRegionSchedulerFault();
        ASSERT_TRUE(current_fault.has_value());
        if (!current_fault.has_value())
            return;
        EXPECT_EQ(current_fault->tick, fault.tick);
        EXPECT_EQ(current_fault->message, fault.message);
        EXPECT_EQ(session.GetSimulationTickCount(), kFaultTick);
        EXPECT_TRUE(session.IsSimulationTickBoundary());
        EXPECT_TRUE(session.GetWorldOpenError().empty());
        EXPECT_EQ(session.GetFieldPages().canonical_bytes(), expected_fields);
    };

    // Establish the state-save failure baseline: edits and save stamps remain pending.
    const auto unsaved_ledger = session.GetActiveRegionLedger().encode();
    bool failed_spawn_captured = false;
    Luminumbra::Client::SaveSessionOnExit(
        &session,
        true,
        [&] { failed_spawn_captured = true; },
        [] { FAIL() << "A failed state save must not be reported as successful"; });
    EXPECT_TRUE(failed_spawn_captured);
    EXPECT_TRUE(chunk->is_voxel_data_dirty());
    EXPECT_EQ(session.GetActiveRegionLedger().encode(), unsaved_ledger);
    ASSERT_NO_FATAL_FAILURE(expect_consistent_session());
    ASSERT_NO_FATAL_FAILURE(RemoveHostFaultFile(session));
    const auto expected_contents = LiveAuthoritativeContents(session);
    const auto directory = session.GetWorldSaveDir();
    const auto previous_spawn = session.GetMetadata().spawnPoint;
    const Luminumbra::Vec3 exit_spawn(19.0f, 23.0f, -17.0f);
    bool spawn_updated = false;
    bool saved_reported = false;
    const auto durable_metadata = ReadHostFile(directory / "world_info.json");
    const auto durable_ledger = ReadHostFile(WorldSaveService::active_regions_path(directory));
    const auto saved_ledger = session.GetActiveRegionLedger().encode();
    const auto read_save = [&directory] {
        std::map<fs::path, std::string> bytes;
        for (const auto& entry : fs::recursive_directory_iterator(directory)) {
            if (entry.is_regular_file())
                bytes.emplace(entry.path().lexically_relative(directory),
                              ReadHostFile(entry.path()));
        }
        return bytes;
    };
    const auto previous_save = read_save();
    const auto retained_metadata = directory / "retained-metadata";
    Luminumbra::Client::SaveSessionOnExit(
        &session,
        true,
        [&] {
            EXPECT_TRUE(chunk->is_voxel_data_dirty());
            session.SetSpawnPoint(exit_spawn);
            spawn_updated = true;
            // An occupied metadata destination refuses the complete save on both
            // Windows and POSIX, without relying on directory rename publication.
            fs::rename(directory / "world_info.json", retained_metadata);
            fs::create_directory(directory / "world_info.json");
        },
        [&] { saved_reported = true; });
    fs::remove_all(directory / "world_info.json");
    fs::rename(retained_metadata, directory / "world_info.json");
    ASSERT_TRUE(spawn_updated);
    EXPECT_FALSE(saved_reported);
    // Metadata refusal preserves the prior save and leaves the current chunk
    // edits and save stamps pending.
    EXPECT_TRUE(chunk->is_voxel_data_dirty());
    EXPECT_EQ(session.GetActiveRegionLedger().encode(), saved_ledger);
    EXPECT_EQ(read_save(), previous_save);
    EXPECT_EQ(ReadHostFile(directory / "world_info.json"), durable_metadata);
    EXPECT_EQ(ReadHostFile(WorldSaveService::active_regions_path(directory)), durable_ledger);
    EXPECT_EQ(session.GetMetadata().spawnPoint, exit_spawn);
    const auto metadata = nlohmann::json::parse(durable_metadata);
    EXPECT_EQ(metadata.at("spawnPoint").at("x"), previous_spawn.x);
    EXPECT_EQ(metadata.at("spawnPoint").at("y"), previous_spawn.y);
    EXPECT_EQ(metadata.at("spawnPoint").at("z"), previous_spawn.z);
    ASSERT_NO_FATAL_FAILURE(expect_consistent_session());
    EXPECT_TRUE(WorldSaveService::validate_save(directory));

    // Retry must persist the pending recovery chunks as well as the new spawn.
    Luminumbra::world::WorldStateSaveReport retry;
    ASSERT_TRUE(session.SaveWorldState(&retry));
    EXPECT_GT(retry.chunks_dirty, 0u);
    EXPECT_GT(retry.chunks_saved, 0u);
    EXPECT_TRUE(retry.saved);
    EXPECT_FALSE(chunk->is_voxel_data_dirty());
    Luminumbra::Client::SaveSessionOnExit(
        &session, true, [&] { session.SetSpawnPoint(exit_spawn); }, [&] { saved_reported = true; });
    EXPECT_TRUE(saved_reported);
    const auto retried_metadata =
        nlohmann::json::parse(ReadHostFile(directory / "world_info.json"));
    EXPECT_EQ(retried_metadata.at("spawnPoint").at("x"), exit_spawn.x);
    EXPECT_EQ(retried_metadata.at("spawnPoint").at("y"), exit_spawn.y);
    EXPECT_EQ(retried_metadata.at("spawnPoint").at("z"), exit_spawn.z);
    ASSERT_NO_FATAL_FAILURE(expect_consistent_session());
    ASSERT_NO_FATAL_FAILURE(ExpectRecoveryWorld(directory, expected_contents, expected_fields));
}
} // namespace

TEST_F(HostSchedulerFault, FailedEntryReleasesRegistryBeforePhysics) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    struct PhysicsLifetimeProbe {
        GameSession* session = nullptr;
        bool* released = nullptr;
        ~PhysicsLifetimeProbe() {
            EXPECT_NE(session->GetWorldSystem(), nullptr);
            auto* physics = session->GetPhysicsSystem();
            EXPECT_NE(physics, nullptr);
            if (physics) {
                EXPECT_FALSE(physics->audio_raycast({0, 2, 0}, {0, 1, 0}).hit);
            }
            *released = true;
        }
    };
    for (const bool reset : {false, true}) {
        SCOPED_TRACE(reset);
        bool released = false;
        {
            GameSession session;
            session.SetJobSystem(&jobs);
            session.SetRootPath(root.generic_string() + "/");
            session.SetActiveRegionsEnabled(true);
            ASSERT_TRUE(session.CreateTransientWorld("Failed entry cleanup", "1337", "default"));
            auto probe = std::make_shared<PhysicsLifetimeProbe>();
            probe->session = &session;
            probe->released = &released;
            session.GetRegistry().emplace<std::shared_ptr<PhysicsLifetimeProbe>>(
                session.GetRegistry().create(), std::move(probe));
            const auto directory = root / "corrupt-entry";
            const auto spawn = session.GetMetadata().spawnPoint;
            const auto key = Luminumbra::world::ActiveRegionLedger::region_at(spawn);
            WriteHostFile(WorldSaveService::region_file_path(directory, key.x, key.z), "partial");
            EXPECT_FALSE(session.LoadWorldStateFrom(directory));
            EXPECT_FALSE(session.GetWorldOpenError().empty());
            EXPECT_EQ(session.GetSimulationTickCount(), 0u);
            if (reset) {
                ASSERT_TRUE(session.CreateTransientWorld("Replacement", "1337", "default"));
                EXPECT_TRUE(released);
            }
        }
        EXPECT_TRUE(released);
    }
}
