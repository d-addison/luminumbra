// The independent clock below evaluates scalar knots as ratios. No tuning,
// motion, sweep or resource helper supplies an expected value.
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BipedMotion.h"
#include "luminumbra_common/body/BodyCodec.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace luminumbra::body;

struct Reference {
    const char* id;
    int walk, sprint, crouch, prone, accel, brake, yaw, fast_yaw, lower, crawl;
};
constexpr auto kCases =
    std::to_array<Reference>({{"balanced", 3600, 6000, 1400, 600, 8, 5, 15, 9, 5, 9},
                              {"agile", 4200, 7200, 2100, 1200, 6, 4, 18, 12, 4, 7},
                              {"milsim", 3000, 5400, 1500, 600, 10, 7, 12, 6, 6, 12}});
constexpr BodyKey kOwner{BodyKind::Avatar, 17, 1};
constexpr BodyKey kOther{BodyKind::Creature, 17, 1};

int Nearest(int n, int d) {
    return n < 0 ? -((-n + d / 2) / d) : (n + d / 2) / d;
}
int Accelerate(int speed, int t, int a) {
    t = std::clamp(t, 0, a);
    return Nearest(speed * (2 * t <= a ? 4 * t : a + 2 * t), 3 * a);
}
int Brake(int speed, int t, int b) {
    t = std::clamp(t, 0, b);
    const int middle = b / 2;
    const int removed = t <= middle ? Nearest(2 * speed * t, 3 * middle)
                                    : Nearest(speed * (2 * b - 3 * middle + t), 3 * (b - middle));
    return speed - removed;
}

RigGeometry Rig() {
    RigGeometry rig;
    rig.roles.resize(2);
    rig.roles[0].id = "base";
    rig.roles[1].parent = 0;
    rig.roles[1].id = "view";
    rig.viewOrigin = {0, 1'700'000, 90'000};
    rig.eyeRoles = {1};
    rig.roles[1].local.position = rig.viewOrigin;
    rig.capabilities = kCapView | kCapBipedGait;
    rig.gait.push_back({"step", 1200000, {}});
    rig.envelope = {1'800'000, 150'000, 350'000};
    for (const int height : {1800, 1200, 600}) {
        RigShape capsule;
        capsule.local.position.y = height * 500;
        capsule.dimensions = {150000, height * 500 - 150000, 0};
        rig.stances.push_back({std::to_string(height), {capsule}});
    }
    return rig;
}

std::shared_ptr<const BodyProfile> Profile(const Reference& ref, bool resources = true) {
    const auto rig = Rig();
    const auto pin = Sha256Hex("base.view:1700,90/1800,1200,600/r150/stride1200");
    const std::string json =
        R"({"schema":"luminumbra.body_profile.v1","id":"fixture","revision":1,
        "rig":{"plan":"biped","authority":")" +
        pin + R"("},
        "physical":{"mass_g":80000,"media":["ground"],"materials":[1]},
        "features":[{"id":"motion.)" +
        ref.id + R"(","module":42,"api":{"major":1,"minor":0},
        "state":{"schema":1,"bytes":52},"phase":"motion","queries":8,
        "writes":["root","posture","gait","camera","cost"],"verbs":["core.stance_step"]})" +
        (resources ? R"(,{"id":"stamina","module":2,"api":{"major":1,"minor":0},"phase":"cost"},
        {"id":"injury","module":3,"api":{"major":1,"minor":0},"phase":"constraint"})"
                   : "") +
        "]}";
    ProfileInputs in;
    in.rig = &rig;
    in.rig_authority = pin;
    in.profile = json;
    ProfileError error;
    std::shared_ptr<const BodyProfile> result;
    if (!CompileBodyProfile(in, result, error))
        throw std::runtime_error(error.message);
    return result;
}

SweepCandidate Box(std::uint32_t id, Vec3i at, Vec3i half) {
    SweepCandidate box;
    box.target.kind = box.kind = CandidateKind::Box;
    box.target.geometry = detail::SolidId({id, 1, 0}, 0);
    box.priority = Obstruction::Solid;
    box.origin_mm = {at.x, at.y, at.z};
    box.half_mm = half;
    return box;
}

