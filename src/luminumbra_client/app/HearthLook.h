#pragma once

// How a fire looks: flames, sparks, smoke, steam and its light, from the fuel bed's
// readings and its weather. Presentation only: nothing here is written back.

#include "luminumbra_common/systems/FuelBedSystem.h"
#include "luminumbra_common/world/Hearths.h"

#include <cstdint>
#include <glm/glm.hpp>
#include <luminumbra/rendering/LightAndEffectSubmissionQueue.h>
#include <map>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {
class EffectAnchorSet;
}

namespace Luminumbra::Client::App {

struct ComponentPresentation;

// Shares in [0, 1] of the strongest version of each part.
struct FireLook {
    float flame = 0.0f;
    float sparks = 0.0f;
    float smoke = 0.0f;
    float steam = 0.0f;
    float light = 0.0f;
    float warmth = 0.0f; // colour of the light: 0 is ember red, 1 is flame orange

    bool operator==(const FireLook&) const = default;
};

// Rain counts only as far as the bed is open to the sky.
[[nodiscard]] FireLook LookOf(const luminumbra::sim::FuelBedReadings& bed,
                              const luminumbra::sim::FuelBedEnvironment& weather);

// Light radius in metres: 1.5 for embers, up to 7 for a full fire.
[[nodiscard]] float FireLightRadius(const FireLook& look);

// The light's level at a tick, in [0.7, 1]: a slow swell and small quick dips that wind
// makes deeper. The dips never repeat, and stay slower than two a second, so that the
// light cannot flash. `steady` leaves only half the swell.
[[nodiscard]] float FireFlicker(std::uint32_t id, std::uint64_t tick, float wind, bool steady);

// How far the light has moved from its place, in metres: slow waves, never more than 4 cm,
// so that the shadows around a fire drift a little. `steady` keeps it still.
[[nodiscard]] glm::vec3 FireSway(std::uint32_t id, std::uint64_t tick, bool steady);

// Follows every hearth of a session, so that a change of state fades instead of popping.
class HearthLooks {
public:
    // Fires beyond this many, or beyond the reach of effects, give no light.
    static constexpr std::size_t kMaxLights = 8;

    void Update(std::span<const world::Hearth> hearths,
                std::uint64_t tick,
                const glm::vec3& camera,
                bool steady);

    void OfferEffects(Rendering::EffectAnchorSet& anchors) const;
    void OfferLights(std::vector<Rendering::LightAndEffectRequest>& lights) const;
    // The adapter that offers the lights of a session with hearths. It refers to this object.
    [[nodiscard]] ComponentPresentation Presentation() const;

private:
    static void Lights(const void* state,
                       const entt::registry&,
                       std::vector<Rendering::LightAndEffectRequest>& lights);

    struct Shown {
        FireLook look;
        glm::vec3 position{0.0f};
        glm::vec3 sway{0.0f};
        std::uint64_t tick = 0;
        float level = 1.0f;    // flicker
        float distance = 0.0f; // to the camera
        bool burning = false;
    };
    std::map<std::uint32_t, Shown> m_shown;
};

} // namespace Luminumbra::Client::App
