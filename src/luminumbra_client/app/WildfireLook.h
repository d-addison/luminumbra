#pragma once

// How a burning plant looks: the hearth's flames, sparks, smoke and light, sized by the
// plant. Presentation only. Its sounds come from the frame audio, which hears every object
// that burns.

#include "app/HearthLook.h"
#include "luminumbra_common/world/LivingDanger.h"

#include <cstddef>
#include <cstdint>
#include <entt/entity/fwd.hpp>
#include <glm/glm.hpp>
#include <luminumbra/rendering/LightAndEffectSubmissionQueue.h>
#include <map>
#include <vector>

namespace Luminumbra::Systems {
class WeatherSystem;
}

namespace Luminumbra::Client::App {

struct ComponentPresentation;

// Raining is a share in [0, 1].
[[nodiscard]] FireLook LookOf(const world::WildFire& fire, float raining);

class WildfireLooks {
public:
    // The nearest fires within the reach of effects; the others show only charred plants.
    static constexpr std::size_t kMaxFires = 16;
    static constexpr std::size_t kMaxLights = 6;

    void Update(const entt::registry& world,
                std::uint64_t tick,
                const glm::vec3& camera,
                float wind_mps,
                float raining,
                bool steady);

    // In the weather at the camera; none is calm and dry.
    void Update(const entt::registry& world,
                std::uint64_t tick,
                const glm::vec3& camera,
                const Systems::WeatherSystem* weather,
                bool steady);

    void OfferEffects(Rendering::EffectAnchorSet& anchors) const;
    void OfferLights(std::vector<Rendering::LightAndEffectRequest>& lights) const;
    // The adapter that gives burning plants their light. It refers to these looks.
    [[nodiscard]] ComponentPresentation Presentation() const;
    static void Lights(const void* state,
                       const entt::registry&,
                       std::vector<Rendering::LightAndEffectRequest>& lights);

private:
    struct Shown {
        std::uint64_t id = 0;
        glm::vec3 position{0.0f};
        FireLook look;
        float level = 1.0f; // flicker
        float grown = 1.0f; // a new fire grows in
    };
    std::vector<world::WildFire> m_fires;
    std::vector<Shown> m_shown;                     // nearest first
    std::map<std::uint64_t, std::uint64_t> m_since; // first seen burning, by plant
    std::uint64_t m_tick = 0;
};

} // namespace Luminumbra::Client::App
