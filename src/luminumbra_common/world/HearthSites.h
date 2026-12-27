#pragma once

// Where a new world's first hearths stand: on dry bank close to open water, found from the
// terrain alone. The finder is a pure function of the rules and the ground, so a world made
// from the same seed and rules gets the same sites. Rules are data
// (data/common/game/hearth_sites.json); they are NOT part of world creation, so the world
// hash and "new worlds have no fire" stay as they are. A caller lays the sites with
// LayHearthSites, once, after the world is open.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <glm/vec3.hpp>

namespace Luminumbra::world {
class GameSession;

struct HearthSiteRules {
    static constexpr const char* kSchema = "luminumbra.game.hearth_sites.v1";
    static constexpr const char* kRelativePath = "data/common/game/hearth_sites.json";

    std::uint32_t minDistanceFromStartM = 0;
    std::uint32_t searchRadiusM = 0;
    std::uint32_t gridStepM = 0;
    std::uint32_t maxSites = 0;
    std::uint32_t minSpacingM = 0;
    std::uint32_t waterReachM = 0;
    std::uint32_t bankMinHeightCm = 0;
    std::uint32_t bankMaxHeightCm = 0;
    std::uint32_t maxSlopePerMille = 0;
    std::uint32_t logs = 0;

    // Strict: every key present, no other key, duplicate keys and out-of-range numbers refused.
    // On a refusal `out` is left as it was and `error` says why.
    static bool Parse(std::string_view bytes, HearthSiteRules& out, std::string& error);
    static bool Load(const std::filesystem::path& root, HearthSiteRules& out, std::string& error);
};

// The ground, as far as the finder needs it. Metres in and out.
class HearthTerrain {
public:
    virtual ~HearthTerrain() = default;
    virtual float HeightAt(float x, float z) const = 0;
    // Surface of the water over (x, z). It is water there when it lies above HeightAt.
    virtual float WaterLevelAt(float x, float z) const = 0;
};

// How open the sky is over a bed at (x, z), 0..1000, from the terrain alone: the horizon is
// read in eight directions out to 32 m. Level ground gives 1000. It is a function of the
// ground only, so every run and machine that has the same terrain gets the same number, which
// does not depend on what has loaded around the site. Trees and props do not count.
std::uint32_t HearthSkyOpenMilli(const HearthTerrain& terrain, float x, float z);

// Nearest sites first, around `start`. Empty when the ground has no bank that fits.
std::vector<glm::vec3> FindHearthSites(const HearthSiteRules& rules,
                                       const HearthTerrain& terrain,
                                       float startX,
                                       float startZ);

// Finds sites on the session's own terrain and places a lit-ready hearth with `rules.logs`
// logs at each, with the sky openness of HearthSkyOpenMilli (never measured from collision,
// which depends on what has loaded). Returns how many were placed. Host only; a session without
// hearths gets none.
std::size_t
LayHearthSites(GameSession& session, const HearthSiteRules& rules, float startX, float startZ);

} // namespace Luminumbra::world
