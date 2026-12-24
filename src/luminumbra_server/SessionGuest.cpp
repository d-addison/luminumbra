#include "SessionGuest.h"

#include <chrono>
#include <exception>
#include <utility>

namespace Luminumbra::Server {

SessionGuest::SessionGuest(ServerWorldRunnerConfig world, std::filesystem::path scratch_parent)
    : m_config(std::move(world))
    , m_scratch(std::move(scratch_parent)) {
    m_config.joins_session = true;
    m_config.session_host.reset();
    m_config.world_id.clear();
    m_config.avatar_count = 0;
}

SessionGuest::~SessionGuest() {
    CancelRestore();
}

// Waits for the worker, which looks at the stop token between its steps.
void SessionGuest::CancelRestore() {
    if (!m_restore)
        return;
    m_restore->stop.request_stop();
    m_restore.reset();
}

bool SessionGuest::Prepare() {
    if (m_candidate || m_world)
        return true;
    auto candidate = std::make_unique<ServerWorldRunner>(m_config);
    if (!candidate->Boot()) {
        m_error = candidate->GetBootError();
        return false;
    }
    m_candidate = std::move(candidate);
    return true;
}

bool SessionGuest::Connect(std::shared_ptr<Net::ILockstepTransport> link,
                           Net::SessionJoinClientConfig config) {
    CancelRestore();
    config.resume = m_join ? m_join->resume() : std::nullopt;
    if (!Prepare())
        return false;
    auto& runner = m_world ? *m_world : *m_candidate;
    config.fingerprint = runner.SessionFingerprint();
    config.rock_kit = runner.Session()->RockKitDigest();
    config.packages = runner.Session()->PackageIdentities();
    try {
        m_join = std::make_unique<Net::SessionJoinClient>(
            std::move(link),
            config,
            Net::SessionJoinClientHooks{
                .restore = [this](std::uint64_t tick,
                                  const std::string& bytes) { return Advance(tick, bytes); },
                .apply =
                    [this](const Net::SessionTickRecord& record,
                           bool verify,
                           std::optional<std::uint64_t>& hash) {
                        if (!m_world || !m_world->ApplySessionTick(record, verify, hash))
                            return false;
                        if (hash && on_hash)
                            on_hash(record.tick, *hash);
                        return true;
                    }});
        m_join->BindPrediction(m_prediction);
    } catch (const std::exception& error) {
        m_error = error.what();
        return false;
    }
    return true;
}

void SessionGuest::BindPrediction(std::weak_ptr<Net::BodyPrediction> prediction) {
    m_prediction = std::move(prediction);
    if (m_join)
        m_join->BindPrediction(m_prediction);
}

// Runs on a worker, so that the join keeps answering the host meanwhile.
Net::JoinWork SessionGuest::Advance(std::uint64_t tick, const std::string& bytes) {
    if (m_restore && m_restore->tick != tick)
        CancelRestore();
    if (!m_restore) {
        m_restore.emplace();
        m_restore->tick = tick;
        m_restore->error = std::make_shared<std::string>();
        // The worker keeps its own copy. The join frees its bytes when the link fails.
        m_restore->world =
            std::async(std::launch::async,
                       [config = m_config,
                        scratch = m_scratch,
                        bytes,
                        stop = m_restore->stop.get_token(),
                        error = m_restore->error,
                        world = std::move(m_candidate)]() mutable {
                           try {
                               if (!world) {
                                   world = std::make_unique<ServerWorldRunner>(std::move(config));
                                   if (!world->Boot()) {
                                       *error = world->GetBootError();
                                       world.reset();
                                       return std::move(world);
                                   }
                               }
                               if (!world->RestoreSession(bytes, scratch, stop)) {
                                   *error = world->GetBootError();
                                   world.reset();
                               }
                           } catch (const std::exception& failure) {
                               *error = failure.what();
                               world.reset();
                           }
                           return std::move(world);
                       });
    }
    if (m_restore->world.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return Net::JoinWork::Pending;
    auto world = m_restore->world.get();
    if (!world)
        m_error = *m_restore->error;
    m_restore.reset();
    if (!world || world->TickCount() != tick)
        return Net::JoinWork::Failed;
    m_world = std::move(world);
    ++m_restores;
    return Net::JoinWork::Ready;
}

void SessionGuest::Poll() {
    if (m_join)
        m_join->Poll();
}

bool SessionGuest::Move(float x, float z) {
    return m_join && m_join->SendInput(ServerWorldRunner::EncodeSessionMove(x, z));
}

void SessionGuest::Leave() {
    if (m_join)
        m_join->Leave();
}

} // namespace Luminumbra::Server
