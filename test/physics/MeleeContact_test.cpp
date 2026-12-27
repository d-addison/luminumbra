#include "animation/RigCompanion.h"
#include "body/BodyCodec.h"
#include "core/EngineVersion.h"
#include "game/BodyEffects.h"
#include "luminumbra_client/player/BodyFeedback.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>

namespace {
using namespace luminumbra::body;
using namespace luminumbra::game;
using Luminumbra::Client::BodyFeedback;
using Luminumbra::Client::ImpactFeedback;
constexpr BodyKey kA{BodyKind::Avatar, 17, 1};
constexpr BodyKey kB{BodyKind::Creature, 17, 1};

SweepCandidate Box(Vec3i at, Vec3i half) {
    SweepCandidate c;
    c.kind = c.target.kind = CandidateKind::Box;
    c.priority = Obstruction::Solid;
    c.target.geometry = detail::SolidId({1, 1, 0}, 0);
    c.origin_mm = {at.x, at.y, at.z};
    c.half_mm = half;
    return c;
}

RoleVolume Target(int z) {
    RoleVolume v;
    v.layer = ContactLayer::Hurt;
    v.region = 2;
    auto& c = v.shape;
    c.kind = c.target.kind = CandidateKind::BodyShape;
    c.priority = Obstruction::Body;
    c.target.body = kB;
    c.target.role = 7;
    c.origin_mm[2] = z;
    c.radius = 10;
    return v;
}

ReleasePath Straight() {
    ReleasePath path;
    path.owner = kA;
    path.item = {1, {{{3, 0, {}, {}, 10}}}};
    path.labels[0] = ItemRegion::Tip;
    for (int i = 0; i <= 4; ++i)
        path.knots[static_cast<std::size_t>(i)].position_mm[2] = i * 200;
    return path;
}

std::vector<RoleContact> Cast(const ReleasePath& path, std::vector<RoleVolume> scene) {
    std::vector<RoleContact> contacts;
    for (int pass = 0; pass < 2; ++pass) {
        WorkBudget work;
        HeldWork held;
        std::vector<RoleContact> hits;
        EXPECT_EQ(SweepRoles(path, scene, held, work, hits), SweepFault::None);
        EXPECT_EQ(held.casts.accepted, work.casts.accepted);
        EXPECT_EQ(held.casts.peak, held.casts.accepted);
        if (pass) {
            EXPECT_EQ(hits, contacts);
        }
        contacts = hits;
        std::reverse(scene.begin(), scene.end());
    }
    return contacts;
}

void Budgets() {
    const auto path = Straight();
    for (const bool excess : {false, true}) {
        for (const bool pairs : {false, true}) {
            WorkBudget work;
            HeldWork held;
            const std::array<RoleVolume, 1> scene{Target(2000)};
            // Four casts plus the initial overlap pass.
            if (pairs)
                ASSERT_TRUE(WorkBudget::take(held.pairs, 128, excess ? 124 : 123));
            else
                ASSERT_TRUE(WorkBudget::take(held.casts, 16, excess ? 12 : 11));
            std::vector<RoleContact> contacts(1);
            EXPECT_EQ(SweepRoles(path, scene, held, work, contacts),
                      !excess ? SweepFault::None
                      : pairs ? SweepFault::PairBudget
                              : SweepFault::CastBudget);
            const auto& counter = pairs ? held.pairs : held.casts;
            EXPECT_EQ(counter.accepted, pairs ? 128u : 16u);
            EXPECT_EQ(counter.rejected, excess ? 1u : 0u);
            EXPECT_EQ(counter.attempted, counter.accepted + counter.rejected);
            EXPECT_EQ(counter.peak, counter.accepted);
            EXPECT_TRUE(contacts.empty());
        }
    }
    auto bad = path;
    bad.knots[1].yaw = 30 * 256 + 1;
    HeldWork held;
    WorkBudget budget;
    std::vector<RoleContact> out;
    EXPECT_EQ(SweepRoles(bad, {}, held, budget, out), SweepFault::OutOfRange);
    bad = path;
    bad.item.count = 5;
    EXPECT_EQ(SweepRoles(bad, {}, held, budget, out), SweepFault::ShapeBudget);
}

void Steering();

TEST(MeleePhaseAndContactOracle, Swept) {
    Steering();
    const auto path = Straight();
    // Centres are halfway through each quarter. Every endpoint is clear.
    for (const int z : {100, 300, 500, 700}) {
        SCOPED_TRACE(z);
        auto moving = Target(z);
        moving.shape.origin_mm[0] = -z;
        moving.shape.delta_mm[0] = 800;
        const auto crossing = Cast(path, {moving});
        EXPECT_EQ(crossing.size(), 1u) << "moving target crossing";
        if (!crossing.empty()) {
            EXPECT_EQ(crossing.front().hit.toi / 16384, z / 200);
            EXPECT_EQ(crossing.front().hit.target.role, 7);
            EXPECT_EQ(crossing.front().item, ItemRegion::Tip);
            EXPECT_GT(crossing.front().closing_mm_s, 32000);
        }
        const RoleVolume wall{Box({0, 0, z}, {100, 100, 5})};
        const auto stopped = Cast(path, {Target(z + 60), wall});
        EXPECT_EQ(stopped.size(), 1u) << "hurt behind 10 mm blocker";
        if (!stopped.empty()) {
            EXPECT_EQ(stopped.front().layer, ContactLayer::World);
            EXPECT_EQ(stopped.front().hit.toi / 16384, z / 200);
            EXPECT_FALSE(stopped.front().glance);
            EXPECT_EQ(stopped.front().closing_mm_s, 24000);
        }
    }
    auto overlap = Cast(path, {Target(0)});
    ASSERT_FALSE(overlap.empty());
    EXPECT_EQ(overlap.front().hit.toi, 0);
    std::vector<RoleVolume> ties;
    for (auto layer :
         {ContactLayer::World, ContactLayer::Shield, ContactLayer::Guard, ContactLayer::Hurt}) {
        auto v = Target(100);
        v.layer = layer;
        ties.push_back(v);
    }
    while (!ties.empty()) {
        const auto hits = Cast(path, ties);
        EXPECT_EQ(hits.size(), 1u);
        if (!hits.empty()) {
            EXPECT_EQ(hits.front().layer, ties.front().layer);
        }
        ties.erase(ties.begin());
    }
    auto shallow = path;
    for (std::size_t i = 0; i < shallow.knots.size(); ++i)
        shallow.knots[i].position_mm[0] = static_cast<int>(i) * 40;
    auto along = Target(170);
    along.shape.origin_mm[0] = 16;
    const auto glance = Cast(shallow, {{Box({40, 0, 0}, {5, 100, 1000})}, along});
    ASSERT_EQ(glance.size(), 2u);
    EXPECT_TRUE(glance[0].glance);
    EXPECT_TRUE(glance[1].reduced);
    EXPECT_EQ(glance[1].layer, ContactLayer::Hurt);
    // The tangent endpoint rounds to a whole millimetre over a partial quarter.
    EXPECT_NEAR(glance[1].closing_mm_s, 24000, 160);
    // One 5 degree root turn plus 15 degrees of arc. Double turn would
    // end at 10 degrees instead of 5. Grip offset is already in the poses.
    MeleeClock clock;
    clock.state.phase = MeleePhase::Release;
    clock.state.release = 6;
    clock.state.progress = 1;
    GripBinding grip;
    grip.solids = {1, {{{3, 0, {0, 0, 1000}, {0, 0, 1000}, 8}}}};
    ReleasePath turned;
    turned.owner = kA;
    ASSERT_EQ(BuildReleasePath(clock, grip, {{}, 30 * 256}, {{}, 35 * 256}, 90 * 256, turned),
              SweepFault::None);
    EXPECT_EQ(turned.knots.back().yaw, 5 * 256);
    EXPECT_NE(turned.knots.back().yaw, 10 * 256);
    const auto arc = Cast(turned, {Target(1000)});
    ASSERT_FALSE(arc.empty());
    EXPECT_EQ(arc.front().hit.toi / 16384, 2);
    EXPECT_GT(arc.front().closing_mm_s, 9500);
    EXPECT_LT(arc.front().closing_mm_s, 11000);
    Budgets();
}

struct DamageCase {
    ItemRegion item;
    std::uint16_t region;
    int speed;
    bool armor, braced;
    int damage;
    Reaction reaction;
};
constexpr auto kDamage =
    std::to_array<DamageCase>({{ItemRegion::Edge, 0, 10000, false, false, 100, Reaction::Flinch},
                               {ItemRegion::Blunt, 0, 10000, false, false, 70, Reaction::Flinch},
                               {ItemRegion::Tip, 0, 10000, false, false, 125, Reaction::Flinch},
                               {ItemRegion::Edge, 1, 10000, false, false, 150, Reaction::Stagger},
                               {ItemRegion::Edge, 2, 10000, false, false, 75, Reaction::Flinch},
                               {ItemRegion::Edge, 0, 10000, true, false, 50, Reaction::Flinch},
                               {ItemRegion::Tip, 0, 8000, false, true, 140, Reaction::Flinch},
                               {ItemRegion::Tip, 0, 7999, false, true, 100, Reaction::Flinch},
                               {ItemRegion::Edge, 0, 11999, false, false, 120, Reaction::Flinch},
                               {ItemRegion::Edge, 0, 12000, false, false, 120, Reaction::Stagger},
                               {ItemRegion::Edge, 0, 17999, false, false, 180, Reaction::Stagger},
                               {ItemRegion::Edge, 0, 18000, false, false, 180, Reaction::Knockdown},
                               {ItemRegion::Edge, 0, 30000, false, false, 200, Reaction::Knockdown},
                               {ItemRegion::Edge, 0, 0, false, false, 0, Reaction::None}});

void Outcomes() {
    BodyEffects game;
    for (const auto& row : kDamage) {
        SCOPED_TRACE(row.speed);
        RoleContact c;
        c.layer = ContactLayer::Hurt;
        c.item = row.item;
        c.region = row.region;
        c.closing_mm_s = row.speed;
        c.hit.normal[2] = -32767;
        BodyImpact event;
        ASSERT_TRUE(
            game.Evaluate({c, Defense::Open, 1000, 80000, 1000, row.armor, row.braced}, event));
        EXPECT_EQ(event.damage, row.damage);
        EXPECT_EQ(event.reaction, row.reaction);
        EXPECT_EQ(event.leg_injury, row.region == 2);
        EXPECT_EQ(event.duration,
                  row.reaction == Reaction::Knockdown ? 12
                  : row.reaction == Reaction::Stagger ? 8
                  : row.reaction == Reaction::Flinch  ? 3
                                                      : 0);
        if (row.speed >= 20000) {
            EXPECT_EQ(event.impulse_mm_s[2], 250);
            EXPECT_EQ(event.severity, 65535);
        }
    }
    for (const bool shield : {false, true}) {
        RoleContact c;
        c.layer = shield ? ContactLayer::Shield : ContactLayer::Guard;
        c.hit.normal[2] = -32767;
        c.closing_mm_s = 15000;
        BodyImpact block;
        ASSERT_TRUE(game.Evaluate({c, Defense::Block, 1000, 80000, 200}, block));
        EXPECT_EQ(block.guard_cost, shield ? 200 : 400);
        EXPECT_EQ(block.defense, shield ? Defense::Block : Defense::Broken);
        EXPECT_EQ(block.reaction, shield ? Reaction::None : Reaction::Stagger);
        EXPECT_EQ(block.damage, 0);
        EXPECT_EQ(block.recoil_mm_s[2], -480);
    }
    // 80 mm of footwork per quarter minus 20 mm of target motion.
    auto footwork = Straight();
    for (std::size_t i = 0; i < footwork.knots.size(); ++i)
        footwork.knots[i].position_mm[2] = static_cast<int>(i) * 80;
    auto target = Target(140);
    target.shape.delta_mm[2] = 80;
    const auto moving = Cast(footwork, {target});
    ASSERT_FALSE(moving.empty());
    EXPECT_EQ(moving.front().closing_mm_s, 7200);
    BodyImpact hit;
    ASSERT_TRUE(game.Evaluate({moving.front(), Defense::Open, 1000, 80000, 0}, hit));
    EXPECT_EQ(hit.damage, 68);
    // Reversing the same parent path removes all forward speed.
    std::reverse(footwork.knots.begin(), footwork.knots.end());
    const auto receding = Cast(footwork, {Target(330)});
    ASSERT_FALSE(receding.empty());
    EXPECT_EQ(receding.front().closing_mm_s, 0);
    ASSERT_TRUE(game.Evaluate({receding.front(), Defense::Open, 1000, 80000, 0, false, true}, hit));
    EXPECT_EQ(hit.damage, 0);
}

RigGeometry Rig(bool shield = false, std::uint16_t region = 2) {
    RigGeometry rig;
    rig.envelope = {1800000, 150000, 350000};
    rig.capabilities = kCapView | kCapBipedGait | kCapItemUse;
    rig.viewOrigin = {0, 1700000, 0};
    rig.eyeRoles = {1};
    rig.roles.resize(5);
    for (std::size_t i = 0; i < rig.roles.size(); ++i)
        rig.roles[i].id = "joint" + std::to_string(i);
    rig.roles[1].parent = 0;
    rig.roles[1].local.position = rig.viewOrigin;
    rig.roles[2].parent = 0;
    rig.roles[2].local.position.y = 1300000;
    rig.roles[3].parent = 2;
    rig.roles[3].local.position.z = 300000;
    rig.roles[4].parent = 3;
    rig.roles[4].local.position.z = 300000;
    RigChain arm;
    arm.id = "arm";
    arm.roles = {2, 3, 4};
    arm.effector = 4;
    arm.reach = 600000;
    arm.pole.y = -kRigUnit;
    rig.chains.push_back(arm);
    rig.sockets.push_back(
        {"grip", shield ? SocketKind::Shield : SocketKind::Grip, 3, {}, kOccupantItem, 0, 300000});
    for (const int height : {1800, 1200, 600}) {
        RigShape capsule;
        capsule.local.position.y = height * 500;
        capsule.dimensions = {150000, height * 500 - 150000, 0};
        rig.stances.push_back({std::to_string(height), {capsule}});
    }
    RigShape tip;
    tip.kind = ShapeKind::Sphere;
    tip.role = 2;
    tip.local.position.z = 800000;
    tip.dimensions.x = 20000;
    rig.heldShapes.push_back({0, tip});
    RigShape hurt;
    hurt.role = 2;
    hurt.kind = ShapeKind::Box;
    hurt.dimensions = {175000, 200000, 260000};
    hurt.region = region;
    rig.hurtShapes.push_back(hurt);
    return rig;
}

std::shared_ptr<const BodyProfile> Profile(const RigGeometry& rig) {
    const auto pin = Sha256Hex(rig.sockets.front().kind == SocketKind::Shield
                                   ? "biped1800/shield300/tip800r20/box175,200,260/role2"
                               : rig.hurtShapes.front().region == 1
                                   ? "biped1800/grip300/tip800r20/box175,200,260/role2-head"
                                   : "biped1800/grip300/tip800r20/box175,200,260/role2");
    const std::string json = R"({"schema":"luminumbra.body_profile.v1","id":"arena","revision":1,
        "rig":{"plan":"biped","authority":")" +
                             pin + R"("},
        "physical":{"mass_g":80000,"media":["ground"],"materials":[1]},
        "features":[{"id":"hands","module":19,"api":{"major":1,"minor":0},
        "phase":"constraint","state":{"schema":1,"bytes":28},"queries":16,"events":1,
        "sockets":["grip"],"capabilities":["item_use"],"writes":["constraint"],
        "verbs":["handling.grab","handling.throw","module"]},
        {"id":"motion.balanced","module":42,"api":{"major":1,"minor":0},
         "state":{"schema":1,"bytes":52},"phase":"motion","queries":8,
         "writes":["root","posture","gait","camera","cost"]},
        {"id":"injury","module":8,"api":{"major":1,"minor":0},"phase":"cost"},
        {"id":"stamina","module":9,"api":{"major":1,"minor":0},"phase":"cost"},
        {"id":"melee","module":63,"api":{"major":1,"minor":0},"phase":"action",
        "state":{"schema":1,"bytes":274},"queries":16,"events":16,"writes":["constraint","cost"],
        "verbs":["handling.melee","handling.guard","module"]}]})";
    ProfileInputs inputs;
    inputs.rig = &rig;
    inputs.rig_authority = pin;
    inputs.profile = json;
    ProfileError error;
    std::shared_ptr<const BodyProfile> p;
    if (!CompileBodyProfile(inputs, p, error))
        throw std::runtime_error(error.message);
    return p;
}

