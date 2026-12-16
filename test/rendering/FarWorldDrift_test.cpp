#include "../support/GameSessionTestWorld.h"
#include "core/Environment.h"
#include "core/JobSystem.h"
#include "luminumbra_client/rendering/FarWorldSessionLimits.h"
#include "world/FarTierTable.h"
#include "world/FarWorldCapturePlan.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <latch>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using namespace Luminumbra::World;
using world::GameSession;

struct Station {
    int x, z;
    bool operator==(const Station&) const = default;
};

constexpr int kSwap = 20, kTurn = 30, kFinish = 40;
constexpr Station Position(int step) {
    // Eight straight strides, 22 along a 3-4-5 diagonal, then retrace ten.
    if (step <= 8)
        return {-8104 + 500 * step, -5304};
    const int diagonal = (step <= kTurn ? step : 2 * kTurn - step) - 8;
    return {-4104 + 300 * diagonal, -5304 + 400 * diagonal};
}

// Integer point-to-rectangle distances. Scan a padded square around the camera
// cell in canonical order, independently of the scheduler's bounds and helpers.
std::vector<FarTileKey> Oracle(Station camera) {
    std::vector<FarTileKey> expected;
    for (std::size_t i = 0; i < kFarTierTable.size(); ++i) {
        const auto& tier = kFarTierTable[i];
        const std::int64_t edge = tier.tile_edge_meters;
        const std::int64_t radius =
            tier.outer_radius_meters + (i + 1 < kFarTierCount ? tier.brick_edge_meters : 0u);
        const auto reach = radius / edge + 2;
        const auto gap = [edge](std::int64_t point, std::int64_t cell) {
            return point - std::clamp(point, cell * edge, (cell + 1) * edge);
        };
        // Integer division truncates toward zero. The padding includes the
        // extra negative cell and both closed-radius contacts on grid lines.
        for (auto z = camera.z / edge - reach; z <= camera.z / edge + reach; ++z) {
            for (auto x = camera.x / edge - reach; x <= camera.x / edge + reach; ++x) {
                const auto dx = gap(camera.x, x), dz = gap(camera.z, z);
                if (dx * dx + dz * dz <= radius * radius)
                    expected.push_back({static_cast<std::uint8_t>(i + 1), x, z});
            }
        }
    }
    return expected;
}

testing::AssertionResult Matches(std::span<const FarTileKey> actual, Station camera) {
    const auto expected = Oracle(camera);
    const auto difference = std::ranges::mismatch(expected, actual);
    if (difference.in1 == expected.end() && difference.in2 == actual.end())
        return testing::AssertionSuccess();
    auto failure = testing::AssertionFailure();
    failure << "Wanted mismatch at (" << camera.x << ", " << camera.z << ")";
    if (difference.in1 != expected.end())
        failure << " expected V" << int(difference.in1->tier) << " (" << difference.in1->tx << ", "
                << difference.in1->tz << ")";
    if (difference.in2 != actual.end())
        failure << " got V" << int(difference.in2->tier) << " (" << difference.in2->tx << ", "
                << difference.in2->tz << ")";
    return failure;
}

TEST(FarWorldDrift, WrongCameraWithIdenticalTierCountsFails) {
    FarWorldCapturePlan plan(std::make_shared<FarVolumeMemoryPool>(1024 * 1024));
    const auto camera = Position(kSwap);
    ASSERT_EQ(plan.SetWanted(camera.x, camera.z), FarWorldCapturePlan::Error::None);
    const Station wrong{camera.x + static_cast<int>(kFarTierTable.back().tile_edge_meters),
                        camera.z};
    const auto displaced = Oracle(wrong);
    for (std::size_t tier = 1; tier <= kFarTierCount; ++tier) {
        ASSERT_EQ(std::ranges::count(plan.wanted_keys(), tier, &FarTileKey::tier),
                  std::ranges::count(displaced, tier, &FarTileKey::tier));
    }
    EXPECT_TRUE(Matches(plan.wanted_keys(), camera));
    EXPECT_FALSE(Matches(plan.wanted_keys(), wrong));
}

