// CPU-only unit tests for src/luminumbra_client/audio/VoiceMixPolicy.h.
//
// The header under test is pure C++20 std + MixerModel.h (no miniaudio, no
// audio device, no GL, no heap allocations, no locks, no wall-clock calls), so
// every case runs deterministically in the default CTest lane.

#include <gtest/gtest.h>

#include "audio/VoiceMixPolicy.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <vector>

namespace {

using Luminumbra::Client::Audio::BusFrame;
using Luminumbra::Client::Audio::BusIndex;
using Luminumbra::Client::Audio::ComputeIntegratedLoudnessDbfs;
using Luminumbra::Client::Audio::ComputeMakeupGainDb;
using Luminumbra::Client::Audio::ComputePeakAbs;
using Luminumbra::Client::Audio::DbToLinear;
using Luminumbra::Client::Audio::DuckRule;
using Luminumbra::Client::Audio::DuckTrigger;
using Luminumbra::Client::Audio::FindMixPresetByName;
using Luminumbra::Client::Audio::GetMixPreset;
using Luminumbra::Client::Audio::kDefaultSampleRateHz;
using Luminumbra::Client::Audio::kDuckTriggerCount;
using Luminumbra::Client::Audio::kMaxDuckAttackSeconds;
using Luminumbra::Client::Audio::kMaxDuckReleaseSeconds;
using Luminumbra::Client::Audio::kMinDuckAttackSeconds;
using Luminumbra::Client::Audio::kMinDuckReleaseSeconds;
using Luminumbra::Client::Audio::kMixBusCount;
using Luminumbra::Client::Audio::MakeCinematicPreset;
using Luminumbra::Client::Audio::MakeStylisedReadablePreset;
using Luminumbra::Client::Audio::MasterPeakLimiter;
using Luminumbra::Client::Audio::MixBus;
using Luminumbra::Client::Audio::MixDuckController;
using Luminumbra::Client::Audio::MixPolicyProcessor;
using Luminumbra::Client::Audio::MixPreset;
using Luminumbra::Client::Audio::MixPresetId;
using Luminumbra::Client::Audio::TriggerIndex;
using Luminumbra::Client::Audio::VoiceBudgetConfig;
using Luminumbra::Client::Audio::VoiceManager;
using Luminumbra::Client::Audio::VoiceMixTelemetry;
using Luminumbra::Client::Audio::VoiceOutcome;
using Luminumbra::Client::Audio::VoiceRequest;
using Luminumbra::Client::Audio::VoiceRequestResult;

namespace VoicePriority = Luminumbra::Client::Audio::VoicePriority;

constexpr std::size_t kStemSamples = 48000;
constexpr std::array<float, kMixBusCount> kOrthogonalFrequenciesHz = {
    100.0f, // Music
    175.0f, // Ambient
    275.0f, // Sfx
    425.0f, // Events
    650.0f, // Ui
    1000.0f // Dialogue
};

// Generate one second of orthogonal sine waves, each at -20.0 dBFS RMS.
std::vector<BusFrame> MakeReferenceStemFrames(float stem_rms_dbfs = -20.0f) {
    const float stem_rms = DbToLinear(stem_rms_dbfs);
    const float stem_peak = stem_rms * std::numbers::sqrt2_v<float>;
    const float two_pi = 2.0f * std::numbers::pi_v<float>;

    std::vector<BusFrame> frames(kStemSamples);
    for (std::size_t n = 0; n < kStemSamples; ++n) {
        const float t = static_cast<float>(n) / kDefaultSampleRateHz;
        for (std::size_t b = 0; b < kMixBusCount; ++b) {
            frames[n].samples[b] = stem_peak * std::sin(two_pi * kOrthogonalFrequenciesHz[b] * t);
        }
    }
    return frames;
}

TEST(VoiceManagerTest, GlobalBudgetStealsStrictlyLowestPriority) {
    VoiceBudgetConfig budget;
    budget.global_max_voices = 4;
    budget.bus_max_voices = {4, 4, 4, 4, 4, 4};

    VoiceManager manager(budget);
    ASSERT_EQ(manager.RequestVoice({101, MixBus::Sfx, 10}).outcome, VoiceOutcome::Started);
    ASSERT_EQ(manager.RequestVoice({102, MixBus::Sfx, 50}).outcome, VoiceOutcome::Started);
    ASSERT_EQ(manager.RequestVoice({103, MixBus::Sfx, 100}).outcome, VoiceOutcome::Started);
    ASSERT_EQ(manager.RequestVoice({104, MixBus::Sfx, 150}).outcome, VoiceOutcome::Started);
    ASSERT_EQ(manager.active_count(), 4u);

    // Each new voice must steal the strictly lowest-priority active voice.
    const VoiceRequestResult r1 = manager.RequestVoice({201, MixBus::Sfx, 200});
    EXPECT_EQ(r1.outcome, VoiceOutcome::StolenAndStarted);
    EXPECT_TRUE(r1.has_stolen_voice);
    EXPECT_EQ(r1.stolen_voice_id, 101u);
    EXPECT_FALSE(manager.IsActive(101u));
    EXPECT_TRUE(manager.IsActive(201u));

    const VoiceRequestResult r2 = manager.RequestVoice({202, MixBus::Sfx, 120});
    EXPECT_EQ(r2.outcome, VoiceOutcome::StolenAndStarted);
    EXPECT_TRUE(r2.has_stolen_voice);
    EXPECT_EQ(r2.stolen_voice_id, 102u);

    const VoiceRequestResult r3 = manager.RequestVoice({203, MixBus::Sfx, 110});
    EXPECT_EQ(r3.outcome, VoiceOutcome::StolenAndStarted);
    EXPECT_TRUE(r3.has_stolen_voice);
    EXPECT_EQ(r3.stolen_voice_id, 103u);

    const VoiceRequestResult r4 = manager.RequestVoice({204, MixBus::Sfx, 130});
    EXPECT_EQ(r4.outcome, VoiceOutcome::StolenAndStarted);
    EXPECT_TRUE(r4.has_stolen_voice);
    EXPECT_EQ(r4.stolen_voice_id, 203u);

    EXPECT_EQ(manager.active_count(), 4u);
    EXPECT_TRUE(manager.IsActive(104u));
    EXPECT_TRUE(manager.IsActive(201u));
    EXPECT_TRUE(manager.IsActive(202u));
    EXPECT_TRUE(manager.IsActive(204u));
}

TEST(VoiceManagerTest, DeterministicTieBreakOnAgeThenVoiceId) {
    VoiceBudgetConfig budget;
    budget.global_max_voices = 3;
    budget.bus_max_voices = {3, 3, 3, 3, 3, 3};

    // Equal priority, distinct ages: oldest yields first.
    {
        VoiceManager manager(budget);
        EXPECT_EQ(manager.RequestVoice({10, MixBus::Sfx, VoicePriority::kNormal}).outcome,
                  VoiceOutcome::Started);
        EXPECT_EQ(manager.RequestVoice({20, MixBus::Sfx, VoicePriority::kNormal}).outcome,
                  VoiceOutcome::Started);
        EXPECT_EQ(manager.RequestVoice({30, MixBus::Sfx, VoicePriority::kNormal}).outcome,
                  VoiceOutcome::Started);

        const VoiceRequestResult r1 =
            manager.RequestVoice({40, MixBus::Sfx, VoicePriority::kNormal});
        EXPECT_EQ(r1.outcome, VoiceOutcome::StolenAndStarted);
        EXPECT_EQ(r1.stolen_voice_id, 10u);

        const VoiceRequestResult r2 =
            manager.RequestVoice({50, MixBus::Sfx, VoicePriority::kNormal});
        EXPECT_EQ(r2.outcome, VoiceOutcome::StolenAndStarted);
        EXPECT_EQ(r2.stolen_voice_id, 20u);
    }

    // Equal priority, identical birth rank: smallest voice_id yields first
    // regardless of insertion order.
    {
        VoiceManager manager(budget);
        EXPECT_EQ(manager.RequestVoiceAtTick({900, MixBus::Sfx, VoicePriority::kNormal}, 7).outcome,
                  VoiceOutcome::Started);
        EXPECT_EQ(manager.RequestVoiceAtTick({200, MixBus::Sfx, VoicePriority::kNormal}, 7).outcome,
                  VoiceOutcome::Started);
        EXPECT_EQ(manager.RequestVoiceAtTick({500, MixBus::Sfx, VoicePriority::kNormal}, 7).outcome,
                  VoiceOutcome::Started);

        const VoiceRequestResult r1 =
            manager.RequestVoiceAtTick({1000, MixBus::Sfx, VoicePriority::kNormal}, 8);
        EXPECT_EQ(r1.outcome, VoiceOutcome::StolenAndStarted);
        EXPECT_EQ(r1.stolen_voice_id, 200u);

        const VoiceRequestResult r2 =
            manager.RequestVoiceAtTick({1001, MixBus::Sfx, VoicePriority::kNormal}, 8);
        EXPECT_EQ(r2.outcome, VoiceOutcome::StolenAndStarted);
        EXPECT_EQ(r2.stolen_voice_id, 500u);
    }
}

TEST(VoiceManagerTest, LowerPriorityRequestRejectedWhenBudgetFull) {
    VoiceBudgetConfig budget;
    budget.global_max_voices = 2;
    budget.bus_max_voices = {2, 2, 2, 2, 2, 2};

    VoiceManager manager(budget);
    manager.SetTelemetryEnabled(true);

    ASSERT_EQ(manager.RequestVoice({1, MixBus::Dialogue, VoicePriority::kDialogue}).outcome,
              VoiceOutcome::Started);
    ASSERT_EQ(manager.RequestVoice({2, MixBus::Events, VoicePriority::kAlert}).outcome,
              VoiceOutcome::Started);

    const VoiceRequestResult rejected =
        manager.RequestVoice({3, MixBus::Ambient, VoicePriority::kAmbient});
    EXPECT_EQ(rejected.outcome, VoiceOutcome::RejectedBudget);
    EXPECT_FALSE(rejected.has_stolen_voice);
    EXPECT_TRUE(manager.IsActive(1u));
    EXPECT_TRUE(manager.IsActive(2u));
    EXPECT_FALSE(manager.IsActive(3u));
    EXPECT_EQ(manager.active_count(), 2u);
    EXPECT_EQ(manager.telemetry().steals, 0u);
    EXPECT_EQ(manager.telemetry().rejections, 1u);
    EXPECT_EQ(manager.telemetry().bus_drops[BusIndex(MixBus::Ambient)], 1u);
}

TEST(VoiceManagerTest, PerBusCapEnforcedIndependentlyOfGlobalBudget) {
    VoiceBudgetConfig budget;
    budget.global_max_voices = 16;
    budget.bus_max_voices = {4, 4, 2, 4, 2, 2};

    VoiceManager manager(budget);
    manager.SetTelemetryEnabled(true);

    // Put a very low-priority voice on Ambient; global budget has plenty of room.
    ASSERT_EQ(manager.RequestVoice({10, MixBus::Ambient, VoicePriority::kAmbient}).outcome,
              VoiceOutcome::Started);
    ASSERT_EQ(manager.RequestVoice({20, MixBus::Sfx, VoicePriority::kNormal}).outcome,
              VoiceOutcome::Started);
    ASSERT_EQ(manager.RequestVoice({21, MixBus::Sfx, VoicePriority::kHigh}).outcome,
              VoiceOutcome::Started);
    ASSERT_EQ(manager.active_count(), 3u);
    ASSERT_EQ(manager.bus_active_count(MixBus::Sfx), 2u);

    // Negative control: low-priority SFX must be rejected by the SFX bus cap
    // even though 13 global slots remain free and Ambient has a lower voice.
    const VoiceRequestResult rejected =
        manager.RequestVoice({22, MixBus::Sfx, VoicePriority::kLow});
    EXPECT_EQ(rejected.outcome, VoiceOutcome::RejectedBusCap);
    EXPECT_FALSE(rejected.has_stolen_voice);
    EXPECT_TRUE(manager.IsActive(10u));
    EXPECT_EQ(manager.bus_active_count(MixBus::Sfx), 2u);
    EXPECT_EQ(manager.active_count(), 3u);

    // Higher-priority SFX steals strictly within SFX, sparing Ambient.
    const VoiceRequestResult stolen =
        manager.RequestVoice({23, MixBus::Sfx, VoicePriority::kAlert});
    EXPECT_EQ(stolen.outcome, VoiceOutcome::StolenAndStarted);
    EXPECT_TRUE(stolen.has_stolen_voice);
    EXPECT_EQ(stolen.stolen_voice_id, 20u);
    EXPECT_EQ(stolen.stolen_bus, MixBus::Sfx);
    EXPECT_TRUE(manager.IsActive(10u));
    EXPECT_TRUE(manager.IsActive(21u));
    EXPECT_TRUE(manager.IsActive(23u));
    EXPECT_FALSE(manager.IsActive(20u));
    EXPECT_EQ(manager.bus_active_count(MixBus::Sfx), 2u);
    EXPECT_EQ(manager.bus_active_count(MixBus::Ambient), 1u);
    EXPECT_EQ(manager.active_count(), 3u);

    const VoiceMixTelemetry stats = manager.telemetry();
    EXPECT_EQ(stats.steals, 1u);
    EXPECT_EQ(stats.rejections, 1u);
    EXPECT_EQ(stats.bus_drops[BusIndex(MixBus::Sfx)], 2u);
    EXPECT_EQ(stats.bus_drops[BusIndex(MixBus::Ambient)], 0u);
}

TEST(VoiceManagerTest, ZeroCapsDuplicateIdsAndBudgetShrink) {
    VoiceBudgetConfig budget;
    budget.global_max_voices = 4;
    budget.bus_max_voices = {0, 4, 4, 4, 4, 4};

    VoiceManager manager(budget);
    EXPECT_EQ(manager.RequestVoice({1, MixBus::Music, VoicePriority::kCritical}).outcome,
              VoiceOutcome::RejectedBusCap);

    EXPECT_EQ(manager.RequestVoice({10, MixBus::Sfx, VoicePriority::kLow}).outcome,
              VoiceOutcome::Started);
    EXPECT_EQ(manager.RequestVoice({10, MixBus::Sfx, VoicePriority::kHigh}).outcome,
              VoiceOutcome::RejectedDuplicateId);
    EXPECT_EQ(manager.RequestVoice({11, MixBus::Sfx, VoicePriority::kHigh}).outcome,
              VoiceOutcome::Started);
    EXPECT_EQ(manager.RequestVoice({12, MixBus::Sfx, VoicePriority::kCritical}).outcome,
              VoiceOutcome::Started);
    EXPECT_EQ(manager.active_count(), 3u);

    // Shrinking the global budget must immediately evict lowest-priority first.
    budget.global_max_voices = 1;
    manager.SetBudget(budget);
    EXPECT_EQ(manager.active_count(), 1u);
    EXPECT_FALSE(manager.IsActive(10u));
    EXPECT_FALSE(manager.IsActive(11u));
    EXPECT_TRUE(manager.IsActive(12u));

    EXPECT_TRUE(manager.StopVoice(12u));
    EXPECT_FALSE(manager.StopVoice(12u));
    EXPECT_EQ(manager.active_count(), 0u);

    budget.global_max_voices = 0;
    manager.SetBudget(budget);
    EXPECT_EQ(manager.RequestVoice({99, MixBus::Sfx, VoicePriority::kCritical}).outcome,
              VoiceOutcome::RejectedBudget);
}

TEST(DuckingControllerTest, RulesClampAttackAndReleaseAndDuckTargetBuses) {
    std::array<DuckRule, kDuckTriggerCount> rules{};
    rules[TriggerIndex(DuckTrigger::Dialogue)] = DuckRule{
        .attack_seconds = -5.0f,   // clamps to kMinDuckAttackSeconds
        .release_seconds = 999.0f, // clamps to kMaxDuckReleaseSeconds
        .music_floor_gain = 0.25f,
        .ambient_floor_gain = 0.35f,
        .sfx_floor_gain = 0.70f,
    };
    rules[TriggerIndex(DuckTrigger::Thunder)] = DuckRule{
        .attack_seconds = std::numeric_limits<float>::quiet_NaN(),
        .release_seconds = 0.20f,
        .music_floor_gain = 0.50f,
        .ambient_floor_gain = 0.40f,
        .sfx_floor_gain = 1.0f,
    };
    rules[TriggerIndex(DuckTrigger::Alert)] = DuckRule{
        .attack_seconds = 0.01f,
        .release_seconds = 0.001f, // clamps to kMinDuckReleaseSeconds
        .music_floor_gain = 0.20f,
        .ambient_floor_gain = 0.30f,
        .sfx_floor_gain = 0.60f,
    };

    MixDuckController ducker(rules);
    EXPECT_FLOAT_EQ(ducker.rule(DuckTrigger::Dialogue).attack_seconds, kMinDuckAttackSeconds);
    EXPECT_FLOAT_EQ(ducker.rule(DuckTrigger::Dialogue).release_seconds, kMaxDuckReleaseSeconds);
    EXPECT_FLOAT_EQ(ducker.rule(DuckTrigger::Thunder).attack_seconds, kMinDuckAttackSeconds);
    EXPECT_FLOAT_EQ(ducker.rule(DuckTrigger::Alert).release_seconds, kMinDuckReleaseSeconds);

    // Start overlapping Dialogue + Alert: deepest attenuation wins without
    // multiplying floors together.
    ducker.OnTriggerStart(DuckTrigger::Dialogue);
    ducker.OnTriggerStart(DuckTrigger::Alert);
    ducker.Advance(kMaxDuckAttackSeconds);

    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Music), 0.20f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Ambient), 0.30f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Sfx), 0.60f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Dialogue), 1.0f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Events), 1.0f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Ui), 1.0f);

    // Ending Alert leaves Dialogue holding its own floors.
    ducker.OnTriggerEnd(DuckTrigger::Alert);
    ducker.Advance(kMinDuckReleaseSeconds + 0.05f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Music), 0.25f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Ambient), 0.35f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Sfx), 0.70f);

    // Ending Dialogue recovers all buses smoothly back to unity.
    ducker.OnTriggerEnd(DuckTrigger::Dialogue);
    ducker.Advance(kMaxDuckReleaseSeconds + 0.1f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Music), 1.0f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Ambient), 1.0f);
    EXPECT_FLOAT_EQ(ducker.BusDuckGain(MixBus::Sfx), 1.0f);
}

