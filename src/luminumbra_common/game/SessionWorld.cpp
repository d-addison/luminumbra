#include "SessionWorld.h"

#include "../core/IntegerPrimitives.h"
#include "../persistence/WorldPersistenceRoundtrip.h"
#include "../persistence/WorldSaveService.h"
#include "../systems/PhysicsSystem.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "../world/Chunk.h"
#include "../world/TerrainSpawn.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace Luminumbra::world {
namespace {

std::string RegistrationRefusal(SessionModuleResult result) {
    using Result = SessionModuleResult;
    switch (result) {
        case Result::Busy:
            return "cannot load while the session is busy";
        case Result::DuplicateModule:
            return "has the id of a module that is already loaded";
        case Result::InvalidTask:
        case Result::DuplicateTask:
            return "has a task that is not valid or already exists";
        case Result::UnknownPhase:
            return "has a task in a phase that does not exist";
        case Result::MissingDependency:
        case Result::LaterPhaseDependency:
        case Result::Cycle:
            return "has a task with an 'after' or 'before' that cannot be met";
        case Result::InvalidCommand:
            return "has a command that is not valid or already exists";
        case Result::InvalidComponent:
        case Result::DuplicateComponent:
            return "has a component that is not valid or already exists";
        case Result::LimitExceeded:
            return "goes over a limit of the session";
        default:
            return "cannot be registered (result " + std::to_string(static_cast<int>(result)) + ")";
    }
}
enum class InputKind : std::uint8_t {
    Move = 1,
    Command = 2,
};
constexpr std::size_t kMoveBytes = 5;
constexpr std::size_t kCommandHeader = 3;
// A gentle walk, as in ServerWorldRunner::SetAvatarMove.
constexpr float kWalkSpeed = 4.0f;
constexpr float kMoveScale = 32767.0f;

// Input comes from other players. Anything malformed means no movement, in every world.
glm::vec2 DecodeMove(std::span<const std::uint8_t> bytes) {
    if (bytes.size() != kMoveBytes || bytes[0] != static_cast<std::uint8_t>(InputKind::Move))
        return glm::vec2(0.0f);
    const auto axis = [&](std::size_t at) {
        const auto bits = static_cast<std::uint16_t>(bytes[at] | (bytes[at + 1] << 8));
        return static_cast<float>(static_cast<std::int16_t>(bits)) / kMoveScale;
    };
    glm::vec2 move(axis(1), axis(3));
    const float length = std::sqrt(move.x * move.x + move.y * move.y);
    if (length > 1.0f)
        move /= length;
    return move * kWalkSpeed;
}

SessionModule RosterModule(World::SessionRoster& roster) {
    SessionModule module;
    module.checkpoint =
        SessionModuleState{.version = World::SessionRoster::kStateVersion,
                           .max_bytes = World::SessionRoster::kMaxStateBytes,
                           .state = &roster,
                           .capture =
                               [](const void* state, std::string& bytes) {
                                   static_cast<const World::SessionRoster*>(state)->Capture(bytes);
                                   return true;
                               },
                           .restore =
                               [](void* state, std::string_view bytes) {
                                   return static_cast<World::SessionRoster*>(state)->Restore(bytes);
                               }};
    return module;
}

Net::SessionJoinHostConfig HostConfig(const GameSession& session,
                                      std::uint64_t fingerprint,
                                      std::size_t own,
                                      Net::SessionJoinLimits limits) {
    // The commands take one place in the records.
    limits.players = std::min(limits.players + 1, Net::kMaxSessionPlayers);
    return {.fingerprint = fingerprint,
            .rock_kit = session.RockKitDigest(),
            .packages = session.PackageIdentities(),
            .first_player = kSessionCommandPlayer + 1,
            .host_players = own + 1,
            .completed_tick = session.GetSimulationTickCount(),
            .limits = limits};
}
} // namespace

std::vector<std::uint8_t> EncodeSessionMove(float x, float z) {
    std::vector<std::uint8_t> bytes{static_cast<std::uint8_t>(InputKind::Move)};
    for (const float value : {x, z}) {
        const float clamped = std::isfinite(value) ? std::clamp(value, -1.0f, 1.0f) : 0.0f;
        const auto bits = static_cast<std::uint16_t>(
            static_cast<std::int16_t>(std::lround(clamped * kMoveScale)));
        bytes.push_back(static_cast<std::uint8_t>(bits & 0xFFu));
        bytes.push_back(static_cast<std::uint8_t>(bits >> 8));
    }
    return bytes;
}

std::vector<std::uint8_t> EncodeSessionCommand(std::string_view line,
                                               Commands::Permission permission,
                                               Commands::EntryPoint entry) {
    if (line.empty() || line.size() > Net::kMaxSessionInputBytes - kCommandHeader)
        return {};
    std::vector<std::uint8_t> bytes{static_cast<std::uint8_t>(InputKind::Command),
                                    static_cast<std::uint8_t>(permission),
                                    static_cast<std::uint8_t>(entry)};
    bytes.insert(bytes.end(), line.begin(), line.end());
    return bytes;
}

bool RegisterScriptPackages(GameSession& session,
                            const ScriptPackages& packages,
                            std::string& error) {
    const auto modules = packages.modules();
    for (std::size_t index = 0; index < modules.size(); ++index) {
        ScriptModule& module = *modules[index];
        const auto result = session.RegisterModule(module.id(), module.Module());
        if (result == SessionModuleResult::Ok) {
            continue;
        }
        error = "package '" + module.id() + "' " + RegistrationRefusal(result);
        while (index-- > 0) {
            (void)session.UnregisterModule(modules[index]->id());
        }
        return false;
    }
    error.clear();
    return true;
}