// One real ledger per body. Reverse insertion, command completion and gather
// order on replay. Only the staging hooks opt in to the biped.
struct Course {
    std::shared_ptr<const BodyProfile> profile;
    BipedStances rig;
    BipedModules modules;
    BodyRegistry registry;
    StepHooks hooks;
    bool roof = false, wall = false, reversed = false;
    std::uint64_t commands = 17;
    WorkBudget work;

    Course(const Reference& ref,
           bool reverse = false,
           int posture = 0,
           bool resources = true,
           int stamina = 10000)
        : profile(Profile(ref, resources))
        , modules{*profile, rig}
        , reversed(reverse) {
        if (CompileStances(Rig(), rig) != SweepFault::None)
            throw std::runtime_error("stance fixture");
        for (const auto key : {reverse ? kOther : kOwner, reverse ? kOwner : kOther}) {
            BodyState state;
            state.key = key;
            state.position_mm = {key == kOwner ? 0 : 4000, 0, 0};
            state.stamina = static_cast<std::uint16_t>(stamina);
            state.posture = static_cast<std::uint8_t>(posture);
            state.support.kind = SupportKind::Rigid;
            registry.Add(BodyEntry(state, rig.sets.at(static_cast<std::size_t>(posture))));
        }
        hooks.decide_modules = [this](const DecideInput& in, BodyState& s, Decision& d) {
            return modules.Decide(in, s, d);
        };
        hooks.posture = [this](const DecideInput& in,
                               BodyState& s,
                               SweepShapeSet& shapes,
                               const CandidateSet& set,
                               WorkBudget& budget) {
            const auto fault = modules.Posture(in, s, shapes, set, budget);
            work = budget;
            return fault;
        };
        hooks.candidates =
            [this](const BodyKey&, const BodyState&, CandidateSet& set, WorkBudget& budget) {
                std::vector<SweepCandidate> obstacles{Box(1, {0, -500, 0}, {50000, 500, 50000})};
                if (roof)
                    obstacles.push_back(Box(2, {0, 1400, 0}, {10000, 100, 10000}));
                if (wall)
                    obstacles.push_back(Box(3, {270, 1000, 0}, {5, 1000, 500}));
                if (reversed)
                    std::reverse(obstacles.begin(), obstacles.end());
                for (const auto& box : obstacles) {
                    if (auto f = AddCandidate(set, box, budget); f != SweepFault::None)
                        return f;
                }
                return SweepFault::None;
            };
    }

    const BodyState& owner() const {
        return registry.Find(kOwner)->ledger.state();
    }

    BipedMemory memory() const {
        BipedMemory result;
        if (!ReadBiped(*profile, owner(), result))
            throw std::runtime_error("invalid continuation");
        return result;
    }

    void send(BodyIntentV1 command) {
        command.tick = owner().tick + 1;
        command.command_sequence = static_cast<std::uint32_t>(command.tick);
        for (auto& entry : registry.entries()) {
            command.key = entry.ledger.state().key;
            std::vector<std::uint8_t> bytes;
            ASSERT_TRUE(EncodeIntent(command, bytes).ok());
            if (command.key == kOwner)
                commands = commands * 1099511628211ULL ^ HashBytes(bytes);
            BodyIntentV1 decoded;
            ASSERT_TRUE(DecodeIntent(bytes, decoded).ok());
            ASSERT_EQ(entry.ledger.Admit(decoded).status, AdmitStatus::Accepted);
        }
    }

    BodyStepResult step(const BodyIntentV1& command = {}) {
        send(command);
        auto result = StepBodies(registry, owner().tick + 1, hooks);
        if (result.status != StepStatus::Published || result.published.size() != 2)
            throw std::runtime_error(std::string(SweepFaultName(result.fault)));
        return result;
    }
};

