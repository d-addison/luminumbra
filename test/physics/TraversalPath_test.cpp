#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/TraversalAction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>

namespace {
using namespace luminumbra::body;
constexpr std::uint64_t kSeed = 17;
constexpr std::uint16_t kModule = 51;
static_assert(kTickDivisor == 30 && kFeatureApiMajor == 1 && kFeatureApiMinor == 0 &&
              kIntentWireVersion == 1 && kStateWireVersion == 1 && kSliceRecordVersion == 1);

BodyEdge Request(Traversal action, std::uint32_t sequence = 1) {
    BodyEdge edge;
    edge.sequence = sequence;
    if (action == Traversal::Jump || action == Traversal::None) {
        edge.verb_namespace = verbs::kCore;
        edge.verb = action == Traversal::Jump ? verbs::kJump : verbs::kTraverse;
    } else {
        edge.verb_namespace = verbs::kModule;
        edge.module = kModule;
        edge.verb = static_cast<std::uint8_t>(action);
        if (action == Traversal::Cancel)
            edge.addressed = 1;
    }
    return edge;
}

RigGeometry Proxy() {
    RigGeometry rig;
    rig.capabilities = kCapBipedGait;
    rig.envelope = {1800000, 150000, 350000};
    rig.roles.emplace_back().id = "root";
    RigShape capsule;
    capsule.local.position.y = 900000;
    capsule.dimensions = {150000, 750000, 0};
    rig.stances.push_back({"stand", {capsule}});
    rig.actionPaths = {2, 3};
    return rig;
}

std::shared_ptr<const BodyProfile> Compile(const RigGeometry& rig) {
    const auto pin = Sha256Hex("biped:1800/150/350;root:2,3");
    const std::string source =
        R"({"schema":"luminumbra.body_profile.v1","id":"balanced","revision":1,
        "rig":{"plan":"biped","authority":")" +
        pin + R"("},
        "physical":{"mass_g":80000,"media":["ground"],"materials":[1]},
        "features":[{"id":"traversal","module":51,"api":{"major":1,"minor":0},
        "state":{"schema":1,"bytes":114},"phase":"action","queries":64,"cost":300,
        "writes":["root","action","cost"],"verbs":["core.jump","core.traverse","core.cancel","module"]}]})";
    ProfileInputs inputs;
    inputs.profile = source;
    inputs.rig = &rig;
    inputs.rig_authority = pin;
    ProfileError error;
    std::shared_ptr<const BodyProfile> result;
    if (!CompileBodyProfile(inputs, result, error))
        throw std::runtime_error(error.message);
    return result;
}

SweepCandidate Solid(std::uint32_t id, Vec3i center, Vec3i half) {
    SweepCandidate c;
    c.kind = c.target.kind = CandidateKind::Box;
    c.priority = Obstruction::Solid;
    c.target.geometry = detail::SolidId({id, 1, 0}, 0);
    c.origin_mm = {center.x, center.y, center.z};
    c.half_mm = half;
    return c;
}

// Commands, candidates and registry order are permuted independently of
// simulation. Only committed publications enter the external debit ledger.
struct Course {
    RigGeometry rig = Proxy();
    std::shared_ptr<const BodyProfile> profile = Compile(rig);
    std::shared_ptr<TraversalAction> action = std::make_shared<TraversalAction>(kModule);
    FeatureRegistry graph;
    BodyRegistry registry;
    StepHooks hooks;
    BodyKey key;
    bool reversed;
    int height;
    int direction;
    int distance = 400;
    int drift = 0;
    bool obstacle = true, ground = true, roof = false, wall = false;
    TraversalTag tag = TraversalTag::Ledge;
    std::uint32_t generation = 1;
    int debit = 0;
    std::vector<std::uint8_t> commands;
    std::uint64_t geometry = kSeed;
    std::uint64_t publications = kSeed;

