#include "luminumbra_client/player/BodySounds.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/GroundActions.h"
#include "luminumbra_common/game/BipedRoster.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace luminumbra::body;

constexpr BodyKey kPlayer{BodyKind::Avatar, 17, 2};
constexpr BodyKey kNpc{BodyKind::Creature, 17, 2};
constexpr std::uint64_t kHeldSlide = 1ull << 10;
constexpr std::uint64_t kSeed = 17;

RigGeometry Rig() {
    RigGeometry rig;
    rig.roles.resize(2);
    rig.roles[0].id = "base";
    rig.roles[1].parent = 0;
    rig.roles[1].id = "eye";
    rig.viewOrigin = {0, 1700000, 90000};
    rig.eyeRoles = {1};
    rig.roles[1].local.position = rig.viewOrigin;
    rig.capabilities = kCapView | kCapBipedGait | kCapSwim;
    rig.envelope = {1800000, 150000, 350000};
    rig.actionPaths = {2, 3};
    for (int height : {1800, 1200, 600}) {
        RigShape shape;
        shape.local.position.y = height * 500;
        shape.dimensions = {150000, height * 500 - 150000, 0};
        rig.stances.push_back({std::to_string(height), {shape}});
    }
    return rig;
}

std::shared_ptr<const BodyProfile> Profile(const std::string& preset, std::string_view server) {
    const auto rig = Rig();
    const auto pin = Sha256Hex("base.eye:1700,90/r150/1800,1200,600/step350/paths2,3");
    const std::string json =
        R"({"schema":"luminumbra.body_profile.v1","id":"shore","revision":1,
        "rig":{"plan":"biped","authority":")" +
        pin + R"("},
        "physical":{"mass_g":80000,"media":["ground","water"],"materials":[1]},
        "capabilities":["biped_gait","swim"],
        "features":[{"id":"motion.)" +
        preset + R"(","module":42,"api":{"major":1,"minor":0},
        "state":{"schema":1,"bytes":52},"phase":"motion","queries":8,
        "writes":["root","posture","gait","camera","cost"],"verbs":["core.stance_step"]},
        {"id":"stamina","module":2,"api":{"major":1,"minor":0},"phase":"cost"},
        {"id":"ground.actions","module":5,"api":{"major":1,"minor":0},"phase":"action",
        "writes":["action","root","cost"],"verbs":["module","core.cancel"],"queries":8,"state":{"schema":1,"bytes":14}},
        {"id":"ground.slide","module":6,"api":{"major":1,"minor":0},"phase":"action","cost":100,"optional":true},
        {"id":"ground.dive","module":7,"api":{"major":1,"minor":0},"phase":"action","cost":200},
        {"id":"ground.dolphin","module":8,"api":{"major":1,"minor":0},"phase":"action","cost":300},
        {"id":"ground.jump","module":9,"api":{"major":1,"minor":0},"phase":"action","verbs":["core.jump"],"cost":400},
        {"id":"buoyancy","module":10,"api":{"major":1,"minor":0},"phase":"motion","writes":["additive"],"queries":1,"optional":true}
        ]})";
    ProfileInputs inputs;
    inputs.rig = &rig;
    inputs.rig_authority = pin;
    inputs.profile = json;
    inputs.server = server;
    std::shared_ptr<const BodyProfile> profile;
    ProfileError error;
    if (!CompileBodyProfile(inputs, profile, error))
        throw std::runtime_error(error.message);
    return profile;
}

SweepCandidate Box(std::uint32_t id, Vec3i at, Vec3i half) {
    SweepCandidate box;
    box.kind = box.target.kind = CandidateKind::Box;
    box.target.geometry = detail::SolidId({id, 1, 0}, 0);
    box.priority = Obstruction::Solid;
    box.origin_mm = {at.x, at.y, at.z};
    box.half_mm = half;
    return box;
}

BodyState Sprint(int speed = 6000) {
    BodyState state;
    state.stamina = 10000;
    state.gait = 2;
    state.position_mm[1] = 8;
    state.velocity_mm_s[2] = speed;
    state.support.kind = SupportKind::Rigid;
    state.support.normal[1] = kQ15One;
    return state;
}

BodyState Air(int y, int speed) {
    auto state = Sprint(0);
    state.gait = 0;
    state.support = {};
    state.position_mm[1] = y;
    state.velocity_mm_s[1] = speed;
    return state;
}

BodyIntentV1 Forward() {
    BodyIntentV1 cmd;
    cmd.axes[1] = 32767;
    cmd.pace = 65535;
    return cmd;
}

BodyIntentV1 Press(GroundVerb verb, std::uint32_t sequence = 1) {
    BodyIntentV1 cmd;
    BodyEdge edge;
    edge.sequence = sequence;
    edge.verb_namespace = verbs::kModule;
    edge.verb = static_cast<std::uint8_t>(verb);
    edge.module = 5;
    if (verb == GroundVerb::Cancel)
        edge.addressed = 1;
    cmd.edges.push_back(edge);
    return cmd;
}

BodyIntentV1 Jump(std::uint32_t sequence = 1) {
    BodyIntentV1 command;
    BodyEdge edge;
    edge.sequence = sequence;
    edge.verb_namespace = verbs::kCore;
    edge.verb = verbs::kJump;
    command.edges.push_back(edge);
    return command;
}

struct Timeline {
    std::shared_ptr<const BodyProfile> profile;
    BipedStances stances;
    BodyRegistry registry;
    BodyLoad load;
    bool reverse;
    int gravity = 327;
    int depth = -5000;
    int roof = 0;
    int wall = 0;
    int platform = 0;
    bool floor = true;
    bool stale = false;
    bool refuse = false;
    bool duplicate_owner = false;
    bool exhaust_casts = false;
    WaterSample sample{FieldStatus::Present, 0, {}};
    WorkBudget work;
    std::uint64_t commands = kSeed;
    std::uint64_t geometry = kSeed;