TEST(MasterPeakLimiterTest, RawSumClipsButLimitedOutputRespectsCeiling) {
    constexpr float kCeilingDb = -1.0f;
    const float ceiling_linear = DbToLinear(kCeilingDb);
    constexpr std::size_t kFrames = 2048;

    // Deliberately clipping synthetic fixture: four in-phase stems sum above 3.0.
    std::vector<float> raw_sum(kFrames, 0.0f);
    for (std::size_t i = 0; i < kFrames; ++i) {
        const float phase = 0.05f * static_cast<float>(i);
        raw_sum[i] = 0.90f * std::sin(phase) + 0.85f * std::sin(phase) + 0.80f * std::sin(phase) +
                     0.75f * std::sin(phase);
    }

    // Negative control: unmanaged sum severely exceeds the ceiling.
    const float raw_peak = ComputePeakAbs(raw_sum);
    ASSERT_GT(raw_peak, ceiling_linear * 2.0f);

    MasterPeakLimiter limiter(kCeilingDb, 60.0f, kDefaultSampleRateHz);
    VoiceMixTelemetry telemetry{};
    std::vector<float> limited = raw_sum;
    limiter.ProcessBuffer(limited, &telemetry);

    const float limited_peak = ComputePeakAbs(limited);
    EXPECT_LE(limited_peak, ceiling_linear);
    EXPECT_GT(telemetry.limiter_engagements, 0u);
    EXPECT_GT(telemetry.clipped_samples_prevented, 0u);
}

