#include "SessionVisit.h"

#include "luminumbra_common/core/Log.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace Luminumbra::Client {
namespace {
using namespace std::chrono_literals;
using Refusal = Net::SessionJoinRefusal;
using Phase = Net::SessionJoinPhase;

constexpr int kConnectTimeoutMs = 5000;
// The join counts its patience in Poll calls, so this keeps it independent of the frame rate.
constexpr auto kPollInterval = 8ms;
constexpr std::uint64_t kStallPolls = 1500;
// A host keeps the place of a lost player for five minutes.
constexpr auto kReturnPatience = 5min;
// Somebody who never entered has no place to lose.
constexpr auto kJoinPatience = 30s;
constexpr auto kLeavePatience = 3s;
constexpr auto kFirstRetry = 500ms;
constexpr auto kLongestRetry = 8000ms;
} // namespace

SessionVisit::SessionVisit(const SessionCredentials* credentials)
    : m_credentials(credentials) {}

SessionVisit::~SessionVisit() {
    // The worker uses the scratch directory.
    if (m_opening.valid())
        m_opening.wait();
}

std::string SessionVisit::ServerName() const {
    if (!m_target.remember_as.empty())
        return m_target.remember_as;
    return m_target.address + ":" + std::to_string(m_target.port) + "/" + m_target.world.preset +
           "/" + m_target.world.seed;
}

Phase SessionVisit::phase() const {
    return m_guest ? m_guest->phase() : Phase::Failed;
}
Server::ServerWorldRunner* SessionVisit::world() const {
    return m_guest ? m_guest->world() : nullptr;
}
Server::SessionGuest* SessionVisit::guest() const {
    return m_guest.get();
}
std::uint32_t SessionVisit::generation() const {
    return m_guest ? m_guest->restores() : 0;
}

std::optional<float> SessionVisit::progress() const {
    const auto all = m_guest ? m_guest->transfer_bytes() : 0;
    if (all == 0)
        return std::nullopt;
    return std::min(1.0f,
                    static_cast<float>(m_guest->transferred_bytes()) / static_cast<float>(all));
}

bool SessionVisit::Begin(VisitTarget target) {
    if ((m_state != VisitState::Idle && m_state != VisitState::Failed) || m_opening.valid())
        return false;
    Clear();
    m_target = std::move(target);
    m_failure = VisitFailure::None;
    m_refusal = Refusal::None;
    m_detail.clear();
    m_entered = false;
    m_lost_since.reset();
    m_retry_delay = {};
    m_next_poll = {};
    m_resume =
        m_credentials && m_target.remember ? m_credentials->Load(ServerName()) : std::nullopt;
    m_returning = m_resume.has_value();
    m_scratch = std::make_unique<Server::SessionScratch>();
    if (m_scratch->path.empty()) {
        Fail(VisitFailure::Local, "There is no room for temporary files.");
        return true;
    }
    m_state = VisitState::Preparing;
    Open();
    return true;
}

bool SessionVisit::BeginAsNewPlayer() {
    if (m_state != VisitState::Failed || m_opening.valid())
        return false;
    if (m_credentials && m_target.remember)
        m_credentials->Forget(ServerName());
    return Begin(VisitTarget(m_target));
}

void SessionVisit::Open() {
    std::unique_ptr<Server::SessionGuest> fresh;
    if (!m_guest) {
        fresh = std::make_unique<Server::SessionGuest>(m_target.world, m_scratch->path);
        fresh->before_replace = [this] {
            if (before_release)
                before_release();
        };
    }
    const auto open = [address = m_target.address,
                       port = m_target.port](std::unique_ptr<Server::SessionGuest> guest) {
        Opened opened;
        try {
            // First: a host does not wait for a silent connection.
            if (guest && !guest->Prepare()) {
                opened.error = guest->error();
                if (opened.error.empty())
                    opened.error = "The world could not be prepared.";
                return opened;
            }
            opened.guest = std::move(guest);
            auto link = std::make_shared<Net::TcpTransport>();
            if (link->Connect(address, port, kConnectTimeoutMs))
                opened.link = std::move(link);
        } catch (const std::exception& error) {
            opened.error = error.what();
        }
        return opened;
    };
    try {
        m_opening = std::async(std::launch::async, open, std::move(fresh));
    } catch (const std::exception& error) {
        Fail(VisitFailure::Local, error.what());
    }
}

