#include "BodyFeedback.h"

#include <algorithm>

namespace Luminumbra::Client {

std::optional<ImpactCue> ImpactFeedback::Receive(BodyFeedback disposition,
                                                 const luminumbra::body::BodyImpact& impact) {
    if (!impact.tick || !impact.id.action.sequence || !impact.id.action.key.valid())
        return std::nullopt;
    newest_ = std::max(newest_, impact.tick);
    if (newest_ - impact.tick >= Net::kBodyHistoryTicks)
        return std::nullopt;
    std::erase_if(
        seen_, [&](const auto& entry) { return newest_ - entry.tick >= Net::kBodyHistoryTicks; });
    for (auto& entry : seen_) {
        if (entry.id != impact.id)
            continue;
        if (entry.status == BodyFeedback::Provisional) {
            entry.status = disposition;
            if (disposition == BodyFeedback::Cancel)
                entry.remaining = 0;
        }
        return std::nullopt;
    }
    const auto ticks = static_cast<std::uint8_t>(std::clamp<int>(impact.hold, 1, 2));
    if (disposition == BodyFeedback::Cancel)
        return std::nullopt;
    seen_.push_back({impact.id, impact.tick, ticks, disposition});
    const auto kick = luminumbra::body::RoundDiv(impact.severity * 3LL * 256, 65535);
    return ImpactCue{impact.id, ticks, static_cast<std::uint16_t>(kick), impact.recoil_mm_s, true};
}

void ImpactFeedback::Advance() {
    for (auto& entry : seen_)
        if (entry.remaining)
            --entry.remaining;
}

std::uint8_t ImpactFeedback::hold() const {
    std::uint8_t result = 0;
    for (const auto& entry : seen_)
        result = std::max(result, entry.remaining);
    return result;
}
} // namespace Luminumbra::Client
