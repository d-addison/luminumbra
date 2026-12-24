#pragma once

// Wildfire and sickness among the live plants of a session.
//
// The fire and disease systems act only on plants that carry their components. This session
// module hands those components out where danger is near, and takes them back afterwards, so
// that a quiet world does no work and keeps its bytes. It has caps on both, decides when a
// sickness starts, lets rain and wet ground put fires out, and lets dead ground grow again.
//
// Lightning lights plants and fire spreads only in a world whose saved rule allows it. The
// rule is off in a new world. Sickness slows plants in every world, but kills none while the
// rule is off.
//
// The implementation is game/LivingDanger.cpp.

#include "SessionModule.h"

#include <cstddef>
#include <cstdint>
#include <entt/entt.hpp>
#include <functional>
#include <glm/vec3.hpp>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {

// A burning plant.
struct WildFire {
    std::uint64_t id = 0; // the plant's simulation id
    glm::vec3 position{0.0f};
    std::uint32_t heat_milli = 0; // 0..1000, by the size of the plant
};

// What a plant shows of the dangers.
enum class PlantCondition : std::uint8_t {
    Living = 0,
    Sick,
    Burning,
    Withered, // killed by sickness
    Burnt,
};

[[nodiscard]] PlantCondition PlantConditionOf(const entt::registry& registry, entt::entity plant);
// Every burning plant, ascending by id. Works on any registry, such as a visited world's.
void CollectWildFires(const entt::registry& registry, std::vector<WildFire>& fires);

class LivingDanger {
public:
    static constexpr std::string_view kModule = "living_danger";
    static constexpr std::string_view kComponent = "game.living_danger";
    // Raise it when the record, a cap or a number below or in the implementation changes.
    static constexpr std::uint32_t kComponentVersion = 1;

    // Plants that burn or could catch fire at one time.
    static constexpr std::size_t kMaxFuelled = 128;
    // The same plus the burnt plants that still stand. At this number a fire stops spreading.
    static constexpr std::size_t kMaxScorched = 256;
    // Plants that take part in an outbreak, and the same plus those it has killed.
    static constexpr std::size_t kMaxExposed = 128;
    static constexpr std::size_t kMaxWithered = 256;
    // Ground this wet, 0..1000, neither catches fire nor keeps burning.
    static constexpr std::uint32_t kSoakedMilli = 500;
    static constexpr std::uint32_t kScanTicks = 5;
    // How long a dead plant stands before it sprouts again: 20 minutes at 30 Hz.
    static constexpr std::uint32_t kRegrowTicks = 36'000;
    static constexpr std::uint64_t kOutbreakTicks = 1'800;

    LivingDanger();
    LivingDanger(const LivingDanger&) = delete;
    LivingDanger& operator=(const LivingDanger&) = delete;

    // Register before a world opens. This object must outlive the registration.
    [[nodiscard]] SessionModule Module();
    [[nodiscard]] bool Register(SessionModuleHost& session, std::string& error);

    // The saved rule of this world.
    [[nodiscard]] bool WildfireAllowed() const {
        return m_wildfire;
    }
    // Between ticks. Turning it off puts out every fire at the end of the next tick.
    void AllowWildfire(bool allowed);

    // The fires at the end of the last tick, ascending by id. Not saved: a restored world has
    // them again after one tick.
    [[nodiscard]] std::span<const WildFire> Fires() const {
        return m_fires;
    }

    // --- One tick, in order. The module's tasks call these. ---

    // The wetness of a place, 0..1000: water in the ground and rain on it.
    using Wetness = std::function<std::uint32_t(const glm::vec3&)>;
    // Before the fire system runs: gives fuel to the plants around each strike.
    void PrepareStrikes(entt::registry& registry,
                        std::span<const glm::vec3> strikes,
                        const Wetness& wetness) const;
    // After every system has run.
    void Complete(entt::registry& registry,
                  std::uint64_t world_seed,
                  std::uint64_t tick,
                  const Wetness& wetness);

private:
    void Burn(entt::registry& registry, std::uint64_t tick, const Wetness& wetness);
    [[nodiscard]] ComponentCodec Codec();

    bool m_wildfire = false;
    bool m_put_out = false; // false between ticks
    std::vector<WildFire> m_fires;
};

} // namespace Luminumbra::world
