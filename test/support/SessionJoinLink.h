#pragma once

#include "luminumbra_common/core/DeterministicRng.h"
#include "luminumbra_common/net/LockstepSession.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::TestSupport {

struct LinkFaults {
    std::uint64_t latency = 0;
    std::uint64_t jitter = 0;
    // Unlike NetworkSim this also loses reliable frames, so it exercises the resends.
    std::uint64_t drop_one_in = 0;
    std::uint64_t seed = 1;
};

// Both directions of one connection. Advance moves its clock.
struct LinkState {
    struct Pending {
        std::uint64_t due = 0;
        std::uint64_t order = 0;
        std::vector<std::uint8_t> bytes;
    };
    LinkFaults faults;
    std::uint64_t now = 0;
    std::uint64_t order = 0;
    std::vector<Pending> queues[2];
    bool open[2] = {true, true};
    // Accepts frames and loses all of them, as a dead route does.
    bool silent = false;
    bool public_plaintext = false;
    // Where the player is, as the host sees it.
    std::string address;
    // Everything each side sent, as somebody on the network path would see it.
    std::vector<std::vector<std::uint8_t>> sent[2];

    void Advance() {
        ++now;
    }
};

class LinkEnd final : public Net::ILockstepTransport {
public:
    LinkEnd(std::shared_ptr<LinkState> state, int side)
        : m_state(std::move(state))
        , m_side(side) {}

    bool SendFrame(const std::vector<std::uint8_t>& frame,
                   Net::FrameDelivery = Net::FrameDelivery::Reliable) override {
        auto& link = *m_state;
        if (!link.open[0] || !link.open[1])
            return false;
        link.sent[m_side].push_back(frame);
        const auto order = ++link.order;
        const auto random = luminumbra::core::DeterministicRng::mix(link.faults.seed * 977 + order);
        if (link.silent || (link.faults.drop_one_in && random % link.faults.drop_one_in == 0))
            return true;
        const auto delay = link.faults.latency +
                           (link.faults.jitter ? (random >> 20) % (link.faults.jitter + 1) : 0);
        link.queues[m_side].push_back({link.now + delay, order, frame});
        return true;
    }
    bool TryReceiveFrame(std::vector<std::uint8_t>& out) override {
        auto& queue = m_state->queues[1 - m_side];
        const auto next = std::ranges::min_element(queue, [](const auto& a, const auto& b) {
            return std::pair(a.due, a.order) < std::pair(b.due, b.order);
        });
        if (next == queue.end() || next->due > m_state->now)
            return false;
        out = std::move(next->bytes);
        queue.erase(next);
        return true;
    }
    [[nodiscard]] bool IsPeerConnected() const override {
        return m_state->open[m_side] &&
               (m_state->open[1 - m_side] || !m_state->queues[1 - m_side].empty());
    }
    void Close() override {
        m_state->open[m_side] = false;
    }
    [[nodiscard]] bool KeepsFrameOrder() const override {
        return m_state->faults.drop_one_in == 0 && m_state->faults.jitter == 0;
    }
    [[nodiscard]] bool IsPublicPlaintext() const override {
        return m_state->public_plaintext;
    }
    void LimitReceiveFrames(std::size_t payload_bytes) override {
        frame_limit = payload_bytes;
    }
    [[nodiscard]] std::string PeerAddress() const override {
        return m_side == 0 ? m_state->address : std::string{};
    }
    std::optional<std::size_t> frame_limit;

private:
    std::shared_ptr<LinkState> m_state;
    int m_side;
};

} // namespace Luminumbra::TestSupport
