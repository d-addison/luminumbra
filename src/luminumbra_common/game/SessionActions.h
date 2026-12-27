#pragma once

// Decides about the actions of the players of a joinable session, and keeps what they carry.

#include "../world/PlayerAvatar.h"
#include "../world/SessionAction.h"
#include "GroundObjectBytes.h"
#include "RaceBodies.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::foliage {
struct SpeciesTemplate;
}

namespace luminumbra::game {
struct CombatReport;
}

namespace Luminumbra::world {

class GameSession;
class WorldContainers;

// The species that the players of a session can plant.
struct SessionSeeds;
[[nodiscard]] std::shared_ptr<const SessionSeeds>
MakeSessionSeeds(const std::vector<luminumbra::foliage::SpeciesTemplate>& species);
// Files that cannot be read are logged and left out.
[[nodiscard]] std::shared_ptr<const SessionSeeds>
LoadSessionSeeds(const std::filesystem::path& directory);

class SessionActions {
public:
    // 6 carries the whole item state (serial and cell) in every item record.
    static constexpr std::uint32_t kStateVersion = 6;
    static constexpr std::size_t kItemBytes = SessionBytes::kItemBytes;
    static constexpr std::size_t kPlayerBytes = 28 + kSessionCarriedItems * (1 + kItemBytes);
    // The saved layout of state version 5, before cells.
    static constexpr std::size_t kPreviousItemBytes = SessionBytes::kPreviousItemBytes;
    static constexpr std::size_t kPreviousPlayerBytes =
        28 + kSessionCarriedItems * (1 + kPreviousItemBytes);
    static constexpr std::size_t kMaxWaiting = Net::kMaxSessionPlayers * (kSessionCarriedItems + 1);
    // Waiting drops, visitor slots and real grips share this departure capacity.
    static constexpr std::size_t kMaxOutstanding = kMaxWaiting * 2;
    static constexpr std::size_t kMaxStateBytes =
        12 + Net::kMaxSessionPlayers * kPlayerBytes + kMaxOutstanding * kItemBytes;
    static constexpr std::size_t kRetriesPerTick = 8;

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
               const SessionAction& action,
               const SessionGuard* guard = nullptr);
    // Check the candidate inventory against the incoming world before publishing it.
    [[nodiscard]] bool ItemsFit(const GameSession& session) const;
    [[nodiscard]] bool CheckItems(const std::function<bool(const GroundObject&)>& fits) const;
    void AppendItems(std::string& bytes) const;
    // Keep custody until there is room on the ground, even across a save.
    void RetryDrops(GameSession& session);
    [[nodiscard]] const std::deque<GroundObject>& WaitingDrops() const {
        return m_waiting;
    }
    [[nodiscard]] std::optional<GroundObject> TakeWaitingDrop(std::uint64_t id);
    [[nodiscard]] bool HasItems() const;
    [[nodiscard]] bool OwnersFit(const World::SessionRoster& roster) const;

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
    // Rewrites bytes that a state of the previous version saved (before cells) into the
    // current layout, with no serial and no cell anywhere. Refuses what that layout's own
    // framing refuses: a wrong size, too many players, too many drops. The result is checked
    // by RestoreSaved as any saved bytes are. `bytes` changes only on success.
    [[nodiscard]] static bool UpgradeSaved(std::string& bytes);

private:
    friend class SessionPlayers;
    friend class GameSession;
    [[nodiscard]] std::size_t AcquisitionRoom(const GameSession& session) const;
    struct PendingDeed {
        SessionDeed deed;
        std::uint32_t sequence;
        std::size_t before;
        luminumbra::body::BodyKey owner;
    };
    void Settle(const luminumbra::game::CombatReport& committed, const WorldContainers* boxes);
    void QueueDrop(GroundObject item, const Vec3& position);
    void Depart(GameSession& session,
                const World::SessionRoster::Entry& entry,
                const Vec3& position,
                const GroundObject* grip,
                bool lose = false);
    std::vector<PendingDeed> m_pending;
    std::deque<GroundObject> m_waiting;
    std::shared_ptr<const SessionSeeds> m_seeds;
    std::shared_ptr<const luminumbra::game::RaceBodies> m_races;
    std::map<std::uint64_t, Player> m_players;
    std::vector<SessionDeed> m_deeds;
};

} // namespace Luminumbra::world