    explicit Timeline(const BodyState& initial = Sprint(),
                      const std::string& preset = "balanced",
                      bool reversed = false,
                      std::string_view server = {})
        : profile(Profile(preset, server))
        , reverse(reversed) {
        if (CompileStances(Rig(), stances) != SweepFault::None)
            throw std::runtime_error("stances");
        for (const auto key : {reverse ? kNpc : kPlayer, reverse ? kPlayer : kNpc}) {
            auto spawn = initial;
            spawn.key = key;
            spawn.position_mm[0] = key == kPlayer ? 0 : 6000;
            BodyEntry entry(spawn, stances.sets.at(spawn.posture));
            entry.ledger = IntentLedger(spawn, profile->verbs);
            if (!registry.Add(std::move(entry)))
                throw std::runtime_error("registration");
        }
    }

    const BodyState& state() const {
        return registry.Find(kPlayer)->ledger.state();
    }
    GroundAction action() const {
        return ActiveGroundAction(state());
    }
    SurfaceMode mode() const {
        return static_cast<SurfaceMode>(state().medium);
    }
    GroundMemory memory() const {
        GroundMemory m;
        if (!ReadGround(*profile, state(), m))
            throw std::runtime_error("ground slice");
        return m;
    }
    const EdgeReceipt& receipt() const {
        return registry.Find(kPlayer)->ledger.history().back();
    }

    void send(BodyIntentV1 command) {
        command.tick = state().tick + 1;
        command.command_sequence = static_cast<std::uint32_t>(command.tick);
        for (auto& entry : registry.entries()) {
            command.key = entry.ledger.state().key;
            std::vector<std::uint8_t> bytes;
            BodyIntentV1 decoded;
            ASSERT_TRUE(EncodeIntent(command, bytes).ok());
            ASSERT_TRUE(DecodeIntent(bytes, decoded).ok());
            ASSERT_EQ(entry.ledger.Admit(decoded).status, AdmitStatus::Accepted);
            if (command.key == kPlayer)
                detail::fold(commands, HashBytes(bytes));
        }
    }

    BodyStepResult attempt() {
        const auto tick = state().tick + 1;
        const CollisionLease lease{tick + 100, tick, 7, 44};
        MediumView medium;
        medium.valid = true;
        medium.generation = lease.generation;
        medium.tick = stale ? tick - 1 : tick;
        medium.edit_revision = lease.edit_revision;
        medium.count = 2;
        medium.samples_taken = 4;
        for (std::size_t i = 0; i < medium.count; ++i) {
            auto& field = medium.samples[i];
            field.token = duplicate_owner ? 0 : (reverse ? 1 - i : i);
            field.water = sample;
            field.water.level = static_cast<float>(state().position_mm[1] + depth) / 1000.0f;
        }
        medium.content_hash = HashMedium(medium);
        detail::fold(geometry, static_cast<std::uint64_t>(depth));
        detail::fold(geometry, static_cast<std::uint64_t>(gravity));
        detail::fold_float(geometry, sample.flow.x);
        detail::fold_float(geometry, sample.flow.y);
        CandidateSet set;
        WorkBudget gathered;
        if (exhaust_casts && !WorkBudget::take(gathered.casts, 64, 64))
            throw std::runtime_error("cast setup");
        std::vector<SweepCandidate> obstacles;
        if (floor) {
            auto ground = Box(1, {0, -500, 0}, {30000, 500, 30000});
            ground.delta_mm[1] = platform;
            obstacles.push_back(ground);
        }
        if (roof)
            obstacles.push_back(Box(2, {0, roof + 100, 0}, {30000, 100, 30000}));
        if (wall)
            obstacles.push_back(Box(3, {0, 500, wall}, {30000, 500, 5}));
        if (reverse)
            std::reverse(obstacles.begin(), obstacles.end());
        for (const auto& box : obstacles)
            if (AddCandidate(set, box, gathered) != SweepFault::None)
                throw std::runtime_error("candidate budget");
        FinalizeCandidates(set);
        for (const auto& box : set.view()) {
            detail::fold(geometry, TargetDigest(box.target));
            for (auto xyz : box.origin_mm)
                detail::fold(geometry, static_cast<std::uint64_t>(xyz));
            for (auto half : {box.half_mm.x, box.half_mm.y, box.half_mm.z})
                detail::fold(geometry, static_cast<std::uint64_t>(half));
            detail::fold(geometry, static_cast<std::uint64_t>(box.delta_mm[1]));
        }
        std::vector<GroundActions> actions;
        actions.reserve(2);
        const auto index = [&](BodyKey key) -> std::size_t {
            return (key == kPlayer) == reverse ? 1 : 0;
        };
        for (auto& entry : registry.entries()) {
            entry.profile.gravity_per_tick_mm_s = gravity;
            const auto key = entry.ledger.state().key;
            auto& owner = actions.emplace_back(
                GroundActions{{*profile, stances, {load, {}}}, entry, set, gathered});
            const auto prepared = owner.Prepare(medium, lease, key == kPlayer ? 0 : 1);
            EXPECT_EQ(owner.fault, prepared);
            entry.legality = [&owner](const LegalityQuery& q) {
                return owner.Legal(q);
            };
        }
        StepHooks hooks;
        hooks.pose = [](const BodyKey& key, const BodyState& s, PoseBoundary boundary) {
            auto hash = DefaultPoseDigest(key, s, boundary);
            const auto pose = SampleActionPose(ActiveGroundAction(s), s.action_phase, true);
            detail::fold(hash, static_cast<std::uint64_t>(pose.torso_pitch));
            detail::fold(hash, static_cast<std::uint64_t>(pose.knee_flexion));
            detail::fold(hash, static_cast<std::uint64_t>(pose.light_flinch_ppm));
            detail::fold(hash, pose.hands_free);
            return hash;
        };
        hooks.decide_modules = [&](const DecideInput& in, BodyState& s, Decision& d) {
            return actions.at(index(in.key)).Decide(in, s, d);
        };
        hooks.candidates =
            [&](BodyKey key, const BodyState& s, CandidateSet& out, WorkBudget& budget) {
                return actions.at(index(key)).Candidates(s, out, budget);
            };
        hooks.posture = [&](const DecideInput& in,
                            BodyState& s,
                            SweepShapeSet& shapes,
                            const CandidateSet& candidates,
                            WorkBudget& budget) {
            return actions.at(index(in.key)).Posture(in, s, shapes, candidates, budget);
        };
        hooks.settle = [&](BodyKey key, const BodyState&) {
            return !refuse || key != kNpc;
        };
        auto result = StepBodies(registry, tick, hooks);
        work = actions.at(index(kPlayer)).work;
        for (auto& entry : registry.entries())
            entry.legality = {};
        return result;
    }