void Steering() {
    const auto rig = Rig();
    const auto profile = Profile(rig);
    MeleeClock clock;
    BodyState previous;
    previous.key = kA;
    previous.stamina = 10000;
    GripBinding grip;
    grip.solids = {1, {{{3, 0, {0, 0, 1000}, {0, 0, 1000}, 8}}}};
    // Tick 1 press. A 90 degree arc in six release ticks with alternating
    // drag and accel. At tick 11 the tip sweeps the entire skipped 45 degrees.
    constexpr std::array<int, 6> ends{0, 3, 3, 5, 5, 6};
    constexpr std::array<int, 6> yaw{-1, 1, -1, 1, -1, -1};
    int prior = 0;
    for (std::uint64_t tick = 1; tick <= 15; ++tick) {
        ASSERT_TRUE(clock.Begin(*profile, previous, BodyEffects{}.Rules()));
        ResolvedTick input;
        input.tick = tick;
        if (tick == 1) {
            BodyEdge edge;
            edge.sequence = 1;
            edge.verb_namespace = verbs::kHandling;
            edge.verb = verbs::kMelee;
            edge.sector = 1;
            input.started.push_back({edge, 1, 9});
        }
        if (tick >= 10)
            input.input.look_yaw = static_cast<std::int16_t>(yaw.at(tick - 10) * 256);
        ASSERT_TRUE(clock.Decide(input));
        previous.tick = tick;
        ASSERT_TRUE(WriteMelee(*profile, clock.state, previous));
        if (tick < 10)
            continue;
        SCOPED_TRACE(tick);
        EXPECT_EQ(clock.state.progress, ends.at(tick - 10));
        EXPECT_EQ(clock.from(), prior);
        ReleasePath path;
        path.owner = kA;
        if (clock.state.phase == MeleePhase::Release) {
            ASSERT_EQ(BuildReleasePath(clock, grip, {{}, 45 * 256}, {{}, 45 * 256}, 90 * 256, path),
                      SweepFault::None);
            EXPECT_EQ(path.knots.front().yaw, prior * 15 * 256);
            EXPECT_EQ(path.knots.back().yaw, ends.at(tick - 10) * 15 * 256);
            if (tick == 11) {
                auto between = Target(924);
                between.shape.origin_mm[0] = 383;
                EXPECT_FALSE(Cast(path, {between}).empty());
            }
        }
        prior = ends.at(tick - 10);
    }
}

