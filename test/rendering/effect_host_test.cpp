// The effect host that runs the sample field effect in the game: bounds,
// budget refusals, repeatability and isolation from simulation state.

#include "app/EffectFrame.h"
#include "luminumbra_common/core/FieldService.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/core/SimulationClock.h"
#include "rendering/EffectHost.h"
#include "rendering/RenderFrameTypes.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

using Luminumbra::Client::App::GroundWarmth;
using Luminumbra::Rendering::EffectBudgetLimits;
using Luminumbra::Rendering::EffectHost;
using Luminumbra::Rendering::EffectHostFrame;
using Luminumbra::Rendering::EffectRefusalReason;
using Luminumbra::Rendering::ParticlePass;
using Instances = std::vector<ParticlePass::EffectInstance>;

constexpr double kTick = 1.0 / 30.0;

float RollingGround(float x, float z) {
    return 40.0f + 1.5f * std::sin(x * 0.13f) + std::cos(z * 0.11f);
}

EffectHostFrame SunnyFrame(double time_s = 0.0) {
    return EffectHostFrame{
        .heat_shimmer = true,
        .world_seed = 77u,
        .time_s = time_s,
        .camera = glm::vec3(5.0f, 42.0f, -3.0f),
        .to_sun = glm::normalize(glm::vec3(0.3f, 0.9f, 0.1f)),
        .ground_warmth = 1.0f,
    };
}

Instances Prepare(EffectHost& host, const EffectHostFrame& frame) {
    const auto span = host.prepare(frame, RollingGround);
    return {span.begin(), span.end()};
}

// Every tile is built once the per-update build allowance has covered them.
Instances Settle(EffectHost& host, EffectHostFrame frame) {
    Instances result;
    for (std::size_t i = 0; i < EffectHost::kMaxTiles; ++i) {
        result = Prepare(host, frame);
        frame.time_s += kTick;
    }
    return result;
}

std::uint64_t HashInstances(const Instances& instances, std::uint64_t hash) {
    for (const auto& instance : instances) {
        hash = Luminumbra::Core::Fnv1a64(&instance.record, sizeof(instance.record), hash);
        hash = Luminumbra::Core::Fnv1a64(&instance.history, sizeof(instance.history), hash);
    }
    return hash;
}

std::uint64_t HashWalk(std::uint64_t world_seed) {
    EffectHost host;
    std::uint64_t hash = Luminumbra::Core::kFnv1a64StandardBasis;
    for (int i = 0; i < 120; ++i) {
        EffectHostFrame frame = SunnyFrame(i * kTick);
        frame.world_seed = world_seed;
        frame.camera.x += static_cast<float>(i) * 0.4f;
        hash = HashInstances(Prepare(host, frame), hash);
    }
    return hash;
}

TEST(EffectHost, FillsTheAreaAroundTheCameraWithinItsCaps) {
    EffectHost host;
    const EffectHostFrame frame = SunnyFrame();
    EXPECT_FALSE(Prepare(host, frame).empty());
    EXPECT_LE(host.stats().tiles_built, EffectHost::kMaxTilesBuiltPerUpdate);

    const Instances settled = Settle(host, frame);
    EXPECT_EQ(host.stats().tiles, EffectHost::kMaxTiles);
    EXPECT_EQ(host.stats().tiles_built, 0u);
    EXPECT_GT(settled.size(), EffectHost::kMaxInstances / 2);
    EXPECT_LE(settled.size(), EffectHost::kMaxInstances);
    EXPECT_LE(host.stats().work_units, EffectHost::kMaxWorkUnits);
    EXPECT_FALSE(host.telemetry().has_refusals());
    EXPECT_TRUE(host.telemetry().consistent());
    EXPECT_EQ(host.telemetry().accepted_particles, settled.size());
    EXPECT_EQ(host.telemetry().accepted_draws, 1u);

    const float reach = (EffectHost::kTileRadius + 1) * EffectHost::kTileSizeM;
    for (const auto& instance : settled) {
        EXPECT_LE(std::abs(instance.record.pos[0] - frame.camera.x), reach);
        EXPECT_LE(std::abs(instance.record.pos[2] - frame.camera.z), reach);
        const float rise =
            instance.record.pos[1] - RollingGround(instance.record.pos[0], instance.record.pos[2]);
        EXPECT_GT(rise, -0.1f);
        EXPECT_LT(rise, 1.7f);
    }
}

