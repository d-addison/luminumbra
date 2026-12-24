#include "LookFollower.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace Luminumbra::Rendering {
namespace {

// Below one display step for every field, so an eased look settles exactly.
constexpr double kSettled = 1.0e-4;

double Mix(double from, double to, double weight) {
    return std::abs(to - from) <= kSettled ? to : std::lerp(from, to, weight);
}

LookRgb Mix(const LookRgb& from, const LookRgb& to, double weight) {
    return {Mix(from[0], to[0], weight), Mix(from[1], to[1], weight), Mix(from[2], to[2], weight)};
}

} // namespace

LookParameters MixLook(const LookParameters& from, const LookParameters& to, double weight) {
    // The binding names every member, so a new one cannot be left out.
    const auto& [curve, contrast, exposure, tint, low, high, ambient, fill, steps, bands] = from;
    return {.tone_curve = Mix(curve, to.tone_curve, weight),
            .contrast = Mix(contrast, to.contrast, weight),
            .exposure_bias_ev = Mix(exposure, to.exposure_bias_ev, weight),
            .shadow_tint = Mix(tint, to.shadow_tint, weight),
            .color_ramp_low = Mix(low, to.color_ramp_low, weight),
            .color_ramp_high = Mix(high, to.color_ramp_high, weight),
            .ambient_tint = Mix(ambient, to.ambient_tint, weight),
            .ambient_intensity = Mix(fill, to.ambient_intensity, weight),
            .quantization = Mix(steps, to.quantization, weight),
            .banding = Mix(bands, to.banding, weight)};
}

void LookFollower::set_model(LookModel model) {
    if (model == m_model)
        return;
    m_model = std::move(model);
    restart();
}

void LookFollower::pin(std::string biome, std::string scene) {
    m_pinned_biome = std::move(biome);
    m_pinned_scene = std::move(scene);
    restart();
}

const LookParameters& LookFollower::update(const LookPlace& place, double seconds) {
    const std::string_view scene = m_pinned_scene.empty() ? place.scene : m_pinned_scene;
    auto target = m_model.Resolve(m_pinned_biome.empty() ? place.biome : m_pinned_biome, scene);
    if (m_pinned_biome.empty() && place.neighbor_weight > 0.0f)
        target = MixLook(target,
                         m_model.Resolve(place.neighbor, scene),
                         std::min(1.0, static_cast<double>(place.neighbor_weight)));
    const bool jumped = std::hypot(static_cast<double>(place.x) - m_x,
                                   static_cast<double>(place.z) - m_z) > kJumpMetres;
    m_x = place.x;
    m_z = place.z;
    if (!m_current || jumped)
        m_current = target;
    else if (seconds > 0.0)
        m_current = MixLook(*m_current, target, 1.0 - std::exp(-seconds / kEaseSeconds));
    return *m_current;
}

} // namespace Luminumbra::Rendering