    explicit Course(int rise,
                    BodyKind kind = BodyKind::Avatar,
                    bool reverse = false,
                    bool supported = true,
                    int initial_y = 0,
                    int forward = -1)
        : key{kind, kSeed, 1}
        , reversed(reverse)
        , height(rise)
        , direction(forward) {
        GraphError error;
        BodyState initial;
        if (!graph.Bind(action, error) || !graph.Compile(profile, rig, {}, error) ||
            !graph.Initialize({0, kSeed}, initial.modules, error))
            throw std::runtime_error(error.message);
        initial.key = key;
        initial.yaw = direction > 0 ? 0 : kYawUnitsPerTurn / 2;
        initial.stamina = 10000;
        initial.position_mm[1] = initial_y;
        if (supported)
            initial.support.kind = SupportKind::Rigid;
        SweepShapeSet shapes;
        if (CompileShapeSet(rig, 0, shapes) != SweepFault::None)
            throw std::runtime_error("fixture shape");
        BodyEntry owner(initial, shapes);
        owner.ledger = IntentLedger(initial, profile->verbs);
        owner.legality = [this](const auto& q) {
            return action->Legal(q);
        };
        BodyState other;
        other.key = {BodyKind::Other, 7, 1};
        other.position_mm[0] = 4000;
        BodyEntry peer(other, shapes);
        if (reversed)
            registry.Add(peer);
        registry.Add(owner);
        if (!reversed)
            registry.Add(peer);
        hooks.decide_modules = [this](const DecideInput& in, BodyState& s, Decision& d) {
            if (in.key == key)
                return action->Decide(in, s, d, graph);
            d = DefaultDecision(in);
            return SweepFault::None;
        };
        hooks.candidates =
            [this](const auto& id, const BodyState&, CandidateSet& set, WorkBudget& b) {
                return id == key ? action->Gather(set, b) : SweepFault::None;
            };
        hooks.posture = [this](const DecideInput& in,
                               BodyState& s,
                               SweepShapeSet&,
                               const CandidateSet&,
                               WorkBudget& b) {
            return in.key == key ? action->Finish(in, s, b) : SweepFault::None;
        };
    }

    BodyEntry& actor() {
        return *registry.Find(key);
    }
    const BodyState& state() {
        return actor().ledger.state();
    }

    void Restore() {
        std::vector<std::uint8_t> bytes;
        BodyState restored;
        GraphError error;
        if (!EncodeState(state(), bytes).ok() || !DecodeState(bytes, restored).ok() ||
            !graph.Encode(restored.modules, bytes, error) ||
            !graph.Restore(bytes, restored.modules, error) || restored != state())
            throw std::runtime_error("continuation " + error.message);
        actor().ledger = IntentLedger(restored, profile->verbs);
    }

