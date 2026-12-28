#include "SessionWorld.h"

#include "../ai/BodyWish.h"
#include "../core/IntegerPrimitives.h"
#include "../core/Log.h"
#include "../core/SessionDigest.h"
#include "../net/SessionProof.h"
#include "../persistence/WorldPersistenceRoundtrip.h"
#include "../persistence/WorldSaveService.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "../world/BodyHealth.h"
#include "../world/BodyPacks.h"
#include "../world/Chunk.h"
#include "../world/HunterAttacks.h"
#include "../world/LooseProps.h"
#include "../world/TerrainSpawn.h"
#include "BipedRoster.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace Luminumbra::world {
namespace {
constexpr std::size_t kCommandHeader = 3;

template<typename State>
SessionModule StateModule(State& state) {
    SessionModule module;
    module.checkpoint = SessionModuleState{.version = State::kStateVersion,
                                           .max_bytes = State::kMaxStateBytes,
                                           .state = &state,
                                           .capture =
                                               [](const void* self, std::string& bytes) {
                                                   static_cast<const State*>(self)->Capture(bytes);
                                                   return true;
                                               },
                                           .restore =
                                               [](void* self, std::string_view bytes) {
                                                   return static_cast<State*>(self)->Restore(bytes);
                                               }};
    return module;
}

Net::SessionJoinHostConfig HostConfig(const GameSession& session,
                                      std::uint64_t fingerprint,
                                      std::size_t own,
                                      Net::SessionJoinLimits limits,
                                      const std::optional<Net::SessionCredential>& secret,
                                      Net::SessionSavedMembers saved) {
    // The commands take one place in the records.
    limits.players = std::min(limits.players + 1, Net::kMaxSessionPlayers);
    return {.fingerprint = fingerprint,
            .rock_kit = session.RockKitDigest(),
            .packages = session.PackageIdentities(),
            .first_player = kSessionCommandPlayer + 1,
            .host_players = own + 1,
            .completed_tick = session.GetSimulationTickCount(),
            .limits = limits,
            .secret = secret,
            .saved = std::move(saved),
            .world = {.seed = std::strtoull(session.GetMetadata().seed.c_str(), nullptr, 10),
                      .preset = session.GetMetadata().worldType}};
}
} // namespace

luminumbra::body::PollInput
SessionWalkInput(const luminumbra::body::BodyState& state, float x, float z) {
    luminumbra::body::PollInput poll;
    if (!std::isfinite(x) || !std::isfinite(z))
        return poll;
    glm::vec2 wish(std::clamp(x, -1.0f, 1.0f), std::clamp(z, -1.0f, 1.0f));
    const float length = std::sqrt(wish.x * wish.x + wish.y * wish.y);
    if (length > 1.0f)
        wish /= length;
    wish *= kSessionWalkSpeed;
    if (!luminumbra::ai::WalkInput(state, wish.x, wish.y, poll))
        poll = {};
    return poll;
}

std::vector<std::uint8_t> EncodeSessionCommand(std::string_view line,
                                               Commands::Permission permission,
                                               Commands::EntryPoint entry) {
    if (line.empty() || line.size() > Net::kMaxSessionInputBytes - kCommandHeader)
        return {};
    std::vector<std::uint8_t> bytes{static_cast<std::uint8_t>(SessionInputKind::Command),
                                    static_cast<std::uint8_t>(permission),
                                    static_cast<std::uint8_t>(entry)};
    bytes.insert(bytes.end(), line.begin(), line.end());
    return bytes;
}

bool SessionPlayers::Register(GameSession& session,
                              std::shared_ptr<const luminumbra::game::BipedPolicy> policy,
                              std::shared_ptr<const SessionSeeds> seeds) {
    const auto& plan = session.BodyPlan();
    if (!policy || !policy->profile || !plan || !plan->profile ||
        plan->profile->authority_sha256 != policy->profile->authority_sha256)
        return false;
    m_policy = std::move(policy);
    m_actions.SetSeeds(std::move(seeds));
    auto module = StateModule(m_actions);
    module.state = this;
    module.start = [](void* state, GameSession& world, ModuleRegistry&) noexcept {
        world.m_sessionPlayers = static_cast<SessionPlayers*>(state);
        return true;
    };
    module.stop = [](void*, GameSession& world) noexcept {
        world.m_sessionPlayers = nullptr;
    };
    return session.RegisterModule("players", StateModule(m_roster)) == SessionModuleResult::Ok &&
           session.RegisterModule("actions", std::move(module)) == SessionModuleResult::Ok;
}

