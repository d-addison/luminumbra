#include "body/BodyOwners.h"

#include "body/BodyHands.h"
#include "body/MeleeClock.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace luminumbra::body {
namespace {

bool ForgetHits(const BodyProfile& profile, const BodyKey& key, BodyState& state) {
    MeleeState melee;
    if (!profile.find("melee"))
        return true;
    if (!ReadMelee(profile, state, melee))
        return false;
    const auto begin = melee.hits.begin();
    const auto end = begin + static_cast<std::ptrdiff_t>(melee.hit_count);
    const auto kept =
        std::remove_if(begin, end, [&](const MeleeHit& hit) { return hit.target == key; });
    if (kept == end)
        return true;
    std::fill(kept, end, MeleeHit{});
    melee.hit_count = static_cast<decltype(melee.hit_count)>(kept - begin);
    return WriteMelee(profile, melee, state);
}

bool ForgetBody(const BodyProfile& profile,
                const BodyKey& key,
                const CandidateSet& surfaces,
                bool drops_item,
                BodyEntry& entry) {
    for (auto& impulse : entry.pending)
        if (impulse.source == key)
            impulse.source = {};
    BodyState state = entry.ledger.state();
    if (!ForgetHits(profile, key, state) ||
        (drops_item && profile.find("hands") && !BodyHands::Write(profile, {}, state)))
        return false;
    if (state.support.kind == SupportKind::Body)
        for (const auto& surface : surfaces.view())
            if (TargetDigest(surface.target) == state.support.support_id) {
                state.support = {};
                break;
            }
    if (state != entry.ledger.state()) {
        auto previous = std::move(entry.ledger);
        entry.ledger = IntentLedger(std::move(state), previous.verb_support());
        for (const auto& [tick, command] : previous.pending_commands())
            if (entry.ledger.Admit(command).status != AdmitStatus::Accepted)
                return false;
    }
    entry.ledger.RefuseInvalid([&](const BodyEdge& edge) { return edge.target != key; },
                               entry.ledger.state().tick);
    return true;
}

} // namespace

bool ResetBodyInput(BodyEntry& entry, const BodyProfile& profile, std::uint32_t session_epoch) {
    BodyState state = entry.ledger.state();
    if (session_epoch != 0) {
        if (session_epoch <= state.session_epoch)
            return false;
        state.session_epoch = session_epoch;
        state.control_epoch = 1;
    } else {
        if (state.control_epoch == std::numeric_limits<std::uint32_t>::max())
            return false;
        ++state.control_epoch;
    }
    // A new control epoch cannot continue a previous owner's swing or locomotion action.
    if (profile.find("melee")) {
        MeleeState melee;
        if (!ReadMelee(profile, {}, melee) || !WriteMelee(profile, melee, state))
            return false;
    }
    if (const auto* ground = profile.find("ground.actions")) {
        state.action_id = state.action_phase = 0;
        state.action_start_tick = 0;
        for (auto& slice : state.modules)
            if (slice.module_id == ground->module)
                std::ranges::fill(slice.bytes, 0);
    }
    // Press numbers start again at 1, and the hands name theirs by number.
    if (BodyHands::Select(profile)) {
        HandState hands;
        if (!BodyHands::Read(profile, state, hands))
            return false;
        if (hands.object.valid()) {
            RecordGrabRelease(hands, state.ledger.releases);
            hands.grab = kHeldBeforeFirstPress;
            hands.charge = 0;
            hands.ticks = 0;
            if (!BodyHands::Write(profile, hands, state))
                return false;
        }
    }
    state.ledger = {};
    entry.ledger = IntentLedger(std::move(state), profile.verbs);
    return true;
}

bool RemoveBodyOwner(const BodyProfile& profile,
                     const BodyKey& key,
                     BodyRegistry& roster,
                     std::vector<HeldContinuation>& custody,
                     std::vector<Luminumbra::world::GroundObject>& dropped) {
    const auto* leaving = roster.Find(key);
    if (!leaving)
        return false;
    CandidateSet surfaces;
    WorkBudget work;
    const auto& state = leaving->ledger.state();
    if (BodyCandidates(key, leaving->shapes, state.position_mm, state.yaw, {}, 0, surfaces, work) !=
        SweepFault::None)
        return false;
    std::vector<BodyKey> releasing;
    std::erase_if(custody, [&](const HeldContinuation& held) {
        if (held.object.parent == key) {
            if (held.retained) {
                auto item = *held.retained;
                item.x_mm = held.object.pose.position_mm[0];
                item.y_mm = held.object.pose.position_mm[1];
                item.z_mm = held.object.pose.position_mm[2];
                item.flags = 0;
                dropped.push_back(item);
            }
            return true;
        }
        if (held.object.key == key) {
            releasing.push_back(held.object.parent);
            return true;
        }
        return false;
    });
    if (!roster.Remove(key))
        return false;
    return std::ranges::all_of(roster.entries(), [&](BodyEntry& entry) {
        const bool drops =
            std::ranges::find(releasing, entry.ledger.state().key) != releasing.end();
        return ForgetBody(profile, key, surfaces, drops, entry);
    });
}

} // namespace luminumbra::body
