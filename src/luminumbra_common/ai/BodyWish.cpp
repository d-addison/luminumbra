#include "BodyWish.h"
#include "../body/BodyCodec.h"
#include "../body/BodyNavigation.h"
#include "../body/BodyStep.h"
#include "../components/SimulationIdentityComponent.h"

#include <entt/entity/registry.hpp>

#include <algorithm>
#include <limits>
#include <utility>

namespace luminumbra::ai {
namespace {

namespace C = ::Luminumbra::Components;

// Convert the world velocity at the AI boundary once. Extra fractional bits
// preserve direction for slow arrivals (even a 1 mm/s diagonal). The per-axis
// bound keeps both the Q30 rotation and squared length inside int64.
bool ApplyWish(float wish_x, float wish_z, const body::BodyState& state, body::PollInput& poll) {
    body::Vec3i wish;
    if (!body::MetresToMm(wish_x, body::kSweepLocalRangeMm, wish.x) ||
        !body::MetresToMm(wish_z, body::kSweepLocalRangeMm, wish.z))
        return false;

    constexpr std::int64_t scale = 8192;
    const auto yaw = static_cast<std::int64_t>(state.yaw) + body::ClampLookDelta(poll.look_yaw);
    const auto local =
        body::UnrotateYaw(body::RotationOf(yaw), {wish.x * scale, 0, wish.z * scale});
    const auto speed = body::Length(local);
    const auto axis = [speed](std::int64_t value) {
        return static_cast<std::int16_t>(speed ? body::RoundDiv(value * body::kAxisMax, speed) : 0);
    };
    poll.axes[static_cast<std::size_t>(body::BodyAxis::Strafe)] = axis(local.x);
    poll.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = axis(local.z);
    poll.pace = static_cast<std::uint16_t>(
        std::min<std::int64_t>(65535, body::RoundDiv(speed * 65535, body::kWalkSpeedMmS * scale)));
    return true;
}

bool TravelEdge(const body::BodyEdge& edge) {
    return edge.verb_namespace == body::verbs::kCore &&
           (edge.verb == body::verbs::kJump || edge.verb == body::verbs::kTraverse);
}

// A routed actor requests each traversal once at takeoff. A failed recheck
// stops this tick's approach, even if a new path has already been found.
void FollowRoute(body::NavigationFollower& follower,
                 const body::NavigationQuery& query,
                 body::PollInput& poll) {
    auto& route = follower.route;
    follower.replan = follower.map
                          ? body::RecheckRoute(query, *follower.map, follower.current, route)
                          : body::RouteReason::Blocked;
    if (follower.replan != body::RouteReason::None || route.next >= route.path.size()) {
        follower.requested_link = 0;
        follower.requested_sequence = 0;
        poll.axes = {};
        poll.pace = 0;
        poll.effort = 0;
        return;
    }
    const auto& link = route.path[route.next];
    if (link.id == follower.requested_link)
        return;
    follower.requested_link = link.id;
    follower.requested_sequence = 0;
    if (link.mode == body::TravelMode::Jump || link.mode == body::TravelMode::Traverse) {
        body::BodyEdge request;
        request.verb_namespace = body::verbs::kCore;
        request.verb =
            link.mode == body::TravelMode::Jump ? body::verbs::kJump : body::verbs::kTraverse;
        poll.edges.push_back(request);
    }
}

// This local producer has no in-flight network commands. Seed the shared A1
// capture from the last commit, including nonterminal edges ahead of the cursor.
WishStatus Seal(const body::BodyProfile& profile,
                const body::BodyState& state,
                const body::PollInput& poll,
                body::BodyIntentV1& out) {
    const auto& limits = profile.limits;
    const auto& cursor = state.ledger;
    const auto presses =
        static_cast<std::size_t>(std::ranges::count_if(poll.edges, body::UsesQueueSlot));
    if (poll.edges.size() > limits.edges_per_command ||
        cursor.queue.size() + presses > limits.queued_edges)
        return WishStatus::Capacity;
    auto last_edge = cursor.receipt_cursor;
    if (!cursor.terminal_ahead.empty())
        last_edge = std::max(last_edge, cursor.terminal_ahead.back());
    for (const auto& queued : cursor.queue)
        last_edge = std::max(last_edge, queued.edge.sequence);
    constexpr auto end = std::numeric_limits<std::uint32_t>::max();
    if (last_edge == end || cursor.last_command_sequence == end ||
        poll.edges.size() >= end - last_edge)
        return WishStatus::RenewEpoch;

    body::IntentCapture capture(state.key,
                                state.session_epoch,
                                state.control_epoch,
                                profile.verbs,
                                last_edge + 1,
                                cursor.last_command_sequence + 1);
    if (!capture.Capture(poll).refused.empty())
        return WishStatus::UnsupportedEdge;
    auto result = capture.Seal(state.tick + 1, 1);
    if (result.status != body::SealStatus::Ok)
        return WishStatus::RenewEpoch;
    auto& command = result.commands.front();
    if (capture.waiting_edges() != 0 || body::EncodedIntentSize(command) > limits.command_bytes)
        return WishStatus::Capacity;
    out = std::move(command);
    return WishStatus::Ready;
}

} // namespace

bool WalkInput(const body::BodyState& state, float wish_x, float wish_z, body::PollInput& poll) {
    return ApplyWish(wish_x, wish_z, state, poll);
}

WishStatus SealLocalInput(const body::BodyProfile& profile,
                          const body::BodyState& state,
                          const body::PollInput& poll,
                          body::BodyIntentV1& out) {
    return Seal(profile, state, poll, out);
}

body::BodyKey BodyDecisionKey(const entt::registry& registry, entt::entity e) {
    if (const auto* owner = registry.try_get<BodyWishSource>(e))
        return owner->key;
    if (const auto* identity = registry.try_get<C::SimulationIdentityComponent>(e))
        return {body::BodyKind::Creature, identity->id, 0};
    return {};
}

bool SubmitBodyWish(BodyWishSource& source,
                    float wish_x,
                    float wish_z,
                    bool inert,
                    body::NavigationFollower* follower,
                    body::BodyEntry& entry) {
    if (!source.profile)
        return true;

    const auto& state = entry.ledger.state();
    const auto& profile = *source.profile;
    if (source.key != state.key || state.key.kind != body::BodyKind::Creature ||
        profile.plan != body::RigPlan::Biped || !(profile.capabilities & body::kCapBipedGait)) {
        source.status = WishStatus::InvalidProfile;
        return false;
    }

    entry.ledger.BindSupport(profile.verbs);
    // Preparation or settlement can retry. Never consume later requests or
    // advance a waypoint while the previous command is still sealed.
    if (source.sealed.tick == entry.ledger.next_tick()) {
        const auto status = entry.ledger.Admit(source.sealed).status;
        return status == body::AdmitStatus::Accepted || status == body::AdmitStatus::Duplicate;
    }

    auto& edges = source.edges;
    edges = {.peak = edges.peak};
    const auto refuse = [&](WishStatus status) {
        source.status = status;
        edges.rejected = edges.attempted;
        return false;
    };
    edges.attempted = static_cast<std::uint32_t>(std::min<std::size_t>(
        source.requests.edges.size(), std::numeric_limits<std::uint32_t>::max()));
    if (edges.attempted > profile.limits.edges_per_command)
        return refuse(WishStatus::Capacity);

    auto poll = source.requests;
    if (inert)
        poll = {};
    else if (!ApplyWish(wish_x, wish_z, state, poll))
        return refuse(WishStatus::InvalidWish);

    if (follower) {
        // Routed traversal requests come only from the checked next link.
        if (std::any_of(poll.edges.begin(), poll.edges.end(), TravelEdge))
            return refuse(WishStatus::UnsupportedEdge);
        if (inert) {
            follower->requested_sequence = 0;
            follower->requested_link = 0;
        } else {
            FollowRoute(*follower, {profile, follower->limits, state.stamina}, poll);
        }
    }
    edges.attempted = static_cast<std::uint32_t>(poll.edges.size());
    body::BodyIntentV1 command;
    auto status = Seal(profile, state, poll, command);
    if (status == WishStatus::Ready &&
        entry.ledger.Admit(command).status != body::AdmitStatus::Accepted)
        status = WishStatus::AdmissionFailed;
    if (status != WishStatus::Ready) {
        if (follower && !poll.edges.empty() && TravelEdge(poll.edges.back()))
            follower->requested_link = 0;
        return refuse(status);
    }

    if (follower || source.host_legality.has_value()) {
        if (follower && !command.edges.empty() && TravelEdge(command.edges.back()))
            follower->requested_sequence = command.edges.back().sequence;
        // Freeze only scalar navigation facts. A copied roster never calls
        // the planner. Losing the route also revokes its pending request.
        if (!source.host_legality.has_value())
            source.host_legality.emplace(std::move(entry.legality));
        const auto sequence = follower ? follower->requested_sequence : 0u;
        const auto reason = follower ? follower->replan : body::RouteReason::OffRoute;
        entry.legality = [sequence, reason, host = source.host_legality.value()](
                             const body::LegalityQuery& query) {
            if (TravelEdge(query.queued.edge) && sequence != query.queued.edge.sequence)
                return body::LegalityVerdict::Refuse(static_cast<std::uint8_t>(reason));
            return host ? host(query) : body::LegalityVerdict::Refuse(0);
        };
    }
    edges.accepted = edges.attempted;
    edges.peak = std::max(edges.peak, edges.accepted);
    source.sealed = std::move(command);
    source.status = WishStatus::Ready;
    source.requests.edges.clear();
    source.requests.look_yaw -= source.sealed.look_yaw;
    source.requests.look_pitch -= source.sealed.look_pitch;
    return true;
}

} // namespace luminumbra::ai