void SessionPlayers::SetRaces(std::shared_ptr<const luminumbra::game::RaceBodies> races) {
    m_races = std::move(races);
    m_actions.SetRaces(m_races);
}

std::string SessionPlayers::Admit(std::string_view requested) const {
    return m_races ? m_races->Admit(requested) : std::string{};
}

void SessionPlayers::SetHostCharacter(std::string character) {
    m_host_character = std::move(character);
}

bool SessionPlayers::AdoptHost(GameSession& session,
                               std::vector<World::PlayerAvatar>& avatars,
                               std::size_t own,
                               const SessionRecord* abandoned) {
    const auto plan = session.BodyPlan();
    if (!m_roster.entries().empty() || m_actions.HasItems() || avatars.size() < own ||
        avatars.size() > Net::kMaxSessionPlayers || !plan || plan->avatars.size() != avatars.size())
        return false;
    // Build the replacement privately. A refused roster must not publish any
    // recovered slots or leave them available to a second adoption attempt.
    auto staged = *this;
    SessionActions recovered;
    if (abandoned) {
        World::SessionRoster previous;
        if (!previous.Restore(abandoned->roster) || !BodiesMatch(session, previous) ||
            !recovered.RestoreSaved(abandoned->actions) || !recovered.OwnersFit(previous) ||
            !recovered.ItemsFit(session)) {
            return false;
        }
        staged.m_actions.m_waiting = std::move(recovered.m_waiting);
    }
    Net::SessionTickRecord record;
    record.tick = session.GetSimulationTickCount() + 1;
    for (std::size_t i = 0; i < avatars.size(); ++i) {
        const auto& key = plan->avatars.at(i);
        const auto player = i + 1;
        if ((i < own && key != World::SessionBodyKey(player)) ||
            !staged.m_roster.Adopt(player,
                                   static_cast<std::uint32_t>(i),
                                   key,
                                   i < own ? Admit(m_host_character) : std::string{})) {
            return false;
        }
        const auto* hands = recovered.Find(key.id);
        if (i >= own) {
            // Give the old visitor a temporary name for the usual departure path.
            if (hands) {
                staged.m_actions.m_players.emplace(player, *hands);
            }
            record.events.push_back({Net::SessionEventKind::Depart, player, 0, {}});
        } else if (hands) {
            // This body stays. Its previous input history cannot follow it.
            for (const auto& slot : hands->items) {
                if (slot) {
                    staged.m_actions.QueueDrop(*slot, avatars.at(i).position);
                }
            }
        }
    }
    if (!record.events.empty()) {
        if (!staged.Change(session, avatars, record, false)) {
            return false;
        }
    } else {
        session.ConfigureOwnerContinuation(
            avatars, static_cast<std::uint32_t>(avatars.size()), false, false);
    }
    m_actions = std::move(staged.m_actions);
    m_roster = std::move(staged.m_roster);
    // Players that join get the next numbers. None may find the pack or wounds of somebody from
    // before.
    if (auto* const packs = session.Packs()) {
        const auto position =
            avatars.empty() ? session.GetMetadata().spawnPoint : avatars.front().position;
        std::vector<std::uint64_t> strangers;
        for (const auto& pack : packs->All()) {
            if (!m_roster.Find(pack.body)) {
                strangers.push_back(pack.body);
            }
        }
        for (const auto body : strangers) {
            packs->PutDown(body, position);
        }
    }
    if (auto* const health = session.Health()) {
        std::vector<std::uint64_t> strangers;
        for (const auto& person : health->All()) {
            if (!m_roster.Find(person.key.id)) {
                strangers.push_back(person.key.id);
            }
        }
        for (const auto body : strangers) {
            health->Forget(body);
        }
    }
    return true;
}

bool SessionPlayers::BodiesMatch(GameSession& session, const World::SessionRoster& roster) {
    const auto plan = session.BodyPlan();
    const auto& entries = roster.entries();
    return plan && plan->avatars.size() == entries.size() &&
           session.BodyRoster().size() == entries.size() &&
           std::ranges::all_of(entries, [&](const auto& entry) {
               const auto* body = session.BodyRoster().Find(entry.body);
               return entry.avatar < plan->avatars.size() &&
                      entry.body == World::SessionBodyKey(entry.player) &&
                      plan->avatars.at(entry.avatar) == entry.body && body &&
                      (entry.epoch == 0 ? !entry.suspended && entry.player == entry.avatar + 1
                                        : body->ledger.state().session_epoch == entry.epoch);
           });
}

