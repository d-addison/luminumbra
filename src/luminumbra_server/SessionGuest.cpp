#include "SessionGuest.h"

#include "luminumbra_common/net/BodyPrediction.h"

#include <chrono>
#include <exception>
#include <utility>

namespace Luminumbra::Server {
namespace body = luminumbra::body;
namespace {
// Each input repeats earlier commands, so that one lost input does not lose an edge.
constexpr std::size_t kRepeatedCommands = 3;
constexpr std::size_t kWaitingLooks = 256;
} // namespace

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
    if (m_join)
        config.resume = m_join->resume();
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
    if (m_world && before_replace)
        before_replace();
    m_world = std::move(world);
    ++m_restores;
    return Net::JoinWork::Ready;
}

void SessionGuest::Poll() {
    if (m_join)
        m_join->Poll();
    SendInput();
}

const body::BodyEntry* SessionGuest::body() const {
    if (!m_world || player() == 0)
        return nullptr;
    return m_world->SessionBody(player());
}

body::IntentCapture* SessionGuest::Input() {
    const auto* entry = body();
    if (!entry || phase() != Net::SessionJoinPhase::Active ||
        entry->ledger.state().session_epoch != epoch()) {
        m_input.reset();
        m_wish.reset();
        m_look = {};
        m_looks.clear();
        return nullptr;
    }
    const auto& state = entry->ledger.state();
    if (!m_input || m_inputSession != state.session_epoch ||
        m_inputControl != state.control_epoch) {
        m_input.emplace(state.key,
                        state.session_epoch,
                        state.control_epoch,
                        entry->ledger.verb_support(),
                        state.ledger.receipt_cursor + 1,
                        state.ledger.last_command_sequence + 1);
        m_inputSession = state.session_epoch;
        m_inputControl = state.control_epoch;
        m_inputTick = 0;
        m_sent.clear();
        m_look = {};
        m_looks.clear();
    }
    return &*m_input;
}

bool SessionGuest::Move(float x, float z) {
    if (!Input())
        return false;
    m_wish = {x, z};
    return true;
}

bool SessionGuest::Act(const body::PollInput& poll) {
    auto* input = Input();
    if (!input)
        return false;
    m_wish.reset();
    return Capture(*input, poll);
}

bool SessionGuest::Capture(body::IntentCapture& input, const body::PollInput& poll) {
    m_look.yaw += poll.look_yaw;
    m_look.pitch += poll.look_pitch;
    return input.Capture(poll).refused.empty();
}

SessionGuest::Look SessionGuest::unapplied_look() const {
    auto sum = m_look;
    const auto* entry = body();
    for (const auto& sent : m_looks)
        if (entry && sent.sequence > entry->ledger.state().ledger.last_command_sequence) {
            sum.yaw += sent.look.yaw;
            sum.pitch += sent.look.pitch;
        }
    return sum;
}

// One command per tick of the world, for the tick after it. The host is already further, and
// moves the command to its own next tick.
void SessionGuest::SendInput() {
    auto* input = Input();
    if (!input)
        return;
    const auto tick = m_world->TickCount();
    if (tick == m_inputTick)
        return;
    m_inputTick = tick;
    const auto& ledger = body()->ledger;
    input->NoteReceipts(ledger.history());
    input->Prune(tick);

    const auto prediction = m_prediction.lock();
    if (prediction) {
        body::BodyRegistry group;
        if (group.Add(*body())) {
            const auto bytes = Net::EncodeBodyCorrection(
                group, m_world->Session()->BodyPlan()->policy_epoch, {tick, tick, tick});
            const bool full = prediction->suspended();
            (void)prediction->Reconcile(tick, bytes, full);
            // Several ticks can pass between two polls. Then the prediction starts again.
            if (!full && prediction->suspended())
                (void)prediction->Reconcile(tick, bytes, true);
        }
    }
    if (m_wish)
        (void)Capture(*input,
                      ServerWorldRunner::SessionWalk(ledger.state(), (*m_wish)[0], (*m_wish)[1]));
    const auto sealed = input->Seal(tick + 1, 1);
    if (sealed.commands.size() != 1)
        return;
    if (m_sent.size() == kRepeatedCommands)
        m_sent.erase(m_sent.begin());
    m_sent.push_back(sealed.commands.front());
    const auto& command = m_sent.back();
    m_look.yaw -= command.look_yaw;
    m_look.pitch -= command.look_pitch;
    std::erase_if(m_looks, [&ledger](const SentLook& sent) {
        return sent.sequence <= ledger.state().ledger.last_command_sequence;
    });
    // A host that never applies them would let this grow.
    if (m_looks.size() < kWaitingLooks && (command.look_yaw || command.look_pitch))
        m_looks.push_back({command.command_sequence, {command.look_yaw, command.look_pitch}});
    (void)m_join->SendInput(ServerWorldRunner::EncodeSessionInput(m_sent));
    if (prediction)
        (void)prediction->RecordInput(m_sent.back());
}

void SessionGuest::Leave() {
    if (m_join)
        m_join->Leave();
}

} // namespace Luminumbra::Server