    void Tick(std::vector<BodyEdge> edges = {}, std::int16_t vertical = 0, bool retry = false) {
        const auto tick = actor().ledger.next_tick();
        SCOPED_TRACE(testing::Message() << "tick " << tick << " owner " << key.id);
        BodyIntentV1 command;
        command.key = key;
        command.tick = tick;
        command.command_sequence = static_cast<std::uint32_t>(tick);
        command.edges = std::move(edges);
        command.axes[static_cast<std::size_t>(BodyAxis::Vertical)] = vertical;
        std::vector<std::uint8_t> bytes;
        ASSERT_TRUE(EncodeIntent(command, bytes).ok());
        commands.insert(commands.end(), bytes.begin(), bytes.end());
        BodyIntentV1 decoded;
        ASSERT_TRUE(DecodeIntent(bytes, decoded).ok());
        ASSERT_EQ(actor().ledger.Admit(decoded).status, AdmitStatus::Accepted);

        std::vector<SweepCandidate> solids;
        if (ground)
            solids.push_back(Solid(1, {0, -100, 0}, {5000, 100, 5000}));
        std::vector<TraversalDescriptor> descriptors;
        const auto x = static_cast<std::int64_t>(tick - 1) * drift;
        if (obstacle) {
            const int depth = height <= 1000 && tag != TraversalTag::Ladder ? 100 : 300;
            auto c =
                Solid(2, {x, height - 1000, direction * (distance + depth)}, {500, 1000, depth});
            c.target.geometry.generation = generation;
            c.delta_mm[0] = drift;
            solids.push_back(c);
            descriptors.push_back(
                {detail::SolidId({2, generation, 0}, tag == TraversalTag::Ladder ? 4 : 2), tag});
        }
        if (roof)
            solids.push_back(Solid(3, {0, height + 900, direction * 650}, {300, 150, 100}));
        if (wall)
            solids.push_back(Solid(4, {0, height + 900, direction * 290}, {300, 150, 5}));
        for (const auto& c : solids) {
            detail::fold(geometry, TargetDigest(c.target));
            for (const auto value : c.origin_mm)
                detail::fold(geometry, static_cast<std::uint64_t>(value));
            for (const auto value : {c.half_mm.x, c.half_mm.y, c.half_mm.z})
                detail::fold(geometry, static_cast<std::uint64_t>(value));
            detail::fold(geometry, static_cast<std::uint64_t>(drift));
        }
        detail::fold(geometry, static_cast<std::uint8_t>(tag));
        if (reversed)
            std::reverse(solids.begin(), solids.end());
        WorkBudget budget;
        CandidateSet set;
        for (const auto& solid : solids)
            ASSERT_EQ(AddCandidate(set, solid, budget), SweepFault::None);
        FinalizeCandidates(set);
        const TraversalView view{*profile, set, descriptors, {.reach_mm = 650}};
        if (retry) {
            const auto before = HashRegistry(registry);
            const auto history = actor().ledger.history();
            hooks.settle = [](const auto&, const auto&) {
                return false;
            };
            ASSERT_EQ(action->Begin(view, actor()), SweepFault::None);
            EXPECT_EQ(StepBodies(registry, tick, hooks).reason, RefusalReason::Settle);
            EXPECT_EQ(HashRegistry(registry), before);
            EXPECT_EQ(actor().ledger.history(), history);
            hooks.settle = {};
        }
        ASSERT_EQ(action->Begin(view, actor()), SweepFault::None);
        const auto step = StepBodies(registry, tick, hooks);
        ASSERT_EQ(step.status, StepStatus::Published) << SweepFaultName(step.fault);
        ASSERT_EQ(step.published.size(), 2U);
        ASSERT_EQ(step.visits.size(), 18U);
        EXPECT_EQ(step.visits[6].stage, StepStage::Sweep);
        EXPECT_EQ(step.visits[16].stage, StepStage::Publish);
        EXPECT_EQ(step.published.front().key, key);
        debit += step.published.front().stamina_cost;
        EXPECT_EQ(state().stamina, 10000 - debit);
        EXPECT_LE(action->work().casts.accepted, 64U);
        EXPECT_LE(action->work().probes.accepted, 16U);
        detail::fold(publications, HashPublications(step.published));
    }
};

TEST(TraversalClearanceTrace, FixtureContract) {
    Course course(800);
    auto rig = Proxy();
    const auto& feature = course.profile->features.front();
    auto limited = feature;
    limited.queries = 22;
    EXPECT_EQ(course.action->validate(limited, rig), FeatureStatus::Refused);
    limited.queries = 23;
    EXPECT_EQ(course.action->validate(limited, rig), FeatureStatus::Ok);
    rig.actionPaths.pop_back();
    EXPECT_EQ(course.action->validate(feature, rig), FeatureStatus::Refused);
    auto bytes = course.state().modules.front().bytes;
    ASSERT_EQ(bytes.size(), 114U);
    std::vector<std::uint8_t> output(bytes.size());
    StateBuffer scratch{output.data(), kTraversalBytes, 0};
    std::uint16_t consumed = 0;
    const StateView input{bytes.data(), kTraversalBytes};
    bytes[1] = 3; // grace overflow
    EXPECT_EQ(course.action->restore(input, scratch, consumed), FeatureStatus::Fault);
    bytes[1] = 0;
    bytes[2] = 1; // an idle state cannot carry a stale target
    EXPECT_EQ(course.action->restore(input, scratch, consumed), FeatureStatus::Fault);
    EXPECT_EQ(consumed, 0);
}

struct Pin {
    int height;
    std::uint64_t geometry, human, npc;
};