bool SessionPlayers::CheckCharacters(const World::SessionRoster& roster, std::string& error) const {
    for (const auto& entry : roster.entries()) {
        // A roster from before races has no character. A recorded choice must still be playable.
        if (entry.character.empty() || (m_races && m_races->Find(entry.character).selectable))
            continue;
        error = "Player " + std::to_string(entry.player) + " has race '" + entry.character +
                "', which is not selectable in this world.";
        return false;
    }
    return true;
}

bool SessionPlayers::AdoptSaved(GameSession& session,
                                const std::vector<World::PlayerAvatar>& avatars,
                                const SessionRecord& record,
                                std::string& error) {
    World::SessionRoster roster;
    auto actions = m_actions;
    const auto& members = record.members.members;
    const auto fits = [&] {
        const auto& entries = roster.entries();
        if (entries.size() != avatars.size() || entries.size() != record.own + members.size())
            return false;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const auto& entry = entries[i];
            if (entry.body != World::SessionBodyKey(entry.player))
                return false;
            if (i < record.own) {
                if (entry.player != i + 1 || entry.avatar != i || entry.epoch != 0 ||
                    entry.suspended)
                    return false;
                continue;
            }
            const auto& member = members[i - record.own];
            if (entry.player != member.player || entry.epoch != member.epoch ||
                entry.suspended != member.suspended)
                return false;
        }
        return BodiesMatch(session, roster);
    };
    if (!m_roster.entries().empty() || m_actions.HasItems() || !roster.Restore(record.roster) ||
        !actions.RestoreSaved(record.actions) || !actions.OwnersFit(roster) ||
        !actions.ItemsFit(session) || !fits()) {
        error = "The saved session players do not belong to the bodies of this world.";
        return false;
    }
    if (!CheckCharacters(roster, error))
        return false;
    m_roster = std::move(roster);
    m_actions = std::move(actions);
    session.ConfigureOwnerContinuation(
        avatars, static_cast<std::uint32_t>(avatars.size()), false, false);
    return true;
}

void SessionPlayers::Save(SessionRecord& record) const {
    m_roster.Capture(record.roster);
    m_actions.Capture(record.actions);
}

bool SessionPlayers::BindRestored(GameSession& session, std::string& error) {
    const auto& entries = m_roster.entries();
    if (!CheckCharacters(m_roster, error))
        return false;
    if (!BodiesMatch(session, m_roster)) {
        error = "The restored bodies do not belong to the restored players.";
        return false;
    }
    if (!m_actions.OwnersFit(m_roster) || !m_actions.ItemsFit(session)) {
        error = "A restored player carries an invalid or duplicate item.";
        return false;
    }
    for (const auto& entry : entries) {
        const auto* participant = session.FindBodyParticipant(entry.body);
        if (!participant || !m_policy ||
            (participant->biped ? participant->biped != m_policy
                                : !session.ComposeBiped(entry.body, m_policy))) {
            error = "A restored body does not fit its policy.";
            return false;
        }
    }
    return entries.empty() || session.CheckRestoredBodies(error);
}

bool SessionPlayers::Change(GameSession& session,
                            std::vector<World::PlayerAvatar>& avatars,
                            const Net::SessionTickRecord& record,
                            bool retry_drops) {
    luminumbra::body::BodyOwnerChange change;
    World::SessionRoster next;
    std::string error;
    if (avatars.size() != m_roster.entries().size() || !m_roster.Plan(record, change, next))
        return false;
    if (!CheckCharacters(next, error)) {
        LUMINUMBRA_CORE_ERROR("Session players refused at tick {}: {}", record.tick, error);
        return false;
    }
    std::map<std::uint64_t, GroundObject> released;
    std::vector<World::PlayerAvatar> projected;
    projected.reserve(change.order.size());
    if (!session.ChangeBodyOwners(change, m_policy, released, error)) {
        LUMINUMBRA_CORE_ERROR("Session players refused at tick {}: {}", record.tick, error);
        return false;
    }
    // Only an accepted tick retries older drops, ahead of any new departures.
    if (retry_drops) {
        m_actions.RetryDrops(session);
    }
    for (const auto& key : change.order)
        projected.push_back(
            World::ProjectBodyAvatar(static_cast<std::uint32_t>(projected.size()),
                                     session.BodyRoster().Find(key)->ledger.state()));
    auto* const health = session.Health();
    for (const auto& event : record.events) {
        if (event.kind != Net::SessionEventKind::Depart) {
            continue;
        }
        // Plan verified each departing owner. The old avatar order is still intact.
        const auto& entry = *m_roster.Find(event.player);
        const auto grip = released.find(entry.body.id);
        const bool lose = health && health->Leave(entry.body);
        m_actions.Depart(session,
                         entry,
                         avatars.at(entry.avatar).position,
                         grip == released.end() ? nullptr : &grip->second,
                         lose);
        if (health) {
            health->Forget(entry.body.id);
        }
    }
    avatars = std::move(projected);
    m_roster = std::move(next);
    WaitForTheAbsent(session);
    session.ConfigureOwnerContinuation(
        avatars, static_cast<std::uint32_t>(avatars.size()), false, false);
    return true;
}

