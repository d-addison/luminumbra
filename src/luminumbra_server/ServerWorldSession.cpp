// The session side of ServerWorldRunner: hosting players, and following a host.

#include "BalancedBodies.h"
#include "HostSecret.h"
#include "ServerWorldRunner.h"

#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/StepMarker.h"
#include "luminumbra_common/game/SessionWorld.h"
#include "luminumbra_common/net/SessionProof.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"
#include "luminumbra_common/persistence/SavedJsonAdmission.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <chrono>
#include <exception>
#include <filesystem>
#include <system_error>
#include <thread>
#include <utility>

namespace Luminumbra::Server {

struct ServerWorldRunner::SessionParts {
    world::SessionPlayers players;
    std::unique_ptr<world::RestoredCheckpointWorld> restored;
    std::unique_ptr<world::WorldSessionHost> host;
};

bool ServerWorldRunner::LoadPackages() {
    // The session is new, so nothing uses an earlier set of packages.
    const std::filesystem::path root = m_config.root_path;
    const auto items = root / luminumbra::game::ItemCatalogue::kRelativePath;
    std::error_code missing;
    if (!world::GameSession::ComposedPackage(root).config.empty() ||
        std::filesystem::status(items.parent_path(), missing).type() !=
            std::filesystem::file_type::not_found)
        m_session->SetItems(luminumbra::game::ItemCatalogue::ForGame(root, m_bootError));
    if (m_bootError.empty() && m_session->RegisterPlayModules(m_bootError, m_propKinds) &&
        world::LoadScriptPackages(*m_session, m_config.packages_path, m_packages, m_bootError))
        return true;
    LUMINUMBRA_CORE_ERROR("ServerWorldRunner: {}", m_bootError);
    return false;
}

bool ServerWorldRunner::RefuseSessionConfig() {
    if (!m_config.session_host && !m_config.joins_session)
        return false;
    // Everything here is input that a joining process could not reproduce.
    if ((m_config.session_host && m_config.joins_session) || m_config.preset_json_override ||
        m_config.moving_anchor || m_config.water_smoke || m_config.regional_cadence_workload ||
        m_config.heavy_snapshot || m_config.simulation_smoke) {
        m_bootError = "A joinable session cannot run a test workload";
        return true;
    }
    if (m_config.joins_session && (m_config.avatar_count != 0 || !m_config.world_id.empty())) {
        m_bootError = "A joining world takes its avatars and content from the host";
        return true;
    }
    if (m_config.session_host &&
        (m_config.avatar_count < 0 ||
         static_cast<std::size_t>(m_config.avatar_count) > Net::kMaxSessionPlayers)) {
        m_bootError = "Session avatar count exceeds its bound";
        return true;
    }
    // Every player has a body of the common controller, which all worlds step exactly.
    if (!m_config.body_plan && !UseSessionBodies(m_config)) {
        m_bootError = "The body policy of the session was refused";
        return true;
    }
    if (!m_config.body_plan || !m_config.body_plan->durable_world || !m_config.body_plan->biped) {
        m_bootError = "A joinable session needs exact bodies of the common controller";
        return true;
    }
    return false;
}

bool ServerWorldRunner::PrepareSession() {
    if (m_config.register_modules && !m_config.register_modules(*m_session)) {
        m_bootError = "Session modules refused";
        return false;
    }
    if (!m_config.session_host && !m_config.joins_session)
        return true;
    if (!m_config.body_plan) {
        m_bootError = "A joinable session needs a body policy";
        return false;
    }
    m_session->SetSimulatedTracesEnabled(true); // the players of a session see the same tracks
    m_parts = std::make_shared<SessionParts>();
    auto seeds = world::LoadSessionSeeds(m_config.species_directory.empty()
                                             ? std::filesystem::path(m_config.root_path) /
                                                   "data/common/foliage/species"
                                             : m_config.species_directory);
    if (!m_parts->players.Register(*m_session, m_config.body_plan->biped, std::move(seeds))) {
        m_bootError = "Session player state refused";
        return false;
    }
    {
        // Every player's eye, and so where its actions start, comes from this table.
        std::vector<std::string> problems;
        auto races =
            luminumbra::game::LoadRaceBodies(std::filesystem::path(m_config.root_path), problems);
        // Only races that can enter the roster affect the checkpoint fingerprint.
        m_session->SetGameTablesDigest(races->SessionDigest());
        m_parts->players.SetRaces(std::move(races));
        for (const auto& problem : problems)
            LUMINUMBRA_CORE_ERROR("Race bodies: {}", problem);
    }
    if (m_config.joins_session)
        m_sessionFingerprint = world::RuntimeCheckpoint::Fingerprint(*m_session);
    return true;
}

bool ServerWorldRunner::OpenHostSession() {
    if (!m_config.session_host) {
        m_bootError = "This server is not configured to host a session";
        return false;
    }
    const auto own = static_cast<std::size_t>(m_config.avatar_count);
    const auto saved = m_avatars.size();
    std::optional<Net::SessionCredential> secret;
    const Net::SecretWiper wiper(secret);
    world::SessionRecord record;
    bool returning = false;
    if (!OpenSessionRecord(secret, record, returning))
        return false;
    if (returning && !m_parts->players.AdoptSaved(*m_session, m_avatars, record, m_bootError))
        return false;
    m_parts->players.SetHostCharacter(m_config.host_character);
    const auto* abandoned = record.actions.empty() ? nullptr : &record;
    if (!returning && !m_parts->players.AdoptHost(*m_session, m_avatars, own, abandoned)) {
        m_bootError = "The world does not hold the avatars of the session host";
        return false;
    }
    SyncSessionOwners();
    m_spawnedAvatarCount = own;
    if (returning && saved != own)
        LUMINUMBRA_CORE_INFO("ServerWorldRunner: {} player(s) of an earlier session can return.",
                             saved - own);
    else if (saved != own)
        LUMINUMBRA_CORE_INFO("ServerWorldRunner: removed {} avatar(s) of an earlier session.",
                             saved - own);
    try {
        m_parts->host = std::make_unique<world::WorldSessionHost>(
            *m_session,
            m_avatars,
            m_parts->players,
            *m_config.session_host,
            own,
            secret,
            returning ? std::move(record.members) : Net::SessionSavedMembers{});
    } catch (const std::exception& error) {
        m_bootError = error.what();
        return false;
    }
    m_parts->host->on_hash = [this](std::uint64_t tick, std::uint64_t hash) {
        if (on_session_hash)
            on_session_hash(tick, hash);
    };
    m_sessionFingerprint = m_parts->host->fingerprint();
    if (secret) {
        // One copy, which goes when the host stops.
        const std::shared_ptr<Net::SessionCredential> kept(new Net::SessionCredential(*secret),
                                                           [](Net::SessionCredential* key) {
                                                               Net::WipeSecret(*key);
                                                               delete key;
                                                           });
        m_session->SetSessionRecord([this, own, kept] {
            world::SessionRecord now;
            now.own = static_cast<std::uint32_t>(own);
            now.members = m_parts->host->SaveMembers();
            m_parts->players.Save(now);
            if (m_parts->players.actions().HasItems()) {
                // The world writes these actions once, separately from membership.
                now.actions.clear();
            }
            return world::EncodeSessionRecord(now, *kept);
        });
    }
    return true;
}

bool ServerWorldRunner::OpenSessionRecord(std::optional<Net::SessionCredential>& secret,
                                          world::SessionRecord& record,
                                          bool& usable) {
    usable = false;
    const auto directory = m_session->GetWorldSaveDir();
    // A world without an id is never saved.
    if (m_session->GetMetadata().worldId.empty() || directory.empty())
        return true;
    Net::SessionCredential own{};
    const Net::SecretWiper wiper(own);
    if (!OpenHostSecret(m_session->GetSaveRootPath() / "session_host.key", own, m_bootError))
        return false;
    secret = own;
    nlohmann::json metadata;
    bool missing = false;
    if (!Persistence::ReadSavedJson(directory / "world_info.json",
                                    Persistence::SavedInputLimits::kMetadataBytes,
                                    metadata,
                                    missing)) {
        m_bootError = "The record of the saved session cannot be read";
        return false;
    }
    if (missing)
        return true;
    world::SessionRecord inventory;
    const auto items = metadata.find(world::kSessionInventoryKey);
    if (items != metadata.end() &&
        (!items->is_string() ||
         !world::DecodeSessionInventory(items->get_ref<const std::string&>(), inventory))) {
        m_bootError = "The saved session inventory is damaged";
        return false;
    }
    const auto text = metadata.find(Persistence::kSessionPlayersKey);
    if (text == metadata.end()) {
        record = std::move(inventory);
        return true;
    }
    world::SessionRecord abandoned;
    auto status = world::SessionRecordStatus::Damaged;
    if (text->is_string()) {
        const auto& bytes = text->get_ref<const std::string&>();
        status = world::DecodeSessionRecord(bytes, own, record, &abandoned);
    }
    if (status == world::SessionRecordStatus::OtherHost) {
        record = std::move(abandoned);
    }
    if (status == world::SessionRecordStatus::Damaged) {
        m_bootError = "The saved record of the session players is damaged";
        return false;
    }
    if (items != metadata.end()) {
        if (record.roster != inventory.roster || !record.actions.empty()) {
            m_bootError = "The saved session inventory conflicts with its roster";
            return false;
        }
        record.actions = std::move(inventory.actions);
    }
    if (record.actions.empty()) {
        m_bootError = "The saved session inventory is missing";
        return false;
    }
    usable = status == world::SessionRecordStatus::Ok &&
             record.own == static_cast<std::uint32_t>(m_config.avatar_count);
    if (!usable)
        LUMINUMBRA_CORE_WARN("ServerWorldRunner: the players of the saved session belong to "
                             "another host and cannot return.");
    return true;
}

void ServerWorldRunner::StopHostSession() {
    if (m_session)
        m_session->SetSessionRecord({});
    if (m_parts)
        m_parts->host.reset();
}

bool ServerWorldRunner::HostsSession() const {
    return m_parts && m_parts->host;
}

void ServerWorldRunner::MoveSessionPlayer(std::uint32_t player_id, float move_x, float move_z) {
    m_parts->host->Move(player_id, move_x, move_z);
}

Commands::Result ServerWorldRunner::SubmitSessionCommand(std::string_view line,
                                                         Commands::Permission permission,
                                                         Commands::EntryPoint entry) {
    return m_parts->host->Submit(line, permission, entry);
}

bool ServerWorldRunner::AddPlayer(std::shared_ptr<Net::ILockstepTransport> link) {
    return HostsSession() && m_parts->host->AddPlayer(std::move(link));
}

Net::SessionJoinStatus ServerWorldRunner::SessionStatus() const {
    return HostsSession() ? m_parts->host->status() : Net::SessionJoinStatus{};
}

Net::ServerPopulation ServerWorldRunner::SessionPopulation() const {
    if (!HostsSession() || !m_config.session_host)
        return {};
    const auto status = SessionStatus();
    const auto own = static_cast<std::uint32_t>(m_spawnedAvatarCount);
    return {.players = own + static_cast<std::uint32_t>(status.in_world - status.suspended),
            .max_players = static_cast<std::uint32_t>(m_config.session_host->players),
            .bots = own,
            .admission = status.accepting_new ? Net::ServerAdmission::AcceptingNew
                                              : Net::ServerAdmission::ReturningOnly};
}

ServerWorldRunner::SessionCheckpointTrace ServerWorldRunner::SessionCheckpointReport() const {
    if (!HostsSession())
        return {};
    const auto& report = m_parts->host->checkpoint_report();
    return {report.tick,
            report.chunks,
            report.captured_bytes,
            report.transfer_bytes,
            report.elapsed,
            report.error};
}

void ServerWorldRunner::SyncSessionOwners() {
    // Guests are no replication clients of this process. Their ids stay out of the range of
    // the host's own.
    constexpr std::uint32_t kGuestClient = 0x80000000u;
    const auto own = static_cast<std::size_t>(m_config.avatar_count);
    if (!m_config.body_plan)
        return;
    auto& owners = m_config.body_plan->owners;
    owners.clear();
    for (const auto& key : m_session->BodyPlan()->avatars) {
        const auto index = static_cast<std::uint32_t>(owners.size());
        owners.push_back({index, index < own ? index : kGuestClient | index, key});
    }
}

bool ServerWorldRunner::OpenSessionTick() {
    if (HostsSession()) {
        const bool opened = m_parts->host->Open();
        SyncSessionOwners();
        return opened;
    }
    if (!m_config.joins_session)
        return true;
    // A joined world advances only through ApplySessionTick.
    if (!m_sessionRecord)
        return false;
    if (m_sessionRecordApplied)
        return true;
    m_sessionRecordApplied = m_parts->players.Apply(*m_session, m_avatars, *m_sessionRecord);
    SyncSessionOwners();
    return m_sessionRecordApplied;
}

void ServerWorldRunner::CloseSessionTick() {
    if (HostsSession())
        m_parts->host->Close();
}

const luminumbra::body::BodyEntry* ServerWorldRunner::SessionBody(std::uint64_t player) const {
    return m_session ? m_session->BodyRoster().Find(World::SessionBodyKey(player)) : nullptr;
}

luminumbra::body::PollInput
ServerWorldRunner::SessionWalk(const luminumbra::body::BodyState& state, float x, float z) {
    return world::SessionWalkInput(state, x, z);
}

std::vector<std::uint8_t>
ServerWorldRunner::EncodeSessionInput(std::span<const luminumbra::body::BodyIntentV1> commands) {
    return world::EncodeSessionIntents(commands);
}

std::vector<std::uint8_t>
ServerWorldRunner::EncodeSessionInput(const world::SessionAction& action,
                                      std::span<const luminumbra::body::BodyIntentV1> commands) {
    return world::JoinSessionInput(
        action,
        world::EncodeSessionIntents(
            commands, Net::kMaxSessionInputBytes - world::SessionActionInputBytes(false)));
}

std::vector<std::uint8_t>
ServerWorldRunner::EncodeSessionInput(const world::SessionAction& action,
                                      const world::SessionGuard& guard,
                                      std::span<const luminumbra::body::BodyIntentV1> commands) {
    return world::JoinSessionInput(
        action,
        guard,
        world::EncodeSessionIntents(
            commands, Net::kMaxSessionInputBytes - world::SessionActionInputBytes(true)));
}

const world::SessionHands* ServerWorldRunner::SessionActionState(std::uint64_t player) const {
    return m_parts ? m_parts->players.actions().Find(player) : nullptr;
}

std::string ServerWorldRunner::SessionCharacter(std::uint64_t player) const {
    const auto* entry = m_parts ? m_parts->players.roster().Find(player) : nullptr;
    return entry ? entry->character : std::string{};
}

std::span<const world::SessionDeed> ServerWorldRunner::SessionDeeds() const {
    if (!m_parts)
        return {};
    return m_parts->players.actions().deeds();
}

bool ServerWorldRunner::RestoreSession(std::string_view checkpoint,
                                       const std::filesystem::path& scratch_parent,
                                       const std::stop_token& stop) {
    if (!m_config.joins_session || m_booted || !m_session)
        return false;
    struct RestoreRollback {
        ServerWorldRunner& runner;
        bool armed = true;
        ~RestoreRollback() {
            if (!armed)
                return;
            runner.m_session.reset();
            runner.m_parts.reset();
            runner.m_avatars.clear();
            if (runner.m_config.body_plan)
                runner.m_config.body_plan->owners.clear();
            runner.m_streamingAnchors.clear();
            runner.m_ownerOrigin = {};
            runner.m_ownerAnchor = {};
            runner.m_ownerStreamTick = 0;
            runner.m_jobSystem.shutdown();
        }
    } rollback{*this};
    world::RuntimeCheckpointReport report;
    m_parts->restored = world::RuntimeCheckpoint::Restore(
        checkpoint, std::move(m_session), scratch_parent, report, stop);
    if (!m_parts->restored) {
        m_bootError = report.error;
        return false;
    }
    m_avatars = std::move(m_parts->restored->avatars());
    m_session = m_parts->restored->ReleaseSession();
    m_session->ConfigureOwnerContinuation(
        m_avatars, static_cast<std::uint32_t>(m_avatars.size()), false, false);
    SyncSessionOwners();
    m_streamingAnchors.reserve(Systems::PhysicsSystem::kMaxRestoredAvatars);
    const auto* continuation = m_session->RestoredOwnerContinuation();
    if (!continuation) {
        m_bootError = "The checkpoint has no owner state";
        return false;
    }
    m_ownerOrigin = continuation->origin;
    m_ownerAnchor = continuation->anchor;
    m_ownerStreamTick = continuation->stream_tick;
    m_session->SetOwnerContinuationAnchor(m_ownerOrigin, m_ownerAnchor, m_ownerStreamTick);
    m_session->GetWorldSystem()->debug_set_streaming_radius_cap(m_config.test_streaming_radius_cap);
    m_booted = true;
    rollback.armed = false;
    return true;
}

bool ServerWorldRunner::ApplySessionTick(const Net::SessionTickRecord& record,
                                         bool verify,
                                         std::optional<std::uint64_t>& hash) {
    // Off unless LUMINUMBRA_STEP_MARKERS is set; see core/StepMarker.h. Observation only. It spans
    // the tick and its optional verification hash, so a guest's slow steps show up as one step
    // each.
    const Luminumbra::Core::StepMarker step_marker("session_apply_tick", record.tick);
    hash.reset();
    if (!m_config.joins_session || !m_booted || !m_session)
        return false;
    // Collision preparation can ask for another try. Each call waits between its own tries.
    constexpr int kTries = 60;
    m_sessionRecord = &record;
    m_sessionRecordApplied = false;
    bool stepped = false;
    for (int i = 0; i < kTries && !stepped; ++i) {
        const auto report = RunFixedTicks(1);
        if (report.region_fault)
            break;
        stepped = report.ticks_executed == 1;
    }
    m_sessionRecord = nullptr;
    if (!stepped || TickCount() != record.tick)
        return false;
    if (verify)
        hash = m_parts->players.Hash(*m_session);
    return !verify || hash.has_value();
}

} // namespace Luminumbra::Server