void CheckMotion(BodyKind owner, const Pin& pin) {
    const int mm = pin.height;
    const bool vault = mm <= 1000;
    const auto verb = vault ? Traversal::Vault : Traversal::Mantle;
    const int duration = vault ? 12 : 21;
    Course first(mm, owner);
    Course replay(mm, owner, true);
    EXPECT_EQ(first.profile->rig_authority,
              "46905685543f20b213df15b73aa53fdb1e720c76e542c4f1211655ca694cc006");
    EXPECT_EQ(first.profile->authority_sha256,
              "45abd8259b5c07834974ad30b1f9022733fd3e780db940a0f9213697e47aa47f");
    for (int elapsed = 0; elapsed < duration; ++elapsed) {
        SCOPED_TRACE(elapsed);
        std::vector<BodyEdge> input;
        if (elapsed == 0)
            input.push_back(Request(verb));
        first.Tick(input, 0, elapsed == 0);
        replay.Tick(input);
        EXPECT_EQ(first.state(), replay.state());
        EXPECT_EQ(first.action->event(), replay.action->event());
        EXPECT_EQ(first.publications, replay.publications);
        EXPECT_EQ(first.debit, vault ? 800 : 0);
        const int phase = elapsed + 1;
        // Independent distances in mm for the two course lengths. Height
        // falls quadratically away from the apex on either side.
        constexpr auto vault_mm =
            std::to_array<int>({3, 12, 41, 113, 262, 472, 647, 732, 760, 767, 769, 770});
        constexpr auto mantle_mm =
            std::to_array<int>({1,   6,   15,  30,  51,  79,  114, 157, 205, 258, 312,
                                365, 413, 456, 491, 519, 540, 555, 564, 569, 570});
        const auto index = static_cast<std::size_t>(elapsed);
        EXPECT_EQ(first.state().position_mm[2], -(vault ? vault_mm[index] : mantle_mm[index]));
        const int peak = vault ? 7 : 13;
        const int span = phase <= peak ? peak : duration - peak;
        const int height = mm + 120;
        const int drop = phase <= peak ? height : height - (vault ? 8 : mm + 8);
        const int away = phase - peak;
        EXPECT_EQ(first.state().position_mm[1],
                  height - (drop * away * away + span * span / 2) / (span * span));
        if (phase < duration) {
            EXPECT_EQ(first.state().action_phase, phase);
            EXPECT_EQ(first.state().support.kind, SupportKind::None);
            EXPECT_EQ(first.action->admission().target.id, 2ULL << 32);
            replay.Restore();
        }
    }
    EXPECT_EQ(first.action->event(), TraversalEvent::Landed);
    EXPECT_EQ(first.state().action_id, 0U);
    EXPECT_EQ(first.state().support.kind, SupportKind::Rigid);
    EXPECT_EQ(first.state().support.support_id, first.action->admission().support);
    EXPECT_EQ(first.geometry, replay.geometry);
    EXPECT_EQ(first.geometry, pin.geometry);
    EXPECT_EQ(HashBytes(first.commands), owner == BodyKind::Avatar ? pin.human : pin.npc);
    EXPECT_EQ(HashBytes(first.commands), HashBytes(replay.commands));
    EXPECT_NE(first.publications, kSeed);
}

void CheckInterrupts(BodyKind owner, int mm) {
    const auto verb = mm <= 1000 ? Traversal::Vault : Traversal::Mantle;
    const int commit = mm <= 1000 ? 3 : 5;
    Course pending(mm, owner);
    auto stop = Request(Traversal::Cancel, 2);
    stop.verb_namespace = verbs::kCore;
    stop.verb = verbs::kCancel;
    stop.module = 0;
    pending.Tick({Request(verb), stop});
    EXPECT_EQ(pending.state().action_id, 0U);
    EXPECT_EQ(pending.debit, 0);
    EXPECT_TRUE(pending.state().ledger.queue.empty());
    for (const int when : {commit - 1, commit}) {
        Course cancel(mm, owner);
        cancel.Tick({Request(verb)});
        for (int i = 1; i < when; ++i)
            cancel.Tick();
        cancel.Tick({Request(Traversal::Cancel, 2)});
        EXPECT_EQ(cancel.state().action_id, when < commit ? 0U : 1U);
        EXPECT_EQ(cancel.actor().ledger.history().back().status,
                  when < commit ? EdgeStatus::Started : EdgeStatus::Refused);
        EXPECT_EQ(cancel.action->event(),
                  when < commit ? TraversalEvent::Cancelled : TraversalEvent::Following);
    }

    Course lost(mm, owner);
    lost.Tick({Request(verb)});
    for (int i = 1; i < commit; ++i)
        lost.Tick();
    ++lost.generation;
    lost.Tick();
    EXPECT_EQ(lost.action->event(), TraversalEvent::Falling);
    EXPECT_EQ(lost.state().action_id, 0U);
    EXPECT_EQ(lost.state().velocity_mm_s[1], -327);
    EXPECT_EQ(lost.state().support.kind, SupportKind::None);
}

