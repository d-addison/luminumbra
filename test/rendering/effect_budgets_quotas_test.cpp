// GL-free deterministic unit tests for field-driven effect budgets, quotas,
// refusal telemetry, byte-reproducible frame outputs, and one-way authority
// isolation against WindFieldSystem, AetherFieldSystem, EnergyFieldState, and
// replay checkpoint digests.

#include "luminumbra_client/rendering/EffectBudget.h"

#include "luminumbra/core/Types.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/fields/EnergyFieldState.h"
#include "luminumbra_common/replay/ReplayStream.h"
#include "luminumbra_common/systems/AetherFieldSystem.h"
#include "luminumbra_common/systems/WindFieldSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using Luminumbra::Vec2;
using Luminumbra::Vec3;
using Luminumbra::Core::Fnv1a64;
using Luminumbra::Core::kFnv1a64StandardBasis;
using Luminumbra::Rendering::DeterministicEffectGenerator;
using Luminumbra::Rendering::effect_refusal_reason_name;
using Luminumbra::Rendering::EffectBudget;
using Luminumbra::Rendering::EffectBudgetLimits;
using Luminumbra::Rendering::EffectFieldSample;
using Luminumbra::Rendering::EffectFrameOutput;
using Luminumbra::Rendering::EffectParticleRecord;
using Luminumbra::Rendering::EffectQuotaTelemetry;
using Luminumbra::Rendering::EffectRefusalReason;
using Luminumbra::Rendering::EffectRefusalRecord;
using Luminumbra::Rendering::EffectSubmission;
using Luminumbra::Rendering::kDefaultMaxDrawsPerEffect;
using Luminumbra::Rendering::kDefaultMaxDrawsPerFrame;
using Luminumbra::Rendering::kDefaultMaxEmittersPerEffect;
using Luminumbra::Rendering::kDefaultMaxEmittersPerFrame;
using Luminumbra::Rendering::kDefaultMaxParticlesPerEffect;
using Luminumbra::Rendering::kDefaultMaxParticlesPerFrame;
using Luminumbra::Rendering::kEffectParticleStride;
using Luminumbra::Rendering::kHardMaxDrawsPerFrame;
using Luminumbra::Rendering::kHardMaxEmittersPerFrame;
using Luminumbra::Rendering::kHardMaxParticlesPerFrame;
using Luminumbra::Replay::CheckpointRecord;
using Luminumbra::Replay::Fnv1a64Hex;
using Luminumbra::Systems::AetherFieldSystem;
using Luminumbra::Systems::WindFieldSystem;

std::vector<EffectFieldSample> MakeSampleBatch() {
    return {
        EffectFieldSample{
            .effect_id = 1u,
            .emitter_id = 10u,
            .position = {4.0f, 12.0f, -6.0f},
            .wind_velocity = {2.5f, 0.0f, -1.25f},
            .scalar_intensity = 1.25f,
            .base_size = 0.5f,
            .lifetime_frames = 30.0f,
            .atlas_layer = 2u,
            .base_particles = 12u,
            .draws = 1u,
        },
        EffectFieldSample{
            .effect_id = 2u,
            .emitter_id = 3u,
            .position = {-8.0f, 4.0f, 16.0f},
            .wind_velocity = {-0.75f, 0.0f, 3.0f},
            .scalar_intensity = 0.5f,
            .base_size = 0.35f,
            .lifetime_frames = 20.0f,
            .atlas_layer = 4u,
            .base_particles = 10u,
            .draws = 1u,
        },
    };
}

// Negative-control helper simulating an unseeded/drifting generator whose
// output mutates across repeated calls for identical inputs.
EffectFrameOutput GenerateWithDriftingState(std::uint64_t seed,
                                            std::uint64_t frame_index,
                                            const std::vector<EffectFieldSample>& samples,
                                            const EffectBudgetLimits& limits,
                                            std::uint64_t& drift_counter) {
    ++drift_counter;
    return DeterministicEffectGenerator::generate_frame(
        seed + drift_counter, frame_index, samples, limits);
}

