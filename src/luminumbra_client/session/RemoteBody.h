#pragma once

#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/IntentLedger.h"

#include <cstdint>

namespace Luminumbra::Client::App {

// The body of a player in a world that another process hosts. Its session ticks elsewhere,
// so the body is only read here and commands leave through Act.
class RemoteBody {
public:
    struct Look {
        std::int32_t yaw = 0;
        std::int32_t pitch = 0;
    };
    virtual ~RemoteBody() = default;
    // As of the newest tick. Null while the player has none.
    [[nodiscard]] virtual const luminumbra::body::BodyEntry* Body() const = 0;
    // Body as it will be once the host has applied every command of Act, with the tick of Body.
    // The view shows it so that moving does not wait for the host. Null when there is none.
    [[nodiscard]] virtual const luminumbra::body::BodyState* Predicted() const {
        return nullptr;
    }
    // The host takes commands now.
    [[nodiscard]] virtual bool Active() const = 0;
    virtual void Act(const luminumbra::body::PollInput& poll) = 0;
    // The sequence that the next accepted edge of Act gets.
    [[nodiscard]] virtual std::uint32_t NextEdge() const = 0;
    // What Act turned and Predicted, or else Body, does not show yet.
    [[nodiscard]] virtual Look Unapplied() const = 0;
};

} // namespace Luminumbra::Client::App
