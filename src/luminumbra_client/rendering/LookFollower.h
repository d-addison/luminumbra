#pragma once

// Chooses the look model's layers for the place the camera is in and eases
// between them. Free of the renderer and the world, so callers pass names.

#include "LookModel.h"

#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {

// The camera's surroundings this frame. A biome border shares two biomes.
struct LookPlace {
    std::string_view biome;
    std::string_view neighbor;
    float neighbor_weight = 0.0f;
    std::string_view scene;
    float x = 0.0f; // metres
    float z = 0.0f;
};

[[nodiscard]] LookParameters
MixLook(const LookParameters& from, const LookParameters& to, double weight);

class LookFollower {
public:
    // Seconds for about two thirds of a change to show.
    static constexpr double kEaseSeconds = 1.5;
    // Moving further than this between two frames is a teleport, not travel.
    static constexpr double kJumpMetres = 64.0;

    void set_model(LookModel model);
    // A named layer stays for the whole run, whatever the camera visits.
    void pin(std::string biome, std::string scene);
    // The next update takes its look at once, as on world entry.
    void restart() noexcept {
        m_current.reset();
    }
    // The look for this frame. Splitting the time into more frames does not change it.
    const LookParameters& update(const LookPlace& place, double seconds);

private:
    LookModel m_model;
    std::string m_pinned_biome;
    std::string m_pinned_scene;
    std::optional<LookParameters> m_current;
    float m_x = 0.0f;
    float m_z = 0.0f;
};

} // namespace Luminumbra::Rendering