// Negative-control helper simulating an uncapped submission that ignores frame
// particle limits.
EffectQuotaTelemetry RunUncappedSubmission(std::uint32_t requested_particles) {
    EffectQuotaTelemetry telemetry;
    telemetry.submitted_emitters = 1u;
    telemetry.accepted_emitters = 1u;
    telemetry.submitted_particles = requested_particles;
    telemetry.accepted_particles = requested_particles;
    telemetry.submitted_draws = 1u;
    telemetry.accepted_draws = 1u;
    return telemetry;
}

// Negative-control helper simulating a silent drop that clamps particles
// without emitting a refusal record or reason.
EffectQuotaTelemetry RunSilentDropSubmission(std::uint32_t requested_particles,
                                             std::uint32_t max_particles) {
    const std::uint32_t accepted = (std::min)(requested_particles, max_particles);
    EffectQuotaTelemetry telemetry;
    telemetry.submitted_emitters = 1u;
    telemetry.accepted_emitters = 1u;
    telemetry.submitted_particles = requested_particles;
    telemetry.accepted_particles = accepted;
    telemetry.refused_particles = requested_particles - accepted;
    telemetry.submitted_draws = 1u;
    telemetry.accepted_draws = 1u;
    return telemetry;
}

struct SimulationTrace {
    std::vector<std::string> wind_hashes;
    std::vector<std::string> aether_hashes;
    std::vector<std::string> energy_bytes;
    std::vector<CheckpointRecord> checkpoints;
    std::uint64_t replay_digest = 0;
    std::uint64_t generated_particles = 0;
    std::size_t refusal_events = 0;
};

std::uint64_t FoldString(std::uint64_t hash, const std::string& value) noexcept {
    const std::uint64_t length = static_cast<std::uint64_t>(value.size());
    hash = Fnv1a64(&length, sizeof(length), hash);
    if (!value.empty()) {
        hash = Fnv1a64(value.data(), value.size(), hash);
    }
    return hash;
}

