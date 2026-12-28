#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Luminumbra::Rendering {

enum class LightAndEffectKind : std::uint8_t {
    Point,
    Spot,
    Area,
    VolumetricFog,
    Decal,
    Particle,
    ScreenEffect,
    Count
};

enum class RejectionReason : std::uint8_t {
    None,
    UnsupportedKind,
    Disallowed,
    InvalidRadius,
    InvalidIntensity,
    InvalidGeometry,
    InvalidColor,
    UnsupportedShadow,
    FrameCount,
    FrameRadius,
    FrameShadows,
    FrameMemory,
    ModCount,
    ModRadius,
    ModShadows,
    ModMemory,
    Count
};

struct LightAndEffectRequest {
    LightAndEffectKind kind = LightAndEffectKind::Point;
    std::uint32_t source_id = 0;
    std::uint32_t asset_id = 0;
    std::array<float, 3> position{};
    std::array<float, 3> direction{0.0f, -1.0f, 0.0f};
    std::array<float, 3> color{1.0f, 1.0f, 1.0f};
    float radius_m = 1.0f;
    float intensity = 1.0f;
    float spot_half_angle_degrees = 45.0f;
    float area_radius_m = 0.5f;
    bool casts_shadow = false;

    bool operator==(const LightAndEffectRequest&) const = default;
};

struct AcceptedLightAndEffect {
    std::uint32_t mod_id = 0;
    LightAndEffectRequest request{};
    std::size_t charged_bytes = 0;

    bool operator==(const AcceptedLightAndEffect&) const = default;
};

// Inclusive totals across all kinds. Radius is the sum of influence radii in metres.
struct SubmissionBudget {
    std::size_t count = 256;
    double radius_m = 2048.0;
    std::size_t shadow_casters = 8;
    std::size_t bytes = 65536;
};

struct LightAndEffectLimits {
    static constexpr auto kKinds = static_cast<std::size_t>(LightAndEffectKind::Count);
    SubmissionBudget frame{};
    SubmissionBudget per_mod{32, 256.0, 2, 8192};
    std::array<bool, kKinds> disabled{};
    // Host-reserved downstream cost in addition to the queue record itself.
    std::array<std::size_t, kKinds> extra_bytes{};
    // Shadow casters of the host itself, which submits as mod zero. They use none of the
    // budgets above. At zero the host's casters count like those of any mod.
    std::size_t host_shadow_casters = 0;
};

// Single producer thread. Give the script adapter only its bound callback.
// Host owns the queue and keeps it alive at a stable address for the adapter.
class LightAndEffectSubmissionQueue {
public:
    static constexpr std::size_t kCapacity = 512;

    explicit LightAndEffectSubmissionQueue(const LightAndEffectLimits& limits = {})
        : m_limits(limits) {}

    [[nodiscard]] auto for_mod(std::uint32_t mod_id) & noexcept {
        return [this, mod_id](const LightAndEffectRequest& request) noexcept {
            return submit(mod_id, request);
        };
    }

    [[nodiscard]] std::span<const AcceptedLightAndEffect> accepted() const noexcept {
        return {m_entries.data(), m_frame.count};
    }

    [[nodiscard]] std::uint64_t rejected() const noexcept {
        return m_rejected;
    }

    [[nodiscard]] std::uint64_t rejections(RejectionReason reason) const noexcept {
        const auto index = static_cast<std::size_t>(reason);
        return index < m_counts.size() ? m_counts.at(index) : 0;
    }

    void reset_frame() noexcept {
        m_frame = {};
        m_host_shadow_casters = 0;
        m_rejected = 0;
        m_counts.fill(0);
    }

private:
    using Reason = RejectionReason;
    using Kind = LightAndEffectKind;

    struct Usage {
        std::size_t count = 0;
        double radius_m = 0.0;
        std::size_t shadow_casters = 0;
        std::size_t bytes = 0;

        void add(const AcceptedLightAndEffect& entry) noexcept {
            ++count;
            radius_m += entry.request.radius_m;
            if (entry.request.casts_shadow) {
                ++shadow_casters;
            }
            bytes += entry.charged_bytes;
        }
    };

