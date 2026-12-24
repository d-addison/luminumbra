#pragma once

#include "MeshLod.h"

#include <cstdint>
#include <glm/glm.hpp>
#include <luminumbra/rendering/PropVariation.h>
#include <luminumbra/rendering/StaticScene.h>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

// One authored part, ready to place. Part space is metres, +Y up, resting on y = 0.
struct KitModel {
    struct Level {
        std::shared_ptr<const StaticDrawSnapshot> draws;
        std::size_t triangles = 0;
    };

    std::string part;
    std::vector<Level> levels;    // Finest first.
    std::vector<float> deviation; // Parallel to levels. Zero keeps the distance-only switch.
    bool hero = false;
    PropVariationRanges variation{};
    double bottom = 0;
    double height = 0;

    // Throws std::invalid_argument for an empty chain or a level without geometry.
    static std::shared_ptr<const KitModel>
    Make(std::string part,
         std::vector<std::shared_ptr<const StaticDrawSnapshot>> levels,
         std::vector<float> deviation,
         bool hero = false,
         PropVariationRanges variation = {});
};

// Wind weights by height for a plant whose part carries none: still at the root, and the tip
// sways by 4% of the plant's height. Returns the input when any draw has authored weights,
// even all zero, or when a draw is glass, which cannot sway with the rest.
[[nodiscard]] std::shared_ptr<const StaticDrawSnapshot>
WithPlantWind(std::shared_ptr<const StaticDrawSnapshot> part);

// One placement on the ground. The id is stable for the life of a world and unique in its
// channel; it also seeds the cosmetic wear.
struct KitSite {
    std::uint64_t id = 0;
    std::shared_ptr<const KitModel> model;
    glm::dvec3 ground{}; // World position of the terrain surface.
    double sink = 0;     // Metres below the surface.
    double yaw = 0;      // Radians.
    double scale = 1;    // Uniform.
};

enum class KitChannel {
    Rock,
    Plant,
    Structure
};

struct KitReach {
    double distance = 0; // Metres from the eye.
    std::size_t count = 0;
};

struct KitDrawStats {
    std::size_t sites = 0;
    std::size_t draws = 0;
    std::uint64_t triangles = 0;
    std::size_t demoted = 0; // Sites moved to their coarsest level by the triangle budget.
};

// Turns placed kit parts into one snapshot for RenderPipeline::set_authored_static_draws:
// nearest sites first, each at the LOD the shared selector picks, within the average
// triangle budget of ModelDetail.h. Owns no GPU state and never touches the world.
class WorldKitDraws {
public:
    static constexpr std::size_t kMaxDraws = 8192;

    // Replaces every site of the channel. Kept ids keep their LOD history.
    void SetSites(KitChannel channel, KitReach reach, std::vector<KitSite> sites);
    void Clear();
    bool Empty() const {
        return m_channels.empty();
    }

    // Returns the previous snapshot while nothing visible changed, or null without sites.
    std::shared_ptr<const StaticDrawSnapshot> Select(const LodView& view, const glm::dvec3& eye);
    const KitDrawStats& Stats() const {
        return m_stats;
    }

private:
    struct Entry {
        KitSite site;
        int history = -1;
        int level = -1;
        std::shared_ptr<const StaticDrawSnapshot> placed{};
    };
    struct Channel {
        KitReach reach;
        std::map<std::uint64_t, Entry> entries;
    };

    std::map<KitChannel, Channel> m_channels;
    std::shared_ptr<const StaticDrawSnapshot> m_snapshot;
    std::optional<glm::dvec3> m_eye;
    LodView m_view{};
    KitDrawStats m_stats{};
    std::uint64_t m_revision = 0;
    bool m_dirty = false;
};

} // namespace Luminumbra::Rendering