SimulationTrace RunSimulationWithOptionalEffects(int world_seed,
                                                 std::uint64_t ticks,
                                                 bool enable_effects,
                                                 bool inject_authority_drift = false) {
    const Vec3 anchor(8.0f, 16.0f, 8.0f);
    WindFieldSystem wind(world_seed);
    AetherFieldSystem aether(world_seed);
    luminumbra::fields::EnergyFieldState energy(1);
    energy.SetAnchorCell(0, 0);

    SimulationTrace trace;
    trace.replay_digest = kFnv1a64StandardBasis;

    const EffectBudgetLimits tight_limits{
        .max_particles_per_frame = 24u,
        .max_emitters_per_frame = 8u,
        .max_draws_per_frame = 4u,
        .max_particles_per_effect = 16u,
        .max_emitters_per_effect = 4u,
        .max_draws_per_effect = 2u,
    };

    for (std::uint64_t tick = 1u; tick <= ticks; ++tick) {
        wind.Update(tick, anchor);
        aether.Update(tick, anchor, &wind);
        energy.QueueDeposit(100u, 0, 0, 0, 64u);
        if (inject_authority_drift && tick == 2u) {
            energy.QueueDeposit(999u, 0, 0, 0, 1u);
        }
        (void)energy.Tick(tick);

        if (enable_effects) {
            std::array<Vec3, 3> probe_positions{
                Vec3(0.0f, 8.0f, 0.0f),
                Vec3(24.0f, 12.0f, 16.0f),
                Vec3(-16.0f, 6.0f, 24.0f),
            };
            std::vector<EffectFieldSample> samples;
            samples.reserve(probe_positions.size());
            for (std::size_t i = 0; i < probe_positions.size(); ++i) {
                const Vec2 wind_xz = wind.SampleWind(probe_positions[i]);
                const float scalar = aether.SampleAether(probe_positions[i]);
                samples.push_back(EffectFieldSample{
                    .effect_id = 1u,
                    .emitter_id = static_cast<std::uint32_t>(i),
                    .position = {probe_positions[i].x, probe_positions[i].y, probe_positions[i].z},
                    .wind_velocity = {wind_xz.x, 0.0f, wind_xz.y},
                    .scalar_intensity = (std::max)(0.0f, scalar),
                    .base_size = 0.25f,
                    .lifetime_frames = 30.0f,
                    .atlas_layer = 1u,
                    .base_particles = 10u,
                    .draws = 1u,
                });
            }
            const EffectFrameOutput frame = DeterministicEffectGenerator::generate_frame(
                static_cast<std::uint64_t>(world_seed), tick, samples, tight_limits);
            EXPECT_TRUE(frame.telemetry.consistent());
            EXPECT_TRUE(frame.telemetry.within_limits(tight_limits));
            trace.generated_particles += frame.particles.size();
            trace.refusal_events += frame.telemetry.refusals.size();
        }

        const std::string wind_hash = wind.ComputeWindSubHash();
        const std::string aether_hash = aether.ComputeAetherSubHash();
        const std::string energy_canonical = energy.CanonicalBytes();
        const std::string energy_hex = Fnv1a64Hex(energy_canonical);
        const std::string combined = wind_hash + "|" + aether_hash + "|" + energy_hex;

        CheckpointRecord checkpoint;
        checkpoint.tick = tick;
        checkpoint.world_hash = Fnv1a64Hex(combined);
        checkpoint.terrain = wind_hash;
        checkpoint.water = aether_hash;
        checkpoint.entities = energy_hex;

        trace.wind_hashes.push_back(wind_hash);
        trace.aether_hashes.push_back(aether_hash);
        trace.energy_bytes.push_back(energy_canonical);
        trace.checkpoints.push_back(checkpoint);

        trace.replay_digest = Fnv1a64(&tick, sizeof(tick), trace.replay_digest);
        trace.replay_digest = FoldString(trace.replay_digest, checkpoint.world_hash);
        trace.replay_digest = FoldString(trace.replay_digest, checkpoint.terrain);
        trace.replay_digest = FoldString(trace.replay_digest, checkpoint.water);
        trace.replay_digest = FoldString(trace.replay_digest, checkpoint.entities);
    }
    return trace;
}

} // namespace

TEST(EffectBudgetsQuotas, InstanceRecordMatchesFixed24ByteLayout) {
    static_assert(sizeof(EffectParticleRecord) == 24u);
    static_assert(kEffectParticleStride == 24u);
    static_assert(std::is_trivially_copyable_v<EffectParticleRecord>);
    EXPECT_EQ(offsetof(EffectParticleRecord, pos), 0u);
    EXPECT_EQ(offsetof(EffectParticleRecord, size), 12u);
    EXPECT_EQ(offsetof(EffectParticleRecord, color), 16u);
    EXPECT_EQ(offsetof(EffectParticleRecord, atlas_layer), 20u);
    EXPECT_EQ(offsetof(EffectParticleRecord, rotation), 22u);
    EXPECT_EQ(offsetof(EffectParticleRecord, streak), 23u);
}

