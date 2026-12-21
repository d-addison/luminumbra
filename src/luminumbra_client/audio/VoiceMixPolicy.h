#pragma once
// Pure, deterministic, real-time-safe voice management and mix policy model.
//
// This header is deliberately dependency-free beyond standard C++20 headers and
// audio/MixerModel.h (no miniaudio, no glm, no GL, no engine globals, no heap
// allocations, no locks, no wall-clock calls). It can run directly inside a
// render/audio presentation loop or headless CPU unit tests.
//
// Scope:
//   - Fixed-capacity voice budget with explicit priorities, per-bus active
//     voice caps enforced independently of the global budget, and deterministic
//     voice stealing (lowest priority, oldest birth rank, smallest voice id).
//   - Multi-trigger sidechain ducking (dialogue, thunder, alert -> music,
//     ambient, sfx) reusing MixerDucker with bounded attack/release smoothing.
//   - Master peak limiter with instant attack, smooth exponential release,
//     stereo-linked mode, and strict ceiling clamping.
//   - Named mix presets (`stylised_readable` and `cinematic`) with documented
//     bus trims, ducking ratios, limiter ceiling, and integrated loudness
//     targets (unweighted RMS dBFS over orthogonal stems).
//   - Bounded work-counter telemetry (off by default; strictly counters, never
//     wall-clock timings).
//
// Everything here is client/presentation-side only and never touches simulation
// state or world_hash.

#include "audio/MixerModel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Luminumbra::Client::Audio {

// Mix buses served by the voice budget and preset trims. Maps cleanly onto the
// client bus tree in IAudioManager.h (with a dedicated Dialogue bus for speech
// intelligibility and sidechain priority).
enum class MixBus : std::uint8_t {
    Music = 0,
    Ambient,
    Sfx,
    Events,
    Ui,
    Dialogue,
    Count,
};

inline constexpr std::size_t kMixBusCount = static_cast<std::size_t>(MixBus::Count);
inline constexpr std::size_t kMaxVoiceCapacity = 128;

// Named voice priority tiers. Higher values are more important and resist
// stealing by lower-priority requests.
namespace VoicePriority {
inline constexpr std::uint8_t kAmbient = 16;
inline constexpr std::uint8_t kLow = 32;
inline constexpr std::uint8_t kNormal = 64;
inline constexpr std::uint8_t kHigh = 128;
inline constexpr std::uint8_t kAlert = 192;
inline constexpr std::uint8_t kDialogue = 224;
inline constexpr std::uint8_t kCritical = 255;
} // namespace VoicePriority

// Sidechain ducking trigger categories.
enum class DuckTrigger : std::uint8_t {
    Dialogue = 0,
    Thunder,
    Alert,
    Count,
};

inline constexpr std::size_t kDuckTriggerCount = static_cast<std::size_t>(DuckTrigger::Count);

// Bounds for ducking attack/release smoothing (seconds).
inline constexpr float kMinDuckAttackSeconds = 0.005f;
inline constexpr float kMaxDuckAttackSeconds = 1.0f;
inline constexpr float kMinDuckReleaseSeconds = 0.05f;
inline constexpr float kMaxDuckReleaseSeconds = 5.0f;

// Limiter and loudness calibration bounds.
inline constexpr float kDefaultSampleRateHz = 48000.0f;
inline constexpr float kMinSampleRateHz = 8000.0f;
inline constexpr float kMaxSampleRateHz = 192000.0f;
inline constexpr float kMinLimiterCeilingDb = -24.0f;
inline constexpr float kMaxLimiterCeilingDb = 0.0f;
inline constexpr float kMinLimiterReleaseMs = 5.0f;
inline constexpr float kMaxLimiterReleaseMs = 1000.0f;
inline constexpr float kSilenceFloorDbfs = -240.0f;
inline constexpr float kMaxMakeupGainDb = 24.0f;

inline constexpr std::size_t BusIndex(MixBus bus) {
    const auto idx = static_cast<std::size_t>(bus);
    return (idx < kMixBusCount) ? idx : 0u;
}

inline constexpr bool IsValidMixBus(MixBus bus) {
    return static_cast<std::size_t>(bus) < kMixBusCount;
}

inline constexpr std::size_t TriggerIndex(DuckTrigger trigger) {
    const auto idx = static_cast<std::size_t>(trigger);
    return (idx < kDuckTriggerCount) ? idx : 0u;
}

inline constexpr bool IsValidDuckTrigger(DuckTrigger trigger) {
    return static_cast<std::size_t>(trigger) < kDuckTriggerCount;
}

inline constexpr std::string_view MixBusName(MixBus bus) {
    switch (bus) {
        case MixBus::Music:
            return "music";
        case MixBus::Ambient:
            return "ambient";
        case MixBus::Sfx:
            return "sfx";
        case MixBus::Events:
            return "events";
        case MixBus::Ui:
            return "ui";
        case MixBus::Dialogue:
            return "dialogue";
        case MixBus::Count:
            break;
    }
    return "unknown";
}

