#pragma once

// Where a guest's own body will be once the host has applied the commands on their way to it.
// Only for the view: the guest's world never reads it.

#include "luminumbra_common/body/IntentLedger.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::Server {

class GuestForecast {
public:
    // One second. A host that is further behind lets the body stop there.
    static constexpr std::size_t kSteps = 30;
    // A larger difference is a new place, not a correction.
    static constexpr std::int64_t kSmoothMm = 1000;

    // The states after each command, starting from the confirmed body. Can return fewer.
    using Step = std::function<std::vector<luminumbra::body::BodyState>(
        std::span<const luminumbra::body::BodyIntentV1>)>;

    void Reset();
    // Once per tick of the guest's world, after `newest` was sent.
    void Update(const luminumbra::body::BodyState& confirmed,
                const luminumbra::body::BodyIntentV1& newest,
                const Step& step);
    // Carries the tick of the confirmed state. Null before the first Update.
    [[nodiscard]] const luminumbra::body::BodyState* shown() const {
        return m_shown ? &*m_shown : nullptr;
    }
    // What the newest correction still has to take back, in millimetres.
    [[nodiscard]] const std::array<std::int64_t, 3>& correction() const {
        return m_correction;
    }

private:
    std::deque<luminumbra::body::BodyIntentV1> m_pending;
    std::optional<luminumbra::body::BodyState> m_shown;
    std::array<std::int64_t, 3> m_correction{};
};

} // namespace Luminumbra::Server