TEST(EffectBudgetsQuotas, PinnedDefaultsAndInvalidLimitsRefused) {
    const EffectBudgetLimits defaults{};
    EXPECT_TRUE(defaults.valid());
    EXPECT_EQ(defaults.max_particles_per_frame, kDefaultMaxParticlesPerFrame);
    EXPECT_EQ(defaults.max_emitters_per_frame, kDefaultMaxEmittersPerFrame);
    EXPECT_EQ(defaults.max_draws_per_frame, kDefaultMaxDrawsPerFrame);
    EXPECT_EQ(defaults.max_particles_per_effect, kDefaultMaxParticlesPerEffect);
    EXPECT_EQ(defaults.max_emitters_per_effect, kDefaultMaxEmittersPerEffect);
    EXPECT_EQ(defaults.max_draws_per_effect, kDefaultMaxDrawsPerEffect);
    EXPECT_EQ(kDefaultMaxParticlesPerFrame, kHardMaxParticlesPerFrame);
    EXPECT_EQ(kDefaultMaxEmittersPerFrame, kHardMaxEmittersPerFrame);

    EffectBudgetLimits bad = defaults;
    bad.max_particles_per_frame = 0u;
    EXPECT_FALSE(bad.valid());

    bad = defaults;
    bad.max_particles_per_frame = kHardMaxParticlesPerFrame + 1u;
    EXPECT_FALSE(bad.valid());

    bad = defaults;
    bad.max_emitters_per_frame = kHardMaxEmittersPerFrame + 1u;
    EXPECT_FALSE(bad.valid());

    bad = defaults;
    bad.max_draws_per_frame = kHardMaxDrawsPerFrame + 1u;
    EXPECT_FALSE(bad.valid());

    bad = defaults;
    bad.max_particles_per_effect = bad.max_particles_per_frame + 1u;
    EXPECT_FALSE(bad.valid());

    const auto samples = MakeSampleBatch();
    const EffectFrameOutput refused =
        DeterministicEffectGenerator::generate_frame(77u, 5u, samples, bad);
    EXPECT_TRUE(refused.particles.empty());
    EXPECT_TRUE(refused.telemetry.has_refusals());
    EXPECT_TRUE(refused.telemetry.consistent());
    EXPECT_TRUE(refused.telemetry.within_limits(bad));
    EXPECT_EQ(refused.telemetry.refusal_count(EffectRefusalReason::InvalidLimits), samples.size());
    for (const auto& entry : refused.telemetry.refusals) {
        EXPECT_FALSE(entry.reason_name().empty());
        EXPECT_EQ(entry.reason_name(), "invalid_limits");
    }
}

TEST(EffectBudgetsQuotas, FixedSeedFramesAreByteIdenticalAndOrderIndependent) {
    const auto samples = MakeSampleBatch();
    auto reversed = samples;
    std::reverse(reversed.begin(), reversed.end());

    constexpr std::uint64_t kSeed = 0x13579BDF2468ACE0ull;
    constexpr std::uint64_t kFrame = 42u;
    const EffectBudgetLimits limits{};

    const EffectFrameOutput run_a =
        DeterministicEffectGenerator::generate_frame(kSeed, kFrame, samples, limits);
    const EffectFrameOutput run_b =
        DeterministicEffectGenerator::generate_frame(kSeed, kFrame, samples, limits);
    const EffectFrameOutput run_rev =
        DeterministicEffectGenerator::generate_frame(kSeed, kFrame, reversed, limits);

    ASSERT_FALSE(run_a.particles.empty());
    EXPECT_TRUE(run_a.byte_equal(run_b));
    EXPECT_EQ(run_a.buffer_hash(), run_b.buffer_hash());
    EXPECT_TRUE(run_a.byte_equal(run_rev));
    EXPECT_EQ(run_a.buffer_hash(), run_rev.buffer_hash());
    EXPECT_TRUE(run_a.telemetry.consistent());
    EXPECT_TRUE(run_a.telemetry.within_limits(limits));
    EXPECT_FALSE(run_a.telemetry.has_refusals());

    const EffectFrameOutput other_seed =
        DeterministicEffectGenerator::generate_frame(kSeed + 1u, kFrame, samples, limits);
    const EffectFrameOutput other_frame =
        DeterministicEffectGenerator::generate_frame(kSeed, kFrame + 1u, samples, limits);
    auto changed_field = samples;
    changed_field[0].wind_velocity[0] += 1.0f;
    const EffectFrameOutput other_field =
        DeterministicEffectGenerator::generate_frame(kSeed, kFrame, changed_field, limits);

    EXPECT_FALSE(run_a.byte_equal(other_seed));
    EXPECT_NE(run_a.buffer_hash(), other_seed.buffer_hash());
    EXPECT_FALSE(run_a.byte_equal(other_frame));
    EXPECT_NE(run_a.buffer_hash(), other_frame.buffer_hash());
    EXPECT_FALSE(run_a.byte_equal(other_field));
    EXPECT_NE(run_a.buffer_hash(), other_field.buffer_hash());
}