BodyIntentV1 Forward(int direction = 1, bool sprint = false) {
    BodyIntentV1 cmd;
    cmd.axes[1] = static_cast<std::int16_t>(direction * 32767);
    cmd.pace = 65535;
    if (sprint)
        cmd.held = kHeldSprint;
    return cmd;
}

enum class Run {
    Rest,
    Walk,
    Brake,
    Sprint,
    Reverse,
    Crouch,
    Prone,
    Loaded,
    Limp,
    Disabled,
    DeadZone,
    Turn
};

// Full gait cycle in mm for the 1.2 m fixture rig, a third of the shipped one. At
// full speed every preset takes 2 walking and 3 sprinting steps per second on the
// shipped rig. Agile and Milsim take 1.5 crouched and 0.75 prone ones. Balanced
// covers 1.2 m crouched and 0.9 m prone per cycle, as its clips do. The cycle falls linearly to 2/9
// of the rig's own as the body slows. A limp is 65% of both.
double Stride(const Reference& ref, const BodyState& state, int speed, bool limp) {
    const bool sprint = state.gait == 2;
    const double full_speed = state.posture == 1   ? ref.crouch
                              : state.posture == 2 ? ref.prone
                              : sprint             ? ref.sprint
                                                   : ref.walk;
    const bool balanced = ref.crouch == 1400;
    const double steps = state.posture == 1   ? (balanced ? 7.0 / 3.0 : 1.5)
                         : state.posture == 2 ? (balanced ? 4.0 / 3.0 : 0.75)
                         : sprint             ? 3.0
                                              : 2.0;
    const double part = limp ? 0.65 : 1.0;
    const double slow = 1200 * 2.0 / 9.0, full = 2 * full_speed / steps / 3;
    return part * (slow + (full - slow) * speed / (full_speed * part));
}