TEST(MasterPeakLimiterTest, QuietSignalUnalteredAndStereoLinkPreservesRatio) {
    MasterPeakLimiter limiter(-1.0f, 50.0f, kDefaultSampleRateHz);
    VoiceMixTelemetry telemetry{};

    const std::vector<float> quiet = {0.0f, 0.1f, -0.25f, 0.5f, -0.4f};
    std::vector<float> out = quiet;
    limiter.ProcessBuffer(out, &telemetry);

    for (std::size_t i = 0; i < quiet.size(); ++i) {
        EXPECT_FLOAT_EQ(out[i], quiet[i]);
    }
    EXPECT_EQ(telemetry.limiter_engagements, 0u);
    EXPECT_EQ(telemetry.clipped_samples_prevented, 0u);

    // Non-finite inputs sanitize safely to zero.
    EXPECT_FLOAT_EQ(limiter.ProcessSample(std::numeric_limits<float>::quiet_NaN(), &telemetry),
                    0.0f);
    EXPECT_FLOAT_EQ(limiter.ProcessSample(std::numeric_limits<float>::infinity(), &telemetry),
                    0.0f);

    // Stereo-linked limiting preserves L/R balance while clamping both <= ceiling.
    float left = 2.0f;
    float right = 1.0f;
    limiter.ProcessStereoFrame(left, right, &telemetry);
    EXPECT_LE(std::fabs(left), limiter.ceiling_linear());
    EXPECT_LE(std::fabs(right), limiter.ceiling_linear());
    EXPECT_NEAR(left / right, 2.0f, 1e-4f);

    // Long silence lets gain recover completely to unity and stop engaging.
    for (int i = 0; i < 48000; ++i) {
        EXPECT_FLOAT_EQ(limiter.ProcessSample(0.0f, nullptr), 0.0f);
    }
    EXPECT_FLOAT_EQ(limiter.current_gain(), 1.0f);
}