TEST(EffectHost, OverQuotaSubmissionKeepsTheNearestAndReportsAReason) {
    EffectBudgetLimits limits;
    limits.max_particles_per_effect = 50u;
    EffectHost small(limits);
    EffectHost full;
    const Instances clamped = Settle(small, SunnyFrame());
    const Instances all = Settle(full, SunnyFrame());

    ASSERT_EQ(clamped.size(), 50u);
    ASSERT_GT(all.size(), clamped.size());
    for (std::size_t i = 0; i < clamped.size(); ++i) {
        EXPECT_EQ(clamped[i].record.pos[0], all[i].record.pos[0]);
        EXPECT_EQ(clamped[i].record.pos[2], all[i].record.pos[2]);
    }
    EXPECT_TRUE(small.telemetry().consistent());
    EXPECT_GT(small.telemetry().refusal_count(EffectRefusalReason::EffectParticleQuotaExceeded),
              0u);
}

TEST(EffectHost, EmitterQuotaAlsoStopsTiles) {
    EffectBudgetLimits limits;
    limits.max_emitters_per_effect = 3u;
    EffectHost host(limits);
    const Instances result = Settle(host, SunnyFrame());
    EXPECT_FALSE(result.empty());
    EXPECT_LE(result.size(), 3u * EffectHost::kTileCells * EffectHost::kTileCells);
    EXPECT_GT(host.telemetry().refusal_count(EffectRefusalReason::EffectEmitterQuotaExceeded), 0u);
}

TEST(EffectHost, FixedStepRunsRepeatAndTheSeedChangesThem) {
    EXPECT_EQ(HashWalk(77u), HashWalk(77u));
    EXPECT_NE(HashWalk(77u), HashWalk(78u));
}

TEST(EffectHost, MotionHistoryIsThePreviousFramesPosition) {
    EffectHost host;
    const EffectHostFrame start = SunnyFrame(2.0);
    Settle(host, start);
    const double settled_s = 2.0 + static_cast<double>(EffectHost::kMaxTiles) * kTick;
    const Instances before = Prepare(host, SunnyFrame(settled_s));
    const Instances after = Prepare(host, SunnyFrame(settled_s + kTick));
    ASSERT_EQ(before.size(), after.size());
    std::size_t with_history = 0;
    for (std::size_t i = 0; i < after.size(); ++i) {
        if (after[i].history.has_history == 0.0f) {
            // Only a wisp that restarted at the ground lacks history.
            EXPECT_LT(after[i].record.pos[1], before[i].record.pos[1]);
            continue;
        }
        ++with_history;
        EXPECT_EQ(after[i].history.prev_pos[0], before[i].record.pos[0]);
        EXPECT_NEAR(after[i].history.prev_pos[1], before[i].record.pos[1], 1.0e-4f);
        EXPECT_EQ(after[i].history.prev_pos[2], before[i].record.pos[2]);
    }
    EXPECT_GT(with_history, after.size() / 2);
}

TEST(EffectHost, SwitchingOffWaterAndColdGroundLeaveNothing) {
    EffectHost host;
    ASSERT_FALSE(Settle(host, SunnyFrame()).empty());

    EffectHostFrame frame = SunnyFrame();
    frame.heat_shimmer = false;
    EXPECT_TRUE(Prepare(host, frame).empty());
    EXPECT_EQ(host.stats().tiles, 0u);

    frame = SunnyFrame();
    frame.ground_warmth = 0.0f;
    EXPECT_TRUE(Settle(host, frame).empty());
    EXPECT_FALSE(host.telemetry().has_refusals());

    EffectHost flooded;
    const auto water = [](float, float) {
        return std::numeric_limits<float>::quiet_NaN();
    };
    EXPECT_TRUE(flooded.prepare(SunnyFrame(), water).empty());
    EXPECT_EQ(flooded.stats().tiles_built, EffectHost::kMaxTilesBuiltPerUpdate);
}