void CheckLadder(BodyKind owner) {
    Course ladder(400, owner);
    ladder.tag = TraversalTag::Ladder;
    ladder.Tick({Request(Traversal::Ladder)});
    EXPECT_EQ(ladder.state().position_mm[2], -77);
    ladder.Tick();
    EXPECT_EQ(ladder.state().position_mm[2], -154);
    ladder.Tick();
    EXPECT_EQ(ladder.state().position_mm[2], -230);
    for (int i = 0; i < 3; ++i)
        ladder.Tick({}, kAxisMax);
    EXPECT_EQ(ladder.state().position_mm[1], 200);
    for (int i = 0; i < 3; ++i)
        ladder.Tick({}, -kAxisMax);
    EXPECT_EQ(ladder.state().position_mm[1], 8);
    EXPECT_EQ(ladder.action->event(), TraversalEvent::Landed);
    ladder.Tick({Request(Traversal::Ladder, 2)});
    ladder.Tick();
    ladder.Tick();
    for (int i = 0; i < 6; ++i)
        ladder.Tick({}, kAxisMax);
    EXPECT_EQ(ladder.state().position_mm[1], 408);
    ladder.Tick({}, kAxisMax);
    EXPECT_EQ(ladder.state().position_mm[1], 418);
    ladder.roof = true;
    ladder.Tick({}, kAxisMax);
    EXPECT_EQ(ladder.action->event(), TraversalEvent::ExitBlocked);
    EXPECT_EQ(ladder.state().position_mm[2], -230);
    EXPECT_EQ(ladder.state().action_id, 2U);
    ladder.roof = false;
    for (int i = 0; i < 7; ++i)
        ladder.Tick({}, kAxisMax);
    EXPECT_EQ(ladder.action->event(), TraversalEvent::Landed);
    EXPECT_EQ(ladder.state().position_mm[2], -570);
}

TEST(TraversalClearanceTrace, ExitSteps) {
    for (const auto verb : {Traversal::Ladder, Traversal::Climb}) {
        SCOPED_TRACE(static_cast<int>(verb));
        const bool ladder = verb == Traversal::Ladder;
        Course course(ladder ? 400 : 1200);
        if (ladder)
            course.tag = TraversalTag::Ladder;
        course.Tick({Request(verb)}, kAxisMax);
        const int rise_ticks = ladder ? 10 : 25;
        for (int tick = 1; tick < rise_ticks; ++tick)
            course.Tick({}, kAxisMax);
        ASSERT_EQ(course.state().position_mm[2], ladder ? -230 : 0);
        const int crossing_ticks = ladder ? 7 : 12;
        for (int i = 1; i <= crossing_ticks; ++i) {
            SCOPED_TRACE(i);
            const auto before = course.state().position_mm;
            course.Restore();
            course.Tick({}, kAxisMax, i == 2);
            const auto& after = course.state().position_mm;
            const Vec3i step{after[0] - before[0], after[1] - before[1], after[2] - before[2]};
            EXPECT_LT(step.z, 0);
            EXPECT_LE(Dot(step, step), 50 * 50);
            EXPECT_EQ(course.action->event(),
                      i == crossing_ticks ? TraversalEvent::Landed : TraversalEvent::Following);
            if (!course.state().action_id)
                break;
        }
        EXPECT_EQ(course.state().position_mm[2], -570);
        EXPECT_EQ(course.state().position_mm[1], course.height + 8);
        EXPECT_EQ(course.state().support.support_id, course.action->admission().support);
        EXPECT_EQ(course.state().action_id, 0U);
    }
}