struct Duel {
    RigGeometry rig;
    std::shared_ptr<const BodyProfile> profile = Profile(rig);
    BipedStances stances;
    BodyRegistry registry;
    ItemCatalogue items;
    BodyCustody custody;
    std::vector<MeleeEquipment> gear;
    std::vector<SweepCandidate> scene{Box({0, -500, 0}, {5000, 500, 5000})};
    CustodyInputs inputs{{*profile, rig, stances, {}, scene, {}, {}}, items};
    MeleeReport report;
    std::uint64_t commands = 17, publications = 17;
    explicit Duel(bool reverse, RigGeometry geometry = Rig(), int separation = 1000)
        : rig(std::move(geometry)) {
        std::string error;
        if (!ItemCatalogue::parse(
                R"({"schema":"luminumbra.game.items.v1","items":[{"id":"blade",)"
                R"("mass_g":4000,"volume_ml":500,"despawn_after":900,"payload":42}]})"
                "\n",
                items,
                error) ||
            CompileStances(rig, stances) != SweepFault::None)
            throw std::runtime_error("arena " + error);
        for (const auto key : {reverse ? kB : kA, reverse ? kA : kB}) {
            BodyState state;
            state.key = key;
            state.stamina = 10000;
            state.yaw = key == kA ? 0 : 180 * 256;
            state.position_mm[2] = key == kA ? 0 : separation;
            state.support.kind = SupportKind::Rigid;
            state.support.support_id = TargetDigest(scene.front().target);
            BodyEntry entry(state, stances.sets[0]);
            entry.ledger = IntentLedger(state, profile->verbs);
            CarryObject item;
            item.key = {BodyKind::Other, key == kA ? 1u : 2u, 1};
            item.type = ItemTypeId("blade");
            item.grip = {0, {}, 4000, 1000000};
            using Luminumbra::world::GroundObject;
            const GroundObject record{item.key.id,
                                      item.type,
                                      0,
                                      1300,
                                      key == kA ? 300 : separation - 300,
                                      1,
                                      37,
                                      900,
                                      42,
                                      GroundObject::kSettled};
            if (!registry.Add(std::move(entry)) || !custody.ground.insert(record))
                throw std::runtime_error("actor");
            custody.objects.push_back(item);
            gear.push_back({key, {ItemRegion::Edge}, 120 * 256});
        }
    }
    void Queue(int tick, bool buffer = false, int guard = 0) {
        std::array<std::uint64_t, 2> hashes{};
        for (auto& actor : registry.entries()) {
            BodyIntentV1 cmd;
            cmd.key = actor.ledger.state().key;
            cmd.tick = static_cast<std::uint64_t>(tick);
            cmd.command_sequence = static_cast<std::uint32_t>(tick);
            if (guard && cmd.key == kB && tick > 1) {
                if (tick == guard) {
                    BodyEdge edge;
                    edge.sequence = 2;
                    edge.verb_namespace = verbs::kHandling;
                    edge.verb = verbs::kGuard;
                    cmd.edges.push_back(edge);
                }
            } else if (tick <= 2 || buffer) {
                BodyEdge edge;
                edge.sequence = buffer ? 3u : cmd.command_sequence;
                edge.verb_namespace = verbs::kHandling;
                edge.verb = tick == 1 ? verbs::kGrab : verbs::kMelee;
                if (tick == 1)
                    edge.target = BodyKey{BodyKind::Other, cmd.key == kA ? 1u : 2u, 1};
                else
                    edge.sector = 1;
                cmd.edges.push_back(edge);
            }
            if (buffer || tick > 13) {
                cmd.axes[1] = kAxisMax;
                cmd.pace = UINT16_MAX;
            }
            std::vector<std::uint8_t> bytes;
            ASSERT_TRUE(EncodeIntent(cmd, bytes).ok());
            hashes[cmd.key == kA ? 0u : 1u] = HashBytes(bytes);
            ASSERT_EQ(actor.ledger.Admit(cmd).status, AdmitStatus::Accepted);
        }
        for (auto hash : hashes)
            detail::fold(commands, hash);
    }
    BodyStepResult Step(int tick) {
        auto step = StepMelee(registry,
                              static_cast<std::uint64_t>(tick),
                              inputs,
                              custody,
                              BodyEffects{},
                              gear,
                              report);
        if (step.status == StepStatus::Published)
            detail::fold(publications, HashPublications(step.published));
        return step;
    }
    MeleeState State(BodyKey key) const {
        MeleeState s;
        if (!ReadMelee(*profile, registry.Find(key)->ledger.state(), s))
            throw std::runtime_error("read melee");
        return s;
    }
};

