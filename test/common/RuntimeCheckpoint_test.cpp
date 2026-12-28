#include "../support/GameSessionTestWorld.h"
#include "../support/WaterSchedulerFixture.h"

#include "luminumbra_common/ai/CreatureBodyCodec.h"
#include "luminumbra_common/ai/EcologyHash.h"
#include "luminumbra_common/components/IrrigationComponents.h"
#include "luminumbra_common/components/SoilComponents.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/fields/EnergyFieldState.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/net/ServerDiscovery.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/RegionalFieldSource.h"
#include "luminumbra_common/systems/RegionalWater.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/FarWorldAuthorityProducer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace P = Luminumbra::Persistence;
namespace Support = Luminumbra::TestSupport;
namespace Systems = Luminumbra::Systems;
namespace World = Luminumbra::World;
using Luminumbra::Vec3;
using Luminumbra::world::GameSession;
using Luminumbra::world::OwnerContinuationOptions;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointLimits;
using Luminumbra::world::RuntimeCheckpointReport;
using Service = P::WorldSaveService;

class RuntimeCheckpointTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;

    void SetUp() override {
        jobs.startup(1);
    }

    std::unique_ptr<GameSession> Fresh(const std::string& seed = "1337",
                                       bool persistent = false,
                                       Luminumbra::JobSystem* pool = nullptr) {
        auto game =
            std::make_unique<GameSession>(OwnerContinuationOptions{.owner_continuation = true});
        game->SetRootPath(root.root_string());
        game->SetJobSystem(pool ? pool : &jobs);
        game->SetActiveRegionsEnabled(true);
        game->SetAetherStateEnabled(true);
        const bool created = persistent ? game->CreateWorld("Checkpoint", seed, "default")
                                        : game->CreateTransientWorld("Checkpoint", seed, "default");
        if (!created)
            throw std::runtime_error(game->GetWorldOpenError());
        return game;
    }

    static void Advance(GameSession& game) {
        ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
        ASSERT_FALSE(game.GetRegionSchedulerFault());
    }

    static void WaitForPoolIdle(Luminumbra::JobSystem& pool) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (;;) {
            const auto stats = pool.get_runtime_stats();
            ASSERT_TRUE(stats.accepting_jobs);
            ASSERT_GT(stats.worker_count, 0u);
            if (stats.queue_depth == 0 && stats.sleeping_workers == stats.worker_count) {
                return;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                FAIL() << "Worker pool stayed busy: queue_depth=" << stats.queue_depth
                       << " sleeping_workers=" << stats.sleeping_workers
                       << " worker_count=" << stats.worker_count;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    void AdvanceSerialWater(GameSession& serial);
    static void
    AdvanceWaterPeer(GameSession& peer, Luminumbra::JobSystem& pool, bool require_worker);
    void CheckWaterContinuation(GameSession& serial,
                                GameSession& host,
                                GameSession& loaded,
                                GameSession& guest,
                                Luminumbra::JobSystem& guest_jobs);

    static std::string Hash(GameSession& game) {
        const auto result = game.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        if (!result.capture.has_value())
            throw std::runtime_error("Live authority capture failed");
        return result.capture->composite;
    }

    static void Trace(const char* operation, const RuntimeCheckpointReport& report) {
        std::cout << operation << " tick=" << report.tick << " chunks=" << report.chunks
                  << " captured_bytes=" << report.captured_bytes
                  << " transfer_bytes=" << report.transfer_bytes
                  << " elapsed_us=" << report.elapsed.count() << '\n';
    }

    static void Continue(GameSession& game, std::string& hashes) {
        auto delivered = std::make_shared<std::vector<std::string>>();
        game.GetSimulationEventBus().subscribe([delivered](const auto& event) {
            if (event.payload == "east")
                delivered->push_back(event.payload);
        });
        for (int step = 0; step < 6; ++step) {
            ASSERT_NO_FATAL_FAILURE(Advance(game));
            game.GetPhysicsSystem()->update(
                static_cast<float>(game.GetSimulationClock().fixed_dt()));
            std::string physics;
            ASSERT_TRUE(game.CaptureOwnerContinuation(physics));
            hashes += Hash(game) + " " + P::StableChecksum(physics) + "\n";
            EXPECT_EQ(delivered->size(), step == 0 ? 0u : 1u);
        }
    }

    void Produce(std::string& bytes, std::string& hashes) {
        auto host = Fresh();
        host->SetReplicatedSimulationAnchors({});
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
        const Vec3 visited(-1000, 40, 1000);
        host->RecordExploredAreas({&visited, 1});
        auto chunk = Support::SchedulerChunk(0, 32);
        chunk->sdf_data.front() = 2.5f;
        chunk->mark_voxel_data_dirty();
        chunk->water_edge_flux.front() = 13;
        ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(chunk));
        host->GetWorldSystem()->SetWaterSimWindowCursor(19);
        Support::ClockTestPlant(host->GetRegistry(), {8, 20, 8});
        ASSERT_NE(host->SpawnGroundObject(7, Vec3{320, 160, 320}, 4, 0), 0u);
        (void)host->GetSimulationEventBus().schedule_at(4, "region.visit", "east", 2);
        ASSERT_NE(host->GetEnergyFieldState(), nullptr);
        ASSERT_TRUE(host->GetEnergyFieldState()->QueueRegionalDeposit(42, 201, -101, 1, 100));
        const auto body = host->GetPhysicsSystem()->create_dynamic_sphere(
            Vec3(4, 40, 4), Vec3(0.25f, 0, 0), 0.3f);
        ASSERT_FALSE(body.IsInvalid());
        const auto boundary = Hash(*host);
        hashes = boundary + "\n";
        RuntimeCheckpointReport report;
        const auto frozen = RuntimeCheckpoint::Capture(*host, report);
        ASSERT_TRUE(frozen) << report.error;
        Trace("capture", report);
        EXPECT_EQ(report.tick, 2u);
        EXPECT_EQ(report.chunks, 1u);
        EXPECT_GT(report.captured_bytes, 0u);
        EXPECT_LE(report.captured_bytes, RuntimeCheckpointLimits::kMaxBytes);
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
        EXPECT_EQ(Hash(*host), boundary);

        // Only the frozen inputs survive. Even the registry and physics are
        // destroyed before the worker serializes the earlier tick.
        ASSERT_NO_FATAL_FAILURE(Continue(*host, hashes));
        chunk->sdf_data.front() = -6.0f;
        chunk->water_edge_flux.front() = 0;
        host.reset();
        ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
        Trace("encode", report);
        EXPECT_EQ(report.authority_hash, boundary);
        EXPECT_EQ(report.transfer_bytes, bytes.size());
        EXPECT_LE(bytes.size(), RuntimeCheckpointLimits::kMaxBytes);
    }

    void Consume(const std::string& bytes, std::string& hashes) {
        RuntimeCheckpointReport report;
        auto world = RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report);
        ASSERT_TRUE(world) << report.error;
        Trace("restore", report);
        auto& session = world->session();
        ASSERT_EQ(session.GetSimulationTickCount(), 2u);
        EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), 3u);
        EXPECT_EQ(session.GetGroundObjects().size(), 1u);
        EXPECT_EQ(session.GetExploredAreas().revision_at({-63, 62}), 1u);
        EXPECT_EQ(session.GetRegistry().view<Luminumbra::Components::PlantTag>().size(), 1u);
        EXPECT_EQ(session.GetWorldSystem()->GetWaterSimWindowCursor(), 19u);
        const auto chunk = session.GetWorldSystem()->find_streamed_chunk({0, 0, 0});
        ASSERT_TRUE(chunk);
        EXPECT_TRUE(chunk->has_terrain_authority());
        EXPECT_TRUE(chunk->has_water_authority());
        ASSERT_FALSE(chunk->sdf_data.empty());
        EXPECT_EQ(chunk->sdf_data.front(), 2.5f);
        ASSERT_FALSE(chunk->water_edge_flux.empty());
        EXPECT_EQ(chunk->water_edge_flux.front(), 13);
        const auto pond = Support::SchedulerChunk(0, 32);
        EXPECT_EQ(chunk->water_depth_mm, pond->water_depth_mm);
        EXPECT_EQ(chunk->water_rest_level, pond->water_rest_level);
        const auto* owners = session.RestoredOwnerContinuation();
        ASSERT_NE(owners, nullptr);
        ASSERT_EQ(owners->bodies.size(), 1u);
        hashes = Hash(session) + "\n";
        EXPECT_EQ(hashes, report.authority_hash + "\n");
        ASSERT_NO_FATAL_FAILURE(Continue(session, hashes));
    }
};

