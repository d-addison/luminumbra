#pragma once

// The Body A exit course: one policy, two owners and hand-built obstacles.
//
// The player and the NPC run in parallel lanes through game::BipedRoster, the
// composition the session host uses. Every oracle here is written from the
// geometry in double precision; none calls the sweep it is judging.

#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/body/MediumView.h"
#include "luminumbra_common/game/BipedRoster.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace body_course {
using namespace luminumbra::body;
using luminumbra::game::BipedPolicy;

inline constexpr BodyKey kPlayer{BodyKind::Avatar, 17, 1};
inline constexpr BodyKey kNpc{BodyKind::Creature, 17, 1};
inline constexpr std::int64_t kLaneMm = 6000;

// Hand-written table of the three presets: mm/s and ticks.
struct Reference {
    std::string_view preset;
    int walk, sprint, accel;
};
inline constexpr std::array<Reference, 3> kPresets{
    {{"balanced", 3600, 6000, 8}, {"agile", 4200, 7200, 6}, {"milsim", 3000, 5400, 10}}};

// Speed after `tick` ticks of full input from rest: two straight segments, the
// first covering two thirds of the target in half the time.
[[nodiscard]] inline int Accelerated(int speed, int tick, int ticks) {
    const int t = std::clamp(tick, 0, ticks);
    const int n = speed * (2 * t <= ticks ? 4 * t : ticks + 2 * t), d = 3 * ticks;
    return (n + d / 2) / d;
}

[[nodiscard]] inline std::shared_ptr<const BipedPolicy>
CompilePolicy(std::string_view preset, std::string_view restriction = {}) {
    std::string error;
    auto shipped = luminumbra::game::CompileBalancedBiped(error, restriction);
    if (!shipped)
        throw std::runtime_error(error);
    if (preset == "balanced")
        return shipped;
    // The arms of the shipped policy need the hands and strikes in the profile below.
    auto policy = std::make_shared<BipedPolicy>(*shipped);
    const auto pin = Sha256Hex("body-course/generated-biped/1");
    const std::string json =
        R"({"schema":"luminumbra.body_profile.v1","id":"course","revision":1,
"rig":{"plan":"biped","authority":")" +
        pin + R"("},
"physical":{"mass_g":80000,"media":["ground","water"],"materials":[1]},
"capabilities":["biped_gait","swim","item_use"],
"features":[{"id":"motion.)" +
        std::string(preset) +
        R"(","module":42,"api":{"major":1,"minor":0},
"state":{"schema":1,"bytes":52},"phase":"motion","queries":8,
"writes":["root","posture","gait","camera","cost"],"verbs":["core.stance_step"]},
{"id":"stamina","module":2,"api":{"major":1,"minor":0},"phase":"cost"},
{"id":"ground.actions","module":5,"api":{"major":1,"minor":0},"phase":"action",
"writes":["action","root","cost"],"verbs":["module","core.cancel"],"queries":8,
"state":{"schema":1,"bytes":14}},
{"id":"ground.jump","module":9,"api":{"major":1,"minor":0},"phase":"action",
"verbs":["core.jump"],"cost":400},
{"id":"buoyancy","module":10,"api":{"major":1,"minor":0},"phase":"motion",
"writes":["additive"],"queries":1,"optional":true},
{"id":"hands","module":19,"api":{"major":1,"minor":0},"phase":"constraint",
"state":{"schema":1,"bytes":28},"queries":16,"events":1,"sockets":["grip"],
"capabilities":["item_use"],"writes":["constraint"],
"verbs":["handling.grab","handling.throw","module"]},
{"id":"melee","module":63,"api":{"major":1,"minor":0},"phase":"action",
"state":{"schema":1,"bytes":274},"queries":16,"events":16,
"writes":["constraint","cost"],"verbs":["handling.melee","handling.guard","module"]}]})";
    ProfileInputs inputs;
    inputs.rig = &policy->rig;
    inputs.rig_authority = pin;
    inputs.profile = json;
    inputs.server = restriction;
    ProfileError refused;
    if (!CompileBodyProfile(inputs, policy->profile, refused))
        throw std::runtime_error(refused.message);
    return policy;
}

[[nodiscard]] inline SweepCandidate Box(std::uint32_t id, Vec3i at, Vec3i half) {
    SweepCandidate box;
    box.kind = box.target.kind = CandidateKind::Box;
    box.target.geometry = detail::SolidId({id, 1, 0}, 0);
    box.priority = Obstruction::Solid;
    box.origin_mm = {at.x, at.y, at.z};
    box.half_mm = half;
    return box;
}

