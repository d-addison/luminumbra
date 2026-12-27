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
#include "../world/BodyPacks.h"
#include "../world/Chunk.h"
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
    return session.RegisterModule("players", StateModule(m_roster)) == SessionModuleResult::Ok &&
           session.RegisterModule("actions", StateModule(m_actions)) == SessionModuleResult::Ok;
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
                               std::size_t own) {
    const auto plan = session.BodyPlan();
    if (!m_roster.entries().empty() || avatars.size() < own ||
        avatars.size() > Net::kMaxSessionPlayers || !plan || plan->avatars.size() != avatars.size())
        return false;
    Net::SessionTickRecord record;
    record.tick = session.GetSimulationTickCount() + 1;
    for (std::size_t i = 0; i < avatars.size(); ++i) {
        // A later avatar only needs a name until it departs below.
        if (!m_roster.Adopt(i + 1,
                            static_cast<std::uint32_t>(i),
                            plan->avatars[i],
                            i < own ? Admit(m_host_character) : std::string{}) ||
            (i < own && plan->avatars[i] != World::SessionBodyKey(i + 1)))
            return false;
        if (i >= own)
            record.events.push_back({Net::SessionEventKind::Depart, i + 1, 0, {}});
    }
    if (!record.events.empty()) {
        if (!Change(session, avatars, record))
            return false;
    } else {
        session.ConfigureOwnerContinuation(
            avatars, static_cast<std::uint32_t>(avatars.size()), false, false);
    }
    // Players that join get the next numbers. None may find the pack of somebody from before.
    if (auto* const packs = session.Packs(); packs && !avatars.empty()) {
        std::vector<std::uint64_t> strangers;
        for (const auto& pack : packs->All())
            if (std::ranges::none_of(m_roster.entries(),
                                     [&](const auto& entry) { return entry.body.id == pack.body; }))
                strangers.push_back(pack.body);
        for (const auto body : strangers)
            packs->PutDown(body, avatars.front().position);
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
               return plan->avatars[entry.avatar] == entry.body && body &&
                      (entry.epoch == 0 || body->ledger.state().session_epoch == entry.epoch);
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
    if (!m_roster.entries().empty() || !roster.Restore(record.roster) ||
        !actions.RestoreSaved(record.actions) || actions.ItemsAreElsewhere(session) || !fits()) {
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
    if (m_actions.ItemsAreElsewhere(session)) {
        error = "A restored player carries an item that is also somewhere else.";
        return false;
    }
    for (const auto& entry : entries) {
        if (!session.ComposeBiped(entry.body, m_policy)) {
            error = "A restored body does not fit its policy.";
            return false;
        }
    }
    return entries.empty() || session.CheckRestoredBodies(error);
}

bool SessionPlayers::Change(GameSession& session,
                            std::vector<World::PlayerAvatar>& avatars,
                            const Net::SessionTickRecord& record) {
    luminumbra::body::BodyOwnerChange change;
    World::SessionRoster next;
    std::string error;
    if (avatars.size() != m_roster.entries().size() || !m_roster.Plan(record, change, next))
        return false;
    if (!CheckCharacters(next, error)) {
        LUMINUMBRA_CORE_ERROR("Session players refused at tick {}: {}", record.tick, error);
        return false;
    }
    std::vector<std::pair<std::uint64_t, Vec3>> departed;
    std::vector<std::pair<std::uint64_t, Vec3>> gone;
    // In the hands of those whose place expired. Whoever leaves by choice lets go of theirs.
    std::vector<std::pair<std::uint64_t, Luminumbra::world::GroundObject>> held;
    for (const auto& event : record.events) {
        const auto* entry = m_roster.Find(event.player);
        if (event.kind == Net::SessionEventKind::Depart && entry &&
            entry->avatar < avatars.size()) {
            departed.emplace_back(event.player, avatars[entry->avatar].position);
            gone.emplace_back(entry->body.id, avatars[entry->avatar].position);
            // A body found in a save has no epoch: its player had no place any more.
            if (!entry->suspended && entry->epoch != 0)
                continue;
            for (const auto& item : session.BodyCustody())
                if (item.object.parent == entry->body && item.retained)
                    held.emplace_back(entry->body.id, *item.retained);
            if (const auto* hands = m_actions.Find(event.player))
                for (const auto& item : hands->items)
                    if (item)
                        held.emplace_back(entry->body.id, *item);
        }
    }
    std::vector<World::PlayerAvatar> projected;
    projected.reserve(change.order.size());
    if (!session.ChangeBodyOwners(change, m_policy, error)) {
        LUMINUMBRA_CORE_ERROR("Session players refused at tick {}: {}", record.tick, error);
        return false;
    }
    for (const auto& key : change.order)
        projected.push_back(
            World::ProjectBodyAvatar(static_cast<std::uint32_t>(projected.size()),
                                     session.BodyRoster().Find(key)->ledger.state()));
    avatars = std::move(projected);
    m_roster = std::move(next);
    for (const auto& [player, position] : departed)
        m_actions.Depart(session, player, position);
    if (auto* const packs = session.Packs())
        for (const auto& [body, item] : held)
            packs->Collect(body, item);
    for (const auto& [body, position] : gone) {
        if (auto* const props = session.Props())
            props->Drop(body);
        if (auto* const packs = session.Packs())
            packs->PutDown(body, position);
    }
    session.ConfigureOwnerContinuation(
        avatars, static_cast<std::uint32_t>(avatars.size()), false, false);
    return true;
}

bool SessionPlayers::Apply(GameSession& session,
                           std::vector<World::PlayerAvatar>& avatars,
                           const Net::SessionTickRecord& record) {
    if (record.tick != session.GetSimulationTickCount() + 1 ||
        (!record.events.empty() && !Change(session, avatars, record)))
        return false;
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
        SessionAction action;
        if (!bytes.empty() && bytes[0] == static_cast<std::uint8_t>(SessionInputKind::Action)) {
            const auto length = std::min(kSessionActionBytes, bytes.size() - 1);
            if (DecodeSessionAction(bytes.subspan(1, length), action))
                m_actions.Apply(session, avatars, m_roster, input.player, record.tick, action);
            bytes = bytes.subspan(1 + length);
            if (bytes.empty())
                continue;
        }
        (void)AdmitSessionInput(session, entry->body, record.tick, bytes);
    }
    return true;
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
