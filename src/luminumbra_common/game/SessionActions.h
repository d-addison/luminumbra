#pragma once

// Decides about the actions of the players of a joinable session, and keeps what they carry.

#include "../world/PlayerAvatar.h"
#include "../world/SessionAction.h"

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

class LooseProps;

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
    static constexpr std::size_t kItemBytes = 58;
    static constexpr std::size_t kPlayerBytes = 28 + kSessionCarriedItems * (1 + kItemBytes);
    static constexpr std::size_t kMaxStateBytes = 12 + Net::kMaxSessionPlayers * kPlayerBytes;

    using Player = SessionHands;

    SessionActions();

    // Before the session ticks or takes a checkpoint. All worlds need the same seeds. Without
    // them nothing can be planted.
    void SetSeeds(std::shared_ptr<const SessionSeeds> seeds);
    // The loose props of the same session, which these hands also move. Null: no props.
    void SetProps(LooseProps* props) {
        m_props = props;
    }

    // `tick` is the one that comes next. `player` drives the avatar with index `avatar`. An
    // action that was decided before changes nothing, because inputs repeat it.
    void Apply(GameSession& session,
               std::span<const World::PlayerAvatar> avatars,
               const World::SessionRoster& roster,
               std::uint64_t player,
               std::uint64_t tick,
               const SessionAction& action);
    // The player is gone. What it carried lies where it stood.
    void Depart(GameSession& session, std::uint64_t player, const Vec3& position);

    // Null until the player's first action.
    [[nodiscard]] const Player* Find(std::uint64_t player) const;

    void Capture(std::string& bytes) const;
    [[nodiscard]] bool Restore(std::string_view bytes);
    // From a saved world. The species may have changed since, because every world starts from
    // the host's state again.
    [[nodiscard]] bool RestoreSaved(std::string_view bytes);

private:
    std::shared_ptr<const SessionSeeds> m_seeds;
    LooseProps* m_props = nullptr;
    std::map<std::uint64_t, Player> m_players;
};

} // namespace Luminumbra::world