void CheckBlockedAttempt() {
    Duel trial(false);
    for (int tick = 1; tick <= 10; ++tick) {
        trial.Queue(tick);
        ASSERT_EQ(trial.Step(tick).status, StepStatus::Published);
    }
    trial.Queue(11);
    const auto before = HashRegistry(trial.registry);
    const auto objects = trial.custody.objects;
    // Even boxes outside the arc consume candidate pairs. The shared
    // counters already include the attached movement and posture casts.
    auto crowded = trial.scene;
    for (std::uint32_t i = 2; i <= 30; ++i) {
        auto box = Box({3000, 1300, 600}, {5, 100, 100});
        box.target.geometry = detail::SolidId({i, 1, 0}, 0);
        crowded.push_back(box);
    }
    trial.inputs.obstacles = crowded;
    const auto refusal = trial.Step(11);
    ASSERT_EQ(refusal.status, StepStatus::Refused);
    EXPECT_EQ(refusal.fault, SweepFault::PairBudget);
    EXPECT_TRUE(trial.report.impacts.empty());
    EXPECT_EQ(HashRegistry(trial.registry), before);
    EXPECT_EQ(trial.custody.objects, objects);
    ASSERT_FALSE(trial.report.custody.traces.empty());
    EXPECT_GT(trial.report.custody.traces.front().held.pairs.rejected, 0u);

    // Replay that same command with a 10 mm wall crossing only A's first arc.
    auto wall = Box({-380, 1300, 600}, {5, 100, 100});
    wall.target.geometry = detail::SolidId({2, 1, 0}, 0);
    trial.scene.push_back(wall);
    trial.inputs.obstacles = trial.scene;
    ASSERT_EQ(trial.Step(11).status, StepStatus::Published);
    ASSERT_EQ(trial.report.impacts.size(), 1u);
    EXPECT_EQ(trial.report.impacts.front().id.world, wall.target.geometry);
    EXPECT_EQ(trial.State(kA).phase, MeleePhase::Recovery);
    EXPECT_EQ(trial.State(kB).phase, MeleePhase::Release);
    ASSERT_EQ(trial.registry.Find(kA)->pending.size(), 1u);
    EXPECT_FALSE(Luminumbra::Net::EncodeBodyCorrection(trial.registry, 1, {1, 1, 1}).empty());
}

