#include "ai/CreatureTierTransfer.h"

#include "ai/CreatureCoarse.h"
#include "body/BodyRecordFields.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"
#include "components/InstinctComponents.h"
#include "components/ThirstComponents.h"
#include "props/PropCodec.h"

#include <entt/entity/registry.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace luminumbra::ai {
namespace {
namespace C = Luminumbra::Components;
namespace fields = body::record_fields;
using Tier = CreatureBodyTier;
using KeyOrder = std::tuple<body::BodyKind, std::uint64_t, std::uint32_t>;

KeyOrder Order(const body::BodyKey& key) {
    return {key.kind, key.id, key.generation};
}

struct Group {
    KeyOrder root;
    std::vector<std::size_t> members;
    std::int64_t distance_mm = std::numeric_limits<std::int64_t>::max();
    std::uint16_t outside_ticks = 0;
    bool active = true;
    bool pinned = false; // an interaction, or linked bodies
    bool settled = true;
    bool full = false;
    bool wanted = false;
    bool admitted = false;

    // Bodies that cannot leave come first, then interactions, then distance.
    int Rank() const {
        return full && !settled ? 0 : pinned ? 1 : 2;
    }
};

// Skips the ticks a suspended body did not live through. Everything that is measured
// against the clock moves with it, so no window expires and no action jumps ahead.
void SkipTo(CreatureBodyComponent& body, std::uint64_t tick) {
    auto& state = body.state;
    const auto gap = tick - state.tick;
    if (state.action_id != 0)
        state.action_start_tick += gap;
    for (auto& queued : state.ledger.queue)
        queued.receipt_tick += gap;
    for (auto& impulse : body.pending)
        impulse.tick += gap;
    state.tick = tick;
}

// Members are distinct, one of them is the root, and no parent creature is left behind.
// A missing child cannot be seen from here: callers take groups from the plan.
bool WholeGroup(std::span<CreatureBodyComponent* const> group) {
    if (group.empty() || group.size() > kMaxCreatureGroup)
        return false;
    const auto member = [&](const body::BodyKey& key) {
        return std::any_of(
            group.begin(), group.end(), [&](const auto* other) { return other->state.key == key; });
    };
    for (std::size_t i = 0; i < group.size(); ++i) {
        if (group[i] == nullptr)
            return false;
        for (std::size_t j = 0; j < i; ++j)
            if (group[j]->state.key == group[i]->state.key)
                return false;
    }
    if (group.size() == 1)
        return group[0]->link == CreatureLink::None ||
               group[0]->parent.kind != body::BodyKind::Creature;
    for (const auto* body : group)
        if (body->link != CreatureLink::None && !member(body->parent) &&
            body->parent.kind == body::BodyKind::Creature)
            return false;
    return std::count_if(group.begin(), group.end(), [&](const auto* body) {
               return body->link == CreatureLink::None || !member(body->parent);
           }) == 1;
}

// Calls visit(value, saved ppm) for each need that the coarse tier also ages.
template<class Visit>
void Needs(entt::registry& registry, entt::entity entity, Visit&& visit) {
    auto& coarse = registry.get<C::CreatureCoarseComponent>(entity);
    visit(registry.get<C::CreatureComponent>(entity).hunger, coarse.hunger_ppm);
    if (auto* thirst = registry.try_get<C::ThirstComponent>(entity))
        visit(thirst->thirst, coarse.thirst_ppm);
    if (auto* needs = registry.try_get<C::NeedsComponent>(entity))
        for (auto& need : needs->needs)
            for (auto& saved : coarse.needs)
                if (saved.name == need.name)
                    visit(need.pressure, saved.pressure_ppm);
}

int Travel(const std::array<std::int64_t, 3>& from, const std::array<std::int64_t, 3>& to) {
    const bool x = from[0] != to[0], z = from[2] != to[2];
    return x == z ? -1 : x ? 0 : 2;
}
} // namespace

bool CreatureBodySettled(const CreatureBodyComponent& body) {
    const auto& s = body.state;
    return s.action_id == 0 && s.ledger.queue.empty() && s.ledger.carry.held == 0 &&
           s.ledger.carry.active_holds == 0 && body.pending.empty() &&
           s.support.kind != body::SupportKind::None && s.support.kind != body::SupportKind::Body;
}

