#pragma once

// What a save transaction needs from the product that owns the living session.
// WorldSaveService stores and orders the members; the product decides what a plant
// roster or a creature roster means. The composed game defines these functions in
// SessionAuthority.cpp. An engine-only host links EngineOnlyAuthority.cpp, which
// refuses every populated member instead of dropping it. Selection is at link time.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <string>

namespace luminumbra::ai {
struct CreatureSnapshot;
}

namespace Luminumbra::Ecs {
struct EntityRegistrySnapshot;
}

namespace Luminumbra::world {
class ActiveRegionLedger;
class GroundObjectStore;
} // namespace Luminumbra::world

namespace Luminumbra::Persistence {

inline constexpr const char* kSessionRosterPath = "chunks/region/creature-entities.json";

[[nodiscard]] bool EncodeSessionPlants(const Ecs::EntityRegistrySnapshot& plants,
                                       std::string& bytes,
                                       std::string& error);
[[nodiscard]] bool DecodeSessionPlants(const std::string& bytes,
                                       Ecs::EntityRegistrySnapshot& plants,
                                       std::string& error);
[[nodiscard]] bool ValidateSessionPlants(const Ecs::EntityRegistrySnapshot& plants,
                                         const world::ActiveRegionLedger& ledger,
                                         const world::GroundObjectStore& ground,
                                         std::string& error);

// One decoded creature roster, held without knowing its layout.
class SessionRoster {
public:
    SessionRoster();
    ~SessionRoster();
    SessionRoster(const SessionRoster&) = delete;
    SessionRoster& operator=(const SessionRoster&) = delete;

    [[nodiscard]] static std::size_t MaxBytes();
    [[nodiscard]] bool Load(const std::string& bytes, std::string& error);
    [[nodiscard]] bool empty() const;
    [[nodiscard]] bool Validate(const world::ActiveRegionLedger& ledger,
                                const world::GroundObjectStore& ground,
                                const Ecs::EntityRegistrySnapshot& plants,
                                std::string& error) const;
    // False when a roster entry belongs to a region that is not populated.
    [[nodiscard]] bool OwnersPopulated(const world::ActiveRegionLedger& ledger) const;
    void CollectIds(std::set<std::uint64_t>& ids) const;
    // Hands the decoded roster to the caller that will spawn it.
    void MoveTo(luminumbra::ai::CreatureSnapshot& destination);

private:
    std::unique_ptr<luminumbra::ai::CreatureSnapshot> m_snapshot;
};

} // namespace Luminumbra::Persistence
