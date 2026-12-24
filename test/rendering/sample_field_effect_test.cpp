#include "luminumbra_client/rendering/SampleFieldEffect.h"
#include "luminumbra_common/core/SimulationClock.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Luminumbra::Rendering::GenericScalarFieldView;
using Luminumbra::Rendering::HeatShimmerConfig;
using Luminumbra::Rendering::HeatShimmerEffect;
using Luminumbra::Rendering::HeatShimmerOutput;
using Luminumbra::Rendering::HeatShimmerSample;
using Luminumbra::Rendering::MakeScalarFieldView;

namespace core = luminumbra::core;

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

void MixBytes(std::uint64_t& hash, const void* data, std::size_t size) noexcept {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t index = 0; index < size; ++index) {
        hash ^= static_cast<std::uint64_t>(bytes[index]);
        hash *= kFnvPrime;
    }
}

template<typename T>
void MixValue(std::uint64_t& hash, const T& value) noexcept {
    MixBytes(hash, &value, sizeof(T));
}

struct SimulationSnapshot {
    std::uint64_t tick = 0;
    std::vector<std::uint16_t> channel_a;
    std::vector<std::uint16_t> channel_b;
};

struct SimulationResult {
    std::vector<std::uint64_t> lockstep_hashes;
    std::uint64_t checkpoint_hash = 0;
    std::uint64_t final_hash = 0;
    std::vector<std::uint16_t> final_cells;
    std::size_t total_particles_emitted = 0;
    std::size_t total_work_units = 0;
};

constexpr std::uint32_t kTemperatureChannel = 17u;
constexpr std::uint32_t kParticulateChannel = 29u;
constexpr std::size_t kGridWidth = 6u;
constexpr std::size_t kGridHeight = 5u;

std::uint64_t HashSimulationState(const core::SimulationClock& clock,
                                  const core::FieldService& fields) {
    std::uint64_t hash = kFnvOffsetBasis;
    const std::uint64_t tick = clock.tick_count();
    MixValue(hash, tick);
    for (const auto& [channel_id, channel] : fields.channels()) {
        MixValue(hash, channel_id);
        const auto cells = channel.cells();
        const std::size_t cell_count = cells.size();
        MixValue(hash, cell_count);
        for (const std::uint16_t value : cells) {
            MixValue(hash, value);
        }
    }
    return hash;
}

std::uint64_t HashSnapshot(const SimulationSnapshot& snapshot) {
    std::uint64_t hash = kFnvOffsetBasis;
    MixValue(hash, snapshot.tick);
    const std::size_t count_a = snapshot.channel_a.size();
    MixValue(hash, count_a);
    for (const std::uint16_t value : snapshot.channel_a) {
        MixValue(hash, value);
    }
    const std::size_t count_b = snapshot.channel_b.size();
    MixValue(hash, count_b);
    for (const std::uint16_t value : snapshot.channel_b) {
        MixValue(hash, value);
    }
    return hash;
}

bool RegisterSimulationChannels(core::FieldService& fields) {
    const core::FieldKernel temperature_kernel{
        .decay_shift = 4u, .loss = 1u, .diffusion_shift = 3u, .sweeps = 1u};
    const core::FieldKernel particulate_kernel{
        .decay_shift = 3u, .loss = 1u, .diffusion_shift = 4u, .sweeps = 1u};
    return fields.register_channel(
               kTemperatureChannel, kGridWidth, kGridHeight, temperature_kernel) &&
           fields.register_channel(
               kParticulateChannel, kGridWidth, kGridHeight, particulate_kernel);
}

void ApplyTickInputs(core::FieldService& fields, std::uint64_t tick) {
    auto& temperature = fields.channel(kTemperatureChannel);
    auto& particulate = fields.channel(kParticulateChannel);
    const auto pulse = static_cast<std::int32_t>(4000u + (tick % 4u) * 2500u);
    temperature.adjust(tick % kGridWidth, (tick * 2u) % kGridHeight, pulse);
    particulate.adjust((tick + 1u) % kGridWidth, (tick + 3u) % kGridHeight, pulse / 2);
}

