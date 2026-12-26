#pragma once

// Decides about the actions of the players of a joinable session, and keeps what they carry.

#include "../world/PlayerAvatar.h"
#include "../world/SessionAction.h"
#include "GroundObjectBytes.h"
#include "RaceBodies.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::foliage {
struct SpeciesTemplate;
}

namespace Luminumbra::world {

class GameSession;

// The species that the players of a session can plant.
struct SessionSeeds;
[[nodiscard]] std::shared_ptr<const SessionSeeds>
MakeSessionSeeds(const std::vector<luminumbra::foliage::SpeciesTemplate>& species);
// Files that cannot be read are logged and left out.
[[nodiscard]] std::shared_ptr<const SessionSeeds>
LoadSessionSeeds(const std::filesystem::path& directory);

class SessionActions {
public:
    static constexpr std::uint32_t kStateVersion = 1;
    static constexpr std::size_t kItemBytes = SessionBytes::kItemBytes;
    static constexpr std::size_t kPlayerBytes = 28 + kSessionCarriedItems * (1 + kItemBytes);
    static constexpr std::size_t kMaxStateBytes = 12 + Net::kMaxSessionPlayers * kPlayerBytes;

    using Player = SessionHands;

    SessionActions();

    // Before the session ticks or takes a checkpoint. All worlds need the same seeds. Without
    // them nothing can be planted.
    void SetSeeds(std::shared_ptr<const SessionSeeds> seeds);
    // The races whose eye height an action starts from. Every world of a session needs the same
    // table, as with the seeds. Without one every player reaches from today's 1.7 m.
    void SetRaces(std::shared_ptr<const luminumbra::game::RaceBodies> races);
    // The height above its feet from which a player of `character` acts.
    [[nodiscard]] float EyeHeight(std::string_view character) const;

    // Once per tick, before its first Apply.
    void Begin();
    // `tick` is the one that comes next. `player` drives the avatar with index `avatar`. An
    // action that was decided before changes nothing, because inputs repeat it.
    void Apply(GameSession& session,
               std::span<const World::PlayerAvatar> avatars,
               const World::SessionRoster& roster,
               std::uint64_t player,
               std::uint64_t tick,
               const SessionAction& action);
    // True when an item that a player carries also flies, or is in a hand of a body.
    [[nodiscard]] bool ItemsAreElsewhere(const GameSession& session) const;
    // The player is gone. What it carried lies where it stood.
    void Depart(GameSession& session, std::uint64_t player, const Vec3& position);

    // The player stays and lets go of everything it carries. What the ground refuses it keeps.
    // With `lose` nothing reaches the ground.
    void LayDown(GameSession& session, std::uint64_t player, const Vec3& position, bool lose);

    // Null until the player's first action.
    [[nodiscard]] const Player* Find(std::uint64_t player) const;

    // What was done since Begin, in the order in which it was decided. No part of the state.
    [[nodiscard]] const std::vector<SessionDeed>& deeds() const {
        return m_deeds;
    }

    void Capture(std::string& bytes) const;
    [[nodiscard]] bool Restore(std::string_view bytes);
    // From a saved world. The species may have changed since, because every world starts from
    // the host's state again.
    [[nodiscard]] bool RestoreSaved(std::string_view bytes);

private:
    std::shared_ptr<const SessionSeeds> m_seeds;
    std::shared_ptr<const luminumbra::game::RaceBodies> m_races;
    std::map<std::uint64_t, Player> m_players;
    std::vector<SessionDeed> m_deeds;
};

} // namespace Luminumbra::world
