#include "luminumbra_client/player/BodySounds.h"

#include "luminumbra_common/net/BodyPrediction.h"

#include <algorithm>

namespace Luminumbra::Client {
namespace {
namespace body = luminumbra::body;

// A correction may move a contact by a few ticks. The same foot at a sprint
// returns after 12 ticks, so this window cannot join two real contacts.
constexpr std::uint64_t kMatchTicks = 4;
// A sound first found this late in a replay would play at the wrong moment.
constexpr std::uint64_t kLateTicks = 6;

std::uint64_t Distance(std::uint64_t a, std::uint64_t b) {
    return a < b ? b - a : a - b;
}

// What a rejected sound takes back. A step or landing carries a delayed
// resonance of the structure it struck, which would otherwise sound after the
// correction removed the contact.
bool Fades(body::BodySoundKind kind) {
    return kind == body::BodySoundKind::ActionStart || kind == body::BodySoundKind::Footstep ||
           kind == body::BodySoundKind::Land;
}
} // namespace

void BodySoundTimeline::Clear() {
    states_.clear();
    heard_.clear();
}

BodySoundUpdate BodySoundTimeline::Observe(std::span<const body::BodyState> states) {
    if (states.empty())
        return {};
    for (std::size_t i = 1; i < states.size(); ++i) {
        if (states[i].tick != states[i - 1].tick + 1 || states[i].key != states[0].key ||
            states[i].session_epoch != states[0].session_epoch)
            return {};
    }
    // A new body, session or a gap starts silently from the given states.
    if (states_.empty() || states_.back().key != states[0].key ||
        states_.back().session_epoch != states[0].session_epoch ||
        states[0].tick > states_.back().tick + 1 || states[0].tick < states_.front().tick) {
        Clear();
        states_.assign(states.begin(), states.end());
        return {};
    }
    const auto origin = states_.front().tick;
    std::size_t same = 0;
    while (same < states.size()) {
        const auto index = static_cast<std::size_t>(states[same].tick - origin);
        if (index >= states_.size() || states_[index] != states[same])
            break;
        ++same;
    }
    if (same == states.size())
        return {};
    const auto first = states[same].tick;
    states_.resize(static_cast<std::size_t>(first - origin));
    states_.insert(states_.end(), states.begin() + static_cast<std::ptrdiff_t>(same), states.end());
    auto update = Reconcile(first);
    if (states_.size() > Net::kBodyHistoryTicks) {
        states_.erase(states_.begin(),
                      states_.end() - static_cast<std::ptrdiff_t>(Net::kBodyHistoryTicks));
        std::erase_if(heard_,
                      [&](const Heard& entry) { return entry.id.tick < states_.front().tick; });
    }
    return update;
}

BodySoundUpdate BodySoundTimeline::Reconcile(std::uint64_t first) {
    const auto last = states_.back().tick;
    std::vector<body::BodySoundEvent> events;
    for (std::size_t i = 1; i < states_.size(); ++i) {
        if (states_[i].tick >= first)
            body::CollectBodySounds(states_[i - 1], states_[i], events);
    }
    // Everything heard from the first rewritten tick on needs a new owner, and
    // so does a recent sound whose contact may only have moved later.
    std::vector<Heard> open;
    std::erase_if(heard_, [&](const Heard& entry) {
        const bool take =
            entry.id.tick >= first || (entry.absent && entry.id.tick + kMatchTicks >= first);
        if (take)
            open.push_back(entry);
        return take;
    });

    BodySoundUpdate update;
    for (const auto& event : events) {
        auto match = open.end();
        for (auto it = open.begin(); it != open.end(); ++it) {
            const auto distance = Distance(it->id.tick, event.id.tick);
            if (it->id.kind == event.id.kind && it->id.detail == event.id.detail &&
                distance <= kMatchTicks &&
                (match == open.end() || distance < Distance(match->id.tick, event.id.tick)))
                match = it;
        }
        // A sound that already faded stays silent if its contact returns.
        Heard entry{.id = event.id, .played = event.id};
        if (match != open.end()) {
            entry.faded = match->faded;
            entry.played = match->played;
            open.erase(match);
        } else if (last - event.id.tick <= kLateTicks) {
            update.play.push_back(event);
        }
        heard_.push_back(entry);
    }
    for (auto& entry : open) {
        // A shortened prediction has not reached this tick again yet.
        if (entry.id.tick <= last) {
            entry.absent = true;
            if (Fades(entry.id.kind) && !entry.faded) {
                entry.faded = true;
                update.fade.push_back(entry.played);
            }
        }
        heard_.push_back(entry);
    }
    return update;
}

bool StrikesSurface(const luminumbra::body::BodySoundEvent& event) {
    using luminumbra::body::BodySoundKind;
    return event.id.kind == BodySoundKind::Footstep || event.id.kind == BodySoundKind::Land;
}

} // namespace Luminumbra::Client
