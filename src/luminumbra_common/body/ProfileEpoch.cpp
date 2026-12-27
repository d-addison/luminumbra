#include "body/ProfileEpoch.h"

#include "body/BodyCodec.h"
#include "net/BodyPrediction.h"

#include <algorithm>
#include <stdexcept>

namespace luminumbra::body {
namespace {
ProfileError Restart(const std::string& reason) {
    return {"restart." + reason, "Restart required for a change to " + reason};
}

ProfileError Compatible(const BodyProfile& old, const BodyProfile& next) {
    if (old.plan != next.plan || old.rig_authority != next.rig_authority)
        return Restart("rig");
    if (old.physical.height_mm != next.physical.height_mm ||
        old.physical.radius_mm != next.physical.radius_mm ||
        old.physical.step_mm != next.physical.step_mm)
        return Restart("shape");
    if (old.limits.state_bytes != next.limits.state_bytes ||
        old.caps.state_bytes != next.caps.state_bytes)
        return Restart("state layout");
    if (old.features.size() != next.features.size() || old.caps != next.caps)
        return Restart("modules");
    for (std::size_t i = 0; i < old.features.size(); ++i) {
        auto feature = old.features[i];
        const auto& candidate = next.features[i];
        if (feature.id != candidate.id || feature.module != candidate.module)
            return Restart("modules");
        if (feature.state_schema != candidate.state_schema ||
            feature.state_bytes != candidate.state_bytes)
            return Restart("state layout");
        // Only scalar arguments and costs are hot. This also checks all
        // dependencies, writes, verb bindings and API versions.
        feature.params = candidate.params;
        feature.cost = candidate.cost;
        if (feature != candidate)
            return Restart("modules");
    }
    if (old.id != next.id || next.revision <= old.revision)
        return {"profile.revision", "Expected the same profile and a newer revision"};
    if (old.limits != next.limits)
        return Restart("session limits");
    return {};
}

// Let the ledger close each FIFO head and advance its sparse receipt cursor.
// These are previews at the SAME boundary. Never commit a simulated gap or
// consume a sealed command to flush the old queue.
bool Dispose(BodyEntry& entry, VerbSupport support, std::vector<EpochReceipt>& disposed) {
    auto state = entry.ledger.state();
    if (state.ledger.queue.empty())
        return true;
    if (entry.ledger.buffered_commands() != 0)
        return false;
    while (!state.ledger.queue.empty()) {
        auto closed = IntentLedger(state).Resolve(
            [](const LegalityQuery&) { return LegalityVerdict::Refuse(kProfileChanged); });
        if (closed.next.ledger.queue.size() >= state.ledger.queue.size())
            return false;
        for (const auto& result : closed.receipts)
            disposed.push_back({state.key, result});
        state.ledger.queue = std::move(closed.next.ledger.queue);
        state.ledger.receipt_cursor = closed.next.ledger.receipt_cursor;
        state.ledger.terminal_ahead = std::move(closed.next.ledger.terminal_ahead);
    }
    entry.ledger = IntentLedger(std::move(state), support);
    return true;
}
} // namespace

const ProfileGeneration& EpochBoundary::Action(BodyKey owner) const {
    const auto found = std::ranges::find(committed, owner, &Commitment::owner);
    return found == committed.end() ? current : found->generation;
}

ProfileEpoch::ProfileEpoch(const ProfileInputs& initial,
                           std::string modules,
                           std::span<const ProfilePeer> peers) {
    ProfileError error;
    if (!CompileBodyProfile(initial, boundary_.current.profile, error))
        throw std::invalid_argument(error.rule + " " + error.message);
    if (modules.size() != 64 ||
        modules.find_first_not_of("0123456789abcdef") != std::string::npos ||
        peers.size() > kViewOwnerBudget)
        throw std::invalid_argument("Invalid profile module pin or peer count");
    rig_ = *initial.rig;
    mode_ = initial.mode;
    server_ = initial.server;
    boundary_.current.modules = std::move(modules);
    for (const auto& peer : peers)
        votes_.push_back({peer, false, {}});
    std::ranges::sort(votes_, {}, [](const Vote& vote) { return vote.peer.id; });
    std::uint32_t previous = 0;
    for (const auto& vote : votes_) {
        if (vote.peer.id == previous)
            throw std::invalid_argument("Invalid or duplicate profile peer");
        previous = vote.peer.id;
    }
}

ProfileError
ProfileEpoch::Stage(std::uint64_t tick, const ProfileInputs& edit, std::string_view modules) {
    if (stepping_)
        return {"epoch.mid_tick", "Cannot edit during a body step"};
    if (offer_)
        return {"epoch.pending", "Another profile is awaiting activation"};
    if (tick <= tick_ || current().epoch == UINT32_MAX)
        return {"epoch.tick", "Expected a future tick and an available epoch"};
    if (modules != current().modules)
        return Restart("native modules");
    if (!edit.rig || edit.rig_authority != current().profile->rig_authority)
        return Restart("rig");
    if (edit.rig->stances != rig_.stances || edit.rig->heldShapes != rig_.heldShapes ||
        edit.rig->hurtShapes != rig_.hurtShapes || edit.rig->envelope != rig_.envelope)
        return Restart("shape");
    if (*edit.rig != rig_)
        return Restart("rig");
    if (edit.server != server_ || edit.mode != mode_)
        return {"restriction.session", "Mode and server restrictions are fixed at boot"};
    ProfileError error;
    std::shared_ptr<const BodyProfile> candidate;
    if (!CompileBodyProfile(edit, candidate, error)) {
        if (error.rule == "rig.pin" || error.rule == "rig.plan")
            return Restart("rig");
        return error;
    }
    error = Compatible(*current().profile, *candidate);
    if (!error.rule.empty())
        return error;
    offer_ = ProfileOffer{tick,
                          current().epoch + 1,
                          current().profile->authority_sha256,
                          candidate->authority_sha256,
                          current().modules};
    pending_ = std::move(candidate);
    for (auto& vote : votes_) {
        vote.admitted = false;
        vote.refusal = {};
    }
    return {};
}

ProfileError
ProfileEpoch::Admit(std::uint32_t peer, const ProfileOffer& offer, std::string_view refusal) {
    if (stepping_ || !offer_)
        return {"epoch.inactive", "No open admission barrier"};
    const auto it = std::ranges::find(votes_, peer, [](const Vote& v) { return v.peer.id; });
    if (it == votes_.end())
        return {"peer.unknown", "Peer outside the boot roster"};
    if (!it->refusal.rule.empty())
        return it->refusal;
    const auto name = "Peer " + std::to_string(peer) + " ";
    if (offer != *offer_)
        it->refusal = {"peer.mismatch", name + "disagrees on profile, module, epoch or tick"};
    else if (!refusal.empty())
        it->refusal = {"peer.refused", name + std::string(refusal.substr(0, 256))};
    else
        it->admitted = true;
    return it->refusal;
}

ProfileError ProfileEpoch::Admission() const {
    for (const auto& vote : votes_)
        if (!vote.refusal.rule.empty())
            return vote.refusal;
    for (const auto& vote : votes_)
        if (!vote.admitted)
            return {"peer.missing", "No admission from peer " + std::to_string(vote.peer.id)};
    return {};
}

EpochResult ProfileEpoch::Step(BodyRegistry& registry, std::uint64_t tick, const Prepare& prepare) {
    EpochResult result;
    result.step.tick = tick;
    result.step.status = StepStatus::Refused;
    if (stepping_ || !tick || tick != tick_ + 1 || registry.empty() ||
        registry.size() > kViewOwnerBudget) {
        result.refusal = {"epoch.boundary", "Expected a complete roster at the next tick"};
        return result;
    }
    struct Guard {
        bool& active;
        ~Guard() {
            active = false;
        }
    } guard{stepping_};
    stepping_ = true;
    auto scratch = registry;
    auto view = boundary_;
    const bool due = offer_ && tick == offer_->tick;
    if (due)
        result.refusal = Admission();
    const bool activate = due && result.refusal.rule.empty();
    std::vector<EpochReceipt> disposed;
    std::vector<std::uint8_t> encoded;
    for (auto index : scratch.SortedIndices()) {
        auto& entry = scratch.entries()[index];
        const auto& state = entry.ledger.state();
        if (state.action_id && tick_ == 0)
            view.committed.push_back({state.key, current()});
        if (state.tick != tick_ ||
            state.ledger.queue.size() > current().profile->limits.queued_edges ||
            !EncodeState(state, encoded).ok() ||
            (activate && !Dispose(entry, pending_->verbs, disposed))) {
            result.refusal = {"epoch.ledger",
                              "Invalid predecessor or buffered input at activation"};
            return result;
        }
        auto support = entry.ledger.verb_support();
        support.queued_edges =
            std::min<std::size_t>(support.QueueLimit(), current().profile->limits.queued_edges);
        entry.ledger.BindSupport(support);
    }
    if (activate)
        view.current = {offer_.value().epoch, pending_, current().modules};
    StepHooks hooks;
    if (!prepare || !prepare(scratch, view, hooks)) {
        result.refusal = {"epoch.prepare", "Input or environment refused"};
        return result;
    }
    if (scratch.size() != registry.size() ||
        std::ranges::any_of(registry.entries(), [&](const auto& entry) {
            return scratch.Find(entry.ledger.state().key) == nullptr;
        })) {
        result.refusal = {"epoch.roster", "Input preparation changed the body roster"};
        return result;
    }
    result.step = StepBodies(scratch, tick, hooks);
    if (result.step.status != StepStatus::Published ||
        result.step.published.size() != registry.size()) {
        if (result.step.status == StepStatus::Published) {
            result.step.status = StepStatus::Refused;
            result.step.published.clear();
            for (auto& outcome : result.step.outcomes)
                if (outcome.disposition == BodyDisposition::Published)
                    outcome.disposition = BodyDisposition::Refused;
        }
        if (result.step.reason == RefusalReason::None)
            result.refusal = {"epoch.incomplete", "Waiting for the complete frozen view"};
        return result;
    }
    EpochBoundary next;
    next.current = view.current;
    for (const auto& publication : result.step.published) {
        const auto& state = publication.state;
        if (state.action_id) {
            const auto& old = registry.Find(state.key)->ledger.state();
            const bool continuing = old.action_id == state.action_id &&
                                    old.action_start_tick == state.action_start_tick;
            next.committed.push_back(
                {state.key, continuing ? view.Action(state.key) : view.current});
        }
    }
    registry = std::move(scratch);
    boundary_ = std::move(next);
    tick_ = tick;
    if (due) {
        offer_.reset();
        pending_.reset();
    }
    if (activate) {
        result.activated = true;
        result.disposed = std::move(disposed);
        for (const auto& vote : votes_)
            if (auto prediction = vote.peer.prediction.lock())
                prediction->Suspend(Luminumbra::Net::PredictionStatus::Discontinuity);
    }
    return result;
}
} // namespace luminumbra::body
