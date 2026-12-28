#include "../fixtures/TerrainFixtureParams.h"
#include "../support/GameSessionTestWorld.h"
#include "../support/UniqueTempPath.h"
#include "../support/WaterSchedulerFixture.h"
#include "core/Environment.h"
#include "core/JobSystem.h"
#include "core/Log.h"
#include "core/LogDispatcherSink.h"
#include "core/SystemConfig.h"
#include "luminumbra_client/app/FarBudgetMeasurement.h"
#include "luminumbra_client/app/RenderBenchmarkReport.h"
#include "luminumbra_client/app/RenderMeasurement.h"
#include "luminumbra_client/rendering/FarWorldHandoffDiagnostics.h"
#include "luminumbra_client/rendering/FarWorldSessionController.h"
#include "luminumbra_client/world/WorldPresentation.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/systems/FarDensityJobs.h"
#include "luminumbra_common/systems/RegionalWater.h"
#include "world/FarLodStore.h"
#include "world/FarWorldCapturePlan.h"
#include "world/MarchingCubes.h"
#include "world/WorldStreamingState.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>
#include <iostream>
#include <latch>
#include <limits>
#include <mutex>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <thread>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::World;
using namespace Luminumbra::Rendering;
using Controller = Rendering::FarWorldSessionController;
using Producer = FarWorldAuthorityProducer;
using Plan = World::FarWorldCapturePlan;
using Save = Persistence::WorldSaveService;

// Fixed fake storage for the real scheduler; no GL calls or native context.
class Context final : public FarVolumeGpuDriver {
public:
    bool ValidContext() const noexcept override {
        return true;
    }
    bool HasError() noexcept override {
        return false;
    }
    void GetVertexArrayBinding(std::uint32_t& name) noexcept override {
        name = vao_;
    }
    void GetVertexBufferBinding(std::uint32_t& name) noexcept override {
        name = vertex_;
    }
    void CreateVertexArray(std::uint32_t& name) noexcept override {
        name = next_++;
    }
    void CreateBuffer(std::uint32_t& name) noexcept override {
        name = next_++;
    }
    void DeleteVertexArray(std::uint32_t) noexcept override {}
    void DeleteBuffer(std::uint32_t) noexcept override {}
    void BindVertexArray(std::uint32_t name) noexcept override {
        vao_ = name;
    }
    void BindBuffer(FarVolumeBufferKind kind, std::uint32_t name) noexcept override {
        if (kind == FarVolumeBufferKind::Vertex)
            vertex_ = name;
        else
            index_ = name;
    }
    std::optional<std::array<std::uint64_t, 2>> upload_hashes;
    void UploadBuffer(FarVolumeBufferKind kind,
                      std::intptr_t bytes,
                      const void* data) noexcept override {
        if (upload_hashes) {
            std::uint64_t hash = 14695981039346656037ULL;
            for (const auto byte : std::span(static_cast<const unsigned char*>(data),
                                             static_cast<std::size_t>(bytes)))
                hash = (hash ^ byte) * 1099511628211ULL;
            (*upload_hashes)[kind == FarVolumeBufferKind::Vertex ? 0u : 1u] = hash;
        }
        const auto name = kind == FarVolumeBufferKind::Vertex ? vertex_ : index_;
        ASSERT_LT(name, sizes_.size());
        sizes_[name] = bytes;
    }
    void GetBufferBytes(FarVolumeBufferKind kind, std::int64_t& bytes) noexcept override {
        const auto name = kind == FarVolumeBufferKind::Vertex ? vertex_ : index_;
        ASSERT_LT(name, sizes_.size());
        bytes = sizes_[name];
    }
    void SetAttribute(FarVolumeVertexAttribute, std::int32_t, std::size_t) noexcept override {}
    void EnableAttribute(FarVolumeVertexAttribute) noexcept override {}
    bool DrawIndexed(std::int32_t count) noexcept override {
        return count > 0;
    }

private:
    std::uint32_t next_ = 1, vao_ = 0, vertex_ = 0, index_ = 0;
    std::array<std::int64_t, 3 * kFarHandoffDiagnosticSlots + 1> sizes_{};
};
class FarWorldSessionController : public testing::Test {
protected:
    mutable std::uint64_t ticks = 0;
    std::uint64_t clock_step = 0, frame = 0;
    JobSystem jobs;
    FarWorldRenderer renderer;
    Controller controller{renderer};
    FarWorldSessionQualificationLimits limits;
    Producer::FrozenPolicy policy;
    std::shared_ptr<Producer> producer;
    std::shared_ptr<Systems::SHIELD_WorldSystem> world;
    std::filesystem::path root = TestSupport::CreateUniqueTempDirectory("session_controller_");
    // Handoff requires V5 fallback coverage: both halos need 18x18 source
    // member records, within the injected 512-member test read profile.
    const std::array<FarTileKey, 1> keys{{{5, 0, 0}}};
    void SetUp() override {
        jobs.startup(1);
        limits.rendering = FarWorldDevelopmentLimits();
        limits.source = {512, 4u * 1024u * 1024u, 300'000, {}};
        limits.capture = {{512, 512, 1024, 8192, 4194304, 16777216, 4194304, 16777216, 131072},
                          4,
                          {[](const void* context) noexcept {
                               const auto& fixture =
                                   *static_cast<const FarWorldSessionController*>(context);
                               const auto result = fixture.ticks;
                               fixture.ticks += fixture.clock_step;
                               return result;
                           },
                           this,
                           1'000'000}};
        limits.sampling = {1, 400'000, 20'000'000, 400'000, 64u * 1024u * 1024u};
        limits.transaction_samples = {2'000'000, 40'000'000, 2'000'000};
        limits.tiles = 8;
        limits.planning_operations = 4'000'000;
        limits.admission_operations = 20'000'000;
        limits.operations_per_pump = 32'768;
        limits.refresh_ticks = 2'000'000;
        limits.ticks_per_second = 1000;
        limits.refresh_frames = 4096;
        world = FlatWorld(nullptr);
        policy = {WorldFarVolumeIdentity(
                      *world, FarCaveMode::BandLimited, FarVolumeNumericProfile::RawFloat, 4),
                  FarCaveMode::BandLimited,
                  FarVolumeNumericProfile::RawFloat,
                  4};
        renderer.InstallBackend(std::make_unique<Context>());
        WorldStreamingState disk;
        ASSERT_TRUE(Save{}.save_world(disk, root));
        ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    }
    static std::shared_ptr<Systems::SHIELD_WorldSystem> FlatWorld(JobSystem* workers) {
        auto params = Luminumbra::Test::SyntheticTerrainParams();
        params.caves_enabled = false;
        params.base_amplitude = params.peaks_amplitude = 0;
        params.height_offset = -8;
        params.continental_spline = {{-1, 0}, {1, 0}};
        return std::make_shared<Systems::SHIELD_WorldSystem>(workers, nullptr, params, 1337);
    }
    void ConfigureSource() {
        controller.Cancel();
        if (producer)
            producer->retire();
        producer.reset();
        ASSERT_EQ(controller.Configure(jobs, 1, policy, limits), FarWorldRefusal::None);
        const auto config = controller.SourceConfig();
        producer = std::allocate_shared<Producer>(
            FarVolumePoolAllocator<Producer>(config.source.memory), config.source);
        std::string error;
        ASSERT_TRUE(producer->admit_saved_source(root, config.capture.read, error)) << error;
        ASSERT_EQ(controller.Attach(producer, world), FarWorldRefusal::None);
    }
    void TearDown() override {
        controller.Cancel();
        if (producer)
            producer->retire();
        renderer.Shutdown();
        jobs.shutdown();
        std::error_code error;
        std::filesystem::remove_all(root, error);
    }
    // Entry can attach the producer before the fixed camera's activation
    // passes have finished. Drive real generation with simulation held.
    void WarmupWithStreaming() {
        world->debug_set_streaming_radius_cap(2);
        ASSERT_TRUE(world->set_far_world_authority_changes(producer->changes()));
        ASSERT_TRUE(controller.Request(keys));
        ASSERT_EQ(controller.Pump(++frame, true), Controller::Phase::Planning);
        ASSERT_FALSE(producer->needs_capture_boundary());
        entt::registry registry;
        for (unsigned pass = 0; pass < 12; ++pass) {
            world->update(registry, Vec3{8, 80, 8}, nullptr, false);
            world->sync_water_authority();
            world->wait_for_streaming_jobs();
            ASSERT_NE(controller.Pump(++frame, true), Controller::Phase::Refused);
        }
        const auto chunks = world->snapshot_streamed_chunks();
        ASSERT_FALSE(chunks.empty());
        for (const auto& chunk : chunks)
            ASSERT_FALSE(chunk->has_simulation_authority());
        ASSERT_TRUE(producer->capture()->published.empty());
        for (unsigned pass = 0; pass < 2048 && controller.phase() != Controller::Phase::Waiting;
             ++pass)
            ASSERT_NE(controller.Pump(++frame, true), Controller::Phase::Refused);
        ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
        ASSERT_NO_FATAL_FAILURE(FinishBuild());
    }
    void BindSession(Luminumbra::world::GameSession& session,
                     const luminumbra::core::SystemConfig& config);
    void BindBudgetWorld(const TestSupport::HeadlessRoot& saved,
                         Luminumbra::world::GameSession& session,
                         const nlohmann::json& reference);
    void AdmitBudgetTiles(Luminumbra::world::GameSession& session,
                          std::span<const FarTileKey> wanted,
                          unsigned warmup);
    struct BuildTotals {
        std::size_t dispatched = 0, completed = 0, rejected = 0, uploaded = 0;
    };
    void CheckWarmupCapacity(std::size_t wanted_tiles, unsigned warmup);
    void RecordColdAcceptance(const Luminumbra::Client::Measurement::FarBudgetObservation& first,
                              std::chrono::steady_clock::time_point start);
    void DrainBudgetBuilds(std::span<const FarTileKey> wanted,
                           unsigned warmup,
                           bool full,
                           std::chrono::steady_clock::time_point start,
                           BuildTotals& totals);
    void Admit() {
        Admit(keys);
    }
    void Admit(std::span<const FarTileKey> wanted) {
        ASSERT_TRUE(controller.Request(wanted));
        for (unsigned pump = 0; pump < 2048; ++pump) {
            const auto phase = controller.Pump(++frame);
            ASSERT_NE(phase, Controller::Phase::Refused)
                << int(controller.failure().source) << ":" << int(controller.failure().capture)
                << ":" << int(renderer.Selection(FarWorldPurpose::World, true).refusal);
            if (phase == Controller::Phase::Waiting)
                return;
        }
        FAIL() << "bounded admission did not finish";
    }
    void AdvanceAndCapture() {
        ASSERT_TRUE(renderer.PrepareFrame(++frame, {}));
        renderer.CaptureDiagnostic(
            renderer.Selection(FarWorldPurpose::World), frame, {}, kFarPlaneMeters, true, 0, 0);
    }
    void FinishBuild() {
        // Drain the actual worker after dispatch, then consume its completion.
        // Bounded joins avoid sleeps and scheduler-dependent polling assertions.
        for (unsigned pass = 0; pass < 4; ++pass) {
            ASSERT_TRUE(renderer.PrepareFrame(++frame, {0, 0, 0}));
            jobs.shutdown();
            jobs.startup(1);
            const auto phase = controller.Pump(frame);
            ASSERT_NE(phase, Controller::Phase::Refused);
            if (phase == Controller::Phase::Complete)
                return;
        }
        FAIL() << "target did not become ready after draining its worker";
    }
    void CaptureDiagnostic() {
        renderer.CaptureDiagnostic(renderer.Selection(FarWorldPurpose::World),
                                   frame,
                                   {},
                                   kLegacyFarPlaneMeters,
                                   false,
                                   0,
                                   0);
    }
    void ExpectFirstBuildDispatch(const FarTileKey& selected, const FarTileKey& waiting) {
        const auto* diagnostic = renderer.SessionDiagnostic();
        ASSERT_NE(diagnostic, nullptr);
        ASSERT_EQ(diagnostic->tile_count, 2u);
        EXPECT_EQ(diagnostic->frame, frame);
        const FarHandoffTileDiagnostic* selected_tile = nullptr;
        const FarHandoffTileDiagnostic* waiting_tile = nullptr;
        for (std::size_t index = 0; index < diagnostic->tile_count; ++index) {
            const auto& tile = diagnostic->tiles[index];
            if (tile.key == selected) {
                selected_tile = &tile;
            }
            if (tile.key == waiting) {
                waiting_tile = &tile;
            }
        }
        ASSERT_NE(selected_tile, nullptr);
        ASSERT_NE(waiting_tile, nullptr);
        const auto eligibility = selected_tile->observation.target_eligibility;
        EXPECT_TRUE(eligibility == FarVolumeEligibility::Building ||
                    eligibility == FarVolumeEligibility::Pending);
        EXPECT_EQ(waiting_tile->observation.target_eligibility, FarVolumeEligibility::Wanted);
        EXPECT_EQ(renderer.LastFrame().build_attempts, 1u);
        EXPECT_EQ(renderer.LastFrame().dispatched, 1u);
    }
    void CaptureDiscoverySource(const Plan& plan) {
        ASSERT_TRUE(producer->request_capture(plan.source_windows()));
        for (std::uint64_t work = 0; work < limits.admission_operations;
             work += limits.operations_per_pump) {
            producer->pump_capture(limits.operations_per_pump);
            const auto status = producer->capture_status();
            ASSERT_EQ(status.error, Producer::Error::None);
            if (!status.active) {
                ASSERT_TRUE(status.latest_ready);
                return;
            }
        }
        FAIL() << "discovery source exceeded the operation bound";
    }
    Plan::Result FinishDiscovery(Plan& plan) const {
        for (std::uint64_t work = 0; work < limits.planning_operations;
             work += limits.operations_per_pump) {
            const auto result = plan.Pump(limits.operations_per_pump);
            EXPECT_LE(result.work, limits.operations_per_pump);
            if (!result.ok() || result.complete) {
                return result;
            }
        }
        ADD_FAILURE() << "discovery exceeded the operation bound";
        plan.Cancel();
        return {Plan::Error::WorkLimit};
    }
};

class LiveLadderWater : public FarWorldSessionController {
protected:
    std::shared_ptr<Chunk> live;
    // One synthetic millisecond per 128 clock probes, including those in
    // individual samplers. The I/O worker never reads this owner clock.
    static constexpr std::uint64_t probes_per_ms = 128;
    static std::uint64_t Total(const FarWorldRefreshWork& work) {
        return work.capture_work + work.admission_work + work.admission_records;
    }
    Context* uploads = nullptr;
    // A missing recording yields zeros, which every caller rejects as a hash.
    std::array<std::uint64_t, 2> UploadHashes() const {
        return uploads->upload_hashes.value_or(std::array<std::uint64_t, 2>{});
    }
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(FarWorldSessionController::SetUp());
        limits = FarWorldSessionLimits(
            [](const void* context) noexcept {
                const auto& fixture = *static_cast<const LiveLadderWater*>(context);
                const auto now = fixture.ticks;
                fixture.ticks += fixture.clock_step;
                return now / probes_per_ms;
            },
            this);
        auto backend = std::make_unique<Context>();
        uploads = backend.get();
        renderer.InstallBackend(std::move(backend));
        ASSERT_NO_FATAL_FAILURE(Settle());
    }

    void Settle() {
        clock_step = 0;
        ASSERT_NO_FATAL_FAILURE(ConfigureSource());
        live = std::make_shared<Chunk>(IVec3{0, 0, 0});
        live->set_state(ChunkState::Idle);
        live->has_water_sim.store(true);
        live->current_water_resolution.store(4);
        live->water_depth_mm.assign(16, 1000);
        live->water_bed_mm.assign(16, 1000);
        live->water_edge_flux.assign(32, 0);
        live->water_level_data.assign(16, 2.0f);
        live->water_flow_data.assign(16, Vec2(0.0f));
        live->water_sim_terrain_height.assign(16, 1.0f);
        live->water_rest_level.assign(16, 0.0f);
        live->set_water_authority();
        producer->changes()->membership(live, false, true);
        ASSERT_TRUE(controller.Request(keys));
        ASSERT_NO_FATAL_FAILURE(FinishWarmup());
        uploads->upload_hashes.emplace();
        clock_step = 1;
    }

    void FinishWarmup() {
        for (unsigned i = 0; i < 128 && controller.phase() != Controller::Phase::Waiting; ++i)
            ASSERT_NE(controller.Pump(++frame, true), Controller::Phase::Refused);
        ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
        ASSERT_NO_FATAL_FAILURE(FinishBuild());
        ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
        ASSERT_TRUE(FarWorldReportState(renderer.Diagnostic()).coverage_settled);
    }

    void StepWater(std::int32_t mm) {
        Luminumbra::world::ActiveRegionLedger ledger;
        ledger.mark_edited({0, 0}, Luminumbra::world::WorldClock{});
        Systems::RegionalWater::Transaction stage;
        stage.Begin(ledger, 0, std::array{live}, {});
        const auto before = live->water_depth_mm.front();
        const Systems::WaterKernels::InteriorInputs inputs{.rain_mm = std::max(0, mm),
                                                           .evap_mm = std::max(0, -mm)};
        ASSERT_TRUE(stage.StepInterior(live->get_id(), *world, inputs).applied);
        stage.FinishInterior(live->get_id());
        stage.Publish(world.get());
        ASSERT_EQ(live->water_depth_mm.front(), before + mm);
    }
};

TEST_F(LiveLadderWater, MillimetreChangesLeaveSettledRefreshIdle) {
    const auto serial = producer->capture_status().serving_serial;
    const auto work = controller.work();
    const auto bytes = producer->counters().copied_bytes;
    for (unsigned i = 1; i <= 32; ++i) {
        ASSERT_NO_FATAL_FAILURE(StepWater(i % 2 ? 2 : -2));
        EXPECT_EQ(live->water_revision(), i);
        EXPECT_EQ(live->water_mesh_dirty_ticks, static_cast<int>(i % 15));
        EXPECT_EQ(live->water_mesh_invalidation_version, i / 15);
        EXPECT_FALSE(producer->needs_capture_boundary());
        EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Complete);
        EXPECT_EQ(producer->counters().copied_bytes - bytes, 0u);
        EXPECT_EQ(controller.work().capture_work, work.capture_work);
        EXPECT_EQ(controller.work().admission_work, work.admission_work);
        ASSERT_EQ(producer->capture_status().serving_serial, serial);
    }
}

