// The tick of LooseProps: hands, pushes, solver islands, damage and rest.

#include "../core/SimulationClock.h"
#include "LoosePropIsland.h"
#include "SceneSolids.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <tuple>
#include <utility>

namespace Luminumbra::world {
namespace {

constexpr double kDt = 1.0 / luminumbra::core::SimulationClock::kCanonicalTickRateHz;
constexpr double kGravity = 9.81;    // of the solver
constexpr double kMaxSpeed = 40.0;   // m/s
constexpr double kLiveRange = 128.0; // from a player
constexpr double kWalkerHeight = 1.7;
constexpr std::uint64_t kGroundCheckTicks = 15;
constexpr double kGroundCheckRange = 12.0;
constexpr double kDrop = 0.15;                // a prop falls when its ground is this much lower
constexpr std::uint64_t kMaxIslandAge = 1800; // one minute
constexpr double kIslandReach = 8.0;          // from the first body
// An island knows the solids this far from its origin, and opens again before a body gets there.
constexpr double kSolidRange = 18.0;
constexpr double kSolidLeave = 12.0;
constexpr std::size_t kMaxSolids = 31;
constexpr double kStep = 1.3; // a prop inside a block no higher than this is put on top
constexpr double kWaterDensity = 1000.0;

double Length(const glm::dvec3& v) {
    return std::sqrt(glm::dot(v, v));
}
double Level(const glm::dvec3& v) {
    return std::sqrt(v.x * v.x + v.z * v.z);
}
glm::vec3 Clamped(const glm::dvec3& v, double limit) {
    const double length = Length(v);
    return glm::vec3(length > limit ? v * (limit * 0.999 / length) : v);
}
// Bodies this close can meet in this tick.
double LinkDistance(double reach_a, double reach_b, double speed) {
    return reach_a + reach_b + 0.3 + 2.0 * kDt * speed;
}
bool AtRest(LoosePropState state) {
    return state == LoosePropState::Resting || state == LoosePropState::Afloat;
}

} // namespace

void LooseProps::Advance(std::uint64_t tick, const PropWorld& world) {
    m_adoption = Decide();
    if (m_adoption == Adoption::Fresh)
        m_adoption = Adoption::Placed;
    m_restored = false;
    if (m_adoption != Adoption::Placed || !m_kinds)
        return;
    m_tick = tick;
    m_sequence = 0;
    MoveHeld(world);
    CheckGround(world);
    PushFromWalkers(world);
    OpenIslands(world);
    std::vector<Hit> hits;
    StepIslands(world, hits);
    for (const auto& hit : hits)
        Damage(hit.id, hit.energy_j);
    SettleFar(world);
    for (const auto& island : m_islands)
        island->inputs.clear();
}

void LooseProps::MoveHeld(const PropWorld& world) {
    std::vector<std::uint64_t> held;
    for (const auto& prop : m_props)
        if (prop.holder != 0)
            held.push_back(prop.id);
    for (const auto id : held) {
        // A push can add records, so look each one up again.
        auto& prop = *Touch(id);
        const auto* shape = ShapeOf(prop);
        const auto walker = std::ranges::find(world.walkers, prop.holder, &PropWalker::body);
        if (!shape || walker == world.walkers.end()) {
            prop.holder = 0;
            if (prop.state == LoosePropState::Held)
                prop.state = LoosePropState::Loose;
            continue;
        }
        const auto& forward = walker->forward;
        if (prop.state == LoosePropState::Held) {
            // In front of the chest, turned with the player.
            const double w = std::sqrt(std::max(0.0, (1.0 + forward.z) / 2.0));
            prop.rotation =
                glm::quat(glm::normalize(w > 0.0001 ? glm::dquat(w, 0.0, forward.x / (2.0 * w), 0.0)
                                                    : glm::dquat(0.0, 0.0, 1.0, 0.0)));
            prop.rotation = glm::normalize(prop.rotation);
            const auto center = walker->feet + forward * std::max(0.6, 0.35 + shape->reach) +
                                glm::dvec3(0, 0.95, 0);
            prop.position = center - glm::dvec3(prop.rotation * shape->center);
            prop.ground = walker->feet.y;
            continue;
        }
        // Dragged along the ground, a little in front of the feet.
        const auto center = CenterOf(prop);
        const auto away = walker->feet + forward * std::max(1.1, 0.6 + shape->reach) - center;
        const auto to_feet = walker->feet - center;
        if (Length(to_feet) > 3.0 + shape->reach) {
            prop.holder = 0;
            continue;
        }
        auto wanted = away * 4.0 + walker->velocity;
        wanted.y = 0;
        wanted = glm::dvec3(Clamped(wanted, 4.0));
        const auto change = wanted - glm::dvec3(prop.velocity.x, 0, prop.velocity.z);
        if (AtRest(prop.state) && Level(away) < 0.15)
            continue;
        if (Length(change) < 0.05)
            continue;
        constexpr double kGrip = 900.0 * kDt; // N s in one tick
        const double mass = shape->Kilograms();
        Push(prop.id,
             glm::dvec3(Clamped(change * mass + change * (0.6 * kGravity * kDt * mass /
                                                          std::max(0.05, Length(change))),
                                kGrip)));
    }
}

void LooseProps::CheckGround(const PropWorld& world) {
    if (m_tick % kGroundCheckTicks != 0)
        return;
    std::set<std::uint64_t> checked;
    for (const auto& walker : world.walkers)
        for (const auto& prop : Near(walker.feet, kGroundCheckRange)) {
            if (!AtRest(prop.state) || !checked.insert(prop.id).second || !LostSupport(prop, world))
                continue;
            if (auto* record = Touch(prop.id)) {
                CloseIslandOf(prop.id);
                record->state = LoosePropState::Loose;
                WakeAbove(*record);
            }
        }
}

bool LooseProps::LostSupport(const LooseProp& prop, const PropWorld& world) const {
    // Water that rose or fell a little moves nothing.
    constexpr double kLess = 0.85, kMore = 1.15;
    const auto afloat = FloatOf(prop, world);
    const double carried = afloat ? afloat->share * afloat->lift : 0.0;
    if (carried > kMore)
        return true;
    if (prop.state == LoosePropState::Afloat)
        return carried < kLess;
    const auto hit = world.ground({prop.position.x, prop.ground + 0.5, prop.position.z});
    return hit.status == PropGroundHit::Status::None ||
           (hit.status == PropGroundHit::Status::Found && hit.y < prop.ground - kDrop) ||
           HangsInAir(prop, world);
}

// The rock or the prop that a resting prop lay on can go away while the ground stays.
bool LooseProps::HangsInAir(const LooseProp& prop, const PropWorld& world) const {
    const auto* shape = ShapeOf(prop);
    if (!shape || !world.solids)
        return false;
    const auto up = ExtentAlong(*shape, prop.rotation, {0, 1, 0});
    const auto middle = prop.position + up.center;
    const double bottom = middle.y - up.half;
    if (bottom - prop.ground <= kDrop)
        return false;
    // A long prop can span a hollow, so the ground counts under its edges too.
    const double wide = ExtentAlong(*shape, prop.rotation, {1, 0, 0}).half;
    const double deep = ExtentAlong(*shape, prop.rotation, {0, 0, 1}).half;
    for (const auto& [x, z] :
         {std::pair{-wide, -deep}, {-wide, deep}, {wide, -deep}, {wide, deep}}) {
        const auto hit = world.ground({middle.x + x, middle.y, middle.z + z});
        if (hit.status != PropGroundHit::Status::Found || hit.y >= bottom - kDrop)
            return false;
    }
    constexpr double kTouch = 0.1;
    const auto blocks = world.solids(middle, shape->reach + 1.0);
    if (std::ranges::any_of(blocks, [&](const PropBlock& block) {
            const glm::dquat turn(block.rotation);
            const auto away = glm::inverse(turn) * (middle - block.center);
            for (int axis = 0; axis < 3; ++axis) {
                glm::dvec3 along(0.0);
                along[axis] = 1.0;
                if (std::abs(away[axis]) >
                    block.half[axis] + ExtentAlong(*shape, prop.rotation, turn * along).half +
                        kTouch)
                    return false;
            }
            return true;
        }))
        return false;
    const auto center = CenterOf(prop);
    return std::ranges::none_of(Near(center, shape->reach + 2.0), [&](const LooseProp& other) {
        const auto* below = ShapeOf(other);
        return other.id != prop.id && below && AtRest(other.state) &&
               Length(CenterOf(other) - center) <= shape->reach + below->reach + kTouch;
    });
}

void LooseProps::PushFromWalkers(const PropWorld& world) {
    for (const auto& walker : world.walkers) {
        const double speed = Level(walker.velocity);
        if (!(speed > 0.3))
            continue;
        const auto way = glm::dvec3(walker.velocity.x, 0, walker.velocity.z) / speed;
        for (const auto& prop : Near(walker.feet, 4.0)) {
            const auto* shape = ShapeOf(prop);
            const double mass = shape->Kilograms();
            if (prop.state == LoosePropState::Held || prop.holder == walker.body || mass > kPushKg)
                continue;
            const auto extent = ExtentAlong(*shape, prop.rotation, {0, 1, 0});
            const double middle = prop.position.y + extent.center.y;
            if (middle + extent.half < walker.feet.y + 0.05 ||
                middle - extent.half > walker.feet.y + kWalkerHeight)
                continue;
            const auto away = CenterOf(prop) - walker.feet;
            const double distance = Level(away);
            const auto toward = distance > 0.001 ? glm::dvec3(away.x, 0, away.z) / distance : way;
            const auto side = ExtentAlong(*shape, prop.rotation, toward);
            const double closing = glm::dot(way, toward);
            if (distance > side.half + 0.35 || closing <= 0.2)
                continue;
            const double gap = speed * closing - glm::dot(glm::dvec3(prop.velocity), toward);
            if (gap <= 0.05)
                continue;
            constexpr double kShoulder = 20.0; // N s in one tick
            Push(prop.id, toward * std::min(kShoulder, mass * gap + 0.6 * mass * kGravity * kDt));
        }
    }
}

void LooseProps::Push(std::uint64_t id, const glm::dvec3& impulse) {
    if (auto* island = IslandOf(id)) {
        island->inputs.push_back({.body = id,
                                  .actor = 1,
                                  .sequence = ++m_sequence,
                                  .cause = Systems::PropWake::Impulse,
                                  .impulse = PropArray(glm::vec3(impulse))});
        return;
    }
    auto* prop = Touch(id);
    if (!prop)
        return;
    const bool rested = AtRest(prop->state);
    prop->state = LoosePropState::Loose;
    prop->velocity =
        Clamped(glm::dvec3(prop->velocity) + impulse / ShapeOf(*prop)->Kilograms(), kMaxSpeed);
    if (rested)
        WakeAbove(*prop);
}

// --- Islands ---

void LooseProps::OpenIslands(const PropWorld& world) {
    std::set<std::uint64_t> refused;
    while (m_islands.size() < kMaxIslands) {
        // The fastest one leads, because its ground matters most.
        const LooseProp* lead = nullptr;
        double best = -1;
        for (const auto& prop : m_props) {
            if (prop.state != LoosePropState::Loose || refused.contains(prop.id) ||
                !ShapeOf(prop) || IslandOf(prop.id))
                continue;
            const bool live = std::ranges::any_of(world.walkers, [&](const PropWalker& walker) {
                return Length(walker.feet - prop.position) <= kLiveRange;
            });
            const double speed = glm::dot(glm::dvec3(prop.velocity), glm::dvec3(prop.velocity));
            if (live && speed > best) {
                lead = &prop;
                best = speed;
            }
        }
        if (!lead)
            return;
        const auto id = lead->id;
        if (!OpenIsland(id, world)) {
            refused.insert(id);
            if (auto* prop = Touch(id))
                RestOnGround(*prop, world);
        }
    }
}

std::vector<std::uint64_t> LooseProps::Companions(std::uint64_t lead) {
    std::vector<std::uint64_t> members{lead};
    const auto start = Record(lead)->position;
    for (std::size_t next = 0; next < members.size(); ++next) {
        const auto prop = *Record(members[next]);
        const double reach = ShapeOf(prop)->reach;
        const double speed = Length(prop.velocity);
        const auto center = CenterOf(prop);
        for (const auto& other : Near(center, LinkDistance(reach, 4.0, speed + kMaxSpeed))) {
            if (members.size() == kMaxIslandBodies)
                break;
            if (other.state == LoosePropState::Held ||
                std::ranges::find(members, other.id) != members.end() ||
                Length(other.position - start) > kIslandReach || IslandOf(other.id))
                continue;
            double link = LinkDistance(
                ShapeOf(other)->reach, reach, std::max(speed, Length(glm::dvec3(other.velocity))));
            if (prop.state == LoosePropState::Loose && other.state == LoosePropState::Loose)
                link += 0.3;
            if (Length(CenterOf(other) - center) > link || !Touch(other.id))
                continue;
            members.push_back(other.id);
        }
    }
    std::ranges::sort(members);
    return members;
}

bool LooseProps::OpenIsland(std::uint64_t lead, const PropWorld& world) {
    const auto members = Companions(lead);
    const auto start = Record(lead)->position;
    auto island = std::make_unique<Island>();
    island->serial = m_next_island;
    island->lead = lead;
    island->origin = glm::floor(start);
    // The ground of a prop may be above its origin after a fall into a slope.
    const auto ground = [&](double x, double z) -> std::optional<double> {
        for (const double above : {1.0, 6.0}) {
            const auto hit = world.ground({x, start.y + above, z});
            if (hit.status == PropGroundHit::Status::Found)
                return hit.y;
        }
        return std::nullopt;
    };
    const double height = ground(start.x, start.z).value_or(Record(lead)->ground);
    constexpr double kProbe = 0.75;
    const auto slope = [&](double dx, double dz) {
        const auto low = ground(start.x - dx, start.z - dz);
        const auto high = ground(start.x + dx, start.z + dz);
        return low && high ? (*high - *low) / (2.0 * kProbe) : 0.0;
    };
    double rise_x = slope(kProbe, 0), rise_z = slope(0, kProbe);
    constexpr double kSteepest = 1.3;
    if (const double rise = std::sqrt(rise_x * rise_x + rise_z * rise_z); rise > kSteepest) {
        rise_x *= kSteepest / rise;
        rise_z *= kSteepest / rise;
    }
    const auto normal = glm::normalize(glm::dvec3(-rise_x, 1.0, -rise_z));
    const auto foot = glm::dvec3(start.x, height, start.z) - island->origin;
    if (std::abs(height - island->origin.y) > 512.0)
        return false;
    island->scene.floor_normal = PropArray(glm::normalize(glm::vec3(normal)));
    island->scene.floor_y = static_cast<float>(glm::dot(normal, foot) / normal.y);

    for (const auto id : members) {
        const auto& prop = *Record(id);
        const auto* shape = ShapeOf(prop);
        Systems::PropBody body;
        body.id = id;
        body.asleep = prop.state != LoosePropState::Loose;
        auto position = prop.position - island->origin;
        const auto extent = ExtentAlong(*shape, prop.rotation, normal);
        const double depth = glm::dot(position + extent.center - foot, normal) - extent.half;
        if (depth < -0.005)
            position -= normal * depth;
        body.position = PropArray(glm::vec3(position));
        body.rotation = {prop.rotation.x, prop.rotation.y, prop.rotation.z, prop.rotation.w};
        if (!body.asleep) {
            body.velocity = PropArray(Clamped(prop.velocity, kMaxSpeed));
            body.spin = PropArray(Clamped(prop.spin, shape->max_spin));
        }
        island->kinds.emplace(id, prop.kind);
        island->scene.bodies.push_back(std::move(body));
    }
    AddObstacles(*island, world);
    island->solver = std::make_unique<Systems::PropIsland>();
    if (!SceneOf(*island) || !island->solver->Open(island->scene, m_kinds->Materials()))
        return false;
    ++m_next_island;
    m_islands.push_back(std::move(island));
    return true;
}

void LooseProps::TrunksChanged(const World::GrownChange& change) noexcept {
    // TakeMotion has already recorded each moving prop. Retire affected solvers now so
    // even an intervening checkpoint reopens them from that motion on the next step.
    std::erase_if(m_islands, [&](const auto& island) {
        return std::ranges::any_of(change.bounds, [&](const auto& box) {
            const auto distance = Length(glm::dvec3(box.center) - island->origin);
            return distance <= kSolidRange + Length(glm::dvec3(box.half_extents));
        });
    });
}

void LooseProps::AddObstacles(Island& island, const PropWorld& world) const {
    if (!world.solids)
        return;
    auto blocks = world.solids(island.origin, kSolidRange);
    std::ranges::sort(blocks, {}, [&](const PropBlock& block) {
        const auto away = block.center - island.origin;
        return std::tuple{glm::dot(away, away), away.x, away.y, away.z};
    });
    blocks.resize(std::min(blocks.size(), kMaxSolids));
    for (const auto& block : blocks) {
        const auto& q = block.rotation;
        island.scene.obstacles.push_back({PropArray(glm::vec3(block.center - island.origin)),
                                          PropArray(block.half),
                                          {q.x, q.y, q.z, q.w},
                                          {}});
    }
    // A prop that was set down or left inside a low rock lies on it instead.
    for (auto& body : island.scene.bodies) {
        if (body.asleep)
            continue;
        const auto& prop = *Record(body.id);
        const auto extent = ExtentAlong(*ShapeOf(prop), prop.rotation, {0, 1, 0});
        const auto middle = island.origin + glm::dvec3(PropVec(body.position)) + extent.center;
        const double bottom = middle.y - extent.half;
        if (const auto top = BlockUnder(blocks, middle, bottom + 0.005, bottom + kStep))
            body.position[1] += static_cast<float>(*top - bottom);
    }
}

LooseProps::Course LooseProps::TakeMotion(const Island& island,
                                          std::uint64_t id,
                                          const PropWorld& world,
                                          glm::vec3& after) {
    const auto found = island.solver->Motion(id);
    if (!found)
        return Course::Still;
    const auto& motion = *found;
    after = PropVec(motion.velocity);
    auto& prop = *Touch(id);
    if (!motion.active) {
        if (prop.state == LoosePropState::Loose) {
            // Settled, and so exactly where the solver left it.
            prop.state = LoosePropState::Resting;
            prop.velocity = prop.spin = glm::vec3(0.0f);
            const auto hit = world.ground({prop.position.x, CenterOf(prop).y, prop.position.z});
            if (hit.status == PropGroundHit::Status::Found)
                prop.ground = hit.y;
        }
        return Course::Still;
    }
    prop.state = LoosePropState::Loose;
    prop.position = island.origin + glm::dvec3(PropVec(motion.position));
    prop.rotation = glm::normalize(
        glm::quat(motion.rotation[3], motion.rotation[0], motion.rotation[1], motion.rotation[2]));
    prop.velocity = after;
    prop.spin = PropVec(motion.spin);
    const double speed = Length(prop.velocity);

    bool leaves = false;
    // Another floor when this one is no longer the ground below.
    if ((speed > 0.3 && island.age >= 6) || (id == island.lead && island.age >= 30))
        leaves = LeavesFloor(island, prop, speed, world);
    // Another member when it comes near a prop that this solver does not know.
    if (speed >= 0.1 && island.kinds.size() < kMaxIslandBodies)
        leaves = MeetsStranger(island, prop, speed) || leaves;
    if (world.solids && Length(prop.position - island.origin) > kSolidLeave)
        leaves = true;
    return leaves ? Course::Leaving : Course::Moving;
}

bool LooseProps::LeavesFloor(const Island& island,
                             LooseProp& prop,
                             double speed,
                             const PropWorld& world) const {
    const auto hit = world.ground({prop.position.x, prop.position.y + 1.0, prop.position.z});
    const double floor = island.FloorAt(prop.position.x, prop.position.z);
    if (hit.status == PropGroundHit::Status::Found) {
        prop.ground = hit.y;
        // High above both, as in deep water, the slope below does not matter yet.
        if (prop.position.y - std::max(hit.y, floor) >
            1.0 + 2.0 * ShapeOf(prop)->reach + 2.0 * kDt * speed)
            return false;
        return std::abs(hit.y - floor) > (speed > 0.3 ? 0.08 : 0.12);
    }
    return hit.status == PropGroundHit::Status::None && prop.position.y - floor < 1.0 &&
           prop.ground - floor > 0.12;
}

bool LooseProps::MeetsStranger(const Island& island, const LooseProp& prop, double speed) {
    const auto center = CenterOf(prop);
    const double reach = ShapeOf(prop)->reach;
    return std::ranges::any_of(
        Near(center, LinkDistance(reach, 4.0, speed)), [&](const LooseProp& other) {
            return other.state != LoosePropState::Held && !island.kinds.contains(other.id) &&
                   !IslandOf(other.id) &&
                   Length(CenterOf(other) - center) <=
                       LinkDistance(reach, ShapeOf(other)->reach, speed) - 0.05;
        });
}

void LooseProps::CollectHits(const Systems::PropStep& step,
                             const Velocities& before,
                             const Velocities& after,
                             const Velocities& pushed,
                             std::vector<Hit>& hits) const {
    std::set<std::uint64_t> struck;
    for (const auto& contact : step.contacts)
        if (contact.onset)
            for (const auto id : {contact.first, contact.second})
                if (id != 0)
                    struck.insert(id);
    const auto of = [](const Velocities& velocities, std::uint64_t id) {
        const auto found = velocities.find(id);
        return found != velocities.end() ? glm::dvec3(found->second) : glm::dvec3(0.0);
    };
    for (const auto id : struck) {
        const auto& prop = *Record(id);
        const double mass = ShapeOf(prop)->Kilograms();
        const auto change = of(after, id) - of(before, id) - of(pushed, id) / mass +
                            glm::dvec3(0, kGravity * kDt, 0);
        hits.push_back({id, 0.5 * mass * glm::dot(change, change)});
    }
}

void LooseProps::RestIsland(const Island& island, const PropWorld& world) {
    for (const auto& [id, kind] : island.kinds)
        if (auto* prop = Touch(id); prop && prop->state == LoosePropState::Loose)
            RestOnGround(*prop, world);
}

bool LooseProps::StepIsland(Island& island, const PropWorld& world, std::vector<Hit>& hits) {
    AddBuoyancy(island, world);
    Velocities before, after, pushed;
    for (const auto& [id, kind] : island.kinds)
        before[id] = PropVec(island.solver->Motion(id)->velocity);
    for (const auto& input : island.inputs)
        pushed[input.body] += PropVec(input.impulse);
    Systems::PropStep step;
    if (!island.solver->Step(island.age + 1, island.inputs, {}, step)) {
        RestIsland(island, world);
        return true;
    }
    ++island.age;

    bool active = false, leaving = false;
    std::vector<std::pair<std::uint64_t, LoosePropState>> calm;
    for (const auto& [id, kind] : island.kinds) {
        const auto course = TakeMotion(island, id, world, after[id]);
        if (course == Course::Still)
            continue;
        leaving |= course == Course::Leaving;
        if (const auto rest = CalmInWater(*Record(id), before[id], step, world))
            calm.emplace_back(id, *rest);
        else
            active = true;
    }

    CollectHits(step, before, after, pushed, hits);
    if (m_listener)
        m_listener->OnPropStep({island.serial, island.origin, island.scene, step, before, after});
    if (leaving)
        return true;
    if (!active) {
        for (const auto& [id, rest] : calm) {
            auto& prop = *Touch(id);
            prop.state = rest;
            prop.velocity = prop.spin = glm::vec3(0.0f);
        }
        return true;
    }
    if (island.age < kMaxIslandAge)
        return false;
    RestIsland(island, world);
    return true;
}

void LooseProps::StepIslands(const PropWorld& world, std::vector<Hit>& hits) {
    std::vector<std::uint64_t> closing; // one body of each island to close
    for (const auto& island : m_islands)
        if (StepIsland(*island, world, hits))
            closing.push_back(island->scene.bodies.front().id);
    for (const auto id : closing)
        CloseIslandOf(id);
}

void LooseProps::SettleFar(const PropWorld& world) {
    for (auto& prop : m_props) {
        if (prop.state != LoosePropState::Loose || !ShapeOf(prop) ||
            std::ranges::any_of(world.walkers, [&](const PropWalker& walker) {
                return Length(walker.feet - prop.position) <= kLiveRange;
            }))
            continue;
        CloseIslandOf(prop.id);
        RestOnGround(prop, world);
    }
}

void LooseProps::RestOnGround(LooseProp& prop, const PropWorld& world) const {
    const auto* shape = ShapeOf(prop);
    prop.state = LoosePropState::Resting;
    prop.velocity = prop.spin = glm::vec3(0.0f);
    if (!shape)
        return;
    const auto hit = world.ground({prop.position.x, prop.position.y + 1.0, prop.position.z});
    if (hit.status == PropGroundHit::Status::Found)
        prop.ground = hit.y;
    const auto extent = ExtentAlong(*shape, prop.rotation, {0, 1, 0});
    const auto middle = prop.position + extent.center;
    double bottom = prop.ground;
    if (world.solids) {
        const auto blocks = world.solids(prop.position, extent.half);
        bottom = BlockUnder(blocks, middle, prop.ground, middle.y - extent.half + kStep)
                     .value_or(bottom);
    }
    prop.position.y = bottom + extent.half - extent.center.y;
    const double sunk = shape->row.density_kg_m3 / kWaterDensity;
    const auto water = world.water && sunk < 1.0 ? world.water(middle.x, middle.z) : std::nullopt;
    if (!water || middle.y < water->bed - 0.5)
        return;
    if (const double floating = water->level - 2.0 * sunk * extent.half; floating > bottom) {
        prop.state = LoosePropState::Afloat;
        prop.position.y = floating + extent.half - extent.center.y;
    }
}

// --- Water ---

std::optional<PropFloat> LooseProps::FloatOf(const LooseProp& prop, const PropWorld& world) const {
    const auto* shape = ShapeOf(prop);
    if (!shape || !world.water)
        return std::nullopt;
    const auto extent = ExtentAlong(*shape, prop.rotation, {0, 1, 0});
    const auto middle = prop.position + extent.center;
    const auto water = world.water(middle.x, middle.z);
    // Not in a cave below a lake.
    if (!water || middle.y - extent.half >= water->level || middle.y < water->bed - 0.5)
        return std::nullopt;
    PropFloat out;
    out.lift = kWaterDensity / shape->row.density_kg_m3;
    const glm::dvec3 quarter = glm::dvec3(shape->high - shape->low) * 0.25;
    constexpr std::array<std::array<int, 3>, 4> kCorners{
        {{-1, -1, -1}, {1, 1, -1}, {1, -1, 1}, {-1, 1, 1}}};
    for (std::size_t i = 0; i < kCorners.size(); ++i) {
        const auto& side = kCorners[i];
        out.points[i] =
            middle + glm::dquat(prop.rotation) * (quarter * glm::dvec3(side[0], side[1], side[2]));
        out.wet[i] = std::clamp(
            (water->level - out.points[i].y) / std::max(extent.half, 0.01) + 0.5, 0.0, 1.0);
        out.share += out.wet[i] / 4.0;
    }
    return out;
}

void LooseProps::AddBuoyancy(Island& island, const PropWorld& world) {
    constexpr double kDrag = 3.0; // of its speed, each second
    for (const auto& [id, kind] : island.kinds) {
        const auto& prop = *Record(id);
        if (prop.state != LoosePropState::Loose)
            continue;
        const auto wet = FloatOf(prop, world);
        if (!wet)
            continue;
        const PropFloat& afloat = *wet;
        const auto center = CenterOf(prop);
        const double quarter = ShapeOf(prop)->Kilograms() / 4.0;
        for (std::size_t i = 0; i < afloat.points.size(); ++i) {
            const double share = quarter * afloat.wet[i] * kDt;
            if (share <= 0)
                continue;
            const auto lever = afloat.points[i] - center;
            const auto speed = glm::dvec3(prop.velocity) + glm::cross(glm::dvec3(prop.spin), lever);
            const auto impulse =
                glm::dvec3(0, kGravity * afloat.lift * share, 0) - speed * (kDrag * share);
            island.inputs.push_back({.body = id,
                                     .actor = 2,
                                     .sequence = ++m_sequence,
                                     .cause = Systems::PropWake::Buoyancy,
                                     .impulse = PropArray(glm::vec3(impulse)),
                                     .lever = PropArray(glm::vec3(lever))});
        }
    }
}

std::optional<LoosePropState> LooseProps::CalmInWater(const LooseProp& prop,
                                                      const glm::vec3& before,
                                                      const Systems::PropStep& step,
                                                      const PropWorld& world) const {
    constexpr double kSlow = 0.05;
    if (Length(before) >= kSlow || Length(prop.velocity) >= kSlow || Length(prop.spin) >= kSlow)
        return std::nullopt;
    const auto afloat = FloatOf(prop, world);
    if (!afloat || afloat->share <= 0)
        return std::nullopt;
    if (std::abs(afloat->share * afloat->lift - 1.0) < 0.05)
        return LoosePropState::Afloat;
    const bool supported = std::ranges::any_of(step.contacts, [&](const auto& contact) {
        return (contact.second == prop.id && contact.normal_y_milli > 500) ||
               (contact.first == prop.id && contact.normal_y_milli < -500);
    });
    return supported ? std::optional(LoosePropState::Resting) : std::nullopt;
}

// --- Damage ---

void LooseProps::Damage(std::uint64_t id, double energy_j) {
    const auto* record = Record(id);
    if (!record || record->state == LoosePropState::Gone || World::PropPieceOf(id) != 0)
        return;
    const auto* kind = m_kinds ? m_kinds->Find(record->kind) : nullptr;
    if (!kind || kind->toughness_j <= 0 || !(energy_j >= 0.1 * kind->toughness_j))
        return;
    auto& prop = const_cast<LooseProp&>(*record);
    const double total = kind->toughness_j * 1000.0;
    const double damage = std::min(total, prop.damage_mj + std::floor(energy_j * 1000.0));
    prop.damage_mj = static_cast<std::uint32_t>(damage);
    if (!prop.cracked && damage >= total / 2) {
        prop.cracked = true;
        if (m_listener)
            m_listener->OnPropDamage({id, prop.kind, false, CenterOf(prop), energy_j, m_tick});
    }
    if (damage >= total)
        Break(id, energy_j);
}

void LooseProps::Break(std::uint64_t id, double energy_j) {
    const auto whole = *Record(id);
    const auto* kind = m_kinds->Find(whole.kind);
    if (kind->pieces.empty() || m_props.size() + kind->pieces.size() > kMaxRecords)
        return;
    CloseIslandOf(id);
    WakeAbove(whole);
    const glm::dquat turn(whole.rotation);
    const auto mass = kind->whole.Kilograms();
    glm::dvec3 mean(0.0);
    for (const auto& piece : kind->pieces)
        mean += turn * glm::dvec3(piece.offset) * (piece.shape.Kilograms() / mass);
    // The pieces part evenly, so that together they keep the momentum of the whole.
    std::vector<glm::dvec3> parting;
    glm::dvec3 drift(0.0);
    for (const auto& piece : kind->pieces) {
        const auto away = turn * glm::dvec3(piece.offset) - mean;
        const double distance = Length(away);
        parting.push_back(distance > 0.001 ? away * (0.6 / distance) : glm::dvec3(0.0));
        drift += parting.back() * (piece.shape.Kilograms() / mass);
    }
    for (std::size_t i = 0; i < kind->pieces.size(); ++i) {
        const auto& piece = kind->pieces[i];
        const auto offset = turn * glm::dvec3(piece.offset);
        LooseProp part;
        part.id = World::PropPieceId(id, i + 1);
        part.kind = whole.kind;
        part.state = LoosePropState::Loose;
        part.position = whole.position + offset;
        part.rotation = glm::normalize(whole.rotation * piece.rotation);
        part.velocity =
            Clamped(glm::dvec3(whole.velocity) + glm::cross(glm::dvec3(whole.spin), offset - mean) +
                        parting[i] - drift,
                    kMaxSpeed);
        part.spin = Clamped(whole.spin, piece.shape.max_spin);
        part.ground = whole.ground;
        Insert(part);
    }
    auto& gone = const_cast<LooseProp&>(*Record(id));
    const auto center = CenterOf(whole);
    gone.state = LoosePropState::Gone;
    gone.holder = 0;
    gone.velocity = gone.spin = glm::vec3(0.0f);
    if (m_listener)
        m_listener->OnPropDamage({id, whole.kind, true, center, energy_j, m_tick});
}

} // namespace Luminumbra::world