void SessionPlayers::WaitForTheAbsent(GameSession& session) const {
    if (auto* const health = session.Health()) {
        for (const auto& entry : m_roster.entries()) {
            health->Suspend(session, entry.body, entry.suspended);
            if (entry.suspended) {
                session.CancelHandRequests(entry.body);
                if (auto* const props = session.Props()) {
                    props->Drop(entry.body.id);
                }
            }
        }
    }
}

bool SessionPlayers::Apply(GameSession& session,
                           std::vector<World::PlayerAvatar>& avatars,
                           const Net::SessionTickRecord& record) {
    const GameSession::PlantCollisionScope admission(session);
    if (record.tick != session.GetSimulationTickCount() + 1 || !session.PreparePlantCollisions()) {
        return false;
    }
    if (record.events.empty()) {
        m_actions.RetryDrops(session);
    } else if (!Change(session, avatars, record, true)) {
        return false;
    }
    m_actions.Begin();
    for (const auto& input : record.inputs) {
        if (input.player == kSessionCommandPlayer) {
            if (input.bytes.size() <= kCommandHeader ||
                input.bytes[0] != static_cast<std::uint8_t>(SessionInputKind::Command) ||
                input.bytes[1] > static_cast<std::uint8_t>(Commands::Permission::Modify) ||
                input.bytes[2] > static_cast<std::uint8_t>(Commands::EntryPoint::Headless))
                return false;
            const std::string line(input.bytes.begin() + kCommandHeader, input.bytes.end());
            // A refusal is the same in every world, so the result does not matter here.
            (void)session.SubmitCommand(line,
                                        {static_cast<Commands::EntryPoint>(input.bytes[2]),
                                         Commands::Authority::Authoritative,
                                         static_cast<Commands::Permission>(input.bytes[1])});
            continue;
        }
        const auto* entry = m_roster.Find(input.player);
        if (!entry || entry->suspended)
            return false;
        // Refused commands are refused in every world, and the body then follows the rules
        // for missing input.
        std::span<const std::uint8_t> bytes = input.bytes;
        if (const auto split = SplitSessionActionInput(bytes); split.envelope) {
            if (split.action)
                m_actions.Apply(session,
                                avatars,
                                m_roster,
                                input.player,
                                record.tick,
                                *split.action,
                                split.guard ? &*split.guard : nullptr);
            bytes = split.body;
            if (bytes.empty())
                continue;
        }
        (void)AdmitSessionInput(session, entry->body, record.tick, bytes);
    }
    if (auto* const hunters = session.Hunters()) {
        // The body of a player who lost the connection stays, but no animal goes for it.
        std::vector<luminumbra::body::BodyKey> absent;
        for (const auto& entry : m_roster.entries())
            if (entry.suspended)
                absent.push_back(entry.body);
        hunters->SetAbsent(std::move(absent));
    }
    WaitForTheAbsent(session);
    LayDownGear(session, avatars);
    return true;
}

// The body itself lets go inside the tick, see BodyHealth.h.
void SessionPlayers::LayDownGear(GameSession& session,
                                 std::span<const World::PlayerAvatar> avatars) {
    const auto* const health = session.Health();
    if (!health)
        return;
    for (const auto& entry : m_roster.entries()) {
        const auto* person = health->Find(entry.body.id);
        if (!entry.suspended && person && person->key == entry.body &&
            person->health.gear == DeathGear::Landing && entry.avatar < avatars.size())
            m_actions.LayDown(session,
                              entry.player,
                              avatars[entry.avatar].position,
                              person->health.cost == DeathCost::Lose);
    }
}

std::optional<std::uint64_t> SessionPlayers::Hash(GameSession& session) const {
    return Hash(session, nullptr);
}