inline constexpr std::string_view DuckTriggerName(DuckTrigger trigger) {
    switch (trigger) {
        case DuckTrigger::Dialogue:
            return "dialogue";
        case DuckTrigger::Thunder:
            return "thunder";
        case DuckTrigger::Alert:
            return "alert";
        case DuckTrigger::Count:
            break;
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// Scalar audio math helpers (finite-safe, dependency-free).
// ---------------------------------------------------------------------------

inline float SanitizeFinite(float value, float fallback) {
    return std::isfinite(value) ? value : fallback;
}

inline float DbToLinear(float db) {
    if (!std::isfinite(db)) {
        return 0.0f;
    }
    if (db <= kSilenceFloorDbfs) {
        return 0.0f;
    }
    return std::pow(10.0f, db / 20.0f);
}

inline float LinearToDb(float gain) {
    if (!std::isfinite(gain) || gain <= 1e-12f) {
        return kSilenceFloorDbfs;
    }
    return 20.0f * std::log10(gain);
}

inline float ClampAttackSeconds(float seconds) {
    return std::clamp(SanitizeFinite(seconds, kMinDuckAttackSeconds),
                      kMinDuckAttackSeconds,
                      kMaxDuckAttackSeconds);
}

inline float ClampReleaseSeconds(float seconds) {
    return std::clamp(SanitizeFinite(seconds, kMinDuckReleaseSeconds),
                      kMinDuckReleaseSeconds,
                      kMaxDuckReleaseSeconds);
}

inline float ClampFloorGain(float gain) {
    return std::clamp(SanitizeFinite(gain, 1.0f), 0.0f, 1.0f);
}

// Unweighted integrated RMS loudness in dBFS for a mono buffer.
// Full-scale sine wave (peak 1.0) measures -3.01 dBFS; silence returns
// kSilenceFloorDbfs.
inline float ComputeIntegratedLoudnessDbfs(std::span<const float> samples) {
    if (samples.empty()) {
        return kSilenceFloorDbfs;
    }
    double sum_sq = 0.0;
    for (const float sample : samples) {
        const float clean = SanitizeFinite(sample, 0.0f);
        const double d = static_cast<double>(clean);
        sum_sq += d * d;
    }
    const double mean_sq = sum_sq / static_cast<double>(samples.size());
    if (mean_sq <= 1e-24) {
        return kSilenceFloorDbfs;
    }
    return static_cast<float>(10.0 * std::log10(mean_sq));
}

inline float ComputePeakAbs(std::span<const float> samples) {
    float peak = 0.0f;
    for (const float sample : samples) {
        const float abs_sample = std::fabs(SanitizeFinite(sample, 0.0f));
        if (abs_sample > peak) {
            peak = abs_sample;
        }
    }
    return peak;
}

inline float ComputeMakeupGainDb(float target_dbfs, float measured_dbfs) {
    if (!std::isfinite(target_dbfs) || !std::isfinite(measured_dbfs) ||
        measured_dbfs <= kSilenceFloorDbfs + 1.0f) {
        return 0.0f;
    }
    return std::clamp(target_dbfs - measured_dbfs, -kMaxMakeupGainDb, kMaxMakeupGainDb);
}

// ---------------------------------------------------------------------------
// Bounded work-counter telemetry (strictly counters, never wall-clock timings).
// ---------------------------------------------------------------------------

struct VoiceMixTelemetry {
    std::uint64_t active_voices = 0;
    std::uint64_t peak_active_voices = 0;
    std::uint64_t steals = 0;
    std::uint64_t rejections = 0;
    std::array<std::uint64_t, kMixBusCount> bus_active{};
    std::array<std::uint64_t, kMixBusCount> bus_drops{};
    std::uint64_t limiter_engagements = 0;
    std::uint64_t clipped_samples_prevented = 0;
};

// ---------------------------------------------------------------------------
// Fixed-capacity deterministic voice manager.
// ---------------------------------------------------------------------------

struct VoiceBudgetConfig {
    std::size_t global_max_voices = 32;
    std::array<std::size_t, kMixBusCount> bus_max_voices = {4, 8, 16, 6, 4, 4};
};

struct VoiceRequest {
    std::uint32_t voice_id = 0;
    MixBus bus = MixBus::Sfx;
    std::uint8_t priority = VoicePriority::kNormal;
};

enum class VoiceOutcome : std::uint8_t {
    Started = 0,
    StolenAndStarted,
    RejectedBudget,
    RejectedBusCap,
    RejectedDuplicateId,
};

struct VoiceRequestResult {
    VoiceOutcome outcome = VoiceOutcome::RejectedBudget;
    std::uint32_t voice_id = 0;
    bool has_stolen_voice = false;
    std::uint32_t stolen_voice_id = 0;
    MixBus stolen_bus = MixBus::Sfx;
};

class VoiceManager {
public:
    VoiceManager() {
        SetBudget(m_budget);
    }

    explicit VoiceManager(const VoiceBudgetConfig& budget) {
        SetBudget(budget);
    }

    void SetBudget(const VoiceBudgetConfig& budget) {
        m_budget.global_max_voices = std::min(budget.global_max_voices, kMaxVoiceCapacity);
        for (std::size_t i = 0; i < kMixBusCount; ++i) {
            m_budget.bus_max_voices[i] = std::min(budget.bus_max_voices[i], kMaxVoiceCapacity);
        }
        EnforceBudget();
        SyncOccupancyTelemetry();
    }

    const VoiceBudgetConfig& budget() const {
        return m_budget;
    }

    void SetTelemetryEnabled(bool enabled) {
        m_telemetry_enabled = enabled;
        if (m_telemetry_enabled) {
            SyncOccupancyTelemetry();
        }
    }

    bool telemetry_enabled() const {
        return m_telemetry_enabled;
    }

    void ResetTelemetry() {
        m_telemetry = {};
        if (m_telemetry_enabled) {
            SyncOccupancyTelemetry();
        }
    }

    const VoiceMixTelemetry& telemetry() const {
        return m_telemetry;
    }

    std::size_t active_count() const {
        return m_active_count;
    }

    std::size_t bus_active_count(MixBus bus) const {
        if (!IsValidMixBus(bus)) {
            return 0u;
        }
        return m_bus_active[BusIndex(bus)];
    }

    bool IsActive(std::uint32_t voice_id) const {
        return FindSlotById(voice_id) < kMaxVoiceCapacity;
    }

    // Request a voice using an internal strictly monotonic birth rank so older
    // equal-priority voices deterministically yield to newer requests.
    VoiceRequestResult RequestVoice(const VoiceRequest& request) {
        return RequestVoiceAtTick(request, m_next_birth_seq++);
    }

    // Request a voice with an explicit birth rank (smaller value = older).
    // Equal priority + equal birth rank breaks ties deterministically on the
    // smaller voice_id.
    VoiceRequestResult RequestVoiceAtTick(const VoiceRequest& request, std::uint64_t birth_rank) {
        VoiceRequestResult result{};
        result.voice_id = request.voice_id;

        if (!IsValidMixBus(request.bus)) {
            result.outcome = VoiceOutcome::RejectedBusCap;
            return result;
        }

        const std::size_t bus_idx = BusIndex(request.bus);
        if (FindSlotById(request.voice_id) < kMaxVoiceCapacity) {
            result.outcome = VoiceOutcome::RejectedDuplicateId;
            return result;
        }

        const std::size_t bus_cap = m_budget.bus_max_voices[bus_idx];
        const std::size_t global_cap = m_budget.global_max_voices;
        if (bus_cap == 0u) {
            RecordRejection(bus_idx);
            result.outcome = VoiceOutcome::RejectedBusCap;
            return result;
        }
        if (global_cap == 0u) {
            RecordRejection(bus_idx);
            result.outcome = VoiceOutcome::RejectedBudget;
            return result;
        }

        const bool bus_full = m_bus_active[bus_idx] >= bus_cap;
        const bool global_full = m_active_count >= global_cap;

        if (!bus_full && !global_full) {
            const std::size_t free_idx = FindFreeSlot();
            if (free_idx >= kMaxVoiceCapacity) {
                RecordRejection(bus_idx);
                result.outcome = VoiceOutcome::RejectedBudget;
                return result;
            }
            AssignSlot(free_idx, request, birth_rank);
            ++m_active_count;
            ++m_bus_active[bus_idx];
            SyncOccupancyTelemetry();
            result.outcome = VoiceOutcome::Started;
            return result;
        }

        // Enforce per-bus cap independently: when the incoming bus is full,
        // only voices on that bus are eligible victims. Otherwise steal the
        // lowest-priority voice globally.
        const std::size_t victim_idx =
            bus_full ? FindWorstVictim(true, request.bus) : FindWorstVictim(false, request.bus);
        if (victim_idx >= kMaxVoiceCapacity) {
            RecordRejection(bus_idx);
            result.outcome = bus_full ? VoiceOutcome::RejectedBusCap : VoiceOutcome::RejectedBudget;
            return result;
        }

        const VoiceSlot victim = m_slots[victim_idx];
        if (request.priority < victim.priority) {
            RecordRejection(bus_idx);
            result.outcome = bus_full ? VoiceOutcome::RejectedBusCap : VoiceOutcome::RejectedBudget;
            return result;
        }

        const std::size_t victim_bus_idx = BusIndex(victim.bus);
        if (m_bus_active[victim_bus_idx] > 0u) {
            --m_bus_active[victim_bus_idx];
        }
        ++m_bus_active[bus_idx];
        AssignSlot(victim_idx, request, birth_rank);

        if (m_telemetry_enabled) {
            ++m_telemetry.steals;
            ++m_telemetry.bus_drops[victim_bus_idx];
        }
        SyncOccupancyTelemetry();

        result.outcome = VoiceOutcome::StolenAndStarted;
        result.has_stolen_voice = true;
        result.stolen_voice_id = victim.voice_id;
        result.stolen_bus = victim.bus;
        return result;
    }

    bool StopVoice(std::uint32_t voice_id) {
        const std::size_t slot_idx = FindSlotById(voice_id);
        if (slot_idx >= kMaxVoiceCapacity) {
            return false;
        }
        const std::size_t bus_idx = BusIndex(m_slots[slot_idx].bus);
        m_slots[slot_idx] = {};
        if (m_active_count > 0u) {
            --m_active_count;
        }
        if (m_bus_active[bus_idx] > 0u) {
            --m_bus_active[bus_idx];
        }
        SyncOccupancyTelemetry();
        return true;
    }

    void Reset() {
        m_slots = {};
        m_bus_active = {};
        m_active_count = 0u;
        m_next_birth_seq = 0u;
        m_telemetry = {};
    }

private:
    struct VoiceSlot {
        bool active = false;
        std::uint32_t voice_id = 0;
        MixBus bus = MixBus::Sfx;
        std::uint8_t priority = VoicePriority::kNormal;
        std::uint64_t birth_rank = 0;
    };

    static bool IsWorseVictim(const VoiceSlot& candidate, const VoiceSlot& current) {
        if (candidate.priority != current.priority) {
            return candidate.priority < current.priority;
        }
        if (candidate.birth_rank != current.birth_rank) {
            return candidate.birth_rank < current.birth_rank;
        }
        return candidate.voice_id < current.voice_id;
    }

    void AssignSlot(std::size_t slot_idx, const VoiceRequest& request, std::uint64_t birth_rank) {
        m_slots[slot_idx] = VoiceSlot{
            .active = true,
            .voice_id = request.voice_id,
            .bus = request.bus,
            .priority = request.priority,
            .birth_rank = birth_rank,
        };
    }

    std::size_t FindSlotById(std::uint32_t voice_id) const {
        for (std::size_t i = 0; i < kMaxVoiceCapacity; ++i) {
            if (m_slots[i].active && m_slots[i].voice_id == voice_id) {
                return i;
            }
        }
        return kMaxVoiceCapacity;
    }

    std::size_t FindFreeSlot() const {
        for (std::size_t i = 0; i < kMaxVoiceCapacity; ++i) {
            if (!m_slots[i].active) {
                return i;
            }
        }
        return kMaxVoiceCapacity;
    }

    std::size_t FindWorstVictim(bool filter_bus, MixBus target_bus) const {
        std::size_t best_idx = kMaxVoiceCapacity;
        for (std::size_t i = 0; i < kMaxVoiceCapacity; ++i) {
            if (!m_slots[i].active) {
                continue;
            }
            if (filter_bus && m_slots[i].bus != target_bus) {
                continue;
            }
            if (best_idx >= kMaxVoiceCapacity || IsWorseVictim(m_slots[i], m_slots[best_idx])) {
                best_idx = i;
            }
        }
        return best_idx;
    }

    void EvictSlot(std::size_t slot_idx) {
        const std::size_t bus_idx = BusIndex(m_slots[slot_idx].bus);
        m_slots[slot_idx] = {};
        if (m_active_count > 0u) {
            --m_active_count;
        }
        if (m_bus_active[bus_idx] > 0u) {
            --m_bus_active[bus_idx];
        }
        if (m_telemetry_enabled) {
            ++m_telemetry.steals;
            ++m_telemetry.bus_drops[bus_idx];
        }
    }

    void EnforceBudget() {
        for (std::size_t b = 0; b < kMixBusCount; ++b) {
            const auto bus = static_cast<MixBus>(b);
            while (m_bus_active[b] > m_budget.bus_max_voices[b]) {
                const std::size_t victim_idx = FindWorstVictim(true, bus);
                if (victim_idx >= kMaxVoiceCapacity) {
                    break;
                }
                EvictSlot(victim_idx);
            }
        }
        while (m_active_count > m_budget.global_max_voices) {
            const std::size_t victim_idx = FindWorstVictim(false, MixBus::Sfx);
            if (victim_idx >= kMaxVoiceCapacity) {
                break;
            }
            EvictSlot(victim_idx);
        }
    }

    void RecordRejection(std::size_t bus_idx) {
        if (!m_telemetry_enabled) {
            return;
        }
        ++m_telemetry.rejections;
        ++m_telemetry.bus_drops[bus_idx];
    }

    void SyncOccupancyTelemetry() {
        if (!m_telemetry_enabled) {
            return;
        }
        m_telemetry.active_voices = static_cast<std::uint64_t>(m_active_count);
        if (m_telemetry.active_voices > m_telemetry.peak_active_voices) {
            m_telemetry.peak_active_voices = m_telemetry.active_voices;
        }
        for (std::size_t i = 0; i < kMixBusCount; ++i) {
            m_telemetry.bus_active[i] = static_cast<std::uint64_t>(m_bus_active[i]);
        }
    }

    VoiceBudgetConfig m_budget{};
    std::array<VoiceSlot, kMaxVoiceCapacity> m_slots{};
    std::array<std::size_t, kMixBusCount> m_bus_active{};
    std::size_t m_active_count = 0u;
    std::uint64_t m_next_birth_seq = 0u;
    bool m_telemetry_enabled = false;
    VoiceMixTelemetry m_telemetry{};
};

// ---------------------------------------------------------------------------
// Multi-trigger sidechain ducking controller (built on MixerDucker).
// ---------------------------------------------------------------------------

struct DuckRule {
    float attack_seconds = 0.03f;
    float release_seconds = 0.60f;
    float music_floor_gain = 1.0f;
    float ambient_floor_gain = 1.0f;
    float sfx_floor_gain = 1.0f;
};

inline DuckRule ClampDuckRule(const DuckRule& rule) {
    DuckRule clamped;
    clamped.attack_seconds = ClampAttackSeconds(rule.attack_seconds);
    clamped.release_seconds = ClampReleaseSeconds(rule.release_seconds);
    clamped.music_floor_gain = ClampFloorGain(rule.music_floor_gain);
    clamped.ambient_floor_gain = ClampFloorGain(rule.ambient_floor_gain);
    clamped.sfx_floor_gain = ClampFloorGain(rule.sfx_floor_gain);
    return clamped;
}

class MixDuckController {
public:
    MixDuckController() = default;

    explicit MixDuckController(const std::array<DuckRule, kDuckTriggerCount>& rules) {
        SetRules(rules);
    }

    void SetRules(const std::array<DuckRule, kDuckTriggerCount>& rules) {
        for (std::size_t i = 0; i < kDuckTriggerCount; ++i) {
            m_rules[i] = ClampDuckRule(rules[i]);
            DuckParams params;
            params.attack_seconds = m_rules[i].attack_seconds;
            params.release_seconds = m_rules[i].release_seconds;
            params.floor_gain = m_rules[i].ambient_floor_gain;
            params.music_floor_gain = m_rules[i].music_floor_gain;
            m_duckers[i].SetParams(params);
        }
    }

    const DuckRule& rule(DuckTrigger trigger) const {
        return m_rules[TriggerIndex(trigger)];
    }

    void OnTriggerStart(DuckTrigger trigger) {
        if (!IsValidDuckTrigger(trigger)) {
            return;
        }
        m_duckers[TriggerIndex(trigger)].OnEventStart();
    }

    void OnTriggerEnd(DuckTrigger trigger) {
        if (!IsValidDuckTrigger(trigger)) {
            return;
        }
        m_duckers[TriggerIndex(trigger)].OnEventEnd();
    }

    void Advance(float dt_seconds) {
        const float clean_dt = std::max(0.0f, SanitizeFinite(dt_seconds, 0.0f));
        for (std::size_t i = 0; i < kDuckTriggerCount; ++i) {
            m_duckers[i].Advance(clean_dt);
        }
    }

    float TriggerDuck01(DuckTrigger trigger) const {
        if (!IsValidDuckTrigger(trigger)) {
            return 0.0f;
        }
        return m_duckers[TriggerIndex(trigger)].duck01();
    }

    // Combined duck gain for the requested bus: takes the deepest (minimum)
    // attenuation across all triggers so overlapping cues stay readable
    // without multiplying down to silence.
    float BusDuckGain(MixBus bus) const {
        float gain = 1.0f;
        for (std::size_t i = 0; i < kDuckTriggerCount; ++i) {
            switch (bus) {
                case MixBus::Music:
                    gain = std::min(gain, m_duckers[i].MusicGain());
                    break;
                case MixBus::Ambient:
                    gain = std::min(gain, m_duckers[i].AmbientGain());
                    break;
                case MixBus::Sfx:
                    gain =
                        std::min(gain, DuckGain(m_duckers[i].duck01(), m_rules[i].sfx_floor_gain));
                    break;
                case MixBus::Events:
                case MixBus::Ui:
                case MixBus::Dialogue:
                case MixBus::Count:
                    return 1.0f;
            }
        }
        return gain;
    }

    void Reset() {
        for (std::size_t i = 0; i < kDuckTriggerCount; ++i) {
            m_duckers[i].Reset();
        }
    }

private:
    std::array<DuckRule, kDuckTriggerCount> m_rules{};
    std::array<MixerDucker, kDuckTriggerCount> m_duckers{};
};

// ---------------------------------------------------------------------------
// Master peak limiter (instant attack, smooth release, strict ceiling clamp).
// ---------------------------------------------------------------------------

class MasterPeakLimiter {
public:
    MasterPeakLimiter() {
        Configure(-1.0f, 80.0f, kDefaultSampleRateHz);
    }

    MasterPeakLimiter(float ceiling_db, float release_ms, float sample_rate_hz) {
        Configure(ceiling_db, release_ms, sample_rate_hz);
    }

    void Configure(float ceiling_db, float release_ms, float sample_rate_hz) {
        m_ceiling_db = std::clamp(
            SanitizeFinite(ceiling_db, -1.0f), kMinLimiterCeilingDb, kMaxLimiterCeilingDb);
        m_ceiling_linear = std::clamp(DbToLinear(m_ceiling_db), 1e-4f, 1.0f);
        m_release_ms = std::clamp(
            SanitizeFinite(release_ms, 80.0f), kMinLimiterReleaseMs, kMaxLimiterReleaseMs);
        m_sample_rate_hz = std::clamp(SanitizeFinite(sample_rate_hz, kDefaultSampleRateHz),
                                      kMinSampleRateHz,
                                      kMaxSampleRateHz);
        const float release_samples = m_sample_rate_hz * (m_release_ms * 0.001f);
        m_release_coeff = 1.0f - std::exp(-1.0f / std::max(1.0f, release_samples));
    }

    float ProcessSample(float sample, VoiceMixTelemetry* telemetry = nullptr) {
        const float clean = SanitizeFinite(sample, 0.0f);
        const float abs_sample = std::fabs(clean);
        const bool engaged = UpdateGainForPeak(abs_sample);

        float out = clean * m_gain;
        bool clamped = false;
        if (out > m_ceiling_linear) {
            out = m_ceiling_linear;
            clamped = true;
        } else if (out < -m_ceiling_linear) {
            out = -m_ceiling_linear;
            clamped = true;
        }

        if (telemetry != nullptr) {
            if (engaged || clamped) {
                ++telemetry->limiter_engagements;
            }
            if (abs_sample > m_ceiling_linear) {
                ++telemetry->clipped_samples_prevented;
            }
        }
        return out;
    }

    void ProcessStereoFrame(float& left, float& right, VoiceMixTelemetry* telemetry = nullptr) {
        const float clean_l = SanitizeFinite(left, 0.0f);
        const float clean_r = SanitizeFinite(right, 0.0f);
        const float linked_peak = std::max(std::fabs(clean_l), std::fabs(clean_r));
        const bool engaged = UpdateGainForPeak(linked_peak);

        float out_l = clean_l * m_gain;
        float out_r = clean_r * m_gain;
        bool clamped = false;
        if (out_l > m_ceiling_linear) {
            out_l = m_ceiling_linear;
            clamped = true;
        } else if (out_l < -m_ceiling_linear) {
            out_l = -m_ceiling_linear;
            clamped = true;
        }
        if (out_r > m_ceiling_linear) {
            out_r = m_ceiling_linear;
            clamped = true;
        } else if (out_r < -m_ceiling_linear) {
            out_r = -m_ceiling_linear;
            clamped = true;
        }

        if (telemetry != nullptr) {
            if (engaged || clamped) {
                ++telemetry->limiter_engagements;
            }
            if (linked_peak > m_ceiling_linear) {
                ++telemetry->clipped_samples_prevented;
            }
        }
        left = out_l;
        right = out_r;
    }

    void ProcessBuffer(std::span<float> samples, VoiceMixTelemetry* telemetry = nullptr) {
        for (float& sample : samples) {
            sample = ProcessSample(sample, telemetry);
        }
    }

    void Reset() {
        m_gain = 1.0f;
    }

    float ceiling_db() const {
        return m_ceiling_db;
    }

    float ceiling_linear() const {
        return m_ceiling_linear;
    }

    float release_ms() const {
        return m_release_ms;
    }

    float current_gain() const {
        return m_gain;
    }

private:
    bool UpdateGainForPeak(float abs_peak) {
        bool engaged = false;
        if (abs_peak > 0.0f && abs_peak * m_gain > m_ceiling_linear) {
            // Instant attack ensures output never exceeds the ceiling on spikes.
            m_gain = m_ceiling_linear / abs_peak;
            engaged = true;
        } else if (m_gain < 1.0f) {
            m_gain = std::min(1.0f, m_gain + (1.0f - m_gain) * m_release_coeff);
            if (1.0f - m_gain < 1e-5f) {
                m_gain = 1.0f;
            }
            if (abs_peak > 0.0f && abs_peak * m_gain > m_ceiling_linear) {
                m_gain = m_ceiling_linear / abs_peak;
            }
            engaged = true;
        }
        return engaged;
    }

    float m_ceiling_db = -1.0f;
    float m_ceiling_linear = 0.8912509f;
    float m_release_ms = 80.0f;
    float m_sample_rate_hz = kDefaultSampleRateHz;
    float m_release_coeff = 0.00026f;
    float m_gain = 1.0f;
};

// ---------------------------------------------------------------------------
// Named mix presets: stylised_readable and cinematic.
// ---------------------------------------------------------------------------

enum class MixPresetId : std::uint8_t {
    StylisedReadable = 0,
    Cinematic,
};

struct MixPreset {
    MixPresetId id = MixPresetId::StylisedReadable;
    std::string_view name = "stylised_readable";
    // Per-bus trim in dB, indexed by MixBus.
    std::array<float, kMixBusCount> bus_trim_db{};
    // Per-trigger ducking rules, indexed by DuckTrigger.
    std::array<DuckRule, kDuckTriggerCount> duck_rules{};
    float limiter_ceiling_db = -1.0f;
    float limiter_release_ms = 60.0f;
    // Target integrated RMS loudness (dBFS) on orthogonal reference stems at
    // -20 dBFS RMS per bus.
    float integrated_loudness_target_dbfs = -14.0f;
    // Master pre-limiter trim (dB) calibrating the reference stem balance onto
    // integrated_loudness_target_dbfs.
    float master_trim_db = 0.0f;
    VoiceBudgetConfig voice_budget{};
};

// `stylised_readable`: foregrounds dialogue, gameplay SFX, events, and UI with
// tighter ducking, faster limiter recovery, and a brighter -14.0 dBFS target.
inline MixPreset MakeStylisedReadablePreset() {
    MixPreset preset;
    preset.id = MixPresetId::StylisedReadable;
    preset.name = "stylised_readable";
    preset.bus_trim_db = {
        -6.0f, // Music: kept tucked below gameplay cues
        -9.0f, // Ambient: clean, unobtrusive bed
        -1.5f, // Sfx: crisp, readable feedback
        0.0f,  // Events: prominent world cues
        -2.0f, // Ui: clear interaction feedback
        1.5f,  // Dialogue: front and center
    };
    preset.duck_rules[TriggerIndex(DuckTrigger::Dialogue)] = DuckRule{
        .attack_seconds = 0.025f,
        .release_seconds = 0.45f,
        .music_floor_gain = DbToLinear(-14.0f),
        .ambient_floor_gain = DbToLinear(-12.0f),
        .sfx_floor_gain = DbToLinear(-3.0f),
    };
    preset.duck_rules[TriggerIndex(DuckTrigger::Thunder)] = DuckRule{
        .attack_seconds = 0.020f,
        .release_seconds = 0.60f,
        .music_floor_gain = DbToLinear(-8.0f),
        .ambient_floor_gain = DbToLinear(-6.0f),
        .sfx_floor_gain = 1.0f,
    };
    preset.duck_rules[TriggerIndex(DuckTrigger::Alert)] = DuckRule{
        .attack_seconds = 0.015f,
        .release_seconds = 0.40f,
        .music_floor_gain = DbToLinear(-12.0f),
        .ambient_floor_gain = DbToLinear(-10.0f),
        .sfx_floor_gain = DbToLinear(-4.0f),
    };
    preset.limiter_ceiling_db = -1.0f;
    preset.limiter_release_ms = 60.0f;
    preset.integrated_loudness_target_dbfs = -14.0f;
    // Reference sum of 6 orthogonal -20 dBFS stems after bus trims is
    // -13.842 dBFS; -0.16 dB aligns it to -14.0 dBFS.
    preset.master_trim_db = -0.16f;
    preset.voice_budget = VoiceBudgetConfig{
        .global_max_voices = 32,
        .bus_max_voices = {2, 6, 14, 4, 4, 2},
    };
    return preset;
}

// `cinematic`: preserves musical and atmospheric weight with gentler ducking,
// slower limiter recovery, a stricter -1.5 dB ceiling, and a -18.0 dBFS target
// for wider dynamic range.
inline MixPreset MakeCinematicPreset() {
    MixPreset preset;
    preset.id = MixPresetId::Cinematic;
    preset.name = "cinematic";
    preset.bus_trim_db = {
        -2.0f, // Music: fuller score presence
        -4.0f, // Ambient: immersive world bed
        -3.0f, // Sfx: balanced within the scene
        1.0f,  // Events: dramatic impact
        -6.0f, // Ui: restrained and diegetic
        0.0f,  // Dialogue: natural dynamic anchor
    };
    preset.duck_rules[TriggerIndex(DuckTrigger::Dialogue)] = DuckRule{
        .attack_seconds = 0.045f,
        .release_seconds = 0.90f,
        .music_floor_gain = DbToLinear(-10.0f),
        .ambient_floor_gain = DbToLinear(-8.0f),
        .sfx_floor_gain = DbToLinear(-2.0f),
    };
    preset.duck_rules[TriggerIndex(DuckTrigger::Thunder)] = DuckRule{
        .attack_seconds = 0.030f,
        .release_seconds = 1.20f,
        .music_floor_gain = DbToLinear(-6.0f),
        .ambient_floor_gain = DbToLinear(-4.0f),
        .sfx_floor_gain = 1.0f,
    };
    preset.duck_rules[TriggerIndex(DuckTrigger::Alert)] = DuckRule{
        .attack_seconds = 0.025f,
        .release_seconds = 0.70f,
        .music_floor_gain = DbToLinear(-9.0f),
        .ambient_floor_gain = DbToLinear(-7.0f),
        .sfx_floor_gain = DbToLinear(-2.0f),
    };
    preset.limiter_ceiling_db = -1.5f;
    preset.limiter_release_ms = 120.0f;
    preset.integrated_loudness_target_dbfs = -18.0f;
    // Reference sum of 6 orthogonal -20 dBFS stems after bus trims is
    // -13.936 dBFS; -4.06 dB aligns it to -18.0 dBFS.
    preset.master_trim_db = -4.06f;
    preset.voice_budget = VoiceBudgetConfig{
        .global_max_voices = 64,
        .bus_max_voices = {4, 14, 26, 10, 6, 4},
    };
    return preset;
}

inline MixPreset GetMixPreset(MixPresetId id) {
    switch (id) {
        case MixPresetId::StylisedReadable:
            return MakeStylisedReadablePreset();
        case MixPresetId::Cinematic:
            return MakeCinematicPreset();
    }
    return MakeStylisedReadablePreset();
}

inline bool FindMixPresetByName(std::string_view name, MixPreset& out_preset) {
    if (name == "stylised_readable") {
        out_preset = MakeStylisedReadablePreset();
        return true;
    }
    if (name == "cinematic") {
        out_preset = MakeCinematicPreset();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Combined real-time-safe mix policy processor.
// ---------------------------------------------------------------------------

struct BusFrame {
    std::array<float, kMixBusCount> samples{};
};

class MixPolicyProcessor {
public:
    MixPolicyProcessor() {
        ApplyPreset(MakeStylisedReadablePreset(), kDefaultSampleRateHz);
    }

    explicit MixPolicyProcessor(const MixPreset& preset,
                                float sample_rate_hz = kDefaultSampleRateHz) {
        ApplyPreset(preset, sample_rate_hz);
    }

    void ApplyPreset(const MixPreset& preset, float sample_rate_hz = kDefaultSampleRateHz) {
        m_preset = preset;
        m_sample_rate_hz = std::clamp(SanitizeFinite(sample_rate_hz, kDefaultSampleRateHz),
                                      kMinSampleRateHz,
                                      kMaxSampleRateHz);
        for (std::size_t i = 0; i < kMixBusCount; ++i) {
            m_bus_trim_linear[i] = DbToLinear(preset.bus_trim_db[i]);
        }
        m_master_trim_linear = DbToLinear(preset.master_trim_db);
        m_voices.SetBudget(preset.voice_budget);
        m_ducker.SetRules(preset.duck_rules);
        m_limiter.Configure(preset.limiter_ceiling_db, preset.limiter_release_ms, m_sample_rate_hz);
    }

    const MixPreset& preset() const {
        return m_preset;
    }

    void SetMasterTrimDb(float trim_db) {
        m_master_trim_linear = DbToLinear(trim_db);
    }

    void SetBudget(const VoiceBudgetConfig& budget) {
        m_voices.SetBudget(budget);
    }

    void SetTelemetryEnabled(bool enabled) {
        m_telemetry_enabled = enabled;
        m_voices.SetTelemetryEnabled(enabled);
    }

    bool telemetry_enabled() const {
        return m_telemetry_enabled;
    }

    void ResetTelemetry() {
        m_voices.ResetTelemetry();
        m_limiter_telemetry = {};
    }

    VoiceMixTelemetry telemetry() const {
        VoiceMixTelemetry combined = m_voices.telemetry();
        combined.limiter_engagements = m_limiter_telemetry.limiter_engagements;
        combined.clipped_samples_prevented = m_limiter_telemetry.clipped_samples_prevented;
        return combined;
    }

    VoiceRequestResult RequestVoice(const VoiceRequest& request) {
        return m_voices.RequestVoice(request);
    }

    VoiceRequestResult RequestVoiceAtTick(const VoiceRequest& request, std::uint64_t birth_rank) {
        return m_voices.RequestVoiceAtTick(request, birth_rank);
    }

    bool StopVoice(std::uint32_t voice_id) {
        return m_voices.StopVoice(voice_id);
    }

    void OnTriggerStart(DuckTrigger trigger) {
        m_ducker.OnTriggerStart(trigger);
    }

    void OnTriggerEnd(DuckTrigger trigger) {
        m_ducker.OnTriggerEnd(trigger);
    }

    const VoiceManager& voices() const {
        return m_voices;
    }

    const MixDuckController& ducker() const {
        return m_ducker;
    }

    const MasterPeakLimiter& limiter() const {
        return m_limiter;
    }

    // Sum all buses with preset trims, sidechain ducking, master trim, and the
    // master peak limiter. Zero allocations, zero locks, zero wall-clock calls.
    float ProcessFrame(const BusFrame& frame) {
        m_ducker.Advance(1.0f / m_sample_rate_hz);
        float sum = 0.0f;
        for (std::size_t i = 0; i < kMixBusCount; ++i) {
            const auto bus = static_cast<MixBus>(i);
            const float bus_sample = SanitizeFinite(frame.samples[i], 0.0f);
            sum += bus_sample * m_bus_trim_linear[i] * m_ducker.BusDuckGain(bus);
        }
        sum *= m_master_trim_linear;
        return m_limiter.ProcessSample(sum, m_telemetry_enabled ? &m_limiter_telemetry : nullptr);
    }

    void Reset() {
        m_voices.Reset();
        m_ducker.Reset();
        m_limiter.Reset();
        m_limiter_telemetry = {};
    }

private:
    MixPreset m_preset{};
    float m_sample_rate_hz = kDefaultSampleRateHz;
    std::array<float, kMixBusCount> m_bus_trim_linear{};
    float m_master_trim_linear = 1.0f;
    VoiceManager m_voices{};
    MixDuckController m_ducker{};
    MasterPeakLimiter m_limiter{};
    bool m_telemetry_enabled = false;
    VoiceMixTelemetry m_limiter_telemetry{};
};

} // namespace Luminumbra::Client::Audio