TEST_F(LiveLadderWater, DriftAccumulatesAgainstSnapshotAndNeverMasksBedOrShoreline) {
    for (unsigned i = 0; i < 4; ++i) {
        ASSERT_NO_FATAL_FAILURE(StepWater(2));
        EXPECT_FALSE(producer->needs_capture_boundary());
    }
    ASSERT_NO_FATAL_FAILURE(StepWater(2));
    EXPECT_TRUE(producer->needs_capture_boundary());
    ASSERT_TRUE(producer->tick().tiles.any());
    live->water_depth_mm.assign(16, 1000);
    ++live->water_bed_mm.back();
    live->publish_water_state();
    EXPECT_TRUE(producer->tick().tiles.any());
    --live->water_bed_mm.back();
    live->water_depth_mm.back() = 1;
    live->publish_water_state();
    ASSERT_NO_FATAL_FAILURE(FinishWarmup());
    live->water_depth_mm.back() = 0;
    live->publish_water_state();
    EXPECT_TRUE(producer->needs_capture_boundary());
}

TEST_F(LiveLadderWater, SignificantChangePacesSourcePlanningAndAdmission) {
    const auto serial = producer->capture_status().serving_serial;
    const auto generation = producer->capture()->committed.generation;
    ASSERT_NO_FATAL_FAILURE(StepWater(100));
    ASSERT_TRUE(producer->needs_capture_boundary());
    // A saved V5 read probes 324 region members. Even a single synchronous
    // read is too large for one frame. Drain I/O outside the measured pump.
    const auto start_source = ticks;
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Source);
    EXPECT_EQ(producer->capture_progress().reads, 0u);
    std::uint64_t max_plan = 0, max_admit = 0, max_records = 0, max_cost = ticks - start_source;
    for (unsigned i = 1; i < limits.refresh_frames; ++i) {
        if (controller.phase() == Controller::Phase::Source) {
            jobs.io_executor().shutdown();
            jobs.io_executor().startup();
        }
        const auto before = controller.work();
        const auto start = ticks;
        const auto phase = controller.Pump(++frame);
        max_cost = std::max(max_cost, ticks - start);
        max_plan = std::max(max_plan, controller.work().capture_work - before.capture_work);
        max_admit = std::max(max_admit, controller.work().admission_work - before.admission_work);
        max_records =
            std::max(max_records, controller.work().admission_records - before.admission_records);
        ASSERT_NE(phase, Controller::Phase::Refused) << int(controller.failure().source);
        if (phase == Controller::Phase::Waiting)
            break;
    }
    // Include the last sampling batch and return-path checks.
    EXPECT_LE(max_cost, 3u * probes_per_ms);
    EXPECT_GT(max_plan, 0u);
    EXPECT_GT(max_admit, 0u);
    EXPECT_LE(max_plan, 3u * probes_per_ms);
    EXPECT_LE(max_admit, 1536u);
    EXPECT_GT(max_records, 0u);
    EXPECT_LE(max_records, kFarWorldLiveAdmissionRecords);
    constexpr std::uint64_t hash_records_per_probe = 64;
    EXPECT_LE(max_admit, limits.operations_per_pump);
    EXPECT_LE(max_admit, limits.live_ticks_per_pump * probes_per_ms * hash_records_per_probe);
    ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
    ASSERT_EQ(producer->capture_progress().reads, 1u);
    ASSERT_EQ(producer->capture()->serial, serial + 1);
    ASSERT_EQ(producer->capture()->committed.generation, generation);
    ASSERT_EQ(producer->capture()->published.front().depth.front(), 1100);
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    ASSERT_TRUE(FarWorldReportState(renderer.Diagnostic()).coverage_settled);
    const auto tile = renderer.Diagnostic().tiles[0];
    const auto manifest = renderer.Diagnostic().manifest_fingerprint;
    const auto hashes = UploadHashes();
    ASSERT_NE(manifest, 0u);
    ASSERT_NE(hashes[0], 0u);
    ASSERT_NE(hashes[1], 0u);
    RecordProperty("max_plan", std::to_string(max_plan));
    RecordProperty("max_admit", std::to_string(max_admit));
    RecordProperty("max_clock_probes", std::to_string(max_cost));

    // Replay the same two publications through synchronous benchmark warmup.
    ASSERT_NO_FATAL_FAILURE(Settle());
    ASSERT_NO_FATAL_FAILURE(StepWater(100));
    ASSERT_NO_FATAL_FAILURE(FinishWarmup());
    EXPECT_EQ(renderer.Diagnostic().tiles[0].desired, tile.desired);
    EXPECT_EQ(renderer.Diagnostic().tiles[0].request, tile.request);
    EXPECT_EQ(renderer.Diagnostic().manifest_fingerprint, manifest);
    EXPECT_EQ(UploadHashes(), hashes);
}

TEST_F(LiveLadderWater, OnlyLoadingUsesTheFiftyMillisecondSlice) {
    ASSERT_EQ(limits.ticks_per_second, 1000u);
    ASSERT_EQ(limits.loading_ticks_per_pump, 50u);
    ASSERT_EQ(limits.live_ticks_per_pump, 2u);
    ASSERT_NO_FATAL_FAILURE(StepWater(100));
    // Each step also probes the transaction deadline, so the synthetic clock
    // advances even during benchmark warmup. Start on a millisecond boundary.
    const auto elapsed = [&](bool warmup, bool loading) {
        ticks += (probes_per_ms - ticks % probes_per_ms) % probes_per_ms;
        const auto start = ticks;
        const auto work = controller.work().capture_work + controller.work().admission_work;
        EXPECT_NE(controller.Pump(++frame, warmup, {}, loading), Controller::Phase::Refused);
        EXPECT_GT(controller.work().capture_work + controller.work().admission_work, work);
        return ticks - start;
    };
    for (const auto phase : {Controller::Phase::Planning, Controller::Phase::Admission}) {
        clock_step = 0;
        for (unsigned i = 0; i < 128 && controller.phase() != phase; ++i)
            ASSERT_NE(controller.Pump(++frame, true), Controller::Phase::Refused);
        ASSERT_EQ(controller.phase(), phase);

        // Change modes on the same cursor. A repeated frame cannot rearm it.
        clock_step = 4;
        const auto loading = elapsed(true, true);
        EXPECT_GE(loading, 50 * probes_per_ms);
        EXPECT_LE(loading, 51 * probes_per_ms);
        ASSERT_EQ(controller.phase(), phase);
        const auto spent = ticks;
        EXPECT_EQ(controller.Pump(frame, false), phase);
        EXPECT_EQ(ticks, spent);

        const auto live_cost = elapsed(false, false);
        EXPECT_GE(live_cost, 2 * probes_per_ms);
        EXPECT_LE(live_cost, 3 * probes_per_ms);
        ASSERT_EQ(controller.phase(), phase);
        EXPECT_GT(elapsed(true, false), 51 * probes_per_ms);
    }
}

// Behind the loading screen a pump may take many operations, but not more time
// than the screen can go without a frame (#2979).
TEST_F(LiveLadderWater, LoadingPumpsYieldOnTimeAndUploadTheSameTiles) {
    ASSERT_NO_FATAL_FAILURE(StepWater(100));
    ASSERT_NO_FATAL_FAILURE(FinishWarmup());
    const auto manifest = renderer.Diagnostic().manifest_fingerprint;
    const auto hashes = UploadHashes();
    ASSERT_NE(hashes[0], 0u);

    limits.loading_ticks_per_pump = 4;
    ASSERT_NO_FATAL_FAILURE(Settle());
    ASSERT_NO_FATAL_FAILURE(StepWater(100));
    std::uint64_t max_cost = 0;
    unsigned planning_pumps = 0, admission_pumps = 0;
    // The two later phases end because every pump gets some work done, however little.
    for (unsigned source = 0; controller.phase() != Controller::Phase::Waiting;) {
        const auto before = controller.phase();
        const bool planning = before == Controller::Phase::Planning;
        const bool admission = before == Controller::Phase::Admission;
        ASSERT_LT(source += !planning && !admission, 4096u);
        const auto work = Total(controller.work());
        const auto start = ticks;
        ASSERT_NE(controller.Pump(++frame, true, {}, /*loading=*/true), Controller::Phase::Refused);
        if (planning || admission) {
            ASSERT_GT(Total(controller.work()), work);
        }
        admission_pumps += admission;
        if (planning) {
            ++planning_pumps;
            max_cost = std::max(max_cost, ticks - start);
            EXPECT_LE(controller.planning().done, controller.planning().total);
        }
    }
    ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
    EXPECT_GT(planning_pumps, 4u);
    EXPECT_GT(admission_pumps, 4u);
    // One operation and the return path may still look at the clock.
    EXPECT_LE(max_cost, 6u * probes_per_ms);
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    EXPECT_EQ(renderer.Diagnostic().manifest_fingerprint, manifest);
    EXPECT_EQ(UploadHashes(), hashes);
}

// The count limits of play do not lean on the clock: here it stands still.
TEST_F(LiveLadderWater, StoppedClockLeavesBothAdmissionCountsLimitedInPlayOnly) {
    clock_step = 0;
    struct Mode {
        bool warmup;
        bool loading;
    };
    constexpr std::array<Mode, 4> modes{
        {{false, false}, {true, false}, {false, true}, {true, true}}};
    std::array<FarWorldRefreshWork, modes.size()> most{};
    for (std::size_t m = 0; m < modes.size(); ++m) {
        const auto [warmup, loading] = modes[m];
        SCOPED_TRACE(m);
        ASSERT_NO_FATAL_FAILURE(StepWater(100));
        ASSERT_TRUE(controller.Request(keys));
        bool admitted = false;
        for (unsigned i = 0; i < 65'536; ++i) {
            const auto phase = controller.phase();
            if (admitted && phase != Controller::Phase::Admission)
                break;
            admitted = phase == Controller::Phase::Admission;
            const auto before = controller.work();
            // An unlimited pump reads the source itself instead of polling the I/O thread.
            ASSERT_NE(controller.Pump(++frame, !admitted || warmup, {}, admitted && loading),
                      Controller::Phase::Refused);
            if (!admitted)
                continue;
            auto& peak = most[m];
            peak.admission_work = std::max(
                peak.admission_work, controller.work().admission_work - before.admission_work);
            peak.admission_records =
                std::max(peak.admission_records,
                         controller.work().admission_records - before.admission_records);
        }
        ASSERT_TRUE(admitted);
        ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
        ASSERT_NO_FATAL_FAILURE(FinishBuild());
        ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    }
    EXPECT_EQ(most[0].admission_work, 1536u);
    EXPECT_EQ(most[0].admission_records, kFarWorldLiveAdmissionRecords);
    for (std::size_t m = 1; m < modes.size(); ++m) {
        EXPECT_GT(most[m].admission_work, 1536u) << m;
        EXPECT_GT(most[m].admission_records, kFarWorldLiveAdmissionRecords) << m;
    }
}

// One slow step can spend the whole slice before the next look at the clock. Such a pump must
// still advance, or loading never ends.
TEST_F(LiveLadderWater, SpentSliceStillAdvancesPlanningAndAdmission) {
    limits.loading_ticks_per_pump = 4;
    ASSERT_NO_FATAL_FAILURE(Settle());
    ASSERT_NO_FATAL_FAILURE(StepWater(100));
    for (const auto wanted : {Controller::Phase::Planning, Controller::Phase::Admission}) {
        clock_step = 0;
        // An unlimited pump reads the source itself; a sliced one polls the I/O thread, which
        // pumps this fast would outrun.
        for (unsigned i = 0; i < 4096 && controller.phase() != wanted; ++i)
            ASSERT_NE(controller.Pump(++frame, controller.phase() == Controller::Phase::Source),
                      Controller::Phase::Refused);
        ASSERT_EQ(controller.phase(), wanted);
        clock_step = 8 * probes_per_ms;
        for (unsigned i = 0; i < 64 && controller.phase() == wanted; ++i) {
            const auto work = Total(controller.work());
            ASSERT_NE(controller.Pump(++frame, true, {}, /*loading=*/true),
                      Controller::Phase::Refused);
            ASSERT_GT(Total(controller.work()), work) << i;
        }
    }
}

// A refresh that finds unchanged tiles keeps their held images, lets workers
// sample ahead and copy slabs, and replaces only tiles whose content changed.
TEST_F(FarWorldSessionController, UnchangedRefreshHoldsOneImageAndSamplesAhead) {
    // Keep the first admission pump inside Column() (< 131 * 131 = 17,161) so
    // draining the worker before Density() guarantees slab 0 is copied by Take().
    limits.operations_per_pump = 8'192;
    world = FlatWorld(&jobs);
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    const std::array<FarTileKey, 2> tiles{{{4, 0, 0}, {5, 0, 0}}};
    ASSERT_NO_FATAL_FAILURE(Admit(tiles));
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    world->wait_for_ground_bakes_for_testing();

    const auto pool4 = renderer.SessionMemoryPool(4);
    const auto pool5 = renderer.SessionMemoryPool(5);
    ASSERT_NE(pool4, nullptr);
    ASSERT_NE(pool5, nullptr);
    const auto held4 = pool4->used();
    const auto held5 = pool5->used();
    const auto* settled = renderer.SessionDiagnostic();
    ASSERT_NE(settled, nullptr);
    ASSERT_EQ(settled->tile_count, tiles.size());
    std::uint64_t hash_records = 0;
    std::uint64_t v4_hash = 0, v5_hash = 0;
    for (std::size_t i = 0; i < settled->tile_count; ++i) {
        const auto& tile = settled->tiles[i];
        const auto& target = tile.observation.target;
        if (!target)
            FAIL() << "Missing target for tile " << i;
        const auto tier = FarTierAt(tile.key.tier);
        if (!tier)
            FAIL() << "Missing tier for tile " << i;
        const auto side = std::uint64_t(tier->tile_edge_meters / tier->sample_spacing_meters + 3);
        const auto span = tile.observation.target_built.span;
        const auto rows =
            std::uint64_t((span.max_y - span.min_y) / tier->sample_spacing_meters + 3);
        const auto columns = side * side;
        hash_records += 2 + 2 * columns + 2 * columns * rows;
        if (tile.key == tiles[0])
            v4_hash = target->identity.content_hash;
        else if (tile.key == tiles[1])
            v5_hash = target->identity.content_hash;
    }
    ASSERT_NE(v4_hash, 0u);
    ASSERT_NE(v5_hash, 0u);

    const auto& ahead = world->far_density_jobs();
    const auto sampled = ahead.slabs_sampled();
    const auto serial = producer->capture_status().serving_serial;
    std::array<Save::AuthorityWindow, 2> windows{};
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        FarVolumeTileKey volume;
        ASSERT_TRUE(ToFarVolumeTileKey(tiles[i], volume));
        ASSERT_TRUE(Producer::source_window(volume, windows[i]));
    }
    ASSERT_TRUE(producer->request_capture(windows));
    bool drained_ahead = false;
    for (unsigned i = 0; i < 4096; ++i) {
        const auto phase = controller.Pump(++frame);
        ASSERT_NE(phase, Controller::Phase::Refused);
        if (phase == Controller::Phase::Waiting)
            break;
        if (phase == Controller::Phase::Admission && !drained_ahead &&
            controller.work().admission_work > 0) {
            jobs.shutdown();
            jobs.startup(1);
            drained_ahead = true;
        }
    }
    ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
    ASSERT_TRUE(drained_ahead);
    world->wait_for_ground_bakes_for_testing();
    ASSERT_GT(producer->capture_status().serving_serial, serial);
    EXPECT_GT(ahead.slabs_sampled(), sampled);
    EXPECT_GT(controller.work().admission_records, hash_records);
    // Room for the small control records of the new target, not for a second image.
    EXPECT_LE(pool4->used(), held4 + 4096);
    EXPECT_LE(pool5->used(), held5 + 4096);

    // Promote, then mutate live water in V5 only (outside V4's halo) without a save.
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    world->wait_for_ground_bakes_for_testing();
    const auto held4_after = pool4->used();
    const auto held5_after = pool5->used();
    const auto generation = producer->capture()->committed.generation;
    auto live = std::make_shared<Chunk>(IVec3{312, 0, 0});
    live->set_state(ChunkState::Idle);
    live->has_water_sim.store(true);
    live->current_water_resolution.store(4);
    live->water_depth_mm.assign(16, 4000);
    live->water_bed_mm.assign(16, 1000);
    live->water_edge_flux.assign(32, 0);
    live->water_level_data.assign(16, 5.0f);
    live->water_flow_data.assign(16, Vec2(0.0f));
    live->water_sim_terrain_height.assign(16, 1.0f);
    live->water_rest_level.assign(16, 0.0f);
    live->set_water_authority();
    producer->changes()->membership(live, false, true);
    ASSERT_TRUE(producer->needs_capture_boundary());
    for (unsigned i = 0; i < 4096; ++i) {
        const auto phase = controller.Pump(++frame);
        ASSERT_NE(phase, Controller::Phase::Refused);
        if (phase == Controller::Phase::Waiting)
            break;
    }
    ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
    world->wait_for_ground_bakes_for_testing();
    EXPECT_EQ(producer->capture()->committed.generation, generation);
    // Unchanged V4 still reuses its held image; changed V5 holds both until promotion.
    EXPECT_LE(pool4->used(), held4_after + 4096);
    EXPECT_GT(pool5->used(), held5_after + 65536);
    const auto* updated = renderer.SessionDiagnostic();
    ASSERT_NE(updated, nullptr);
    for (std::size_t i = 0; i < updated->tile_count; ++i) {
        const auto& tile = updated->tiles[i];
        const auto& target = tile.observation.target;
        if (!target)
            FAIL() << "Missing target for tile " << i;
        if (tile.key == tiles[0]) {
            EXPECT_EQ(target->identity.content_hash, v4_hash);
        } else if (tile.key == tiles[1]) {
            EXPECT_NE(target->identity.content_hash, v5_hash);
            const auto& bound = target->water_bound;
            if (!bound)
                FAIL() << "Missing water bound for tile " << i;
            EXPECT_FALSE(bound->known_dry);
            EXPECT_FLOAT_EQ(bound->max_y, 5.0f);
        }
    }
}

