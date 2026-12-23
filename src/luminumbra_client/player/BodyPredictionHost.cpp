#include "player/BodyPredictionHost.h"

#include <stdexcept>
#include <utility>

namespace Luminumbra::Client {
namespace {
constexpr std::int64_t kSmoothTicks = 3;
constexpr std::int64_t kSmoothLimitMm = 100;
} // namespace

BodyPredictionHost::BodyPredictionHost(Net::ReplicationClient& client,
                                       std::shared_ptr<Net::BodyPrediction> prediction,
                                       Feedback feedback,
                                       ClearPath clear)
    : m_client(client)
    , m_prediction(std::move(prediction))
    , m_feedback(std::move(feedback))
    , m_clear(std::move(clear)) {
    if (!m_prediction || !client.body_enabled())
        throw std::invalid_argument("body prediction needs an admitted client");
    m_client.BindBodyPrediction(m_prediction);
}

void BodyPredictionHost::ResetPresentation() {
    m_remaining = 0;
    if (m_feedback) {
        for (const auto& [sequence, id] : m_pending)
            m_feedback(BodyFeedback::Cancel, id);
    }
    m_pending.clear();
}

BodySubmission BodyPredictionHost::Submit(const luminumbra::body::BodyIntentV1& command) {
    const auto status = m_prediction->RecordInput(command);
    if (status == Net::PredictionStatus::Invalid)
        return {status, false};
    // Capture and the normal input channel continue even when a proxy is missing.
    const bool sent = m_client.SendBodyCommand(command, m_client.body_replication().state_seq());
    if (m_prediction->suspended()) {
        ResetPresentation();
        if (status != Net::PredictionStatus::Suspended)
            m_client.RequestBodyBaseline();
        return {status, sent};
    }
    if (m_remaining > 0)
        --m_remaining;
    for (const auto& id : m_prediction->events()) {
        if (m_client.body_sender().outstanding().contains(id.sequence) &&
            m_pending.emplace(id.sequence, id).second && m_feedback)
            m_feedback(BodyFeedback::Provisional, id);
    }
    return {status, sent};
}

void BodyPredictionHost::Pump() {
    const auto before = RenderPosition();
    const bool was_suspended = m_prediction->suspended();
    const auto resets = m_prediction->resets();
    const auto previous = m_prediction->owner().position_mm;
    m_client.PumpInbound();
    for (const auto& receipt : m_client.TakeBodyResults()) {
        const auto it = m_pending.find(receipt.sequence);
        if (it == m_pending.end())
            continue;
        if (m_feedback)
            m_feedback(receipt.status == luminumbra::body::EdgeStatus::Started
                           ? BodyFeedback::Confirm
                           : BodyFeedback::Cancel,
                       it->second);
        m_pending.erase(it);
    }
    if (was_suspended || m_prediction->suspended() || m_prediction->resets() != resets) {
        ResetPresentation();
        return;
    }
    const auto& after = m_prediction->owner().position_mm;
    if (after == previous)
        return;
    m_remaining = 0;
    std::int64_t squared = 0;
    for (std::size_t i = 0; i < after.size(); ++i) {
        const auto d = before[i] - after[i];
        if (d < -kSmoothLimitMm || d > kSmoothLimitMm)
            return;
        m_residual[i] = d;
        squared += d * d;
    }
    if (squared <= kSmoothLimitMm * kSmoothLimitMm && m_clear && m_clear(after, before))
        m_remaining = kSmoothTicks;
}

BodyPredictionHost::Position BodyPredictionHost::RenderPosition() const {
    const auto& at = m_prediction->owner().position_mm;
    if (m_remaining == 0 || !m_clear)
        return at;
    auto position = at;
    for (std::size_t i = 0; i < position.size(); ++i)
        position[i] += luminumbra::body::RoundDiv(m_residual[i] * m_remaining, kSmoothTicks);
    return m_clear(at, position) ? position : at;
}

} // namespace Luminumbra::Client