std::vector<CreatureTierDecision>
PlanCreatureTiers(std::span<const CreatureTierCandidate> candidates,
                  const CreatureTierRules& rules) {
    if (rules.enter_mm < 0 || rules.leave_mm < rules.enter_mm || rules.bin_mm <= 0 ||
        rules.leave_ticks == 0)
        throw std::invalid_argument("invalid creature tier rules");
    std::map<KeyOrder, std::size_t> index;
    std::vector<const CreatureBodyComponent*> bodies;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto* body = candidates[i].body;
        if (body == nullptr || candidates[i].distance_mm < 0 ||
            !index.emplace(Order(body->state.key), i).second)
            throw std::invalid_argument("invalid creature tier candidate");
        bodies.push_back(body);
    }

    std::map<KeyOrder, Group> by_root;
    for (const auto& [order, i] : index) {
        const auto& candidate = candidates[i];
        const auto& body = *candidate.body;
        auto root = body.state.key;
        const auto* step = &body;
        for (std::size_t depth = 0; step && step->link != CreatureLink::None; ++depth) {
            const auto parent = index.find(Order(step->parent));
            if (depth == kMaxCreatureGroup ||
                (parent == index.end() && step->parent.kind == body::BodyKind::Creature))
                throw std::invalid_argument("invalid creature tier group");
            root = step->parent;
            step = parent == index.end() ? nullptr : bodies[parent->second];
        }
        auto& group = by_root[Order(root)];
        group.root = Order(root);
        group.members.push_back(i);
        // Relative motion before the next plan counts as distance already covered.
        const auto closing = static_cast<std::int64_t>(std::max(candidate.closing_mm_s, 0)) *
                             rules.cadence_ticks / body::kTickDivisor;
        group.distance_mm =
            std::min(group.distance_mm, std::max<std::int64_t>(candidate.distance_mm - closing, 0));
        group.active &= candidate.region_active;
        group.pinned |= candidate.interaction || body.link != CreatureLink::None;
        group.settled &= CreatureBodySettled(body);
        group.full |= body.tier == Tier::Full;
        group.outside_ticks = std::max(group.outside_ticks, body.outside_ticks);
    }

    std::vector<Group*> order;
    for (auto& [root, group] : by_root) {
        if (group.members.size() > kMaxCreatureGroup)
            throw std::invalid_argument("invalid creature tier group");
        if (!group.active)
            continue; // a frozen region spends no tick, so the counter stands still too
        if (group.full && !group.pinned && group.distance_mm > rules.leave_mm)
            group.outside_ticks =
                static_cast<std::uint16_t>(std::min(group.outside_ticks + 1, int{UINT16_MAX}));
        else
            group.outside_ticks = 0;
        group.wanted = group.pinned || !group.settled ||
                       (group.full ? group.outside_ticks < rules.leave_ticks
                                   : group.distance_mm <= rules.enter_mm);
        if (group.wanted)
            order.push_back(&group);
    }
    std::sort(order.begin(), order.end(), [&](const Group* a, const Group* b) {
        return std::tuple{a->Rank(), a->distance_mm / rules.bin_mm, a->root} <
               std::tuple{b->Rank(), b->distance_mm / rules.bin_mm, b->root};
    });
    std::size_t free = rules.owner_budget;
    for (auto* group : order) {
        group->admitted = group->members.size() <= free;
        if (group->admitted)
            free -= group->members.size();
    }

    std::vector<CreatureTierDecision> decisions(candidates.size());
    for (const auto& [root, group] : by_root)
        for (const auto i : group.members) {
            auto& decision = decisions[i];
            decision.key = bodies[i]->state.key;
            decision.outside_ticks = group.active ? group.outside_ticks : bodies[i]->outside_ticks;
            decision.deferred = group.wanted && !group.admitted;
            decision.tier = !group.active || decision.deferred ? Tier::Suspended
                            : group.wanted                     ? Tier::Full
                                                               : Tier::Coarse;
        }
    std::sort(decisions.begin(), decisions.end(), [](const auto& a, const auto& b) {
        return Order(a.key) < Order(b.key);
    });
    return decisions;
}