TEST_F(LiveLadderWater, ExplicitCaptureIncludesMinorDriftAndRefusedReadPreservesServing) {
    const auto serial = producer->capture_status().serving_serial;
    ASSERT_NO_FATAL_FAILURE(StepWater(2));
    ASSERT_FALSE(producer->needs_capture_boundary());
    // Re-requesting the serving keys is dropped as settled, so ask the producer
    // for an explicit capture of the same window instead.
    FarVolumeTileKey volume;
    Save::AuthorityWindow window;
    ASSERT_TRUE(ToFarVolumeTileKey(keys[0], volume));
    ASSERT_TRUE(Producer::source_window(volume, window));
    ASSERT_TRUE(producer->request_capture(std::span{&window, 1}));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Source);
    jobs.io_executor().shutdown();
    for (unsigned i = 0; i < 64 && controller.phase() == Controller::Phase::Source; ++i)
        controller.Pump(++frame);
    ASSERT_EQ(controller.phase(), Controller::Phase::Planning);
    ASSERT_EQ(producer->capture()->serial, serial + 1);
    EXPECT_EQ(producer->capture()->published.front().depth.front(), 1002);
    jobs.io_executor().startup();
    ASSERT_NO_FATAL_FAILURE(FinishWarmup());

    const auto path = Save::region_file_path(root, 0, 0);
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << "partial";
    ASSERT_NO_FATAL_FAILURE(StepWater(100));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Source);
    jobs.io_executor().shutdown();
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::CommittedReadRefused);
    EXPECT_EQ(producer->capture_progress().reads, 1u);
    EXPECT_GT(controller.work().source_read_bytes, 0u);
    EXPECT_EQ(controller.work().source_read_bytes, producer->capture_progress().compressed_bytes);
    EXPECT_EQ(producer->capture_status().serving_serial, serial + 1);
}

TEST_F(LiveLadderWater, SaveFenceCancelsReadWaitingForSnapshotOwnership) {
    ASSERT_NO_FATAL_FAILURE(StepWater(100));
    std::latch locked(1);
    std::promise<void> resume;
    auto writer = std::async(std::launch::async, [&] {
        const Persistence::detail::SnapshotWriteOwnership ownership;
        locked.count_down();
        // Release the lock even on a broken fence so the test reports a failure.
        return resume.get_future().wait_for(std::chrono::seconds(5));
    });
    locked.wait();
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Source);
    while (!Save::waiting_save_writers() &&
           writer.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        std::this_thread::yield();
    EXPECT_EQ(Save::waiting_save_writers(), 1u);
    producer->fence_source_reads(true);
    resume.set_value();
    EXPECT_EQ(writer.get(), std::future_status::ready);
    jobs.io_executor().shutdown();
    producer->fence_source_reads(false);
    EXPECT_EQ(producer->capture_progress().reads, 0u);
    // The cancelled task cannot satisfy this retry with stale evidence.
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Source);
    EXPECT_EQ(producer->capture_progress().reads, 0u);
    jobs.io_executor().startup();
    ASSERT_NO_FATAL_FAILURE(FinishWarmup());
    EXPECT_EQ(producer->capture_progress().reads, 1u);
}

TEST_F(LiveLadderWater, IoBackpressureNeverRunsReadsInlineOrResetsDeadline) {
    jobs.io_executor().shutdown();
    ASSERT_NO_FATAL_FAILURE(StepWater(100));
    const auto serial = producer->capture_status().serving_serial;
    for (unsigned i = 0; i < 3; ++i) {
        EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Source);
        EXPECT_EQ(producer->capture_progress().operations, 1u);
        EXPECT_EQ(producer->capture_progress().reads, 0u);
    }
    ticks += limits.refresh_ticks * probes_per_ms;
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::DeadlineExceeded);
    EXPECT_EQ(producer->capture_status().serving_serial, serial);
}

TEST_F(FarWorldSessionController, DiagnosticsDiscoveryUsesTransactionAcrossSixPristineTiles) {
    limits = FarWorldSessionLimits(limits.capture.clock.now, this);
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    Plan plan(controller.SourceConfig().source.memory);
    const std::array<FarTileKey, 6> wanted{
        {{1, 0, 0}, {1, 1, 0}, {1, 2, 0}, {1, 3, 0}, {1, 4, 0}, {1, 5, 0}}};
    ASSERT_EQ(plan.SetWanted(wanted), Plan::Error::None);
    ASSERT_NO_FATAL_FAILURE(CaptureDiscoverySource(plan));
    FarFrozenCaptureWork transaction(limits.transaction_samples);
    // Existing transaction work must survive Start and both completion and cancel.
    ASSERT_TRUE(transaction.ChargeHeight());
    ASSERT_TRUE(transaction.ChargeDensity());
    ASSERT_TRUE(transaction.ChargeWater());
    auto sampling = limits.sampling;
    sampling.work = &transaction;
    const Plan::Limits planning{limits.tiles, limits.planning_operations, limits.rendering.spans};
    ASSERT_TRUE(plan.Start(producer, world, policy, sampling, planning).ok());
    const auto result = FinishDiscovery(plan);
    ASSERT_TRUE(result.ok()) << static_cast<int>(result.source.capture);
    ASSERT_TRUE(result.complete);
    const auto accepted = plan.accepted();
    ASSERT_NE(accepted, nullptr);
    EXPECT_EQ(accepted->tiles.size(), wanted.size());
    constexpr std::uint64_t water_per_tile = 4u * 131u * 131u;
    constexpr std::uint64_t height_per_tile = 131u * 131u + 129u * 129u;
    const auto counts = transaction.counts();
    EXPECT_EQ(counts.water, 1u + wanted.size() * water_per_tile);
    EXPECT_EQ(counts.height, 1u + wanted.size() * height_per_tile);
    EXPECT_EQ(counts.density, 1u);
    EXPECT_GT(counts.water, sampling.max_water_samples);
    plan.Cancel();
    EXPECT_EQ(transaction.counts().water, counts.water);
    EXPECT_FALSE(producer->frozen_active());
}

TEST_F(FarWorldSessionController, DiagnosticsDiscoveryRetainsTileAndTransactionCaps) {
    limits = FarWorldSessionLimits(limits.capture.clock.now, this);
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    Plan plan(controller.SourceConfig().source.memory);
    const std::array<FarTileKey, 6> wanted{
        {{1, 0, 0}, {1, 1, 0}, {1, 2, 0}, {1, 3, 0}, {1, 4, 0}, {1, 5, 0}}};
    ASSERT_EQ(plan.SetWanted(wanted), Plan::Error::None);
    ASSERT_NO_FATAL_FAILURE(CaptureDiscoverySource(plan));
    constexpr std::uint64_t water_per_tile = 4u * 131u * 131u;
    constexpr std::uint64_t height_per_tile = 131u * 131u + 129u * 129u;
    const Plan::Limits planning{limits.tiles, limits.planning_operations, limits.rendering.spans};
    const FarFrozenCaptureWork::Counts exact{
        wanted.size() * height_per_tile, 0, wanted.size() * water_per_tile};
    FarFrozenCaptureWork full(exact);
    auto sampling = limits.sampling;
    sampling.max_height_samples = height_per_tile;
    sampling.max_water_samples = water_per_tile;
    sampling.work = &full;
    ASSERT_TRUE(plan.Start(producer, world, policy, sampling, planning).ok());
    const auto complete = FinishDiscovery(plan);
    ASSERT_TRUE(complete.ok());
    ASSERT_TRUE(complete.complete);
    EXPECT_EQ(full.counts().height, exact.height);
    EXPECT_EQ(full.counts().water, exact.water);
    const auto accepted = plan.accepted();
    ASSERT_NE(accepted, nullptr);
    // Both kinds must refuse one sample below either the tile or transaction
    // boundary. Discovery never charges density; its zero allowance is valid.
    for (const bool height : {false, true}) {
        for (const bool per_tile : {false, true}) {
            SCOPED_TRACE(testing::Message() << "height=" << height << " tile=" << per_tile);
            auto caps = exact;
            auto bounded = limits.sampling;
            if (per_tile) {
                if (height) {
                    bounded.max_height_samples = height_per_tile - 1;
                } else {
                    bounded.max_water_samples = water_per_tile - 1;
                }
            } else if (height) {
                --caps.height;
            } else {
                --caps.water;
            }
            FarFrozenCaptureWork transaction(caps);
            bounded.work = &transaction;
            ASSERT_TRUE(plan.Start(producer, world, policy, bounded, planning).ok());
            const auto result = FinishDiscovery(plan);
            EXPECT_EQ(result.error, Plan::Error::SourceRefused);
            EXPECT_EQ(result.source.capture, FarFrozenCaptureError::WorkLimit);
            EXPECT_EQ(plan.accepted(), accepted);
            EXPECT_FALSE(plan.active());
            EXPECT_FALSE(producer->frozen_active());
            const auto counts = transaction.counts();
            EXPECT_EQ(counts.density, 0u);
            if (height) {
                EXPECT_EQ(counts.height, per_tile ? height_per_tile - 1 : caps.height);
            } else {
                EXPECT_EQ(counts.water, per_tile ? water_per_tile - 1 : caps.water);
            }
        }
    }
}

TEST_F(FarWorldSessionController, DiagnosticsDiscoveryChecksParentDeadlineAndEmptyWanted) {
    limits = FarWorldSessionLimits(limits.capture.clock.now, this);
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    Plan plan(controller.SourceConfig().source.memory);
    ASSERT_EQ(plan.SetWanted(keys), Plan::Error::None);
    ASSERT_NO_FATAL_FAILURE(CaptureDiscoverySource(plan));
    const Plan::Limits planning{limits.tiles, limits.planning_operations, limits.rendering.spans};
    FarFrozenCaptureWork transaction(
        limits.transaction_samples, nullptr, {limits.capture.clock.now, this, ticks + 1});
    auto sampling = limits.sampling;
    sampling.work = &transaction;
    ASSERT_TRUE(plan.Start(producer, world, policy, sampling, planning).ok());
    ++ticks;
    const auto expired = FinishDiscovery(plan);
    EXPECT_EQ(expired.error, Plan::Error::SourceRefused);
    EXPECT_EQ(expired.source.capture, FarFrozenCaptureError::DeadlineExceeded);
    EXPECT_EQ(plan.accepted(), nullptr);
    EXPECT_EQ(transaction.counts().height, 0u);
    EXPECT_EQ(transaction.counts().water, 0u);
    ASSERT_EQ(plan.SetWanted(std::span<const FarTileKey>{}), Plan::Error::None);
    FarFrozenCaptureWork empty({0, 0, 0});
    sampling.work = &empty;
    ASSERT_TRUE(plan.Start(producer, world, policy, sampling, planning).ok());
    ASSERT_TRUE(FinishDiscovery(plan).complete);
    const auto accepted = plan.accepted();
    ASSERT_NE(accepted, nullptr);
    EXPECT_TRUE(accepted->tiles.empty());
    EXPECT_EQ(empty.counts().height, 0u);
    EXPECT_EQ(empty.counts().density, 0u);
    EXPECT_EQ(empty.counts().water, 0u);
}