void SessionVisit::TakeOpened(Clock::time_point now) {
    auto opened = m_opening.get();
    if (opened.guest)
        m_guest = std::move(opened.guest);
    if (m_state == VisitState::Leaving)
        return Finish();
    if (!opened.error.empty())
        return Fail(VisitFailure::Local, std::move(opened.error));
    if (!opened.link) {
        if (m_lost_since)
            return LinkLost(now);
        return Fail(VisitFailure::Unreachable);
    }
    m_link = std::move(opened.link);
    Net::SessionJoinClientConfig config;
    config.stall_polls = kStallPolls;
    config.ticks_per_poll = 4;
    config.resume = m_resume;
    if (!m_guest->Connect(m_link, std::move(config)))
        return Fail(VisitFailure::Local, m_guest->error());
    if (m_state == VisitState::Preparing)
        m_state = VisitState::Joining;
}

void SessionVisit::Poll(Clock::time_point now) {
    if (m_opening.valid()) {
        if (m_opening.wait_for(0s) != std::future_status::ready)
            return;
        TakeOpened(now);
    }
    if (m_state == VisitState::Idle || m_state == VisitState::Failed)
        return;
    if (m_link)
        return PollGuest(now);
    if (m_lost_since && now >= m_retry_at)
        Open();
}

void SessionVisit::PollGuest(Clock::time_point now) {
    if (now < m_next_poll)
        return;
    m_next_poll = now + kPollInterval;
    m_guest->Poll();
    const auto phase = m_guest->phase();
    if (m_state == VisitState::Leaving) {
        if (phase == Phase::Failed || now >= m_leave_until)
            Finish();
        return;
    }
    if (phase == Phase::Active) {
        if (m_state == VisitState::Active)
            return;
        m_state = VisitState::Active;
        m_lost_since.reset();
        m_retry_delay = {};
        if (!m_entered && m_credentials && m_target.remember) {
            const auto resume = m_guest->resume();
            if (resume && !m_credentials->Save(ServerName(), *resume))
                LUMINUMBRA_CORE_WARN("Session visit: this player cannot return after a restart.");
        }
        m_entered = true;
        return;
    }
    if (phase != Phase::Failed)
        return;
    const auto refusal = m_guest->refusal();
    if (refusal == Refusal::Closed || refusal == Refusal::Timeout || refusal == Refusal::Busy ||
        m_guest->forgotten())
        return LinkLost(now);
    m_refusal = refusal;
    auto detail = m_guest->refusal_detail();
    Fail(VisitFailure::Refused, detail.empty() ? m_guest->error() : detail);
}

void SessionVisit::LinkLost(Clock::time_point now) {
    if (m_link)
        m_link->Close();
    m_link.reset();
    if (!m_lost_since)
        m_lost_since = now;
    const bool has_place = m_entered || m_returning;
    if (now - *m_lost_since >= (has_place ? std::chrono::seconds(kReturnPatience) : kJoinPatience))
        return Fail(VisitFailure::Lost);
    if (m_entered)
        m_state = VisitState::Reconnecting;
    m_retry_delay = m_retry_delay.count() == 0
                        ? std::chrono::milliseconds(kFirstRetry)
                        : std::min<std::chrono::milliseconds>(m_retry_delay * 2, kLongestRetry);
    m_retry_at = now + m_retry_delay;
}

void SessionVisit::Leave() {
    if (m_state == VisitState::Idle || m_state == VisitState::Leaving)
        return;
    if (m_credentials && m_target.remember)
        m_credentials->Forget(ServerName());
    if (m_link && m_state != VisitState::Failed) {
        m_state = VisitState::Leaving;
        m_leave_until = Clock::now() + kLeavePatience;
        m_guest->Leave();
        return;
    }
    if (m_opening.valid()) {
        m_state = VisitState::Leaving;
        return;
    }
    Finish();
}

void SessionVisit::Cancel() {
    if (m_state == VisitState::Idle || m_state == VisitState::Leaving)
        return;
    if (!m_entered && !m_returning)
        return Leave();
    if (m_opening.valid()) {
        m_state = VisitState::Leaving;
        return;
    }
    Finish();
}

void SessionVisit::Finish() {
    if (m_link)
        m_link->Close();
    m_link.reset();
    m_state = VisitState::Idle;
}

void SessionVisit::Fail(VisitFailure failure, std::string detail) {
    if (m_link)
        m_link->Close();
    m_link.reset();
    m_failure = failure;
    m_detail = std::move(detail);
    m_state = VisitState::Failed;
}

void SessionVisit::Clear() {
    if (m_state != VisitState::Idle && m_state != VisitState::Failed)
        return;
    if (world() && before_release)
        before_release();
    m_guest.reset();
    m_scratch.reset();
}

} // namespace Luminumbra::Client