bool SessionPlayers::Register(GameSession& session) {
    return session.RegisterModule("players", RosterModule(m_roster)) == SessionModuleResult::Ok;
}

bool SessionPlayers::AdoptHost(GameSession& session,
                               std::vector<World::PlayerAvatar>& avatars,
                               std::size_t own) {
    if (!m_roster.entries().empty() || avatars.size() < own ||
        avatars.size() > Net::kMaxSessionPlayers)
        return false;
    Net::SessionTickRecord record;
    record.tick = session.GetSimulationTickCount() + 1;
    for (std::size_t i = 0; i < avatars.size(); ++i) {
        if (!m_roster.Adopt(i + 1, static_cast<std::uint32_t>(i)))
            return false;
        if (i >= own)
            record.events.push_back({Net::SessionEventKind::Depart, i + 1, 0, {}});
    }
    if (!m_roster.Apply(record, avatars, *session.GetPhysicsSystem()))
        return false;
    session.ConfigureOwnerContinuation(
        avatars, static_cast<std::uint32_t>(avatars.size()), false, false);
    return true;
}

bool SessionPlayers::Apply(GameSession& session,
                           std::vector<World::PlayerAvatar>& avatars,
                           const Net::SessionTickRecord& record) {
    auto& physics = *session.GetPhysicsSystem();
    if (record.tick != session.GetSimulationTickCount() + 1 ||
        !m_roster.Apply(record, avatars, physics))
        return false;
    if (!record.events.empty())
        session.ConfigureOwnerContinuation(
            avatars, static_cast<std::uint32_t>(avatars.size()), false, false);
    for (const auto& entry : m_roster.entries())
        physics.set_avatar_wish_velocity(entry.avatar, glm::vec2(0.0f));
    for (const auto& input : record.inputs) {
        if (input.player == kSessionCommandPlayer) {
            if (input.bytes.size() <= kCommandHeader ||
                input.bytes[0] != static_cast<std::uint8_t>(InputKind::Command) ||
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
        physics.set_avatar_wish_velocity(entry->avatar, DecodeMove(input.bytes));
    }
    return true;
}

std::optional<std::uint64_t> SessionPlayers::Hash(GameSession& session) const {
    const auto world =
        session.CaptureAuthorityHashes({}, Persistence::AuthorityCaptureParts::Composite);
    std::string avatars, players;
    if (!world.capture || !session.CaptureOwnerContinuation(avatars))
        return std::nullopt;
    m_roster.Capture(players);
    const std::string text =
        world.capture->composite + Persistence::StableChecksum(avatars) + players;
    return Core::Fnv1a64(text.data(), text.size(), Core::kFnv1a64StandardBasis);
}

bool FindSessionSpawn(GameSession& session,
                      std::span<const World::PlayerAvatar> avatars,
                      std::vector<std::uint8_t>& spawn) {
    constexpr std::uint32_t kPlaces = 8;
    constexpr int kSide = CHUNK_SIZE_X + 1;
    constexpr float kClearance = 1.5f;
    static_assert(CHUNK_SIZE_X == CHUNK_SIZE_Z);
    const auto* world = session.GetWorldSystem();
    if (!world || avatars.size() >= Systems::PhysicsSystem::kSimulationOwnerBudget)
        return false;
    const Vec3 centre =
        avatars.empty() ? session.GetMetadata().spawnPoint : avatars.front().position;
    std::array<float, static_cast<std::size_t>(kSide) * kSide> heights{};
    for (std::uint32_t place = 1; place <= kPlaces; ++place) {
        const Vec3 offset = World::DeterministicAvatarSpawnOffset(
            static_cast<std::uint32_t>(avatars.size()) + place);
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
        // Both the standing place and the drop onto it must be free of kit rocks.
        const auto blocked = [&](float above) {
            return World::RockBlocks(*world, avatar.position + Vec3(0.0f, above, 0.0f), 0.6f);
        };
        if (blocked(0.0f) || blocked(kClearance))
            continue;
        avatar.position.y += kClearance;
        const bool taken = std::ranges::any_of(avatars, [&](const World::PlayerAvatar& other) {
            const float dx = other.position.x - avatar.position.x;
            const float dz = other.position.z - avatar.position.z;
            return dx * dx + dz * dz < 1.0f;
        });
        if (taken)
            continue;
        spawn = World::EncodeAvatarSpawn(avatar);
        return true;
    }
    return false;
}

WorldSessionHost::WorldSessionHost(GameSession& session,
                                   std::vector<World::PlayerAvatar>& avatars,
                                   SessionPlayers& players,
                                   Net::SessionJoinLimits limits)
    : m_session(session)
    , m_avatars(avatars)
    , m_players(players)
    , m_fingerprint(RuntimeCheckpoint::Fingerprint(session))
    , m_source(session, {.bytes = limits.checkpoint_bytes})
    , m_join(HostConfig(session, m_fingerprint, avatars.size(), limits),
             {.checkpoint = [this](Net::JoinCheckpoint& out) { return m_source.Poll(out); },
              .spawn =
                  [this](std::uint64_t, std::vector<std::uint8_t>& spawn) {
                      return FindSessionSpawn(m_session, m_avatars, spawn);
                  }}) {}

void WorldSessionHost::Move(std::size_t avatar, float x, float z) {
    if (!m_players.roster().Find(avatar + 1))
        return;
    const auto player = static_cast<std::uint64_t>(avatar) + 1;
    auto found = std::ranges::find(m_moves, player, &Net::SessionInput::player);
    if (found == m_moves.end())
        found = m_moves.insert(found, {.player = player, .bytes = {}});
    found->bytes = EncodeSessionMove(x, z);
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
    auto inputs = m_moves;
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