void ReactionDurations() {
    for (const bool severe : {false, true}) {
        Duel trial(false, Rig(false, severe ? 1 : 2));
        if (!severe) {
            for (auto& item : trial.custody.objects)
                item.grip.mass_g = 1000;
        }
        const int duration = severe ? 12 : 3;
        const auto expected = severe ? Reaction::Knockdown : Reaction::Flinch;
        int struck = 0;
        for (int tick = 1; tick <= 26; ++tick) {
            SCOPED_TRACE(testing::Message() << "severe " << severe << " tick " << tick);
            trial.Queue(tick);
            const auto step = trial.Step(tick);
            ASSERT_EQ(step.status, StepStatus::Published) << SweepFaultName(step.fault);
            if (!trial.report.impacts.empty()) {
                EXPECT_EQ(struck, 0) << "reaction renewed by the same release";
                struck = tick;
                ASSERT_EQ(trial.report.impacts.size(), 2u);
            }
            if (struck) {
                const auto left = std::max(0, struck + duration - tick);
                const auto s = trial.State(kA);
                EXPECT_EQ(s.reaction, left ? expected : Reaction::None);
                EXPECT_EQ(s.remaining, left);
                EXPECT_EQ(step.published.front().state.posture,
                          severe && left && tick > struck ? 2 : 0);
                // The blade tip and grip are level on this rig, even during knockdown.
                const auto* blade = trial.custody.Find({BodyKind::Other, 1, 1});
                ASSERT_NE(blade, nullptr);
                ASSERT_EQ(blade->parent, kA);
                const auto& actor = *trial.registry.Find(kA);
                ASSERT_GT(actor.shapes.count, trial.stances.upper.count + 1);
                const auto& tip = actor.shapes.shapes[actor.shapes.count - 1];
                const auto feet = actor.ledger.state().position_mm[1];
                EXPECT_EQ(blade->pose.position_mm[1], feet + tip.a.y);
            }
        }
        EXPECT_NE(struck, 0);
    }
}