// JobSystem reads its service-order seed at startup. Restore the environment
// after both pools are gone, including on a fatal assertion.
struct JobOrder {
    static constexpr auto name = "LUMINUMBRA_JOB_THROTTLE";
    std::optional<std::string> previous = Core::ReadEnvironment(name);
    static int Set(const char* seed) {
#if defined(_WIN32)
        return _putenv_s(name, seed ? seed : "");
#else
        return seed ? setenv(name, seed, 1) : unsetenv(name);
#endif
    }
    ~JobOrder() {
        EXPECT_EQ(Set(previous ? previous->c_str() : nullptr), 0);
    }
};

// Hold the only far worker until the entire batch is queued. Shutdown joins
// the worker before the owner observes results. No polling or timed sleeps.
struct Batch {
    JobSystem& jobs;
    std::latch started{1}, release{1};
    explicit Batch(JobSystem& pool)
        : jobs(pool) {
        jobs.startup(1);
        jobs.dispatch([this] {
            started.count_down();
            release.wait();
        });
        started.wait();
    }
    ~Batch() {
        release.count_down();
        jobs.shutdown();
    }
};

struct RouteResult {
    std::vector<FarTileKey> service_order;
    std::array<std::string, 2> chunk, composite;
};

void Capture(GameSession& session, RouteResult& run, std::size_t index) {
    const auto result =
        session.CaptureAuthorityHashes({}, Persistence::AuthorityCaptureParts::Composite);
    if (!result.capture) {
        FAIL() << "Missing authority hashes";
    }
    run.chunk[index] = result.capture->chunk;
    run.composite[index] = result.capture->composite;
    ASSERT_FALSE(run.chunk[index].empty());
    ASSERT_FALSE(run.composite[index].empty());
}

// Follow the same edited chunk through live, parked and live authority.
struct TerrainProbe {
    IVec3 edited{};
    std::vector<float> original;

    void Stream(GameSession& session, Station camera, int step, float edit_radius) {
        auto& world = *session.GetWorldSystem();
        const float x = static_cast<float>(camera.x), z = static_cast<float>(camera.z);
        const Vec3 ground{x, world.GetTerrainHeightAt(x, z), z};
        ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt(), true), 1u);
        // One activation interval per station. Only the first update advances water.
        for (int frame = 0; frame < 4; ++frame) {
            world.update(session.GetRegistry(), ground, nullptr, frame == 0);
            world.wait_for_streaming_jobs();
        }
        world.sync_water_authority();
        const auto anchor = Systems::SHIELD_WorldSystem::world_to_chunk_coords(ground);
        ASSERT_NE(world.find_streamed_chunk(anchor), nullptr);
        if (step == kSwap) {
            ASSERT_TRUE(world.PrepareTerrainVoxelEdit(ground, edit_radius));
            ASSERT_GT(world.EditTerrainVoxel(ground, edit_radius, false, nullptr), 0);
            world.wait_for_streaming_jobs();
            edited = anchor;
        }
    }

    void
    Check(GameSession& session, const FarWorldAuthorityProducer::SourceCapture& source, int step) {
        if (step != kSwap && step != kTurn && step != kFinish)
            return;
        const auto record =
            std::ranges::find(source.published, edited, &FarWorldAuthorityProducer::Image::coords);
        ASSERT_NE(record, source.published.end());
        ASSERT_TRUE(record->terrain_authority);
        ASSERT_EQ(record->parked, step == kTurn);
        const auto live = session.GetWorldSystem()->find_streamed_chunk(edited);
        ASSERT_EQ(live == nullptr, step == kTurn);
        if (live) {
            ASSERT_TRUE(std::ranges::equal(live->sdf_data, record->sdf));
        }
        if (step == kSwap) {
            original.assign(record->sdf.begin(), record->sdf.end());
            ASSERT_FALSE(original.empty());
        } else {
            ASSERT_TRUE(std::ranges::equal(record->sdf, original));
        }
    }
};