std::optional<std::uint64_t> SessionPlayers::Hash(GameSession& session,
                                                  Persistence::AuthorityHashWork* work) const {
    // The check is a binary digest: the saved text hashes keep their bytes, but nothing here
    // formats state as text, because this runs on the host every kHashTicks ticks.
    const auto world = session.CaptureSessionDigest(work);
    std::string avatars, players, actions;
    if (!world || !session.CaptureOwnerContinuation(avatars))
        return std::nullopt;
    m_roster.Capture(players);
    m_actions.Capture(actions);
    Core::SessionDigest digest;
    digest.Label("session3");
    digest.U64(*world);
    digest.Label("avatars");
    digest.String(avatars);
    digest.Label("players");
    digest.String(players);
    digest.Label("actions");
    digest.String(actions);
    if (work) {
        work->digested_elements += avatars.size() + players.size() + actions.size();
        work->digest_bytes += digest.Length();
    }
    return digest.Finish();
}

bool FindSessionSpawn(GameSession& session,
                      std::span<const World::PlayerAvatar> avatars,
                      std::span<const Vec3> taken,
                      Vec3& anchor) {
    constexpr std::uint32_t kPlaces = 8;
    constexpr int kSide = CHUNK_SIZE_X + 1;
    constexpr float kClearance = 1.5f;
    constexpr float kStandingEye = 1.8f * 0.95f;
    constexpr float kLift = 0.05f;
    static_assert(CHUNK_SIZE_X == CHUNK_SIZE_Z);
    const auto* world = session.GetWorldSystem();
    if (!world || avatars.size() + taken.size() >= Systems::PhysicsSystem::kSimulationOwnerBudget)
        return false;
    const GameSession::PlantCollisionScope admission(session);
    if (!session.PreparePlantCollisions())
        return false;
    std::string refused;
    const Vec3 centre =
        avatars.empty() ? session.GetMetadata().spawnPoint : avatars.front().position;
    std::array<float, static_cast<std::size_t>(kSide) * kSide> heights{};
    for (std::uint32_t place = 1; place <= kPlaces; ++place) {
        const Vec3 offset = World::DeterministicAvatarSpawnOffset(
            static_cast<std::uint32_t>(avatars.size() + taken.size()) + place);
        World::PlayerAvatar avatar;
        avatar.position = {centre.x + offset.x, centre.y, centre.z + offset.z};
        const auto column = Systems::SHIELD_WorldSystem::world_to_chunk_coords(avatar.position);
        // The heights that the collision of the next tick is built from, edits included.
        if (!world->sample_simulation_collision(column.x, column.z, heights))
            continue;
        const auto cell = [](float value, int chunk) {
            const float local = std::floor(value) - static_cast<float>(chunk * CHUNK_SIZE_X);
            return static_cast<std::size_t>(std::clamp(local, 0.0f, CHUNK_SIZE_X - 1.0f));
        };
        const auto at =
            cell(avatar.position.z, column.z) * kSide + cell(avatar.position.x, column.x);
        const float ground =
            std::max({heights[at], heights[at + 1], heights[at + kSide], heights[at + kSide + 1]});
        avatar.position.y = ground;
        const auto chunk = world->find_streamed_chunk(
            Systems::SHIELD_WorldSystem::world_to_chunk_coords(avatar.position));
        if (!chunk || chunk->get_state() != ChunkState::Ready || !chunk->has_collision.load())
            continue;
        // Feet and head must be free of kit rocks.
        const auto blocked = [&](float above) {
            return World::RockBlocks(*world, avatar.position + Vec3(0.0f, above, 0.0f), 0.6f);
        };
        if (blocked(0.0f) || blocked(kClearance))
            continue;
        const auto is_near = [&](const Vec3& other) {
            const float dx = other.x - avatar.position.x;
            const float dz = other.z - avatar.position.z;
            return dx * dx + dz * dz < 1.0f;
        };
        if (std::ranges::any_of(avatars, is_near, &World::PlayerAvatar::position) ||
            std::ranges::any_of(taken, is_near))
            continue;
        const Vec3 eye = avatar.position + Vec3(0.0f, kLift + kStandingEye, 0.0f);
        if (!session.ProbeBodySpawn(eye, refused))
            continue;
        anchor = eye;
        return true;
    }
    return false;
}