TEST_F(RuntimeCheckpointTest, FoliageRestoresFromAuthorityWithColdIndexes) {
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    host->PinActiveRegion({0, 0}, true);
    auto& registry = host->GetRegistry();
    const auto plant = Support::ClockTestPlant(registry, {8, 20, 8});
    registry.emplace<Luminumbra::Components::SoilFeederComponent>(plant);
    registry.emplace<Luminumbra::Components::WaterSourceComponent>(plant);
    for (int step = 0; step < 4; ++step) {
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
    }
    ASSERT_GT(host->GetFoliageMoisture({8, 20, 8}), 0);
    ASSERT_GT(host->GetFoliageIndexWork().flattened_pages, 0u);
    RuntimeCheckpointReport report;
    const auto checkpoint = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(checkpoint) << report.error;
    std::string bytes;
    ASSERT_TRUE(checkpoint->Encode(bytes, report)) << report.error;
    auto receiver = Fresh();
    receiver->RebuildFoliageEachTickForTesting();
    auto restored = RuntimeCheckpoint::Restore(bytes, std::move(receiver), root.path(), report);
    ASSERT_TRUE(restored) << report.error;
    auto& guest = restored->session();
    guest.SetReplicatedSimulationAnchors({});
    EXPECT_EQ(guest.GetFoliageIndexWork(), GameSession::FoliageIndexWork{});
    EXPECT_EQ(Hash(guest), Hash(*host));
    for (int step = 0; step < 16; ++step) {
        SCOPED_TRACE(step);
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
        ASSERT_NO_FATAL_FAILURE(Advance(guest));
        EXPECT_EQ(guest.GetFieldPages().serialize(), host->GetFieldPages().serialize());
        EXPECT_EQ(Hash(guest), Hash(*host));
    }
    EXPECT_GT(guest.GetFoliageIndexWork().flattened_pages,
              host->GetFoliageIndexWork().flattened_pages);
}

TEST_F(RuntimeCheckpointTest, AVisitorGetsTheSameAnimalsWithTheirBodies) {
    namespace A = luminumbra::ai;
    const auto source = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common";
    for (const auto* folder : {"creatures/species", "sim"}) {
        std::filesystem::create_directories(root.path() / "data/common" / folder);
        std::filesystem::copy(source / folder,
                              root.path() / "data/common" / folder,
                              std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::overwrite_existing);
    }
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    for (int x = -2; x < 2; ++x)
        host->PinActiveRegion({x, 0}, true);
    ASSERT_NO_FATAL_FAILURE(Advance(*host));
    const auto bodies = host->GetRegistry().view<A::CreatureBodyComponent>().size();
    ASSERT_GT(bodies, 0u);
    RuntimeCheckpointReport report;
    std::string bytes;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    auto candidate = Fresh();
    const auto before = Service::work_counts();
    const auto visited =
        RuntimeCheckpoint::Restore(bytes, std::move(candidate), root.path(), report);
    ASSERT_TRUE(visited) << report.error;
    EXPECT_EQ((Service::work_counts() - before).creature_decodes, 1u);
    EXPECT_EQ(visited->session().GetRegistry().view<A::CreatureBodyComponent>().size(), bodies);
    EXPECT_EQ(A::ComputeEcologySubHash(visited->session().GetRegistry()),
              A::ComputeEcologySubHash(host->GetRegistry()));
}

TEST_F(RuntimeCheckpointTest, ARestoredWorldShowsItsFarTerrainWithoutChangingIt) {
    const World::FarWorldAuthorityConfig config{
        {512, 1048576, 64, std::make_shared<World::FarVolumeMemoryPool>(64u * 1024u * 1024u)},
        {{64, 128, 256, 256, 4194304, 16777216, 4194304, 16777216, 131072},
         4,
         {[](const void*) noexcept -> std::uint64_t { return 0; }, nullptr, 1}}};
    std::string error;
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    ASSERT_NO_FATAL_FAILURE(Advance(*host));
    // A temporary world has no saved terrain that the capture could read.
    EXPECT_FALSE(host->EnableFarWorldAuthorityProducer(config, error));

    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    auto world = RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report);
    ASSERT_TRUE(world) << report.error;
    auto& visited = world->session();
    ASSERT_TRUE(visited.EnableFarWorldAuthorityProducer(config, error)) << error;
    auto* producer = visited.GetFarWorldAuthorityProducer();
    ASSERT_NE(producer, nullptr);
    const std::array<P::WorldSaveService::AuthorityWindow, 1> windows{{{0, 0, 0, 0}}};
    ASSERT_TRUE(producer->request_capture(windows));
    for (int tick = 0; tick < 10; ++tick) {
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
        ASSERT_NO_FATAL_FAILURE(Advance(visited));
        visited.PumpFarWorldAuthorityCapture();
        EXPECT_EQ(Hash(visited), Hash(*host)) << "tick " << tick;
    }
    EXPECT_TRUE(producer->capture_status().latest_ready)
        << static_cast<int>(producer->capture_status().error);
}

// Forward one tick to the session's actual field pages and wind binding. Weather
// also samples before water, so arm only at the interior parallelism check.
class WaterWorkerGate final : public Systems::RegionalFieldSource {
public:
    explicit WaterWorkerGate(GameSession& session)
        : m_session(session) {
        m_session.GetWeatherSystem()->BindRegionalSession(*this);
    }
    ~WaterWorkerGate() override {
        m_session.GetWeatherSystem()->BindRegionalSession(m_session);
    }

    bool CanSampleRegionalWeatherInParallel() const noexcept override {
        m_checked.store(true);
        const bool allowed = m_session.CanSampleRegionalWeatherInParallel();
        m_armed.store(allowed);
        return allowed;
    }
    Systems::WeatherSample SampleRegionalWeather(const Vec3& position) const override {
        // Only a claimed grid reaches precipitation sampling. Hold the owner's
        // first grid until a worker has claimed another, whichever starts first.
        if (m_armed.load()) {
            if (Luminumbra::JobSystem::is_worker_thread()) {
                if (m_armed.exchange(false)) {
                    m_claimed.set_value();
                }
            } else {
                EXPECT_EQ(m_ready.wait_for(std::chrono::seconds(5)), std::future_status::ready);
                m_armed.store(false);
            }
        }
        return m_session.SampleRegionalWeather(position);
    }
    bool Checked() const {
        return m_checked.load();
    }
    bool Claimed() const {
        return m_ready.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }

