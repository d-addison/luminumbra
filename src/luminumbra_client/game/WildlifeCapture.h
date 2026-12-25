#pragma once

// The animal that `--timelapse-creatures` photographs in a world with regional wildlife.

#include "game/WildlifeViewfinder.h"

#include <entt/entity/registry.hpp>

#include <cstdint>
#include <optional>
#include <string>

namespace Luminumbra::Rendering {
class Camera;
}

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client {

struct WildlifeCapture {
    std::string species;              // --timelapse-species; empty takes any
    std::optional<WildlifeShot> shot; // the animal of the picture
    std::uint64_t seek_tick = 0;      // the first tick of the search
    int seek_frames = 0;
    bool lost = false; // no animal can be seen, so nothing is saved

    // Points the camera at the animal of the picture. False when no living animal can be seen.
    bool Frame(world::GameSession& session,
               const entt::registry& registry,
               const WorldScatter* scatter,
               Rendering::Camera& camera,
               float aspect);
};

} // namespace Luminumbra::Client