TEST_F(FarWorldSessionController, DiagnosticsIndexAdmitsStreamingMembershipWithinPoolBudget) {
    auto profile = FarWorldSessionLimits(limits.capture.clock.now, this);
    ASSERT_TRUE(profile.Complete());
    const auto budget = profile.rendering.budgets.bytes.back();
    auto pool = std::make_shared<FarVolumeMemoryPool>(budget);
    profile.source.memory = pool;
    {
        Producer diagnostics(profile.source);
        // Full ceiling, including spare-node storage, must use less than a quarter
        // of the 256 MiB diagnostics pool (64 MiB).
        EXPECT_LT(pool->used(), budget / 4);
        RecordProperty("diagnostics_index_pool_bytes", std::to_string(pool->used()));
        Systems::SHIELD_WorldSystem membership_world(
            nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
        for (int x = 0; x < 600; ++x) {
            auto chunk = std::make_shared<Chunk>(IVec3{x, 0, 0});
            chunk->heightmap_data.resize((CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1));
            chunk->mark_voxel_data_dirty();
            chunk->set_state(ChunkState::Idle);
            ASSERT_TRUE(membership_world.adopt_streamed_chunk(chunk));
        }
        auto legacy_limits = profile.source;
        legacy_limits.index_records = Producer::kSlots;
        Producer legacy(legacy_limits);
        EXPECT_FALSE(membership_world.set_far_world_authority_changes(legacy.changes()));
        const auto admitted_bytes = pool->used();
        ASSERT_TRUE(membership_world.set_far_world_authority_changes(diagnostics.changes()));
        EXPECT_EQ(pool->used(), admitted_bytes); // Attachment cannot allocate index nodes.
        ASSERT_TRUE(membership_world.set_far_world_authority_changes(nullptr));
    }
    EXPECT_EQ(pool->used(), 0u);
}

TEST_F(FarWorldSessionController, DiagnosticsProfileIsCompleteAndFinite) {
    const auto profile = FarWorldSessionLimits(limits.capture.clock.now, this);
    EXPECT_TRUE(profile.Complete());
    EXPECT_FALSE(FarWorldSessionLimits(nullptr).Complete());
    const auto& read = profile.capture.read;
    for (const auto value : {std::uint64_t(profile.source.index_records),
                             profile.source.copy_bytes,
                             profile.source.query_columns,
                             read.members,
                             read.records,
                             read.headers,
                             read.probes,
                             read.compressed_member_bytes,
                             read.compressed_total_bytes,
                             read.decoded_member_bytes,
                             read.decoded_total_bytes,
                             read.control_bytes,
                             std::uint64_t(profile.capture.deadline_frames),
                             profile.capture.clock.max_ticks,
                             std::uint64_t(profile.sampling.max_regions),
                             profile.sampling.max_height_samples,
                             profile.sampling.max_density_samples,
                             profile.sampling.max_water_samples,
                             profile.sampling.max_bytes,
                             profile.transaction_samples.height,
                             profile.transaction_samples.density,
                             profile.transaction_samples.water,
                             std::uint64_t(profile.tiles),
                             profile.planning_operations,
                             profile.admission_operations,
                             profile.operations_per_pump,
                             profile.warmup_operations_per_pump,
                             profile.refresh_ticks,
                             profile.ticks_per_second,
                             std::uint64_t(profile.refresh_frames)}) {
        EXPECT_GT(value, 0u);
        EXPECT_LT(value, std::numeric_limits<std::uint64_t>::max());
    }
    EXPECT_EQ(profile.source.query_columns, 300'000u);
    EXPECT_EQ(profile.source.copy_bytes, 4u * 1024u * 1024u);
    EXPECT_GE(profile.source.index_records, kStreamingMaxActiveChunks + kMaxParkedChunks);
    EXPECT_EQ(profile.source.index_records, Producer::kMaxIndexRecords);
    EXPECT_GT(profile.source.index_records, Producer::kSlots);
    auto excessive = profile;
    excessive.source.index_records = Producer::kMaxIndexRecords + 1;
    EXPECT_FALSE(excessive.Complete());
    excessive = profile;
    excessive.tiles = Producer::kSlots + 1;
    EXPECT_FALSE(excessive.Complete());
    EXPECT_EQ(read.members, 512u);
    EXPECT_EQ(read.records, 512u);
    EXPECT_EQ(read.headers, 8192u);
    EXPECT_EQ(read.probes, 8192u);
    EXPECT_EQ(read.compressed_member_bytes, 64u * 1024u * 1024u);
    EXPECT_EQ(read.decoded_member_bytes, 128u * 1024u * 1024u);
    EXPECT_EQ(read.control_bytes, 128u * 1024u);
    EXPECT_EQ(profile.tiles, 512u);
    EXPECT_EQ(profile.operations_per_pump, 32'768u);
    EXPECT_EQ(profile.ticks_per_second, 1000u);
    EXPECT_GE(profile.transaction_samples.height, 4ull * 10'171'800);
    EXPECT_GE(profile.transaction_samples.density, 4ull * 261'945'504);
    EXPECT_GE(profile.transaction_samples.water, 4ull * 16'474'560);
    EXPECT_GE(profile.planning_operations, 4ull * 4'058'282);
    EXPECT_GE(profile.admission_operations, 4ull * 204'655'998);
    EXPECT_GE(read.compressed_total_bytes, 4ull * 90 * 1024 * 1024);
    EXPECT_GE(read.decoded_total_bytes, 4ull * 90 * 1024 * 1024);
    EXPECT_GE(profile.refresh_frames, 4u * 6371);
    EXPECT_GE(profile.capture.deadline_frames, 4u * 6371);
    EXPECT_GE(profile.capture.clock.max_ticks, 4ull * 2000);
    EXPECT_GE(profile.refresh_ticks, 4ull * 30'000);
    EXPECT_FALSE(profile.source.memory);
    EXPECT_EQ(profile.sampling.work, nullptr);
    EXPECT_EQ(profile.sampling.deadline.now, nullptr);
    const auto rendering = FarWorldDevelopmentLimits();
    EXPECT_TRUE(profile.rendering.Complete());
    // Session pools need room for serving/target overlap. Fixture-only
    // limits have no frozen session sets.
    constexpr std::array<std::uint64_t, kFarTierCount> session_mib{1152, 768, 512, 448, 512};
    EXPECT_EQ(profile.rendering.residency.entry_slots, rendering.residency.entry_slots);
    EXPECT_EQ(profile.rendering.frame.builds, rendering.frame.builds);
    EXPECT_EQ(profile.rendering.frame.uploads, rendering.frame.uploads);
    EXPECT_EQ(profile.rendering.frame.upload_bytes, rendering.frame.upload_bytes);
    const auto finite = [](auto actual, auto expected) {
        EXPECT_EQ(actual, expected);
        EXPECT_GT(actual, 0);
        EXPECT_LT(actual, std::numeric_limits<decltype(actual)>::max());
    };
    finite(profile.rendering.max_fixture_bytes, rendering.max_fixture_bytes);
    finite(profile.rendering.build_headroom_bytes, rendering.build_headroom_bytes);
    for (std::size_t tier = 0; tier < kFarTierCount; ++tier) {
        const auto& actual = profile.rendering.residency.queues[tier];
        const auto& expected = rendering.residency.queues[tier];
        finite(profile.rendering.budgets.bytes[tier], session_mib[tier] * 1024 * 1024);
        finite(profile.rendering.residency.entry_slots[tier],
               rendering.residency.entry_slots[tier]);
        finite(actual.descriptor_slots, expected.descriptor_slots);
        finite(actual.result_slots, expected.result_slots);
        finite(actual.max_converted_bytes, expected.max_converted_bytes);
        finite(actual.compilation.authority.max_height_samples,
               expected.compilation.authority.max_height_samples);
        finite(actual.compilation.authority.max_density_samples,
               expected.compilation.authority.max_density_samples);
        finite(actual.compilation.generation.max_candidate_bricks,
               expected.compilation.generation.max_candidate_bricks);
        finite(actual.compilation.generation.max_surface_bricks,
               expected.compilation.generation.max_surface_bricks);
        finite(actual.compilation.mesh.max_cells, expected.compilation.mesh.max_cells);
        finite(actual.compilation.mesh.max_sample_evaluations,
               expected.compilation.mesh.max_sample_evaluations);
        const auto& mesh = actual.compilation.mesh;
        if (tier < 3) {
            EXPECT_GE(mesh.max_vertices, 358'959u);
            EXPECT_GE(mesh.max_indices, 2'067'522u);
            EXPECT_LE(mesh.max_vertices * sizeof(FarTileVertex) +
                          mesh.max_indices * sizeof(std::uint32_t),
                      actual.max_converted_bytes);
        } else {
            finite(mesh.max_vertices, expected.compilation.mesh.max_vertices);
            finite(mesh.max_indices, expected.compilation.mesh.max_indices);
        }
    }
    EXPECT_TRUE(std::isfinite(profile.rendering.spans.min_y));
    EXPECT_TRUE(std::isfinite(profile.rendering.spans.max_y));
    EXPECT_TRUE(std::isfinite(profile.rendering.spans.max_extent_meters));
    EXPECT_EQ(profile.rendering.spans.min_y, rendering.spans.min_y);
    EXPECT_EQ(profile.rendering.spans.max_y, rendering.spans.max_y);
    EXPECT_EQ(profile.rendering.spans.max_extent_meters, rendering.spans.max_extent_meters);
    controller.Cancel();
    EXPECT_EQ(controller.Configure(jobs, 1, policy, profile), FarWorldRefusal::None);
    EXPECT_TRUE(controller.SourceConfig().source.memory);
}

class RefreshReceipt final : public spdlog::sinks::base_sink<std::mutex> {
public:
    // A separate scoped attachment below owns the sink; this class only stores
    // the latest request and terminal lines, never the complete logging stream.
    std::string request, line;
    unsigned receipts = 0, rejections = 0;
    std::string rejection;

private:
    void sink_it_(const spdlog::details::log_msg& message) override {
        const std::string_view text(message.payload.data(), message.payload.size());
        if (text.starts_with("Far ladder refresh request:") && text.size() <= 2048)
            request.assign(text);
        if (text.starts_with("Far ladder request rejected") && text.size() <= 2048) {
            rejection.assign(text);
            ++rejections;
        }
        if (text.starts_with("Far ladder diagnostics refresh:") && text.size() <= 2048) {
            line.assign(text);
            ++receipts;
        }
    }
    void flush_() override {}
};

struct ReceiptCapture {
    const std::shared_ptr<RefreshReceipt> sink = std::make_shared<RefreshReceipt>();
    ReceiptCapture() {
        Log::GetDispatcherSink()->Attach(sink);
    }
    ~ReceiptCapture() {
        Log::GetDispatcherSink()->Detach(sink);
    }
};
void FarWorldSessionController::BindBudgetWorld(const TestSupport::HeadlessRoot& saved,
                                                Luminumbra::world::GameSession& session,
                                                const nlohmann::json& reference) {
    const auto source = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto config = luminumbra::core::SystemConfig::LoadFromRuntimeRoot(source);
    const auto preset = reference.at("preset").get<std::string>();
    if (preset != "default") {
        const auto path = std::filesystem::path("worlds/atlas/presets") / (preset + ".json");
        std::filesystem::copy_file(source / path, saved.path() / path);
    }
    session.SetRootPath(saved.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateWorld("Ladder", reference.at("seed").dump(), preset));
    const auto& system = *session.GetWorldSystem();
    ASSERT_EQ(std::to_string(ComputeTerrainParamsHash(system.get_params(), system.get_seed())),
              reference.at("content_identity").get<std::string>());
    BindSession(session, config);
}

void FarWorldSessionController::BindSession(Luminumbra::world::GameSession& session,
                                            const luminumbra::core::SystemConfig& config) {
    const auto requested =
        RequestedFarWorldMode(config.enabled(luminumbra::core::SysKey::RenderFarWorldLadder));
    ASSERT_EQ(requested, FarWorldMode::Ladder);
    const auto caves = ResolveFarWorldCaveField(
        config.param(luminumbra::core::SysParam::FarWorldCaveField, kDefaultFarWorldCaveFieldCode));
    if (!caves.has_value())
        FAIL() << "Default cave policy is missing";
    const auto& system = *session.GetWorldSystem();
    const int resolution = system.debug_water_sim_resolution();
    const auto numeric = FarVolumeNumericProfile::RawFloat;
    policy = {
        WorldFarVolumeIdentity(system, *caves, numeric, resolution), *caves, numeric, resolution};
    controller.Cancel();
    renderer.SetRequested(requested);
    renderer.SetRequestedCavePolicy(caves);
    ASSERT_EQ(controller.Configure(jobs, 1, policy, limits), FarWorldRefusal::None);
    std::string error;
    ASSERT_TRUE(session.EnableFarWorldAuthorityProducer(controller.SourceConfig(), error)) << error;
    const auto binding = session.AcquireFarWorldCaptureBinding();
    ASSERT_TRUE(binding.current());
    ASSERT_EQ(controller.Attach(binding.producer, binding.world), FarWorldRefusal::None);
}

void FarWorldSessionController::AdmitBudgetTiles(Luminumbra::world::GameSession& session,
                                                 std::span<const FarTileKey> wanted,
                                                 unsigned warmup) {
    ASSERT_TRUE(controller.Request(wanted));
    bool used_warmup_slice = false;
    for (unsigned index = 0; index < warmup; ++index) {
        ASSERT_TRUE(session.PumpFarWorldAuthorityCapture(true));
        const auto before = controller.work().admission_work;
        const auto phase = controller.Pump(++frame, /*benchmark_warmup=*/true);
        const auto work = controller.work().admission_work - before;
        EXPECT_LE(work, limits.warmup_operations_per_pump);
        used_warmup_slice = used_warmup_slice || work > limits.operations_per_pump;
        ASSERT_NE(phase, Controller::Phase::Refused)
            << "frame " << frame << " source_error=" << int(controller.failure().source)
            << " capture_error=" << int(controller.failure().capture) << " far_effective="
            << FarWorldModeName(renderer.Selection(FarWorldPurpose::World).effective)
            << " far_refusal="
            << FarWorldRefusalName(renderer.Selection(FarWorldPurpose::World).refusal);
        if (phase == Controller::Phase::Waiting)
            break;
    }
    EXPECT_TRUE(used_warmup_slice);
    const auto selected = renderer.Selection(FarWorldPurpose::World);
    EXPECT_EQ(selected.requested, FarWorldMode::Ladder);
    EXPECT_EQ(selected.effective, FarWorldMode::Ladder)
        << FarWorldRefusalName(selected.refusal) << " phase " << int(controller.phase())
        << " wanted " << wanted.size() << " admission " << controller.work().admission_work;
    EXPECT_EQ(selected.refusal, FarWorldRefusal::None);
    ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
}

void FarWorldSessionController::CheckWarmupCapacity(std::size_t wanted_tiles, unsigned warmup) {
    // Check full-window capacity even in the short test. These operation
    // counts come from the reference capture, independent of host speed.
    ASSERT_LE(wanted_tiles, limits.tiles);
    constexpr std::uint64_t planning = 3'934'954, admission = 230'942'037;
    const auto slice = limits.warmup_operations_per_pump;
    ASSERT_NE(slice, 0u);
    const auto pumps = 1 + (planning + slice - 1) / slice + (admission + slice - 1) / slice;
    ASSERT_LT(pumps, warmup);
    constexpr std::array<std::uint64_t, kFarTierCount> retained{
        526'767'088, 291'730'032, 182'997'936, 130'279'344, 117'128'728};
    for (std::size_t tier = 0; tier < retained.size(); ++tier)
        EXPECT_GT(limits.rendering.budgets.bytes[tier],
                  2 * retained[tier] + limits.rendering.build_headroom_bytes);
}

void FarWorldSessionController::RecordColdAcceptance(
    const Luminumbra::Client::Measurement::FarBudgetObservation& first_observation,
    std::chrono::steady_clock::time_point start) {
    // Include source, planning and admission in the same cold window.
    // A generation change on first acceptance starts a separate edit bake.
    const double elapsed =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    RecordProperty("first_accepted_ms", std::to_string(elapsed));
    RecordProperty("first_accepted_frame", std::to_string(frame));
    Client::Measurement::FarBudgetMeasurement cold(1);
    auto first = first_observation;
    first.render_frame = 1;
    ASSERT_TRUE(cold.record(first, elapsed, elapsed));
    EXPECT_FALSE(cold.frames().front().timed_out) << elapsed << " ms";
}

void FarWorldSessionController::DrainBudgetBuilds(std::span<const FarTileKey> wanted,
                                                  unsigned warmup,
                                                  bool full,
                                                  std::chrono::steady_clock::time_point start,
                                                  BuildTotals& totals) {
    // Drain the real builds, including every tier in the full preset run.
    const auto pool = renderer.SessionMemoryPool(2);
    ASSERT_TRUE(pool);
    for (std::size_t pass = 0; pass <= wanted.size(); ++pass) {
        // Model the last two V2 workers sharing scratch after 22 uploads.
        // The isolated retry must still fit alongside all 23 native uploads.
        FarVolumeMemoryLease overlap(*pool);
        if (!full && pass >= 2) {
            constexpr auto source_and_controls = 288'435'632u;
            const auto available = pool->limit() - source_and_controls;
            const auto scratch =
                pass == 2 ? (available - 235'168'836u) / 2 : available - 245'802'336u;
            ASSERT_GE(pool->limit() - pool->used(), scratch);
            ASSERT_TRUE(overlap.TryCharge(pool->limit() - pool->used() - scratch));
        }
        ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
        const auto& snapshot = renderer.Diagnostic();
        const auto observation = Client::Measurement::ProjectFarBudget(snapshot);
        if (pass == 0) {
            ASSERT_TRUE(observation.accepted);
            EXPECT_LE(frame, warmup);
            if (full) {
                ASSERT_NO_FATAL_FAILURE(RecordColdAcceptance(observation, start));
            }
        }
        const auto work = observation.tiers[1].work;
        totals.dispatched += work.dispatched;
        totals.completed += work.completed;
        totals.rejected += work.rejected;
        totals.uploaded += work.uploaded;
        for (std::size_t tier = 0; tier < snapshot.tiers.size(); ++tier)
            EXPECT_EQ(snapshot.tiers[tier].resident.request_rejected, 0u) << "T" << tier + 1;
        if (controller.Pump(frame, /*benchmark_warmup=*/true) == Controller::Phase::Complete)
            break;
        if (!Client::Measurement::LadderBuildsPending(snapshot))
            break;
        jobs.shutdown();
        jobs.startup(2);
    }
}

// The short test keeps the near cave tile, the T2 tile that exhausted the
// native pool under overlap, and one tile per tier. The full run keeps all.
void ReduceToNearBudgetTiles(std::vector<FarTileKey>& wanted) {
    std::erase_if(wanted, [](const auto& key) {
        if (key == FarTileKey{2, -3, -1})
            return false;
        return key.tier == kFarTierCount ? key.tx != -2 || key.tz != -2
                                         : key.tx != -1 || key.tz != -3;
    });
}

void CheckReceiptSamples(const std::string& line, std::string_view field, std::uint64_t bound) {
    const auto offset = line.find(field);
    ASSERT_NE(offset, std::string::npos);
    const auto samples = std::stoull(line.substr(offset + field.size()));
    EXPECT_GT(samples, 0u);
    EXPECT_LE(samples, bound) << line;
}

// A loading screen without vsync can draw thousands of frames while the workers bake. Those
// frames must not run into the frame limit of a refresh (#2979).
TEST_F(FarWorldSessionController, WaitingForWorkersDoesNotSpendTheFrameLimit) {
    TestSupport::HeadlessRoot saved;
    Luminumbra::world::GameSession session;
    // Destroyed before the session, so that a failed check frees the waiting worker.
    std::promise<void> release;
    const auto released = release.get_future().share();
    const auto config = luminumbra::core::SystemConfig::LoadFromRuntimeRoot(LUMINUMBRA_SOURCE_ROOT);
    session.ApplySystemConfig(config);
    session.SetRootPath(saved.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateWorld("Automated Test World", "424242", "default"));
    limits = FarWorldSessionLimits(limits.capture.clock.now, this);
    limits.refresh_frames = 1024;
    ASSERT_NO_FATAL_FAILURE(BindSession(session, config));
    // Far from everything that world creation has baked.
    std::vector<FarTileKey> wanted;
    ASSERT_EQ(ComputeFarWantedSet(24.0, -8.0, wanted), FarWantedError::None);
    ASSERT_TRUE(controller.Request(std::span{&wanted.back(), 1}));
    session.GetWorldSystem()->set_ground_bake_hook_for_testing([released] { released.wait(); });
    const auto pump = [&] {
        EXPECT_TRUE(session.PumpFarWorldAuthorityCapture(true));
        return controller.Pump(++frame, true, {}, /*loading=*/true);
    };
    for (unsigned i = 0; i < 512 && controller.phase() != Controller::Phase::Planning; ++i) {
        ASSERT_NE(pump(), Controller::Phase::Refused);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(controller.phase(), Controller::Phase::Planning);
    for (unsigned i = 0; i < 2 * limits.refresh_frames; ++i)
        ASSERT_EQ(pump(), Controller::Phase::Planning) << i;
    release.set_value();
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (controller.phase() == Controller::Phase::Planning &&
           std::chrono::steady_clock::now() < end) {
        ASSERT_NE(pump(), Controller::Phase::Refused);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(controller.phase(), Controller::Phase::Admission);
    controller.Cancel();
}

TEST_F(FarWorldSessionController, FreshDefaultWorldAdmitsLadderWithCaptureWater) {
    TestSupport::HeadlessRoot saved;
    Luminumbra::world::GameSession session;
    const auto config = luminumbra::core::SystemConfig::LoadFromRuntimeRoot(LUMINUMBRA_SOURCE_ROOT);
    session.ApplySystemConfig(config);
    session.SetRootPath(saved.root_string());
    session.SetJobSystem(&jobs);
    ASSERT_TRUE(session.CreateWorld("Automated Test World", "424242", "default"));
    ASSERT_TRUE(session.LoadWorldState());
    auto& system = *session.GetWorldSystem();
    const auto spawn = session.GetMetadata().spawnPoint;
    system.debug_set_streaming_radius_cap(1);
    ASSERT_TRUE(session.PrepareInitialSimulation(0, 0));
    ASSERT_TRUE(system.PrepareInitialWaterPresentationNear(spawn, 0));

    limits = FarWorldSessionLimits(limits.capture.clock.now, this);
    ASSERT_NO_FATAL_FAILURE(BindSession(session, config));

    // Timelapse waits with simulation held. The stacked spawn chunks share one
    // water column and must remain unambiguous even on a repeated preparation.
    ASSERT_TRUE(system.PrepareInitialWaterPresentationNear(
        spawn, 0, Client::InitializeTimelapseWater(false, session.ActiveRegionsEnabled())));
    system.sync_water_authority();
    // Keep the real coarse fallback covering spawn. One tile exercises source,
    // planning, admission and upload without building the entire horizon.
    std::vector<FarTileKey> wanted;
    ASSERT_EQ(ComputeFarWantedSet(spawn.x, spawn.z, wanted), FarWantedError::None);
    const auto tile = std::ranges::find_if(wanted, [&](const auto& key) {
        return key.tier == kFarTierCount && FarTileNearestDistance(key, spawn.x, spawn.z) == 0;
    });
    ASSERT_NE(tile, wanted.end());
    ASSERT_NO_FATAL_FAILURE(
        AdmitBudgetTiles(session, std::array{*tile}, Client::kWorldPresentationFrameDeadline));
    const auto binding = session.AcquireFarWorldCaptureBinding();
    ASSERT_TRUE(binding.current());
    const auto* capture = binding.producer->capture();
    ASSERT_NE(capture, nullptr);
    ASSERT_NE(capture->committed.membership, Save::AuthorityMembership::Unavailable);
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    ASSERT_LE(frame, Client::kWorldPresentationFrameDeadline);
    const auto& snapshot = renderer.Diagnostic();
    EXPECT_TRUE(snapshot.ladder_water_available);
    EXPECT_TRUE(FarWorldReportState(snapshot).coverage_settled);
    EXPECT_EQ(snapshot.serving_committed_generation, capture->committed.generation);
    controller.Cancel();
}

TEST_F(FarWorldSessionController, DefaultPresetAdmitsLadderWithinQualificationWarmup) {
    const auto source = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    std::ifstream stream(source / "tools/perf/qualification/far-budgets.json");
    const auto matrix = nlohmann::json::parse(stream);
    const auto& worlds = matrix.at("worlds");
    const auto found = std::find_if(worlds.begin(), worlds.end(), [](const auto& entry) {
        return entry.at("id") == "default";
    });
    ASSERT_NE(found, worlds.end());
    const auto& reference = *found;
    ASSERT_EQ(reference.at("preset"), "default");
    TestSupport::HeadlessRoot saved;
    Luminumbra::world::GameSession session;
    limits = FarWorldSessionLimits(limits.capture.clock.now, this);
    ASSERT_NO_FATAL_FAILURE(BindBudgetWorld(saved, session, reference));
    std::vector<FarTileKey> wanted;
    const auto& pose = reference.at("pose");
    ASSERT_EQ(ComputeFarWantedSet(pose.at("x"), pose.at("z"), wanted), FarWantedError::None);
    const auto warmup = matrix.at("warmup_frames").get<unsigned>();
    ASSERT_NO_FATAL_FAILURE(CheckWarmupCapacity(wanted.size(), warmup));
    // The near tiles at (-1, -3) exercise dense cave geometry and the
    // combined terrain/water index bound. Include the T2 tile that exhausted
    // the native pool under overlap, and the entire reference set on demand.
    const bool full = Core::ReadEnvironment("LUMINUMBRA_TEST_FULL_FAR_CAPTURE") == "1";
    if (!full) {
        ReduceToNearBudgetTiles(wanted);
        ASSERT_EQ(wanted.size(), kFarTierCount + 1);
    }
    ReceiptCapture receipt;
    const auto start = std::chrono::steady_clock::now();
    ASSERT_NO_FATAL_FAILURE(AdmitBudgetTiles(session, wanted, warmup));
    ASSERT_EQ(renderer.Selection(FarWorldPurpose::World).refusal, FarWorldRefusal::None);
    BuildTotals totals;
    ASSERT_NO_FATAL_FAILURE(DrainBudgetBuilds(wanted, warmup, full, start, totals));
    if (!full) {
        EXPECT_EQ(totals.rejected, 1u);
        EXPECT_EQ(totals.dispatched, 3u);
        EXPECT_EQ(totals.completed, 3u);
        EXPECT_EQ(totals.uploaded, 2u);
    }
    EXPECT_EQ(controller.phase(), Controller::Phase::Complete);
    EXPECT_TRUE(Client::Measurement::ProjectFarBudget(renderer.Diagnostic()).current_coverage);
    EXPECT_TRUE(renderer.Diagnostic().latest_target_ready);
    EXPECT_NE(renderer.Diagnostic().manifest_fingerprint, 0u);
    EXPECT_TRUE(FarWorldReportState(renderer.Diagnostic()).coverage_settled);
    ASSERT_EQ(receipt.sink->receipts, 1u);
    const auto& line = receipt.sink->line;
    // The same saved source is discovered and admitted exactly once. A
    // pristine node needs one density evaluation and no override probes.
    ASSERT_NO_FATAL_FAILURE(
        CheckReceiptSamples(line, "density_samples=", full ? 76'000'000u : 4'500'000u));
    ASSERT_NO_FATAL_FAILURE(
        CheckReceiptSamples(line, "height_samples=", wanted.size() * (3 * 131 * 131 + 129 * 129)));
    ASSERT_NO_FATAL_FAILURE(
        CheckReceiptSamples(line, "water_samples=", wanted.size() * 5 * 131 * 131));
    controller.Cancel();
}

TEST_F(FarWorldSessionController, LiveNearBuildsHoldWarmupAcrossCancelledRefresh) {
    using namespace Luminumbra::Client::Measurement;
    const std::array<FarTileKey, 6> wanted{
        {{1, 0, 0}, {1, 1, 0}, {2, 0, 0}, {2, 1, 0}, {4, 0, 0}, {5, 0, 0}}};
    ASSERT_NO_FATAL_FAILURE(Admit(wanted));
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    jobs.shutdown();
    jobs.startup(1);
    // Hold the sole worker while advancing a complete measurement window.
    // No elapsed time or race against the worker determines the observations.
    std::latch entered{1}, release{1};
    jobs.dispatch([&] {
        entered.count_down();
        release.wait();
    });
    entered.wait();
    const auto& snapshot = renderer.Diagnostic();
    AdvanceAndCapture();
    EXPECT_EQ(snapshot.upload.tiers[1].dispatched, 2u);
    AdvanceAndCapture();
    EXPECT_EQ(snapshot.upload.tiers[0].dispatched, 2u);
    controller.Cancel();
    bool held = true;
    for (unsigned step = 0; step < 240; ++step) {
        AdvanceAndCapture();
        held = held && LadderBuildsPending(snapshot) && !snapshot.latest_target_ready &&
               snapshot.upload.dispatched == 0 && snapshot.upload.completed == 0;
    }
    release.count_down();
    jobs.shutdown();
    EXPECT_TRUE(held);
    const auto diagnostic = FarWorldDiagnosticJson(snapshot);
    for (const auto i : {0u, 1u}) {
        EXPECT_EQ(snapshot.tiers[i].resident.building, 2u);
        EXPECT_EQ(diagnostic.at("tiers").at(i).at("stuck_building"), 2);
        EXPECT_EQ(diagnostic.at("tiers").at(i).at("oldest_building_age_frames"), 240u + i);
    }
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    EXPECT_EQ(snapshot.upload.completed, 4u);
    EXPECT_TRUE(LadderBuildsPending(snapshot)); // Two results still await upload.
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    EXPECT_FALSE(LadderBuildsPending(snapshot));
    EXPECT_TRUE(snapshot.latest_target_ready);
    EXPECT_TRUE(FarWorldReportState(snapshot).coverage_settled);
    for (const auto i : {0u, 1u}) {
        EXPECT_EQ(snapshot.tiers[i].stuck_building, 0u);
        EXPECT_EQ(snapshot.tiers[i].oldest_building_age_frames, 0u);
    }
}

TEST_F(FarWorldSessionController, InterruptedNearDispatchRecoversAfterRefreshCancellation) {
    using namespace Luminumbra::Client::Measurement;
    WorldStreamingState disk;
    Persistence::SaveTransaction transaction(root, 0, {}, Save::member_digest);
    ASSERT_TRUE(transaction.begin(nullptr));
    ASSERT_TRUE(Save{}.save_world(disk, root));
    ASSERT_TRUE(Save::finalize_indexed_envelope(root, nullptr));
    ASSERT_TRUE(transaction.commit(nullptr));
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    const std::array<FarTileKey, 6> wanted{
        {{1, 0, 0}, {2, 0, 0}, {3, 0, 0}, {3, 1, 0}, {4, 0, 0}, {5, 0, 0}}};
    ASSERT_NO_FATAL_FAILURE(Admit(wanted));
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    ASSERT_EQ(renderer.LastFrame().dispatched, 2u);
    jobs.shutdown();
    jobs.startup(1);
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    ASSERT_EQ(renderer.LastFrame().tiers[2].dispatched, 2u);
    // Drain through T3, then interrupt dispatch for the two near tiers.
    // The queue returns completed handles without ever entering the worker.
    jobs.shutdown();
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    const auto& snapshot = renderer.Diagnostic();
    ASSERT_EQ(snapshot.serving_serial, snapshot.target_serial);
    ASSERT_NE(snapshot.serving_serial, 0u);
    ASSERT_FALSE(snapshot.latest_target_ready);
    for (const auto i : {0u, 1u})
        ASSERT_EQ(snapshot.tiers[i].resident.building, 1u);
    // Model the first publication after the generation-zero cold observation.
    FarBudgetMeasurement fills(4);
    const auto record = [&](FarBudgetObservation observed) {
        observed.render_frame = fills.frames().size() + 1;
        return fills.record(observed, static_cast<double>(observed.render_frame), 1.0);
    };
    ASSERT_TRUE(record(FarBudgetObservation{.world_epoch = snapshot.world_epoch}));
    ASSERT_TRUE(record(ProjectFarBudget(snapshot)));
    EXPECT_EQ(fills.frames().back().kind, FarFillKind::EditBake);
    EXPECT_FALSE(fills.frames().back().completed_ms);
    controller.Cancel();
    jobs.startup(1);
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    const auto retry = ProjectFarBudget(snapshot);
    ASSERT_TRUE(record(retry));
    for (const auto i : {0u, 1u}) {
        EXPECT_EQ(retry.tiers[i].work.build_attempts, 1u);
        EXPECT_EQ(retry.tiers[i].work.dispatched, 1u);
        EXPECT_EQ(retry.tiers[i].observation.resident.request_rejected, 0u);
    }
    jobs.shutdown();
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    const auto final = ProjectFarBudget(snapshot);
    ASSERT_TRUE(record(final));
    EXPECT_TRUE(final.current_coverage);
    EXPECT_EQ(fills.frames().back().kind, FarFillKind::EditBake);
    EXPECT_EQ(fills.frames().back().completed_ms, 4.0);
    for (const auto i : {0u, 1u}) {
        EXPECT_EQ(final.tiers[i].work.completed, 1u);
        EXPECT_EQ(final.tiers[i].work.uploaded, 1u);
        EXPECT_EQ(final.tiers[i].observation.resident.building, 0u);
        EXPECT_TRUE(final.tiers[i].current_coverage);
    }
    EXPECT_TRUE(snapshot.latest_target_ready);
    EXPECT_TRUE(FarWorldReportState(snapshot).coverage_settled);
    EXPECT_NE(snapshot.manifest_fingerprint, 0u);
}
void CheckFarCounts(std::string_view world_id,
                    const nlohmann::json& observed,
                    const nlohmann::json& caps) {
    ASSERT_EQ(caps.size(), observed.size());
    for (const auto& [scope, counters] : observed.items()) {
        const auto& row = caps.at(scope);
        ASSERT_EQ(row.size(), counters.size()) << scope;
        for (const auto& [counter, value] : counters.items()) {
            ASSERT_TRUE(row.contains(counter) && row.at(counter).is_number_unsigned())
                << scope << " " << counter;
            const auto limit = row.at(counter).get<std::uint64_t>();
            EXPECT_LE(value.get<std::uint64_t>(), limit)
                << world_id << " " << scope << " " << counter << " measured=" << value
                << " limit=" << limit;
        }
    }
}

TEST(FarBudgetGate, InclusiveLimitAndLoweredCounter) {
    const nlohmann::json observed = {{"V3", {{"uploads", 1u}}}};
    auto caps = observed;
    CheckFarCounts("edited", observed, caps);
    caps["V3"]["uploads"] = 0u;
    EXPECT_NONFATAL_FAILURE(CheckFarCounts("edited", observed, caps),
                            "edited V3 uploads measured=1 limit=0");
}

class FarBudgetCounts : public FarWorldSessionController,
                        public testing::WithParamInterface<const char*> {};

TEST_P(FarBudgetCounts, HeadlessMatrix) {
    const auto source = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    std::ifstream stream(source / "tools/perf/qualification/far-budgets.json");
    const auto matrix = nlohmann::json::parse(stream);
    const auto& worlds = matrix.at("worlds");
    const auto found = std::find_if(worlds.begin(), worlds.end(), [](const auto& entry) {
        return entry.at("id") == GetParam();
    });
    ASSERT_NE(found, worlds.end());
    const auto& spec = *found;
    std::ifstream script(source / spec.at("script").get<std::string>());
    const auto traversal = Client::Measurement::Traversal::read(script);
    ASSERT_EQ(traversal.contentIdentity, spec.at("content_identity").get<std::string>());
    const auto& pose = spec.at("pose");
    const std::array<double, 3> camera{pose.at("x"), pose.at("y"), pose.at("z")};

    // Evaluate the entire wanted set, including overlap, at every matrix pose.
    std::vector<FarTileKey> wanted;
    std::array<std::size_t, kFarTierCount> records{};
    for (int tick = -1; tick <= traversal.expectedTicks; ++tick) {
        const auto position = tick < 0 ? camera : traversal.sample(tick).position;
        ASSERT_EQ(ComputeFarWantedSet(position[0], position[2], wanted), FarWantedError::None);
        std::array<std::size_t, kFarTierCount> counts{};
        for (const auto& key : wanted)
            ++counts.at(key.tier - 1);
        for (std::size_t i = 0; i < counts.size(); ++i)
            records[i] = std::max(records[i], counts[i]);
    }

    TestSupport::HeadlessRoot saved;
    Luminumbra::world::GameSession session;
    limits = FarWorldSessionLimits(limits.capture.clock.now, this);
    // Dense tiles exceed the development mesh limits before we can count
    // uploads and draws. Only the headless probe needs this geometry capacity.
    for (auto& queue : limits.rendering.residency.queues) {
        queue.compilation.mesh.max_vertices = 524'288;
        queue.compilation.mesh.max_indices = 4'194'304;
    }
    ASSERT_NO_FATAL_FAILURE(BindBudgetWorld(saved, session, spec));
    auto& system = *session.GetWorldSystem();
    for (const auto& action : traversal.actions) {
        const Vec3 point(action.position[0], action.position[1], action.position[2]);
        const auto radius = static_cast<float>(action.radius);
        ASSERT_TRUE(system.PrepareTerrainVoxelEdit(point, radius));
        const auto modified =
            system.EditTerrainVoxel(point, radius, action.name == "fill", nullptr);
        // Tick-zero cave setup can dig through existing air.
        ASSERT_TRUE(action.tick == 0 || modified > 0) << action.tick;
    }

    // One full tile per tier covers the cave opening and the pit/ridge recipe.
    // Run one cold refresh and drain every dispatch before the next frame.
    std::array<FarTileKey, kFarTierCount> tiles{};
    for (std::size_t i = 0; i < tiles.size(); ++i)
        tiles[i] = {static_cast<std::uint8_t>(i + 1), 0, 0};
    const auto warmup = matrix.at("warmup_frames").get<unsigned>();
    ASSERT_NO_FATAL_FAILURE(AdmitBudgetTiles(session, tiles, warmup));
    const auto binding = session.AcquireFarWorldCaptureBinding();
    ASSERT_TRUE(binding.current());
    const auto progress = binding.producer->capture_progress();
    EXPECT_EQ(progress.reads, tiles.size());
    EXPECT_EQ(progress.io_batches,
              (tiles.size() + Producer::kReadBatchWindows - 1) / Producer::kReadBatchWindows);
    const auto copied = binding.producer->counters().copied_records;
    ASSERT_EQ(copied > 0, !traversal.actions.empty());
    const auto& work = controller.work();
    nlohmann::json observed;
    observed["refresh"] = {{"source_operations", binding.producer->capture_progress().operations},
                           {"planning_operations", work.capture_work},
                           {"admission_operations", work.admission_work},
                           {"copied_records", copied}};
    std::array<FarVolumeTierWork, kFarTierCount> totals{};
    while (frame < warmup && controller.phase() == Controller::Phase::Waiting) {
        ASSERT_TRUE(renderer.PrepareFrame(++frame, camera));
        jobs.shutdown();
        jobs.startup(1);
        const auto& result = renderer.LastFrame();
        ASSERT_FALSE(result.horizon_refused);
        for (std::size_t i = 0; i < totals.size(); ++i) {
            ASSERT_EQ(result.tiers[i].rejected, 0u) << GetParam() << " V" << i + 1;
            totals[i].build_attempts += result.tiers[i].build_attempts;
            totals[i].upload_attempts += result.tiers[i].upload_attempts;
            totals[i].upload_bytes += result.tiers[i].upload_bytes;
        }
        controller.Pump(frame);
    }
    ASSERT_EQ(controller.phase(), Controller::Phase::Complete);
    renderer.BeginLiveOwnership(frame);
    ASSERT_TRUE(renderer.FinishLiveOwnership());
    const auto submitted = renderer.Submit(camera, [](const auto&) { return true; });
    ASSERT_EQ(submitted.refused, 0u);
    renderer.CaptureDiagnostic(renderer.Selection(FarWorldPurpose::World),
                               frame,
                               camera,
                               kFarPlaneMeters,
                               true,
                               submitted.draws,
                               submitted.indices);
    const auto snapshot = Client::Measurement::ProjectFarBudget(renderer.Diagnostic());
    ASSERT_TRUE(snapshot.accepted);
    ASSERT_TRUE(snapshot.current_coverage);
    for (std::size_t i = 0; i < totals.size(); ++i) {
        const auto& tier = snapshot.tiers[i].observation;
        SCOPED_TRACE("V" + std::to_string(i + 1));
        ASSERT_GT(records[i], 0u);
        ASSERT_GT(tier.resident.memory.peak_total, 0u);
        ASSERT_GT(totals[i].build_attempts, 0u);
        ASSERT_GT(totals[i].upload_attempts, 0u);
        ASSERT_GT(totals[i].upload_bytes, 0u);
        ASSERT_GT(tier.draws, 0u);
        ASSERT_GT(tier.indices, 0u);
        observed["V" + std::to_string(i + 1)] = {
            {"wanted_records", records[i]},
            {"reservation_operations", renderer.SessionMemoryPool(i + 1)->attempts()},
            {"resident_bytes", tier.resident.memory.peak_total},
            {"builds", totals[i].build_attempts},
            {"uploads", totals[i].upload_attempts},
            {"upload_bytes", totals[i].upload_bytes},
            {"draws", tier.draws},
            {"indices", tier.indices}};
    }
    controller.Cancel();
    std::cout << "far-counts " << GetParam() << " " << observed.dump() << '\n';
    std::ifstream input(source / "tools/perf/qualification/far-counts.json");
    ASSERT_TRUE(input) << "Missing far-counts.json";
    const auto profile = nlohmann::json::parse(input);
    ASSERT_EQ(profile.at("schema"), "luminumbra.far_count_budgets.v1");
    ASSERT_EQ(profile.at("status"), "reviewed");
    CheckFarCounts(GetParam(), observed, profile.at("limits"));
}

INSTANTIATE_TEST_SUITE_P(BudgetWorlds,
                         FarBudgetCounts,
                         testing::Values("default", "mountains", "cave-dense", "edited"));

TEST_F(FarWorldSessionController, SavedBindingBecomesEffectiveLadder) {
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).effective, FarWorldMode::Legacy);
    ASSERT_NO_FATAL_FAILURE(Admit());
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    EXPECT_EQ(controller.phase(), Controller::Phase::Complete);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).effective, FarWorldMode::Ladder);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::Preview).effective, FarWorldMode::Legacy);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::OffscreenPreview).effective,
              FarWorldMode::Legacy);
    renderer.SetRequested(FarWorldMode::Legacy);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).effective, FarWorldMode::Legacy);
}

