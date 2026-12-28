#pragma once

// Picks the living animal that `--timelapse-creatures` photographs in a world with
// regional wildlife, and where the camera stands. Reads the world, never writes it.

#include "../../../include/luminumbra/core/Types.h"

#include <entt/entity/registry.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::Client {

class WorldScatter;

// One animal that is alive and drawn.
struct WildlifeSubject {
    entt::entity entity = entt::null;
    std::uint16_t species = 0;
    Vec3 feet{0.0f};
    float height = 1.0f;
    float eye_height = 0.0f;
};

// Something drawn that hides an animal: an upright cylinder.
struct WildlifeObstacle {
    Vec3 base{0.0f};
    float radius = 0.0f;
    float height = 0.0f;
};

struct WildlifeSurroundings {
    std::function<float(float x, float z)> ground;
    std::function<float(float x, float z)> water{};                  // may be empty
    std::function<bool(const Vec3& from, const Vec3& to)> blocked{}; // may be empty
    std::span<const WildlifeObstacle> obstacles{};
    float vertical_fov_degrees = 45.0f;
    float aspect = 16.0f / 9.0f;
};

struct WildlifeShot {
    entt::entity entity = entt::null;
    std::uint16_t species = 0;
    Vec3 camera{0.0f};
    Vec3 target{0.0f};
    float distance = 0.0f;   // camera to target
    std::size_t in_view = 0; // animals in the picture with a clear line, the subject included
};

// Adds the generated trees, bushes and rocks around `centre`.
void AddScatterObstacles(const WorldScatter& scatter,
                         const Vec3& centre,
                         std::vector<WildlifeObstacle>& obstacles);

inline constexpr float kNearestWildlifeShotM = 4.0f;
inline constexpr float kFarthestWildlifeShotM = 6.0f;

// The living drawn animals in a stable order. `species` 0 takes every species. An animal
// that is only simulated coarsely has no model, so it cannot be photographed.
std::vector<WildlifeSubject> DrawnWildlife(const entt::registry& registry,
                                           std::uint16_t species = 0);

// Frames the animal nearest to `origin` that can be seen from 4 to 6 m away, a little above
// its eyes, from the side that shows most of its herd. `previous` keeps its animal and its
// side while both still work, so a sequence does not jump. Nothing when no animal fits.
// `others` are all animals that count as in view.
std::optional<WildlifeShot> ChooseWildlifeShot(std::span<const WildlifeSubject> subjects,
                                               std::span<const WildlifeSubject> others,
                                               const Vec3& origin,
                                               const WildlifeSurroundings& around,
                                               const WildlifeShot* previous = nullptr);

} // namespace Luminumbra::Client