// Two terrain faces rising along +z from (0, 0, z) over `run` mm.
[[nodiscard]] inline std::vector<SweepCandidate>
Ramp(std::int64_t z, std::int64_t run, std::int64_t rise) {
    std::vector<SweepCandidate> faces(2);
    for (std::uint8_t i = 0; i < 2; ++i) {
        auto& face = faces[i];
        face.kind = face.target.kind = CandidateKind::Triangle;
        face.priority = Obstruction::Terrain;
        face.target.geometry = {.kind = GeometryKind::TerrainFace,
                                .face = i,
                                .cell = 1,
                                .generation = 1,
                                .subshape = 0,
                                .primary = 7};
    }
    faces[0].origin_mm = {-2000, 0, z};
    faces[0].p = {0, rise, run};
    faces[0].q = {4000, 0, 0};
    faces[1].origin_mm = {2000, rise, z + run};
    faces[1].p = {0, -rise, -run};
    faces[1].q = {-4000, 0, 0};
    return faces;
}

// Clearance in mm between a body's upright capsules and a box at the end of the
// tick. Negative is penetration.
[[nodiscard]] inline double
Gap(const BodyState& s, const SweepShapeSet& shapes, const SweepCandidate& box) {
    constexpr double kRadians = 2.0 * std::numbers::pi / kYawUnitsPerTurn;
    double least = 1e9;
    for (std::size_t i = 0; i < shapes.count; ++i) {
        const auto& shape = shapes.shapes[i];
        const double turn = s.yaw * kRadians;
        const double ax = static_cast<double>(shape.a.x), az = static_cast<double>(shape.a.z);
        const double x = static_cast<double>(s.position_mm[0]) + ax * std::cos(turn) +
                         az * std::sin(turn) -
                         static_cast<double>(box.origin_mm[0] + box.delta_mm[0]);
        const double z = static_cast<double>(s.position_mm[2]) - ax * std::sin(turn) +
                         az * std::cos(turn) -
                         static_cast<double>(box.origin_mm[2] + box.delta_mm[2]);
        const double base = static_cast<double>(s.position_mm[1] - box.origin_mm[1]) -
                            static_cast<double>(box.delta_mm[1]);
        const double low = base + static_cast<double>(std::min(shape.a.y, shape.b.y));
        const double high = base + static_cast<double>(std::max(shape.a.y, shape.b.y));
        const double yaw = (box.yaw + box.delta_yaw) * kRadians;
        const double bx = x * std::cos(yaw) - z * std::sin(yaw);
        const double bz = x * std::sin(yaw) + z * std::cos(yaw);
        const double hy = static_cast<double>(box.half_mm.y);
        const double dx = std::max(std::abs(bx) - static_cast<double>(box.half_mm.x), 0.0);
        const double dz = std::max(std::abs(bz) - static_cast<double>(box.half_mm.z), 0.0);
        const double dy = std::max({low - hy, -hy - high, 0.0});
        least = std::min(least, std::hypot(dx, dy, dz) - static_cast<double>(shape.radius));
    }
    return least;
}

// Clearance above the plane y = (z - start) * rise / run.
[[nodiscard]] inline double RampGap(const BodyState& s,
                                    const SweepShapeSet& shapes,
                                    std::int64_t start,
                                    std::int64_t run,
                                    std::int64_t rise) {
    const double slope = static_cast<double>(rise) / static_cast<double>(run);
    double least = 1e9;
    for (std::size_t i = 0; i < shapes.count; ++i) {
        const auto& shape = shapes.shapes[i];
        const double y = static_cast<double>(s.position_mm[1] + std::min(shape.a.y, shape.b.y));
        const double z = static_cast<double>(s.position_mm[2] - start);
        least = std::min(
            least, (y - z * slope) / std::hypot(1.0, slope) - static_cast<double>(shape.radius));
    }
    return least;
}

[[nodiscard]] inline BodyIntentV1 Forward(bool sprint = false) {
    BodyIntentV1 command;
    command.axes[1] = 32767;
    command.pace = 65535;
    if (sprint)
        command.held = kHeldSprint;
    return command;
}

[[nodiscard]] inline BodyIntentV1
Press(BodyIntentV1 command, std::uint32_t sequence, std::uint8_t space, std::uint8_t verb) {
    BodyEdge edge;
    edge.sequence = sequence;
    edge.verb_namespace = space;
    edge.verb = verb;
    if (space == verbs::kModule)
        edge.module = 5;
    command.edges.push_back(edge);
    return command;
}

[[nodiscard]] inline BodyState Standing(std::int64_t z = 0) {
    BodyState state;
    state.stamina = 10000;
    state.session_epoch = state.control_epoch = 1;
    state.position_mm = {0, 2, z};
    state.support.kind = SupportKind::Rigid;
    state.support.normal[1] = kQ15One;
    return state;
}

struct Course {
    using Obstacles = std::function<std::vector<SweepCandidate>(std::uint64_t tick)>;

    std::shared_ptr<const BipedPolicy> policy;
    // Lane-relative geometry. Each lane receives its own copy and ids.
    Obstacles obstacles;
    std::optional<float> water_level;
    bool reversed = false; // registration, admission and gather order
    BodyRegistry registry;
    // Changes the hooks after the roster bound its modules (a test wraps one).
    std::function<void(StepHooks&)> tune;

