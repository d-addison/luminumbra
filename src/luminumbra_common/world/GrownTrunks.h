#pragma once

// The planted plants that grew a trunk thick enough to stop a body.

#include "../components/PlantComponents.h"
#include "SceneSolids.h"

#include <entt/entity/fwd.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace Luminumbra::World {

// Thinner stems stay passable, and so does every plant before it is mature.
inline constexpr float kSolidStemRadius = 0.10f;

// Ascending id. A wild tree is left out: its scenery tree has a trunk already. A plant that is
// grazed below the drawn healthy form is passable until it has grown back.
[[nodiscard]] std::vector<GrownTrunk> GrownTrunks(const entt::registry& registry);

// Keeps the grown plants of a world's solids equal to GrownTrunks(registry). Every refresh reads
// every plant, so no system has to report a change, but only a plant that differs from the last
// refresh gets a new trunk, and only its columns change. Owner thread only.
class GrownTrunkTracker {
public:
    void Refresh(const entt::registry& registry, SceneSolids& solids);
    // The next refresh builds everything again.
    void Reset();

    // Totals since construction.
    struct Work {
        std::uint64_t trunks = 0;  // made from a plant
        std::uint64_t columns = 0; // changed
        std::uint64_t full = 0;    // refreshes that set every column
    };
    [[nodiscard]] const Work& work() const {
        return m_work;
    }

private:
    // All that a trunk depends on, as bits. A plant without a trunk to make has the default.
    struct Inputs {
        std::uint64_t id = 0;
        std::array<std::uint32_t, 3> position{};
        std::array<std::uint32_t, Components::kPlantGeneCount> genes{};
        std::uint8_t stage = 0;
        bool stands = false;

        bool operator==(const Inputs&) const = default;
    };
    struct Plant {
        entt::entity entity;
        std::uint64_t seen = 0;
        Inputs inputs;
        std::optional<GrownTrunk> trunk;
    };
    [[nodiscard]] static Inputs Read(std::uint64_t id,
                                     const glm::vec3& position,
                                     const Components::PlantGenomeComponent& genome,
                                     std::uint8_t stage);
    Plant& Find(entt::entity entity);
    void DropUnseen(std::vector<GrownTrunk>& gone);

    std::vector<Plant> m_plants;
    std::vector<std::uint32_t> m_places; // in m_plants, by entity index
    std::uint64_t m_pass = 0;
    std::uint64_t m_revision = 0; // of the solids as this left them; 0 means build everything
    Work m_work;
};

} // namespace Luminumbra::World