    BodyStepResult step(const BodyIntentV1& cmd = {}) {
        send(cmd);
        auto result = attempt();
        if (result.status != StepStatus::Published || result.published.size() != 2)
            throw std::runtime_error("tick " + std::to_string(result.tick) + " " +
                                     std::string(SweepFaultName(result.fault)));
        SCOPED_TRACE(testing::Message()
                     << "tick " << state().tick << " owner 17 " << profile->authority_sha256);
        EXPECT_EQ(result.visits.size(), 18u);
        EXPECT_EQ(result.published[0].key, kPlayer);
        EXPECT_EQ(result.published[1].key, kNpc);
        EXPECT_EQ(state().velocity_mm_s, result.published[1].state.velocity_mm_s);
        EXPECT_EQ(state().action_id, result.published[1].state.action_id);
        EXPECT_EQ(state().modules, result.published[1].state.modules);
        for (const auto& count : {work.casts, work.probes, work.passes, work.candidates}) {
            EXPECT_EQ(count.attempted, count.accepted);
            EXPECT_EQ(count.rejected, 0u);
            EXPECT_EQ(count.peak, count.accepted);
        }
        EXPECT_LE(work.casts.peak, 64u);
        EXPECT_LE(work.probes.peak, 16u);
        EXPECT_LE(work.passes.peak, 4u);
        EXPECT_LE(work.candidates.peak, 128u);
        return result;
    }

    // Reopen the last committed boundary on each tick of the reversed run.
    void reopen() {
        for (auto& entry : registry.entries()) {
            std::vector<std::uint8_t> bytes;
            BodyState restored;
            ASSERT_TRUE(EncodeState(entry.ledger.state(), bytes).ok());
            ASSERT_TRUE(DecodeState(bytes, restored).ok());
            ASSERT_EQ(restored, entry.ledger.state());
            entry.ledger = IntentLedger(restored, profile->verbs);
        }
    }
};

TEST(TraversalMediumTimeline, SlideAcceptsPreviouslyResolvedCaveSlope) {
    auto slope = Sprint();
    slope.support.kind = SupportKind::Terrain;
    // A signed Q15 contact on a 49 degree slope, resolved the previous tick.
    slope.support.normal = {0, 21497, 24730};
    Timeline lane(slope);
    lane.step(Press(GroundVerb::Slide));
    EXPECT_EQ(lane.action(), GroundAction::Slide);
    EXPECT_GT(lane.state().velocity_mm_s[2], 5800);
}

void CheckSlideMotion() {
    for (const int speed : {4499, 4500}) {
        Timeline lane(Sprint(speed));
        const auto result = lane.step(Press(GroundVerb::Slide));
        EXPECT_EQ(lane.action(), speed == 4500 ? GroundAction::Slide : GroundAction::None);
        EXPECT_EQ(result.published[0].stamina_cost, speed == 4500 ? 100 : 0);
        if (speed == 4500) {
            EXPECT_EQ(lane.state().velocity_mm_s[2], 4300);
            EXPECT_EQ(lane.state().posture, 1);
            EXPECT_EQ(lane.work.casts.peak, lane.work.casts.accepted);
        }
    }
    Timeline roof;
    roof.roof = 1100;
    roof.step(Press(GroundVerb::Slide));
    EXPECT_EQ(roof.action(), GroundAction::None) << "roof.action";
    EXPECT_EQ(roof.receipt().host_code, static_cast<int>(GroundRefusal::Clearance));
    EXPECT_EQ(roof.state().stamina, 10000);
    for (const int sign : {-1, 1}) {
        auto slope = Sprint();
        slope.support.normal = {0, 23170, static_cast<std::int16_t>(sign * 23170)};
        Timeline lane(slope);
        lane.step(Press(GroundVerb::Slide));
        EXPECT_EQ(lane.state().velocity_mm_s[2], 5800 + sign * 231);
        auto steer = Forward();
        steer.axes[1] = 0;
        steer.axes[0] = static_cast<std::int16_t>(sign * 32767);
        steer.look_yaw = static_cast<std::int16_t>(sign * 7680);
        lane.step(steer);
        const auto& velocity = lane.state().velocity_mm_s;
        // tan(5 degrees) lies between 0.087 and 0.088.
        EXPECT_GT(sign * velocity[0] * 1000, velocity[2] * 87);
        EXPECT_LT(sign * velocity[0] * 1000, velocity[2] * 88);
    }
    for (const auto* preset : {"balanced", "agile"}) {
        Timeline cap(Sprint(12000), preset);
        cap.step(Press(GroundVerb::Slide));
        EXPECT_EQ(cap.state().velocity_mm_s[2],
                  std::string_view(preset) == "balanced" ? 7500 : 9000);
    }
    Timeline slow(Sprint(4600));
    slow.step(Press(GroundVerb::Slide));
    for (int i = 2; i <= 13; ++i) {
        slow.step();
        EXPECT_EQ(slow.state().velocity_mm_s[2], 4600 - 200 * i);
        EXPECT_EQ(slow.action(), GroundAction::Slide);
    }
    slow.step();
    EXPECT_EQ(slow.state().velocity_mm_s[2], 1800);
    EXPECT_EQ(slow.action(), GroundAction::None);
}