void Trace(const Reference& ref, Run run) {
    const int posture = run == Run::Crouch ? 1 : run == Run::Prone ? 2 : 0;
    const bool resources = run != Run::Disabled;
    const bool sprint = run == Run::Sprint || !resources;
    const bool loaded = run == Run::Loaded;
    const bool limp = run == Run::Limp;
    const int initial = resources ? 10000 : 100;
    Course first(ref, false, posture, resources, initial),
        again(ref, true, posture, resources, initial);
    for (auto* course : {&first, &again}) {
        if (loaded)
            course->modules.input.load = {5000, 12000, 23000};
        course->modules.input.load.leg_injured = limp || !resources;
    }
    const int top = posture == 1   ? ref.crouch
                    : posture == 2 ? ref.prone
                    : sprint       ? ref.sprint
                    : loaded       ? ref.walk * 4 / 5
                    : limp         ? ref.walk * 65 / 100
                                   : ref.walk;
    const int a = ref.accel + (loaded ? 4 : 0), b = ref.brake + (loaded ? 2 : 0);
    int distance = 0, remainder = 0, yaw = 0;
    std::uint16_t phase = 0;
    for (int t = 1; t <= 60; ++t) {
        SCOPED_TRACE(::testing::Message()
                     << ref.id << " case " << static_cast<int>(run) << " owner 17 tick " << t);
        auto command = Forward(1, sprint);
        int expected = Accelerate(top, t, a);
        if ((run == Run::Brake || loaded || run == Run::DeadZone || run == Run::Reverse) &&
            t > 16) {
            command = {};
            expected = Brake(top, t - 16, b);
            if (run == Run::Reverse) {
                command = Forward(-1);
                if (t > 16 + b)
                    expected = -Accelerate(top, t - 16 - b, a);
            }
            if (run == Run::DeadZone) {
                command = Forward(t % 2 ? -1 : 1);
                command.pace = static_cast<std::uint16_t>(t * 10);
            }
        }
        if (run == Run::Rest || run == Run::Turn) {
            command = {};
            expected = 0;
            if (run == Run::Turn) {
                if (t <= 6)
                    command.look_yaw = 30 * 256;
                yaw += (t == 1 || t == 7) ? ref.yaw * 128 : t <= 6 ? ref.yaw * 256 : 0;
            }
        }
        const auto sample = first.step(command);
        const auto replay = again.step(command);
        ASSERT_EQ(HashVisits(sample.visits), HashVisits(replay.visits));
        ASSERT_EQ(HashPublications(sample.published), HashPublications(replay.published));
        const auto& state = first.owner();
        ASSERT_EQ(state.velocity_mm_s[2], expected) << "velocity_mm_s[2]";
        EXPECT_EQ(state.velocity_mm_s[0], 0);
        EXPECT_EQ(state.velocity_mm_s[1], 0);
        remainder += expected;
        distance += remainder / 30;
        const int travel = std::abs(remainder / 30);
        phase = static_cast<std::uint16_t>(
            phase + std::lround(travel * 65536.0 / Stride(ref, state, travel * 30, limp)));
        EXPECT_EQ(state.gait_phase, phase);
        remainder %= 30;
        EXPECT_EQ(state.position_residual[2], remainder);
        EXPECT_EQ(state.position_mm[2], distance);
        EXPECT_EQ(state.yaw, yaw);
        EXPECT_EQ(state.stamina, initial - (resources && sprint ? 40 * t : 0));
        EXPECT_EQ(state.fatigue, 0);
        EXPECT_EQ(state.gait == 5, limp);
        EXPECT_EQ(sample.published.front().stamina_cost, resources && sprint ? 40 : 0);
        if (t == 23) {
            std::vector<std::uint8_t> bytes;
            ASSERT_TRUE(EncodeState(state, bytes).ok());
            BodyState restored;
            ASSERT_TRUE(DecodeState(bytes, restored).ok());
            again.registry.Find(kOwner)->ledger = IntentLedger(restored);
        }
    }
    // Independently packed V1 records, FNV-1a per command, folded from
    // seed 17 in tick order. Stance and load are Read data in this course.
    constexpr auto commands = std::to_array<std::uint64_t>({0x81973087cc64353dULL,
                                                            0x592d840aa11d67b5ULL,
                                                            0x16571a4ddc48a1ddULL,
                                                            0xf56984c7a9dc1501ULL,
                                                            0x16959bb179f210e1ULL,
                                                            0x592d840aa11d67b5ULL,
                                                            0x592d840aa11d67b5ULL,
                                                            0x16571a4ddc48a1ddULL,
                                                            0x592d840aa11d67b5ULL,
                                                            0xf56984c7a9dc1501ULL,
                                                            0x06c1a88367f99b11ULL,
                                                            0x2d41a1b304b803a1ULL});
    EXPECT_EQ(first.commands, commands.at(static_cast<std::size_t>(run)));
    EXPECT_EQ(first.commands, again.commands);
    EXPECT_EQ(first.profile->authority_sha256, again.profile->authority_sha256);
    EXPECT_EQ(first.owner().tick, 60u);
}

TEST(BipedFeelOracle, Curves) {
    for (const auto& ref : kCases)
        for (const auto run : {Run::Rest,
                               Run::Walk,
                               Run::Brake,
                               Run::Sprint,
                               Run::Reverse,
                               Run::Crouch,
                               Run::Prone,
                               Run::Loaded,
                               Run::Limp,
                               Run::Disabled,
                               Run::DeadZone,
                               Run::Turn})
            Trace(ref, run);
    EXPECT_EQ(Accelerate(3600, 1, 8), 600);
    EXPECT_EQ(Brake(3600, 1, 5), 2400);
    EXPECT_NE(Brake(3600, 1, 5), 2800);
    EXPECT_NE(Brake(3600, 2, 5), Brake(3600, 2, 6));
}

