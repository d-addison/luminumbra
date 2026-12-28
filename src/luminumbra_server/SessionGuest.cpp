#include "SessionGuest.h"

#include "luminumbra_common/net/BodyPrediction.h"
#include "luminumbra_common/net/SessionProof.h"
#include "luminumbra_common/world/SessionAction.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <exception>
#include <limits>
#include <optional>
#include <utility>

namespace Luminumbra::Server {
namespace body = luminumbra::body;
namespace {
// Each input repeats earlier commands, so that one lost input does not lose an edge.
constexpr std::size_t kRepeatedCommands = 3;
constexpr std::size_t kWaitingLooks = 256;
constexpr std::size_t kWaitingActions = 4;
constexpr std::size_t kWaitingDeeds = 256;
constexpr std::uint64_t kRecentTicks = 30;
} // namespace

// An action and what its player expected to find. A retry sends the same pair again.
struct SessionGuest::Request {
    world::SessionAction action;
    std::optional<world::SessionGuard> guard;
};

struct SessionGuest::Requests {
    std::deque<Request> actions;
    std::deque<Answer> answers;
    std::vector<world::SessionDeed> deeds; // oldest first
    std::uint32_t sequence = 0;
};

SessionGuest::SessionGuest(ServerWorldRunnerConfig world, std::filesystem::path scratch_parent)
    : m_config(std::move(world))
    , m_scratch(std::move(scratch_parent))
    , m_requests(std::make_unique<Requests>()) {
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
    // The join keeps its own copies.
    const Net::SecretWiper wiper(config.identity);
    CancelRestore();
    m_requests->actions.clear();
    if (!Prepare())
        return false;
    if (m_join)
        config.resume = m_join->resume();
    auto& runner = m_world ? *m_world : *m_candidate;
    config.fingerprint = runner.SessionFingerprint();
    config.rock_kit = runner.Session()->RockKitDigest();
    config.packages = runner.Session()->PackageIdentities();
    const auto& metadata = runner.Session()->GetMetadata();
    config.world = {.seed = std::strtoull(metadata.seed.c_str(), nullptr, 10),
                    .preset = metadata.worldType};
    bool joined = true;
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
                        KeepDeeds();
                        if (hash && on_hash)
                            on_hash(record.tick, *hash);
                        return true;
                    }});
        m_join->BindPrediction(m_prediction);
    } catch (const std::exception& error) {
        m_error = error.what();
        joined = false;
    }
    if (config.resume)
        Net::WipeSecret(config.resume->credential);
    return joined;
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
        m_forecast.Reset();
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
        m_forecast.Reset();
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
    const auto* entry = body();
    return entry ? LookAfter(entry->ledger.state().ledger.last_command_sequence) : m_look;
}

SessionGuest::Look SessionGuest::forecast_look() const {
    const auto* state = forecast();
    return state ? LookAfter(state->ledger.last_command_sequence) : unapplied_look();
}

SessionGuest::Look SessionGuest::LookAfter(std::uint32_t sequence) const {
    auto sum = m_look;
    for (const auto& sent : m_looks)
        if (sent.sequence > sequence) {
            sum.yaw += sent.look.yaw;
            sum.pitch += sent.look.pitch;
        }
    return sum;
}

const body::BodyState* SessionGuest::forecast() const {
    const auto* entry = phase() == Net::SessionJoinPhase::Active ? body() : nullptr;
    const auto* state = entry ? m_forecast.shown() : nullptr;
    const auto* real = entry ? &entry->ledger.state() : nullptr;
    return state && state->tick == real->tick && state->session_epoch == real->session_epoch &&
                   state->control_epoch == real->control_epoch
               ? state
               : nullptr;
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
    SettleActions();
    const auto* front = m_requests->actions.empty() ? nullptr : &m_requests->actions.front();
    (void)m_join->SendInput(
        !front         ? ServerWorldRunner::EncodeSessionInput(m_sent)
        : front->guard ? ServerWorldRunner::EncodeSessionInput(front->action, *front->guard, m_sent)
                       : ServerWorldRunner::EncodeSessionInput(front->action, m_sent));
    if (prediction)
        (void)prediction->RecordInput(m_sent.back());
    const auto& state = ledger.state();
    m_forecast.Update(
        state, m_sent.back(), [this, &state](std::span<const body::BodyIntentV1> commands) {
            return m_world->Session()->ForecastBody(state.key, commands);
        });
}

