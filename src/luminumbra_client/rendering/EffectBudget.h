#pragma once

// Pure, deterministic, GL-free field-driven effect budget, quota, and
// frame-buffer generation layer.
//
// Design invariants:
//  - Strictly counter-based: never reads wall-clock timers.
//  - Refusals are never silent: every clamped or rejected submission appends a
//    structured EffectRefusalRecord with an explicit non-empty reason name and
//    exact submitted/accepted/refused conservation.
//  - Reproducible: identical (seed, frame_index, field_samples, limits) yield
//    byte-identical EffectParticleRecord buffers regardless of caller sample
//    order.
//  - One-way read-only bridge: field samples enter as const values; nothing in
//    this header mutates simulation, world, or replay authority state.

#include "luminumbra_common/core/IntegerPrimitives.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numeric>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Luminumbra::Rendering {

inline constexpr std::size_t kEffectParticleStride = 24;
inline constexpr std::uint32_t kDefaultMaxParticlesPerFrame = 65536u;
inline constexpr std::uint32_t kDefaultMaxEmittersPerFrame = 256u;
inline constexpr std::uint32_t kDefaultMaxDrawsPerFrame = 64u;
inline constexpr std::uint32_t kDefaultMaxParticlesPerEffect = 4096u;
inline constexpr std::uint32_t kDefaultMaxEmittersPerEffect = 32u;
inline constexpr std::uint32_t kDefaultMaxDrawsPerEffect = 8u;

inline constexpr std::uint32_t kHardMaxParticlesPerFrame = 65536u;
inline constexpr std::uint32_t kHardMaxEmittersPerFrame = 256u;
inline constexpr std::uint32_t kHardMaxDrawsPerFrame = 1024u;

// Packed 24-byte instance record matching Rhi::ParticleInstance layout without
// pulling graphics device headers into CPU-only callers and tests.
#pragma pack(push, 1)
struct EffectParticleRecord {
    float pos[3]{};
    float size = 0.0f;
    std::uint8_t color[4]{};
    std::uint16_t atlas_layer = 0;
    std::int8_t rotation = 0;
    std::uint8_t streak = 0;
};
#pragma pack(pop)
static_assert(sizeof(EffectParticleRecord) == kEffectParticleStride);
static_assert(std::is_trivially_copyable_v<EffectParticleRecord>);

enum class EffectRefusalReason : std::uint8_t {
    None = 0,
    InvalidLimits,
    InvalidSubmission,
    InvalidFieldSample,
    FrameEmitterCapExceeded,
    EffectEmitterQuotaExceeded,
    FrameParticleCapExceeded,
    EffectParticleQuotaExceeded,
    FrameDrawCapExceeded,
    EffectDrawQuotaExceeded,
};

[[nodiscard]] constexpr std::string_view
effect_refusal_reason_name(EffectRefusalReason reason) noexcept {
    switch (reason) {
        case EffectRefusalReason::None:
            return "none";
        case EffectRefusalReason::InvalidLimits:
            return "invalid_limits";
        case EffectRefusalReason::InvalidSubmission:
            return "invalid_submission";
        case EffectRefusalReason::InvalidFieldSample:
            return "invalid_field_sample";
        case EffectRefusalReason::FrameEmitterCapExceeded:
            return "frame_emitter_cap_exceeded";
        case EffectRefusalReason::EffectEmitterQuotaExceeded:
            return "effect_emitter_quota_exceeded";
        case EffectRefusalReason::FrameParticleCapExceeded:
            return "frame_particle_cap_exceeded";
        case EffectRefusalReason::EffectParticleQuotaExceeded:
            return "effect_particle_quota_exceeded";
        case EffectRefusalReason::FrameDrawCapExceeded:
            return "frame_draw_cap_exceeded";
        case EffectRefusalReason::EffectDrawQuotaExceeded:
            return "effect_draw_quota_exceeded";
    }
    return "unknown_refusal";
}

