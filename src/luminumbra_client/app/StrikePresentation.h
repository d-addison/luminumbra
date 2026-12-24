#pragma once

#include "app/FrameAudioState.h"
#include "rendering/LiveStrikeFlash.h"
#include "rendering/LiveStrikeTracker.h"
#include "rendering/LiveStrikeVisibility.h"

#include <glm/geometric.hpp>
#include <span>
#include <vector>

namespace Luminumbra::Client::App {

struct StrikeFrame {
    std::vector<Rendering::GroundedStrike> strikes;
    std::vector<float> pulses;
    std::vector<float> ground_flashes;
};

// Poll once after AdvanceTo. Both consumers see every eligible event in schedule
// order before the renderer applies independent geometry and light budgets.
template<typename TerrainHeight>
StrikeFrame ConsumeStrikeSchedule(std::span<const Systems::StrikeEvent> schedule,
                                  Rendering::LiveStrikeTracker& tracker,
                                  const Rendering::LiveStrikeCameraWeather& weather,
                                  const glm::vec3& listener,
                                  const TerrainHeight& height,
                                  double now_seconds,
                                  std::vector<PendingThunder>& thunder) {
    StrikeFrame frame;
    for (const auto& strike : schedule) {
        if (!tracker.TryConsume(strike))
            continue;
        const float ground_y = height(strike.world_x, strike.world_z);
        const glm::vec3 ground(strike.world_x, ground_y, strike.world_z);
        const float distance = glm::length(ground - listener);
        const auto view = Rendering::EvaluateLiveStrike(distance, strike.magnitude, weather);
        if (!view.visible) {
            continue;
        }
        frame.strikes.push_back({strike, ground_y});
        frame.pulses.push_back(view.pulse);
        frame.ground_flashes.push_back(view.ground_flash);
        thunder.push_back({strike, now_seconds, distance, ground_y, listener});
    }
    return frame;
}

} // namespace Luminumbra::Client::App