void CheckSlideWindows() {
    Timeline lane;
    lane.step(Press(GroundVerb::Slide));
    auto hold = Forward();
    hold.held = kHeldSprint | kHeldSlide;
    for (int tick = 2; tick <= 15; ++tick) {
        lane.step(hold);
        EXPECT_EQ(lane.action(), tick < 15 ? GroundAction::Slide : GroundAction::None);
    }
    EXPECT_EQ(lane.memory().rearm, 12);
    auto rise = hold;
    rise.axes[4] = 32767;
    rise.edges = Jump(2).edges;
    rise.edges.front().verb = verbs::kStanceStep;
    lane.step(rise);
    for (int i = 2; i <= 12; ++i) {
        auto cmd = hold;
        if (i == 12)
            cmd.edges = Press(GroundVerb::Slide, 3).edges;
        lane.step(cmd);
        EXPECT_EQ(lane.action(), GroundAction::None);
        EXPECT_EQ(lane.memory().rearm, 12 - i);
    }
    EXPECT_EQ(lane.receipt().host_code, static_cast<int>(GroundRefusal::Rearm));
    lane.step(hold);
    EXPECT_EQ(lane.action(), GroundAction::None) << "held.action";
    EXPECT_GT(lane.state().velocity_mm_s[2], 4500);
    auto fresh = Press(GroundVerb::Slide, 4);
    fresh.held = kHeldSprint;
    lane.step(fresh);
    EXPECT_EQ(lane.action(), GroundAction::Slide);
    EXPECT_EQ(lane.memory().sequence, 4u);
    for (int elapsed : {3, 4}) {
        Timeline cancel;
        cancel.step(Press(GroundVerb::Slide));
        for (int i = 1; i < elapsed; ++i)
            cancel.step();
        cancel.step(Press(GroundVerb::Cancel, 2));
        EXPECT_EQ(cancel.action(), elapsed == 3 ? GroundAction::Slide : GroundAction::None);
        EXPECT_EQ(cancel.state().posture, 1);
        EXPECT_EQ(cancel.receipt().status,
                  elapsed == 3 ? EdgeStatus::Refused : EdgeStatus::Started);
    }
    Timeline launch;
    launch.step(Press(GroundVerb::Slide));
    for (int i = 1; i < 4; ++i)
        launch.step();
    launch.step(Jump(2));
    EXPECT_EQ(launch.state().velocity_mm_s[1], 5000);
    EXPECT_EQ(launch.action(), GroundAction::None);
    EXPECT_EQ(launch.state().stamina, 9500);
}

void CheckDivePaths() {
    for (auto verb : {GroundVerb::Dive, GroundVerb::Dolphin}) {
        const bool rising = verb == GroundVerb::Dolphin;
        const int duration = rising ? 16 : 12;
        Timeline dive;
        auto reverse = Press(verb);
        reverse.axes[1] = -32767;
        reverse.pace = 65535;
        Timeline pending;
        auto together = reverse;
        auto cancel_edge = Jump(2).edges.front();
        cancel_edge.verb = verbs::kCancel;
        cancel_edge.addressed = 1;
        together.edges.push_back(cancel_edge);
        pending.step(together);
        EXPECT_EQ(pending.action(), GroundAction::None);
        EXPECT_EQ(pending.state().stamina, 10000);
        EXPECT_TRUE(pending.state().ledger.queue.empty());
        for (int tick = 1; tick <= duration; ++tick) {
            auto cmd = tick == 1 ? reverse : Forward();
            cmd.look_pitch = 10;
            dive.step(cmd);
            EXPECT_EQ(dive.state().pitch, 10 * tick);
            EXPECT_EQ(dive.state().position_mm[2], -(rising ? 200 : 160) * tick);
            if (tick == 8) {
                EXPECT_EQ(dive.state().position_mm[1], rising ? 368 : 8);
            }
            if (tick < duration) {
                EXPECT_EQ(dive.action(), rising ? GroundAction::Dolphin : GroundAction::Dive);
            }
        }
        EXPECT_EQ(dive.action(), GroundAction::None);
        EXPECT_EQ(dive.state().posture, 2);
        EXPECT_EQ(dive.state().position_mm[1], 8);
        EXPECT_NE(dive.state().support.kind, SupportKind::None);
        EXPECT_EQ(dive.state().stamina, rising ? 9700 : 9800);
        for (int elapsed : {1, 2}) {
            Timeline cancel;
            cancel.step(reverse);
            if (elapsed == 2)
                cancel.step();
            cancel.step(Press(GroundVerb::Cancel, 2));
            EXPECT_EQ(cancel.action() == GroundAction::None, elapsed == 1);
        }
        Timeline lost;
        lost.step(reverse);
        lost.floor = false;
        for (int i = 1; i < duration; ++i)
            lost.step();
        EXPECT_EQ(lost.mode(), SurfaceMode::Air);
        EXPECT_EQ(lost.action(), GroundAction::None);
        EXPECT_LT(lost.step().published[0].state.velocity_mm_s[1], 0);
    }
}

void CheckDiveObstructionsAndBuffer() {
    Timeline blocked;
    blocked.roof = 800;
    blocked.step(Press(GroundVerb::Dolphin));
    for (int i = 0; i < 6; ++i)
        blocked.step();
    EXPECT_LT(blocked.state().position_mm[1], 201);
    EXPECT_EQ(blocked.action(), GroundAction::None);
    Timeline thin;
    thin.wall = 600;
    thin.step(Press(GroundVerb::Dive));
    for (int i = 1; i < 6; ++i)
        thin.step();
    const auto stopped = thin.state().position_mm[2];
    EXPECT_LT(stopped, 450);
    thin.wall = 0;
    thin.step();
    EXPECT_EQ(thin.state().position_mm[2], stopped + 160);

    for (auto sector : {3, 7}) {
        Timeline across;
        auto strafe = Press(GroundVerb::Dive);
        strafe.edges.front().sector = static_cast<std::uint8_t>(sector);
        across.step(strafe);
        for (int i = 1; i < 12; ++i)
            across.step(i == 10 ? Jump(2) : BodyIntentV1{});
        EXPECT_EQ(across.state().position_mm[0], sector == 3 ? 1920 : -1920);
        EXPECT_EQ(across.state().position_mm[2], 0);
        EXPECT_EQ(across.state().ledger.queue.size(), 1u);
        across.step();
        EXPECT_EQ(across.state().velocity_mm_s[1], 5000);
        EXPECT_EQ(across.state().stamina, 9400);
    }
}