TEST(BipedFeelOracle, Resources) {
    Course course(kCases[0]);
    const auto& profile = *course.profile;
    BodyModifiers mods;
    EXPECT_TRUE(CanCarry(profile, {5000, 12000, 0}, 23000));
    EXPECT_FALSE(CanCarry(profile, {5000, 12000, 0}, 23001));
    ASSERT_TRUE(ResolveResources(profile, {5000, 12000, 23000, true}, course.owner(), mods));
    EXPECT_EQ(mods.mass_g, 120000u);
    EXPECT_EQ(mods.stride_ppm, 650000);
    EXPECT_EQ(mods.turn_ppm, 750000);
    EXPECT_EQ(mods.speed_ppm, 520000);
    auto winged = profile;
    winged.capabilities |= kCapLift;
    ASSERT_TRUE(ResolveResources(winged, {0, 0, 0, false, true}, course.owner(), mods));
    EXPECT_FALSE(mods.capabilities & kCapLift);
    ASSERT_TRUE(ResolveResources(winged, {}, course.owner(), mods));
    EXPECT_TRUE(mods.capabilities & kCapLift);
    for (auto& feature : winged.features)
        if (feature.id == "injury" || feature.id == "stamina")
            feature.residency = FeatureResidency::Cosmetic;
    ASSERT_TRUE(ResolveResources(winged, {0, 0, 0, true, true}, course.owner(), mods));
    EXPECT_TRUE(mods.capabilities & kCapLift);
    EXPECT_FALSE(mods.limp);
    EXPECT_FALSE(mods.stamina_enabled);
    for (int t = 1; t <= 213; ++t) {
        course.step(Forward(1, true));
        EXPECT_EQ(course.owner().stamina, 10000 - 40 * t);
        EXPECT_EQ(course.owner().fatigue, t / 90 * 500);
    }
    course.step(Forward(1, true));
    EXPECT_EQ(course.owner().stamina, 1480);
    EXPECT_EQ(course.owner().gait, 1);
    ASSERT_TRUE(ResolveResources(profile, {}, course.owner(), mods));
    EXPECT_EQ(mods.recovery_ticks, 2);
    EXPECT_FALSE(mods.sprint_allowed);
    for (int t = 1; t <= 300; ++t) {
        course.step();
        const int loss = 1000 - t / 150 * 500;
        EXPECT_EQ(course.owner().fatigue, loss);
        EXPECT_EQ(
            course.owner().stamina,
            std::min(
                {10000 - loss, 1480 + 30 * std::max(0, t - 15), 9500 + 30 * std::max(0, t - 299)}));
    }
    for (const auto& ref : kCases) {
        Course turning(ref);
        turning.modules.input.load.gear_g = 40000;
        auto cmd = Forward(1, true);
        cmd.look_yaw = 30 * 256;
        turning.step(cmd);
        EXPECT_EQ(turning.owner().yaw, ref.fast_yaw * 96);
        turning.step(cmd);
        EXPECT_EQ(turning.owner().yaw, ref.fast_yaw * 288);
        turning.modules.input.turn_cap = 256;
        turning.step(cmd);
        EXPECT_EQ(turning.owner().yaw, ref.fast_yaw * 288 + 256);
    }
}