    const Luminumbra::world::WorldClock& GetWorldClock() const override {
        return m_session.GetWorldClock();
    }
    Luminumbra::Vec2 SampleRegionalWind(const Vec3& position,
                                        Systems::WindLayer layer) const override {
        return m_session.SampleRegionalWind(position, layer);
    }
    float SampleRegionalAether(const Vec3& position) const override {
        return m_session.SampleRegionalAether(position);
    }
    std::string ComputeRegionalWindSubHash() const override {
        return m_session.ComputeRegionalWindSubHash();
    }
    std::string ComputeRegionalWeatherSubHash() const override {
        return m_session.ComputeRegionalWeatherSubHash();
    }
    std::string ComputeRegionalAetherSubHash() const override {
        return m_session.ComputeRegionalAetherSubHash();
    }

private:
    GameSession& m_session;
    mutable std::atomic<bool> m_checked{false};
    mutable std::atomic<bool> m_armed{false};
    mutable std::promise<void> m_claimed;
    const std::future<void> m_ready = m_claimed.get_future();
};

TEST_F(RuntimeCheckpointTest, RegionalWaterWorkersFollowFundedInteriors) {
    {
        auto host = Fresh("1337", true);
        ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(Support::SchedulerChunk(0, 16)));
        const std::array anchors{Vec3(40, 0, 40)};
        host->SetReplicatedSimulationAnchors({anchors.begin(), anchors.end()});
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
        ASSERT_TRUE(host->GetFieldPages().has_ambient());
        const auto& water = *host->GetWaterSystem();
        ASSERT_EQ(water.sim_resolution(), 16);
        const auto crests = host->GetWorldSystem()->waterfall_crest_columns();
        ASSERT_FALSE(crests.empty());
        ASSERT_TRUE(std::is_sorted(crests.begin(), crests.end()));
        EXPECT_EQ(host->GetWorldSystem()->waterfall_crest_scan_count(), 1u);
        // Only an actual visited generated crest outside the anchor ring proves
        // crest interiors ran (never treat visits.size() < global_windows as proof).
        const auto visited_generated_crest = [&](const Systems::WaterSystem::RegionalWork& work,
                                                 const Systems::RegionalWater::Columns& ring) {
            const auto ring_end = ring.ids.begin() + static_cast<std::ptrdiff_t>(ring.size);
            return std::any_of(work.visits.begin(), work.visits.end(), [&](Luminumbra::ChunkID id) {
                return !std::binary_search(ring.ids.begin(), ring_end, id) &&
                       std::binary_search(crests.begin(), crests.end(), id);
            });
        };
        const auto initial_ring =
            Systems::RegionalWater::SelectColumns(anchors, {}, host->GetActiveRegionLedger());
        ASSERT_EQ(initial_ring.size, Systems::RegionalWater::kSimulationRingColumns);
        EXPECT_GT(water.regional_work().residents_visited, initial_ring.size);
        bool crest_participated = visited_generated_crest(water.regional_work(), initial_ring);
        constexpr int kMinObservationSteps = 4;
        constexpr int kMaxObservationSteps = 64;
        for (int step = 1;
             step <= kMaxObservationSteps && (step <= kMinObservationSteps || !crest_participated);
             ++step) {
            SCOPED_TRACE(step);
            const auto ring =
                Systems::RegionalWater::SelectColumns(anchors, {}, host->GetActiveRegionLedger());
            const auto admitted = Systems::RegionalWater::SelectColumns(
                anchors, {}, host->GetActiveRegionLedger(), crests);
            ASSERT_EQ(ring.size, Systems::RegionalWater::kSimulationRingColumns);
            ASSERT_GT(admitted.size, ring.size);
            ASSERT_TRUE(host->CanSampleRegionalWeatherInParallel());
            ASSERT_NO_FATAL_FAILURE(WaitForPoolIdle(jobs));
            const WaterWorkerGate gate(*host);
            ASSERT_NO_FATAL_FAILURE(Advance(*host));
            const auto& work = water.regional_work();
            // Keep the generated crest survey here. Only funded interiors count
            // towards the two 512-cell lanes needed to dispatch a helper.
            const bool parallel = work.visits.size() >= 4;
            std::cout << "regional water tick=" << host->GetSimulationTickCount()
                      << " residents=" << work.residents_visited
                      << " interiors=" << work.visits.size() << " checked=" << gate.Checked()
                      << " worker_cells=" << water.regional_worker_cells() << '\n';
            EXPECT_EQ(work.global_windows, 7u);
            EXPECT_EQ(work.residents_visited, admitted.size);
            EXPECT_GT(work.residents_visited, ring.size);
            EXPECT_EQ(gate.Checked(), parallel);
            EXPECT_EQ(gate.Claimed(), parallel);
            EXPECT_EQ(water.regional_worker_cells() > 0, parallel);
            crest_participated = crest_participated || visited_generated_crest(work, ring);
        }
        EXPECT_TRUE(crest_participated);
    }

    {
        // Control a single region with three admitted columns so the below-threshold
        // case stays under the four-grid (two 512-cell lane) minimum on purpose.
        auto below = Fresh();
        below->SetReplicatedSimulationAnchors({});
        below->PinActiveRegion({0, 0}, true);
        std::vector<Luminumbra::ChunkID> below_crests;
        for (std::size_t index = 0; index < 3; ++index) {
            auto chunk = Support::SchedulerChunk(index, 16);
            below_crests.push_back(chunk->get_id());
            ASSERT_TRUE(below->GetWorldSystem()->adopt_streamed_chunk(chunk));
        }
        std::sort(below_crests.begin(), below_crests.end());
        below->GetWorldSystem()->debug_set_waterfall_crest_columns(below_crests);
        ASSERT_NO_FATAL_FAILURE(Advance(*below));
        ASSERT_TRUE(below->GetFieldPages().has_ambient());
        ASSERT_TRUE(below->CanSampleRegionalWeatherInParallel());
        ASSERT_EQ(below->GetWaterSystem()->sim_resolution(), 16);
        ASSERT_NO_FATAL_FAILURE(WaitForPoolIdle(jobs));
        const WaterWorkerGate gate(*below);
        ASSERT_NO_FATAL_FAILURE(Advance(*below));
        const auto& work = below->GetWaterSystem()->regional_work();
        EXPECT_EQ(work.global_windows, 7u);
        EXPECT_EQ(work.border_windows, 0u);
        EXPECT_EQ(work.residents_visited, 3u);
        EXPECT_EQ(work.visits.size(), 3u);
        EXPECT_FALSE(gate.Checked());
        EXPECT_FALSE(gate.Claimed());
        EXPECT_EQ(below->GetWaterSystem()->regional_worker_cells(), 0u);
    }

    {
        // A fresh region beyond the waterfall survey funds only its anchor ring.
        // Exercise the normal session bindings and worker pool with no crest override.
        auto distant = Fresh();
        distant->SetReplicatedSimulationAnchors({Vec3(2088, 0, 40)});
        ASSERT_NO_FATAL_FAILURE(Advance(*distant));
        ASSERT_TRUE(distant->GetFieldPages().has_ambient());
        ASSERT_TRUE(distant->CanSampleRegionalWeatherInParallel());
        ASSERT_NO_FATAL_FAILURE(WaitForPoolIdle(jobs));
        const WaterWorkerGate gate(*distant);
        ASSERT_NO_FATAL_FAILURE(Advance(*distant));
        const auto& work = distant->GetWaterSystem()->regional_work();
        EXPECT_EQ(work.global_windows, 7u);
        EXPECT_EQ(work.residents_visited, Systems::RegionalWater::kSimulationRingColumns);
        EXPECT_EQ(work.visits.size(), 7u);
        EXPECT_TRUE(gate.Checked());
        EXPECT_TRUE(gate.Claimed());
        EXPECT_GT(distant->GetWaterSystem()->regional_worker_cells(), 0u);
    }
}