TEST(MixPresetTest, NamedPresetsLookupAndDocumentedPolicyContrast) {
    MixPreset readable{};
    MixPreset cinematic{};
    ASSERT_TRUE(FindMixPresetByName("stylised_readable", readable));
    ASSERT_TRUE(FindMixPresetByName("cinematic", cinematic));

    MixPreset missing{};
    EXPECT_FALSE(FindMixPresetByName("unknown_preset", missing));

    EXPECT_EQ(readable.id, MixPresetId::StylisedReadable);
    EXPECT_EQ(cinematic.id, MixPresetId::Cinematic);
    EXPECT_EQ(GetMixPreset(MixPresetId::StylisedReadable).name, "stylised_readable");
    EXPECT_EQ(GetMixPreset(MixPresetId::Cinematic).name, "cinematic");

    // Cinematic preserves wider dynamic range, richer music/ambient beds,
    // slower limiter recovery, stricter ceiling, and a larger voice budget.
    EXPECT_LT(cinematic.integrated_loudness_target_dbfs, readable.integrated_loudness_target_dbfs);
    EXPECT_LT(cinematic.limiter_ceiling_db, readable.limiter_ceiling_db);
    EXPECT_GT(cinematic.limiter_release_ms, readable.limiter_release_ms);
    EXPECT_GT(cinematic.voice_budget.global_max_voices, readable.voice_budget.global_max_voices);
    EXPECT_GT(cinematic.bus_trim_db[BusIndex(MixBus::Music)],
              readable.bus_trim_db[BusIndex(MixBus::Music)]);
    EXPECT_GT(cinematic.bus_trim_db[BusIndex(MixBus::Ambient)],
              readable.bus_trim_db[BusIndex(MixBus::Ambient)]);
}

