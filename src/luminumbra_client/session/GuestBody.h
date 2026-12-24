#pragma once

// The visiting player's body, for the local view and input.

#include "RemoteBody.h"

#include "luminumbra_server/SessionGuest.h"

namespace Luminumbra::Client {

class GuestBody final : public App::RemoteBody {
public:
    // The guest must outlive this object.
    explicit GuestBody(Server::SessionGuest& guest)
        : m_guest(guest) {}

    [[nodiscard]] const luminumbra::body::BodyEntry* Body() const override {
        return m_guest.body();
    }
    [[nodiscard]] const luminumbra::body::BodyState* Predicted() const override {
        return m_guest.forecast();
    }
    [[nodiscard]] bool Active() const override {
        const auto* entry = m_guest.body();
        return entry && m_guest.phase() == Net::SessionJoinPhase::Active &&
               entry->ledger.state().session_epoch == m_guest.epoch();
    }
    void Act(const luminumbra::body::PollInput& poll) override {
        (void)m_guest.Act(poll);
    }
    [[nodiscard]] std::uint32_t NextEdge() const override {
        return m_guest.next_edge_sequence();
    }
    [[nodiscard]] Look Unapplied() const override {
        const auto look = m_guest.forecast_look();
        return {look.yaw, look.pitch};
    }

private:
    Server::SessionGuest& m_guest;
};

} // namespace Luminumbra::Client