TEST(BipedFeelOracle, Posture) {
    for (const auto& ref : kCases) {
        Course c(ref), mirror(ref, true);
        for (int t = 1; t <= 60; ++t) {
            SCOPED_TRACE(::testing::Message() << ref.id << " owner 17 tick " << t);
            for (auto* course : {&c, &mirror}) {
                course->modules.input.posture.target = t <= 18 ? Stance::Prone : Stance::Stand;
                course->roof = t >= 19 && t <= 36;
            }
            const auto a = c.step(), b = mirror.step();
            EXPECT_EQ(HashPublications(a.published), HashPublications(b.published));
            const auto p = c.memory().pose;
            const int phase = t <= 18   ? std::min(t, ref.lower + ref.crawl)
                              : t <= 36 ? std::max(ref.lower, ref.lower + ref.crawl - (t - 18))
                                        : std::max(0, ref.lower - (t - 36));
            ASSERT_EQ(p.phase, phase) << "stance_phase";
            EXPECT_EQ(c.owner().posture,
                      t < ref.lower               ? 0
                      : t < ref.lower + ref.crawl ? 1
                      : t < 18 + ref.crawl        ? 2
                      : t < 36 + ref.lower        ? 1
                                                  : 0);
            if (t > 18 + ref.crawl && t <= 36) {
                EXPECT_TRUE(p.blocked & kBlockedStance);
            }
            const int height = phase <= ref.lower
                                   ? 1800 - Nearest(600 * phase, ref.lower)
                                   : 1200 - Nearest(600 * (phase - ref.lower), ref.crawl);
            const auto& shape = c.registry.Find(kOwner)->shapes.shapes[0];
            EXPECT_EQ(shape.b.y + shape.radius, height);
        }

        EXPECT_EQ(c.commands, 0x81973087cc64353dULL);
        Course lean(ref), repeat(ref, true);
        int offset = 0;
        for (int t = 1; t <= 60; ++t) {
            SCOPED_TRACE(::testing::Message() << ref.id << " owner 17 lean tick " << t);
            auto cmd = Forward();
            const int direction = t <= 4 ? 1 : t <= 12 ? -1 : 0;
            cmd.axes[3] = static_cast<std::int16_t>(direction * 32767);
            if (t <= 3) {
                cmd.held = kHeldFreeLook;
                cmd.look_yaw = cmd.look_pitch = 30 * 256;
            }
            if (t >= 8 && t <= 10) {
                cmd.held = kHeldFreeLook;
                cmd.look_yaw = cmd.look_pitch = -30 * 256;
            }
            const auto a = lean.step(cmd), b = repeat.step(cmd);
            EXPECT_EQ(HashPublications(a.published), HashPublications(b.published));
            const auto p = lean.memory().pose;
            offset += std::clamp(direction * 1000 - offset, -250, 250);
            ASSERT_EQ(p.lean_quarters, offset) << "lean_quarters";
            EXPECT_EQ(p.lean_mm(), Nearest(offset, 4));
            EXPECT_EQ(p.roll(), Nearest(offset * 3072, 1000));
            const int index = t <= 7 ? t : t - 7, sign = t <= 7 ? 1 : -1;
            const auto head = [&](int limit) {
                return sign * 256 *
                       (index <= 3 ? std::min(limit, 30 * index) * 4
                                   : limit * std::max(0, 7 - index)) /
                       4;
            };
            EXPECT_EQ(p.look_yaw, head(75));
            EXPECT_EQ(p.look_pitch, head(45));
            EXPECT_EQ(lean.owner().yaw, 0);
            EXPECT_EQ(lean.owner().pitch, 0);
            EXPECT_EQ(lean.memory().aim_offset, 0);
            EXPECT_EQ(lean.owner().velocity_mm_s[2], Accelerate(ref.walk, t, ref.accel));
        }
        EXPECT_EQ(lean.commands, 0x51c6f07ce0aa2cf1ULL);
    }
}

TEST(BipedFeelOracle, EffectiveMass) {
    for (bool reversed : {false, true}) {
        Course c(kCases[0], reversed);
        auto other = c.registry.Find(kOther)->ledger.state();
        other.position_mm = {0, 0, 350};
        c.registry.Find(kOther)->ledger = IntentLedger(other);
        c.hooks.decide_modules = [](const DecideInput& in, BodyState&, Decision& out) {
            out.mass_g = in.key == kOwner ? 120000 : 80000;
            out.velocity_mm_s[2] = in.key == kOwner ? 3000 : 0;
            return SweepFault::None;
        };
        c.hooks.posture = {};
        c.step();
        const auto& a = c.registry.Find(kOwner)->pending;
        const auto& b = c.registry.Find(kOther)->pending;
        ASSERT_EQ(a.size(), 1u);
        ASSERT_EQ(b.size(), 1u);
        EXPECT_LT(a.front().delta_mm_s[2], 0);
        EXPECT_EQ(-3 * a.front().delta_mm_s[2], 2 * b.front().delta_mm_s[2]);
    }
}