void CheckCoverage() {
    // Opposing tips sit 30 mm apart in the centre of the arc. The moving
    // blade reaches the raised volume on tick 13. Age two still parries.
    for (const bool shield : {false, true}) {
        for (const int guard : {10, 11}) {
            SCOPED_TRACE(testing::Message() << "shield " << shield << " guard " << guard);
            Duel trial(false, Rig(shield), 1630);
            for (int tick = 1; tick <= 13; ++tick) {
                trial.Queue(tick, false, guard);
                const auto result = trial.Step(tick);
                ASSERT_EQ(result.status, StepStatus::Published) << SweepFaultName(result.fault);
                EXPECT_EQ(trial.report.impacts.size(), tick == 13 ? 1u : 0u);
            }
            ASSERT_EQ(trial.report.impacts.size(), 1u);
            const auto& event = trial.report.impacts.front();
            const int cost = guard == 11 ? 100 : shield ? 200 : 400;
            EXPECT_EQ(event.contact.layer, shield ? ContactLayer::Shield : ContactLayer::Guard);
            EXPECT_EQ(event.defense, guard == 11 ? Defense::Parry : Defense::Block);
            EXPECT_EQ(event.damage, 0);
            EXPECT_EQ(event.guard_cost, cost);
            EXPECT_EQ(trial.registry.Find(kB)->ledger.state().stamina, 10000 - cost);
            EXPECT_EQ(trial.State(kA).phase, MeleePhase::Recovery);
            EXPECT_EQ(trial.State(kB).reply, guard == 11 ? 4 : 0);
            trial.Queue(14, false, guard);
            ASSERT_EQ(trial.Step(14).status, StepStatus::Published);
            EXPECT_TRUE(trial.report.impacts.empty());
            EXPECT_EQ(trial.registry.Find(kB)->ledger.state().stamina, 10000 - cost);
        }
    }
}