void CheckResidency(const FarVolumeResidency& owner,
                    std::span<const FarVolumeWantedRequest> requests) {
    const auto tiers = owner.Snapshot();
    std::array<std::size_t, kFarTierCount> counts{};
    for (const auto& request : requests) {
        const auto observation = owner.Observe(request.identity.key);
        if (!observation) {
            FAIL() << "Missing wanted tile";
        }
        const auto& entry = *observation;
        ASSERT_EQ(entry.desired, request.identity);
        ++counts[entry.desired.key.tier - 1];
        const bool settled = entry.eligibility == FarVolumeEligibility::Settled;
        ASSERT_EQ(IsFarTileCovering(entry.coverage), settled);
        if (settled) {
            ASSERT_EQ(entry.coverage.state, FarTileState::Empty);
            ASSERT_EQ(entry.built_identity, request.identity);
        }
    }
    for (std::size_t i = 0; i < tiers.size(); ++i) {
        ASSERT_EQ(tiers[i].wanted, counts[i]);
        ASSERT_EQ(tiers[i].request_rejected + tiers[i].budget_evicted, 0u);
        ASSERT_EQ(tiers[i].covering, tiers[i].settled);
        ASSERT_LE(tiers[i].covering, tiers[i].empty_pairs);
    }
}

// Real queue, compiler and Empty upload path. Keep the saved-world capture
// on the owner. Only one worker appends to service_order, before the join.
FarVolumeAuthorityProducer DryField(RouteResult& run) {
    return [&run](const FarVolumeWantedRequest& request, auto&) {
        return FarVolumeAuthority{
            request.identity.content_hash,
            FarCaveMode::BandLimited,
            FarVolumeNumericProfile::RawFloat,
            [&run, key = request.identity.key, first = true](std::int64_t, std::int64_t) mutable {
                if (first) {
                    run.service_order.push_back(key);
                    first = false;
                }
                return 0.0f;
            },
            [](const FarVolumePosition&, float, std::uint32_t, FarCaveMode) {
                return FarVolumeSample{3.0f, 7};
            }};
    };
}

struct DriftResidency {
    static constexpr std::uint64_t dry_content = 1;
    static constexpr FarTileKey home{1, -1, -1};
    JobSystem builds;
    FarVolumeTierMemory memory;
    FarVolumeAuthorityProducer field;
    FarVolumeResidency owner;
    std::uint64_t upload_bytes;
    std::optional<Batch> batch;
    std::vector<FarTileKey> previous;

    static FarVolumeResidencyLimits OnePerTier(FarVolumeResidencyLimits limits) {
        for (auto& queue : limits.queues)
            queue.result_slots = 1;
        return limits;
    }

    DriftResidency(const FarWorldExperimentalLimits& limits, RouteResult& run)
        : memory(limits.budgets)
        , field(DryField(run))
        , owner(builds, memory, OnePerTier(limits.residency))
        , upload_bytes(limits.frame.upload_bytes) {}