TEST_F(FarWorldSessionController, FailedOpenResumesAndSuccessfulSwapCancels) {
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    const auto* source = producer->capture();
    const auto serial = producer->capture_status().serving_serial;
    producer->fence_source_reads(true);
    // The host suspends controller pumps during a fallible open. Refusal resumes
    // the same binding before the next render; it does not cancel accepted state.
    EXPECT_EQ(controller.phase(), Controller::Phase::Planning);
    producer->fence_source_reads(false);
    ASSERT_NO_FATAL_FAILURE(Admit());
    EXPECT_EQ(producer->capture(), source);
    EXPECT_EQ(producer->capture_status().serving_serial, serial);
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    const std::array<FarTileKey, 1> moved{{{5, 1, 0}}};
    ASSERT_TRUE(controller.Request(moved));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    ASSERT_TRUE(producer->frozen_active());
    producer->retire(); // successful session adoption retires the previous epoch
    controller.Cancel();
    renderer.PrepareWorldSwap();
    EXPECT_FALSE(producer->frozen_active());
    EXPECT_EQ(producer->capture(), nullptr);
    EXPECT_EQ(controller.phase(), Controller::Phase::Idle);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).effective, FarWorldMode::Legacy);
    EXPECT_EQ(renderer.SessionDiagnostic(), nullptr);
}

