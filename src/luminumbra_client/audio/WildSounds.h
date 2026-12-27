#pragma once

// Life and water that belong to a place and not to one object: birds at sunrise, insects
// and frogs after dark, drops falling in a cave. They follow the sun, the weather and the
// listener's surroundings, and never change them.

#include "audio/WorldSounds.h"

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include <glm/vec3.hpp>

namespace Luminumbra::Client::Audio {

struct WildPlace {
    glm::vec3 listener{0.0f};
    float openness = 1.0f; // 0 enclosed, 1 open sky
    bool underwater = false;
    // Rock overhead: a cave, not a house.
    bool underground = false;
    float sun_height = 1.0f; // Sine of the sun's elevation, negative after dark.
    WeatherHeard weather{};
    float season = 0.0f; // -1 in winter, +1 in summer.
    bool danger = false;
    // Somewhere to live near the listener.
    std::optional<glm::vec3> tree{};
    std::optional<glm::vec3> shore{};
};

// Lasting sounds. Request every frame; what does not fit the place is left out.
[[nodiscard]] std::vector<WorldSound> WildlifeSounds(const WildPlace& place);

// Drops fall at fixed places of the world, each in its own slow and uneven rhythm.
class CaveDrips {
public:
    static constexpr float kCellM = 5.0f;
    static constexpr int kReachCells = 3;

    [[nodiscard]] std::vector<WorldSound> Frame(const WildPlace& place, float dt);

private:
    double m_clock = 0.0;
    std::map<std::uint64_t, double> m_next; // When the next drop falls, for places in reach.
};

} // namespace Luminumbra::Client::Audio