bool SessionGuest::Do(world::SessionActionKind kind, const Vec3& aim, std::uint32_t subject) {
    // A kind that acts on selected items must say which ones, see DoGuarded.
    if (world::GuardedSessionAction(kind))
        return false;
    return Queue(kind, aim, subject, std::nullopt);
}

bool SessionGuest::DoGuarded(world::SessionActionKind kind,
                             const Vec3& aim,
                             std::uint32_t subject,
                             const world::SessionGuard& guard) {
    return world::CanonicalSessionGuard(kind, guard) && Queue(kind, aim, subject, guard);
}

bool SessionGuest::Queue(world::SessionActionKind kind,
                         const Vec3& aim,
                         std::uint32_t subject,
                         const std::optional<world::SessionGuard>& guard) {
    const auto at = world::SessionActionAim(aim);
    if (!at || !Input() || m_requests->actions.size() >= kWaitingActions)
        return false;
    // The numbers go on from what the world has seen, also in a later process. They never wrap:
    // after the last one, no action is accepted any more.
    const auto* state = hands();
    const auto last = std::max(m_requests->sequence, state ? state->last_sequence : 0);
    if (last == std::numeric_limits<std::uint32_t>::max())
        return false;
    m_requests->sequence = last + 1;
    m_requests->actions.push_back({{m_requests->sequence, kind, *at, subject}, guard});
    return true;
}

void SessionGuest::SettleActions() {
    const auto* state = hands();
    while (state && !m_requests->actions.empty() &&
           m_requests->actions.front().action.sequence <= state->last_sequence) {
        const auto& action = m_requests->actions.front().action;
        if (action.sequence == state->last_sequence && m_requests->answers.size() < kWaitingActions)
            m_requests->answers.push_back({action.kind,
                                           state->last_result,
                                           Vec3(static_cast<float>(action.aim_mm[0]) * 0.001f,
                                                static_cast<float>(action.aim_mm[1]) * 0.001f,
                                                static_cast<float>(action.aim_mm[2]) * 0.001f)});
        m_requests->actions.pop_front();
    }
}

void SessionGuest::KeepDeeds() {
    const auto news = m_world->SessionDeeds();
    auto& deeds = m_requests->deeds;
    deeds.insert(deeds.end(), news.begin(), news.end());
    if (deeds.size() > kWaitingDeeds)
        deeds.erase(deeds.begin(), deeds.end() - static_cast<std::ptrdiff_t>(kWaitingDeeds));
}

std::vector<world::SessionDeed> SessionGuest::TakeDeeds() {
    auto deeds = std::exchange(m_requests->deeds, {});
    // A world that catches up runs through its past, which nobody needs to hear.
    const auto now = m_world ? m_world->TickCount() : 0;
    std::erase_if(deeds, [&](const world::SessionDeed& deed) {
        return deed.player == player() || deed.tick + kRecentTicks < now;
    });
    return deeds;
}

std::optional<SessionGuest::Answer> SessionGuest::TakeAnswer() {
    if (m_requests->answers.empty())
        return std::nullopt;
    const auto answer = m_requests->answers.front();
    m_requests->answers.pop_front();
    return answer;
}

const world::SessionHands* SessionGuest::hands() const {
    return m_world ? m_world->SessionActionState(player()) : nullptr;
}

void SessionGuest::Leave() {
    if (m_join)
        m_join->Leave();
}

} // namespace Luminumbra::Server
