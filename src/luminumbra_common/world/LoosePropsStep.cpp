// The tick of LooseProps: hands, pushes, solver islands, damage and rest.

#include "../core/SimulationClock.h"
#include "LoosePropIsland.h"

#include <algorithm>
#include <cmath>
#include <set>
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
constexpr double kDrop = 0.15; // a prop falls when its ground is this much lower
constexpr double kPushKg = 90.0;
constexpr std::uint64_t kMaxIslandAge = 1800; // one minute
constexpr double kIslandReach = 8.0;          // from the first body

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
        if (prop.state == LoosePropState::Resting && Level(away) < 0.15)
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
            if (prop.state != LoosePropState::Resting || !checked.insert(prop.id).second)
                continue;
            const auto hit = world.ground({prop.position.x, prop.ground + 0.5, prop.position.z});
            if (hit.status == PropGroundHit::Status::Unknown ||
                (hit.status == PropGroundHit::Status::Found && hit.y >= prop.ground - kDrop))
                continue;
            if (auto* record = Touch(prop.id)) {
                CloseIslandOf(prop.id);
                record->state = LoosePropState::Loose;
                WakeAbove(*record);
            }
        }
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
    const bool rested = prop->state == LoosePropState::Resting;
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
    island->solver = std::make_unique<Systems::PropIsland>();
    if (!SceneOf(*island) || !island->solver->Open(island->scene, m_kinds->Materials()))
        return false;
    ++m_next_island;
    m_islands.push_back(std::move(island));
    return true;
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

void LooseProps::StepIslands(const PropWorld& world, std::vector<Hit>& hits) {
    std::vector<std::uint64_t> closing; // one body of each island to close
    for (const auto& held : m_islands) {
        auto& island = *held;
        const auto first = island.scene.bodies.front().id;
        Velocities before, after, pushed;
        for (const auto& [id, kind] : island.kinds)
            before[id] = PropVec(island.solver->Motion(id)->velocity);
        for (const auto& input : island.inputs)
            pushed[input.body] += PropVec(input.impulse);
        Systems::PropStep step;
        if (!island.solver->Step(island.age + 1, island.inputs, {}, step)) {
            RestIsland(island, world);
            closing.push_back(first);
            continue;
        }
        ++island.age;

        bool active = false, reopen = false;
        for (const auto& [id, kind] : island.kinds) {
            switch (TakeMotion(island, id, world, after[id])) {
                case Course::Still:
                    break;
                case Course::Leaving:
                    reopen = true;
                    [[fallthrough]];
                case Course::Moving:
                    active = true;
                    break;
            }
        }

        CollectHits(step, before, after, pushed, hits);
        if (m_listener)
            m_listener->OnPropStep(
                {island.serial, island.origin, island.scene, step, before, after});
        if (!active || reopen) {
            closing.push_back(first);
        } else if (island.age >= kMaxIslandAge) {
            RestIsland(island, world);
            closing.push_back(first);
        }
    }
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
    prop.position.y = prop.ground + extent.half - extent.center.y;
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