// A published, wet LOD0 column inside the V5 source window. Each live regional
// step adds 2 mm, enough to advance the mesh cadence without moving the camera.
struct BenchmarkWater {
    explicit BenchmarkWater(JobSystem& jobs)
        : streaming(&jobs, nullptr, Test::SyntheticTerrainParams(), 1337)
        , water(&jobs, &streaming) {
        streaming.SetWaterSystem(&water);
        water.SetSimResolution(4);
        water.SetRegionalScheduling(true);
        water.SetHydrology(true, 2, 0);
        column->water_depth_mm.assign(16, 1000);
        column->water_bed_mm.assign(16, 4000);
        column->water_sim_terrain_height.assign(16, 4.0f);
        column->water_level_data.assign(16, 5.0f);
        column->water_rest_level.assign(16, 4.0f);
        column->current_lod.store(0);
        column->set_state(ChunkState::Ready);
        EXPECT_TRUE(streaming.adopt_streamed_chunk(column));
        World::MarchingCubes::GenerateWaterMesh(water, streaming, *column);
        Stream(false);
    }

    void Step(bool measuring, bool traversal = false) {
        const bool advance = Client::Measurement::frame_simulation_enabled(
            false, traversal, !traversal, measuring, false, 1.0f);
        if (advance) {
            const std::array anchors{Vec3{8, 5, 8}};
            const auto schedule = ledger.schedule(world::WorldClock(ledger.tick() + 1),
                                                  std::optional<std::span<const Vec3>>(anchors));
            std::vector<world::RegionWork> completed;
            water.UpdateRegional(registry, std::array{column}, ledger, schedule, completed);
        }
        Stream(advance);
    }

    void Stream(bool advance) {
        // Empty anchors keep just the adopted resident. Always run streaming,
        // including on held frames, and observe dispatch before the worker drain.
        streaming.update(registry, std::vector<Vec3>{}, nullptr, advance);
        streaming.wait_for_streaming_jobs();
    }

    Systems::SHIELD_WorldSystem streaming;
    Systems::WaterSystem water;
    entt::registry registry;
    world::ActiveRegionLedger ledger;
    std::shared_ptr<Chunk> column = TestSupport::SchedulerChunk(0, 4);
};

TEST_F(FarWorldSessionController, FixedCameraGenerationDoesNotRearmCompletedRefresh) {
    ReceiptCapture capture;
    ASSERT_NO_FATAL_FAILURE(WarmupWithStreaming());
    EXPECT_FALSE(producer->needs_capture_boundary());
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Complete);
    EXPECT_EQ(producer->capture_status().serving_serial, 1u);
    controller.Cancel();
    EXPECT_EQ(capture.sink->receipts, 1u);
    EXPECT_NE(capture.sink->line.find("reason=initial"), std::string::npos);
}

TEST_F(FarWorldSessionController, FixedCameraBenchmarkKeepsServingTargetThroughReport) {
    using namespace Client::Measurement;
    ASSERT_NO_FATAL_FAILURE(WarmupWithStreaming());
    // The first measured pump consumes the final warmup build diagnostic.
    // Check the benchmark projection, including its private admission veto.
    for (unsigned sample = 400; sample <= 640; ++sample) {
        SCOPED_TRACE(sample);
        if (sample > 400) {
            controller.Pump(++frame);
            ASSERT_TRUE(renderer.PrepareFrame(frame, {}));
        }
        renderer.CaptureDiagnostic(
            renderer.Selection(FarWorldPurpose::World), frame, {}, kFarPlaneMeters, true, 0, 0);
        const auto& snapshot = renderer.Diagnostic();
        ASSERT_TRUE(snapshot.latest_target_ready);
        FarFrameSample row;
        row.coverage_settled = FarWorldReportState(snapshot).coverage_settled;
        capture_far_world_authority(
            row, snapshot, renderer.AdmissionStatus() == FarHandoffAdmissionStatus::Pending);
        ASSERT_EQ(row.target_serial, 1u);
        ASSERT_EQ(row.serving_serial, row.target_serial);
        ASSERT_TRUE(row.latest_target_ready && row.coverage_settled)
            << "pending=" << (renderer.AdmissionStatus() == FarHandoffAdmissionStatus::Pending)
            << " planning=" << controller.work().capture_work
            << " admission=" << controller.work().admission_work;
    }
}

TEST_F(FarWorldSessionController, FixedCameraMeasuredPumpsSpendNoPreparationOperations) {
    ASSERT_NO_FATAL_FAILURE(WarmupWithStreaming());
    const auto finished = controller.work();
    for (unsigned sample = 401; sample < 640; ++sample) {
        SCOPED_TRACE(sample);
        controller.Pump(++frame);
        ASSERT_EQ(controller.work().capture_work, finished.capture_work);
        ASSERT_EQ(controller.work().admission_work, finished.admission_work);
    }
}

TEST_F(FarWorldSessionController, FixedCameraRepeatedWantedSetDoesNotHideRealChanges) {
    ReceiptCapture capture;
    ASSERT_NO_FATAL_FAILURE(Admit());
    const std::array<FarTileKey, 1> moved{{{5, 1, 0}}};
    const std::array duplicate{keys.front(), keys.front()};
    ASSERT_TRUE(controller.Request(moved));
    ASSERT_TRUE(controller.Request(duplicate));
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Complete);
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Complete);
    producer->changes()->notify({0, 0, 0}, FarWorldAuthorityChange::Water);
    ASSERT_TRUE(controller.Request(duplicate));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_NE(capture.sink->request.find("reason=water source_frame=" + std::to_string(frame) +
                                         " start_frame=" + std::to_string(frame) +
                                         " warmup=false wanted_changed=false"),
              std::string::npos);
    controller.Cancel();
    EXPECT_NE(capture.sink->line.find("reason=water"), std::string::npos);
}

TEST_F(FarWorldSessionController, FixedViewWarmupDoesNotQueueASecondRefresh) {
    BenchmarkWater scene(jobs);
    ASSERT_TRUE(scene.streaming.set_far_world_authority_changes(producer->changes()));
    ReceiptCapture capture;
    ASSERT_NO_FATAL_FAILURE(Admit());
    const auto serial = producer->capture_status().serving_serial;
    const auto depth = scene.column->water_depth_mm;
    // A change during the build would be queued until the next pump after Complete.
    scene.Step(false);
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    EXPECT_EQ(scene.column->water_depth_mm, depth);
    EXPECT_FALSE(producer->needs_capture_boundary());
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Complete);
    EXPECT_EQ(producer->capture_status().serving_serial, serial);
    controller.Cancel();
    EXPECT_EQ(capture.sink->receipts, 1u);
    EXPECT_NE(capture.sink->line.find("outcome=Complete"), std::string::npos);
}

TEST_F(FarWorldSessionController, FixedViewMeasuredFramesSpendNoRefreshOrBuildWork) {
    limits.warmup_operations_per_pump =
        FarWorldSessionLimits(limits.capture.clock.now).warmup_operations_per_pump;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    BenchmarkWater scene(jobs);
    ASSERT_TRUE(scene.streaming.set_far_world_authority_changes(producer->changes()));
    ASSERT_NO_FATAL_FAILURE(Admit());
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    const auto before = producer->counters();
    const auto prepared = controller.work();
    const auto serial = producer->capture_status().serving_serial;
    for (int sample = 400; sample < 640; ++sample) {
        SCOPED_TRACE(sample);
        scene.Step(true);
        const auto phase = controller.Pump(++frame);
        ASSERT_TRUE(renderer.PrepareFrame(frame, {}));
        renderer.CaptureDiagnostic(
            renderer.Selection(FarWorldPurpose::World), frame, {}, kFarPlaneMeters, true, 0, 0);
        ASSERT_EQ(producer->counters().copied_bytes, before.copied_bytes);
        ASSERT_EQ(phase, Controller::Phase::Complete);
        ASSERT_EQ(controller.work().capture_work, prepared.capture_work);
        ASSERT_EQ(controller.work().admission_work, prepared.admission_work);
        ASSERT_TRUE(renderer.Diagnostic().latest_target_ready);
        ASSERT_TRUE(FarWorldReportState(renderer.Diagnostic()).coverage_settled);
        ASSERT_EQ(renderer.LastFrame().build_attempts, 0u);
        ASSERT_EQ(renderer.LastFrame().upload_attempts, 0u);
    }
    // A genuine live publication at the same committed generation still
    // refreshes, using only the normal measured-frame slice. Minor drift
    // below the live refresh threshold is paced away, so publish a
    // significant owner-thread change.
    {
        world::ActiveRegionLedger edits;
        edits.mark_edited({0, 0}, world::WorldClock{});
        Systems::RegionalWater::Transaction stage;
        stage.Begin(edits, 0, std::array{scene.column}, {});
        const Systems::WaterKernels::InteriorInputs inputs{.rain_mm = 100, .evap_mm = 0};
        ASSERT_TRUE(stage.StepInterior(scene.column->get_id(), scene.streaming, inputs).applied);
        stage.FinishInterior(scene.column->get_id());
        stage.Publish(&scene.streaming);
    }
    ASSERT_TRUE(producer->needs_capture_boundary());
    EXPECT_EQ(producer->capture_boundary_reason(), Producer::CaptureReason::Water);
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_GT(producer->capture_status().serving_serial, serial);
    for (unsigned pump = 0; pump < 16; ++pump) {
        const auto previous = controller.work();
        controller.Pump(++frame);
        const auto planning = controller.work().capture_work - previous.capture_work;
        const auto admission = controller.work().admission_work - previous.admission_work;
        ASSERT_LE(planning + admission, limits.operations_per_pump);
        controller.Pump(frame);
        ASSERT_EQ(controller.work().capture_work, previous.capture_work + planning);
        ASSERT_EQ(controller.work().admission_work, previous.admission_work + admission);
        if (admission)
            return;
    }
    FAIL() << "real change never reached admission";
}

TEST_F(FarWorldSessionController, FixedViewMeshingStaysIdleAcrossWaterCadence) {
    BenchmarkWater scene(jobs);
    ASSERT_TRUE(scene.column->water_mesh_generated.load());
    const auto terrain = scene.column->mesh_version.load();
    const auto water = scene.column->water_mesh_version.load();
    for (int sample = 400; sample < 640; ++sample) {
        scene.Step(true);
        const auto& budget = scene.streaming.get_last_streaming_budget_stats();
        ASSERT_FALSE(budget.meshing_job_active) << sample;
        ASSERT_EQ(budget.scheduled_meshing, 0u);
    }
    EXPECT_EQ(scene.column->water_mesh_version.load(), water);
    for (int tick = 1; tick <= 30; ++tick) {
        scene.Step(true, true);
        const auto& budget = scene.streaming.get_last_streaming_budget_stats();
        EXPECT_EQ(budget.meshing_job_active, tick % 15 == 0) << tick;
        EXPECT_EQ(budget.deferred_meshing, 0u);
    }
    EXPECT_EQ(scene.column->water_mesh_version.load(), water + 2);
    EXPECT_EQ(scene.column->mesh_version.load(), terrain);
}

TEST_F(FarWorldSessionController, RejectedT2BuildRetriesAfterScratchPressureAndCompletesRefresh) {
    using namespace Luminumbra::Client::Measurement;
    ReceiptCapture capture;
    const std::array<FarTileKey, 6> wanted{
        {{1, 0, 0}, {2, 0, 0}, {2, -3, -1}, {3, 0, 0}, {4, 0, 0}, {5, 0, 0}}};
    ASSERT_NO_FATAL_FAILURE(Admit(wanted));
    const auto pool = renderer.SessionMemoryPool(2);
    ASSERT_TRUE(pool);
    const auto& snapshot = renderer.Diagnostic();
    for (unsigned pass = 0; pass < 2; ++pass) {
        ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
        jobs.shutdown();
        jobs.startup(1);
    }
    // Hold the only worker until the nearer T2 result has uploaded and the
    // last T2 request has passed the owner's headroom check. Reproduce another
    // build consuming the tier pool before that worker's first allocation.
    std::latch entered{1}, release{1};
    jobs.dispatch([&] {
        entered.count_down();
        release.wait();
    });
    entered.wait();
    AdvanceAndCapture();
    FarVolumeMemoryLease scratch(*pool);
    const bool charged = scratch.TryCharge(pool->limit() - pool->used());
    release.count_down();
    jobs.shutdown();
    scratch.Reset();
    ASSERT_TRUE(charged);
    ASSERT_EQ(snapshot.tiers[1].resident.settled, 1u);
    ASSERT_EQ(snapshot.upload.tiers[1].dispatched, 1u);
    ASSERT_EQ(pool->refusals(), 1u);
    jobs.startup(1);
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    ASSERT_EQ(snapshot.upload.tiers[1].rejected, 1u);
    EXPECT_EQ(snapshot.serving_serial, snapshot.target_serial);
    EXPECT_FALSE(snapshot.latest_target_ready);
    EXPECT_EQ(snapshot.manifest_fingerprint, 0u);
    EXPECT_TRUE(LadderBuildsPending(snapshot));
    EXPECT_EQ(controller.Pump(frame), Controller::Phase::Waiting);
    EXPECT_EQ(snapshot.upload.tiers[1].dispatched, 1u);
    for (std::size_t i = 0; i < snapshot.tiers.size(); ++i)
        EXPECT_EQ(snapshot.tiers[i].resident.settled, 1u);
    jobs.shutdown();
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    EXPECT_EQ(controller.Pump(frame), Controller::Phase::Complete);
    EXPECT_TRUE(snapshot.latest_target_ready);
    EXPECT_NE(snapshot.manifest_fingerprint, 0u);
    EXPECT_TRUE(FarWorldReportState(snapshot).coverage_settled);
    EXPECT_TRUE(ProjectFarBudget(snapshot).current_coverage);
    EXPECT_FALSE(LadderBuildsPending(snapshot));
    EXPECT_EQ(snapshot.tiers[1].resident.settled, 2u);
    EXPECT_EQ(snapshot.upload.tiers[1].uploaded, 1u);
    controller.Cancel();
    const auto& sink = *capture.sink;
    EXPECT_EQ(sink.receipts, 1u);
    EXPECT_NE(sink.line.find("outcome=Complete"), std::string::npos);
    EXPECT_EQ(sink.rejections, 1u);
    for (const auto* field : {"tier=2 ",
                              "key=[2,-3,-1]",
                              "requested_span=[-288,31]",
                              "reason=PoolAdmission",
                              "attempt=1 ",
                              "requested_bytes=137288 ",
                              "used_bytes=268435456 ",
                              "limit_bytes=268435456 ",
                              "retry=true"})
        EXPECT_NE(sink.rejection.find(field), std::string::npos) << field << " " << sink.rejection;
}

TEST_F(FarWorldSessionController, PersistentT2RejectionStopsAfterOneRetryAndRefusesRefresh) {
    ReceiptCapture capture;
    const std::array<FarTileKey, 2> wanted{{{2, -3, -1}, {5, 0, 0}}};
    ASSERT_NO_FATAL_FAILURE(Admit(wanted));
    const auto pool = renderer.SessionMemoryPool(2);
    ASSERT_TRUE(pool);
    pool->RefuseAttemptsFrom(pool->attempts());
    for (unsigned pass = 0; pass < 2; ++pass) {
        ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
        EXPECT_EQ(renderer.LastFrame().tiers[1].dispatched, 1u);
        jobs.shutdown();
        jobs.startup(1);
    }
    ASSERT_NO_FATAL_FAILURE(AdvanceAndCapture());
    EXPECT_EQ(renderer.LastFrame().tiers[1].rejected, 1u);
    EXPECT_EQ(renderer.LastFrame().dispatched, 0u);
    EXPECT_FALSE(renderer.Diagnostic().latest_target_ready);
    EXPECT_FALSE(Client::Measurement::LadderBuildsPending(renderer.Diagnostic()));
    EXPECT_EQ(controller.Pump(frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(capture.sink->rejections, 2u);
    EXPECT_NE(capture.sink->rejection.find("attempt=2 "), std::string::npos);
    EXPECT_NE(capture.sink->rejection.find("retry=false"), std::string::npos);
    EXPECT_EQ(capture.sink->receipts, 1u);
    EXPECT_NE(capture.sink->line.find("outcome=Refused"), std::string::npos);
}

TEST_F(FarWorldSessionController, DiagnosticsReceiptsCoverCompletionRefusalAndCancellation) {
    ReceiptCapture capture;
    const auto& sink = capture.sink;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    ASSERT_NO_FATAL_FAILURE(Admit());
    EXPECT_EQ(sink->receipts, 0u);
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    EXPECT_EQ(sink->receipts, 1u);
    for (const auto* field : {"reads=1 ",
                              "columns=",
                              "members=324 ",
                              "compressed_bytes=",
                              "decoded_bytes=",
                              "source_ops=",
                              "planning_ops=",
                              "admission_ops=",
                              "admission_records=",
                              "height_samples=",
                              "density_samples=",
                              "water_samples=",
                              "source_frames=1 ",
                              "preparation_frames=",
                              "elapsed_ticks=",
                              "refusal=None ",
                              "outcome=Complete",
                              "source_error=0 capture_error=0"}) {
        EXPECT_NE(sink->line.find(field), std::string::npos) << field;
    }
    controller.Pump(++frame);
    EXPECT_EQ(sink->receipts, 1u);
    limits.transaction_samples.water = 1;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(sink->receipts, 2u);
    EXPECT_NE(sink->line.find("refusal=AdmissionFailed"), std::string::npos);
    EXPECT_NE(sink->line.find("outcome=Refused"), std::string::npos);
    EXPECT_NE(sink->line.find("water_samples=1 "), std::string::npos);
    controller.Pump(++frame);
    EXPECT_EQ(sink->receipts, 2u);
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    controller.Cancel();
    EXPECT_EQ(sink->receipts, 3u);
    EXPECT_NE(sink->line.find("refusal=None "), std::string::npos);
    EXPECT_NE(sink->line.find("outcome=Cancelled"), std::string::npos);
    EXPECT_NE(sink->line.find("source_error=0 capture_error=0"), std::string::npos);
    controller.Cancel();
    EXPECT_EQ(sink->receipts, 3u);
    // A new transaction that refuses before creating its sampler must not
    // report the previous transaction's samples.
    limits.transaction_samples.water = 2'000'000;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    ASSERT_NO_FATAL_FAILURE(Admit());
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    ASSERT_EQ(sink->receipts, 4u);
    ticks = std::numeric_limits<std::uint64_t>::max() - limits.refresh_ticks + 1;
    const std::array<FarTileKey, 1> moved{{{5, 1, 0}}};
    ASSERT_TRUE(controller.Request(moved));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(sink->receipts, 5u);
    EXPECT_NE(sink->line.find("source_ops=0 planning_ops=0 admission_ops=0 admission_records=0 "),
              std::string::npos);
    EXPECT_NE(sink->line.find("height_samples=0 density_samples=0 water_samples=0 "),
              std::string::npos);
}

TEST_F(FarWorldSessionController, InvalidatedSavedSourceRefusesWithExactFailure) {
    producer->invalidate_source();
    ASSERT_TRUE(controller.Request(keys));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::AuthorityUnavailable);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).effective, FarWorldMode::Legacy);
    EXPECT_EQ(producer->capture_progress().reads, 0u);
    EXPECT_FALSE(producer->capture_status().active);
}

