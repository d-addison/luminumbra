#pragma once

// Connects a running world to the session join classes. The host and every joined world
// advance through SessionPlayers::Apply with the same tick records, so everything from
// outside the simulation (players, movement, commands) reaches all of them at the same tick.

#include "../core/CommandRegistry.h"
#include "../net/SessionJoin.h"
#include "../world/GameSession.h"
#include "../world/PlayerAvatar.h"
#include "RuntimeCheckpoint.h"
#include "SessionActions.h"
#include "SessionInput.h"
#include "SessionRecord.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::world {

// The host's own avatar i is player i + 1. The host's commands have a player id of their own,
// which has no avatar. Players that join get ids after it, so none can send a command.
inline constexpr std::uint64_t kSessionCommandPlayer = Net::kMaxSessionPlayers + 1;

// Walking speed of a wish of length 1, in m/s.
inline constexpr float kSessionWalkSpeed = 4.0f;
// Turns a wish in -1..1 into axes for this body. Anything not finite means no movement.
[[nodiscard]] luminumbra::body::PollInput
SessionWalkInput(const luminumbra::body::BodyState& state, float x, float z);

// Empty when the line is too long for one input.
[[nodiscard]] std::vector<std::uint8_t> EncodeSessionCommand(std::string_view line,
                                                             Commands::Permission permission,
                                                             Commands::EntryPoint entry);

// The players of one world. Lives longer than the session it is registered in.
class SessionPlayers {
public:
    // Before the session starts to tick or receives a checkpoint. Every player gets a body
    // with this policy, which must be the one that the session's body plan was built from.
    // Players can plant these species.
    [[nodiscard]] bool Register(GameSession& session,
                                std::shared_ptr<const luminumbra::game::BipedPolicy> policy,
                                std::shared_ptr<const SessionSeeds> seeds = {});
    // Names the host's own avatars and removes every later one. A saved world can hold avatars
    // of guests that nobody can return to, because it has no usable record of them.
    [[nodiscard]] bool AdoptHost(GameSession& session,
                                 std::vector<World::PlayerAvatar>& avatars,
                                 std::size_t own,
                                 const SessionRecord* abandoned = nullptr);
    // Takes up the players of a saved world instead: the same avatars, bodies and items. The
    // bodies have their modules already. Changes nothing when the record does not fit them.
    [[nodiscard]] bool AdoptSaved(GameSession& session,
                                  const std::vector<World::PlayerAvatar>& avatars,
                                  const SessionRecord& record,
                                  std::string& error);
    // Before the session starts to tick or receives a checkpoint, like Register. The races that
    // a guest may begin as, whose eye heights the actions of every world start from.
    void SetRaces(std::shared_ptr<const luminumbra::game::RaceBodies> races);
    // The race that a host gives a player who asks for `requested`; see RaceBodies::Admit.
    [[nodiscard]] std::string Admit(std::string_view requested) const;
    // The race of the host's own avatars, for AdoptHost. Empty is the default.
    void SetHostCharacter(std::string character);
    // The part of a record that this class knows.
    void Save(SessionRecord& record) const;
    // Checks the restored bodies against the restored roster and gives them their modules.
    // Once, after a checkpoint and before the first tick.
    [[nodiscard]] bool BindRestored(GameSession& session, std::string& error);
    // Applies everything in the record except the step itself. Players and bodies change
    // together or not at all. avatars stays bound to the session, so its address must not
    // change.
    [[nodiscard]] bool Apply(GameSession& session,
                             std::vector<World::PlayerAvatar>& avatars,
                             const Net::SessionTickRecord& record);
    // Covers the world and the exact state of every avatar and player. Empty when the
    // world is not at a boundary that can be captured.
    [[nodiscard]] std::optional<std::uint64_t> Hash(GameSession& session) const;
    // The same value, also counting what was folded. Tests use the count to prove the check
    // never formats state as text again: serialized_* stay zero while digested_elements grows.
    [[nodiscard]] std::optional<std::uint64_t> Hash(GameSession& session,
                                                    Persistence::AuthorityHashWork* work) const;
    [[nodiscard]] const World::SessionRoster& roster() const {
        return m_roster;
    }
    [[nodiscard]] const SessionActions& actions() const {
        return m_actions;
    }

private:
    [[nodiscard]] static bool BodiesMatch(GameSession& session, const World::SessionRoster& roster);
    [[nodiscard]] bool CheckCharacters(const World::SessionRoster& roster,
                                       std::string& error) const;
    [[nodiscard]] bool Change(GameSession& session,
                              std::vector<World::PlayerAvatar>& avatars,
                              const Net::SessionTickRecord& record,
                              bool retry_drops);
    // Everything about a body waits while its player is away.
    void WaitForTheAbsent(GameSession& session) const;
    // Lays down what the bodies that just died carried beside the hand.
    void LayDownGear(GameSession& session, std::span<const World::PlayerAvatar> avatars);

    friend class RuntimeCheckpoint;
    friend class GameSession;
    World::SessionRoster m_roster;
    SessionActions m_actions;
    std::shared_ptr<const luminumbra::game::BipedPolicy> m_policy;
    std::shared_ptr<const luminumbra::game::RaceBodies> m_races;
    std::string m_host_character;
};

// Chooses a place for a new player near the first avatar, or near the world spawn, whose
// terrain is streamed and has collision, and where every world will admit a body. `taken`
// holds places that were promised for the same tick. `anchor` is the standing eye. False while
// there is no place. All peers publish plants at tick entry. The host's subsequent
// search leaves that shared world unchanged.
[[nodiscard]] bool FindSessionSpawn(GameSession& session,
                                    std::span<const World::PlayerAvatar> avatars,
                                    std::span<const Vec3> taken,
                                    Vec3& anchor);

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
    // `own` avatars belong to the host and the others to the saved members.
    WorldSessionHost(GameSession& session,
                     std::vector<World::PlayerAvatar>& avatars,
                     SessionPlayers& players,
                     Net::SessionJoinLimits limits,
                     std::size_t own,
                     std::optional<Net::SessionCredential> secret,
                     Net::SessionSavedMembers saved);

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
    [[nodiscard]] Net::SessionSavedMembers SaveMembers() const {
        return m_join.Save();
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
    // By own avatar. Sealed again for every tick, because the axes depend on the body.
    std::vector<std::pair<std::size_t, glm::vec2>> m_moves;
    std::vector<Vec3> m_taken;
    std::deque<std::vector<std::uint8_t>> m_commands;
    bool m_open = false;
    bool m_applied = false;
};

} // namespace Luminumbra::world