void CheckActionPolicy() {
    Timeline noSprint(Sprint(0));
    noSprint.step();
    noSprint.step(Press(GroundVerb::Dolphin));
    EXPECT_EQ(noSprint.receipt().host_code, static_cast<int>(GroundRefusal::Sprint));
    Timeline restricted(
        Sprint(),
        "agile",
        false,
        R"({"schema":"luminumbra.body_restriction.v1","id":"arena","deny":["ground.slide","buoyancy"]})");
    restricted.sample.status = FieldStatus::Unavailable;
    restricted.step(Press(GroundVerb::Slide));
    EXPECT_EQ(restricted.receipt().host_code, static_cast<int>(GroundRefusal::Disabled));
    EXPECT_EQ(restricted.state().stamina, 10000);
    EXPECT_EQ(restricted.work.probes.attempted, 0u);
    restricted.step(Press(GroundVerb::Dive, 2));
    EXPECT_EQ(restricted.action(), GroundAction::Dive);
    for (auto verb : {GroundVerb::Slide, GroundVerb::Dolphin, GroundVerb::Dive}) {
        Timeline milsim(Sprint(), "milsim");
        milsim.step(Press(verb));
        EXPECT_EQ(milsim.action(),
                  verb == GroundVerb::Dive ? GroundAction::Dive : GroundAction::None);
        EXPECT_EQ(milsim.state().stamina, verb == GroundVerb::Dive ? 9800 : 10000);
    }
    for (std::uint16_t t = 0; t < 6; ++t) {
        const auto pose = SampleActionPose(GroundAction::Dive, t, true);
        EXPECT_EQ(pose.light_flinch_ppm, t >= 2 && t < 5 ? 500000 : 1000000);
        EXPECT_FALSE(pose.hands_free);
        EXPECT_GT(pose.torso_pitch, 0);
    }
}

TEST(TraversalMediumTimeline, Momentum) {
    CheckSlideMotion();
    CheckSlideWindows();
    CheckDivePaths();
    CheckDiveObstructionsAndBuffer();
    CheckActionPolicy();
}

void CheckSurfaceTransitions() {
    for (int depth : {249, 250}) {
        Timeline wade(Sprint(0));
        wade.depth = depth;
        for (int i = 0; i < 8; ++i)
            wade.step(Forward());
        EXPECT_EQ(wade.mode(), depth == 249 ? SurfaceMode::Dry : SurfaceMode::Wade);
        EXPECT_EQ(wade.state().velocity_mm_s[2], depth == 249 ? 3600 : 2520);
    }
    Timeline shore(Sprint(0));
    for (int depth : {1170, 1169, 1170, 1169, 1170}) {
        shore.depth = depth;
        shore.step();
        EXPECT_EQ(shore.mode(), SurfaceMode::Wade) << "chatter.medium";
        EXPECT_EQ(shore.memory().consecutive, depth == 1170 ? 1 : 0);
    }
    shore.step();
    EXPECT_EQ(shore.mode(), SurfaceMode::Swim);
    for (int depth : {899, 900, 899}) {
        shore.depth = depth;
        shore.step();
        EXPECT_EQ(shore.mode(), SurfaceMode::Swim);
        EXPECT_EQ(shore.memory().consecutive, depth == 899 ? 1 : 0);
    }
    shore.step();
    EXPECT_EQ(shore.mode(), SurfaceMode::Wade);
    Timeline unsupported(Air(2000, 327));
    unsupported.floor = false;
    unsupported.depth = 1260;
    unsupported.step();
    unsupported.step();
    EXPECT_EQ(unsupported.mode(), SurfaceMode::Swim);
    unsupported.depth = 800;
    unsupported.step();
    unsupported.step();
    EXPECT_EQ(unsupported.mode(), SurfaceMode::Swim);
    EXPECT_EQ(unsupported.memory().consecutive, 0);
}

void CheckSwimForces() {
    for (const int sign : {-1, 1}) {
        Timeline swim(Sprint(0));
        swim.gravity = 231;
        swim.depth = 1260;
        swim.sample.flow.x = static_cast<float>(sign);
        swim.step();
        swim.step();
        EXPECT_EQ(swim.state().velocity_mm_s[0], sign * 250);
        EXPECT_EQ(swim.state().velocity_mm_s[1], 0);
        swim.floor = false;
        swim.step(Forward());
        EXPECT_EQ(swim.state().velocity_mm_s[0], sign * 438);
        EXPECT_EQ(swim.state().velocity_mm_s[1], 0);
        EXPECT_EQ(swim.state().velocity_mm_s[2], 600);
        swim.depth = 1260 + sign * 180;
        swim.step();
        EXPECT_EQ(swim.state().velocity_mm_s[1], sign * 33);
        BodyIntentV1 ascend;
        ascend.axes[2] = 32767;
        swim.step(ascend);
        EXPECT_EQ(swim.state().velocity_mm_s[1], 1500);
        EXPECT_EQ(swim.state().support.kind, SupportKind::None);
        swim.depth = 0;
        swim.step(ascend);
        EXPECT_EQ(swim.state().velocity_mm_s[1], 1269) << "emerged.velocity_y";
        EXPECT_EQ(swim.mode(), SurfaceMode::Swim);
    }
    Timeline heavy(Air(3000, 300));
    heavy.floor = false;
    heavy.depth = 1260;
    heavy.gravity = 300;
    heavy.load.gear_g = 40000;
    heavy.step();
    heavy.step();
    EXPECT_EQ(heavy.state().velocity_mm_s[1], -100);
}

void CheckRelativeImpact() {
    Timeline fall(Air(10000, 0));
    fall.gravity = 250;
    fall.step(Forward());
    EXPECT_EQ(fall.state().velocity_mm_s[1], -250) << "gravity.velocity_y";
    EXPECT_EQ(fall.state().position_mm[1], 9992);
    EXPECT_EQ(fall.state().position_residual[1], -10);
    EXPECT_EQ(fall.state().velocity_mm_s[2], 150);
    fall.step(Forward());
    EXPECT_EQ(fall.state().velocity_mm_s[1], -500);
    EXPECT_EQ(fall.state().velocity_mm_s[2], 300);

    for (const int speed : {4999, 5000, 7999, 8000}) {
        for (const int platform : {-5, 0, 5}) {
            SCOPED_TRACE(testing::Message() << "relative " << speed << " support " << platform);
            Timeline landing(Air(60, 327 + platform * 30 - speed));
            landing.platform = platform;
            landing.step();
            EXPECT_EQ(landing.memory().impact_mm_s, speed);
            EXPECT_EQ(landing.state().velocity_mm_s[1], 0);
            EXPECT_EQ(landing.action(),
                      speed < 5000   ? GroundAction::None
                      : speed < 8000 ? GroundAction::Stumble
                                     : GroundAction::Downed);
        }
    }
}