TEST(EffectBudgetsQuotas, NegativeControlDriftingGeneratorFailsComparator) {
    const auto samples = MakeSampleBatch();
    constexpr std::uint64_t kSeed = 9001u;
    constexpr std::uint64_t kFrame = 17u;
    const EffectBudgetLimits limits{};

    std::uint64_t drift = 0u;
    const EffectFrameOutput run_a =
        GenerateWithDriftingState(kSeed, kFrame, samples, limits, drift);
    const EffectFrameOutput run_b =
        GenerateWithDriftingState(kSeed, kFrame, samples, limits, drift);

    ASSERT_FALSE(run_a.particles.empty());
    ASSERT_FALSE(run_b.particles.empty());
    EXPECT_FALSE(run_a.byte_equal(run_b));
    EXPECT_NE(run_a.buffer_hash(), run_b.buffer_hash());
}

TEST(EffectBudgetsQuotas, NegativeControlUncappedAndSilentDropFailContracts) {
    const EffectBudgetLimits tight{
        .max_particles_per_frame = 32u,
        .max_emitters_per_frame = 8u,
        .max_draws_per_frame = 8u,
        .max_particles_per_effect = 32u,
        .max_emitters_per_effect = 8u,
        .max_draws_per_effect = 8u,
    };

    const EffectQuotaTelemetry uncapped = RunUncappedSubmission(100u);
    EXPECT_FALSE(uncapped.within_limits(tight));

    const EffectQuotaTelemetry silent_drop = RunSilentDropSubmission(100u, 32u);
    EXPECT_TRUE(silent_drop.within_limits(tight));
    EXPECT_FALSE(silent_drop.has_refusals());
    EXPECT_FALSE(silent_drop.consistent());

    EffectQuotaTelemetry empty_reason = silent_drop;
    empty_reason.refusals.push_back(EffectRefusalRecord{
        .effect_id = 1u,
        .reason = EffectRefusalReason::None,
        .requested_particles = 100u,
        .accepted_particles = 32u,
        .refused_particles = 68u,
    });
    EXPECT_FALSE(empty_reason.consistent());
}