void RuntimeCheckpointTest::AdvanceSerialWater(GameSession& serial) {
    // A tick entered on another pool's worker must use the serial interior loop.
    // Both worlds retain the ordinary weather and wind wiring and live I/O pools.
    std::uint32_t advanced = 0;
    jobs.wait(jobs.dispatch_batch({[&] {
        advanced = serial.TickSimulation(serial.GetSimulationClock().fixed_dt());
    }}));
    ASSERT_EQ(advanced, 1u);
    ASSERT_FALSE(serial.GetRegionSchedulerFault());
    ASSERT_EQ(serial.GetWaterSystem()->regional_worker_cells(), 0u);
}

void RuntimeCheckpointTest::AdvanceWaterPeer(GameSession& peer,
                                             Luminumbra::JobSystem& pool,
                                             bool require_worker) {
    if (!require_worker) {
        Advance(peer);
        return;
    }
    ASSERT_TRUE(peer.GetFieldPages().has_ambient());
    ASSERT_TRUE(peer.CanSampleRegionalWeatherInParallel());
    ASSERT_NO_FATAL_FAILURE(WaitForPoolIdle(pool));
    const WaterWorkerGate gate(peer);
    ASSERT_NO_FATAL_FAILURE(Advance(peer));
    EXPECT_EQ(peer.GetWaterSystem()->regional_work().visits.size(), 7u);
    EXPECT_TRUE(gate.Checked());
    EXPECT_TRUE(gate.Claimed());
}

void RuntimeCheckpointTest::CheckWaterContinuation(GameSession& serial,
                                                   GameSession& host,
                                                   GameSession& loaded,
                                                   GameSession& guest,
                                                   Luminumbra::JobSystem& guest_jobs) {
    std::size_t loaded_cells = 0, joined_cells = 0;
    for (int step = 0; step < 6; ++step) {
        SCOPED_TRACE(step);
        ASSERT_NO_FATAL_FAILURE(AdvanceSerialWater(serial));
        const auto& work = serial.GetWaterSystem()->regional_work();
        ASSERT_GT(work.water_cells, 0u);
        EXPECT_LE(work.total_cells, 4096u);
        const auto ledger = serial.GetActiveRegionLedger().encode();
        const auto chunks = serial.ComputeChunkStateHash();
        const auto authority = Hash(serial);
        for (auto* peer : {&host, &loaded, &guest}) {
            ASSERT_NO_FATAL_FAILURE(AdvanceWaterPeer(
                *peer, peer == &host ? jobs : guest_jobs, step == 0 && peer != &host));
            EXPECT_EQ(peer->GetWaterSystem()->regional_work(), work);
            EXPECT_EQ(peer->GetActiveRegionLedger().encode(), ledger);
            EXPECT_EQ(peer->ComputeChunkStateHash(), chunks);
            EXPECT_EQ(Hash(*peer), authority);
        }
        loaded_cells += loaded.GetWaterSystem()->regional_worker_cells();
        joined_cells += guest.GetWaterSystem()->regional_worker_cells();
    }
    EXPECT_GT(loaded_cells, 0u);
    EXPECT_GT(joined_cells, 0u);
}

TEST_F(RuntimeCheckpointTest, RegionalWaterMatchesAfterSaveReloadAndJoin) {
    Luminumbra::JobSystem guest_jobs;
    guest_jobs.startup(4);
    auto host = Fresh("1337", true);
    auto serial = Fresh("1337", true, &guest_jobs);
    ASSERT_NE(serial->GetWorldSaveDir().string(), host->GetWorldSaveDir().string());
    const auto pond = Support::SchedulerChunk(0, 16);
    ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(pond));
    ASSERT_TRUE(serial->GetWorldSystem()->adopt_streamed_chunk(Support::SchedulerChunk(0, 16)));
    const Vec3 anchor(40, 0, 40);
    host->SetReplicatedSimulationAnchors({anchor});
    serial->SetReplicatedSimulationAnchors({anchor});
    // Keep the 5x5 ring and one extra crest in the pond's region. Cross-region
    // faces reserve two windows each before any interior grants are made.
    const auto set_crest = [](GameSession& game) {
        game.GetWorldSystem()->debug_set_waterfall_crest_columns(
            {Luminumbra::Chunk::calculate_id({5, 0, 0})});
    };
    set_crest(*host);
    set_crest(*serial);
    std::size_t host_cells = 0;
    for (int step = 0; step < 4; ++step) {
        ASSERT_NO_FATAL_FAILURE(AdvanceSerialWater(*serial));
        // The first tick installs the regional weather binding.
        ASSERT_NO_FATAL_FAILURE(AdvanceWaterPeer(*host, jobs, step == 1));
        ASSERT_TRUE(host->GetFieldPages().has_ambient());
        host_cells += host->GetWaterSystem()->regional_worker_cells();
        EXPECT_EQ(host->GetWaterSystem()->regional_work(),
                  serial->GetWaterSystem()->regional_work());
        EXPECT_EQ(Hash(*host), Hash(*serial));
    }
    ASSERT_GT(host_cells, 0u);
    EXPECT_EQ(host->GetWeatherSystem()->ComputeWeatherSubHash(),
              host->ComputeRegionalWeatherSubHash());
    EXPECT_EQ(host->GetWindFieldSystem()->ComputeWindSubHash(), host->ComputeRegionalWindSubHash());
    ASSERT_GT(host->GetWaterSystem()->regional_work().water_cells, 0u);
    ASSERT_TRUE(std::any_of(pond->water_edge_flux.begin(),
                            pond->water_edge_flux.end(),
                            [](std::int32_t flux) { return flux != 0; }));
    // Capture all authority before saving can evict clean parked columns.
    const auto records = [](GameSession& game) {
        std::map<Luminumbra::ChunkID, std::string> result;
        for (const auto& chunk : game.GetWorldSystem()->snapshot_authoritative_chunks()) {
            if (chunk->has_simulation_authority()) {
                result.emplace(chunk->get_id(), P::SerializeChunkRecordPayloadJson(*chunk));
            }
        }
        return result;
    };
    const auto expected = records(*serial);
    ASSERT_GT(expected.size(), 1u);
    ASSERT_EQ(records(*host), expected);
    ASSERT_TRUE(serial->SaveWorldState());
    ASSERT_TRUE(host->SaveWorldState());
    const auto saved_region = [](GameSession& game) {
        return Support::ReadClockTestFile(Service::region_file_path(game.GetWorldSaveDir(), 0, 0));
    };
    const auto saved = saved_region(*serial);
    ASSERT_FALSE(saved.empty());
    EXPECT_EQ(saved_region(*host), saved);

    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    ASSERT_EQ(report.tick, host->GetSimulationTickCount());
    ASSERT_EQ(report.authority_hash, Hash(*host));
    ASSERT_EQ(report.authority_hash, Hash(*serial));
    for (const auto& [id, payload] : expected) {
        EXPECT_NE(bytes.find(payload), std::string::npos) << id;
    }

    auto loaded = Fresh("1337", false, &guest_jobs);
    ASSERT_TRUE(loaded->LoadWorldStateFrom(host->GetWorldSaveDir())) << loaded->GetWorldOpenError();
    loaded->SetReplicatedSimulationAnchors({anchor});
    const auto joined =
        RuntimeCheckpoint::Restore(bytes, Fresh("1337", false, &guest_jobs), root.path(), report);
    ASSERT_TRUE(joined) << report.error;
    auto& guest = joined->session();
    set_crest(*loaded);
    set_crest(guest);
    ASSERT_EQ(Hash(guest), Hash(*host));
    ASSERT_EQ(Hash(*loaded), Hash(*host));
    ASSERT_NO_FATAL_FAILURE(CheckWaterContinuation(*serial, *host, *loaded, guest, guest_jobs));
}