void CheckRecovery() {
    Timeline stumble(Air(40, -4673));
    stumble.step();
    for (int i = 0; i < 9; ++i) {
        stumble.step(Forward());
        EXPECT_EQ(stumble.state().velocity_mm_s[2] > 0, i >= 3);
        EXPECT_EQ(stumble.action(), i < 8 ? GroundAction::Stumble : GroundAction::None);
    }
    Timeline clear(Air(40, -7673));
    clear.step();
    for (int i = 1; i <= 12; ++i) {
        clear.step();
        EXPECT_EQ(clear.action(), i < 12 ? GroundAction::Downed : GroundAction::None);
    }
    EXPECT_EQ(clear.state().posture, 0);
    Timeline downed(Air(40, -7673));
    downed.step();
    EXPECT_EQ(downed.action(), GroundAction::Downed);
    EXPECT_EQ(downed.state().posture, 2);
    downed.roof = 1300;
    downed.wall = 300;
    for (auto& entry : downed.registry.entries())
        entry.pending.push_back({1, kNpc, {0, 0, 9000}});
    for (int i = 0; i < 15; ++i) {
        downed.step(Forward());
        EXPECT_EQ(downed.action(), GroundAction::Downed);
        EXPECT_EQ(downed.state().posture, 2);
        EXPECT_LT(downed.state().position_mm[2], 150);
        EXPECT_EQ(downed.registry.Find(kPlayer)->shapes.shapes[0].b.y, 450);
    }
    downed.roof = downed.wall = 0;
    downed.step();
    EXPECT_EQ(downed.action(), GroundAction::None);
    EXPECT_EQ(downed.state().posture, 0);
    EXPECT_EQ(downed.registry.Find(kPlayer)->shapes.shapes[0].b.y, 1650);
}

void CheckImpactTap() {
    Timeline tap(Air(40, -3600));
    tap.send(Jump());
    const auto before = HashRegistry(tap.registry);
    tap.refuse = true;
    EXPECT_EQ(tap.attempt().status, StepStatus::Refused);
    EXPECT_EQ(HashRegistry(tap.registry), before);
    EXPECT_TRUE(tap.registry.Find(kPlayer)->ledger.history().empty());
    tap.refuse = false;
    ASSERT_EQ(tap.attempt().status, StepStatus::Published);
    EXPECT_EQ(tap.state().ledger.queue.size(), 1u) << "impact.queued_jump";
    EXPECT_EQ(tap.state().stamina, 10000);
    const auto started = tap.step();
    EXPECT_EQ(started.published.front().stamina_cost, 400);
    EXPECT_EQ(tap.receipt().status, EdgeStatus::Started);
    EXPECT_EQ(tap.receipt().tick, 2u);
    EXPECT_EQ(tap.state().velocity_mm_s[1], 5000);
    tap.step(Jump());
    EXPECT_EQ(tap.state().velocity_mm_s[1], 4673);
    EXPECT_EQ(tap.state().stamina, 9600);
    EXPECT_EQ(tap.registry.Find(kPlayer)->ledger.history().size(), 2u);
    EXPECT_TRUE(tap.state().ledger.queue.empty());
}

TEST(TraversalMediumTimeline, Shore) {
    CheckSurfaceTransitions();
    CheckSwimForces();
    CheckRelativeImpact();
    CheckRecovery();
    CheckImpactTap();
}

TEST(TraversalMediumTimeline, FrozenReadAndBudget) {
    Timeline lane;
    lane.send(Press(GroundVerb::Slide));
    const auto before = HashRegistry(lane.registry);
    lane.stale = true;
    EXPECT_EQ(lane.attempt().fault, SweepFault::UnknownGeometry);
    lane.stale = false;
    lane.duplicate_owner = true;
    EXPECT_EQ(lane.attempt().fault, SweepFault::UnknownGeometry);
    lane.duplicate_owner = false;
    lane.exhaust_casts = true;
    EXPECT_EQ(lane.attempt().fault, SweepFault::CastBudget);
    EXPECT_EQ(lane.work.casts, (WorkCounter{65, 64, 1, 64}));
    lane.exhaust_casts = false;
    lane.sample.status = FieldStatus::Unavailable;
    EXPECT_EQ(lane.attempt().fault, SweepFault::UnknownGeometry);
    EXPECT_EQ(HashRegistry(lane.registry), before);
    lane.sample.status = FieldStatus::Absent;
    ASSERT_EQ(lane.attempt().status, StepStatus::Published);
    EXPECT_EQ(lane.action(), GroundAction::Slide);
    auto invalid = lane.state();
    GroundMemory memory;
    invalid.modules.front().bytes.push_back(0);
    EXPECT_FALSE(ReadGround(*lane.profile, invalid, memory));
    WorkBudget budget;
    ASSERT_TRUE(WorkBudget::take(budget.probes, 16, 16));
    SurfaceWater water;
    EXPECT_EQ(ReadSurface({}, {}, 0, lane.state(), *lane.profile, budget, water),
              SweepFault::ProbeBudget);
    EXPECT_EQ(budget.probes, (WorkCounter{17, 16, 1, 16}));

    const CollisionLease lease{77, 2, 4, 9};
    MediumView medium;
    medium.valid = true;
    medium.generation = lease.generation;
    medium.tick = lease.tick;
    medium.edit_revision = lease.edit_revision;
    medium.count = 2;
    medium.samples[0].token = 5;
    medium.samples[0].water = {FieldStatus::Present, 3.0f, {-2, 3}};
    medium.samples[1].token = 8;
    medium.samples[1].water = {FieldStatus::Absent, -3.0f, {}};
    medium.content_hash = HashMedium(medium);
    budget.begin_tick();
    EXPECT_EQ(ReadSurface(medium, lease, 8, lane.state(), *lane.profile, budget, water),
              SweepFault::None);
    EXPECT_EQ(water.mode, SurfaceMode::Dry);
    EXPECT_EQ(ReadSurface(medium, lease, 5, lane.state(), *lane.profile, budget, water),
              SweepFault::None);
    EXPECT_EQ(water.consecutive, 1);
    EXPECT_EQ(water.flow_mm_s[0], -2000);
    medium.samples[0].water.level = 0;
    EXPECT_EQ(ReadSurface(medium, lease, 5, lane.state(), *lane.profile, budget, water),
              SweepFault::UnknownGeometry);
}