SimulationSnapshot CaptureSnapshot(const core::SimulationClock& clock, core::FieldService& fields) {
    const auto temp_cells = fields.channel(kTemperatureChannel).cells();
    const auto part_cells = fields.channel(kParticulateChannel).cells();
    return SimulationSnapshot{
        .tick = clock.tick_count(),
        .channel_a = std::vector<std::uint16_t>(temp_cells.begin(), temp_cells.end()),
        .channel_b = std::vector<std::uint16_t>(part_cells.begin(), part_cells.end()),
    };
}

void RestoreSnapshot(const SimulationSnapshot& snapshot,
                     core::SimulationClock& clock,
                     core::FieldService& fields) {
    clock.reset(snapshot.tick);
    const auto dst_a = fields.channel(kTemperatureChannel).cells();
    std::copy(snapshot.channel_a.begin(), snapshot.channel_a.end(), dst_a.begin());
    const auto dst_b = fields.channel(kParticulateChannel).cells();
    std::copy(snapshot.channel_b.begin(), snapshot.channel_b.end(), dst_b.begin());
}

SimulationResult RunSimulation(const HeatShimmerConfig& config, bool vary_time_and_seed) {
    core::SimulationClock clock;
    core::FieldService fields;
    if (!RegisterSimulationChannels(fields)) {
        ADD_FAILURE() << "failed to register simulation channels";
        return {};
    }

    SimulationResult result;
    SimulationSnapshot midpoint;
    constexpr std::uint64_t kTotalTicks = 12u;
    constexpr std::uint64_t kCheckpointTick = 6u;

    for (std::uint64_t step = 0; step < kTotalTicks; ++step) {
        static_cast<void>(clock.advance(clock.fixed_dt()));
        const std::uint64_t tick = clock.tick_count();
        ApplyTickInputs(fields, tick);
        static_cast<void>(fields.step());

        HeatShimmerConfig tick_config = config;
        if (vary_time_and_seed) {
            tick_config.seed ^= static_cast<std::uint32_t>(tick * 0x9e3779b9u);
        }
        const float time_s = vary_time_and_seed ? static_cast<float>(tick) * 0.37f : 0.25f;
        const GenericScalarFieldView view =
            MakeScalarFieldView(fields.channel(kTemperatureChannel), kGridWidth, kGridHeight, 2.0f);
        const HeatShimmerOutput effect = HeatShimmerEffect::evaluate(view, time_s, tick_config);
        result.total_particles_emitted += effect.stats.particles_emitted;
        result.total_work_units += effect.stats.work_units;

        result.lockstep_hashes.push_back(HashSimulationState(clock, fields));
        if (tick == kCheckpointTick) {
            midpoint = CaptureSnapshot(clock, fields);
            result.checkpoint_hash = HashSnapshot(midpoint);
        }
    }

    result.final_hash = HashSimulationState(clock, fields);
    const auto final_cells = fields.channel(kTemperatureChannel).cells();
    result.final_cells.assign(final_cells.begin(), final_cells.end());

    // Replay from the captured midpoint and verify the final digest matches.
    core::SimulationClock replay_clock;
    core::FieldService replay_fields;
    if (!RegisterSimulationChannels(replay_fields)) {
        ADD_FAILURE() << "failed to register replay channels";
        return result;
    }
    RestoreSnapshot(midpoint, replay_clock, replay_fields);
    for (std::uint64_t step = kCheckpointTick; step < kTotalTicks; ++step) {
        static_cast<void>(replay_clock.advance(replay_clock.fixed_dt()));
        ApplyTickInputs(replay_fields, replay_clock.tick_count());
        static_cast<void>(replay_fields.step());
    }
    EXPECT_EQ(HashSimulationState(replay_clock, replay_fields), result.final_hash);
    return result;
}

void ExpectSampleFiniteAndBounded(const HeatShimmerSample& sample) {
    EXPECT_TRUE(std::isfinite(sample.x));
    EXPECT_TRUE(std::isfinite(sample.y));
    EXPECT_TRUE(std::isfinite(sample.z));
    EXPECT_TRUE(std::isfinite(sample.size_m));
    EXPECT_TRUE(std::isfinite(sample.distortion));
    EXPECT_TRUE(std::isfinite(sample.opacity));
    EXPECT_TRUE(std::isfinite(sample.intensity));
    EXPECT_GE(sample.y, 0.0f);
    EXPECT_GE(sample.size_m, 0.0f);
    EXPECT_GE(sample.distortion, 0.0f);
    EXPECT_GE(sample.opacity, 0.0f);
    EXPECT_LE(sample.opacity, 1.0f);
    EXPECT_GT(sample.intensity, 0.0f);
    EXPECT_LE(sample.intensity, 1.0f);
}

