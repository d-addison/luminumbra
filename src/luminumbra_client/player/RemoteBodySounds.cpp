#include "RemoteBodySounds.h"

#include <glm/geometric.hpp>

#include <algorithm>

namespace Luminumbra::Client {
namespace {
namespace body = luminumbra::body;

float DistanceTo(const body::BodyState& state, const glm::vec3& listener) {
    const auto metres = [&](std::size_t axis) {
        return static_cast<float>(static_cast<double>(state.position_mm[axis]) / 1000.0);
    };
    return glm::distance(glm::vec3(metres(0), metres(1), metres(2)), listener);
}

} // namespace

RemoteBodyUpdate RemoteBodySounds::Observe(std::span<const body::BodyState> states,
                                           const glm::vec3& listener,
                                           float dt) {
    std::map<Key, std::vector<body::BodyState>> arrived;
    for (const auto& state : states)
        if (state.key.valid())
            arrived[{static_cast<std::uint8_t>(state.key.kind),
                     {state.key.id, state.key.generation}}]
                .push_back(state);

    for (auto& [key, known] : m_bodies)
        known.quiet_s += dt;
    std::map<Key, BodySoundUpdate> events;
    for (auto& [key, run] : arrived) {
        std::stable_sort(run.begin(), run.end(), [](const auto& a, const auto& b) {
            return a.session_epoch != b.session_epoch ? a.session_epoch < b.session_epoch
                                                      : a.tick < b.tick;
        });
        const auto twice = std::unique(run.begin(), run.end(), [](const auto& a, const auto& b) {
            return a.session_epoch == b.session_epoch && a.tick == b.tick;
        });
        run.erase(twice, run.end());

        auto& known = m_bodies[key];
        auto& update = events[key];
        // The timeline takes consecutive ticks. Across a gap nobody knows what happened,
        // so it continues silently after it.
        for (std::size_t first = 0; first < run.size();) {
            std::size_t last = first + 1;
            while (last < run.size() && run[last].session_epoch == run[first].session_epoch &&
                   run[last].tick == run[last - 1].tick + 1)
                ++last;
            auto part = known.timeline.Observe(std::span(run).subspan(first, last - first));
            update.play.insert(update.play.end(), part.play.begin(), part.play.end());
            update.fade.insert(update.fade.end(), part.fade.begin(), part.fade.end());
            first = last;
        }
        const auto& newest = run.back();
        if (!known.latest.key.valid() || newest.session_epoch > known.latest.session_epoch ||
            (newest.session_epoch == known.latest.session_epoch &&
             newest.tick >= known.latest.tick)) {
            known.latest = newest;
            known.quiet_s = 0.0f;
        }
    }
    std::erase_if(m_bodies, [](const auto& entry) { return entry.second.quiet_s > kSilentAfterS; });

    std::vector<std::pair<float, Key>> closest;
    for (const auto& [key, known] : m_bodies)
        if (const float distance = DistanceTo(known.latest, listener); distance <= kRangeM)
            closest.emplace_back(distance, key);
    std::sort(closest.begin(), closest.end());
    if (closest.size() > kMaxBodies)
        closest.resize(kMaxBodies);

    RemoteBodyUpdate out;
    // A rejected sound fades wherever the body is now.
    for (const auto& [key, update] : events)
        out.events.fade.insert(out.events.fade.end(), update.fade.begin(), update.fade.end());
    for (const auto& [distance, key] : closest) {
        out.present.push_back(m_bodies.at(key).latest);
        if (const auto update = events.find(key); update != events.end())
            out.events.play.insert(
                out.events.play.end(), update->second.play.begin(), update->second.play.end());
    }
    return out;
}

void HearOtherPlayers(const body::BodyRegistry& roster,
                      const body::BodyKey& own,
                      std::vector<body::BodyState>& states) {
    // A player who catches up runs many ticks in one frame. That past is not heard.
    constexpr std::size_t kMostStates = 1024;
    if (states.size() >= kMostStates)
        states.clear();
    for (const auto& entry : roster.entries()) {
        const auto& state = entry.ledger.state();
        if (state.key.kind == body::BodyKind::Avatar && state.key != own)
            states.push_back(state);
    }
}

} // namespace Luminumbra::Client