TEST_F(RuntimeCheckpointTest, PopulatedWetContinuation) {
    std::string bytes, expected, actual;
    // The process harness runs each half in its own private working directory.
    if (std::filesystem::exists("checkpoint.consume")) {
        bytes = Support::ReadClockTestFile("runtime.bin");
        ASSERT_FALSE(bytes.empty());
        ASSERT_NO_FATAL_FAILURE(Consume(bytes, actual));
        ASSERT_TRUE(std::ofstream("resumed.txt", std::ios::binary) << actual);
        return;
    }
    ASSERT_NO_FATAL_FAILURE(Produce(bytes, expected));
    if (std::filesystem::exists("checkpoint.produce")) {
        ASSERT_TRUE(std::ofstream("runtime.bin", std::ios::binary) << bytes);
        ASSERT_TRUE(std::ofstream("uninterrupted.txt", std::ios::binary) << expected);
        return;
    }
    ASSERT_NO_FATAL_FAILURE(Consume(bytes, actual));
    EXPECT_EQ(actual, expected);
}

TEST_F(RuntimeCheckpointTest, ColdAuthorityIsTransferredOrEncodingFailsAtomically) {
    auto host = Fresh("1337", true);
    const auto pond = Support::SchedulerChunk(0, 32);
    auto* world = host->GetWorldSystem();
    ASSERT_TRUE(world->adopt_streamed_chunk(pond));
    ASSERT_TRUE(host->SaveWorldState());
    world->clear_world(host->GetPhysicsSystem());
    world->replace_durable_chunks({pond->get_coords()});
    ASSERT_FALSE(world->find_streamed_chunk(pond->get_coords()));
    const auto expected = Hash(*host);
    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_EQ(report.chunks, 1u);
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    EXPECT_EQ(report.authority_hash, expected);

    const auto directory = host->GetWorldSaveDir();
    std::filesystem::rename(P::WorldSaveService::region_file_path(directory, 0, 0),
                            directory / "unavailable.lmr");
    std::string sentinel = "unchanged";
    EXPECT_FALSE(frozen->Encode(sentinel, report));
    EXPECT_EQ(sentinel, "unchanged");
    EXPECT_FALSE(report.error.empty());
    host.reset();
    const auto resumed = RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report);
    ASSERT_TRUE(resumed) << report.error;
    EXPECT_EQ(Hash(resumed->session()), expected);
    EXPECT_FALSE(resumed->session().GetWorldSystem()->find_streamed_chunk(pond->get_coords()));
    EXPECT_EQ(resumed->session().GetWorldSystem()->durable_chunk_count(), 1u);
}

TEST_F(RuntimeCheckpointTest, RefusesPartialTickReentrancyAndPendingWork) {
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    RuntimeCheckpointReport report;
    bool called = false;
    host->GetSimulationEventBus().subscribe([&](const auto&) {
        called = true;
        EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
        EXPECT_FALSE(report.error.empty());
    });
    host->GetSimulationEventBus().publish(1, "region.visit", "east");
    ASSERT_NO_FATAL_FAILURE(Advance(*host));
    ASSERT_TRUE(called);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;
    host->RecordActiveRegionWork({{0, 0}, 1, 0, 0, 0});
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_EQ(host->GetSimulationTickCount(), 1u);
    auto partial = Fresh();
    ASSERT_EQ(partial->TickSimulation(partial->GetSimulationClock().fixed_dt() / 2), 0u);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*partial, report));
    EXPECT_EQ(partial->GetSimulationTickCount(), 0u);
}

TEST_F(RuntimeCheckpointTest, RefusesQueuedCommandsAndModuleTasks) {
    namespace Commands = Luminumbra::Commands;
    using Luminumbra::world::SessionModuleResult;
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    RuntimeCheckpointReport report;
    int runs = 0;
    Commands::Definition command;
    command.name = "game.count";
    command.description = "Count one run";
    command.state = &runs;
    command.authority = Commands::Authority::Authoritative;
    command.execute = [](void* state, const Commands::Invocation&) {
        ++*static_cast<int*>(state);
        return Commands::Result{};
    };
    ASSERT_EQ(host->RegisterModule("game", {{}, {command}}), SessionModuleResult::Ok);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;
    ASSERT_EQ(host->SubmitCommand("game.count",
                                  {Commands::EntryPoint::Headless,
                                   Commands::Authority::Authoritative,
                                   Commands::Permission::Modify})
                  .status,
              Commands::Status::Queued);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_FALSE(report.error.empty());
    ASSERT_NO_FATAL_FAILURE(Advance(*host));
    EXPECT_EQ(runs, 1);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;

    Luminumbra::world::SessionTask task;
    task.id = "tasks.run";
    task.phase = "Fields";
    task.run = [](void*, const Luminumbra::world::SessionTaskContext&) {
    };
    ASSERT_EQ(host->RegisterModule("tasks", {{task}, {}}), SessionModuleResult::Ok);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    ASSERT_EQ(host->UnregisterModule("tasks"), SessionModuleResult::Ok);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;
}

TEST_F(RuntimeCheckpointTest, RefusesMissingPhysicsOwnerWithoutAcknowledgingEdits) {
    std::vector<Luminumbra::World::PlayerAvatar> roster(1);
    auto host = Fresh();
    auto chunk = Support::SchedulerChunk(0, 32);
    ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(chunk));
    host->ConfigureOwnerContinuation(roster, 1, false, false);
    RuntimeCheckpointReport report;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_NE(report.error.find("physics"), std::string::npos);
    EXPECT_TRUE(chunk->is_voxel_data_dirty());
    EXPECT_EQ(host->GetSimulationTickCount(), 0u);
    roster.clear();
    host->ConfigureOwnerContinuation(roster, 0, false, false);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;
}

TEST_F(RuntimeCheckpointTest, EnforcesBudgetsCancellationAndOwnerRefusal) {
    auto host = Fresh();
    auto chunk = Support::SchedulerChunk(0, 32);
    ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(chunk));
    RuntimeCheckpointReport report;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report, {.bytes = 8}));
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report, {.chunks = 0}));
    EXPECT_FALSE(RuntimeCheckpoint::Capture(
        *host, report, {.capture_time = std::chrono::milliseconds::zero()}));
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::stop_source cancelled;
    cancelled.request_stop();
    std::string output = "unchanged";
    EXPECT_FALSE(frozen->Encode(output, report, cancelled.get_token()));
    EXPECT_EQ(output, "unchanged");
    EXPECT_FALSE(report.error.empty());
    auto& registry = host->GetRegistry();
    registry.emplace<Luminumbra::Components::PlantTag>(registry.create());
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_FALSE(report.error.empty());
    EXPECT_EQ(host->GetSimulationTickCount(), 0u);
    EXPECT_FALSE(host->GetRegionSchedulerFault());
}