    void Visit(int step,
               Station camera,
               std::span<const FarTileKey> wanted,
               std::uint64_t epoch,
               std::uint64_t generation) {
        const auto [x, z] = camera;
        std::vector<FarVolumeWantedRequest> requests;
        const auto water =
            std::make_shared<FarWorldConstantWaterObservation>(dry_content, false, 0);
        for (const auto& key : wanted) {
            FarVolumeTileKey tile;
            ASSERT_TRUE(ToFarVolumeTileKey(key, tile));
            FarVolumeCoverageIntent intent{tile, {}};
            if (step != 0)
                intent.extra_span = FarVolumeCoverageSpan{-272, 0};
            // Keep the fixture content fixed so the epoch alone fences the swap.
            requests.push_back({{epoch, dry_content, 0, key, generation, step == 0 ? 1u : 2u},
                                intent,
                                0,
                                water,
                                FarWorldWaterBound{true, 0, 0}});
        }
        // Prove these invalidations affect retained keys, not just departures.
        if (step == 1 || step == kSwap) {
            std::size_t retained = 0;
            for (const auto& key : wanted) {
                const auto old = owner.Observe(key);
                if (old && old->eligibility == FarVolumeEligibility::Building)
                    ++retained;
            }
            ASSERT_EQ(retained, kFarTierCount);
        }
        ASSERT_TRUE(owner.ReplaceWanted(requests));
        for (const auto& key : previous) {
            if (!std::binary_search(wanted.begin(), wanted.end(), key)) {
                ASSERT_FALSE(owner.Observe(key));
            }
        }
        previous.assign(wanted.begin(), wanted.end());

        // Let step zero finish, then supersede its uncollected results by span.
        // Step 19 stays queued until the new world has replaced its requests.
        if (step == 1 || step == kSwap) {
            ASSERT_EQ(batch.has_value(), step == kSwap);
            batch.reset();
            const auto stale = owner.AdvanceFrame(x, z, {0, kFarTierCount, upload_bytes}, {}, {});
            ASSERT_EQ(stale.completed, 0u);
            ASSERT_EQ(stale.uploaded, 0u);
            ASSERT_EQ(stale.rejected, 0u);
            for (const auto& tier : owner.Snapshot()) {
                ASSERT_EQ(tier.covering, 0u);
            }
        }
        if (step == kFinish) {
            const auto returned = owner.Observe(home);
            if (!returned) {
                FAIL() << "Re-entered tile was absent";
            }
            ASSERT_FALSE(IsFarTileCovering(returned->coverage));
        }
        if (step == 0 || step == 1 || step == kSwap - 1 || step == kSwap || step == kTurn ||
            step == kFinish) {
            batch.emplace(builds);
            const auto dispatched = owner.AdvanceFrame(x, z, {kFarTierCount, 0, 0}, field, {});
            ASSERT_EQ(dispatched.dispatched, kFarTierCount);
            ASSERT_EQ(builds.get_runtime_stats().normal_priority_queue_depth, kFarTierCount);
            for (const auto& tier : owner.Snapshot()) {
                ASSERT_EQ(tier.building, 1u);
            }
            if (step != kSwap - 1)
                batch.reset();
            if (step != 0 && step != kSwap - 1) {
                const auto ready = owner.AdvanceFrame(x, z, {}, {}, {});
                ASSERT_EQ(ready.completed, kFarTierCount);
                for (const auto& tier : owner.Snapshot()) {
                    ASSERT_EQ(tier.ready, 1u);
                }
                const auto settled =
                    owner.AdvanceFrame(x, z, {0, kFarTierCount, upload_bytes}, {}, {});
                ASSERT_EQ(settled.uploaded, kFarTierCount);
            }
        }
        ASSERT_NO_FATAL_FAILURE(CheckResidency(owner, requests));
        if (step == kSwap || step == kFinish) {
            const auto resident = owner.Observe(home);
            if (!resident) {
                FAIL() << "Expected a resident home tile";
            }
            ASSERT_TRUE(IsFarTileCovering(resident->coverage));
        }
        if (step == kTurn) {
            ASSERT_FALSE(owner.Observe(home));
        }
    }
};