CreatureTransfer PromoteCreatureGroup(body::BodyRegistry& pool,
                                      std::span<CreatureBodyComponent* const> group,
                                      std::span<const std::span<const body::SweepCandidate>> scenes,
                                      std::uint64_t tick) {
    if (!WholeGroup(group) || scenes.size() != group.size())
        return CreatureTransfer::Invalid;
    std::vector<CreatureBodyComponent> next;
    std::vector<body::BodyEntry> entries;
    for (std::size_t i = 0; i < group.size(); ++i) {
        const auto& body = *group[i];
        if (body.tier == Tier::Full || body.state.tick > tick ||
            pool.Find(body.state.key) != nullptr)
            return CreatureTransfer::Invalid;
        if (body.tier == Tier::Coarse && body.state.tick != tick)
            return CreatureTransfer::Stale;
        auto& copy = next.emplace_back(body);
        SkipTo(copy, tick);
        copy.tier = Tier::Full;
        // The full step does not follow the route. A later coarse trip starts a new one.
        copy.route_digest = 0;
        copy.route_cursor = 0;
        if (!body::ValidContinuationState(copy.state, copy.shapes, copy.pending))
            return CreatureTransfer::Invalid;
        auto& entry = entries.emplace_back(copy.state, copy.shapes);
        entry.pending = copy.pending;
        const auto clearance = body::CheckClearance(entry, scenes[i]);
        if (clearance != body::BodyClearance::Clear)
            return clearance == body::BodyClearance::Blocked ? CreatureTransfer::Blocked
                                                             : CreatureTransfer::Unsupported;
    }
    // Every key is new and distinct, so no Add below can refuse.
    for (std::size_t i = 0; i < group.size(); ++i) {
        static_cast<void>(pool.Add(std::move(entries[i])));
        *group[i] = std::move(next[i]);
    }
    return CreatureTransfer::Moved;
}

bool CaptureCreatureBody(const body::BodyRegistry& pool, CreatureBodyComponent& body) {
    const auto* entry = pool.Find(body.state.key);
    if (entry == nullptr || body.tier != Tier::Full)
        return false;
    body.state = entry->ledger.state();
    body.shapes = entry->shapes;
    body.pending = entry->pending;
    return true;
}

CreatureTransfer DemoteCreatureGroup(body::BodyRegistry& pool,
                                     std::span<CreatureBodyComponent* const> group,
                                     CreatureBodyTier to,
                                     std::uint64_t tick) {
    if (!WholeGroup(group) || to == Tier::Full)
        return CreatureTransfer::Invalid;
    std::vector<CreatureBodyComponent> next;
    for (const auto* body : group) {
        auto& copy = next.emplace_back(*body);
        if (!CaptureCreatureBody(pool, copy) || copy.state.tick != tick)
            return CreatureTransfer::Invalid;
        if (to == Tier::Coarse &&
            (!CreatureBodySettled(copy) || copy.link != CreatureLink::None || group.size() > 1))
            return CreatureTransfer::Unsettled;
        copy.tier = to;
        if (to == Tier::Coarse)
            copy.outside_ticks = 0;
    }
    for (std::size_t i = 0; i < group.size(); ++i) {
        static_cast<void>(pool.Remove(next[i].state.key));
        *group[i] = std::move(next[i]);
    }
    return CreatureTransfer::Moved;
}

CreatureTransfer SuspendCoarseCreature(CreatureBodyComponent& body, std::uint64_t tick) {
    if (body.tier != Tier::Coarse || body.state.tick > tick)
        return CreatureTransfer::Invalid;
    if (body.state.tick != tick)
        return CreatureTransfer::Stale;
    body.tier = Tier::Suspended;
    return CreatureTransfer::Moved;
}

CreatureTransfer ResumeCoarseCreature(CreatureBodyComponent& body, std::uint64_t tick) {
    if (body.tier != Tier::Suspended || body.state.tick > tick)
        return CreatureTransfer::Invalid;
    if (!CreatureBodySettled(body) || body.link != CreatureLink::None)
        return CreatureTransfer::Unsettled;
    SkipTo(body, tick);
    body.tier = Tier::Coarse;
    return CreatureTransfer::Moved;
}