void ExpectOutputWithinCaps(const HeatShimmerOutput& output) {
    EXPECT_EQ(output.samples.size(), output.stats.particles_emitted);
    EXPECT_LE(output.stats.max_particles_cap, HeatShimmerEffect::kMaxParticles);
    EXPECT_LE(output.stats.max_cells_cap, HeatShimmerEffect::kMaxGridCells);
    EXPECT_LE(output.stats.max_work_cap, HeatShimmerEffect::kMaxWorkUnits);
    EXPECT_LE(output.stats.particles_emitted, output.stats.max_particles_cap);
    EXPECT_LE(output.stats.cells_visited, output.stats.max_cells_cap);
    EXPECT_EQ(output.stats.work_units, output.stats.cells_visited + output.stats.particles_emitted);
    EXPECT_LE(output.stats.work_units, output.stats.max_work_cap);
    for (const auto& sample : output.samples) {
        ExpectSampleFiniteAndBounded(sample);
    }
}

struct HygieneHit {
    std::size_t line = 0;
    std::string token;
};

std::string ToLowerAscii(std::string_view input) {
    std::string lowered;
    lowered.reserve(input.size());
    for (const char ch : input) {
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return lowered;
}

std::vector<HygieneHit> FindForbiddenIdentifierHits(std::string_view source,
                                                    std::string_view forbidden_token) {
    const std::string needle = ToLowerAscii(forbidden_token);
    std::vector<HygieneHit> hits;
    if (needle.empty()) {
        return hits;
    }

    std::size_t line = 1;
    std::size_t pos = 0;
    while (pos < source.size()) {
        const char ch = source[pos];
        if (ch == '\n') {
            ++line;
            ++pos;
            continue;
        }
        const bool is_ident = std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_';
        if (!is_ident) {
            ++pos;
            continue;
        }
        const std::size_t start = pos;
        while (pos < source.size()) {
            const char cur = source[pos];
            if (std::isalnum(static_cast<unsigned char>(cur)) == 0 && cur != '_') {
                break;
            }
            ++pos;
        }
        const std::string_view token = source.substr(start, pos - start);
        if (ToLowerAscii(token).find(needle) != std::string::npos) {
            hits.push_back(HygieneHit{.line = line, .token = std::string(token)});
        }
    }
    return hits;
}

bool ReadTextFile(const std::filesystem::path& path, std::string& content) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream.is_open()) {
        return false;
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    content = buffer.str();
    return true;
}

TEST(SampleFieldEffect, RespondsMonotonicallyToFieldIntensityWithinCaps) {
    constexpr std::size_t kWidth = 4u;
    constexpr std::size_t kHeight = 4u;
    constexpr auto kLevels =
        std::to_array<std::uint16_t>({0u, 64u, 500u, 4000u, 16000u, 32000u, 48000u, 65535u});

    const HeatShimmerConfig config{
        .enabled = true,
        .max_particles = 256u,
        .max_cells_visited = 512u,
        .max_work_units = 768u,
        .threshold = 64u,
        .max_particles_per_active_cell = 8.0f,
    };

    std::size_t previous_particles = 0;
    std::size_t previous_work = 0;
    float previous_intensity = 0.0f;
    float previous_max_distortion = 0.0f;
    std::size_t low_active_particles = 0;
    std::size_t peak_particles = 0;

    for (std::size_t i = 0; i < kLevels.size(); ++i) {
        const std::uint16_t level = kLevels[i];
        std::vector<std::uint16_t> cells(kWidth * kHeight, level);
        const GenericScalarFieldView view{
            .cells = cells,
            .width = kWidth,
            .height = kHeight,
            .cell_size_m = 1.5f,
            .origin_x = -3.0f,
            .origin_z = 2.0f,
        };
        const HeatShimmerOutput output = HeatShimmerEffect::evaluate(view, 0.5f, config);
        ExpectOutputWithinCaps(output);
        EXPECT_FALSE(output.stats.capped);
        EXPECT_EQ(output.stats.cells_visited, kWidth * kHeight);

        if (level <= config.threshold) {
            EXPECT_EQ(output.stats.active_cells, 0u);
            EXPECT_EQ(output.stats.particles_emitted, 0u);
            EXPECT_FLOAT_EQ(output.stats.total_intensity, 0.0f);
        }
        if (level == 500u) {
            low_active_particles = output.stats.particles_emitted;
        }
        if (level == 65535u) {
            peak_particles = output.stats.particles_emitted;
        }
        if (i > 0) {
            EXPECT_GE(output.stats.particles_emitted, previous_particles);
            EXPECT_GE(output.stats.work_units, previous_work);
            EXPECT_GE(output.stats.total_intensity, previous_intensity);
            EXPECT_GE(output.stats.max_distortion, previous_max_distortion);
        }
        previous_particles = output.stats.particles_emitted;
        previous_work = output.stats.work_units;
        previous_intensity = output.stats.total_intensity;
        previous_max_distortion = output.stats.max_distortion;
    }

    EXPECT_GT(low_active_particles, 0u);
    EXPECT_GT(peak_particles, low_active_particles);
}

