#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace Luminumbra::World {
struct WorldgenDependencySnapshot;
}
namespace Luminumbra::world {
struct TerrainPresetLoadResult;
struct WorldgenContentRoots;
} // namespace Luminumbra::world

namespace luminumbra::ai {

struct DistantCreatureRules {
    std::uint32_t coarse_need_rate_ppm = 0;
    std::uint32_t coarse_travel_m_per_cadence = 0;
    std::uint16_t promote_distance_m = 512;
    std::uint32_t lifespan_cadences = 0;
    std::uint32_t reproduce_cadences = 0;
    bool operator==(const DistantCreatureRules&) const = default;
};

struct DistantPlantRules {
    std::uint8_t max_cadence_shift;
    std::uint32_t resume_cap_ticks;
};

struct PopulationLimits {
    std::size_t max_creatures;
    std::size_t max_per_species;
    std::size_t max_per_region;
};

// How close wild animals may live to players and to each other. A policy without these
// keeps the older rules, under which only the region limits apply.
struct WildlifeBounds {
    // A grid of squares this wide carries the group limits.
    static constexpr std::int64_t kSquareMm = 64000;
    // Animals within this distance of a player count towards `active_near_player`.
    static constexpr std::int64_t kNearPlayerM = 96;

    std::uint32_t player_distance_m;     // no founder closer to a player
    std::uint32_t predator_distance_m;   // no founding predator closer to a player
    std::uint32_t animals_per_square;    // living, predators included
    std::uint32_t predators_per_square;  // living
    std::uint32_t active_near_player;    // fully simulated at once
    std::set<std::uint16_t> generalists; // may live in every biome without naming any
};

struct SquareLoad {
    std::uint32_t animals = 0;
    std::uint32_t predators = 0;
};
using SquareKey = std::pair<std::int64_t, std::int64_t>;

// Counts belong to one candidate roster. Failed reservations leave it unchanged.
struct DistantPopulation {
    std::size_t total = 0;
    std::map<std::uint16_t, std::size_t> species;
    std::map<std::pair<std::int32_t, std::int32_t>, std::size_t> regions;
    // Living animals per square. Only policies with wildlife bounds fill it.
    std::map<SquareKey, SquareLoad> squares;
};

// Living animals by region x, region z and species.
using RegionHerds = std::map<std::tuple<std::int32_t, std::int32_t, std::uint16_t>, std::size_t>;

class DistantPolicy {
public:
    static constexpr std::string_view kSchema = "luminumbra.distant_policy.v1";
    static constexpr std::size_t kMaxDocumentBytes = 1024 * 1024;
    static constexpr std::size_t kMaxSpecies = 256;

    // An authored table is an allowlist. Only an absent document selects the
    // compiled defaults for every captured species. No inventory admits no IDs.
    static bool Parse(std::string_view bytes,
                      const Luminumbra::World::WorldgenDependencySnapshot& inventory,
                      DistantPolicy& out,
                      std::string& error);
    [[nodiscard]] std::string CanonicalBytes() const;
    [[nodiscard]] const DistantCreatureRules* Find(std::uint16_t species) const;
    [[nodiscard]] const DistantPlantRules* FindPlant(std::uint16_t species) const;
    [[nodiscard]] bool HasPlantRules() const {
        return !m_plants.empty();
    }
    [[nodiscard]] const PopulationLimits& Limits() const {
        return m_limits;
    }
    [[nodiscard]] bool
    TryAdd(DistantPopulation& counts, std::uint16_t species, std::int32_t x, std::int32_t z) const;