TEST(EffectBudgetsQuotas, FrameParticleCapClampsDeterministicallyWithTelemetry) {
    const EffectBudgetLimits limits{
        .max_particles_per_frame = 50u,
        .max_emitters_per_frame = 10u,
        .max_draws_per_frame = 10u,
        .max_particles_per_effect = 50u,
        .max_emitters_per_effect = 10u,
        .max_draws_per_effect = 10u,
    };
    EffectBudget budget(limits);

    const auto first = budget.submit(EffectSubmission{
        .effect_id = 1u,
        .requested_emitters = 1u,
        .requested_particles = 30u,
        .requested_draws = 1u,
    });
    EXPECT_TRUE(first.accepted);
    EXPECT_EQ(first.accepted_particles, 30u);
    EXPECT_EQ(first.refused_particles, 0u);
    EXPECT_EQ(first.primary_reason, EffectRefusalReason::None);

    const auto second = budget.submit(EffectSubmission{
        .effect_id = 2u,
        .requested_emitters = 1u,
        .requested_particles = 30u,
        .requested_draws = 1u,
    });
    EXPECT_TRUE(second.accepted);
    EXPECT_EQ(second.accepted_particles, 20u);
    EXPECT_EQ(second.refused_particles, 10u);
    EXPECT_EQ(second.primary_reason, EffectRefusalReason::FrameParticleCapExceeded);

    const auto third = budget.submit(EffectSubmission{
        .effect_id = 3u,
        .requested_emitters = 1u,
        .requested_particles = 10u,
        .requested_draws = 1u,
    });
    EXPECT_FALSE(third.accepted);
    EXPECT_EQ(third.accepted_emitters, 0u);
    EXPECT_EQ(third.accepted_particles, 0u);
    EXPECT_EQ(third.accepted_draws, 0u);
    EXPECT_EQ(third.refused_particles, 10u);
    EXPECT_EQ(third.primary_reason, EffectRefusalReason::FrameParticleCapExceeded);

    const auto& telemetry = budget.telemetry();
    EXPECT_TRUE(telemetry.consistent());
    EXPECT_TRUE(telemetry.within_limits(limits));
    EXPECT_EQ(telemetry.submitted_particles, 70u);
    EXPECT_EQ(telemetry.accepted_particles, 50u);
    EXPECT_EQ(telemetry.refused_particles, 20u);
    EXPECT_EQ(telemetry.clamped_submissions, 1u);
    EXPECT_EQ(telemetry.refusal_count(EffectRefusalReason::FrameParticleCapExceeded), 2u);
    for (const auto& entry : telemetry.refusals) {
        EXPECT_FALSE(entry.reason_name().empty());
        EXPECT_EQ(entry.reason_name(), "frame_particle_cap_exceeded");
    }

    budget.reset_frame();
    EXPECT_FALSE(budget.telemetry().has_refusals());
    EXPECT_EQ(budget.telemetry().accepted_particles, 0u);
}

TEST(EffectBudgetsQuotas, PerEffectParticleQuotaIsolatesEffects) {
    const EffectBudgetLimits limits{
        .max_particles_per_frame = 100u,
        .max_emitters_per_frame = 16u,
        .max_draws_per_frame = 16u,
        .max_particles_per_effect = 20u,
        .max_emitters_per_effect = 8u,
        .max_draws_per_effect = 8u,
    };
    EffectBudget budget(limits);

    const auto e1_a = budget.submit({1u, 1u, 15u, 1u});
    const auto e1_b = budget.submit({1u, 1u, 15u, 1u});
    const auto e2 = budget.submit({2u, 1u, 20u, 1u});

    EXPECT_TRUE(e1_a.accepted);
    EXPECT_EQ(e1_a.accepted_particles, 15u);
    EXPECT_TRUE(e1_b.accepted);
    EXPECT_EQ(e1_b.accepted_particles, 5u);
    EXPECT_EQ(e1_b.refused_particles, 10u);
    EXPECT_EQ(e1_b.primary_reason, EffectRefusalReason::EffectParticleQuotaExceeded);
    EXPECT_TRUE(e2.accepted);
    EXPECT_EQ(e2.accepted_particles, 20u);
    EXPECT_EQ(e2.refused_particles, 0u);

    const auto& telemetry = budget.telemetry();
    EXPECT_TRUE(telemetry.consistent());
    EXPECT_TRUE(telemetry.within_limits(limits));
    EXPECT_EQ(telemetry.refusal_count(EffectRefusalReason::EffectParticleQuotaExceeded), 1u);
}

