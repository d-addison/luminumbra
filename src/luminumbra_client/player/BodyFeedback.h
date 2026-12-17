#pragma once

#include "luminumbra_client/player/BodyPredictionHost.h"
#include "luminumbra_common/body/RoleContacts.h"

namespace Luminumbra::Client {

struct ImpactCue {
    luminumbra::body::ImpactId id;
    std::uint8_t hold = 0;
    std::uint16_t camera_kick = 0; // 1/256 degree
    std::array<std::int32_t, 3> recoil_mm_s{};
    bool audio = false;
};

// Bound to one presentation timeline. Only the host advances the simulation.
// A provisional effect and its confirmation share one audio and hold onset.
class ImpactFeedback {
public:
    [[nodiscard]] std::optional<ImpactCue> Receive(BodyFeedback disposition,
                                                   const luminumbra::body::BodyImpact& impact);
    void Advance();
    [[nodiscard]] std::uint8_t hold() const;
    [[nodiscard]] std::size_t size() const {
        return seen_.size();
    }

private:
    struct Entry {
        luminumbra::body::ImpactId id;
        std::uint64_t tick = 0;
        std::uint8_t remaining = 0;
        BodyFeedback status = BodyFeedback::Provisional;
    };
    std::vector<Entry> seen_;
    std::uint64_t newest_ = 0;
};

} // namespace Luminumbra::Client
