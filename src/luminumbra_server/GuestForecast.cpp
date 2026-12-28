#include "GuestForecast.h"

#include <algorithm>
#include <utility>

namespace Luminumbra::Server {
namespace body = luminumbra::body;

void GuestForecast::Reset() {
    m_pending.clear();
    m_shown.reset();
    m_correction = {};
}

void GuestForecast::Update(const body::BodyState& confirmed,
                           const body::BodyIntentV1& newest,
                           const Step& step) {
    if (m_shown &&
        (m_shown->key != confirmed.key || m_shown->session_epoch != confirmed.session_epoch ||
         m_shown->control_epoch != confirmed.control_epoch))
        Reset();
    const auto applied = confirmed.ledger.last_command_sequence;
    std::erase_if(m_pending,
                  [applied](const auto& command) { return command.command_sequence <= applied; });
    // Commands after a full second wait outside. Their look stays with the caller.
    if (m_pending.size() < kSteps)
        m_pending.push_back(newest);
    const std::vector<body::BodyIntentV1> commands(m_pending.begin(), m_pending.end());
    auto states = step(commands);

    // The same moment, once as it was shown and once as the host's newest state gives it.
    if (m_shown) {
        const auto last = m_shown->ledger.last_command_sequence;
        const auto* now = &confirmed;
        for (const auto& state : states)
            if (state.ledger.last_command_sequence <= last)
                now = &state;
        bool close = true;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const auto wrong = m_shown->position_mm[axis] - now->position_mm[axis];
            close = close && wrong <= kSmoothMm && wrong >= -kSmoothMm;
            // Down to nothing within half a second.
            m_correction[axis] = wrong * 4 / 5;
        }
        if (!close)
            m_correction = {};
    }

    auto shown = confirmed;
    if (!states.empty())
        shown = states.back();
    // Readers count in the ticks of the guest's world.
    const auto ahead = shown.tick - confirmed.tick;
    shown.tick = confirmed.tick;
    if (shown.action_start_tick != 0)
        shown.action_start_tick =
            shown.action_start_tick > ahead ? shown.action_start_tick - ahead : 1;
    for (std::size_t axis = 0; axis < 3; ++axis)
        shown.position_mm[axis] += m_correction[axis];
    m_shown = std::move(shown);
}

} // namespace Luminumbra::Server