void Drive(const char* seed, float edit_radius, RouteResult& run) {
    SCOPED_TRACE(seed);
    const JobOrder restore;
    ASSERT_EQ(JobOrder::Set(seed), 0);
    const TestSupport::HeadlessRoot root;
    JobSystem streaming;
    streaming.startup(1);
    GameSession session;
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&streaming);
    auto limits = FarWorldSessionLimits([](const void*) noexcept -> std::uint64_t { return 0; });
    limits.source.memory = std::make_shared<FarVolumeMemoryPool>(128u * 1024u * 1024u);
    FarWorldCapturePlan plan(limits.source.memory);
    GameSession::FarCaptureBinding binding;
    DriftResidency residency(limits.rendering, run);
    TerrainProbe probe;
    double travelled = 0;
    for (int step = 0; step <= kFinish; ++step) {
        const auto camera = Position(step);
        SCOPED_TRACE(testing::Message()
                     << "step " << step << " (" << camera.x << ", " << camera.z << ")");
        if (step != 0) {
            const auto last = Position(step - 1);
            const int dx = camera.x - last.x, dz = camera.z - last.z;
            const auto distance = std::hypot(dx, dz);
            ASSERT_DOUBLE_EQ(distance, 500);
            travelled += distance;
        }
        ASSERT_LE(camera.x * camera.x + camera.z * camera.z, 32'000 * 32'000);
        if (step == 0 || step == kSwap) {
            if (step == kSwap) {
                ASSERT_NO_FATAL_FAILURE(Capture(session, run, 0));
            }
            plan.Reset();
            ASSERT_TRUE(session.CreateWorld(
                step ? "Return" : "Outbound", step ? "7331" : "1337", "default"));
            if (step == kSwap) {
                ASSERT_TRUE(binding.producer->retired());
            }
            std::string error;
            ASSERT_TRUE(
                session.EnableFarWorldAuthorityProducer({limits.source, limits.capture}, error))
                << error;
            const auto old_epoch = binding.epoch;
            binding = session.AcquireFarWorldCaptureBinding();
            ASSERT_TRUE(binding.current());
            ASSERT_GT(binding.epoch, old_epoch);
            session.GetWorldSystem()->debug_set_streaming_radius_cap(1);
        }
        ASSERT_NO_FATAL_FAILURE(probe.Stream(session, camera, step, edit_radius));
        const float x = static_cast<float>(camera.x), z = static_cast<float>(camera.z);
        ASSERT_EQ(plan.SetWanted(x, z), FarWorldCapturePlan::Error::None);
        const auto wanted = plan.wanted_keys();
        ASSERT_TRUE(Matches(wanted, camera));
        auto& producer = *binding.producer;
        ASSERT_TRUE(producer.request_capture(plan.source_windows()));
        ASSERT_TRUE(session.PumpFarWorldAuthorityCapture(true));
        producer.pump_capture(limits.warmup_operations_per_pump);
        ASSERT_TRUE(producer.capture_status().latest_ready)
            << static_cast<int>(producer.capture_status().error) << " "
            << producer.capture_read_error();
        const auto* source = producer.capture();
        ASSERT_NE(source, nullptr);
        ASSERT_EQ(source->window_count, wanted.size());
        ASSERT_NO_FATAL_FAILURE(probe.Check(session, *source, step));

        ASSERT_NO_FATAL_FAILURE(
            residency.Visit(step, camera, wanted, binding.epoch, source->committed.generation));
    }
    ASSERT_DOUBLE_EQ(travelled, 20'000);
    ASSERT_EQ(Position(kFinish), Position(kSwap));
    ASSERT_EQ(run.service_order.size(), 5 * kFarTierCount);
    ASSERT_NO_FATAL_FAILURE(Capture(session, run, 1));
}

TEST(FarWorldDrift, TwentyKilometresPreserveAuthorityAcrossJobOrders) {
    RouteResult fifo, shuffled, altered;
    ASSERT_NO_FATAL_FAILURE(Drive("0", 2.0f, fifo));
    ASSERT_NO_FATAL_FAILURE(Drive("42", 2.0f, shuffled));
    EXPECT_TRUE(std::ranges::is_permutation(fifo.service_order, shuffled.service_order));
    EXPECT_NE(fifo.service_order, shuffled.service_order);
    EXPECT_EQ(fifo.chunk, shuffled.chunk);
    EXPECT_EQ(fifo.composite, shuffled.composite);

    ASSERT_NO_FATAL_FAILURE(Drive("0", 3.0f, altered));
    EXPECT_EQ(fifo.chunk.front(), altered.chunk.front());
    EXPECT_EQ(fifo.composite.front(), altered.composite.front());
    EXPECT_NE(fifo.chunk.back(), altered.chunk.back());
    EXPECT_NE(fifo.composite.back(), altered.composite.back());
}
} // namespace
