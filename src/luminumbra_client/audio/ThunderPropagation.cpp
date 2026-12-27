#include "ThunderPropagation.h"

#include "IAudioManager.h"
#include "luminumbra_common/systems/AmbientContinuation.h"
#include "luminumbra_common/systems/PhysicsSystem.h"

#include <algorithm>
#include <cmath>
#include <glm/geometric.hpp>
#include <limits>

namespace Luminumbra::Client::Audio {
namespace {

constexpr float kSurfaceOffset = 0.05f;

std::string SurfaceId(MaterialType material) {
    switch (material) {
        case MaterialType::Soil:
        case MaterialType::Sand:
            return "soil";
        case MaterialType::Grass:
            return "foliage";
        case MaterialType::LuminCrystal:
            return "glass";
        case MaterialType::Water:
            return "water";
        default:
            return "stone";
    }
}

const AcousticMaterial& ResolveSurface(const AcousticMaterialTable& materials,
                                       const ThunderHit& hit) {
    if (hit.dynamic_body) {
        DynamicBodyAcousticDefinition definition;
        if (!hit.material_id.empty()) {
            definition.material_id = hit.material_id;
        }
        return *materials.ClassifyDynamicBody(definition).material;
    }
    if (const auto* material = materials.Find(hit.material_id)) {
        return *material;
    }
    return materials.Require("stone");
}

// Keep the low rumble. High-frequency energy rolls off continuously over hundreds of metres.
float Cutoff(float distance, float high_energy) {
    return 250.0f + 19750.0f * std::sqrt(high_energy) / (1.0f + distance / 450.0f);
}

float WeightedEnergy(const AcousticBands& bands) {
    return 0.6f * bands.low + 0.3f * bands.mid + 0.1f * bands.high;
}

} // namespace

ThunderRaycast MakeThunderRaycast(const Systems::PhysicsSystem* physics) {
    if (!physics) {
        return {};
    }
    return [physics](const glm::vec3& from, const glm::vec3& to) -> std::optional<ThunderHit> {
        const auto hit = physics->audio_raycast(from, to);
        if (!hit.hit) {
            return std::nullopt;
        }
        // Physics exposes no authored id for moving bodies. Leave it absent so the shared
        // classifier chooses its dynamic default even when the legacy scalar is stone.
        return ThunderHit{hit.hit_point,
                          hit.surface_normal,
                          hit.dynamic_body ? std::string{} : SurfaceId(hit.acoustic_surface),
                          hit.dynamic_body};
    };
}

ThunderCue ComputeThunderCue(const glm::vec3& strike_position,
                             const glm::vec3& listener,
                             const AcousticMaterialTable& materials,
                             const ThunderRaycast& raycast,
                             float speed_of_sound) {
    ThunderCue cue;
    cue.distance = glm::distance(listener, strike_position);
    if (!std::isfinite(cue.distance)) {
        cue.distance = 0.0f;
        cue.volume_multiplier = 0.0f;
        return cue;
    }
    const float speed = std::isfinite(speed_of_sound) && speed_of_sound > 1.0f
                            ? speed_of_sound
                            : kThunderSpeedOfSound;
    cue.delay_seconds = cue.distance / speed;
    cue.volume_multiplier = ThunderCueGain(1.0f, cue.distance);
    cue.low_pass_hz = Cutoff(cue.distance, 1.0f);
    // Only the diffuse tail receives this extra delay, asymptotically approaching 80 ms.
    cue.pre_delay_seconds = 0.08f * (cue.distance / (cue.distance + 600.0f));
    if (!raycast || materials.Empty() || cue.distance <= kSurfaceOffset) {
        return cue;
    }

    // All rays, including the visibility leg of each bounce, spend from the same budget.
    const auto cast = [&](const glm::vec3& from, const glm::vec3& to) -> std::optional<ThunderHit> {
        if (cue.rays_used >= kThunderRayBudget) {
            return std::nullopt;
        }
        ++cue.rays_used;
        return raycast(from, to);
    };

    // Sample partial coverage across the listener. Stop short of the grounded strike itself.
    const glm::vec3 direction = (strike_position - listener) / cue.distance;
    const glm::vec3 axis = std::abs(direction.y) < 0.9f ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0);
    const glm::vec3 side = glm::normalize(glm::cross(direction, axis)) * 0.35f;
    const glm::vec3 end = strike_position - direction * kSurfaceOffset;
    const std::array origins{listener, listener - side, listener + side};
    float energy = 0.0f;
    float high_energy = 0.0f;
    for (const auto& origin : origins) {
        const auto hit = cast(origin, end);
        if (!hit) {
            energy += 1.0f;
            high_energy += 1.0f;
            continue;
        }
        const auto& material = ResolveSurface(materials, *hit);
        const auto& t = material.transmission;
        const auto& a = material.absorption;
        const AcousticBands transmitted{
            t.low * (1.0f - a.low), t.mid * (1.0f - a.mid), t.high * (1.0f - a.high)};
        energy += WeightedEnergy(transmitted);
        high_energy += transmitted.high;
    }
    const float samples = static_cast<float>(origins.size());
    cue.occlusion = 1.0f - energy / samples;
    cue.volume_multiplier *= std::sqrt(energy / samples);
    cue.low_pass_hz = Cutoff(cue.distance, high_energy / samples);