struct EffectBudgetLimits {
    std::uint32_t max_particles_per_frame = kDefaultMaxParticlesPerFrame;
    std::uint32_t max_emitters_per_frame = kDefaultMaxEmittersPerFrame;
    std::uint32_t max_draws_per_frame = kDefaultMaxDrawsPerFrame;
    std::uint32_t max_particles_per_effect = kDefaultMaxParticlesPerEffect;
    std::uint32_t max_emitters_per_effect = kDefaultMaxEmittersPerEffect;
    std::uint32_t max_draws_per_effect = kDefaultMaxDrawsPerEffect;

    [[nodiscard]] constexpr bool valid() const noexcept {
        if (max_particles_per_frame == 0u || max_particles_per_frame > kHardMaxParticlesPerFrame) {
            return false;
        }
        if (max_emitters_per_frame == 0u || max_emitters_per_frame > kHardMaxEmittersPerFrame) {
            return false;
        }
        if (max_draws_per_frame == 0u || max_draws_per_frame > kHardMaxDrawsPerFrame) {
            return false;
        }
        if (max_particles_per_effect == 0u || max_particles_per_effect > max_particles_per_frame) {
            return false;
        }
        if (max_emitters_per_effect == 0u || max_emitters_per_effect > max_emitters_per_frame) {
            return false;
        }
        if (max_draws_per_effect == 0u || max_draws_per_effect > max_draws_per_frame) {
            return false;
        }
        return true;
    }
};
static_assert(EffectBudgetLimits{}.valid());

struct EffectSubmission {
    std::uint32_t effect_id = 0;
    std::uint32_t requested_emitters = 1;
    std::uint32_t requested_particles = 0;
    std::uint32_t requested_draws = 1;
};

struct EffectAdmission {
    bool accepted = false;
    std::uint32_t accepted_emitters = 0;
    std::uint32_t accepted_particles = 0;
    std::uint32_t accepted_draws = 0;
    std::uint32_t refused_emitters = 0;
    std::uint32_t refused_particles = 0;
    std::uint32_t refused_draws = 0;
    EffectRefusalReason primary_reason = EffectRefusalReason::None;
};

struct EffectRefusalRecord {
    std::uint32_t effect_id = 0;
    EffectRefusalReason reason = EffectRefusalReason::None;
    std::uint32_t requested_emitters = 0;
    std::uint32_t accepted_emitters = 0;
    std::uint32_t refused_emitters = 0;
    std::uint32_t requested_particles = 0;
    std::uint32_t accepted_particles = 0;
    std::uint32_t refused_particles = 0;
    std::uint32_t requested_draws = 0;
    std::uint32_t accepted_draws = 0;
    std::uint32_t refused_draws = 0;

    [[nodiscard]] constexpr std::string_view reason_name() const noexcept {
        return effect_refusal_reason_name(reason);
    }
};

struct EffectQuotaTelemetry {
    std::uint64_t submitted_emitters = 0;
    std::uint64_t accepted_emitters = 0;
    std::uint64_t refused_emitters = 0;
    std::uint64_t submitted_particles = 0;
    std::uint64_t accepted_particles = 0;
    std::uint64_t refused_particles = 0;
    std::uint64_t submitted_draws = 0;
    std::uint64_t accepted_draws = 0;
    std::uint64_t refused_draws = 0;
    std::uint64_t clamped_submissions = 0;
    std::vector<EffectRefusalRecord> refusals;

    [[nodiscard]] bool has_refusals() const noexcept {
        return !refusals.empty();
    }

    [[nodiscard]] std::size_t refusal_count(EffectRefusalReason reason) const noexcept {
        std::size_t count = 0;
        for (const auto& entry : refusals) {
            if (entry.reason == reason) {
                ++count;
            }
        }
        return count;
    }

