#pragma once

// Shared creature flight. A species with a `flight` block (CreatureFlightParams) can take off,
// orbit, land and flee into the air. The step runs once per tick after the brain, the steering
// blend and the survival blend have written the final wish, and before the controller step. It owns
// the movement of a creature that is not grounded; the brain and the Jolt avatar own a grounded
// one, exactly as before.
//
// DETERMINISM: id-ordered, no clock, no random stream: choices come from the creature's identity
// and the pure terrain, water and weather samplers. libm-free (DeterministicMath). A creature whose
// species has no flight block never gets the component, so it runs unchanged.

#include "CreatureFlightParams.h"
#include "CreatureSpeciesRegistry.h"
#include "CreatureTickAdmission.h"

#include "../components/CoreComponents.h"
#include "../components/CreatureComponents.h"

#include <cstdint>
#include <functional>

#include <entt/entity/registry.hpp>

namespace luminumbra::ai {

// The world the flight step looks at. Any member may be empty: no terrain is flat ground at height
// 0, no water is dry land, no weather is clear sky.
struct FlightTerrain {
    std::function<float(float, float)> ground;        // terrain height (x, z)
    std::function<float(float, float)> water;         // water surface height (x, z)
    std::function<float(float, float)> precipitation; // [0, 1] at (x, z)

    [[nodiscard]] float Ground(float x, float z) const {
        return ground ? ground(x, z) : 0.0f;
    }
    [[nodiscard]] float Water(float x, float z) const {
        return water ? water(x, z) : -1.0e9f;
    }
    [[nodiscard]] float Precipitation(float x, float z) const {
        return precipitation ? precipitation(x, z) : 0.0f;
    }
    // What a flyer keeps its distance from: the higher of the ground and the water.
    [[nodiscard]] float Surface(float x, float z) const {
        const float g = Ground(x, z);
        const float w = Water(x, z);
        return g > w ? g : w;
    }
};

struct CreatureFlightStats {
    int airborne = 0; // flyers not grounded after the step
    int took_off = 0;
    int landed = 0;
};

// A place a flyer may land: dry by `water_margin_m` and flat enough around it.
[[nodiscard]] bool FlightLandingSiteValid(const CreatureFlightParams& params,
                                          const FlightTerrain& terrain,
                                          float x,
                                          float z);

// Height of an airborne flyer at (x, z) that keeps `agl`, within the clearance and ceiling of the
// species. Used to put a promoted creature back in the air.
[[nodiscard]] float FlightHeightAt(
    const CreatureFlightParams& params, const FlightTerrain& terrain, float agl, float x, float z);

[[nodiscard]] inline bool
CreatureIsAirborne(const ::Luminumbra::Components::CreatureFlightComponent* flight) {
    return flight != nullptr &&
           flight->mode != ::Luminumbra::Components::CreatureFlightMode::Grounded;
}

// Advances every flying-capable, admitted creature by one fixed tick. `move` places the creature
// (region ownership, population and roaming rules); when it refuses, the flyer turns instead.
CreatureFlightStats RunCreatureFlightOnTick(
    entt::registry& registry,
    float dt,
    const CreatureSpeciesRegistry* species,
    const FlightTerrain& terrain,
    const CreatureTickAdmission* admission = nullptr,
    bool stable_identity = false,
    const std::function<bool(entt::entity, const ::Luminumbra::Vec3&)>& move = {});

} // namespace luminumbra::ai