TEST(EffectBudgetsQuotas, EmitterCapsRefuseFrameAndPerEffectOverages) {
    {
        const EffectBudgetLimits limits{
            .max_particles_per_frame = 100u,
            .max_emitters_per_frame = 2u,
            .max_draws_per_frame = 10u,
            .max_particles_per_effect = 100u,
            .max_emitters_per_effect = 2u,
            .max_draws_per_effect = 10u,
        };
        EffectBudget budget(limits);
        EXPECT_TRUE(budget.submit({1u, 1u, 5u, 1u}).accepted);
        EXPECT_TRUE(budget.submit({2u, 1u, 5u, 1u}).accepted);
        const auto refused = budget.submit({3u, 1u, 5u, 1u});
        EXPECT_FALSE(refused.accepted);
        EXPECT_EQ(refused.primary_reason, EffectRefusalReason::FrameEmitterCapExceeded);
        EXPECT_EQ(budget.telemetry().refused_emitters, 1u);
        EXPECT_EQ(budget.telemetry().refused_particles, 5u);
        EXPECT_EQ(budget.telemetry().refused_draws, 1u);
        EXPECT_TRUE(budget.telemetry().consistent());
        EXPECT_TRUE(budget.telemetry().within_limits(limits));
    }
    {
        const EffectBudgetLimits limits{
            .max_particles_per_frame = 100u,
            .max_emitters_per_frame = 6u,
            .max_draws_per_frame = 10u,
            .max_particles_per_effect = 100u,
            .max_emitters_per_effect = 1u,
            .max_draws_per_effect = 10u,
        };
        EffectBudget budget(limits);
        EXPECT_TRUE(budget.submit({1u, 1u, 5u, 1u}).accepted);
        const auto refused = budget.submit({1u, 1u, 5u, 1u});
        EXPECT_FALSE(refused.accepted);
        EXPECT_EQ(refused.primary_reason, EffectRefusalReason::EffectEmitterQuotaExceeded);
        EXPECT_TRUE(budget.submit({2u, 1u, 5u, 1u}).accepted);
        EXPECT_TRUE(budget.telemetry().consistent());
        EXPECT_TRUE(budget.telemetry().within_limits(limits));
    }
}

TEST(EffectBudgetsQuotas, DrawCapsClampAndRefuseFrameAndPerEffectOverages) {
    {
        const EffectBudgetLimits limits{
            .max_particles_per_frame = 100u,
            .max_emitters_per_frame = 10u,
            .max_draws_per_frame = 3u,
            .max_particles_per_effect = 100u,
            .max_emitters_per_effect = 10u,
            .max_draws_per_effect = 3u,
        };
        EffectBudget budget(limits);
        const auto first = budget.submit({1u, 1u, 10u, 2u});
        EXPECT_TRUE(first.accepted);
        EXPECT_EQ(first.accepted_draws, 2u);

        const auto clamped = budget.submit({2u, 1u, 10u, 3u});
        EXPECT_TRUE(clamped.accepted);
        EXPECT_EQ(clamped.accepted_draws, 1u);
        EXPECT_EQ(clamped.refused_draws, 2u);
        EXPECT_EQ(clamped.primary_reason, EffectRefusalReason::FrameDrawCapExceeded);

        const auto refused = budget.submit({3u, 1u, 10u, 1u});
        EXPECT_FALSE(refused.accepted);
        EXPECT_EQ(refused.primary_reason, EffectRefusalReason::FrameDrawCapExceeded);
        EXPECT_TRUE(budget.telemetry().consistent());
        EXPECT_TRUE(budget.telemetry().within_limits(limits));
        EXPECT_EQ(budget.telemetry().accepted_draws, 3u);
        EXPECT_EQ(budget.telemetry().refused_draws, 3u);
    }
    {
        const EffectBudgetLimits limits{
            .max_particles_per_frame = 100u,
            .max_emitters_per_frame = 10u,
            .max_draws_per_frame = 6u,
            .max_particles_per_effect = 100u,
            .max_emitters_per_effect = 10u,
            .max_draws_per_effect = 2u,
        };
        EffectBudget budget(limits);
        EXPECT_TRUE(budget.submit({1u, 1u, 5u, 2u}).accepted);
        const auto refused = budget.submit({1u, 1u, 5u, 1u});
        EXPECT_FALSE(refused.accepted);
        EXPECT_EQ(refused.primary_reason, EffectRefusalReason::EffectDrawQuotaExceeded);
        EXPECT_TRUE(budget.submit({2u, 1u, 5u, 1u}).accepted);
        EXPECT_TRUE(budget.telemetry().consistent());
        EXPECT_TRUE(budget.telemetry().within_limits(limits));
    }
}