TEST(MixPresetTest, BothPresetsReachDeclaredLoudnessTargetsOnSyntheticStems) {
    const std::vector<BusFrame> stems = MakeReferenceStemFrames(-20.0f);

    const std::array<MixPreset, 2> presets = {
        MakeStylisedReadablePreset(),
        MakeCinematicPreset(),
    };
    std::array<float, 2> measured_dbfs{};

    for (std::size_t p = 0; p < presets.size(); ++p) {
        MixPolicyProcessor processor(presets[p], kDefaultSampleRateHz);
        std::vector<float> rendered(stems.size(), 0.0f);
        for (std::size_t n = 0; n < stems.size(); ++n) {
            rendered[n] = processor.ProcessFrame(stems[n]);
        }

        const float ceiling_linear = DbToLinear(presets[p].limiter_ceiling_db);
        EXPECT_LE(ComputePeakAbs(rendered), ceiling_linear) << presets[p].name;

        measured_dbfs[p] = ComputeIntegratedLoudnessDbfs(rendered);
        EXPECT_NEAR(measured_dbfs[p], presets[p].integrated_loudness_target_dbfs, 0.25f)
            << "preset=" << presets[p].name;
    }

    EXPECT_LT(measured_dbfs[1], measured_dbfs[0] - 3.0f);

    // Makeup gain helper calibrates arbitrary quiet stems onto a target.
    const float quiet_dbfs = ComputeIntegratedLoudnessDbfs(std::vector<float>(1000, 0.01f));
    const float makeup = ComputeMakeupGainDb(-18.0f, quiet_dbfs);
    EXPECT_NEAR(quiet_dbfs + makeup, -18.0f, 1e-4f);
}