TEST(TraversalClearanceTrace, MidExit) {
    Course ladder(400);
    ladder.tag = TraversalTag::Ladder;
    ladder.Tick({Request(Traversal::Ladder)}, kAxisMax);
    for (int i = 1; i < 13; ++i)
        ladder.Tick({}, kAxisMax);
    ASSERT_EQ(ladder.state().position_mm[2], -376);
    ladder.roof = true;
    ladder.Tick({}, kAxisMax);
    EXPECT_EQ(ladder.action->event(), TraversalEvent::ExitBlocked);
    EXPECT_EQ(ladder.state().position_mm[2], -376);
    ladder.roof = false;
    ladder.Tick();
    EXPECT_EQ(ladder.state().position_mm[2], -376);
    for (int tick = 0; tick < 3; ++tick) {
        const auto before = ladder.state().position_mm[2];
        ladder.Tick({}, -kAxisMax);
        EXPECT_LE(ladder.state().position_mm[2] - before, 50);
        EXPECT_EQ(ladder.state().position_mm[1], 418);
    }
    EXPECT_EQ(ladder.state().position_mm[2], -230);
    ladder.Tick({}, -kAxisMax);
    EXPECT_LT(ladder.state().position_mm[1], 418);
}

TEST(TraversalClearanceTrace, Arc) {
    for (const auto verb : {Traversal::Vault, Traversal::Mantle}) {
        const bool vault = verb == Traversal::Vault;
        const int height = vault ? 800 : 1200;
        const int apex = vault ? 7 : 13;
        const int ticks = vault ? 12 : 21;
        Course back(height);
        Course front(height, BodyKind::Avatar, true, true, 0, 1);
        for (int i = 1; i <= ticks; ++i) {
            SCOPED_TRACE(i);
            const auto prior = back.state().position_mm;
            std::vector<BodyEdge> input;
            if (i == 1)
                input.push_back(Request(verb));
            back.Tick(input);
            front.Tick(input);
            const auto& feet = back.state().position_mm;
            EXPECT_EQ(front.state().position_mm[2], -feet[2]);
            EXPECT_EQ(front.state().position_mm[1], feet[1]);
            EXPECT_LT(feet[2], prior[2]);
            if (i <= apex) {
                EXPECT_GT(feet[1], prior[1]);
            } else {
                EXPECT_LT(feet[1], prior[1]);
            }
            if (i == apex) {
                EXPECT_EQ(feet[1], height + 120);
            }
        }
        EXPECT_EQ(front.action->event(), TraversalEvent::Landed);
        EXPECT_EQ(back.action->event(), TraversalEvent::Landed);
    }
}

TEST(TraversalClearanceTrace, Path) {
    // Independent little-endian encodings of the proxy, boxes and V1 input.
    constexpr auto pins = std::to_array<Pin>({
        {360, 0x792ffe3985d0ab91ULL, 0x00b90595afbc69c6ULL, 0xf7790c833ed97cdcULL},
        {1000, 0x3a467e6c0a421399ULL, 0x00b90595afbc69c6ULL, 0xf7790c833ed97cdcULL},
        {1001, 0x9a5f3c3903beb84fULL, 0x56439dc57c875a09ULL, 0x9ab964a737d18028ULL},
        {1800, 0x6d3246f520b59c07ULL, 0x56439dc57c875a09ULL, 0x9ab964a737d18028ULL},
    });
    for (const auto owner : {BodyKind::Avatar, BodyKind::Creature}) {
        for (const auto& pin : pins) {
            const int mm = pin.height;
            SCOPED_TRACE(testing::Message()
                         << "owner " << static_cast<int>(owner) << " rise " << mm);

            CheckMotion(owner, pin);
            CheckInterrupts(owner, mm);
        }
        CheckLadder(owner);
    }
}