TEST(EffectHost, FollowsDugAndClosedGround) {
    EffectHost host;
    float depth = 0.0f;
    const auto ground = [&](float x, float) {
        return x < 0.0f ? std::numeric_limits<float>::quiet_NaN() : 40.0f - depth;
    };
    EffectHostFrame frame = SunnyFrame();
    const auto settle = [&] {
        for (std::size_t i = 0; i < EffectHost::kMaxTiles; ++i) {
            host.prepare(frame, ground);
            frame.time_s += kTick;
        }
        return host.prepare(frame, ground);
    };
    settle();
    depth = 5.0f; // Dug while every tile is already in place.
    const auto dug = settle();
    ASSERT_FALSE(dug.empty());
    for (const auto& instance : dug) {
        EXPECT_GE(instance.record.pos[0], 0.0f);
        EXPECT_LT(instance.record.pos[1], 37.0f);
    }
}

TEST(EffectHost, FarJumpDropsTheOldTiles) {
    EffectHost host;
    Settle(host, SunnyFrame());
    EffectHostFrame frame = SunnyFrame(1.0);
    frame.camera.x += 5000.0f;
    const Instances moved = Prepare(host, frame);
    EXPECT_LE(host.stats().tiles, EffectHost::kMaxTilesBuiltPerUpdate);
    for (const auto& instance : moved) {
        EXPECT_GT(instance.record.pos[0], 4900.0f);
    }
}

TEST(EffectHost, WeatherNightAndSnowCoolTheGround) {
    const Luminumbra::Rendering::WeatherRenderState dry;
    const Luminumbra::Rendering::CloudRenderState no_clouds;
    EXPECT_FLOAT_EQ(GroundWarmth(1.0f, dry, no_clouds, 0.0f), 1.0f);
    EXPECT_EQ(GroundWarmth(-0.1f, dry, no_clouds, 0.0f), 0.0f);
    EXPECT_EQ(GroundWarmth(1.0f, dry, no_clouds, 1.0f), 0.0f);
    auto rain = dry;
    rain.rain_intensity = 1.0f;
    EXPECT_EQ(GroundWarmth(1.0f, rain, no_clouds, 0.0f), 0.0f);
    auto overcast = no_clouds;
    overcast.enabled = true;
    overcast.coverage_amount = 1.0f;
    EXPECT_LT(GroundWarmth(1.0f, dry, overcast, 0.0f), 0.25f);
}

// Per-tick (lockstep) and final (replay) hashes of a field simulation whose
// live cells are the ground the host reads.
std::vector<std::uint64_t> SimulationHashes(bool effects) {
    constexpr std::uint32_t kChannel = 3u;
    constexpr std::size_t kWidth = 16u;
    luminumbra::core::SimulationClock clock;
    luminumbra::core::FieldService fields;
    EXPECT_TRUE(fields.register_channel(
        kChannel, kWidth, kWidth, {.decay_shift = 4u, .loss = 1u, .diffusion_shift = 3u}));
    EffectHost host;
    std::size_t drawn = 0;
    std::vector<std::uint64_t> hashes;
    for (int i = 0; i < 90; ++i) {
        static_cast<void>(clock.advance(clock.fixed_dt()));
        fields.channel(kChannel).adjust(clock.tick_count() % kWidth, 5u, 4000);
        static_cast<void>(fields.step());

        EffectHostFrame frame =
            SunnyFrame(static_cast<double>(clock.tick_count()) * clock.fixed_dt());
        frame.heat_shimmer = effects;
        const auto cells = fields.channel(kChannel).cells();
        drawn +=
            host.prepare(frame,
                         [&](float x, float z) {
                             const auto wrap = [](float v) {
                                 return static_cast<std::size_t>(std::abs(v)) % kWidth;
                             };
                             return static_cast<float>(cells[wrap(z) * kWidth + wrap(x)]) * 1.0e-4f;
                         })
                .size();

        const std::uint64_t tick = clock.tick_count();
        std::uint64_t hash =
            Luminumbra::Core::Fnv1a64(&tick, sizeof(tick), Luminumbra::Core::kFnv1a64StandardBasis);
        hashes.push_back(Luminumbra::Core::Fnv1a64(cells.data(), cells.size_bytes(), hash));
    }
    EXPECT_EQ(drawn > 0u, effects);
    return hashes;
}

TEST(EffectHost, SimulationHashesAreTheSameWithEffectsOnAndOff) {
    EXPECT_EQ(SimulationHashes(true), SimulationHashes(false));
}

} // namespace
