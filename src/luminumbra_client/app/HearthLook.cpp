#include "app/HearthLook.h"

#include "app/ComponentPresentation.h"
#include "rendering/EffectAnchors.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace Luminumbra::Client::App {
namespace {

using Components::FuelBedState;

constexpr double kTicksPerSecond = 30.0;
constexpr float kLightHeightM = 0.7f;   // above the hearth, clear of its own stones
constexpr float kLightIntensity = 4.0f; // full fire; needs judging in the game

float Unit(std::uint32_t milli) {
    return std::min(static_cast<float>(milli) * 0.001f, 1.0f);
}

// Moves toward the target by the share of an exponential approach.
void Ease(float& value, float target, float seconds, float rise_s, float fall_s) {
    value += (target - value) * (1.0f - std::exp(-seconds / (target > value ? rise_s : fall_s)));
    if (std::abs(target - value) < 0.002f)
        value = target;
}

// Uniform in [0, 1), from the hearth and the number of the dip.
float DipDepth(std::uint32_t id, std::uint64_t index) {
    std::uint64_t x = index * 0x9E3779B97F4A7C15ull + id;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return static_cast<float>((x ^ (x >> 31)) >> 40) / static_cast<float>(1u << 24);
}

// A sine at a tick. The remainder keeps it exact after days of play.
double Wave(std::uint64_t tick, double hertz, double phase) {
    const double seconds = static_cast<double>(tick) / kTicksPerSecond;
    return std::sin(2.0 * std::numbers::pi * std::fmod(seconds * hertz + phase, 1.0));
}

} // namespace

FireLook LookOf(const luminumbra::sim::FuelBedReadings& bed,
                const luminumbra::sim::FuelBedEnvironment& weather) {
    FireLook look;
    const float rain = Unit(weather.rain_milli) * Unit(weather.sky_open_milli);
    const float heat = Unit(bed.heat_milli);
    if (bed.state == FuelBedState::Burning) {
        look.flame = heat * (1.0f - 0.45f * rain);
        look.sparks = 0.3f + 0.7f * heat;
        look.smoke = 0.35f + 0.65f * rain;
        look.steam = 0.7f * rain;
        look.light = look.flame;
        look.warmth = 1.0f;
    } else if (bed.state == FuelBedState::Embers) {
        const float embers = Unit(bed.ember_milli);
        look.sparks = 0.15f * embers;
        look.smoke = 0.3f * embers;
        look.steam = 0.5f * rain * embers;
        look.light = 0.2f * embers;
    }
    return look;
}

float FireLightRadius(const FireLook& look) {
    return 1.5f + look.warmth * (2.0f + 3.5f * std::clamp(look.light, 0.0f, 1.0f));
}

float FireFlicker(std::uint32_t id, std::uint64_t tick, float wind, bool steady) {
    // Two slow waves whose periods share no short multiple.
    const double offset = 0.37 * id;
    const auto swell =
        static_cast<float>(0.25 * (2.0 + Wave(tick, 0.113, offset) +
                                   Wave(tick, 0.113 * std::numbers::phi, 2.0 * offset)));
    if (steady)
        return 1.0f - 0.05f * swell;
    constexpr std::uint64_t kDipTicks = 17; // a little over half a second
    const auto within = static_cast<float>(tick % kDipTicks) / static_cast<float>(kDipTicks);
    const float bump = std::sin(std::numbers::pi_v<float> * within);
    const float depth =
        DipDepth(id, tick / kDipTicks) * (0.06f + 0.12f * std::clamp(wind, 0.0f, 1.0f));
    return 1.0f - 0.1f * swell - depth * bump * bump;
}

glm::vec3 FireSway(std::uint32_t id, std::uint64_t tick, bool steady) {
    if (steady)
        return glm::vec3(0.0f);
    // The three together stay under 4 cm. No two periods share a short multiple.
    const double offset = 0.61 * id;
    return {static_cast<float>(0.027 * Wave(tick, 0.127, offset)),
            static_cast<float>(0.010 * Wave(tick, 0.127 / std::numbers::phi, 3.0 * offset)),
            static_cast<float>(0.027 * Wave(tick, 0.127 * std::numbers::sqrt2, 2.0 * offset))};
}