std::uint64_t CreatureRouteDigest(const CreatureRoute& route) {
    if (route.segments.empty() || route.segments.size() > kMaxCreatureRouteSegments)
        return 0;
    Luminumbra::Props::Codec::Writer writer;
    auto from = route.start_mm;
    for (const auto v : from)
        writer.put(v);
    bool crossed = false; // once on Z, a route does not turn back to X
    for (const auto& segment : route.segments) {
        for (const auto v : segment.end_mm)
            if (v < -body::kAnchorLimitMm || v >= body::kAnchorLimitMm)
                return 0;
        const int axis = Travel(from, segment.end_mm);
        if (axis < 0 || (axis == 0 && crossed) || segment.yaw < 0 ||
            segment.yaw >= body::kYawUnitsPerTurn || segment.medium > body::kMediumMax ||
            segment.support.kind == body::SupportKind::None ||
            segment.support.kind == body::SupportKind::Body)
            return 0;
        const auto at = static_cast<std::size_t>(axis);
        const auto length = segment.end_mm[at] - from[at];
        const auto rise = segment.end_mm[1] - from[1];
        // Steeper than 45 degrees is not a walk between two resting poses.
        if (std::abs(length) > kMaxCreatureSegmentMm || std::abs(rise) > std::abs(length))
            return 0;
        crossed = axis == 2;
        for (const auto v : segment.end_mm)
            writer.put(v);
        writer.put(static_cast<std::uint8_t>(segment.support.kind));
        writer.put(segment.support.support_id);
        for (const auto v : segment.support.local_mm)
            writer.put(v);
        for (const auto v : segment.support.normal)
            writer.put(v);
        writer.put(segment.medium);
        writer.put(segment.yaw);
        from = segment.end_mm;
    }
    const auto digest = body::HashBytes(fields::Bytes(writer.bytes));
    return digest != 0 ? digest : 1;
}

bool BeginCreatureRoute(CreatureBodyComponent& body, const CreatureRoute& route) {
    const auto digest = CreatureRouteDigest(route);
    if (digest == 0 || body.tier != Tier::Coarse || body.state.position_mm != route.start_mm)
        return false;
    body.route_digest = digest;
    body.route_cursor = 0;
    return true;
}

CoarseTravel AdvanceCoarseCreature(CreatureBodyComponent& body,
                                   const CreatureRoute* route,
                                   std::uint32_t speed_mm_s,
                                   std::uint64_t tick) {
    // About a thousand years of ticks, which keeps the distance inside 64 bits.
    constexpr std::uint64_t kMaxVisitTicks = std::uint64_t{1} << 40;
    if (body.tier != Tier::Coarse || tick < body.state.tick ||
        tick - body.state.tick > kMaxVisitTicks || speed_mm_s > kMaxCoarseSpeedMmS)
        return CoarseTravel::Invalid;
    if (body.route_digest != 0 &&
        (route == nullptr || CreatureRouteDigest(*route) != body.route_digest ||
         body.route_cursor >= route->segments.size()))
        return CoarseTravel::Invalid;

    auto& s = body.state;
    // Distance still to spend, in 1/30 mm.
    auto budget = static_cast<std::int64_t>((tick - s.tick) * speed_mm_s);
    if (tick != s.tick)
        s.velocity_mm_s = {};
    s.tick = tick;
    if (body.route_digest == 0)
        return CoarseTravel::Idle;
    while (body.route_cursor < route->segments.size()) {
        const auto& segment = route->segments[body.route_cursor];
        if (segment.edge == CreatureRouteEdge::Frozen)
            return CoarseTravel::Waiting;
        if (segment.edge != CreatureRouteEdge::Open)
            return CoarseTravel::NeedsPromotion;
        if (budget == 0)
            return CoarseTravel::Moving;
        const auto& from = body.route_cursor == 0 ? route->start_mm
                                                  : route->segments[body.route_cursor - 1].end_mm;
        const auto axis = static_cast<std::size_t>(Travel(from, segment.end_mm));
        const std::int64_t way = segment.end_mm[axis] > from[axis] ? 1 : -1;
        const auto left = (segment.end_mm[axis] - s.position_mm[axis]) * way * body::kTickDivisor -
                          s.position_residual[axis] * way;
        s.yaw = segment.yaw;
        s.medium = segment.medium;
        s.support = segment.support;
        if (budget >= left) {
            budget -= std::max<std::int64_t>(left, 0);
            s.position_mm = segment.end_mm;
            s.position_residual = {};
            s.velocity_mm_s = {};
            ++body.route_cursor;
            continue;
        }
        const auto moved = budget * way + s.position_residual[axis];
        s.position_mm[axis] += moved / body::kTickDivisor;
        s.position_residual[axis] = static_cast<std::int32_t>(moved % body::kTickDivisor);
        const auto length = (segment.end_mm[axis] - from[axis]) * way;
        const auto done = (s.position_mm[axis] - from[axis]) * way;
        s.position_mm[1] = from[1] + (segment.end_mm[1] - from[1]) * done / length;
        s.velocity_mm_s[axis] = static_cast<std::int32_t>(way * speed_mm_s);
        return CoarseTravel::Moving;
    }
    body.route_digest = 0;
    body.route_cursor = 0;
    return CoarseTravel::Arrived;
}