TEST(TraversalMediumTimeline, RestoreAndOrdering) {
    Timeline a;
    Timeline b(Sprint(), "balanced", true);
    // Replay the former Balanced crouch and crawl speeds on the same course. This rig
    // has no gait stride, so the accompanying stride change cannot affect its phase.
    Timeline former;
    ASSERT_EQ(former.stances.stride_um, 0);
    former.stances.speeds_mm_s = {0, 0, 1800, 900};
    a.wall = b.wall = former.wall = 1800;
    std::uint64_t first = kSeed, second = kSeed, previous = kSeed;
    for (int i = 1; i <= 48; ++i) {
        SCOPED_TRACE(testing::Message()
                     << "tick " << i << " owner 17 profile " << a.profile->authority_sha256
                     << " rig " << a.profile->rig_authority);
        if (i == 10)
            a.wall = b.wall = former.wall = 0;
        if (i == 19)
            a.depth = b.depth = former.depth = 1260;
        if (i == 24) {
            a.floor = b.floor = former.floor = false;
            a.depth = b.depth = former.depth = 850;
        }
        auto command = i == 1 ? Press(GroundVerb::Dolphin) : Forward();
        if (i == 16)
            command = Jump();
        const auto left = a.step(command);
        const auto right = b.step(command);
        detail::fold(previous, HashPublications(former.step(command).published));
        ASSERT_EQ(left.visits, right.visits);
        ASSERT_EQ(a.work, b.work);
        for (std::size_t k = 0; k < 2; ++k) {
            const auto& p = left.published.at(k);
            const auto& q = right.published.at(k);
            ASSERT_EQ(p.state.position_mm, q.state.position_mm);
            ASSERT_EQ(p.state.velocity_mm_s, q.state.velocity_mm_s);
            ASSERT_EQ(p.state.action_id, q.state.action_id);
            ASSERT_EQ(p.state.medium, q.state.medium);
            ASSERT_EQ(p.state.ledger, q.state.ledger);
            ASSERT_EQ(p.contacts, q.contacts);
            ASSERT_EQ(p.pair_contacts, q.pair_contacts);
            ASSERT_EQ(p.stamina_cost, q.stamina_cost);
            ASSERT_EQ(p.pose_begin, q.pose_begin);
            ASSERT_EQ(p.pose_end, q.pose_end);
            ASSERT_EQ(p.state, q.state);
        }
        detail::fold(first, HashPublications(left.published));
        detail::fold(second, HashPublications(right.published));
        ASSERT_EQ(first, second);
        b.reopen();
    }
    EXPECT_EQ(a.commands, 6267737008879580100ULL);
    EXPECT_EQ(a.geometry, 9384959241038702549ULL);
    EXPECT_EQ(a.profile->authority_sha256,
              "62072a9c2e5acf3e1e9b027ee2c59a70273fb8c4835f08b128270e0de2f08687");
    EXPECT_EQ(a.profile->rig_authority,
              "b979278e01b9c24d8c19d15f1552f164b9fb3eba0ad5112f0be011f96dbc2368");
    ASSERT_EQ(former.commands, a.commands);
    ASSERT_EQ(former.geometry, a.geometry);
    ASSERT_EQ(previous, 14581762222817529650ULL);
    // Balanced now crouch-walks at 1400 mm/s and crawls at 600 mm/s after the dive.
    EXPECT_EQ(first, 14144628639636605510ULL);
    EXPECT_EQ(a.commands, b.commands);
    EXPECT_EQ(a.geometry, b.geometry);
    EXPECT_EQ(a.profile->authority_sha256, b.profile->authority_sha256);
    RecordProperty("seed", std::to_string(kSeed));
#ifdef _MSC_VER
    RecordProperty("build", std::to_string(_MSC_VER));
#else
    RecordProperty("build", __VERSION__);
#endif
    RecordProperty("commands", std::to_string(a.commands));
    RecordProperty("geometry", std::to_string(a.geometry));
    RecordProperty("profile", a.profile->authority_sha256);
    RecordProperty("rig", a.profile->rig_authority);
    RecordProperty("publication", std::to_string(first));
}