void ResealCheckpoint(std::string& bytes) {
    bytes.resize(bytes.size() - 8);
    const auto digest = Luminumbra::Core::Fnv1a64(
        bytes.data(), bytes.size(), Luminumbra::Core::kFnv1a64StandardBasis);
    for (unsigned i = 0; i < 8; ++i)
        bytes.push_back(static_cast<char>((digest >> (8 * i)) & 255));
}

TEST_F(RuntimeCheckpointTest, ReusesCanonicalRecordsAndMatchesRegionDecode) {
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    ASSERT_NO_FATAL_FAILURE(Advance(*host));
    Support::ClockTestPlant(host->GetRegistry(), {8, 20, 8});
    const auto pond = Support::SchedulerChunk(0, 32);
    pond->water_edge_flux.front() = 273;
    const auto land = Support::SchedulerChunk(1, 32);
    land->clear_water_data();
    land->sdf_data.front() = 3.75f;
    ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(pond));
    ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(land));
    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    ASSERT_EQ(report.chunks, 2u);
    const auto expected = Hash(*host);
    host.reset();

    // Force the original region reader to materialize both residents from disk.
    const auto reference = [&] {
        struct ResetBudget {
            ~ResetBudget() {
                Service::set_pending_chunk_admission_byte_limit_for_testing(256u * 1024u * 1024u);
            }
        } const reset;
        Service::set_pending_chunk_admission_byte_limit_for_testing(0);
        auto candidate = Fresh();
        const auto before = Service::work_counts();
        auto world = RuntimeCheckpoint::Restore(bytes, std::move(candidate), root.path(), report);
        EXPECT_EQ((Service::work_counts() - before).chunk_decodes, 2u);
        return world;
    }();
    ASSERT_TRUE(reference) << report.error;
    EXPECT_EQ(Hash(reference->session()), expected);

    auto candidate = Fresh();
    const auto before = Service::work_counts();
    const auto joined =
        RuntimeCheckpoint::Restore(bytes, std::move(candidate), root.path(), report);
    ASSERT_TRUE(joined) << report.error;
    const auto work = Service::work_counts() - before;
    EXPECT_EQ(work.plant_decodes, 1u);
    EXPECT_EQ(work.owners_rewritten, 2u);
    EXPECT_GT(work.bytes_compressed, 0u);
    EXPECT_EQ(work.owners_serialized, 0u);
    EXPECT_EQ(work.chunk_decodes, 0u);
    EXPECT_EQ(Service::pending_chunk_admission_count_for_testing(), 0u);
    EXPECT_EQ(Hash(joined->session()), expected);
    for (const auto& original : std::to_array({pond, land})) {
        const auto coords = original->get_coords();
        const auto left = reference->session().GetWorldSystem()->find_streamed_chunk(coords);
        const auto right = joined->session().GetWorldSystem()->find_streamed_chunk(coords);
        ASSERT_TRUE(left);
        ASSERT_TRUE(right);
        EXPECT_NE(left, right);
        EXPECT_EQ(P::ChunkSnapshotInputBytes(*left), P::ChunkSnapshotInputBytes(*right));
        EXPECT_EQ(left->water_rest_level, right->water_rest_level);
        EXPECT_EQ(left->authority_stamp(), right->authority_stamp());
        EXPECT_EQ(left->water_seed_edit_generation(), right->water_seed_edit_generation());
        EXPECT_EQ(left->sdf_provenance(), right->sdf_provenance());
    }
    ASSERT_NO_FATAL_FAILURE(Advance(reference->session()));
    ASSERT_NO_FATAL_FAILURE(Advance(joined->session()));
    EXPECT_EQ(Hash(reference->session()), Hash(joined->session()));
}

TEST_F(RuntimeCheckpointTest, ResealedDamageCannotReuseAValidRecord) {
    auto host = Fresh();
    const auto pond = Support::SchedulerChunk(0, 32);
    ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(pond));
    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    const auto payload = P::SerializeChunkRecordPayloadJson(*pond);
    const auto start = bytes.find(payload);
    ASSERT_NE(start, std::string::npos);
    ASSERT_TRUE(RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report)) << report.error;
    const auto refuse = [&](std::string damaged, const char* reason) {
        ResealCheckpoint(damaged);
        EXPECT_FALSE(RuntimeCheckpoint::Restore(damaged, Fresh(), root.path(), report));
        EXPECT_EQ(report.error, reason);
    };

    // The ownership flag and little-endian byte count immediately precede the record.
    ASSERT_GE(start, 5u);
    ASSERT_EQ(bytes.at(start - 5), '\1');
    auto damaged = bytes;
    damaged.at(start - 5) = '\0';
    refuse(std::move(damaged), "Invalid checkpoint terrain or water");
    damaged = bytes;
    damaged.replace(start - 4, 4, 4, '\xff');
    refuse(std::move(damaged), "Checkpoint count or field limit");

    damaged = bytes;
    constexpr auto depth = P::SavedInputLimits::kJsonNestingDepth + 1;
    ASSERT_GT(payload.size(), depth);
    damaged.replace(start, depth, depth, '[');
    refuse(std::move(damaged), "Invalid checkpoint terrain or water");
    // A well-formed JSON record with the same chunk data still needs canonical spelling.
    const auto fields = payload.find("\"persisted_fields\"");
    ASSERT_NE(fields, std::string::npos);
    damaged = bytes;
    damaged.at(start + fields + 1) = 'P';
    refuse(std::move(damaged), "Noncanonical checkpoint chunk");

    const auto plants = bytes.find("luminumbra.plants.v2");
    ASSERT_NE(plants, std::string::npos);
    damaged = bytes;
    damaged.at(plants) = 'X';
    ResealCheckpoint(damaged);
    EXPECT_FALSE(RuntimeCheckpoint::Restore(damaged, Fresh(), root.path(), report));
    EXPECT_NE(report.error.find("plant"), std::string::npos) << report.error;
    ASSERT_TRUE(RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report)) << report.error;
}

TEST_F(RuntimeCheckpointTest, RechecksDifferentBytesDuringTheSameRestore) {
    std::string bytes;
    ASSERT_TRUE(Service::prepare_plant_entities({}, bytes));
    ASSERT_FALSE(bytes.empty());
    const auto path = Service::plant_entities_path(root.path());
    std::filesystem::create_directories(path.parent_path());
    ASSERT_TRUE(std::ofstream(path.string(), std::ios::binary) << bytes);
    const Service::CheckpointReadScope reads(bytes, {});
    const auto before = Service::work_counts();
    P::MemberDigest digest;
    std::string error;
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(Service::member_digest(root.path(), Service::kPlantPath, digest, error))
            << error;
        ASSERT_TRUE(digest.present);
    }
    EXPECT_EQ((Service::work_counts() - before).plant_decodes, 1u);
    auto changed = bytes;
    changed.front() = '!';
    ASSERT_TRUE(std::ofstream(path.string(), std::ios::binary) << changed);
    EXPECT_FALSE(Service::member_digest(root.path(), Service::kPlantPath, digest, error));
    EXPECT_EQ((Service::work_counts() - before).plant_decodes, 2u);
    EXPECT_NE(error.find("plant"), std::string::npos) << error;
}