TEST(EffectBudgetsQuotas, InvalidFieldSamplesRefusedWithExplicitTelemetry) {
    EffectFieldSample bad_pos{};
    bad_pos.effect_id = 1u;
    bad_pos.position[0] = std::numeric_limits<float>::quiet_NaN();
    bad_pos.base_particles = 4u;

    EffectFieldSample bad_wind{};
    bad_wind.effect_id = 2u;
    bad_wind.wind_velocity[2] = std::numeric_limits<float>::infinity();
    bad_wind.base_particles = 4u;

    EffectFieldSample bad_intensity{};
    bad_intensity.effect_id = 3u;
    bad_intensity.scalar_intensity = -0.5f;
    bad_intensity.base_particles = 4u;

    EffectFieldSample bad_lifetime{};
    bad_lifetime.effect_id = 4u;
    bad_lifetime.lifetime_frames = 0.0f;
    bad_lifetime.base_particles = 4u;

    const std::vector<EffectFieldSample> invalid_samples{
        bad_pos,
        bad_wind,
        bad_intensity,
        bad_lifetime,
    };
    const EffectFrameOutput output =
        DeterministicEffectGenerator::generate_frame(123u, 1u, invalid_samples);

    EXPECT_TRUE(output.particles.empty());
    EXPECT_TRUE(output.telemetry.consistent());
    EXPECT_EQ(output.telemetry.refusal_count(EffectRefusalReason::InvalidFieldSample), 4u);
    EXPECT_EQ(output.telemetry.accepted_particles, 0u);
    EXPECT_EQ(output.telemetry.refused_particles, 16u);
    for (const auto& entry : output.telemetry.refusals) {
        EXPECT_EQ(entry.reason_name(),
                  effect_refusal_reason_name(EffectRefusalReason::InvalidFieldSample));
        EXPECT_FALSE(entry.reason_name().empty());
    }
}

TEST(EffectBudgetsQuotas, FieldDrivenEffectsNeverPerturbAuthorityOrReplayHashes) {
    constexpr int kWorldSeed = 4242;
    constexpr std::uint64_t kTicks = 6u;

    const SimulationTrace disabled = RunSimulationWithOptionalEffects(kWorldSeed, kTicks, false);
    const SimulationTrace enabled = RunSimulationWithOptionalEffects(kWorldSeed, kTicks, true);
    const SimulationTrace drifted =
        RunSimulationWithOptionalEffects(kWorldSeed, kTicks, true, true);

    EXPECT_EQ(disabled.generated_particles, 0u);
    EXPECT_GT(enabled.generated_particles, 0u);
    EXPECT_GT(enabled.refusal_events, 0u);

    EXPECT_EQ(disabled.wind_hashes, enabled.wind_hashes);
    EXPECT_EQ(disabled.aether_hashes, enabled.aether_hashes);
    EXPECT_EQ(disabled.energy_bytes, enabled.energy_bytes);
    ASSERT_EQ(disabled.checkpoints.size(), enabled.checkpoints.size());
    for (std::size_t i = 0; i < disabled.checkpoints.size(); ++i) {
        EXPECT_EQ(disabled.checkpoints[i].world_hash, enabled.checkpoints[i].world_hash);
        EXPECT_EQ(disabled.checkpoints[i].terrain, enabled.checkpoints[i].terrain);
        EXPECT_EQ(disabled.checkpoints[i].water, enabled.checkpoints[i].water);
        EXPECT_EQ(disabled.checkpoints[i].entities, enabled.checkpoints[i].entities);
    }
    EXPECT_EQ(disabled.replay_digest, enabled.replay_digest);

    // Negative control: mutating an authoritative deposit visibly changes the
    // energy state and replay digest, proving the parity check is non-vacuous.
    EXPECT_NE(disabled.energy_bytes, drifted.energy_bytes);
    EXPECT_NE(disabled.replay_digest, drifted.replay_digest);
}