TEST(SampleFieldEffect, EnforcesCompileTimeAndRuntimeParticleAndWorkCaps) {
    constexpr std::size_t kWidth = 32u;
    constexpr std::size_t kHeight = 32u;
    std::vector<std::uint16_t> saturated(kWidth * kHeight, 65535u);
    const GenericScalarFieldView view{
        .cells = saturated,
        .width = kWidth,
        .height = kHeight,
        .cell_size_m = 1.0f,
    };

    const HeatShimmerConfig over_limit{
        .enabled = true,
        .max_particles = 100000u,
        .max_cells_visited = 1000000u,
        .max_work_units = 1000000u,
        .max_particles_per_active_cell = 9999.0f,
    };
    const HeatShimmerOutput clamped = HeatShimmerEffect::evaluate(view, 1.0f, over_limit);
    ExpectOutputWithinCaps(clamped);
    EXPECT_TRUE(clamped.stats.capped);
    EXPECT_EQ(clamped.stats.max_particles_cap, HeatShimmerEffect::kMaxParticles);
    EXPECT_EQ(clamped.stats.max_cells_cap, HeatShimmerEffect::kMaxGridCells);
    EXPECT_EQ(clamped.stats.max_work_cap, HeatShimmerEffect::kMaxWorkUnits);

    const HeatShimmerConfig tight_particles{.max_particles = 10u, .max_work_units = 100u};
    const HeatShimmerOutput by_particles = HeatShimmerEffect::evaluate(view, 1.0f, tight_particles);
    ExpectOutputWithinCaps(by_particles);
    EXPECT_TRUE(by_particles.stats.capped);
    EXPECT_EQ(by_particles.stats.particles_emitted, 10u);

    const HeatShimmerConfig tight_cells{
        .max_particles = 512u, .max_cells_visited = 5u, .max_work_units = 100u};
    const HeatShimmerOutput by_cells = HeatShimmerEffect::evaluate(view, 1.0f, tight_cells);
    ExpectOutputWithinCaps(by_cells);
    EXPECT_TRUE(by_cells.stats.capped);
    EXPECT_EQ(by_cells.stats.cells_visited, 5u);

    const HeatShimmerConfig tight_work{
        .max_particles = 512u, .max_cells_visited = 512u, .max_work_units = 7u};
    const HeatShimmerOutput by_work = HeatShimmerEffect::evaluate(view, 1.0f, tight_work);
    ExpectOutputWithinCaps(by_work);
    EXPECT_TRUE(by_work.stats.capped);
    EXPECT_EQ(by_work.stats.work_units, 7u);

    const HeatShimmerConfig zero_particles{.max_particles = 0u};
    const HeatShimmerOutput by_zero = HeatShimmerEffect::evaluate(view, 1.0f, zero_particles);
    ExpectOutputWithinCaps(by_zero);
    EXPECT_TRUE(by_zero.stats.capped);
    EXPECT_EQ(by_zero.stats.particles_emitted, 0u);
}

