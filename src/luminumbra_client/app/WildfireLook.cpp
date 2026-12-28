#include "app/WildfireLook.h"

#include "app/ComponentPresentation.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "rendering/EffectAnchors.h"

#include <algorithm>

namespace Luminumbra::Client::App {
namespace {

constexpr float kGrowTicks = 30.0f;
constexpr float kFullWindMps = 12.0f;
constexpr float kFlameHeightM = 0.3f;
constexpr float kLightHeightM = 0.9f;
constexpr float kLightIntensity = 3.0f; // needs judging in the game

// Places of a plant's fire, apart from the hearths and the landmarks.
std::uint64_t EffectParent(std::uint64_t id) {
    return (std::uint64_t{1} << 62) ^ id;
}

std::uint32_t Fold(std::uint64_t id) {
    return static_cast<std::uint32_t>(id ^ (id >> 32));
}

} // namespace

FireLook LookOf(const world::WildFire& fire, float raining) {
    const float heat = std::min(static_cast<float>(fire.heat_milli) * 0.001f, 1.0f);
    const float rain = std::clamp(raining, 0.0f, 1.0f);
    FireLook look;
    look.flame = heat * (1.0f - 0.45f * rain);
    look.sparks = 0.6f * heat;
    look.smoke = 0.35f + 0.65f * rain;
    look.steam = 0.7f * rain;
    look.light = look.flame;
    look.warmth = 1.0f;
    return look;
}

void WildfireLooks::Update(const entt::registry& world,
                           std::uint64_t tick,
                           const glm::vec3& camera,
                           float wind_mps,
                           float raining,
                           bool steady) {
    world::CollectWildFires(world, m_fires);
    m_shown.clear();
    // Another world, or the same one restored: its fires were already burning.
    const bool restarted = tick < m_tick || m_tick == 0;
    m_tick = tick;
    std::map<std::uint64_t, std::uint64_t> since;
    for (const auto& fire : m_fires) {
        const auto known = m_since.find(fire.id);
        const std::uint64_t first = restarted ? 0 : known != m_since.end() ? known->second : tick;
        since.emplace(fire.id, first);
        if (glm::distance(fire.position, camera) > Rendering::EffectAnchorSet::kReachM)
            continue;
        m_shown.push_back(
            {.id = fire.id,
             .position = fire.position,
             .look = LookOf(fire, raining),
             .level = FireFlicker(Fold(fire.id), tick, wind_mps / kFullWindMps, steady),
             .grown = std::min(static_cast<float>(tick - first) / kGrowTicks, 1.0f)});
    }
    m_since = std::move(since);
    std::ranges::stable_sort(
        m_shown, {}, [&](const Shown& shown) { return glm::distance(shown.position, camera); });
    m_shown.resize(std::min(m_shown.size(), kMaxFires));
}

void WildfireLooks::Update(const entt::registry& world,
                           std::uint64_t tick,
                           const glm::vec3& camera,
                           const Systems::WeatherSystem* weather,
                           bool steady) {
    const auto sample = weather ? weather->SampleAt(camera) : Systems::WeatherSample{};
    Update(world, tick, camera, glm::length(sample.wind), sample.precip_intensity, steady);
}

void WildfireLooks::OfferEffects(Rendering::EffectAnchorSet& anchors) const {
    for (const auto& shown : m_shown) {
        std::uint32_t index = 0;
        const auto offer = [&](const char* emitter, float strength) {
            Rendering::EffectAnchor anchor;
            anchor.source = Rendering::EffectSource::Landmark;
            anchor.parent = EffectParent(shown.id);
            anchor.index = index++;
            anchor.emitter = emitter;
            anchor.position = shown.position + glm::vec3(0.0f, kFlameHeightM, 0.0f);
            anchor.strength = strength * shown.grown;
            if (anchor.strength > 0.0f)
                anchors.offer(anchor);
        };
        offer("fire_flame.json", shown.look.flame);
        offer("fire_sparks.json", shown.look.sparks);
        offer("fire_smoke.json", shown.look.smoke);
        offer("fire_steam.json", shown.look.steam);
    }
}

void WildfireLooks::OfferLights(std::vector<Rendering::LightAndEffectRequest>& lights) const {
    for (std::size_t i = 0; i < std::min(m_shown.size(), kMaxLights); ++i) {
        const auto& shown = m_shown[i];
        Rendering::LightAndEffectRequest light;
        light.source_id = Fold(shown.id);
        light.position = {shown.position.x, shown.position.y + kLightHeightM, shown.position.z};
        light.color = {1.0f, 0.56f, 0.24f};
        light.radius_m = FireLightRadius(shown.look);
        light.intensity = kLightIntensity * shown.look.light * shown.level * shown.grown;
        if (light.intensity > 0.0f)
            lights.push_back(light);
    }
}

ComponentPresentation WildfireLooks::Presentation() const {
    return {.component = std::string(world::LivingDanger::kComponent),
            .state = this,
            .lights = &Lights};
}

void WildfireLooks::Lights(const void* state,
                           const entt::registry&,
                           std::vector<Rendering::LightAndEffectRequest>& lights) {
    static_cast<const WildfireLooks*>(state)->OfferLights(lights);
}

} // namespace Luminumbra::Client::App