void PublishCreatureBody(entt::registry& registry, entt::entity entity) {
    const auto& body = registry.get<CreatureBodyComponent>(entity);
    const auto& s = body.state;
    auto position = registry.get<C::TransformComponent>(entity).position;
    const auto place = [](float& metres, std::int64_t mm, float shown) {
        if (metres != shown && CreatureMillimetres(metres) != mm)
            metres = shown;
    };
    place(position.x, s.position_mm[0], CreatureHorizontalMetres(s.position_mm[0]));
    place(position.y,
          s.position_mm[1],
          static_cast<float>(static_cast<double>(s.position_mm[1]) / 1000));
    place(position.z, s.position_mm[2], CreatureHorizontalMetres(s.position_mm[2]));
    if (position != registry.get<C::TransformComponent>(entity).position) {
        registry.patch<C::TransformComponent>(
            entity, [&](auto& transform) { transform.position = position; });
    }
    auto& motion = registry.get<C::CreatureLocomotionStateComponent>(entity);
    const auto speed = [](float& metres, std::int32_t mm) {
        if (std::lround(static_cast<double>(metres) * 1000) != mm)
            metres = static_cast<float>(static_cast<double>(mm) / 1000);
    };
    speed(motion.velocity_x, s.velocity_mm_s[0]);
    speed(motion.velocity_y, s.velocity_mm_s[1]);
    speed(motion.velocity_z, s.velocity_mm_s[2]);
    motion.grounded = s.support.kind != body::SupportKind::None;
    auto& coarse = registry.get<C::CreatureCoarseComponent>(entity);
    if (body.tier == Tier::Coarse && coarse.tier == C::CreatureTier::Full) {
        coarse.tier = C::CreatureTier::Coarse;
        coarse.needs.clear();
        if (const auto* needs = registry.try_get<C::NeedsComponent>(entity))
            for (const auto& need : needs->needs)
                coarse.needs.push_back({need.name, 0});
        Needs(registry, entity, [](const float& value, std::uint32_t& ppm) {
            ppm = coarse_detail::Pressure(value);
        });
    } else if (body.tier == Tier::Full && coarse.tier == C::CreatureTier::Coarse) {
        coarse.tier = C::CreatureTier::Full;
        // Only a need that aged in coarse time gets a new value.
        Needs(registry, entity, [](float& value, const std::uint32_t& ppm) {
            if (coarse_detail::Pressure(value) != ppm)
                value = static_cast<float>(static_cast<double>(ppm) / coarse_detail::kPpm);
        });
    }
    coarse.x_mm = s.position_mm[0];
    coarse.y_mm = s.position_mm[1];
    coarse.z_mm = s.position_mm[2];
}

} // namespace luminumbra::ai