TEST(SampleFieldEffect, EvaluatesDeterministicallyAndHandlesInvalidInputsSafely) {
    core::FieldService fields;
    ASSERT_TRUE(fields.register_channel(
        kTemperatureChannel,
        4u,
        4u,
        core::FieldKernel{.decay_shift = 4u, .loss = 1u, .diffusion_shift = 2u, .sweeps = 1u}));
    auto& channel = fields.channel(kTemperatureChannel);
    EXPECT_EQ(channel.adjust(1u, 2u, 24000), 24000);
    EXPECT_EQ(channel.adjust(3u, 0u, 52000), 52000);
    EXPECT_GT(fields.step(), 0u);

    const GenericScalarFieldView view = MakeScalarFieldView(channel, 4u, 4u, 2.0f, -4.0f, 8.0f);
    const HeatShimmerConfig config{.threshold = 16u, .max_particles_per_active_cell = 4.0f};

    const HeatShimmerOutput first = HeatShimmerEffect::evaluate(view, 1.25f, config);
    const HeatShimmerOutput second = HeatShimmerEffect::evaluate(view, 1.25f, config);
    ExpectOutputWithinCaps(first);
    ExpectOutputWithinCaps(second);
    ASSERT_GT(first.samples.size(), 0u);
    ASSERT_EQ(first.samples.size(), second.samples.size());
    static_assert(sizeof(HeatShimmerSample) == 10u * sizeof(std::uint32_t),
                  "HeatShimmerSample must have no padding bytes for memcmp determinism check");
    EXPECT_EQ(std::memcmp(first.samples.data(),
                          second.samples.data(),
                          first.samples.size() * sizeof(HeatShimmerSample)),
              0);

    const HeatShimmerOutput later = HeatShimmerEffect::evaluate(view, 2.75f, config);
    ExpectOutputWithinCaps(later);
    EXPECT_EQ(later.stats.active_cells, first.stats.active_cells);
    EXPECT_EQ(later.stats.particles_emitted, first.stats.particles_emitted);
    EXPECT_EQ(later.stats.work_units, first.stats.work_units);
    EXPECT_NE(later.samples.front().y, first.samples.front().y);

    const HeatShimmerOutput disabled =
        HeatShimmerEffect::evaluate(view, 1.25f, HeatShimmerConfig{.enabled = false});
    EXPECT_TRUE(disabled.samples.empty());
    EXPECT_EQ(disabled.stats.cells_visited, 0u);
    EXPECT_EQ(disabled.stats.work_units, 0u);

    const GenericScalarFieldView bad_span{.cells = channel.cells(), .width = 3u, .height = 3u};
    EXPECT_FALSE(bad_span.valid());
    EXPECT_TRUE(HeatShimmerEffect::evaluate(bad_span, 0.0f, config).samples.empty());

    const GenericScalarFieldView bad_scale{
        .cells = channel.cells(),
        .width = 4u,
        .height = 4u,
        .cell_size_m = std::numeric_limits<float>::quiet_NaN(),
    };
    EXPECT_FALSE(bad_scale.valid());
    EXPECT_TRUE(HeatShimmerEffect::evaluate(bad_scale, 0.0f, config).samples.empty());

    const HeatShimmerConfig extreme_params{
        .threshold = std::numeric_limits<std::uint16_t>::max(),
        .base_size_m = 2.0f,
        .max_size_m = 0.5f,
    };
    const HeatShimmerOutput at_max_threshold =
        HeatShimmerEffect::evaluate(view, std::numeric_limits<float>::quiet_NaN(), extreme_params);
    ExpectOutputWithinCaps(at_max_threshold);
    EXPECT_EQ(at_max_threshold.stats.particles_emitted, 0u);
}

TEST(SampleFieldEffect, PreservesSimulationReplayAndLockstepHashes) {
    const SimulationResult disabled = RunSimulation(HeatShimmerConfig{.enabled = false}, false);
    const SimulationResult enabled = RunSimulation(HeatShimmerConfig{.enabled = true}, false);
    const SimulationResult aggressive = RunSimulation(
        HeatShimmerConfig{
            .enabled = true,
            .max_particles = HeatShimmerEffect::kMaxParticles,
            .max_cells_visited = HeatShimmerEffect::kMaxGridCells,
            .max_work_units = HeatShimmerEffect::kMaxWorkUnits,
            .threshold = 1u,
            .max_particles_per_active_cell = 16.0f,
        },
        true);

    // Negative control: verify the enabled runs actually performed bounded effect work.
    EXPECT_EQ(disabled.total_particles_emitted, 0u);
    EXPECT_EQ(disabled.total_work_units, 0u);
    EXPECT_GT(enabled.total_particles_emitted, 0u);
    EXPECT_GT(enabled.total_work_units, 0u);
    EXPECT_GT(aggressive.total_particles_emitted, enabled.total_particles_emitted);

    EXPECT_EQ(enabled.lockstep_hashes, disabled.lockstep_hashes);
    EXPECT_EQ(aggressive.lockstep_hashes, disabled.lockstep_hashes);
    EXPECT_EQ(enabled.checkpoint_hash, disabled.checkpoint_hash);
    EXPECT_EQ(aggressive.checkpoint_hash, disabled.checkpoint_hash);
    EXPECT_EQ(enabled.final_hash, disabled.final_hash);
    EXPECT_EQ(aggressive.final_hash, disabled.final_hash);
    EXPECT_EQ(enabled.final_cells, disabled.final_cells);
    EXPECT_EQ(aggressive.final_cells, disabled.final_cells);
}

