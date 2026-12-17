#pragma once

#include "animation/BodyRootPath.h"
#include "body/FeatureRegistry.h"
#include "body/TraversalAdmission.h"

namespace luminumbra::body {

// The private schema stores only continuation data. The ledger owns edge
// buffering, BodyState owns the action sequence, start tick and elapsed phase.
struct TraversalMemory {
    Traversal action = Traversal::None;
    std::uint8_t grace = 0;
    BodyKey target{};
    std::uint64_t support = 0;
    Vec3i origin{};
    Vec3i endpoint{};
    std::int64_t apex = 0;
    std::int32_t yaw = 0;
    RootPoint proposed{};
};

enum class TraversalEvent {
    Idle,
    Started,
    Following,
    Landed,
    Cancelled,
    Falling,
    ExitBlocked
};

// Explicit fixture binding, one instance and feature graph per body. Begin
// discards all scratch on retry. Bind Legal to the entry, Decide to the
// modules hook, Gather to candidates and Finish to the end-pose hook.
// No host selects this feature by default.
class TraversalAction final : public Feature {
public:
    explicit TraversalAction(std::uint16_t module)
        : module_(module) {}

    [[nodiscard]] SweepFault Begin(const TraversalView& view, const BodyEntry& entry);
    [[nodiscard]] LegalityVerdict Legal(const LegalityQuery& query);
    [[nodiscard]] SweepFault
    Decide(const DecideInput& in, BodyState& proposed, Decision& decision, FeatureRegistry& graph);
    [[nodiscard]] SweepFault Gather(CandidateSet& candidates, WorkBudget& budget) const;
    [[nodiscard]] SweepFault Finish(const DecideInput& in, BodyState& proposed, WorkBudget& budget);

    [[nodiscard]] TraversalEvent event() const {
        return event_;
    }
    [[nodiscard]] const TraversalAdmission& admission() const {
        return admission_;
    }
    [[nodiscard]] const WorkBudget& work() const {
        return budget_;
    }

    [[nodiscard]] FeatureDesc describe() const override;
    FeatureStatus validate(const ResolvedFeature& declared, const RigGeometry& rig) const override;
    FeatureStatus initialize(const SpawnView&, StateBuffer& state) const override;
    FeatureStatus
    propose(const TickView&, const StateView&, QueryGate&, FeatureProposal&) const override;
    FeatureStatus
    settle(const ResultView&, const StateView&, StateBuffer&, EventBuffer&) const override;
    FeatureStatus encode(const StateView& state, StateBuffer& canonical) const override;
    FeatureStatus restore(const StateView& canonical,
                          StateBuffer& scratch,
                          std::uint16_t& consumed) const override;

private:
    [[nodiscard]] SweepFault Plan(const DecideInput& in, BodyState& state, Decision& decision);
    [[nodiscard]] SweepFault RootMotion(const BodyState& state);
    void RailMotion(const DecideInput& in, BodyState& state);
    void Stop(BodyState& state, TraversalEvent event);

    std::uint16_t module_;
    const TraversalView* view_ = nullptr;
    const BodyEntry* entry_ = nullptr;
    WorkBudget budget_{};
    TraversalMemory memory_{};
    TraversalAdmission admission_{};
    TraversalEvent event_ = TraversalEvent::Idle;
    std::uint32_t sequence_ = 0;
    bool cancel_ = false;
    bool exiting_ = false;
    FeatureProposal proposal_{};
    RootCursor cursor_{};
};

} // namespace luminumbra::body
