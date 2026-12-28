#pragma once

#include <cstdint>

#include <glm/glm.hpp>

#include "TimeOfDayModel.h"

// Evaluate both bodies from one sun path, including its seasonal tilt.
// Render-only: celestial render state never feeds world_hash.
// A SIM-authoritative celestial quantity must route through the deterministic
// tick path.
namespace Luminumbra::Rendering {

struct CelestialBodyParams {
    enum class RadianceModel {
        TransmittanceCoupledSun, // magnitude follows the atmosphere transmittance ( )
        AuthoredNightFill,       // authored night key (the moon: no in-scatter model at night)
    };
    enum class ShadowRole {
        PrimaryCascade, // keys the CSM (the sun by day; the moon re-keys it at night)
        None,
    };
    RadianceModel radiance = RadianceModel::TransmittanceCoupledSun;
    ShadowRole shadow = ShadowRole::PrimaryCascade;
    bool has_lunar_phase = false;
};

struct CelestialBodyState {
    glm::vec3 travel_direction{0.0f}; // the disc's travel dir (sun: SunGeometry.direction)
    glm::vec3 light_direction{0.0f};  // travel direction for lighting and shadows
    float up_factor = 0.0f;
    float elevation_rad = 0.0f;
    float day_factor = 0.0f;          // sun: SunGeometry.sunIntensity (0..1)
    float sky_dome_day_factor = 0.0f; // sun: the wider twilight envelope
    float illumination = 1.0f;        // lunar phase (bodies with has_lunar_phase)
};

// The evaluated frame: today exactly two configured instances. Tier 2 grows this
// into a list the pipeline iterates.
struct CelestialFrame {
    CelestialBodyState sun;
    CelestialBodyState moon;
    SunGeometry sun_geometry;
};

// The caller supplies the absolute celestial tick and resolved calendar month.
inline CelestialFrame EvaluateCelestialBodies(float timeOfDay,
                                              float sunDeclination,
                                              std::uint64_t celestialTick,
                                              float moonForcedOverride,
                                              std::uint64_t ticksPerLunarCycle) {
    CelestialFrame frame;
    // VERBATIM primitive calls — the seam adds no math (-2).
    frame.sun_geometry = ComputeSunGeometry(timeOfDay, sunDeclination);
    frame.sun.travel_direction = frame.sun_geometry.direction;
    frame.sun.light_direction = frame.sun_geometry.direction; // the pass consumes it as L
    frame.sun.up_factor = frame.sun_geometry.upFactor;
    frame.sun.elevation_rad = frame.sun_geometry.elevationRad;
    frame.sun.day_factor = frame.sun_geometry.sunIntensity;
    frame.sun.sky_dome_day_factor = frame.sun_geometry.skyDomeDayFactor;
    frame.sun.illumination = 1.0f;

    const MoonGeometry moon = ComputeMoonGeometry(frame.sun_geometry.direction);
    frame.moon.travel_direction = moon.direction;
    frame.moon.light_direction = moon.lightDir;
    frame.moon.up_factor = moon.upFactor;
    frame.moon.elevation_rad = 0.0f; // the moon path never derived one
    frame.moon.day_factor = 0.0f;    // the moon is the night key
    frame.moon.sky_dome_day_factor = 0.0f;
    frame.moon.illumination =
        ComputeMoonIllumination(celestialTick, moonForcedOverride, ticksPerLunarCycle);
    return frame;
}

} // namespace Luminumbra::Rendering