TEST(TraversalClearanceTrace, JumpWindow) {
    for (int delay : {0, 1, 2, 3}) {
        Course course(0);
        course.obstacle = course.ground = false;
        for (int i = 0; i < delay; ++i)
            course.Tick();
        course.Tick({Request(Traversal::Jump)}, 0, true);
        if (delay == 3) {
            EXPECT_LT(course.state().velocity_mm_s[1], 0);
            EXPECT_EQ(course.debit, 0);
            EXPECT_EQ(course.state().ledger.queue.size(), 1U);
            continue;
        }
        EXPECT_EQ(course.state().velocity_mm_s[1], 5000);
        EXPECT_EQ(course.state().support.kind, SupportKind::None);
        EXPECT_EQ(course.debit, 300);
        course.Tick({Request(Traversal::Jump, 2)});
        EXPECT_EQ(course.state().velocity_mm_s[1], 4673);
        EXPECT_EQ(course.debit, 300);
    }

    // From rest the unsupported trace drops 10, 32, 65, 109, 163, 228 mm.
    // Landing on tick five opens the last legal decision on six.
    for (int y : {150, 200}) {
        Course course(0, BodyKind::Creature, false, false, y);
        course.obstacle = false;
        course.Tick({Request(Traversal::Jump)});
        ASSERT_EQ(course.state().ledger.queue.size(), 1U);
        EXPECT_EQ(course.state().ledger.queue.front().deadline(), 6U);
        for (int tick = 2; tick <= 5; ++tick) {
            course.Tick();
            EXPECT_EQ(course.debit, 0);
        }
        course.Tick();
        if (y == 150) {
            EXPECT_EQ(course.state().velocity_mm_s[1], 5000);
            EXPECT_EQ(course.debit, 300);
            EXPECT_EQ(course.actor().ledger.history().back().status, EdgeStatus::Started);
        }
        course.Tick();
        EXPECT_TRUE(course.state().ledger.queue.empty());
        EXPECT_EQ(course.debit, y == 150 ? 300 : 0);
        EXPECT_EQ(course.actor().ledger.history().back().status,
                  y == 150 ? EdgeStatus::Started : EdgeStatus::Expired);
    }
}

TEST(TraversalClearanceTrace, MovingAndBlocked) {
    for (auto verb : {Traversal::Vault, Traversal::Mantle}) {
        const bool vault = verb == Traversal::Vault;
        Course moving(vault ? 700 : 1400, BodyKind::Creature);
        moving.drift = 1;
        const int n = vault ? 12 : 21;
        moving.Tick({Request(verb)});
        for (int i = 1; i < n; ++i) {
            moving.Restore();
            moving.Tick();
        }
        EXPECT_EQ(moving.action->event(), TraversalEvent::Landed);
        EXPECT_EQ(moving.action->admission().landing.x, n);
        EXPECT_LE(std::abs(moving.state().position_mm[0] - n), 2);
        EXPECT_EQ(moving.debit, vault ? 800 : 0);
    }

    Course gone(800);
    gone.Tick({Request(Traversal::Vault)});
    gone.Tick();
    gone.Tick();
    gone.ground = false;
    gone.Tick();
    EXPECT_EQ(gone.action->event(), TraversalEvent::Falling);
    EXPECT_EQ(gone.action->admission().reason, RouteReason::Support);
    EXPECT_EQ(gone.state().velocity_mm_s[1], -327);

    Course interrupted(800);
    interrupted.Tick({Request(Traversal::None)});
    interrupted.obstacle = false;
    interrupted.Tick();
    EXPECT_EQ(interrupted.action->event(), TraversalEvent::Cancelled);
    EXPECT_EQ(interrupted.state().action_id, 0U);
}