WorldSessionHost::WorldSessionHost(GameSession& session,
                                   std::vector<World::PlayerAvatar>& avatars,
                                   SessionPlayers& players,
                                   Net::SessionJoinLimits limits)
    : WorldSessionHost(session, avatars, players, limits, avatars.size(), std::nullopt, {}) {}

WorldSessionHost::WorldSessionHost(GameSession& session,
                                   std::vector<World::PlayerAvatar>& avatars,
                                   SessionPlayers& players,
                                   Net::SessionJoinLimits limits,
                                   std::size_t own,
                                   std::optional<Net::SessionCredential> secret,
                                   Net::SessionSavedMembers saved)
    : m_session(session)
    , m_avatars(avatars)
    , m_players(players)
    , m_fingerprint(RuntimeCheckpoint::Fingerprint(session))
    , m_source(session, {.bytes = limits.checkpoint_bytes})
    , m_join(HostConfig(session, m_fingerprint, own, limits, secret, std::move(saved)),
             {.checkpoint = [this](Net::JoinCheckpoint& out) { return m_source.Poll(out); },
              .spawn =
                  [this](std::uint64_t player, std::vector<std::uint8_t>& bytes) {
                      World::SessionSpawn spawn{.body = World::SessionBodyKey(player)};
                      spawn.character = m_players.Admit(m_join.RequestedCharacter(player));
                      if (!FindSessionSpawn(m_session, m_avatars, m_taken, spawn.anchor))
                          return false;
                      m_taken.push_back(spawn.anchor);
                      bytes = World::EncodeSessionSpawn(spawn);
                      return true;
                  }}) {
    const Net::SecretWiper wiper(secret);
}

void WorldSessionHost::Move(std::size_t avatar, float x, float z) {
    if (!m_players.roster().Find(avatar + 1))
        return;
    const auto found =
        std::ranges::find(m_moves, avatar, &std::pair<std::size_t, glm::vec2>::first);
    if (found == m_moves.end())
        m_moves.emplace_back(avatar, glm::vec2(x, z));
    else
        found->second = glm::vec2(x, z);
}

Commands::Result WorldSessionHost::Submit(std::string_view line,
                                          Commands::Permission permission,
                                          Commands::EntryPoint entry) {
    auto bytes = EncodeSessionCommand(line, permission, entry);
    if (bytes.empty())
        return {Commands::Status::InvalidInput, "Command does not fit into a session tick"};
    if (m_commands.size() >= kMaxQueuedCommands)
        return {Commands::Status::Unavailable, "Too many session commands are waiting"};
    m_commands.push_back(std::move(bytes));
    return {Commands::Status::Queued, "Queued for every world of the session"};
}

bool WorldSessionHost::Open() {
    if (m_open)
        return m_applied;
    // Poll may capture a checkpoint and BeginTick may choose spawn anchors. Guests
    // enter the same tick through Apply before consuming those anchors.
    const GameSession::PlantCollisionScope admission(m_session);
    if (!m_session.PreparePlantCollisions())
        return false;
    m_join.Poll();
    m_taken.clear();
    std::vector<Net::SessionInput> inputs;
    const auto& plan = m_session.BodyPlan();
    for (const auto& [avatar, wish] : m_moves) {
        const auto player = static_cast<std::uint64_t>(avatar) + 1;
        const auto* body = m_session.BodyRoster().Find(m_players.roster().Find(player)->body);
        luminumbra::body::BodyIntentV1 command;
        if (body &&
            luminumbra::ai::SealLocalInput(*plan->profile,
                                           body->ledger.state(),
                                           SessionWalkInput(body->ledger.state(), wish.x, wish.y),
                                           command) == luminumbra::ai::WishStatus::Ready)
            inputs.push_back({.player = player, .bytes = EncodeSessionIntents({&command, 1})});
    }
    if (!m_commands.empty()) {
        inputs.push_back({.player = kSessionCommandPlayer, .bytes = std::move(m_commands.front())});
        m_commands.pop_front();
    }
    const auto& record = m_join.BeginTick(inputs);
    m_open = true;
    m_applied = m_players.Apply(m_session, m_avatars, record);
    return m_applied;
}

void WorldSessionHost::Close() {
    if (!m_open)
        return;
    m_open = false;
    std::optional<std::uint64_t> hash;
    if (m_session.GetSimulationTickCount() % kHashTicks == 0)
        hash = m_players.Hash(m_session);
    if (hash && on_hash)
        on_hash(m_session.GetSimulationTickCount(), *hash);
    m_join.EndTick(hash);
}

} // namespace Luminumbra::world