TEST_F(FarWorldSessionController, RefusedReadRetainsAttemptAndByteMeasurements) {
    const auto path = Save::region_file_path(root, 0, 0);
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output << "partial";
    output.close();
    ASSERT_TRUE(output);
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::CommittedReadRefused);
    EXPECT_EQ(producer->capture_progress().reads, 1u);
    EXPECT_GT(controller.work().source_read_bytes, 0u);
    EXPECT_EQ(controller.work().source_read_bytes, producer->capture_progress().compressed_bytes);
    EXPECT_EQ(controller.work().source_decode_work, producer->capture_progress().decoded_bytes);
    EXPECT_EQ(producer->capture(), nullptr);
}

TEST_F(FarWorldSessionController, FixtureWindowsReadAndOversizedWindowKeepsExactFailure) {
    // Cover the initial window and both successor directions under the
    // 512-member test profile. Each read retains exactly 324 absent-member records.
    const std::array<FarTileKey, 3> readable{{keys[0], {5, -1, 0}, {5, 1, 0}}};
    for (const auto& key : readable) {
        FarVolumeTileKey volume;
        Save::AuthorityWindow window;
        ASSERT_TRUE(ToFarVolumeTileKey(key, volume));
        ASSERT_TRUE(Producer::source_window(volume, window));
        const auto result = producer->read_committed(window, limits.capture.read);
        ASSERT_EQ(result.membership, Save::AuthorityMembership::ProvenAbsent) << result.error;
        EXPECT_EQ(result.members.size(), 324u);
        EXPECT_TRUE(result.chunks.empty());
        EXPECT_TRUE(result.error.empty());
    }
    // Deliberately inject a smaller test-local read profile. V5's 18x18
    // records exceed 64 even for an empty save, causing committed-read refusal.
    limits.capture.read.members = 64;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    const std::array<FarTileKey, 1> oversized{{{5, 0, 0}}};
    ASSERT_TRUE(controller.Request(oversized));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::CommittedReadRefused);
    EXPECT_EQ(controller.failure().capture, FarFrozenCaptureError::None);
    EXPECT_EQ(producer->capture(), nullptr);
    EXPECT_EQ(renderer.SessionMemoryPool(kFarTierCount)->refusals(), 0u);
}

TEST_F(FarWorldSessionController, UnsortedDuplicateWindowsReadOncePerTileInCanonicalOrder) {
    limits.operations_per_pump = 325;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    const std::array<FarTileKey, 3> unsorted{{{5, 1, 0}, {5, 0, 0}, {5, 1, 0}}};
    ASSERT_TRUE(controller.Request(unsorted));
    std::uint64_t observed = 0;
    const std::array<FarVolumeTileKey, 2> canonical{{{5, 0, 0}, {5, 1, 0}}};
    for (unsigned pump = 0; pump < limits.capture.deadline_frames; ++pump) {
        const auto phase = controller.Pump(++frame);
        ASSERT_NE(phase, Controller::Phase::Refused) << int(controller.failure().source);
        const auto progress = producer->capture_progress();
        if (progress.reads != observed) {
            ASSERT_EQ(progress.reads, observed + 1);
            Save::AuthorityWindow expected;
            ASSERT_TRUE(Producer::source_window(canonical[observed], expected));
            EXPECT_EQ(progress.last_window.min_chunk_x, expected.min_chunk_x);
            EXPECT_EQ(progress.last_window.min_chunk_z, expected.min_chunk_z);
            EXPECT_LE(progress.last_columns, limits.source.query_columns);
            EXPECT_LE(progress.last_members, limits.capture.read.members);
            observed = progress.reads;
        }
        EXPECT_LE(progress.operations, (pump + 1u) * limits.operations_per_pump);
        controller.Pump(frame); // duplicate frames neither advance nor age capture
        EXPECT_EQ(producer->capture_progress().operations, progress.operations);
        if (phase == Controller::Phase::Planning) {
            break;
        }
        EXPECT_EQ(producer->capture(), nullptr);
    }
    EXPECT_EQ(controller.phase(), Controller::Phase::Planning);
    EXPECT_EQ(observed, 2u);
    ASSERT_NE(producer->capture(), nullptr);
    EXPECT_EQ(producer->capture()->window_count, 2u);
    EXPECT_EQ(producer->capture_progress().columns, 544'968u);
    EXPECT_EQ(producer->capture_progress().members, 648u);
    EXPECT_EQ(producer->capture()->committed.members.size(), 612u);
}

TEST_F(FarWorldSessionController, PublicationDuringIncrementalSourceQueuesSuccessor) {
    limits.operations_per_pump = 325;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    auto live = std::make_shared<Chunk>(IVec3{0, 0, 0});
    live->current_water_resolution.store(4);
    live->water_bed_mm.assign(16, 0);
    live->water_depth_mm.assign(16, 0);
    live->set_water_authority();
    live->set_state(ChunkState::Idle);
    producer->changes()->membership(live, false, true);
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Source);
    live->water_depth_mm[0] = 1000;
    live->mark_water_state_dirty();
    for (unsigned pump = 0; pump < 3; ++pump) {
        const auto phase = controller.Pump(++frame);
        ASSERT_NE(phase, Controller::Phase::Refused);
        if (phase == Controller::Phase::Planning) {
            break;
        }
    }
    EXPECT_EQ(controller.phase(), Controller::Phase::Planning);
    EXPECT_TRUE(producer->capture_status().queued);
    EXPECT_EQ(producer->capture_boundary_reason(), Producer::CaptureReason::Water);
    ASSERT_NE(producer->capture(), nullptr);
    ASSERT_EQ(producer->capture()->published.size(), 1u);
    EXPECT_EQ(producer->capture()->published[0].depth[0], 0);
}

TEST_F(FarWorldSessionController, UnsortedDuplicateKeysCompleteAdmissionAndRetainHistory) {
    const std::array<FarTileKey, 3> unsorted{{{5, 1, 0}, {5, 0, 0}, {5, 1, 0}}};
    const std::array<FarTileKey, 2> canonical{{{5, 0, 0}, {5, 1, 0}}};
    ASSERT_NO_FATAL_FAILURE(Admit(unsorted));
    EXPECT_EQ(producer->capture_progress().reads, canonical.size());
    for (const auto& key : canonical) {
        EXPECT_TRUE(controller.Retains(key));
    }
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    ASSERT_NE(renderer.SessionDiagnostic(), nullptr);
    ASSERT_EQ(renderer.SessionDiagnostic()->tile_count, canonical.size());
    for (std::size_t index = 0; index < canonical.size(); ++index) {
        EXPECT_EQ(renderer.SessionDiagnostic()->tiles[index].key, canonical[index]);
        EXPECT_TRUE(controller.Retains(canonical[index]));
    }
    EXPECT_EQ(controller.RetireIdleHistory(), 0u);
    // A successor keeps both serving keys until its build completes, then drops
    // only the absent key. The duplicate must never occupy another history slot.
    ASSERT_NO_FATAL_FAILURE(Admit(keys));
    EXPECT_TRUE(controller.Retains(canonical[1]));
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    EXPECT_EQ(controller.RetireIdleHistory(), 1u);
    EXPECT_TRUE(controller.Retains(canonical[0]));
    EXPECT_FALSE(controller.Retains(canonical[1]));
}

TEST_F(FarWorldSessionController, CameraMotionOrdersAheadTileBeforeEquidistantTileBehind) {
    limits.rendering.frame.builds = 1;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    const std::array<FarTileKey, 2> wanted{{{5, -1, 0}, {5, 1, 0}}};
    const auto edge = static_cast<double>(FarTileEdgeMeters(5));
    const std::array<double, 3> camera{edge / 2.0, 0.0, edge / 2.0};
    constexpr double dt = 1.0 / 60.0;
    constexpr unsigned warmup_frames = 60;
    // Feed the renderer before admission: 0.5 m per sample converges toward 30 m/s.
    for (unsigned sample = 0; sample < warmup_frames; ++sample) {
        const auto x = camera[0] - static_cast<double>(warmup_frames - sample) * 0.5;
        renderer.SetCameraHeading(1.0, 0.0, dt);
        renderer.PrepareFrame(++frame, {x, camera[1], camera[2]});
    }
    ASSERT_NO_FATAL_FAILURE(Admit(wanted));
    renderer.SetCameraHeading(1.0, 0.0, dt);
    ASSERT_TRUE(renderer.PrepareFrame(++frame, camera));
    // Equal nearest distances would choose the negative key without motion bias.
    ASSERT_NO_FATAL_FAILURE(ExpectFirstBuildDispatch(wanted[1], wanted[0]));
}

TEST_F(FarWorldSessionController, StationaryCameraKeepsKeyOrderForEquidistantTiles) {
    limits.rendering.frame.builds = 1;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    const std::array<FarTileKey, 2> wanted{{{5, -1, 0}, {5, 1, 0}}};
    const auto edge = static_cast<double>(FarTileEdgeMeters(5));
    const std::array<double, 3> camera{edge / 2.0, 0.0, edge / 2.0};
    ASSERT_NO_FATAL_FAILURE(Admit(wanted));
    renderer.SetCameraHeading(1.0, 0.0, 1.0 / 60.0);
    ASSERT_TRUE(renderer.PrepareFrame(++frame, camera));
    // The same heading alone must preserve the stationary key-order tie-break.
    ASSERT_NO_FATAL_FAILURE(ExpectFirstBuildDispatch(wanted[0], wanted[1]));
}

TEST_F(FarWorldSessionController, SingleFrameCaptureDeadlineCompletesInOneSourcePump) {
    // Completeness may accept one frame because the source phase now advances
    // and ages exactly once per controller frame, including snapshot and read.
    limits.capture.deadline_frames = 1;
    ASSERT_TRUE(limits.Complete());
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    ASSERT_TRUE(controller.Request(keys));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_EQ(producer->capture_status().error, Producer::Error::None);
    EXPECT_EQ(producer->capture_progress().reads, 1u);
    EXPECT_TRUE(producer->capture_status().latest_ready);
}

TEST_F(FarWorldSessionController, SourceOperationExhaustionAndCancellationReleasePartialCapture) {
    for (const bool cancel : {false, true}) {
        SCOPED_TRACE(cancel);
        limits.operations_per_pump = 2;
        limits.admission_operations = 2;
        ASSERT_NO_FATAL_FAILURE(ConfigureSource());
        const auto pool = renderer.SessionMemoryPool(kFarTierCount);
        ASSERT_NE(pool, nullptr);
        const auto baseline = pool->used();
        ASSERT_TRUE(controller.Request(keys));
        ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Source);
        ASSERT_EQ(producer->capture_progress().reads, 1u);
        ASSERT_TRUE(producer->capture_status().active);
        if (cancel) {
            controller.Cancel();
            EXPECT_EQ(controller.phase(), Controller::Phase::Idle);
            EXPECT_LT(pool->used(), baseline); // controller controls were released too
        } else {
            EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
            EXPECT_EQ(controller.failure().capture, FarFrozenCaptureError::WorkLimit);
            EXPECT_EQ(pool->used(), baseline);
        }
        EXPECT_FALSE(producer->capture_status().active);
        EXPECT_EQ(producer->capture(), nullptr);
    }
}

TEST_F(FarWorldSessionController, IncrementalSourcePauseAndRefreshExpiryUnwind) {
    limits.operations_per_pump = 2;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    const auto pool = renderer.SessionMemoryPool(kFarTierCount);
    ASSERT_NE(pool, nullptr);
    const auto baseline = pool->used();
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Source);
    producer->fence_source_reads(true);
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::AuthorityUnavailable);
    EXPECT_FALSE(producer->capture_status().active);
    EXPECT_EQ(pool->used(), baseline);
    producer->fence_source_reads(false);
    limits.refresh_ticks = 3;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    const auto refreshed_pool = renderer.SessionMemoryPool(kFarTierCount);
    ASSERT_NE(refreshed_pool, nullptr);
    const auto refreshed_baseline = refreshed_pool->used();
    ticks = 0;
    clock_step = 1;
    ASSERT_TRUE(controller.Request(keys));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::DeadlineExceeded);
    EXPECT_EQ(producer->capture_progress().reads, 1u);
    EXPECT_FALSE(producer->capture_status().active);
    EXPECT_EQ(producer->capture(), nullptr);
    EXPECT_EQ(refreshed_pool->used(), refreshed_baseline);
}

TEST_F(FarWorldSessionController, ContinuousEditsCompleteActiveTransaction) {
    ReceiptCapture capture;
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    const auto first_dirty_frame = frame + 1;
    const auto serial = producer->capture_status().serving_serial;
    const auto* source = producer->capture();
    std::uint64_t previous_planning = 0, previous_admission = 0;
    for (unsigned pump = 0; pump < 2048; ++pump) {
        producer->changes()->notify({0, 0, 0}, FarWorldAuthorityChange::Water);
        ASSERT_TRUE(controller.Request(keys));
        const auto phase = controller.Pump(++frame);
        ASSERT_NE(phase, Controller::Phase::Refused)
            << int(controller.failure().source) << ":" << int(controller.failure().capture) << ":"
            << int(renderer.Selection(FarWorldPurpose::World, true).refusal);
        EXPECT_EQ(producer->capture(), source);
        EXPECT_EQ(producer->capture_status().serving_serial, serial);
        EXPECT_LE(controller.work().capture_work - previous_planning, limits.operations_per_pump);
        EXPECT_LE(controller.work().admission_work - previous_admission,
                  limits.operations_per_pump);
        previous_planning = controller.work().capture_work;
        previous_admission = controller.work().admission_work;
        if (phase == Controller::Phase::Waiting)
            break;
    }
    ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
    ASSERT_NE(renderer.SessionDiagnostic(), nullptr);
    EXPECT_EQ(renderer.SessionDiagnostic()->state.target_serial, serial);
    EXPECT_TRUE(controller.Retains(keys[0]));
    EXPECT_FALSE(producer->frozen_active());
    EXPECT_GT(controller.work().admission_height_observations, 0u);
    const auto work = controller.work().admission_work;
    controller.Pump(frame); // duplicate frame must do no work
    EXPECT_EQ(controller.work().admission_work, work);
    const std::array<FarTileKey, 1> last{{{5, -1, 0}}};
    ASSERT_TRUE(controller.Request(last));
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    EXPECT_EQ(controller.phase(), Controller::Phase::Complete);
    EXPECT_EQ(producer->capture_status().serving_serial, serial);
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_GT(producer->capture_status().serving_serial, serial);
    EXPECT_NE(capture.sink->request.find(
                  "reason=water source_frame=" + std::to_string(first_dirty_frame) +
                  " start_frame=" + std::to_string(frame) + " warmup=false wanted_changed=true"),
              std::string::npos);
    FarVolumeTileKey volume;
    Save::AuthorityWindow expected;
    ASSERT_TRUE(ToFarVolumeTileKey(last[0], volume));
    ASSERT_TRUE(Producer::source_window(volume, expected));
    EXPECT_EQ(producer->capture()->window.min_chunk_x, expected.min_chunk_x);
    EXPECT_EQ(producer->capture()->window.max_chunk_x, expected.max_chunk_x);
}

TEST_F(FarWorldSessionController, ExpirySelectsLegacyWithExactSourceFailure) {
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    ticks = limits.capture.clock.max_ticks;
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::SourceReadExpired);
    const auto selection = renderer.Selection(FarWorldPurpose::World);
    EXPECT_EQ(selection.effective, FarWorldMode::Legacy);
    EXPECT_EQ(selection.refusal, FarWorldRefusal::AdmissionFailed);
    CaptureDiagnostic();
    EXPECT_EQ(renderer.Diagnostic().source_failure.source, Producer::Error::SourceReadExpired);
    const auto refresh = renderer.Diagnostic().refresh_work;
    if (!refresh.has_value()) {
        FAIL() << "missing refresh measurements";
    }
    EXPECT_EQ(refresh->capture_work, controller.work().capture_work);
    EXPECT_FALSE(producer->frozen_active());
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::Preview).refusal,
              FarWorldRefusal::PreviewOverride);
    renderer.SetRequestedCavePolicy(std::nullopt);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).refusal,
              FarWorldRefusal::InvalidCavePolicy);
}