// Sounds come from the real pipeline, with no audio device anywhere.
TEST(BodySounds, PipelineStepsFollowContactsAndNeverChangeTheBody) {
    using Luminumbra::Client::BodySoundTimeline;
    const auto run = [](bool audio, std::vector<BodySoundEvent>& heard, bool jump) {
        Timeline t(Sprint(0));
        t.stances.stride_um = 3'600'000;
        BodySoundTimeline sounds;
        if (audio)
            (void)sounds.Observe({&t.state(), 1});
        auto hash = kSeed;
        for (std::uint32_t i = 0; i < 120; ++i) {
            // A 5 m/s launch stands in for the jump module of the traversal rig.
            if (jump && i == 60) {
                for (const auto& key : {kPlayer, kNpc}) {
                    auto* entry = t.registry.Find(key);
                    auto state = entry->ledger.state();
                    state.support = {};
                    state.velocity_mm_s[1] = 5000;
                    entry->ledger = IntentLedger(state, t.profile->verbs);
                }
                if (audio) {
                    sounds.Clear();
                    (void)sounds.Observe({&t.state(), 1});
                }
            }
            const auto result = t.step(Forward());
            detail::fold(hash, HashPublications(result.published));
            if (audio) {
                auto update = sounds.Observe({&t.state(), 1});
                heard.insert(heard.end(), update.play.begin(), update.play.end());
                EXPECT_TRUE(update.fade.empty());
            }
        }
        return std::pair{hash, t.state().position_mm[2]};
    };
    std::vector<BodySoundEvent> heard, none;
    const auto on = run(true, heard, false);
    const auto off = run(false, none, false);
    EXPECT_EQ(on, off);
    EXPECT_TRUE(none.empty());
    // Two contacts for each 4 m sprint stride, alternating feet. The start has
    // shorter steps, so it adds at most one more.
    ASSERT_GE(heard.size(), static_cast<std::size_t>(on.second / 2000));
    ASSERT_LE(heard.size(), static_cast<std::size_t>(on.second / 2000 + 1));
    for (std::size_t i = 0; i < heard.size(); ++i) {
        EXPECT_EQ(heard[i].id.kind, BodySoundKind::Footstep);
        EXPECT_EQ(heard[i].id.detail, i % 2 == 0 ? 1 : 0);
    }

    heard.clear();
    const auto jumped = run(true, heard, true);
    EXPECT_EQ(jumped, run(false, none, true));
    EXPECT_EQ(std::count_if(heard.begin(),
                            heard.end(),
                            [](const auto& e) { return e.id.kind == BodySoundKind::Land; }),
              1);
    // The 5 m/s arc leaves the ground for about 30 ticks and stays silent.
    std::uint64_t land = 0;
    for (const auto& event : heard)
        if (event.id.kind == BodySoundKind::Land)
            land = event.id.tick;
    for (const auto& event : heard)
        EXPECT_FALSE(event.id.tick > 61 && event.id.tick < land) << event.id.tick;
}

// Heard steps per second at a steady gait, on the stride the game ships.
TEST(BodySounds, CadenceIsBelievableAtEveryGait) {
    std::string error;
    const auto shipped = luminumbra::game::CompileBalancedBiped(error);
    ASSERT_NE(shipped, nullptr) << error;
    struct Gait {
        const char* name;
        std::string preset;
        std::uint64_t held;
        std::uint8_t posture;
        std::uint16_t pace;
        int speed_mm_s;
        double low, high;
    };
    const auto& speeds = Tuning(BipedPreset::Balanced).speeds;
    constexpr int kSeconds = 6; // The floor is 60 m long.
    for (const Gait& gait :
         {Gait{"walk", "balanced", 0, 0, 65535, speeds[0], 1.6, 2.2},
          Gait{"sprint", "balanced", kHeldSprint, 0, 65535, speeds[1], 2.5, 3.2},
          // The authored clips step this often: short steps, so quicker than an upright walk.
          Gait{"crouch", "balanced", 0, 1, 65535, speeds[2], 2.0, 2.5},
          Gait{"prone", "balanced", 0, 2, 65535, speeds[3], 1.1, 1.5},
          // Half pace takes shorter steps, not the same step in slow motion.
          Gait{"slow walk", "balanced", 0, 0, 32768, speeds[0] / 2, 1.4, 1.9},
          Gait{"agile walk", "agile", 0, 0, 65535, 4200, 1.6, 2.2},
          Gait{"agile sprint", "agile", kHeldSprint, 0, 65535, 7200, 2.5, 3.2},
          Gait{"milsim walk", "milsim", 0, 0, 65535, 3000, 1.6, 2.2},
          Gait{"milsim sprint", "milsim", kHeldSprint, 0, 65535, 5400, 2.5, 3.2}}) {
        SCOPED_TRACE(gait.name);
        auto spawn = Sprint(0);
        spawn.posture = gait.posture;
        spawn.position_mm[2] = -29000;
        Timeline t(spawn, gait.preset);
        t.stances.stride_um = shipped->stances.stride_um;
        Luminumbra::Client::BodySoundTimeline sounds;
        auto command = Forward();
        command.held = gait.held;
        command.pace = gait.pace;
        const auto rest = [&] {
            // A sprint tires within the sample; this measures the gait alone.
            for (const auto& key : {kPlayer, kNpc}) {
                auto* entry = t.registry.Find(key);
                auto state = entry->ledger.state();
                state.stamina = 10000;
                state.fatigue = 0;
                entry->ledger = IntentLedger(state, t.profile->verbs);
            }
        };
        for (int i = 0; i < 30; ++i) {
            t.step(command);
            rest();
        }
        (void)sounds.Observe({&t.state(), 1});
        const auto start = t.state().position_mm[2];
        std::size_t steps = 0;
        for (int i = 0; i < kSeconds * 30; ++i) {
            t.step(command);
            const auto update = sounds.Observe({&t.state(), 1});
            steps += static_cast<std::size_t>(
                std::count_if(update.play.begin(), update.play.end(), [](const auto& e) {
                    return e.id.kind == BodySoundKind::Footstep;
                }));
            rest();
        }
        const double cadence = static_cast<double>(steps) / kSeconds;
        RecordProperty(std::string(gait.name) + " steps/s", std::to_string(cadence));
        EXPECT_NEAR(static_cast<double>(t.state().position_mm[2] - start) / kSeconds,
                    gait.speed_mm_s,
                    20.0);
        EXPECT_GE(cadence, gait.low);
        EXPECT_LE(cadence, gait.high);
    }
}

TEST(BodySounds, PipelineSlideStartsAndEndsOnce) {
    Timeline t;
    t.stances.stride_um = 3'600'000;
    Luminumbra::Client::BodySoundTimeline sounds;
    (void)sounds.Observe({&t.state(), 1});
    std::vector<BodySoundEvent> heard;
    for (int i = 0; i < 90; ++i) {
        t.step(i == 0 ? Press(GroundVerb::Slide) : BodyIntentV1{});
        auto update = sounds.Observe({&t.state(), 1});
        heard.insert(heard.end(), update.play.begin(), update.play.end());
    }
    const auto count = [&](BodySoundKind kind) {
        return std::count_if(heard.begin(), heard.end(), [&](const auto& e) {
            return e.id.kind == kind && e.action == BodySoundAction::Slide;
        });
    };
    EXPECT_EQ(count(BodySoundKind::ActionStart), 1);
    EXPECT_EQ(count(BodySoundKind::ActionEnd), 1);
    EXPECT_EQ(count(BodySoundKind::Footstep), 0);
}
} // namespace