    [[nodiscard]] Reason validate(const LightAndEffectRequest& request) const noexcept {
        const auto kind = static_cast<std::size_t>(request.kind);
        if (kind >= LightAndEffectLimits::kKinds) {
            return Reason::UnsupportedKind;
        }
        if (m_limits.disabled.at(kind)) {
            return Reason::Disallowed;
        }
        if (!std::isfinite(request.radius_m) || request.radius_m <= 0.0f) {
            return Reason::InvalidRadius;
        }
        if (!std::isfinite(request.intensity) || request.intensity < 0.0f) {
            return Reason::InvalidIntensity;
        }
        if (!std::ranges::all_of(request.color,
                                 [](float c) { return std::isfinite(c) && c >= 0.0f; })) {
            return Reason::InvalidColor;
        }
        const auto finite = [](float value) {
            return std::isfinite(value);
        };
        if (!std::ranges::all_of(request.position, finite) ||
            !std::ranges::all_of(request.direction, finite) ||
            !finite(request.spot_half_angle_degrees) || !finite(request.area_radius_m)) {
            return Reason::InvalidGeometry;
        }
        if ((request.kind == Kind::Spot || request.kind == Kind::Area) &&
            request.direction == std::array<float, 3>{}) {
            return Reason::InvalidGeometry;
        }
        if (request.kind == Kind::Spot &&
            (request.spot_half_angle_degrees <= 0.0f || request.spot_half_angle_degrees > 90.0f)) {
            return Reason::InvalidGeometry;
        }
        if (request.kind == Kind::Area &&
            (request.area_radius_m <= 0.0f || request.area_radius_m > request.radius_m)) {
            return Reason::InvalidGeometry;
        }
        if (request.casts_shadow && request.kind != Kind::Point && request.kind != Kind::Spot &&
            request.kind != Kind::Area) {
            return Reason::UnsupportedShadow;
        }
        return Reason::None;
    }

    [[nodiscard]] static Reason check_budget(const SubmissionBudget& limit,
                                             const Usage& used,
                                             const LightAndEffectRequest& request,
                                             std::size_t extra,
                                             bool frame) noexcept {
        if (used.count >= limit.count || used.count >= kCapacity) {
            return frame ? Reason::FrameCount : Reason::ModCount;
        }
        if (!std::isfinite(limit.radius_m) || request.radius_m > limit.radius_m - used.radius_m) {
            return frame ? Reason::FrameRadius : Reason::ModRadius;
        }
        if (request.casts_shadow && used.shadow_casters >= limit.shadow_casters) {
            return frame ? Reason::FrameShadows : Reason::ModShadows;
        }
        const auto remaining = limit.bytes - used.bytes;
        if (remaining < sizeof(AcceptedLightAndEffect) ||
            extra > remaining - sizeof(AcceptedLightAndEffect)) {
            return frame ? Reason::FrameMemory : Reason::ModMemory;
        }
        return Reason::None;
    }

    Reason reject(Reason reason) noexcept {
        ++m_rejected;
        ++m_counts.at(static_cast<std::size_t>(reason));
        return reason;
    }

    Reason submit(std::uint32_t mod_id, const LightAndEffectRequest& request) noexcept {
        if (const auto reason = validate(request); reason != Reason::None) {
            return reject(reason);
        }
        const bool host_caster =
            mod_id == 0 && request.casts_shadow && m_limits.host_shadow_casters > 0;
        if (host_caster && m_host_shadow_casters >= m_limits.host_shadow_casters) {
            return reject(Reason::FrameShadows);
        }
        auto charged = request;
        charged.casts_shadow = request.casts_shadow && !host_caster;
        const auto extra = m_limits.extra_bytes.at(static_cast<std::size_t>(request.kind));
        if (const auto reason = check_budget(m_limits.frame, m_frame, charged, extra, true);
            reason != Reason::None) {
            return reject(reason);
        }
        // A bounded scan keeps arbitrary mod IDs and refusals from allocating bookkeeping.
        Usage mod;
        for (const auto& entry : accepted()) {
            if (entry.mod_id == mod_id) {
                mod.add(entry);
            }
        }
        if (const auto reason = check_budget(m_limits.per_mod, mod, charged, extra, false);
            reason != Reason::None) {
            return reject(reason);
        }
        auto& entry = m_entries.at(m_frame.count);
        entry = {mod_id, charged, sizeof(AcceptedLightAndEffect) + extra};
        m_frame.add(entry);
        if (host_caster) {
            entry.request.casts_shadow = true;
            ++m_host_shadow_casters;
        }
        return Reason::None;
    }

    LightAndEffectLimits m_limits;
    std::array<AcceptedLightAndEffect, kCapacity> m_entries{};
    Usage m_frame{};
    std::size_t m_host_shadow_casters = 0;
    std::uint64_t m_rejected = 0;
    std::array<std::uint64_t, static_cast<std::size_t>(Reason::Count)> m_counts{};
};

} // namespace Luminumbra::Rendering