    Course(std::shared_ptr<const BipedPolicy> compiled,
           const BodyState& spawn,
           Obstacles geometry,
           bool reverse = false)
        : policy(std::move(compiled))
        , obstacles(std::move(geometry))
        , reversed(reverse) {
        for (const auto key : {reverse ? kNpc : kPlayer, reverse ? kPlayer : kNpc}) {
            auto state = spawn;
            state.key = key;
            state.position_mm[0] += Lane(key);
            BodyEntry entry(state, policy->stances.sets.at(state.posture));
            entry.profile = policy->motion;
            entry.ledger = IntentLedger(state, policy->profile->verbs);
            if (!registry.Add(std::move(entry)))
                throw std::runtime_error("registration");
        }
    }

    [[nodiscard]] static std::int64_t Lane(const BodyKey& key) {
        return key == kNpc ? kLaneMm : 0;
    }
    [[nodiscard]] const BodyEntry& entry(const BodyKey& key = kPlayer) const {
        return *registry.Find(key);
    }
    [[nodiscard]] const BodyState& state(const BodyKey& key = kPlayer) const {
        return entry(key).ledger.state();
    }
    // The state with the owner's lane removed, so both owners can be compared.
    [[nodiscard]] BodyState local(const BodyKey& key) const {
        auto result = state(key);
        result.position_mm[0] -= Lane(key);
        return result;
    }
    [[nodiscard]] double gap(const BodyKey& key) const {
        double least = 1e9;
        for (const auto& item : obstacles(state(key).tick))
            if (item.kind == CandidateKind::Box)
                least = std::min(least, Gap(local(key), entry(key).shapes, item));
        return least;
    }

    // Player and NPC receive the bytes of their own command.
    BodyStepResult step(const BodyIntentV1& player, const BodyIntentV1& npc) {
        const auto tick = state().tick + 1;
        for (auto& owner : registry.entries()) {
            const bool is_npc = owner.ledger.state().key == kNpc;
            auto command = is_npc ? npc : player;
            command.key = owner.ledger.state().key;
            command.session_epoch = owner.ledger.state().session_epoch;
            command.control_epoch = owner.ledger.state().control_epoch;
            command.tick = tick;
            command.command_sequence = static_cast<std::uint32_t>(tick);
            std::vector<std::uint8_t> bytes;
            BodyIntentV1 decoded;
            if (!EncodeIntent(command, bytes).ok() || !DecodeIntent(bytes, decoded).ok() ||
                owner.ledger.Admit(decoded).status != AdmitStatus::Accepted)
                throw std::runtime_error("admission at tick " + std::to_string(tick));
        }
        const CollisionLease lease{tick + 100, tick, 7, 44};
        MediumView medium;
        medium.valid = true;
        medium.generation = lease.generation;
        medium.tick = tick;
        medium.edit_revision = lease.edit_revision;
        medium.count = registry.entries().size();
        medium.samples_taken = static_cast<std::uint32_t>(2 * medium.count);
        for (std::size_t i = 0; i < medium.count; ++i) {
            medium.samples[i].token = static_cast<OwnerToken>(i);
            if (water_level)
                medium.samples[i].water = {FieldStatus::Present, *water_level, {}};
            else
                // Absent still carries a datum, so a dry course puts it far below.
                medium.samples[i].water = {FieldStatus::Absent, -1000.0f, {}};
        }
        medium.content_hash = HashMedium(medium);

        auto items = obstacles(tick);
        if (reversed)
            std::reverse(items.begin(), items.end());
        luminumbra::game::BipedRoster roster;
        for (std::size_t i = 0; i < registry.entries().size(); ++i) {
            auto& owner = registry.entries()[i];
            const auto lane = Lane(owner.ledger.state().key);
            const auto gather = [&](const PathBox&, CandidateSet& set, WorkBudget& work) {
                for (auto item : items) {
                    item.origin_mm[0] += lane;
                    if (const auto fault = AddCandidate(set, item, work); fault != SweepFault::None)
                        return fault;
                }
                FinalizeCandidates(set);
                return SweepFault::None;
            };
            if (!roster.Add(owner, policy, {}, medium, lease, static_cast<OwnerToken>(i), gather))
                throw std::runtime_error("roster at tick " + std::to_string(tick));
        }
        StepHooks hooks;
        roster.Bind(hooks);
        if (tune)
            tune(hooks);
        auto result = StepBodies(registry, tick, hooks);
        roster.End();
        if (result.status != StepStatus::Published || result.published.size() != 2)
            throw std::runtime_error("tick " + std::to_string(tick) + " was not published");
        return result;
    }
    BodyStepResult step(const BodyIntentV1& command = {}) {
        return step(command, command);
    }

    // Reopen both owners from their encoded boundary, as a save does.
    void reopen() {
        for (auto& owner : registry.entries()) {
            std::vector<std::uint8_t> bytes;
            BodyState restored;
            if (!EncodeState(owner.ledger.state(), bytes).ok() ||
                !DecodeState(bytes, restored).ok() || !(restored == owner.ledger.state()))
                throw std::runtime_error("reopen");
            owner.ledger = IntentLedger(restored, policy->profile->verbs);
        }
    }
};

} // namespace body_course