    [[nodiscard]] const std::optional<WildlifeBounds>& Bounds() const {
        return m_bounds;
    }
    [[nodiscard]] static SquareKey SquareAt(std::int64_t x_mm, std::int64_t z_mm);
    // Whether one more animal fits in the square. Always true without bounds.
    [[nodiscard]] bool
    SquareOpen(const DistantPopulation& counts, SquareKey square, bool predator) const;
    // Records a living animal that arrived in a square, or one that left it.
    void Arrive(DistantPopulation& counts, SquareKey square, bool predator) const;
    void Leave(DistantPopulation& counts, SquareKey square, bool predator) const;
    // Admits one new animal against every limit together: species and region limits like
    // `TryAdd`, then the square it would stand in. A dead or eaten animal holds no square. Counts
    // change only when it is admitted.
    [[nodiscard]] bool TryAddAnimal(DistantPopulation& counts,
                                    std::uint16_t species,
                                    std::int32_t x,
                                    std::int32_t z,
                                    SquareKey square,
                                    bool predator,
                                    bool living) const;
    // Admits an animal that already exists, a saved one or one living in the world. The species
    // and region limits apply like `TryAdd`. The square limit never does, because it only stops
    // animals from arriving. A living one still counts in its square, so a later arrival there is
    // refused until it has room.
    [[nodiscard]] bool TryAddExisting(DistantPopulation& counts,
                                      std::uint16_t species,
                                      std::int32_t x,
                                      std::int32_t z,
                                      SquareKey square,
                                      bool predator,
                                      bool living) const;

    // Absent keeps manual admission. An explicit empty list requests notifications only.
    static constexpr std::uint32_t kMaxFounders = 32;
    using FounderList = std::vector<std::uint16_t>;
    [[nodiscard]] const std::optional<FounderList>& Founders() const {
        return m_founders;
    }

    [[nodiscard]] bool Founds(std::uint16_t species) const {
        return m_founders &&
               std::find(m_founders->begin(), m_founders->end(), species) != m_founders->end();
    }
    // Whether a species may have more young in a region. Most founder places do not suit the
    // land, so births stop at a third of them, which is about what a new region holds. No herd
    // passes its founder share by more than one. A species that has become rare in the whole
    // world may breed in a full region too, so it does not die out by chance. A policy that
    // founds none of the species leaves only the population limits.
    [[nodiscard]] bool RoomToBreed(const DistantPopulation& counts,
                                   const RegionHerds& herds,
                                   std::uint16_t species,
                                   std::int32_t x,
                                   std::int32_t z) const;

    // Three fixed-width hex digests in policy, species manifest, population order.
    [[nodiscard]] const std::string& Identity() const {
        return m_identity;
    }
    [[nodiscard]] bool Authored() const {
        return m_authored;
    }

    // One read per input. Share the exact registry and dependency manifest with
    // terrain resolution, and publish no policy or content hash on refusal.
    static Luminumbra::world::TerrainPresetLoadResult
    LoadSessionPreset(const nlohmann::json& source,
                      const std::filesystem::path& data_root,
                      bool active_regions,
                      std::shared_ptr<const DistantPolicy>& policy,
                      const std::stop_token& stop = {});
    // The same, for a game that keeps its content in other folders.
    static Luminumbra::world::TerrainPresetLoadResult
    LoadSessionPreset(const nlohmann::json& source,
                      const std::filesystem::path& data_root,
                      bool active_regions,
                      std::shared_ptr<const DistantPolicy>& policy,
                      const std::stop_token& stop,
                      const Luminumbra::world::WorldgenContentRoots& roots);

private:
    struct Entry {
        std::string name;
        DistantCreatureRules rules;
    };
    // The game adapter supplies only the identities from the captured table.
    static std::map<std::string, std::uint16_t>
    SpeciesIndex(const Luminumbra::World::WorldgenDependencySnapshot& inventory);
    // species_root is the logical folder of the species rows in the inventory manifest.
    static DistantPolicy Resolve(const nlohmann::json* document,
                                 const Luminumbra::World::WorldgenDependencySnapshot& inventory,
                                 const std::string& species_root = "common/creatures/species");
    [[nodiscard]] nlohmann::json Document() const;
    std::map<std::uint16_t, Entry> m_entries;
    std::map<std::uint16_t, std::pair<std::string, DistantPlantRules>> m_plants;
    PopulationLimits m_limits{};
    std::optional<FounderList> m_founders;
    std::optional<WildlifeBounds> m_bounds;
    std::string m_identity;
    bool m_authored = false;
};

// The prefix remains the resolved preset hash. An authored policy extends
// the existing opaque peer/replay field, leaving Hello pacing fields intact.
[[nodiscard]] const char* ContentMismatch(std::string_view local, std::string_view peer);
} // namespace luminumbra::ai