void HearthLooks::Update(std::span<const world::Hearth> hearths,
                         std::uint64_t tick,
                         const glm::vec3& camera,
                         bool steady) {
    std::erase_if(m_shown, [&](const auto& entry) {
        return std::ranges::find(hearths, entry.first, &world::Hearth::id) == hearths.end();
    });
    const auto& rules = world::Hearths::Rules();
    const float full_wind = static_cast<float>(rules.Tuning().wind_full_cm_s);
    for (const auto& hearth : hearths) {
        const auto bed = rules.Read(hearth.bed);
        const FireLook target = LookOf(bed, hearth.weather);
        const glm::vec3 position = hearth.Position();
        const auto [entry, fresh] = m_shown.try_emplace(hearth.id);
        Shown& shown = entry->second;
        const bool burning = bed.state == FuelBedState::Burning;
        // Another hearth, another world or a long gap: show the state as it is.
        constexpr std::uint64_t kLongestFadeTicks = 300;
        if (fresh || shown.position != position || tick < shown.tick ||
            tick - shown.tick > kLongestFadeTicks) {
            shown.look = target;
        } else if (tick > shown.tick) {
            const auto seconds =
                static_cast<float>(static_cast<double>(tick - shown.tick) / kTicksPerSecond);
            // Water on the hot bed: one last cloud that thins out.
            if (shown.burning && bed.state == FuelBedState::Wet)
                shown.look.steam = 1.0f;
            Ease(shown.look.flame, target.flame, seconds, 1.2f, 0.4f);
            Ease(shown.look.sparks, target.sparks, seconds, 1.2f, 0.8f);
            Ease(shown.look.smoke, target.smoke, seconds, 1.5f, 3.0f);
            Ease(shown.look.steam, target.steam, seconds, 1.0f, 3.0f);
            Ease(shown.look.light, target.light, seconds, 1.2f, 0.5f);
            Ease(shown.look.warmth, target.warmth, seconds, 0.6f, 0.6f);
        }
        shown.position = position;
        shown.tick = tick;
        shown.burning = burning;
        shown.distance = glm::distance(position, camera);
        const float wind = static_cast<float>(hearth.weather.wind_cm_s) / full_wind;
        shown.level = FireFlicker(hearth.id, tick, wind, steady);
        shown.sway = FireSway(hearth.id, tick, steady);
    }
}

void HearthLooks::OfferEffects(Rendering::EffectAnchorSet& anchors) const {
    for (const auto& [id, shown] : m_shown) {
        // A lit site, like a landmark; the high bit keeps its identity apart.
        const std::uint64_t parent = (std::uint64_t{1} << 63) | id;
        const glm::vec3 position = shown.position;
        std::uint32_t index = 0;
        const auto offer = [&](const char* emitter, float strength) {
            Rendering::EffectAnchor anchor;
            anchor.source = Rendering::EffectSource::Landmark;
            anchor.parent = parent;
            anchor.index = index++;
            anchor.emitter = emitter;
            anchor.position = position;
            anchor.strength = strength;
            if (strength > 0.0f)
                anchors.offer(anchor);
        };
        offer("fire_flame.json", shown.look.flame);
        offer("fire_sparks.json", shown.look.sparks);
        offer("fire_smoke.json", shown.look.smoke);
        offer("fire_steam.json", shown.look.steam);
    }
}

void HearthLooks::OfferLights(std::vector<Rendering::LightAndEffectRequest>& lights) const {
    std::vector<const std::pair<const std::uint32_t, Shown>*> lit;
    for (const auto& entry : m_shown) {
        if (entry.second.look.light > 0.0f &&
            entry.second.distance <= Rendering::EffectAnchorSet::kReachM)
            lit.push_back(&entry);
    }
    std::ranges::stable_sort(lit, {}, [](const auto* entry) { return entry->second.distance; });
    lit.resize(std::min(lit.size(), kMaxLights));
    for (const auto* entry : lit) {
        const auto& [id, shown] = *entry;
        const glm::vec3 color = glm::mix(
            glm::vec3(1.0f, 0.3f, 0.08f), glm::vec3(1.0f, 0.56f, 0.24f), shown.look.warmth);
        Rendering::LightAndEffectRequest light;
        light.source_id = id;
        const glm::vec3 at = shown.position + shown.sway;
        light.position = {at.x, at.y + kLightHeightM, at.z};
        light.color = {color.r, color.g, color.b};
        light.radius_m = FireLightRadius(shown.look);
        light.intensity = kLightIntensity * shown.look.light * shown.level;
        light.casts_shadow = true;
        lights.push_back(light);
    }
}

ComponentPresentation HearthLooks::Presentation() const {
    return {.component = std::string(world::Hearths::kComponent), .state = this, .lights = &Lights};
}

void HearthLooks::Lights(const void* state,
                         const entt::registry&,
                         std::vector<Rendering::LightAndEffectRequest>& lights) {
    static_cast<const HearthLooks*>(state)->OfferLights(lights);
}

} // namespace Luminumbra::Client::App