TEST_F(RuntimeCheckpointTest, RejectsIncompatibleTruncatedAndResealedDivergence) {
    auto host = Fresh();
    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    const auto hash = report.authority_hash;
    ASSERT_EQ(hash, Hash(*host));
    ASSERT_GT(bytes.size(), 16u);
    ASSERT_TRUE(RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report)) << report.error;
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, Fresh("42"), root.path(), report));
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes.substr(1), Fresh(), root.path(), report));
    auto incompatible = bytes;
    incompatible.at(6) ^= 1;
    ResealCheckpoint(incompatible);
    EXPECT_FALSE(RuntimeCheckpoint::Restore(incompatible, Fresh(), root.path(), report));
    EXPECT_NE(report.error.find("version"), std::string::npos);
    const auto position = bytes.find(hash);
    ASSERT_NE(position, std::string::npos);
    bytes.at(position) = hash.front() == '0' ? '1' : '0';
    ResealCheckpoint(bytes);
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report));
    EXPECT_NE(report.error.find("authority verification"), std::string::npos);
    EXPECT_EQ(Hash(*host), hash);
    EXPECT_EQ(host->GetSimulationTickCount(), 0u);
}

// A game rule outside the engine. It feeds the energy field from its own counter.
struct TideModule {
    std::uint64_t ticks = 0;
    std::size_t padding = 0;
    bool refuse = false;

    static Luminumbra::world::SessionModule Make(TideModule& tide) {
        Luminumbra::world::SessionTask task;
        task.id = "tide.step";
        task.phase = "Creatures";
        task.state = &tide;
        task.run = [](void* state, const Luminumbra::world::SessionTaskContext& context) {
            auto& self = *static_cast<TideModule*>(state);
            ++self.ticks;
            (void)context.session.GetEnergyFieldState()->QueueRegionalDeposit(
                context.tick * 16 + 1,
                201,
                -101,
                1,
                static_cast<std::uint32_t>(self.ticks % 7 + 1) * 100u);
        };
        Luminumbra::world::SessionModule module;
        module.tasks.push_back(std::move(task));
        module.checkpoint = Luminumbra::world::SessionModuleState{
            .version = 3,
            .max_bytes = 32,
            .state = &tide,
            .capture =
                [](const void* state, std::string& bytes) {
                    const auto& self = *static_cast<const TideModule*>(state);
                    bytes = std::to_string(self.ticks) + std::string(self.padding, ' ');
                    return !self.refuse;
                },
            .restore =
                [](void* state, std::string_view bytes) {
                    auto& self = *static_cast<TideModule*>(state);
                    if (self.refuse || bytes.empty() || bytes.size() > 19 ||
                        bytes.find_first_not_of("0123456789") != std::string_view::npos)
                        return false;
                    self.ticks = std::stoull(std::string(bytes));
                    return true;
                }};
        return module;
    }
};

TEST_F(RuntimeCheckpointTest, ModuleStateContinuesAndIncompatibleModulesRefuse) {
    using Luminumbra::world::SessionModuleResult;
    TideModule live;
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    ASSERT_EQ(host->RegisterModule("tide", TideModule::Make(live)), SessionModuleResult::Ok);
    for (int i = 0; i < 3; ++i)
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
    ASSERT_EQ(live.ticks, 3u);
    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;

    TideModule resumed;
    auto candidate = Fresh();
    ASSERT_EQ(candidate->RegisterModule("tide", TideModule::Make(resumed)),
              SessionModuleResult::Ok);
    const auto world = RuntimeCheckpoint::Restore(bytes, std::move(candidate), root.path(), report);
    ASSERT_TRUE(world) << report.error;
    EXPECT_EQ(resumed.ticks, 3u);
    std::string changed = Hash(*host);
    for (int i = 0; i < 6; ++i) {
        ASSERT_NO_FATAL_FAILURE(Advance(*host));
        ASSERT_NO_FATAL_FAILURE(Advance(world->session()));
        ASSERT_EQ(Hash(*host), Hash(world->session())) << "step " << i;
    }
    EXPECT_NE(Hash(*host), changed);
    EXPECT_EQ(resumed.ticks, live.ticks);

    const auto refused = [&](const std::string& input, const auto& configure) {
        TideModule other;
        auto receiver = Fresh();
        configure(*receiver, other);
        const auto result =
            RuntimeCheckpoint::Restore(input, std::move(receiver), root.path(), report);
        EXPECT_FALSE(result);
        return report.error;
    };
    EXPECT_NE(refused(bytes, [](GameSession&, TideModule&) {}).find("roster"), std::string::npos);
    EXPECT_NE(refused(bytes,
                      [](GameSession& session, TideModule& other) {
                          auto module = TideModule::Make(other);
                          module.checkpoint->version = 4;
                          ASSERT_EQ(session.RegisterModule("tide", module),
                                    SessionModuleResult::Ok);
                      })
                  .find("Incompatible checkpoint module"),
              std::string::npos);
    EXPECT_NE(refused(bytes,
                      [](GameSession& session, TideModule& other) {
                          auto module = TideModule::Make(other);
                          module.tasks.front().phase = "Agents";
                          ASSERT_EQ(session.RegisterModule("tide", module),
                                    SessionModuleResult::Ok);
                      })
                  .find("Incompatible checkpoint module"),
              std::string::npos);
    EXPECT_NE(refused(bytes,
                      [](GameSession& session, TideModule& other) {
                          other.refuse = true;
                          ASSERT_EQ(session.RegisterModule("tide", TideModule::Make(other)),
                                    SessionModuleResult::Ok);
                      })
                  .find("module restore refused"),
              std::string::npos);
    const auto same = [](GameSession& session, TideModule& other) {
        ASSERT_EQ(session.RegisterModule("tide", TideModule::Make(other)), SessionModuleResult::Ok);
    };
    // The module record is last: one byte of state, then the eight byte seal.
    auto corrupt = bytes;
    corrupt.at(corrupt.size() - 9) = 'x';
    ResealCheckpoint(corrupt);
    EXPECT_NE(refused(corrupt, same).find("module restore refused"), std::string::npos);
    auto oversized = bytes;
    oversized.at(oversized.size() - 12) = 1;
    ResealCheckpoint(oversized);
    EXPECT_NE(refused(oversized, same).find("limit"), std::string::npos);
    auto trailing = bytes;
    trailing.insert(trailing.size() - 8, 1, '\0');
    ResealCheckpoint(trailing);
    EXPECT_NE(refused(trailing, same).find("Trailing"), std::string::npos);
}