TEST(BipedFeelOracle, Clearance) {
    for (int i = 0; i < 3; ++i) {
        Course c(kCases[0], false, i);
        for (const int axis : {-32767, -16384, -8192, 0, 8192, 16384, 32767}) {
            BodyIntentV1 cmd;
            cmd.axes[4] = static_cast<std::int16_t>(axis);
            c.step(cmd);
            EXPECT_EQ(c.memory().pose.trim_mm, Nearest(axis * 100, 32767));
        }
    }
    Course socket(kCases[0]);
    socket.wall = true;
    const SweepShape carried{1, 0, {200, 1200, 100}, {200, 1200, 150}, 25};
    socket.modules.input.posture.carried = {&carried, 1};
    BodyIntentV1 peek;
    peek.axes[3] = 32767;
    socket.step(peek);
    EXPECT_TRUE(socket.memory().pose.blocked & kBlockedLean);
    EXPECT_GT(socket.memory().pose.lean_mm(), 0);
    EXPECT_LT(socket.memory().pose.lean_mm(), 41);
    Course c(kCases[0]);
    c.wall = true;
    BodyIntentV1 cmd;
    cmd.axes[3] = 32767;
    for (int t = 1; t <= 4; ++t)
        c.step(cmd);
    auto pose = c.memory().pose;
    EXPECT_TRUE(pose.blocked & kBlockedLean);
    EXPECT_GT(pose.lean_mm(), 62);
    EXPECT_LT(pose.lean_mm(), 125);
    c.modules.input.posture.lean_lock = true;
    c.step();
    EXPECT_EQ(c.memory().pose.lean_quarters, pose.lean_quarters);
    cmd.axes[3] = -32767;
    c.step(cmd);
    EXPECT_EQ(c.memory().pose.lean_quarters, pose.lean_quarters - 250);
    c.wall = false;
    c.modules.input.posture.target = Stance::Crouch;
    c.step();
    c.step();
    EXPECT_EQ(c.memory().pose.phase, 2);
    c.modules.input.posture.target = Stance::Stand;
    c.step();
    EXPECT_EQ(c.memory().pose.phase, 1);
    c.step();
    c.modules.input.posture.target.reset();
    cmd = {};
    cmd.edges.push_back({});
    cmd.edges[0].sequence = 1;
    cmd.edges[0].verb_namespace = verbs::kCore;
    cmd.edges[0].verb = verbs::kStanceStep;
    c.step(cmd);
    EXPECT_EQ(c.memory().pose.phase, 1);
    c.send({});
    const auto before = HashRegistry(c.registry);
    const auto shapes = c.registry.Find(kOwner)->shapes;
    c.hooks.settle = [](const BodyKey& key, const BodyState&) {
        return key != kOther;
    };
    EXPECT_EQ(StepBodies(c.registry, c.owner().tick + 1, c.hooks).status, StepStatus::Refused);
    EXPECT_EQ(before, HashRegistry(c.registry));
    EXPECT_EQ(c.registry.Find(kOwner)->shapes, shapes);
    c.hooks.settle = {};
    EXPECT_EQ(StepBodies(c.registry, c.owner().tick + 1, c.hooks).status, StepStatus::Published);
    EXPECT_EQ(c.memory().pose.phase, 2);
    EXPECT_GT(c.work.casts.accepted, 0u);
    EXPECT_EQ(c.work.casts.peak, c.work.casts.accepted);
    EXPECT_EQ(c.work.casts.rejected, 0u);
    EXPECT_EQ(c.work.casts.attempted, c.work.casts.accepted);
    auto next = c.owner();
    auto old_shapes = shapes;
    auto memory = c.memory();
    WorkBudget budget;
    budget.casts.accepted = kSweepCastBudget;
    EXPECT_EQ(AdvancePosture(c.rig, {5, 9}, {}, {}, memory.pose, next, old_shapes, {}, budget),
              SweepFault::CastBudget);
    EXPECT_EQ(budget.casts.rejected, 1u);
}
} // namespace