void CheckTrade(const Duel& normal, ImpactFeedback& feedback) {
    const auto& hits = normal.report.impacts;
    ASSERT_EQ(hits.size(), 2u);
    EXPECT_EQ(hits[0].contact.hit.toi, hits[1].contact.hit.toi);
    EXPECT_NE(hits[0].id.target, hits[1].id.target);
    const auto& event = hits.front();
    EXPECT_EQ(event.contact.hit.target.role, 2);
    EXPECT_TRUE(event.leg_injury);
    EXPECT_EQ(event.hold, 2);
    const auto cue = feedback.Receive(BodyFeedback::Provisional, event);
    if (!cue.has_value())
        FAIL() << "missing provisional cue";
    EXPECT_TRUE(cue->audio);
    ImpactFeedback cancelled;
    EXPECT_TRUE(cancelled.Receive(BodyFeedback::Provisional, event).has_value());
    EXPECT_FALSE(cancelled.Receive(BodyFeedback::Cancel, event).has_value());
    EXPECT_EQ(cancelled.hold(), 0);
    EXPECT_LE(cue->camera_kick, 768);
    EXPECT_FALSE(feedback.Receive(BodyFeedback::Confirm, event).has_value());
    EXPECT_FALSE(feedback.Receive(BodyFeedback::Confirm, event).has_value())
        << "duplicate confirmed cue";
    EXPECT_EQ(feedback.size(), 1u);
    EXPECT_EQ(feedback.hold(), 2);
    auto other = event;
    other.id.ordinal = 1;
    EXPECT_TRUE(feedback.Receive(BodyFeedback::Confirm, other).has_value());
    other.id.target = kB;
    if (other.id.target == event.id.target)
        other.id.target = kA;
    EXPECT_TRUE(feedback.Receive(BodyFeedback::Confirm, other).has_value());
    for (const auto key : {kA, kB}) {
        const auto s = normal.State(key);
        EXPECT_EQ(s.hit_count, 1);
        EXPECT_EQ(s.phase, MeleePhase::Recovery);
        EXPECT_EQ(s.remaining, event.duration);
        EXPECT_EQ(normal.registry.Find(key)->pending.size(), 1u);
    }
}

