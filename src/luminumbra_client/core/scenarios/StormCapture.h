#pragma once

#include "core/scenarios/ScenarioCommon.h"
#include "rendering/LightningBolt.h"

namespace Luminumbra::Client::ScenarioHarness {

// Retain the pinned geometry seed across cameras. The motion capture advances
// one cycle every 1.6 seconds at the comparison clock's 30 Hz.
inline Rendering::LightningBoltGeometry
BuildCaptureBolt(glm::vec3 position, float ground_y, std::uint64_t cycle = 0) {
    const auto seed = 0x5A5A1357ull + cycle * 0x9E3779B1ull;
    const Systems::StrikeEvent event{.strike_tick = kComparisonPresentationTick + 48 * cycle,
                                     .world_x = position.x,
                                     .world_z = position.z,
                                     .magnitude = 0.9f,
                                     .storm_salt = static_cast<std::uint32_t>(seed)};
    return Rendering::BuildLightningBolt({event, ground_y}, seed);
}

} // namespace Luminumbra::Client::ScenarioHarness