TEST(TraversalClearanceTrace, BlockedVault) {
    // A 10 mm barrier occupies the corridor only on tick five.
    Course blocked(800);
    blocked.Tick({Request(Traversal::Vault)});
    for (int i = 1; i < 4; ++i)
        blocked.Tick();
    blocked.wall = true;
    blocked.Tick({}, 0, true);
    const auto stopped = blocked.state().position_mm[2];
    EXPECT_EQ(stopped, -127);
    EXPECT_EQ(blocked.action->event(), TraversalEvent::Falling);
    EXPECT_EQ(blocked.state().action_id, 0U);
    EXPECT_EQ(blocked.state().velocity_mm_s, (std::array<std::int32_t, 3>{}));
    blocked.wall = false;
    blocked.Restore();
    for (int i = 6; i <= 12; ++i) {
        blocked.Tick();
        EXPECT_EQ(blocked.state().position_mm[2], stopped);
        EXPECT_EQ(blocked.state().velocity_mm_s[1], -327 * (i - 5));
    }
    EXPECT_EQ(blocked.state().support.kind, SupportKind::None);
    EXPECT_EQ(blocked.debit, 800);
}

TEST(TraversalClearanceTrace, OneDebit) {
    Course course(800);
    auto vault = Request(Traversal::Vault);
    vault.target = BodyKey{BodyKind::Other, 2ULL << 32, 1};
    course.Tick({vault, Request(Traversal::Jump, 2)}, 0, true);
    EXPECT_EQ(course.action->admission().action, Traversal::Vault);
    EXPECT_EQ(course.state().action_id, 1U);
    EXPECT_EQ(course.debit, 800);
    for (int elapsed = 1; elapsed < 12; ++elapsed)
        course.Tick();
    EXPECT_EQ(course.action->event(), TraversalEvent::Landed);
    EXPECT_TRUE(course.state().ledger.queue.empty());
    EXPECT_EQ(course.debit, 800);
}

TEST(TraversalClearanceTrace, Handholds) {
    for (const auto distance : {399, 400, 401}) {
        Course rail(900);
        rail.tag = TraversalTag::Ladder;
        rail.distance = distance;
        rail.Tick({Request(Traversal::Ladder)});
        EXPECT_EQ(rail.state().action_id, distance <= 400 ? 1U : 0U);
        EXPECT_EQ(rail.action->admission().reason,
                  distance <= 400 ? RouteReason::None : RouteReason::Reach);
    }
    for (const auto verb : {Traversal::Climb, Traversal::Ladder}) {
        const bool ladder = verb == Traversal::Ladder;
        Course tap(1200, BodyKind::Creature, false, false, 200);
        if (ladder)
            tap.tag = TraversalTag::Ladder;
        auto up = Request(verb, 2);
        up.direction = EdgeDirection::Up;
        tap.Tick({Request(verb), up}, kAxisMax);
        EXPECT_EQ(tap.state().action_id, 0U);
        EXPECT_EQ(tap.action->event(), TraversalEvent::Falling);
        EXPECT_EQ(tap.state().velocity_mm_s[1], -327);
        for (const int when : {1, 2, 3, 4, 8}) {
            Course climb(1200, BodyKind::Creature, false, false, 200);
            if (ladder)
                climb.tag = TraversalTag::Ladder;
            climb.Tick({Request(verb)}, kAxisMax);
            for (int tick = 1; tick < when; ++tick)
                climb.Tick({}, kAxisMax);
            EXPECT_EQ(climb.state().position_mm[1],
                      200 + (ladder ? 200 * std::max(0, when - 3) / 3 : 50 * when));
            auto release = Request(verb, 2);
            release.direction = EdgeDirection::Up;
            climb.Tick({release}, kAxisMax);
            EXPECT_EQ(climb.action->event(), TraversalEvent::Falling);
            EXPECT_EQ(climb.state().velocity_mm_s[1], -327);
            EXPECT_EQ(climb.state().action_id, 0U);
        }
        Course lost(1200);
        if (ladder)
            lost.tag = TraversalTag::Ladder;
        lost.Tick({Request(verb)}, kAxisMax);
        lost.obstacle = false;
        lost.Tick({}, kAxisMax);
        EXPECT_EQ(lost.action->event(), TraversalEvent::Falling);
    }
    Course reach(1200);
    reach.Tick({Request(Traversal::Climb)}, kAxisMax);
    reach.distance = 651;
    reach.Tick({}, kAxisMax);
    EXPECT_EQ(reach.action->admission().reason, RouteReason::Reach);
    EXPECT_EQ(reach.action->event(), TraversalEvent::Falling);
}
} // namespace
