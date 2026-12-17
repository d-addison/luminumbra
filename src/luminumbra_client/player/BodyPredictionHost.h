#pragma once

#include "luminumbra_common/net/BodyPrediction.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"

namespace Luminumbra::Client {

enum class BodyFeedback : std::uint8_t {
    Provisional,
    Confirm,
    Cancel
};

struct BodySubmission {
    Net::PredictionStatus status = Net::PredictionStatus::Invalid;
    bool sent = false;
};

// Explicit client adapter. Call Submit once per sealed BodyCapture tick and
// Pump at the receive boundary. Presentation can never write simulation state.
class BodyPredictionHost {
public:
    using Position = std::array<std::int64_t, 3>;
    using Feedback = std::function<void(BodyFeedback, const Net::BodyEventId&)>;
    // True only if the entire segment is safe at this presentation boundary.
    using ClearPath = std::function<bool(const Position&, const Position&)>;

    BodyPredictionHost(Net::ReplicationClient& client,
                       std::shared_ptr<Net::BodyPrediction> prediction,
                       Feedback feedback,
                       ClearPath clear);
    [[nodiscard]] BodySubmission Submit(const luminumbra::body::BodyIntentV1& command);
    void Pump();
    [[nodiscard]] Position RenderPosition() const;
    [[nodiscard]] std::size_t provisional() const {
        return m_pending.size();
    }

private:
    void ResetPresentation();
    Net::ReplicationClient& m_client;
    std::shared_ptr<Net::BodyPrediction> m_prediction;
    Feedback m_feedback;
    ClearPath m_clear;
    std::map<std::uint32_t, Net::BodyEventId> m_pending;
    Position m_residual{};
    std::int64_t m_remaining = 0;
};

} // namespace Luminumbra::Client