TEST(SampleFieldEffect, SourceHygieneScannerRejectsSeededGameSpecificToken) {
    const std::string forbidden = "aether";
    const std::string_view seeded = "struct Sample {\n"
                                    "    float temperature = 1.0f;\n"
                                    "    float aetherDensity = 0.25f;\n"
                                    "    // legacy AETHER_CHANNEL note\n"
                                    "    static constexpr const char* kTag = \"my_aether_tap\";\n"
                                    "};\n";
    const auto hits = FindForbiddenIdentifierHits(seeded, forbidden);
    ASSERT_EQ(hits.size(), 3u);
    EXPECT_EQ(hits[0].line, 3u);
    EXPECT_EQ(hits[0].token, "aetherDensity");
    EXPECT_EQ(hits[1].line, 4u);
    EXPECT_EQ(hits[1].token, "AETHER_CHANNEL");
    EXPECT_EQ(hits[2].line, 5u);
    EXPECT_EQ(hits[2].token, "my_aether_tap");

    const std::string_view benign = "struct Sample {\n"
                                    "    float weather_factor = 1.0f;\n"
                                    "    float thermal_haze = 0.5f;\n"
                                    "    float heat_shimmer = 0.25f;\n"
                                    "};\n";
    EXPECT_TRUE(FindForbiddenIdentifierHits(benign, forbidden).empty());
}

TEST(SampleFieldEffect, GenericFieldToEffectEngineFilesStayFreeOfGameSpecificToken) {
#ifndef LUMINUMBRA_SOURCE_ROOT
    FAIL() << "LUMINUMBRA_SOURCE_ROOT must be defined for source hygiene checks";
#else
    const std::filesystem::path root(LUMINUMBRA_SOURCE_ROOT);
    constexpr auto kEngineFiles = std::to_array<const char*>({
        "src/luminumbra_client/rendering/EffectBudget.h",
        "src/luminumbra_client/rendering/EffectHost.cpp",
        "src/luminumbra_client/rendering/EffectHost.h",
        "src/luminumbra_client/rendering/ParticleQuota.h",
        "src/luminumbra_client/rendering/passes/ParticlePass.cpp",
        "src/luminumbra_client/rendering/passes/ParticlePass.h",
        "src/luminumbra_client/rendering/SampleFieldEffect.h",
        "src/luminumbra_common/core/FieldService.h",
        "src/luminumbra_common/core/FieldService.cpp",
        "src/luminumbra_common/fields/ScalarFieldDiffusion.h",
        "src/luminumbra_common/fields/ScalarFieldDiffusion.cpp",
        "src/luminumbra_common/fields/FieldGrid.h",
    });

    const std::string forbidden = "aether";
    for (const char* relative_path : kEngineFiles) {
        const std::filesystem::path full_path = root / relative_path;
        std::string content;
        ASSERT_TRUE(ReadTextFile(full_path, content)) << "missing engine file: " << relative_path;
        ASSERT_FALSE(content.empty()) << "empty engine file: " << relative_path;
        const auto hits = FindForbiddenIdentifierHits(content, forbidden);
        EXPECT_TRUE(hits.empty()) << "forbidden token found in " << relative_path
                                  << " (first hit line " << (hits.empty() ? 0u : hits.front().line)
                                  << ": " << (hits.empty() ? std::string{} : hits.front().token)
                                  << ")";
    }
#endif
}

} // namespace