TEST(MixPolicyTelemetryTest, OffByDefaultAccurateWhenEnabledAndStopsWhenDisabled) {
    MixPreset preset = MakeStylisedReadablePreset();
    preset.voice_budget.global_max_voices = 2;
    preset.voice_budget.bus_max_voices = {2, 2, 1, 2, 2, 2};

    MixPolicyProcessor processor(preset, kDefaultSampleRateHz);
    ASSERT_FALSE(processor.telemetry_enabled());

    // Drive steals, bus drops, and clipping while telemetry is disabled.
    ASSERT_EQ(processor.RequestVoice({1, MixBus::Sfx, VoicePriority::kLow}).outcome,
              VoiceOutcome::Started);
    ASSERT_EQ(processor.RequestVoice({2, MixBus::Sfx, VoicePriority::kHigh}).outcome,
              VoiceOutcome::StolenAndStarted);
    ASSERT_EQ(processor.RequestVoice({3, MixBus::Sfx, VoicePriority::kLow}).outcome,
              VoiceOutcome::RejectedBusCap);

    BusFrame hot_frame{};
    hot_frame.samples[BusIndex(MixBus::Events)] = 4.0f;
    const float limited_sample = processor.ProcessFrame(hot_frame);
    EXPECT_LE(std::fabs(limited_sample), processor.limiter().ceiling_linear());

    const VoiceMixTelemetry disabled_stats = processor.telemetry();
    EXPECT_EQ(disabled_stats.active_voices, 0u);
    EXPECT_EQ(disabled_stats.peak_active_voices, 0u);
    EXPECT_EQ(disabled_stats.steals, 0u);
    EXPECT_EQ(disabled_stats.rejections, 0u);
    EXPECT_EQ(disabled_stats.bus_drops[BusIndex(MixBus::Sfx)], 0u);
    EXPECT_EQ(disabled_stats.limiter_engagements, 0u);
    EXPECT_EQ(disabled_stats.clipped_samples_prevented, 0u);

    // Enable telemetry: active occupancy syncs and subsequent events count accurately.
    processor.SetTelemetryEnabled(true);
    EXPECT_TRUE(processor.telemetry_enabled());

    ASSERT_EQ(processor.RequestVoice({4, MixBus::Music, VoicePriority::kNormal}).outcome,
              VoiceOutcome::Started);
    ASSERT_EQ(processor.RequestVoice({5, MixBus::Dialogue, VoicePriority::kDialogue}).outcome,
              VoiceOutcome::StolenAndStarted); // steals id 4 (Music, lowest global priority)
    ASSERT_EQ(processor.RequestVoice({6, MixBus::Sfx, VoicePriority::kLow}).outcome,
              VoiceOutcome::RejectedBusCap);
    (void)processor.ProcessFrame(hot_frame);

    const VoiceMixTelemetry enabled_stats = processor.telemetry();
    EXPECT_EQ(enabled_stats.active_voices, 2u);
    EXPECT_EQ(enabled_stats.peak_active_voices, 2u);
    EXPECT_EQ(enabled_stats.steals, 1u);
    EXPECT_EQ(enabled_stats.rejections, 1u);
    EXPECT_EQ(enabled_stats.bus_drops[BusIndex(MixBus::Music)], 1u);
    EXPECT_EQ(enabled_stats.bus_drops[BusIndex(MixBus::Sfx)], 1u);
    EXPECT_EQ(enabled_stats.limiter_engagements, 1u);
    EXPECT_EQ(enabled_stats.clipped_samples_prevented, 1u);

    // Disabling telemetry freezes counters against subsequent activity.
    processor.SetTelemetryEnabled(false);
    ASSERT_EQ(processor.RequestVoice({7, MixBus::Sfx, VoicePriority::kCritical}).outcome,
              VoiceOutcome::StolenAndStarted);
    (void)processor.ProcessFrame(hot_frame);

    const VoiceMixTelemetry frozen_stats = processor.telemetry();
    EXPECT_EQ(frozen_stats.steals, 1u);
    EXPECT_EQ(frozen_stats.rejections, 1u);
    EXPECT_EQ(frozen_stats.limiter_engagements, 1u);
    EXPECT_EQ(frozen_stats.clipped_samples_prevented, 1u);

    processor.ResetTelemetry();
    const VoiceMixTelemetry reset_stats = processor.telemetry();
    EXPECT_EQ(reset_stats.steals, 0u);
    EXPECT_EQ(reset_stats.rejections, 0u);
    EXPECT_EQ(reset_stats.limiter_engagements, 0u);
    EXPECT_EQ(reset_stats.clipped_samples_prevented, 0u);
}

} // namespace