    [[nodiscard]] bool consistent() const noexcept {
        if (submitted_emitters != accepted_emitters + refused_emitters ||
            submitted_particles != accepted_particles + refused_particles ||
            submitted_draws != accepted_draws + refused_draws) {
            return false;
        }
        const bool any_refused =
            refused_emitters > 0u || refused_particles > 0u || refused_draws > 0u;
        if (any_refused && refusals.empty()) {
            return false;
        }
        for (const auto& entry : refusals) {
            if (entry.reason == EffectRefusalReason::None || entry.reason_name().empty()) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool within_limits(const EffectBudgetLimits& limits) const noexcept {
        if (!limits.valid()) {
            return accepted_emitters == 0u && accepted_particles == 0u && accepted_draws == 0u;
        }
        return accepted_emitters <= limits.max_emitters_per_frame &&
               accepted_particles <= limits.max_particles_per_frame &&
               accepted_draws <= limits.max_draws_per_frame;
    }
};

// Strictly counter-based per-frame budget and per-effect quota enforcer.
class EffectBudget {
public:
    explicit EffectBudget(const EffectBudgetLimits& limits = {})
        : m_limits(limits)
        , m_limits_valid(limits.valid()) {}

    void reset_frame() {
        m_effect_usage.clear();
        m_telemetry = EffectQuotaTelemetry{};
    }

    [[nodiscard]] const EffectBudgetLimits& limits() const noexcept {
        return m_limits;
    }

    [[nodiscard]] const EffectQuotaTelemetry& telemetry() const noexcept {
        return m_telemetry;
    }

    void record_invalid_submission(std::uint32_t effect_id,
                                   std::uint32_t requested_emitters,
                                   std::uint32_t requested_particles,
                                   std::uint32_t requested_draws,
                                   EffectRefusalReason reason) {
        m_telemetry.submitted_emitters += requested_emitters;
        m_telemetry.submitted_particles += requested_particles;
        m_telemetry.submitted_draws += requested_draws;
        m_telemetry.refused_emitters += requested_emitters;
        m_telemetry.refused_particles += requested_particles;
        m_telemetry.refused_draws += requested_draws;
        m_telemetry.refusals.push_back(EffectRefusalRecord{
            .effect_id = effect_id,
            .reason = reason,
            .requested_emitters = requested_emitters,
            .accepted_emitters = 0u,
            .refused_emitters = requested_emitters,
            .requested_particles = requested_particles,
            .accepted_particles = 0u,
            .refused_particles = requested_particles,
            .requested_draws = requested_draws,
            .accepted_draws = 0u,
            .refused_draws = requested_draws,
        });
    }

    EffectAdmission submit(const EffectSubmission& req) {
        if (!m_limits_valid) {
            return refuse_entire_submission(req, EffectRefusalReason::InvalidLimits);
        }
        if (req.requested_emitters == 0u && req.requested_particles == 0u &&
            req.requested_draws == 0u) {
            return refuse_entire_submission(req, EffectRefusalReason::InvalidSubmission);
        }

        EffectUsage& usage = find_or_create_usage(req.effect_id);

        if (req.requested_emitters > 0u) {
            const auto emitter_cap = remaining_cap(m_telemetry.accepted_emitters,
                                                   m_limits.max_emitters_per_frame,
                                                   usage.emitters,
                                                   m_limits.max_emitters_per_effect,
                                                   EffectRefusalReason::FrameEmitterCapExceeded,
                                                   EffectRefusalReason::EffectEmitterQuotaExceeded);
            if (req.requested_emitters > emitter_cap.remaining) {
                return refuse_entire_submission(req, emitter_cap.reason);
            }
        }

        std::uint32_t accepted_draws = req.requested_draws;
        EffectRefusalReason draw_refusal_reason = EffectRefusalReason::None;
        if (req.requested_draws > 0u) {
            const auto draw_cap = remaining_cap(m_telemetry.accepted_draws,
                                                m_limits.max_draws_per_frame,
                                                usage.draws,
                                                m_limits.max_draws_per_effect,
                                                EffectRefusalReason::FrameDrawCapExceeded,
                                                EffectRefusalReason::EffectDrawQuotaExceeded);
            if (draw_cap.remaining == 0u) {
                return refuse_entire_submission(req, draw_cap.reason);
            }
            if (req.requested_draws > draw_cap.remaining) {
                accepted_draws = static_cast<std::uint32_t>(draw_cap.remaining);
                draw_refusal_reason = draw_cap.reason;
            }
        }

        std::uint32_t accepted_particles = req.requested_particles;
        EffectRefusalReason particle_refusal_reason = EffectRefusalReason::None;
        if (req.requested_particles > 0u) {
            const auto particle_cap =
                remaining_cap(m_telemetry.accepted_particles,
                              m_limits.max_particles_per_frame,
                              usage.particles,
                              m_limits.max_particles_per_effect,
                              EffectRefusalReason::FrameParticleCapExceeded,
                              EffectRefusalReason::EffectParticleQuotaExceeded);
            if (req.requested_particles > particle_cap.remaining) {
                accepted_particles = static_cast<std::uint32_t>(particle_cap.remaining);
                particle_refusal_reason = particle_cap.reason;
            }
        }

        const std::uint32_t refused_draws = req.requested_draws - accepted_draws;
        const std::uint32_t refused_particles = req.requested_particles - accepted_particles;

        // If the submission requested particles and none fit, refuse the whole
        // submission instead of consuming an emitter/draw slot for zero output.
        if (req.requested_particles > 0u && accepted_particles == 0u) {
            return refuse_entire_submission(req, particle_refusal_reason);
        }

        EffectAdmission admission;
        admission.accepted = true;
        admission.accepted_emitters = req.requested_emitters;
        admission.accepted_particles = accepted_particles;
        admission.accepted_draws = accepted_draws;
        admission.refused_emitters = 0u;
        admission.refused_particles = refused_particles;
        admission.refused_draws = refused_draws;

        m_telemetry.submitted_emitters += req.requested_emitters;
        m_telemetry.accepted_emitters += admission.accepted_emitters;
        m_telemetry.submitted_particles += req.requested_particles;
        m_telemetry.accepted_particles += admission.accepted_particles;
        m_telemetry.refused_particles += admission.refused_particles;
        m_telemetry.submitted_draws += req.requested_draws;
        m_telemetry.accepted_draws += admission.accepted_draws;
        m_telemetry.refused_draws += admission.refused_draws;

        usage.emitters += admission.accepted_emitters;
        usage.particles += admission.accepted_particles;
        usage.draws += admission.accepted_draws;

        if (refused_particles > 0u || refused_draws > 0u) {
            ++m_telemetry.clamped_submissions;
        }
        if (refused_particles > 0u) {
            admission.primary_reason = particle_refusal_reason;
            m_telemetry.refusals.push_back(EffectRefusalRecord{
                .effect_id = req.effect_id,
                .reason = particle_refusal_reason,
                .requested_emitters = req.requested_emitters,
                .accepted_emitters = admission.accepted_emitters,
                .refused_emitters = 0u,
                .requested_particles = req.requested_particles,
                .accepted_particles = admission.accepted_particles,
                .refused_particles = refused_particles,
                .requested_draws = req.requested_draws,
                .accepted_draws = admission.accepted_draws,
                .refused_draws = 0u,
            });
        }
        if (refused_draws > 0u) {
            if (admission.primary_reason == EffectRefusalReason::None) {
                admission.primary_reason = draw_refusal_reason;
            }
            m_telemetry.refusals.push_back(EffectRefusalRecord{
                .effect_id = req.effect_id,
                .reason = draw_refusal_reason,
                .requested_emitters = req.requested_emitters,
                .accepted_emitters = admission.accepted_emitters,
                .refused_emitters = 0u,
                .requested_particles = req.requested_particles,
                .accepted_particles = admission.accepted_particles,
                .refused_particles = 0u,
                .requested_draws = req.requested_draws,
                .accepted_draws = admission.accepted_draws,
                .refused_draws = refused_draws,
            });
        }
        return admission;
    }

private:
    struct EffectUsage {
        std::uint32_t effect_id = 0;
        std::uint64_t emitters = 0;
        std::uint64_t particles = 0;
        std::uint64_t draws = 0;
    };

    struct RemainingCap {
        std::uint64_t remaining = 0;
        EffectRefusalReason reason = EffectRefusalReason::None;
    };

    [[nodiscard]] static RemainingCap remaining_cap(std::uint64_t frame_used,
                                                    std::uint32_t frame_limit,
                                                    std::uint64_t effect_used,
                                                    std::uint32_t effect_limit,
                                                    EffectRefusalReason frame_reason,
                                                    EffectRefusalReason effect_reason) noexcept {
        const std::uint64_t frame_rem =
            frame_used < frame_limit ? static_cast<std::uint64_t>(frame_limit) - frame_used : 0u;
        const std::uint64_t effect_rem =
            effect_used < effect_limit ? static_cast<std::uint64_t>(effect_limit) - effect_used
                                       : 0u;
        if (frame_rem <= effect_rem) {
            return RemainingCap{.remaining = frame_rem, .reason = frame_reason};
        }
        return RemainingCap{.remaining = effect_rem, .reason = effect_reason};
    }

    EffectUsage& find_or_create_usage(std::uint32_t effect_id) {
        const auto it = std::lower_bound(
            m_effect_usage.begin(),
            m_effect_usage.end(),
            effect_id,
            [](const EffectUsage& entry, std::uint32_t key) { return entry.effect_id < key; });
        if (it != m_effect_usage.end() && it->effect_id == effect_id) {
            return *it;
        }
        return *m_effect_usage.insert(it, EffectUsage{.effect_id = effect_id});
    }

    EffectAdmission refuse_entire_submission(const EffectSubmission& req,
                                             EffectRefusalReason reason) {
        record_invalid_submission(req.effect_id,
                                  req.requested_emitters,
                                  req.requested_particles,
                                  req.requested_draws,
                                  reason);
        return EffectAdmission{
            .accepted = false,
            .accepted_emitters = 0u,
            .accepted_particles = 0u,
            .accepted_draws = 0u,
            .refused_emitters = req.requested_emitters,
            .refused_particles = req.requested_particles,
            .refused_draws = req.requested_draws,
            .primary_reason = reason,
        };
    }

    EffectBudgetLimits m_limits;
    bool m_limits_valid = true;
    std::vector<EffectUsage> m_effect_usage; // sorted by effect_id for deterministic lookups
    EffectQuotaTelemetry m_telemetry;
};

struct EffectFieldSample {
    std::uint32_t effect_id = 0;
    std::uint32_t emitter_id = 0;
    std::array<float, 3> position{0.0f, 0.0f, 0.0f};
    std::array<float, 3> wind_velocity{0.0f, 0.0f, 0.0f};
    float scalar_intensity = 0.0f;
    float base_size = 0.25f;
    float lifetime_frames = 30.0f;
    std::uint16_t atlas_layer = 0;
    std::uint32_t base_particles = 0;
    std::uint32_t draws = 1;

    [[nodiscard]] bool is_valid() const noexcept {
        for (const float component : position) {
            if (!std::isfinite(component)) {
                return false;
            }
        }
        for (const float component : wind_velocity) {
            if (!std::isfinite(component)) {
                return false;
            }
        }
        return std::isfinite(scalar_intensity) && scalar_intensity >= 0.0f &&
               std::isfinite(base_size) && base_size >= 0.0f && std::isfinite(lifetime_frames) &&
               lifetime_frames >= 1.0f;
    }
};

struct EffectFrameOutput {
    std::uint64_t seed = 0;
    std::uint64_t frame_index = 0;
    std::vector<EffectParticleRecord> particles;
    EffectQuotaTelemetry telemetry;

    [[nodiscard]] std::uint64_t buffer_hash() const noexcept {
        if (particles.empty()) {
            return Core::kFnv1a64StandardBasis;
        }
        return Core::Fnv1a64(particles.data(),
                             particles.size() * sizeof(EffectParticleRecord),
                             Core::kFnv1a64StandardBasis);
    }

    [[nodiscard]] bool byte_equal(const EffectFrameOutput& other) const noexcept {
        if (particles.size() != other.particles.size()) {
            return false;
        }
        if (particles.empty()) {
            return true;
        }
        return std::memcmp(particles.data(),
                           other.particles.data(),
                           particles.size() * sizeof(EffectParticleRecord)) == 0;
    }
};

namespace Detail {

[[nodiscard]] inline float normalize_effect_zero(float value) noexcept {
    constexpr std::uint32_t kNegativeZeroBits = 0x80000000u;
    return std::bit_cast<std::uint32_t>(value) == kNegativeZeroBits ? 0.0f : value;
}

[[nodiscard]] inline std::uint64_t effect_splitmix64(std::uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

[[nodiscard]] inline std::uint64_t derive_effect_stream_seed(std::uint64_t seed,
                                                             std::uint64_t frame_index,
                                                             std::uint32_t effect_id,
                                                             std::uint32_t emitter_id) noexcept {
    std::uint64_t state = effect_splitmix64(seed ^ 0xA24BAED4963EE407ull);
    state = effect_splitmix64(state ^ (frame_index + 0x9E3779B97F4A7C15ull));
    state =
        effect_splitmix64(state ^ (static_cast<std::uint64_t>(effect_id) * 0xD1B54A32D192ED03ull));
    state =
        effect_splitmix64(state ^ (static_cast<std::uint64_t>(emitter_id) * 0x94D049BB133111EBull));
    return state != 0u ? state : 0x1234567890ABCDEFull;
}

[[nodiscard]] inline std::uint64_t effect_xorshift64(std::uint64_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

[[nodiscard]] inline float effect_rng_unit(std::uint64_t& state) noexcept {
    return static_cast<float>(effect_xorshift64(state) >> 40) / 16777216.0f;
}

[[nodiscard]] inline float effect_rng_signed(std::uint64_t& state) noexcept {
    return effect_rng_unit(state) * 2.0f - 1.0f;
}

[[nodiscard]] inline std::uint8_t effect_to_unorm8(float value) noexcept {
    const float clamped = std::clamp(value, 0.0f, 1.0f);
    return static_cast<std::uint8_t>(std::lround(clamped * 255.0f));
}

[[nodiscard]] inline std::int8_t effect_to_snorm8(float value) noexcept {
    const float clamped = std::clamp(value, -1.0f, 1.0f);
    return static_cast<std::int8_t>(std::lround(clamped * 127.0f));
}

[[nodiscard]] inline std::uint32_t
compute_requested_particles(const EffectFieldSample& sample) noexcept {
    const double scaled = static_cast<double>(sample.base_particles) +
                          static_cast<double>(sample.scalar_intensity) * 4.0;
    if (scaled <= 0.0) {
        return 0u;
    }
    const double clamped =
        (std::min)(scaled, static_cast<double>(std::numeric_limits<std::uint32_t>::max()));
    return static_cast<std::uint32_t>(std::llround(clamped));
}

[[nodiscard]] inline EffectParticleRecord build_particle_record(const EffectFieldSample& sample,
                                                                std::uint64_t frame_index,
                                                                std::uint32_t particle_index,
                                                                std::uint64_t& rng) noexcept {
    const float clamped_lifetime = std::clamp(sample.lifetime_frames, 1.0f, 1000000.0f);
    const auto lifetime_mod =
        (std::max)(std::uint64_t{1}, static_cast<std::uint64_t>(std::llround(clamped_lifetime)));
    const std::uint64_t frame_step = frame_index % lifetime_mod;
    const std::uint64_t particle_step = static_cast<std::uint64_t>(particle_index) % lifetime_mod;
    const std::uint64_t wrapped_step = (frame_step + particle_step) % lifetime_mod;
    const float phase = static_cast<float>(wrapped_step) / clamped_lifetime;
    const float wind_factor = phase * 0.5f;
    const float jitter_x = effect_rng_signed(rng) * 0.5f;
    const float jitter_y = effect_rng_signed(rng) * 0.5f;
    const float jitter_z = effect_rng_signed(rng) * 0.5f;

    const float px = sample.position[0] + sample.wind_velocity[0] * wind_factor + jitter_x;
    const float py = sample.position[1] + sample.wind_velocity[1] * wind_factor + jitter_y;
    const float pz = sample.position[2] + sample.wind_velocity[2] * wind_factor + jitter_z;
    const float size = sample.base_size * (0.5f + 0.5f * effect_rng_unit(rng));

    const float intensity_norm = std::clamp(sample.scalar_intensity, 0.0f, 1.0f);
    const float wind_l1 = std::fabs(sample.wind_velocity[0]) + std::fabs(sample.wind_velocity[2]);
    const float streak_norm = std::clamp(wind_l1 * 0.05f, 0.0f, 1.0f);

    EffectParticleRecord record{};
    record.pos[0] = normalize_effect_zero(px);
    record.pos[1] = normalize_effect_zero(py);
    record.pos[2] = normalize_effect_zero(pz);
    record.size = normalize_effect_zero(size);
    record.color[0] = effect_to_unorm8(0.35f + 0.65f * intensity_norm);
    record.color[1] = effect_to_unorm8(0.45f + 0.55f * (1.0f - phase));
    record.color[2] = effect_to_unorm8(0.25f + 0.75f * effect_rng_unit(rng));
    record.color[3] = effect_to_unorm8(1.0f - phase * 0.5f);
    record.atlas_layer = sample.atlas_layer;
    record.rotation = effect_to_snorm8(phase * 2.0f - 1.0f);
    record.streak = effect_to_unorm8(streak_norm);
    return record;
}

} // namespace Detail

// Pure, stateless, seeded generator that maps const field samples and a
// counter-based EffectBudgetLimits policy to byte-identical particle outputs.
class DeterministicEffectGenerator {
public:
    [[nodiscard]] static EffectFrameOutput
    generate_frame(std::uint64_t seed,
                   std::uint64_t frame_index,
                   std::span<const EffectFieldSample> field_samples,
                   const EffectBudgetLimits& limits = {}) {
        EffectFrameOutput output;
        output.seed = seed;
        output.frame_index = frame_index;

        EffectBudget budget(limits);
        std::vector<std::size_t> order(field_samples.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            const auto& lhs = field_samples[a];
            const auto& rhs = field_samples[b];
            if (lhs.effect_id != rhs.effect_id) {
                return lhs.effect_id < rhs.effect_id;
            }
            if (lhs.emitter_id != rhs.emitter_id) {
                return lhs.emitter_id < rhs.emitter_id;
            }
            return a < b;
        });

        for (const std::size_t index : order) {
            const EffectFieldSample& sample = field_samples[index];
            if (!limits.valid()) {
                budget.record_invalid_submission(sample.effect_id,
                                                 1u,
                                                 sample.base_particles,
                                                 sample.draws,
                                                 EffectRefusalReason::InvalidLimits);
                continue;
            }
            if (!sample.is_valid()) {
                budget.record_invalid_submission(sample.effect_id,
                                                 1u,
                                                 sample.base_particles,
                                                 sample.draws,
                                                 EffectRefusalReason::InvalidFieldSample);
                continue;
            }

            const std::uint32_t requested_particles = Detail::compute_requested_particles(sample);
            if (requested_particles == 0u) {
                continue;
            }

            const EffectAdmission admission = budget.submit(EffectSubmission{
                .effect_id = sample.effect_id,
                .requested_emitters = 1u,
                .requested_particles = requested_particles,
                .requested_draws = sample.draws,
            });
            if (!admission.accepted || admission.accepted_particles == 0u) {
                continue;
            }

            std::uint64_t rng = Detail::derive_effect_stream_seed(
                seed, frame_index, sample.effect_id, sample.emitter_id);
            const std::size_t base_offset = output.particles.size();
            output.particles.resize(base_offset + admission.accepted_particles);
            for (std::uint32_t p = 0u; p < admission.accepted_particles; ++p) {
                output.particles[base_offset + p] =
                    Detail::build_particle_record(sample, frame_index, p, rng);
            }
        }

        output.telemetry = budget.telemetry();
        return output;
    }
};

} // namespace Luminumbra::Rendering