// Joining compares this fingerprint. It must refuse exactly the builds that discovery refuses.
TEST_F(RuntimeCheckpointTest, FingerprintFollowsTheDiscoveryVersionRule) {
    namespace Net = Luminumbra::Net;
    const auto world = Fresh();
    std::vector<Net::SessionProtocol> builds;
    for (const auto& [major, minor, patch] : std::vector<std::array<std::uint16_t, 3>>{{0, 5, 0},
                                                                                       {0, 5, 1},
                                                                                       {0, 9, 0},
                                                                                       {1, 0, 0},
                                                                                       {1, 0, 7},
                                                                                       {1, 1, 0},
                                                                                       {1, 1, 7},
                                                                                       {2, 0, 0}}) {
        auto build = Net::CurrentSessionProtocol();
        build.major = major;
        build.minor = minor;
        build.patch = patch;
        builds.push_back(build);
    }
    EXPECT_EQ(RuntimeCheckpoint::Fingerprint(*world, builds[3]),
              RuntimeCheckpoint::Fingerprint(*world, builds[4]));
    EXPECT_NE(RuntimeCheckpoint::Fingerprint(*world, builds[3]),
              RuntimeCheckpoint::Fingerprint(*world, builds[5]));
    for (const auto& host : builds) {
        for (const auto& player : builds) {
            Net::DiscoveryIdentity listed, local;
            listed.protocol = host;
            local.protocol = player;
            EXPECT_EQ(RuntimeCheckpoint::Fingerprint(*world, host) ==
                          RuntimeCheckpoint::Fingerprint(*world, player),
                      Net::CompareDiscoveryIdentity(local, listed) == Net::ServerMismatch::None)
                << host.major << '.' << host.minor << '.' << host.patch << " and " << player.major
                << '.' << player.minor << '.' << player.patch;
        }
    }
    EXPECT_EQ(RuntimeCheckpoint::Fingerprint(*world),
              RuntimeCheckpoint::Fingerprint(*world, Net::CurrentSessionProtocol()));
}

TEST_F(RuntimeCheckpointTest, ModuleCodecIsBoundedAndUncapturedStateIsReported) {
    using Luminumbra::world::SessionModuleResult;
    using Luminumbra::world::SessionModuleState;
    TideModule tide;
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    for (const auto& spoil :
         {+[](SessionModuleState& codec) { codec.version = 0; },
          +[](SessionModuleState& codec) { codec.max_bytes = 0; },
          +[](SessionModuleState& codec) { codec.max_bytes = SessionModuleState::kMaxBytes + 1; },
          +[](SessionModuleState& codec) { codec.capture = nullptr; },
          +[](SessionModuleState& codec) {
              codec.restore = nullptr;
          }}) {
        auto module = TideModule::Make(tide);
        if (!module.checkpoint) {
            FAIL() << "module.checkpoint is missing";
        }
        spoil(*module.checkpoint);
        EXPECT_EQ(host->RegisterModule("tide", module), SessionModuleResult::InvalidModule);
    }
    ASSERT_EQ(host->RegisterModule("tide", TideModule::Make(tide)), SessionModuleResult::Ok);
    Luminumbra::Commands::Definition command;
    command.name = "aside.note";
    command.description = "Keep a private note";
    command.authority = Luminumbra::Commands::Authority::Authoritative;
    command.execute = [](void*, const Luminumbra::Commands::Invocation&) {
        return Luminumbra::Commands::Result{};
    };
    ASSERT_EQ(host->RegisterModule("aside", {{}, {command}}), SessionModuleResult::Ok);
    RuntimeCheckpointReport report;
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*host, report)) << report.error;
    EXPECT_NE(std::ranges::find(report.not_captured, "module aside"), report.not_captured.end());
    EXPECT_EQ(std::ranges::find(report.not_captured, "module tide"), report.not_captured.end());
    tide.padding = 32;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_NE(report.error.find("tide"), std::string::npos);
    tide.padding = 0;
    tide.refuse = true;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    EXPECT_EQ(host->GetSimulationTickCount(), 0u);
}

TEST_F(RuntimeCheckpointTest, ReleasedAvatarSlotsCompactBeforeCapture) {
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    auto& physics = *host->GetPhysicsSystem();
    std::vector<Luminumbra::World::PlayerAvatar> roster;
    const auto join = [&](float x) {
        Luminumbra::World::PlayerAvatar avatar;
        avatar.position = {x, 60, 4};
        avatar.player_id =
            static_cast<std::uint32_t>(physics.create_avatar_character(avatar.position));
        const auto at = std::min<std::size_t>(avatar.player_id, roster.size());
        roster.insert(roster.begin() + static_cast<std::ptrdiff_t>(at), avatar);
    };
    const auto step = [](GameSession& session,
                         std::vector<Luminumbra::World::PlayerAvatar>& avatars) {
        // The tick steps the avatars itself; the roster then follows their bodies.
        Advance(session);
        const auto& bodies = *session.GetPhysicsSystem();
        for (std::size_t i = 0; i < avatars.size(); ++i) {
            avatars[i].position = bodies.get_avatar_position(i);
            avatars[i].velocity = bodies.get_avatar_velocity(i);
        }
    };
    join(2);
    join(6);
    join(10);
    host->ConfigureOwnerContinuation(roster, 3, false, false);
    ASSERT_NO_FATAL_FAILURE(step(*host, roster));
    physics.remove_avatar_character(1);
    roster.erase(roster.begin() + 1);
    host->ConfigureOwnerContinuation(roster, 2, false, false);
    RuntimeCheckpointReport report;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report));
    ASSERT_EQ(physics.compact_avatar_characters(), (std::vector<std::size_t>{0, 2}));
    ASSERT_EQ(physics.avatar_character_slot_count(), 2u);
    roster[1].player_id = 1;
    EXPECT_FLOAT_EQ(physics.get_avatar_position(1).x, 10.0f);
    join(14);
    ASSERT_EQ(roster.back().player_id, 2u);
    host->ConfigureOwnerContinuation(roster, 3, false, false);
    ASSERT_NO_FATAL_FAILURE(step(*host, roster));

    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    const auto world = RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report);
    ASSERT_TRUE(world) << report.error;
    ASSERT_EQ(world->avatars().size(), 3u);
    for (int i = 0; i < 4; ++i) {
        physics.set_avatar_wish_velocity(1, {1.5f, -0.5f});
        world->session().GetPhysicsSystem()->set_avatar_wish_velocity(1, {1.5f, -0.5f});
        ASSERT_NO_FATAL_FAILURE(step(*host, roster));
        ASSERT_NO_FATAL_FAILURE(step(world->session(), world->avatars()));
        std::string left, right;
        ASSERT_TRUE(host->CaptureOwnerContinuation(left));
        ASSERT_TRUE(world->session().CaptureOwnerContinuation(right));
        EXPECT_EQ(P::StableChecksum(left), P::StableChecksum(right)) << "step " << i;
        EXPECT_EQ(Hash(*host), Hash(world->session())) << "step " << i;
    }
}

// Prints the size and time of a larger wet world. Only sizes are asserted: the elapsed
// time belongs to the machine.
TEST_F(RuntimeCheckpointTest, SixtyFourWetChunksStayBounded) {
    auto host = Fresh();
    host->SetReplicatedSimulationAnchors({});
    for (std::size_t i = 0; i < 64; ++i)
        ASSERT_TRUE(host->GetWorldSystem()->adopt_streamed_chunk(Support::SchedulerChunk(i, 32)));
    RuntimeCheckpointReport report;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    Trace("capture", report);
    EXPECT_EQ(report.chunks, 64u);
    const auto captured = report.captured_bytes;
    std::string bytes;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    Trace("encode", report);
    EXPECT_LE(bytes.size(), RuntimeCheckpointLimits::kMaxBytes);
    const auto world = RuntimeCheckpoint::Restore(bytes, Fresh(), root.path(), report);
    ASSERT_TRUE(world) << report.error;
    Trace("restore", report);
    EXPECT_EQ(Hash(world->session()), Hash(*host));
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report, {.bytes = captured - 1}));
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*host, report, {.chunks = 63}));
}
} // namespace
