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

// Ordered by plant ID, then position and dimensions. Wild trees already have scenery trunks.
// A plant grazed below the drawn healthy form is passable until it has grown back.
[[nodiscard]] std::vector<GrownTrunk> GrownTrunks(const entt::registry& registry);

// A refresh reads every plant but only makes changed trunks. Sessions require a scan at raw
// registry boundaries and can otherwise flush individual signalled edits. Owner thread.
class GrownTrunkTracker {
public:
    void Refresh(const entt::registry& registry, SceneSolids& solids);
    // The tracker must outlive this registry. Use patch/replace for in-place edits or
    // RequireScan before flushing when a writer can bypass EnTT signals.
    void Observe(entt::registry& registry);
    // Publication writes component payloads directly. Its full pass also covers births and
    // deaths, so the live registry's nonthrowing commit need not queue individual edits.
    void RequireScan() noexcept {
        m_scanPending = true;
    }
    [[nodiscard]] bool has_edits() const {
        return m_revision && (m_scanPending || !m_edits.empty());
    }
    // Only valid while the caller excludes unreported writes through borrowed components.
    [[nodiscard]] bool Current(const SceneSolids& solids) const {
        return m_revision == solids.grown_revision() && !has_edits();
    }
    void Flush(const entt::registry& registry, SceneSolids& solids);
    // A snapshot must describe the same geometry as the live solvers. Never consume edits.
    [[nodiscard]] bool Matches(const entt::registry& registry, const SceneSolids& solids) const;
    // Release the world's plant storage. The next refresh builds everything again.
    void Reset();

    // Totals since construction.
    struct Work {
        std::uint64_t trunks = 0;  // made from a plant
        std::uint64_t columns = 0; // changed
        std::uint64_t full = 0;    // refreshes that set every column
        std::uint64_t scans = 0;   // full roster visits, including incremental refreshes
    };
    [[nodiscard]] const Work& work() const {
        return m_work;
    }
    [[nodiscard]] std::size_t retained_bytes() const;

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
    void Changed(entt::registry& registry, entt::entity entity) noexcept;
    void Remove(std::size_t index);
    void Update(const entt::registry& registry, SceneSolids& solids, bool scan);

    std::vector<Plant> m_plants;
    std::vector<std::uint32_t> m_places; // in m_plants, by entity index
    std::vector<GrownTrunk> m_gone, m_come;
    std::vector<entt::entity> m_edits;
    bool m_scanPending = false;
    std::uint64_t m_pass = 0;
    std::uint64_t m_revision = 0; // of the solids as this left them; 0 means build everything
    Work m_work;
};

} // namespace Luminumbra::World
