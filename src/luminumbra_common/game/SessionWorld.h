#pragma once

// Connects a running world to the session join classes. The host and every joined world
// advance through SessionPlayers::Apply with the same tick records, so everything from
// outside the simulation (players, movement, commands) reaches all of them at the same tick.

#include "../core/CommandRegistry.h"
#include "../net/SessionJoin.h"
#include "../world/GameSession.h"
#include "../world/PlayerAvatar.h"
#include "../world/ScriptPackages.h"
#include "RuntimeCheckpoint.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {

// The host's own avatar i is player i + 1. The host's commands have a player id of their own,
// which has no avatar. Players that join get ids after it, so none can send a command.
inline constexpr std::uint64_t kSessionCommandPlayer = Net::kMaxSessionPlayers + 1;

// Registers all packages in load order, or none. `error` names the package that was refused.
[[nodiscard]] bool
RegisterScriptPackages(GameSession& session, const ScriptPackages& packages, std::string& error);

// Player input as the tick records carry it.
[[nodiscard]] std::vector<std::uint8_t> EncodeSessionMove(float x, float z);
// Empty when the line is too long for one input.
[[nodiscard]] std::vector<std::uint8_t> EncodeSessionCommand(std::string_view line,
                                                             Commands::Permission permission,
                                                             Commands::EntryPoint entry);

// The players of one world. Lives longer than the session it is registered in.
class SessionPlayers {
public:
    // Before the session starts to tick or receives a checkpoint.
    [[nodiscard]] bool Register(GameSession& session);
    // Names the host's own avatars and removes every later one. A saved world can still hold
    // avatars of guests, whose memberships ended with the host that saved it.
    [[nodiscard]] bool
    AdoptHost(GameSession& session, std::vector<World::PlayerAvatar>& avatars, std::size_t own);
    // Applies everything in the record except the step itself. avatars stays bound to the
    // session, so its address must not change.
    [[nodiscard]] bool Apply(GameSession& session,
                             std::vector<World::PlayerAvatar>& avatars,
                             const Net::SessionTickRecord& record);
    // Covers the world and the exact state of every avatar and player. Empty when the
    // world is not at a boundary that can be captured.
    [[nodiscard]] std::optional<std::uint64_t> Hash(GameSession& session) const;
    [[nodiscard]] const World::SessionRoster& roster() const {
        return m_roster;
    }

private:
    World::SessionRoster m_roster;
};

// Chooses a place for a new player near the first avatar, or near the world spawn, whose
// terrain is streamed and has collision. False while there is none. Changes nothing: work that
// only the host does to its world would make it differ from the joined ones.
[[nodiscard]] bool FindSessionSpawn(GameSession& session,
                                    std::span<const World::PlayerAvatar> avatars,
                                    std::vector<std::uint8_t>& spawn);

// The host side of one world. Per fixed tick: Open, step the world, Close.
class WorldSessionHost {
public:
    // A joined world reports its hash on these ticks. Below SessionJoinLimits::activation_lag.
    static constexpr std::uint64_t kHashTicks = 10;
    static constexpr std::size_t kMaxQueuedCommands = 64;

    // limits.players counts the avatars that exist already. Destroy this before the session.
    WorldSessionHost(GameSession& session,
                     std::vector<World::PlayerAvatar>& avatars,
                     SessionPlayers& players,
                     Net::SessionJoinLimits limits);

    // False when too many connections wait already. The caller closes the link.
    [[nodiscard]] bool AddPlayer(std::shared_ptr<Net::ILockstepTransport> link) {
        return m_join.AddConnection(std::move(link));
    }
    // Movement of one of the host's own avatars, until it changes.
    void Move(std::size_t avatar, float x, float z);
    [[nodiscard]] Commands::Result
    Submit(std::string_view line, Commands::Permission permission, Commands::EntryPoint entry);

    // Applies the record of the next tick once. A step that made no progress may be
    // tried again after another Open. False when the world refused the record.
    [[nodiscard]] bool Open();
    void Close();
    // Called on the ticks that joined worlds verify.
    std::function<void(std::uint64_t tick, std::uint64_t hash)> on_hash;

    [[nodiscard]] std::uint64_t fingerprint() const {
        return m_fingerprint;
    }
    [[nodiscard]] Net::SessionJoinStatus status() const {
        return m_join.status();
    }
    [[nodiscard]] const RuntimeCheckpointReport& checkpoint_report() const {
        return m_source.report();
    }

private:
    GameSession& m_session;
    std::vector<World::PlayerAvatar>& m_avatars;
    SessionPlayers& m_players;
    std::uint64_t m_fingerprint;
    RuntimeCheckpointSource m_source;
    Net::SessionJoinHost m_join;
    std::vector<Net::SessionInput> m_moves;
    std::deque<std::vector<std::uint8_t>> m_commands;
    bool m_open = false;
    bool m_applied = false;
};

} // namespace Luminumbra::world