TEST(MeleePhaseAndContactOracle, Reactions) {
    Outcomes();
    ReactionDurations();
    CheckBlockedAttempt();
    CheckCoverage();
    Duel normal(false), reverse(true);
    ImpactFeedback feedback;
    int trades = 0;
    int struck = 0;
    for (int tick = 1; tick <= 25; ++tick) {
        SCOPED_TRACE(testing::Message() << "tick " << tick << " avatar/creature 17");
        normal.Queue(tick, tick == struck + 1 && struck != 0);
        reverse.Queue(tick, tick == struck + 1 && struck != 0);
        if (tick == 12 || tick == 13 || tick == 14) {
            const auto before = HashRegistry(normal.registry);
            normal.inputs.settle = [](const auto&, const auto&) {
                return false;
            };
            ASSERT_EQ(normal.Step(tick).status, StepStatus::Refused);
            EXPECT_TRUE(normal.report.impacts.empty());
            EXPECT_EQ(HashRegistry(normal.registry), before);
            normal.inputs.settle = {};
        }
        const auto result = normal.Step(tick);
        ASSERT_EQ(result.status, StepStatus::Published) << SweepFaultName(result.fault);
        ASSERT_EQ(reverse.Step(tick).status, StepStatus::Published);
        EXPECT_EQ(normal.publications, reverse.publications);
        EXPECT_EQ(HashRegistry(normal.registry), HashRegistry(reverse.registry));
        EXPECT_EQ(normal.report.impacts, reverse.report.impacts);
        using Luminumbra::Net::EncodeBodyCorrection;
        const auto correction = EncodeBodyCorrection(normal.registry, 1, {1, 1, 1});
        EXPECT_FALSE(correction.empty());
        EXPECT_EQ(correction, EncodeBodyCorrection(reverse.registry, 1, {1, 1, 1}));
        const auto& hits = normal.report.impacts;
        if (!hits.empty()) {
            CheckTrade(normal, feedback);
            trades += 2;
            struck = tick;
        }
        if (struck && tick == struck + 1) {
            EXPECT_EQ(feedback.hold(), 1);
            EXPECT_EQ(normal.State(kA).elapsed, 1);
            EXPECT_EQ(normal.State(kA).remaining, 7);
            EXPECT_EQ(result.published.front().state.gait, 5);
            EXPECT_EQ(result.published.front().state.ledger.queue.size(), 1u);
            EXPECT_NE(result.published.front().impulse_applied_mm_s,
                      (std::array<std::int32_t, 3>{}));
            EXPECT_TRUE(normal.registry.Find(kA)->pending.empty());
        }
        if (struck && tick == struck + 2) {
            EXPECT_EQ(feedback.hold(), 0);
            EXPECT_EQ(result.published.front().impulse_applied_mm_s,
                      (std::array<std::int32_t, 3>{}));
        }
        feedback.Advance();
    }
    EXPECT_EQ(trades, 2);
    EXPECT_EQ(normal.commands, reverse.commands);
    EXPECT_EQ(normal.commands, 16168719353869338389ULL);
    EXPECT_EQ(normal.publications, 17220663758136253461ULL);
    EXPECT_EQ(normal.profile->authority_sha256,
              "c05b8a63233aa36c90cddff07fda14da7e12bbc040d0d290a3b44439e9a6cdd1");
    EXPECT_EQ(normal.profile->rig_authority,
              "c942c90fa924892fffb0d5083e328331518b37ccfde5a6836f7cbf4add2595d9");
    testing::Test::RecordProperty(
        "Geometry", Sha256Hex("arena/slab(0,-500,0;5000,500,5000)/z0,1000/y1300/120deg/4000g"));
    testing::Test::RecordProperty("Build", std::string(luminumbra::core::kEngineVersionString));
    testing::Test::RecordProperty("Seed", "17");
    testing::Test::RecordProperty("Rig", normal.profile->rig_authority);
    testing::Test::RecordProperty("Profile", normal.profile->authority_sha256);
    testing::Test::RecordProperty("Commands", std::to_string(normal.commands));
    testing::Test::RecordProperty("Publications", std::to_string(normal.publications));
}
} // namespace