    // Fixed listener probes find diffuse single-bounce paths in stable order. A surface must
    // face the source and have an unobstructed return leg. Never infer visibility on exhaustion.
    const std::array probes{glm::vec3(0, -1, 0),
                            glm::vec3(0, 1, 0),
                            glm::vec3(0, 0, -1),
                            glm::vec3(0, 0, 1),
                            glm::vec3(-1, 0, 0),
                            glm::vec3(1, 0, 0)};
    for (const auto& probe : probes) {
        if (cue.reflection_count == cue.reflections.size() || cue.rays_used >= kThunderRayBudget) {
            break;
        }
        const auto hit = cast(listener, listener + probe * 60.0f);
        if (!hit.has_value() || cue.rays_used >= kThunderRayBudget) {
            continue;
        }
        if (glm::dot(hit->normal, strike_position - hit->point) <= 0.0f ||
            glm::dot(hit->normal, listener - hit->point) <= 0.0f) {
            continue;
        }
        const float distance =
            glm::distance(listener, hit->point) + glm::distance(hit->point, strike_position);
        if (!std::isfinite(distance) || distance <= cue.distance ||
            cast(hit->point + hit->normal * kSurfaceOffset, end)) {
            continue;
        }
        const auto& surface = ResolveSurface(materials, *hit);
        const auto reflect = [](float absorption, float transmission) {
            return std::max(0.0f, 1.0f - absorption - transmission);
        };
        const auto& a = surface.absorption;
        const auto& t = surface.transmission;
        const AcousticBands reflected{
            reflect(a.low, t.low), reflect(a.mid, t.mid), reflect(a.high, t.high)};
        const float gain =
            0.2f * ThunderCueGain(1.0f, distance) * std::sqrt(WeightedEnergy(reflected));
        if (gain > 0.0f) {
            cue.reflections[cue.reflection_count++] = {distance,
                                                       distance / speed + cue.pre_delay_seconds,
                                                       gain,
                                                       Cutoff(distance, reflected.high)};
        }
    }
    return cue;
}

ThunderCue ComputeStrikeThunder(const Systems::StrikeEvent& strike,
                                float ground_y,
                                const glm::vec3& listener,
                                const AcousticMaterialTable& materials,
                                const ThunderRaycast& raycast) {
    auto cue =
        ComputeThunderCue({strike.world_x, ground_y, strike.world_z}, listener, materials, raycast);
    const float strength = ThunderCueGain(strike.magnitude, 0.0f);
    cue.strength = strength;
    cue.volume_multiplier *= strength;
    for (auto& reflection : cue.reflections) {
        reflection.volume_multiplier *= strength;
    }
    return cue;
}

ThunderArrivals ArrivalsOf(const ThunderCue& cue) {
    ThunderArrivals out;
    const float open_air = ThunderCueGain(1.0f, cue.distance) * cue.strength;
    const auto add = [&](float delay, float volume, float cutoff, bool reflection) {
        if (!(volume > 0.0f) || !(open_air > 0.0f) || out.count == out.items.size())
            return;
        out.items[out.count++] = {delay, volume, volume / open_air, cutoff, reflection};
    };
    add(cue.delay_seconds, cue.volume_multiplier, cue.low_pass_hz, false);
    for (std::size_t i = 0; i < cue.reflection_count && i < cue.reflections.size(); ++i) {
        const auto& echo = cue.reflections[i];
        add(echo.delay_seconds, echo.volume_multiplier, echo.low_pass_hz, true);
    }
    return out;
}

std::uint64_t
ThunderDelayFrames(float delay_seconds, double elapsed_seconds, std::uint32_t sample_rate) {
    const double remaining = static_cast<double>(delay_seconds) - std::max(0.0, elapsed_seconds);
    const double frames = std::round(remaining * sample_rate);
    if (!(frames > 0.0) ||
        frames >= static_cast<double>(std::numeric_limits<std::uint64_t>::max())) {
        return 0;
    }
    return static_cast<std::uint64_t>(frames);
}

} // namespace Luminumbra::Client::Audio