TEST_F(FarWorldSessionController, RetirementPrunesOnlyAbsentKeys) {
    ASSERT_NO_FATAL_FAILURE(Admit());
    ASSERT_TRUE(controller.Retains(keys[0]));
    EXPECT_EQ(controller.RetireIdleHistory(), 0u);
    EXPECT_TRUE(controller.Retains(keys[0])); // current target is pinned
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    const std::array<FarTileKey, 1> replacement{{{5, 1, 0}}};
    ASSERT_TRUE(controller.Request(replacement));
    for (unsigned pump = 0; pump < 2048; ++pump) {
        const auto phase = controller.Pump(++frame);
        ASSERT_NE(phase, Controller::Phase::Refused);
        if (phase == Controller::Phase::Waiting)
            break;
    }
    ASSERT_EQ(controller.phase(), Controller::Phase::Waiting);
    EXPECT_TRUE(controller.Retains(keys[0])); // serving is still required
    EXPECT_TRUE(controller.Retains(replacement[0]));
    EXPECT_EQ(controller.RetireIdleHistory(), 0u);
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    EXPECT_EQ(controller.RetireIdleHistory(), 1u);
    EXPECT_FALSE(controller.Retains(keys[0]));
    EXPECT_TRUE(controller.Retains(replacement[0]));
    ASSERT_NE(renderer.SessionDiagnostic(), nullptr);
    ASSERT_EQ(renderer.SessionDiagnostic()->tile_count, 1u);
    EXPECT_EQ(renderer.SessionDiagnostic()->tiles[0].key, replacement[0]);
}

TEST_F(FarWorldSessionController, MissingLimitsRefuseBeforeAllocation) {
    controller.Cancel();
    const auto pool = renderer.SessionMemoryPool(kFarTierCount);
    ASSERT_NE(pool, nullptr);
    const auto attempts = pool->attempts();
    for (unsigned point = 0; point < 16; ++point) {
        auto invalid = limits;
        switch (point) {
            case 0:
                invalid.source.copy_bytes = 0;
                break;
            case 1:
                invalid.capture.read.probes = 0;
                break;
            case 2:
                invalid.capture.clock.now = nullptr;
                break;
            case 3:
                invalid.sampling.max_bytes = 0;
                break;
            case 4:
                invalid.transaction_samples.water = 0;
                break;
            case 5:
                invalid.tiles = 513;
                break;
            case 6:
                invalid.planning_operations = 0;
                break;
            case 7:
                invalid.admission_operations = 0;
                break;
            case 8:
                invalid.operations_per_pump = 0;
                break;
            case 9:
                invalid.refresh_ticks = 0;
                break;
            case 10:
                invalid.refresh_frames = 0;
                break;
            case 11:
                invalid.rendering.residency.queues[0].result_slots = 0;
                break;
            case 12:
                invalid.rendering.budgets.bytes[0] = 0;
                break;
            case 13:
                invalid.capture.read.decoded_member_bytes =
                    invalid.capture.read.decoded_total_bytes + 1;
                break;
            case 14:
                invalid.live_admission_work_per_pump = std::numeric_limits<std::uint64_t>::max();
                break;
            case 15:
                invalid.live_admission_records_per_pump = std::numeric_limits<std::uint64_t>::max();
                break;
            default:
                FAIL() << "unexpected case";
        }
        EXPECT_FALSE(invalid.Complete()) << point;
        EXPECT_EQ(controller.Configure(jobs, 1, policy, invalid), FarWorldRefusal::MissingLimits);
        EXPECT_EQ(pool->attempts(), attempts);
        EXPECT_EQ(renderer.SessionMemoryPool(kFarTierCount), pool);
    }
    EXPECT_EQ(controller.Attach(producer, world), FarWorldRefusal::MissingLimits);
    EXPECT_FALSE(controller.Request(keys));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Idle);
}

TEST_F(FarWorldSessionController, FailuresPreserveTargetAndCancelUnwindsSampling) {
    ASSERT_NO_FATAL_FAILURE(Admit());
    const auto serial = renderer.SessionDiagnostic()->state.target_serial;
    const std::array<FarTileKey, 1> invalid{{{0, 0, 0}}};
    EXPECT_FALSE(controller.Request(invalid));
    EXPECT_FALSE(controller.Request({}));
    ticks = limits.refresh_ticks;
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::DeadlineExceeded);
    EXPECT_EQ(renderer.SessionDiagnostic()->state.target_serial, serial);
    CaptureDiagnostic();
    EXPECT_EQ(renderer.Diagnostic().source_failure.source, Producer::Error::DeadlineExceeded);
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_TRUE(producer->frozen_active());
    const auto pool = renderer.SessionMemoryPool(kFarTierCount);
    const auto memory = pool->used();
    controller.Cancel();
    EXPECT_FALSE(producer->frozen_active());
    EXPECT_LT(pool->used(), memory);
    EXPECT_EQ(renderer.SessionDiagnostic()->state.target_serial, serial);
}

TEST_F(FarWorldSessionController, PartialWaterAndUnreadableSourceKeepExactFailure) {
    auto water = std::make_shared<Chunk>(IVec3{0, 0, 0});
    water->set_water_authority();
    water->current_water_resolution.store(4);
    water->water_bed_mm.assign(16, 0);
    water->water_depth_mm.assign(15, 1);
    water->set_state(ChunkState::Idle);
    producer->changes()->membership(water, false, true);
    ASSERT_TRUE(controller.Request(keys));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::WaterUnavailable);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).refusal,
              FarWorldRefusal::WaterUnavailable);
    producer->changes()->membership(water, false, false);
    std::error_code error;
    std::filesystem::remove_all(root, error);
    ASSERT_FALSE(error);
    ASSERT_TRUE(controller.Request(keys));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::CommittedReadRefused);
    CaptureDiagnostic();
    EXPECT_EQ(renderer.Diagnostic().source_failure.source, Producer::Error::CommittedReadRefused);
}

TEST_F(FarWorldSessionController, AllocationRefusalUnwindsAndFallbackStaysLatchedDuringRetry) {
    const auto pool = renderer.SessionMemoryPool(kFarTierCount);
    const auto memory = pool->used();
    pool->RefuseAttemptsFrom(pool->attempts());
    ASSERT_TRUE(controller.Request(keys));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::AllocationFailure);
    EXPECT_EQ(pool->used(), memory);
    pool->RefuseAttemptsFrom(std::numeric_limits<std::uint64_t>::max());
    ASSERT_TRUE(controller.Request(keys));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).effective, FarWorldMode::Legacy);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).refusal, FarWorldRefusal::AdmissionFailed);
    ASSERT_NO_FATAL_FAILURE(Admit());
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).effective, FarWorldMode::Ladder);
}

TEST_F(FarWorldSessionController, FrameExpiryAndClockOverflowRefuseWithoutLosingSource) {
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    const auto* source = producer->capture();
    frame += limits.refresh_frames;
    EXPECT_EQ(controller.Pump(frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::DeadlineExceeded);
    EXPECT_EQ(producer->capture(), source);
    ticks = std::numeric_limits<std::uint64_t>::max() - limits.refresh_ticks + 1;
    ASSERT_TRUE(controller.Request(keys));
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::InvalidLimits);
    EXPECT_EQ(producer->capture(), source);
}

TEST_F(FarWorldSessionController, DiscoveredWaterSpanReachesHandoffAndDoesNotShrink) {
    auto water = std::make_shared<Chunk>(IVec3{0, 0, 0});
    water->set_water_authority();
    water->current_water_resolution.store(4);
    water->water_bed_mm.assign(16, 500'000);
    water->water_depth_mm.assign(16, 1000);
    water->set_state(ChunkState::Idle);
    producer->changes()->membership(water, false, true);
    ASSERT_NO_FATAL_FAILURE(Admit());
    const auto* diagnostic = renderer.SessionDiagnostic();
    ASSERT_NE(diagnostic, nullptr);
    ASSERT_EQ(diagnostic->tile_count, 1u);
    const auto initial = diagnostic->tiles[0].observation.target;
    if (!initial.has_value()) {
        FAIL() << "missing initial target";
    }
    const auto initial_span = initial->intent.extra_span;
    if (!initial_span.has_value()) {
        FAIL() << "missing discovered span";
    }
    EXPECT_GE(initial_span->max_y, 501);
    const auto generation = initial->identity.span_generation;
    ASSERT_NO_FATAL_FAILURE(FinishBuild());
    producer->changes()->membership(water, false, false);
    ASSERT_NO_FATAL_FAILURE(Admit());
    diagnostic = renderer.SessionDiagnostic();
    ASSERT_NE(diagnostic, nullptr);
    ASSERT_EQ(diagnostic->tile_count, 1u);
    const auto target = diagnostic->tiles[0].observation.target;
    if (!target.has_value()) {
        FAIL() << "missing replacement target";
    }
    const auto target_span = target->intent.extra_span;
    if (!target_span.has_value()) {
        FAIL() << "missing retained span";
    }
    EXPECT_EQ(target_span->min_y, initial_span->min_y);
    EXPECT_EQ(target_span->max_y, initial_span->max_y);
    EXPECT_EQ(target->identity.span_generation, generation);
}

TEST_F(FarWorldSessionController, OperationAllowancesStopActualPlanningAndAdmissionWork) {
    limits.planning_operations = 1;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().capture, FarFrozenCaptureError::WorkLimit);
    EXPECT_EQ(controller.work().capture_work, 1u);
    EXPECT_FALSE(producer->frozen_active());
    limits.planning_operations = 4'000'000;
    // Leave exactly the original one admission unit after charging source work
    // to the same transaction allowance.
    limits.admission_operations = producer->capture_progress().operations + 1;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    ASSERT_TRUE(controller.Request(keys));
    for (unsigned pump = 0; pump < 1024; ++pump) {
        const auto phase = controller.Pump(++frame);
        ASSERT_NE(phase, Controller::Phase::Refused);
        if (phase == Controller::Phase::Admission)
            break;
    }
    ASSERT_EQ(controller.phase(), Controller::Phase::Admission);
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Admission);
    EXPECT_EQ(controller.work().admission_work, 1u);
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().capture, FarFrozenCaptureError::WorkLimit);
    EXPECT_FALSE(producer->frozen_active());
    EXPECT_EQ(renderer.SessionDiagnostic()->state.target_serial, 0u);
}

TEST_F(FarWorldSessionController, SamplingAndUnknownWaterMetadataRefusePrecisely) {
    limits.transaction_samples.water = 1;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().capture, FarFrozenCaptureError::WorkLimit);
    limits.transaction_samples.water = 2'000'000;
    policy.water_resolution = 3;
    ASSERT_NO_FATAL_FAILURE(ConfigureSource());
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::WaterUnavailable);
    EXPECT_EQ(renderer.Selection(FarWorldPurpose::World).refusal,
              FarWorldRefusal::WaterUnavailable);
}

TEST_F(FarWorldSessionController, ChangedWorldAndWrongMemoryDomainAreRejected) {
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    auto params = world->get_params();
    params.height_offset += 1;
    world->set_params(params);
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().capture, FarFrozenCaptureError::IdentityMismatch);
    controller.Cancel();
    ASSERT_EQ(controller.Configure(jobs, 1, policy, limits), FarWorldRefusal::None);
    EXPECT_EQ(controller.Attach({}, world), FarWorldRefusal::ImmutableAuthorityUnavailable);
    EXPECT_EQ(controller.Attach(producer, {}), FarWorldRefusal::ImmutableAuthorityUnavailable);
    EXPECT_EQ(controller.Attach(producer, world), FarWorldRefusal::MissingLimits);
    producer->retire();
    EXPECT_EQ(controller.Attach(producer, world), FarWorldRefusal::ImmutableAuthorityUnavailable);
}

TEST_F(FarWorldSessionController, SynchronousSourceCostAndRetiredBindingFailureAreVisible) {
    // A deterministic stepping clock makes synchronous cost measurable without
    // depending on machine speed, worker scheduling or wall-clock timers.
    clock_step = 1;
    ASSERT_TRUE(controller.Request(keys));
    ASSERT_EQ(controller.Pump(++frame), Controller::Phase::Planning);
    EXPECT_GT(controller.work().source_ms, 0);
    CaptureDiagnostic();
    const auto refresh = renderer.Diagnostic().refresh_work;
    if (!refresh.has_value()) {
        FAIL() << "missing refresh measurements";
    }
    EXPECT_EQ(refresh->source_ms, controller.work().source_ms);
    producer->retire();
    EXPECT_EQ(controller.Pump(++frame), Controller::Phase::Refused);
    EXPECT_EQ(controller.failure().source, Producer::Error::AuthorityUnavailable);
}

struct DenseBudgetWorld {
    const char* id;
    std::array<std::size_t, kFarTierCount> vertices, indices;
};

void PrintTo(const DenseBudgetWorld& spec, std::ostream* out) {
    *out << spec.id;
}

// Complete terrain + water at (0, 0), V1 through V5, from the headless count
// measurements with 524,288 vertices and 4,194,304 indices available. Each
// vertex accounts for 12 upload bytes after subtracting four per drawn index.
// Water shares one vertex per used grid corner across up to four wet cells,
// so vertices are terrain plus distinct water corners. Indices keep six per
// wet cell, so every terrain and water triangle still reaches the draw.
// Pin both counts independently of the runtime limits so a short draw fails too.
constexpr DenseBudgetWorld kDenseBudgetWorlds[] = {
    {"default",
     {344'508, 300'414, 186'480, 25'111, 27'555},
     {2'040'522, 1'767'174, 998'358, 135'282, 144'276}},
    {"mountains",
     {363'892, 310'989, 193'939, 22'128, 22'531},
     {2'156'886, 1'829'208, 1'047'006, 122'736, 118'644}},
    {"cave-dense",
     {270'384, 217'248, 126'238, 22'105, 22'380},
     {1'582'374, 1'227'180, 666'474, 122'754, 117'750}},
    {"edited",
     {344'954, 300'504, 186'482, 25'111, 27'555},
     {2'043'162, 1'767'687, 998'358, 135'282, 144'276}},
};

class FarMeshCapacity : public FarWorldSessionController,
                        public testing::WithParamInterface<DenseBudgetWorld> {};

TEST_P(FarMeshCapacity, ProductionLimitsPreserveDenseGeometry) {
    const auto& expected = GetParam();
    const auto source = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    std::ifstream stream(source / "tools/perf/qualification/far-budgets.json");
    const auto matrix = nlohmann::json::parse(stream);
    const auto& worlds = matrix.at("worlds");
    const auto found = std::find_if(worlds.begin(), worlds.end(), [&](const auto& entry) {
        return entry.at("id") == expected.id;
    });
    ASSERT_NE(found, worlds.end());
    const auto& spec = *found;
    std::ifstream script(source / spec.at("script").get<std::string>());
    const auto traversal = Client::Measurement::Traversal::read(script);
    ASSERT_EQ(traversal.contentIdentity, spec.at("content_identity").get<std::string>());

    TestSupport::HeadlessRoot saved;
    Luminumbra::world::GameSession session;
    limits = FarWorldSessionLimits(limits.capture.clock.now, this);
    ASSERT_NO_FATAL_FAILURE(BindBudgetWorld(saved, session, spec));
    auto& system = *session.GetWorldSystem();
    for (const auto& action : traversal.actions) {
        const Vec3 point(action.position[0], action.position[1], action.position[2]);
        const auto radius = static_cast<float>(action.radius);
        ASSERT_TRUE(system.PrepareTerrainVoxelEdit(point, radius));
        const auto modified =
            system.EditTerrainVoxel(point, radius, action.name == "fill", nullptr);
        // Tick-zero cave setup can dig through existing air.
        ASSERT_TRUE(action.tick == 0 || modified > 0) << action.tick;
    }

    std::array<FarTileKey, kFarTierCount> tiles{};
    for (std::size_t i = 0; i < tiles.size(); ++i)
        tiles[i] = {static_cast<std::uint8_t>(i + 1), 0, 0};
    const auto warmup = matrix.at("warmup_frames").get<unsigned>();
    ASSERT_NO_FATAL_FAILURE(AdmitBudgetTiles(session, tiles, warmup));
    const auto& pose = spec.at("pose");
    const std::array<double, 3> camera{pose.at("x"), pose.at("y"), pose.at("z")};
    std::array<std::uint64_t, kFarTierCount> uploaded{};
    while (frame < warmup && controller.phase() == Controller::Phase::Waiting) {
        ASSERT_TRUE(renderer.PrepareFrame(++frame, camera));
        const auto& result = renderer.LastFrame();
        if (result.dispatched) {
            // Drain the single worker before the next frame consumes its results.
            jobs.shutdown();
            jobs.startup(1);
        }
        for (std::size_t i = 0; i < tiles.size(); ++i) {
            EXPECT_EQ(result.tiers[i].rejected, 0u) << expected.id << " V" << i + 1;
            uploaded[i] += result.tiers[i].successful_upload_bytes;
        }
        controller.Pump(frame);
        if (HasFailure() && !result.dispatched)
            break;
    }
    ASSERT_EQ(controller.phase(), Controller::Phase::Complete);
    renderer.BeginLiveOwnership(frame);
    ASSERT_TRUE(renderer.FinishLiveOwnership());
    std::array<std::size_t, kFarTierCount> drawn{};
    const auto submitted = renderer.Submit(camera, [&](const FarWorldDrawCommand& command) {
        const auto& key = command.diagnostic_identity.key;
        if (!key.tier || key.tier > tiles.size() || key != tiles[key.tier - 1])
            return false;
        drawn[key.tier - 1] = static_cast<std::size_t>(command.index_count);
        return true;
    });
    ASSERT_EQ(submitted.refused, 0u);
    ASSERT_EQ(submitted.draws, tiles.size());
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        SCOPED_TRACE("V" + std::to_string(i + 1));
        EXPECT_EQ(drawn[i], expected.indices[i]);
        EXPECT_EQ(uploaded[i],
                  expected.vertices[i] * sizeof(FarTileVertex) +
                      expected.indices[i] * sizeof(std::uint32_t));
    }
    controller.Cancel();
}

INSTANTIATE_TEST_SUITE_P(BudgetWorlds, FarMeshCapacity, testing::ValuesIn(kDenseBudgetWorlds));
} // namespace
