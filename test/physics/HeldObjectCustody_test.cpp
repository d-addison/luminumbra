#include "core/EngineVersion.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyContinuation.h"
#include "luminumbra_common/body/BodyOwners.h"
#include "luminumbra_common/game/BodyCustody.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace {
using namespace luminumbra::body;
using namespace luminumbra::game;
namespace anim = luminumbra::animation;
using Luminumbra::world::GroundObject;

constexpr BodyKey kPlayer{BodyKind::Avatar, 17, 1};
constexpr BodyKey kNpc{BodyKind::Creature, 17, 1};
constexpr BodyKey kParcel{BodyKind::Other, 17, 3};
constexpr BodyKey kDown{BodyKind::Creature, 44, 2};
constexpr auto kType = ItemTypeId("parcel");
constexpr GroundObject kGround{17, kType, 150, 1200, 600, 1, 37, 900, 42, GroundObject::kSettled};
constexpr GripSpec kTwoHands{0, 1, 20000, 800000000};
constexpr std::uint16_t kModule = 19;
constexpr std::uint64_t kSeed = 17;

RigGeometry MakeRig() {
    RigGeometry rig;
    rig.capabilities = kCapView | kCapBipedGait | kCapItemUse;
    rig.envelope = {1'800'000, 150000, 350000};
    rig.roles.resize(8);
    for (std::size_t i = 0; i < rig.roles.size(); ++i)
        rig.roles[i].id = "role" + std::to_string(i);
    rig.viewOrigin = {0, 1700000, 90000};
    rig.roles[1].local.position = rig.viewOrigin;
    rig.roles[1].parent = 0;
    rig.eyeRoles = {1};
    for (const int h : {1800, 1200, 600}) {
        RigShape shape;
        shape.local.position.y = h * 500;
        shape.dimensions = {150000, h * 500 - 150000, 0};
        rig.stances.push_back({std::to_string(h), {shape}});
    }
    for (const bool right : {true, false}) {
        const std::uint16_t root = right ? 2 : 5;
        RigChain arm;
        arm.id = right ? "right" : "left";
        arm.pole.y = -kRigUnit;
        arm.reach = 900000;
        rig.roles[root].parent = 0;
        rig.roles[root].local.position = {right ? 150000 : -150000, 1200000, 0};
        arm.roles.push_back(root);
        for (std::uint16_t i = 1; i <= 2; ++i) {
            const auto index = static_cast<std::uint16_t>(root + i);
            rig.roles[index].parent = static_cast<std::int16_t>(index - 1);
            rig.roles[index].local.position.z = 450000;
            arm.roles.push_back(index);
        }
        arm.effector = arm.roles.back();
        rig.chains.push_back(arm);
        rig.sockets.push_back({arm.id,
                               right ? SocketKind::Grip : SocketKind::SupportHand,
                               root,
                               {{0, 0, 600000}, {}},
                               static_cast<std::uint8_t>(right ? kOccupantItem : kOccupantHand),
                               static_cast<std::int16_t>(right ? 0 : 1),
                               600000});
    }
    RigShape ball;
    ball.role = 2;
    ball.kind = ShapeKind::Sphere;
    ball.local.position.z = 600000;
    ball.dimensions.x = 40000;
    rig.heldShapes.push_back({0, ball});
    return rig;
}

std::shared_ptr<const BodyProfile> Profile(const RigGeometry& rig, bool motion = true) {
    const auto pin = Sha256Hex("A6.1/arms:x+-150,y1200,z450+450/grips600/r40/standing1800");
    const std::string json =
        R"({"schema":"luminumbra.body_profile.v1","id":"carry","revision":1,
        "rig":{"plan":"biped","authority":")" +
        pin + R"("},
        "physical":{"mass_g":80000,"media":["ground"],"materials":[1]},
        "features":[{"id":"hands","module":19,"api":{"major":1,"minor":0},
        "phase":"constraint","state":{"schema":1,"bytes":28},"queries":16,"events":1,
        "sockets":["right","left"],"capabilities":["item_use"],"writes":["constraint"],
        "verbs":["handling.grab","handling.throw","handling.use","module"]})" +
        (motion ? R"(,{"id":"motion.balanced","module":42,"api":{"major":1,"minor":0},
         "state":{"schema":1,"bytes":52},"phase":"motion","queries":8,
         "writes":["root","posture","gait","camera","cost"]})"
                : "") +
        "]}";
    ProfileInputs inputs;
    inputs.rig = &rig;
    inputs.rig_authority = pin;
    inputs.profile = json;
    ProfileError error;
    std::shared_ptr<const BodyProfile> profile;
    if (!CompileBodyProfile(inputs, profile, error))
        throw std::runtime_error(error.message);
    return profile;
}

BodyEdge Action(std::uint32_t seq, std::uint8_t verb, std::optional<BodyKey> target = {}) {
    BodyEdge edge;
    edge.sequence = seq;
    edge.verb_namespace = verbs::kHandling;
    edge.verb = verb;
    edge.target = target;
    return edge;
}
BodyEdge Address(std::uint32_t seq, HandVerb verb, std::uint32_t target) {
    auto edge = Action(seq, static_cast<std::uint8_t>(verb));
    edge.verb_namespace = verbs::kModule;
    edge.module = kModule;
    edge.addressed = target;
    return edge;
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

struct Course {
    bool reverse;
    RigGeometry rig = MakeRig();
    std::shared_ptr<const BodyProfile> profile = Profile(rig);
    BipedStances stances;
    ItemCatalogue catalogue;
    BodyRegistry registry;
    BodyCustody graph;
    CustodyReport report;
    std::vector<SweepCandidate> obstacles{Box(1, {0, -500, 0}, {10000, 500, 10000}),
                                          Box(2, {3000, 1000, 0}, {5, 1000, 500})};
    CustodyInputs inputs{{*profile, rig, stances, {12000, 10000}, {}, {}, {}}, catalogue};
    std::uint64_t commands = kSeed;
    std::uint64_t publications = kSeed;
    std::uint64_t geometry = kSeed;

    explicit Course(bool reversed = false, bool downed = false)
        : reverse(reversed) {
        std::string error;
        if (!ItemCatalogue::parse(
                R"({"schema":"luminumbra.game.items.v1","items":[{"id":"parcel",)"
                R"("mass_g":20000,"volume_ml":30000,"despawn_after":900,"payload":42}]})"
                "\n",
                catalogue,
                error))
            throw std::runtime_error(error);
        if (CompileStances(rig, stances) != SweepFault::None)
            throw std::runtime_error("invalid stance");
        for (const auto key : {reverse ? kNpc : kPlayer, reverse ? kPlayer : kNpc}) {
            BodyState state;
            state.key = key;
            state.position_mm[0] = key == kPlayer ? 0 : -500;
            state.support.kind = SupportKind::Rigid;
            state.support.support_id = TargetDigest(obstacles.front().target);
            BodyEntry entry(state, stances.sets[0]);
            entry.ledger = IntentLedger(state, profile->verbs);
            if (!registry.Add(std::move(entry)))
                throw std::runtime_error("invalid owner");
        }
        CarryObject item;
        item.key = downed ? kDown : kParcel;
        item.grip = kTwoHands;
        item.pose.position_mm = {150, 1200, 600};
        if (!downed) {
            item.type = kType;
            if (!graph.ground.insert(kGround))
                throw std::runtime_error("invalid object");
        }
        graph.objects.push_back(item);
        CarryObject other;
        other.key = {BodyKind::Creature, 63, 1};
        other.pose.position_mm = {3000, 1200, 600};
        other.grip = kTwoHands;
        graph.objects.push_back(other);
        if (reverse)
            std::reverse(graph.objects.begin(), graph.objects.end());
    }
    const BodyState& State(BodyKey key = kPlayer) const {
        return registry.Find(key)->ledger.state();
    }
    HandState Hands(BodyKey key = kPlayer) const {
        HandState result;
        if (!BodyHands::Read(*profile, State(key), result))
            throw std::runtime_error("invalid hands");
        return result;
    }
    const CarryObject& Item(BodyKey key = kParcel) const {
        const auto* item = graph.Find(key);
        if (!item)
            throw std::runtime_error("missing object");
        return *item;
    }
    EdgeReceipt Receipt(BodyKey key) const {
        const auto& history = registry.Find(key)->ledger.history();
        if (history.empty())
            throw std::runtime_error("missing receipt");
        return history.back();
    }
    void Queue(const std::vector<BodyEdge>& player,
               const std::vector<BodyEdge>& npc = {},
               bool walk = false,
               bool turn = false) {
        std::array<BodyIntentV1, 2> pair;
        for (std::size_t i = 0; i < pair.size(); ++i) {
            auto& cmd = pair[i];
            cmd.tick = State().tick + 1;
            cmd.command_sequence = static_cast<std::uint32_t>(cmd.tick);
            cmd.key = i ? kNpc : kPlayer;
            cmd.session_epoch = State(cmd.key).session_epoch;
            cmd.control_epoch = State(cmd.key).control_epoch;
            cmd.edges = i ? npc : player;
            if (!i && walk) {
                cmd.axes[1] = kAxisMax;
                cmd.pace = UINT16_MAX;
            }
            if (!i && turn)
                cmd.look_yaw = kLookDeltaMax;
            std::vector<std::uint8_t> bytes;
            if (!EncodeIntent(cmd, bytes).ok() || !DecodeIntent(bytes, cmd).ok())
                throw std::runtime_error("bad command");
            detail::fold(commands, HashBytes(bytes));
        }
        if (reverse)
            std::reverse(pair.begin(), pair.end());
        for (const auto& cmd : pair)
            if (registry.Find(cmd.key)->ledger.Admit(cmd).status != AdmitStatus::Accepted)
                throw std::runtime_error("command admission");
    }

    BodyStepResult Run() {
        auto world = obstacles;
        if (reverse)
            std::reverse(world.begin(), world.end());
        inputs.obstacles = world;
        auto step = StepCustody(registry, State().tick + 1, inputs, graph, report);
        inputs.obstacles = {};
        if (step.status == StepStatus::Published) {
            detail::fold(publications, HashPublications(step.published));
            detail::fold(publications, HashVisits(step.visits));
            // Canonical authored order, independent of gather traversal.
            detail::fold(geometry, obstacles.size());
            for (const auto& box : obstacles) {
                detail::fold(geometry, TargetDigest(box.target));
                for (auto v : box.origin_mm)
                    detail::fold(geometry, static_cast<std::uint64_t>(v));
                for (auto v : {box.half_mm.x, box.half_mm.y, box.half_mm.z})
                    detail::fold(geometry, static_cast<std::uint64_t>(v));
            }
        }
        return step;
    }
    void Tick(const std::vector<BodyEdge>& edges = {}, bool walk = false, bool turn = false) {
        Queue(edges, {}, walk, turn);
        auto step = Run();
        if (step.status != StepStatus::Published)
            throw std::runtime_error("failed tick " + std::to_string(step.tick) + " " +
                                     std::string(SweepFaultName(step.fault)));
    }
};

void CheckGrip() {
    auto rig = MakeRig();
    GripBinding grip;
    WorkCounter counts;
    ASSERT_EQ(CompileGrip(rig, kTwoHands, grip, counts), SweepFault::None);
    EXPECT_EQ(grip.free_hands(), 0u);
    EXPECT_EQ(grip.primary.contact_mm, (Vec3i{150, 1200, 600}));
    EXPECT_TRUE(WithinReach(grip, {}, {}, {150, 1200, 900}));
    EXPECT_FALSE(WithinReach(grip, {}, {}, {150, 1200, 901}));
    EXPECT_FALSE(WithinReach(grip, {}, {}, {INT64_MIN, 1200, 0}));
    WorkBudget budget;
    HeldWork work;
    HeldPath path;
    EXPECT_EQ(LiftToGrip(grip, {{INT64_MIN, 0, 0}, 0}, {}, budget, work, path),
              SweepFault::OutOfRange);
    EXPECT_EQ(work.casts.attempted, 0u);

    anim::Skeleton skeleton;
    anim::BodyRoleMap map;
    anim::Pose pose;
    for (const auto& role : rig.roles) {
        map.roleJoint.push_back(static_cast<std::int32_t>(pose.joints.size()));
        skeleton.joints.emplace_back().parentIndex = role.parent;
        auto& joint = pose.joints.emplace_back();
        joint.translation[0] = static_cast<float>(role.local.position.x) * 1e-6f;
        joint.translation[1] = static_cast<float>(role.local.position.y) * 1e-6f;
        joint.translation[2] = static_cast<float>(role.local.position.z) * 1e-6f;
    }
    std::vector<anim::BodyChainResult> results;
    ASSERT_TRUE(SolveGripPose(grip, {}, rig, map, skeleton, pose, results));
    ASSERT_EQ(results.size(), 2u);
    anim::BodyModelPose model;
    anim::ComputeBodyModelPose(skeleton, pose, model);
    for (const auto& result : results) {
        EXPECT_FALSE(result.clamped);
        EXPECT_LT(result.residual, .001f);
    }
    EXPECT_NEAR(model.position[4][2], .6f, .001f);
    EXPECT_NEAR(model.position[7][2], .6f, .001f);
    auto one = kTwoHands;
    one.support.reset();
    ASSERT_EQ(CompileGrip(rig, one, grip, counts), SweepFault::None);
    EXPECT_EQ(grip.free_hands(), 1u);
    rig.sockets[1].local.position.z = 901000;
    EXPECT_EQ(CompileGrip(rig, kTwoHands, grip, counts), SweepFault::BadShape);
    rig.sockets[1].chain = 0;
    EXPECT_EQ(CompileGrip(rig, kTwoHands, grip, counts), SweepFault::BadShape);
}

void CheckRegistration() {
    auto rig = MakeRig();
    const auto profile = Profile(rig, false);
    FeatureRegistry registry;
    GraphError error;
    ASSERT_TRUE(registry.Bind(std::make_shared<BodyHands>(kModule), error));
    ASSERT_TRUE(registry.Compile(profile, rig, {}, error)) << error.message;
    BodyState state;
    ASSERT_TRUE(registry.Initialize({}, state.modules, error));
    HandState hands{kParcel, 1, 2, 0, 1, 0};
    ASSERT_TRUE(BodyHands::Write(*profile, hands, state));
    ASSERT_TRUE(registry.Step({1, 0, 0}, state.modules, nullptr).published);
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(registry.Encode(state.modules, bytes, error));
    ASSERT_TRUE(registry.Restore(bytes, state.modules, error));
    ASSERT_TRUE(BodyHands::Read(*profile, state, hands));
    EXPECT_EQ(hands.ticks, 2);
    const auto before = state.modules;
    bytes.back() = 0;
    bytes[bytes.size() - 3] = 19;
    EXPECT_FALSE(registry.Restore(bytes, state.modules, error));
    EXPECT_EQ(state.modules, before);
}

TEST(HeldObjectCustody, Claims) {
    CheckGrip();
    CheckRegistration();
    BodyCustody nested;
    CarryObject child;
    child.key = kParcel;
    child.parent = kDown;
    nested.objects.push_back(child);
    child.key = kDown;
    child.parent = kPlayer;
    nested.objects.push_back(child);
    EXPECT_TRUE(nested.WouldCycle(kParcel, kPlayer)) << "field parent cycle";
    EXPECT_FALSE(nested.WouldCycle(kParcel, kNpc));
    Course normal, reversed(true);
    for (auto* course : {&normal, &reversed}) {
        auto& c = *course;
        c.Queue({Action(1, verbs::kGrab, kParcel)}, {Action(1, verbs::kGrab, kParcel)});
        const auto before = HashRegistry(c.registry);
        c.inputs.settle = [](const auto& key, const auto&) {
            return key != kNpc;
        };
        EXPECT_EQ(c.Run().status, StepStatus::Refused);
        EXPECT_EQ(HashRegistry(c.registry), before);
        EXPECT_EQ(c.graph.ground.size(), 1u);
        EXPECT_FALSE(c.Item().parent.valid());
        EXPECT_TRUE(c.registry.Find(kPlayer)->ledger.history().empty());
        c.inputs.settle = {};
        ASSERT_EQ(c.Run().status, StepStatus::Published);
        const int owners = (c.Hands().object == kParcel) + (c.Hands(kNpc).object == kParcel);
        EXPECT_EQ(owners, 1) << "tick 1 owner 17 field owners";
        EXPECT_EQ(c.Item().parent, kPlayer);
        EXPECT_EQ(c.Receipt(kPlayer).status, EdgeStatus::Started);
        EXPECT_EQ(c.Receipt(kNpc).status, EdgeStatus::Refused);
        EXPECT_EQ(c.Receipt(kNpc).host_code, static_cast<std::uint8_t>(CustodyReason::Claimed));
        EXPECT_EQ(c.report.traces.at(0).mass_g, 100000u);
        EXPECT_EQ(c.report.traces.at(1).mass_g, 80000u);
        EXPECT_TRUE(c.graph.ground.empty());
        EXPECT_EQ(c.graph.retained.at(kParcel.id), kGround);
        EXPECT_TRUE(c.graph.WouldCycle(kParcel, kPlayer)) << "tick 1 owner 17 field parent cycle";
        EXPECT_FALSE(c.graph.WouldCycle(kNpc, kParcel));
        if (owners == 1) {
            c.Tick({Action(2, verbs::kUse)});
            EXPECT_EQ(c.Receipt(kPlayer).host_code,
                      static_cast<std::uint8_t>(CustodyReason::HandsBusy));
        }
    }
    EXPECT_EQ(normal.graph.objects, reversed.graph.objects);
    EXPECT_EQ(normal.publications, reversed.publications);
    EXPECT_EQ(normal.commands, reversed.commands);

    Course boundary;
    boundary.inputs.load.inventory_g = 20001;
    boundary.Tick({Action(1, verbs::kGrab, kParcel)});
    EXPECT_EQ(boundary.report.traces.at(0).reason, CustodyReason::Overload);
    EXPECT_NE(boundary.graph.ground.find(kParcel.id), nullptr);
    boundary.inputs.load.inventory_g = 20000;
    boundary.Tick({Action(2, verbs::kGrab, kPlayer)});
    EXPECT_EQ(boundary.report.traces.at(0).reason, CustodyReason::Cycle);
    boundary.Tick({Action(3, verbs::kGrab, kParcel)}, true, true);
    EXPECT_EQ(boundary.report.traces.at(0).mass_g, 120000u);
    EXPECT_EQ(boundary.State().yaw, 1440);

    Course far;
    far.graph.objects[1].pose.position_mm = {150, 1200, 901};
    far.Tick({Action(1, verbs::kGrab, far.graph.objects[1].key)});
    EXPECT_EQ(far.report.traces.at(0).reason, CustodyReason::OutOfReach);
    Course blocked;
    blocked.graph.objects[1].pose.position_mm = {150, 1200, 850};
    blocked.obstacles.push_back(Box(4, {150, 1200, 725}, {100, 200, 5}));
    blocked.Tick({Action(1, verbs::kGrab, blocked.graph.objects[1].key)});
    EXPECT_EQ(blocked.report.traces.at(0).reason, CustodyReason::Blocked);
    EXPECT_FALSE(blocked.Hands().object.valid());
    Course overlap;
    overlap.obstacles.push_back(Box(5, {150, 1200, 600}, {5, 40, 40}));
    overlap.Tick({Action(1, verbs::kGrab, kParcel)});
    EXPECT_EQ(overlap.report.traces.at(0).reason, CustodyReason::Blocked);
    EXPECT_EQ(overlap.graph.ground.size(), 1u);

    Course invalid;
    invalid.Queue({Action(1, verbs::kGrab, kParcel)});
    const auto before = HashRegistry(invalid.registry);
    invalid.graph.objects[0].type = ItemTypeId("unknown");
    EXPECT_EQ(invalid.Run().fault, SweepFault::BadShape);
    invalid.graph.objects[0].type = kType;
    invalid.graph.retained.emplace(kParcel.id, kGround);
    EXPECT_EQ(invalid.Run().fault, SweepFault::BadShape);
    invalid.graph.retained.clear();
    invalid.graph.objects.push_back(invalid.graph.objects[0]);
    EXPECT_EQ(invalid.Run().fault, SweepFault::BadShape);
    invalid.graph.objects.pop_back();
    EXPECT_EQ(HashRegistry(invalid.registry), before);
    EXPECT_EQ(invalid.graph.ground.size(), 1u);
    ASSERT_EQ(invalid.Run().status, StepStatus::Published);
    EXPECT_EQ(invalid.Item().parent, kPlayer);
}

void CheckRotation() {
    Course c;
    auto& shape = c.rig.heldShapes.front().shape;
    shape.local.position.z = 1500000;
    shape.dimensions.x = 10000;
    c.Tick({Action(1, verbs::kGrab, kParcel)});
    // At the mid-turn the distal sphere is at x=235, well away from
    // both the beginning (150) and requested end (320).
    c.obstacles.push_back(Box(3, {235, 1200, 1489}, {5, 60, 14}));
    c.Queue({}, {}, false, true);
    const auto step = c.Run();
    ASSERT_EQ(step.status, StepStatus::Published);
    EXPECT_GT(c.State().yaw, 0);
    EXPECT_LT(c.State().yaw, 1680) << "tick 2 owner 17 field rotational clearance";
    ASSERT_FALSE(step.published.front().contacts.empty());
    EXPECT_EQ(step.published.front().contacts.front().target.geometry.primary, 3u);
    EXPECT_EQ(step.published.front().contacts.front().role, 2u);
    EXPECT_EQ(c.Item().pose.yaw, c.State().yaw);
    c.obstacles.pop_back();
    c.Tick({}, false, true);
    EXPECT_GE(c.State().yaw, 3360);
}

void CheckWall() {
    Course wall;
    wall.obstacles.push_back(Box(4, {150, 1200, 670}, {200, 500, 5}));
    wall.Tick({Action(1, verbs::kGrab, kParcel)}, true);
    for (int i = 0; i < 12; ++i)
        wall.Tick({}, true);
    EXPECT_LE(wall.Item().pose.position_mm[2] + 40, 665) << "field wall clearance";
    EXPECT_EQ(wall.State().velocity_mm_s[2], 0);
    wall.obstacles.pop_back();
    wall.Tick({}, true);
    EXPECT_GT(wall.State().velocity_mm_s[2], 0);
}

void CheckCoverageAndCounts() {
    Course c;
    c.rig.sockets[0].kind = SocketKind::Shield;
    c.graph.objects[0].grip.support.reset();
    const auto shape = c.rig.heldShapes.front();
    for (int i = 1; i < 4; ++i) {
        auto next = shape;
        next.shape.local.position.x = -i * 80000;
        c.rig.heldShapes.push_back(next);
    }
    c.Tick({Action(1, verbs::kGrab, kParcel)});
    EXPECT_EQ(c.registry.Find(kPlayer)->shapes.count, 8u);
    EXPECT_EQ(c.report.traces.front().held.solids.peak, 4u);
    GripBinding grip;
    HeldWork work;
    ASSERT_EQ(CompileGrip(c.rig, c.Item().grip, grip, work.solids), SweepFault::None);
    EXPECT_TRUE(grip.shield);
    SweepBody shield;
    shield.key = kPlayer;
    shield.shapes = grip.solids;
    SweepBody incoming;
    incoming.key = kNpc;
    incoming.shapes.count = 1;
    incoming.shapes.shapes[0].radius = 10;
    incoming.start.position_mm = {150, 1200, 900};
    incoming.delta_mm[2] = -600;
    WorkBudget budget;
    std::optional<SweepHit> contact;
    ASSERT_EQ(ShieldCoverage(shield, incoming, 65535, budget, work, contact), SweepFault::None);
    if (!contact.has_value())
        FAIL() << "missing shield contact";
    EXPECT_EQ(contact->target.body, kPlayer);
    EXPECT_EQ(contact->target.role, 2);
    // The region is hit after 245 mm. Contact requires 250 mm of travel.
    ASSERT_EQ(ShieldCoverage(shield, incoming, 26760, budget, work, contact), SweepFault::None);
    EXPECT_FALSE(contact.has_value()) << "field contact order";
    incoming.start.position_mm[0] = 201;
    ASSERT_EQ(ShieldCoverage(shield, incoming, 65535, budget, work, contact), SweepFault::None);
    EXPECT_FALSE(contact.has_value()) << "field 1 mm coverage miss";
    incoming.start.position_mm[0] = 280;
    shield.delta_mm[0] = 260;
    ASSERT_EQ(ShieldCoverage(shield, incoming, 65535, budget, work, contact), SweepFault::None);
    EXPECT_TRUE(contact.has_value());
    EXPECT_EQ(work.pairs.accepted, 16u);

    c.rig.heldShapes.push_back(shape);
    WorkCounter refused;
    EXPECT_EQ(CompileGrip(c.rig, c.Item().grip, grip, refused), SweepFault::ShapeBudget);
    EXPECT_EQ(refused.attempted, 5u);
    EXPECT_EQ(refused.rejected, 5u);
    EXPECT_EQ(refused.accepted, 0u);
    c.rig.heldShapes.pop_back();
    for (std::uint32_t i = 0; i < 32; ++i)
        c.obstacles.push_back(Box(10 + i, {5000, 500, 0}, {10, 10, 10}));
    const auto before = HashRegistry(c.registry);
    c.Queue({});
    // The held work of one body ran out of its pair budget. That is the body's
    // own fault (#2977): its posture change is dropped and counted, and the step
    // still publishes it once instead of refusing the roster.
    const auto exhausted = c.Run();
    ASSERT_EQ(exhausted.status, StepStatus::Published);
    ASSERT_EQ(exhausted.outcomes.size(), 2u);
    for (const auto& outcome : exhausted.outcomes) {
        // The holder faults on its own work; the other body is untouched.
        EXPECT_EQ(outcome.fault,
                  outcome.key == kPlayer ? SweepFault::PairBudget : SweepFault::None);
        EXPECT_EQ(outcome.isolation, outcome.key == kPlayer ? Isolation::Rolled : Isolation::None);
    }
    EXPECT_EQ(exhausted.isolated, 1u);
    EXPECT_GT(c.report.traces.front().held.pairs.rejected, 128u);
    EXPECT_NE(before, HashRegistry(c.registry));
    HeldWork limit;
    EXPECT_EQ(limit.Charge(4, 2, 16), SweepFault::None);
    EXPECT_EQ(limit.pairs.peak, 128u);
    EXPECT_EQ(limit.Charge(1, 1), SweepFault::CastBudget);
    EXPECT_EQ(limit.casts.attempted, 17u);
    EXPECT_EQ(limit.casts.rejected, 1u);
}

void CheckDrop(bool downed) {
    Course c(false, downed);
    const auto key = downed ? kDown : kParcel;
    if (downed) {
        c.rig.sockets[0].kind = SocketKind::Carry;
        auto& shape = c.rig.heldShapes[0].shape;
        shape.kind = ShapeKind::Capsule;
        shape.dimensions = {120000, 200000, 0};
    }
    c.Tick({Action(1, verbs::kGrab, key)});
    // Occupied by a second downed proxy. Its capsule can't be mistaken
    // for the walkable floor by the support probe.
    const std::size_t occupant = downed ? 1 : 0;
    auto& other = c.graph.objects[occupant];
    ASSERT_NE(other.key, key);
    other.pose.position_mm = {150, downed ? 320 : 40, 600};
    c.Tick({Address(2, HandVerb::Drop, 1)});
    ASSERT_EQ(c.Hands().object, key) << "tick 2 owner 17 field occupied drop grip";
    EXPECT_EQ(c.Hands().pending_drop, 2u);
    EXPECT_TRUE(c.report.transfers.empty());
    EXPECT_EQ(c.report.traces.at(0).reason, CustodyReason::Blocked);
    EXPECT_TRUE(c.graph.ground.empty());
    c.graph.objects[occupant].pose.position_mm[0] = 3000;
    if (!downed) {
        c.inputs.notification_bytes = Luminumbra::world::GroundObjectStore::kMaxFileBytes;
        c.Tick();
        EXPECT_EQ(c.report.traces.at(0).reason, CustodyReason::Storage);
        EXPECT_EQ(c.graph.retained.at(kParcel.id), kGround);
        EXPECT_TRUE(c.graph.ground.empty());
        EXPECT_TRUE(c.report.transfers.empty());
        c.inputs.notification_bytes = 0;
    }
    c.Tick();
    ASSERT_EQ(c.report.transfers.size(), 1u);
    EXPECT_EQ(c.report.transfers[0].sequence, 2u);
    EXPECT_FALSE(c.Item(key).parent.valid());
    EXPECT_FALSE(c.Hands().object.valid());
    EXPECT_EQ(c.Item(key).pose.position_mm[1], downed ? 320 : 40);
    if (downed) {
        EXPECT_TRUE(c.graph.ground.empty());
    } else {
        auto expected = kGround;
        expected.y_mm = 40;
        const auto* ground = c.graph.ground.find(kParcel.id);
        ASSERT_NE(ground, nullptr);
        EXPECT_EQ(*ground, expected);
        EXPECT_FALSE(c.graph.retained.contains(kParcel.id));
    }
    c.Tick({Address(2, HandVerb::Drop, 1)});
    EXPECT_TRUE(c.report.transfers.empty());
    EXPECT_EQ(c.report.traces.at(0).mass_g, 80000u);
}

void CheckMovingOccupant() {
    Course c;
    // Approach across the drop lane, prone under the carried parcel. The
    // old diagonal standing route now hits the carrier before the drop.
    auto& npc = *c.registry.Find(kNpc);
    auto start = npc.ledger.state();
    start.position_mm[2] = 600;
    start.posture = static_cast<std::uint8_t>(Stance::Prone);
    npc.ledger = IntentLedger(start, c.profile->verbs);
    npc.shapes = c.stances.sets[2];
    c.Tick({Action(1, verbs::kGrab, kParcel)});
    // Looking only at the Read pose would miss this later key's occupancy.
    EXPECT_EQ(c.State(kNpc).position_mm[0], -500);
    c.registry.Find(kNpc)->pending.push_back({1, kDown, {19500, 0, 0}});
    c.Tick({Address(2, HandVerb::Drop, 1)});
    EXPECT_EQ(c.State(kNpc).position_mm[0], 150);
    EXPECT_EQ(c.State(kNpc).position_mm[2], 600);
    EXPECT_EQ(c.Hands().object, kParcel) << "field settled occupancy";
    EXPECT_TRUE(c.graph.ground.empty());
    EXPECT_TRUE(c.report.transfers.empty());
}

void CheckUnsupportedDrop() {
    Course c;
    c.Tick({Action(1, verbs::kGrab, kParcel)});
    auto up = Action(2, verbs::kGrab);
    up.direction = EdgeDirection::Up;
    c.obstacles.clear();
    c.Tick({up});
    EXPECT_EQ(c.Hands().pending_drop, 2u);
    EXPECT_EQ(c.Item().parent, kPlayer);
    EXPECT_EQ(c.report.traces.at(0).reason, CustodyReason::Blocked);
    EXPECT_TRUE(c.report.transfers.empty());
    EXPECT_TRUE(c.graph.ground.empty());

    Course self;
    self.rig.heldShapes[0].shape.local.position = {-150000, 0, 0};
    self.Tick({Action(1, verbs::kGrab, kParcel)});
    self.Tick({Address(2, HandVerb::Drop, 1)});
    EXPECT_EQ(self.Hands().object, kParcel) << "field carrier occupancy";
    EXPECT_TRUE(self.report.transfers.empty());
}

std::vector<BodyEdge> ThrowEdges(std::uint32_t tick) {
    switch (tick) {
        case 1:
            return {Action(1, verbs::kGrab, kParcel)};
        case 2:
            return {Action(2, verbs::kThrow)};
        case 3:
            return {Address(3, HandVerb::CancelCharge, 2)};
        case 4:
            return {Action(4, verbs::kThrow)};
        case 23:
            return {Address(5, HandVerb::Release, 4)};
        case 24:
        case 25:
            return {Address(6, HandVerb::Release, 4)};
        default:
            return {};
    }
}

void CheckTransferEvent(const Course& c, std::uint32_t tick) {
    if (tick == 24) {
        ASSERT_EQ(c.report.transfers.size(), 1u);
        const auto& event = c.report.transfers.front();
        EXPECT_EQ(event.object, kParcel);
        EXPECT_EQ(event.sequence, 6u);
        EXPECT_EQ(event.socket, c.Item().pose);
        EXPECT_EQ(event.socket.position_mm[2], c.State().position_mm[2] + 600);
        EXPECT_EQ(event.velocity_mm_s[2], 9240) << "field inherited velocity";
        EXPECT_EQ(c.Item().velocity_mm_s, event.velocity_mm_s);
        EXPECT_EQ(c.graph.retained.at(kParcel.id), kGround);
        EXPECT_TRUE(c.Item().in_flight);
        EXPECT_FALSE(c.Hands().object.valid());
        EXPECT_EQ(c.registry.Find(kPlayer)->shapes.count, 4u);
    } else {
        EXPECT_TRUE(c.report.transfers.empty()) << "duplicate transfer event";
    }
    if (tick == 25) {
        EXPECT_EQ(c.Item().velocity_mm_s[2], 9240);
        EXPECT_TRUE(c.registry.Find(kPlayer)->pending.empty());
    }
}

void RunThrowTick(Course& c, std::uint32_t tick) {
    const bool walk = tick >= 4;
    if (tick == 23)
        c.obstacles.push_back(
            Box(4, {150, 1200, c.Item().pose.position_mm[2] + 250}, {200, 200, 5}));
    if (tick == 24)
        c.obstacles.pop_back();
    c.Queue(ThrowEdges(tick), {}, walk);
    if (tick == 24) {
        const auto before = HashRegistry(c.registry);
        c.inputs.settle = [](const auto&, const auto&) {
            return false;
        };
        EXPECT_EQ(c.Run().reason, RefusalReason::Settle);
        EXPECT_EQ(before, HashRegistry(c.registry));
        EXPECT_EQ(c.Item().parent, kPlayer);
        EXPECT_TRUE(c.report.transfers.empty());
        c.inputs.settle = {};
    }
    const auto result = c.Run();
    ASSERT_EQ(result.status, StepStatus::Published) << SweepFaultName(result.fault);
    EXPECT_EQ(result.visits.size(), 18u);
    if (tick == 3) {
        EXPECT_EQ(c.Hands().ticks, 0);
        EXPECT_EQ(c.Item().parent, kPlayer);
    }
    if (tick >= 4 && tick <= 23) {
        EXPECT_EQ(c.Hands().ticks, std::min(tick - 3, 18u));
    }
    if (tick == 4) {
        EXPECT_EQ(c.State().velocity_mm_s[2], 432); // 3240 * 4 / (3 * 10)
    }
    if (tick == 23) {
        EXPECT_EQ(c.report.traces.at(0).reason, CustodyReason::Blocked);
        EXPECT_NE(c.Hands().obstruction, 0);
        EXPECT_EQ(c.Hands().object, kParcel);
        EXPECT_EQ(c.State().velocity_mm_s[2], 3240);
    }
    CheckTransferEvent(c, tick);
    std::vector<std::uint8_t> bytes;
    BodyState restored;
    HandState hands;
    ASSERT_TRUE(EncodeState(c.State(), bytes).ok());
    ASSERT_TRUE(DecodeState(bytes, restored).ok());
    ASSERT_TRUE(BodyHands::Read(*c.profile, restored, hands));
    EXPECT_EQ(hands, c.Hands());
}

void CheckThrowReplay() {
    Course a, b(true);
    for (std::uint32_t tick = 1; tick <= 25; ++tick) {
        SCOPED_TRACE("tick " + std::to_string(tick) + " owner 17");
        RunThrowTick(a, tick);
        RunThrowTick(b, tick);
        EXPECT_EQ(a.graph.retained, b.graph.retained);
        EXPECT_EQ(a.graph.objects, b.graph.objects) << "field custody";
        EXPECT_EQ(a.graph.ground.canonical_bytes(), b.graph.ground.canonical_bytes());
        EXPECT_EQ(a.report.transfers, b.report.transfers) << "field transfer event";
        EXPECT_EQ(a.State(), b.State());
        EXPECT_EQ(a.publications, b.publications);
        EXPECT_EQ(a.commands, b.commands);
        EXPECT_EQ(a.geometry, b.geometry);
    }
    EXPECT_EQ(a.profile->authority_sha256,
              "3a6cc73fe27b764db2da557e761d20ec9be509c618961a50fb984817c1f7b952");
    EXPECT_EQ(a.profile->rig_authority,
              "433e2a82f91ed66ba5f8e654df151c656f50e9da67d3827e40cf0e40909eb544");
    EXPECT_EQ(a.geometry, 14010485115528337273ULL);
    EXPECT_EQ(a.commands, 2399414382238276420ULL);
    EXPECT_EQ(a.publications, 3162713939944132836ULL);
    testing::Test::RecordProperty("Seed", std::to_string(kSeed));
    testing::Test::RecordProperty("Build", std::string(luminumbra::core::kEngineVersionString));
    testing::Test::RecordProperty("Profile", a.profile->authority_sha256);
    testing::Test::RecordProperty("Rig", a.profile->rig_authority);
    testing::Test::RecordProperty("Geometry", std::to_string(a.geometry));
    testing::Test::RecordProperty("Commands", std::to_string(a.commands));
    testing::Test::RecordProperty("Publications", std::to_string(a.publications));
}

std::vector<HeldContinuation> Custody(const Course& c) {
    std::vector<HeldContinuation> held;
    for (const auto& object : c.graph.objects) {
        const auto kept = c.graph.retained.find(object.key.id);
        held.push_back(
            {object, kept == c.graph.retained.end() ? std::nullopt : std::optional(kept->second)});
    }
    return held;
}

// A player who leaves with an item puts it down where it was held, and nobody else loses one.
TEST(HeldObjectCustody, RemovedHolderDropsItem) {
    Course c;
    c.Tick({Action(1, verbs::kGrab, kParcel)});
    ASSERT_EQ(c.Hands().object, kParcel);
    ASSERT_EQ(c.Item().parent, kPlayer);
    c.Tick({}, true);
    const auto place = c.Item().pose.position_mm;

    auto custody = Custody(c);
    auto roster = c.registry;
    std::vector<GroundObject> dropped;
    ASSERT_TRUE(RemoveBodyOwner(*c.profile, kPlayer, roster, custody, dropped));
    EXPECT_EQ(roster.Find(kPlayer), nullptr);
    ASSERT_NE(roster.Find(kNpc), nullptr);
    EXPECT_EQ(roster.Find(kNpc)->ledger.state(), c.State(kNpc));
    ASSERT_EQ(dropped.size(), 1u);
    auto expected = kGround;
    expected.x_mm = place[0];
    expected.y_mm = place[1];
    expected.z_mm = place[2];
    expected.flags = 0; // It has to fall and settle again.
    EXPECT_EQ(dropped.front(), expected);
    ASSERT_EQ(custody.size(), 1u);
    EXPECT_NE(custody.front().object.key, kParcel);

    // The bystander's departure moves no item.
    custody = Custody(c);
    roster = c.registry;
    dropped.clear();
    ASSERT_TRUE(RemoveBodyOwner(*c.profile, kNpc, roster, custody, dropped));
    EXPECT_TRUE(dropped.empty());
    EXPECT_EQ(custody, Custody(c));
    EXPECT_EQ(roster.Find(kPlayer)->ledger.state(), c.State());

    // An unknown body changes nothing.
    ASSERT_FALSE(RemoveBodyOwner(*c.profile, kNpc, roster, custody, dropped));
    EXPECT_TRUE(dropped.empty());
}

// A carried body that leaves empties the hands of its holder.
TEST(HeldObjectCustody, RemovedCargoFreesHands) {
    Course c;
    c.Tick({Action(1, verbs::kGrab, kParcel)});
    auto hands = c.Hands();
    hands.object = kNpc;
    auto state = c.State();
    ASSERT_TRUE(BodyHands::Write(*c.profile, hands, state));
    auto roster = c.registry;
    roster.Find(kPlayer)->ledger = IntentLedger(state, c.profile->verbs);
    auto custody = Custody(c);
    for (auto& held : custody)
        if (held.object.key == kParcel) {
            held.object.key = kNpc;
            held.retained.reset();
        }

    std::vector<GroundObject> dropped;
    ASSERT_TRUE(RemoveBodyOwner(*c.profile, kNpc, roster, custody, dropped));
    EXPECT_TRUE(dropped.empty());
    EXPECT_EQ(custody.size(), 1u);
    HandState after;
    ASSERT_TRUE(BodyHands::Read(*c.profile, roster.Find(kPlayer)->ledger.state(), after));
    EXPECT_EQ(after, HandState{});
}

// A reconnect resets the input of the body. What it carries stays in its hands.
TEST(HeldObjectCustody, ResetHolderKeepsItem) {
    Course c;
    auto start = c.State();
    start.session_epoch = start.control_epoch = 3; // 0 would mean "the same session"
    c.registry.Find(kPlayer)->ledger = IntentLedger(start, c.profile->verbs);
    c.Tick({Action(5, verbs::kGrab, kParcel)});
    c.Queue({Address(6, HandVerb::Drop, 5)}); // Sealed before the reset, so it must not run.
    auto& entry = *c.registry.Find(kPlayer);  // a tick replaces the registry
    const auto before = entry.ledger.state();
    ASSERT_FALSE(entry.ledger.pending_commands().empty());
    ASSERT_FALSE(ResetBodyInput(entry, *c.profile, before.session_epoch));
    ASSERT_TRUE(ResetBodyInput(entry, *c.profile, before.session_epoch + 1));

    auto expected = before;
    expected.session_epoch = before.session_epoch + 1;
    expected.control_epoch = 1;
    expected.ledger = {};
    // Presses count from 1 again, and so does the one that the hands name.
    auto hands = c.Hands();
    hands.grab = kHeldBeforeFirstPress;
    ASSERT_TRUE(BodyHands::Write(*c.profile, hands, expected));
    EXPECT_EQ(entry.ledger.state(), expected);
    EXPECT_TRUE(entry.ledger.pending_commands().empty());
    EXPECT_EQ(c.Hands().object, kParcel);
    EXPECT_EQ(c.Item().parent, kPlayer);

    // Without a new command the item stays where it is.
    ASSERT_EQ(c.Run().status, StepStatus::Published);
    EXPECT_EQ(c.Hands().object, kParcel);
    EXPECT_TRUE(c.graph.ground.empty());
}

// The first press after either kind of reset lets go. A press sealed before it stays refused.
TEST(HeldObjectCustody, FirstPressAfterAResetLetsGo) {
    for (const bool new_session : {true, false}) {
        SCOPED_TRACE(new_session ? "new session" : "same session");
        Course c;
        auto start = c.State();
        start.session_epoch = start.control_epoch = 3;
        c.registry.Find(kPlayer)->ledger = IntentLedger(start, c.profile->verbs);
        c.Tick({Action(5, verbs::kGrab, kParcel)});
        ASSERT_EQ(c.Hands().grab, 5u);
        auto& entry = *c.registry.Find(kPlayer);

        const auto drop = [&](std::uint32_t sequence, std::uint32_t named) {
            BodyIntentV1 command;
            command.key = kPlayer;
            command.session_epoch = c.State().session_epoch;
            command.control_epoch = c.State().control_epoch;
            command.tick = c.State().tick + 1;
            command.command_sequence = 1;
            command.edges = {Address(sequence, HandVerb::Drop, named)};
            return command;
        };
        const auto old = drop(6, 5);
        const auto forged = drop(1, 1); // names what the reset is about to call press 1
        ASSERT_TRUE(ResetBodyInput(entry, *c.profile, new_session ? 4 : 0));
        EXPECT_EQ(entry.ledger.Admit(old).status, AdmitStatus::WrongEpoch);
        EXPECT_EQ(entry.ledger.Admit(forged).status, AdmitStatus::WrongEpoch);
        ASSERT_EQ(c.Run().status, StepStatus::Published);
        ASSERT_EQ(c.Hands().object, kParcel);

        c.Tick({Address(1, HandVerb::Drop, c.Hands().grab)});
        for (int i = 0; i < 3 && c.Hands().object.valid(); ++i)
            ASSERT_EQ(c.Run().status, StepStatus::Published);
        EXPECT_EQ(c.Hands(), HandState{});
    }
}

// A throw that is being charged ends with the connection, and the item stays in the hands.
TEST(HeldObjectCustody, AResetEndsAChargedThrow) {
    Course c;
    c.Tick({Action(1, verbs::kGrab, kParcel)});
    c.Tick({Action(2, verbs::kThrow)});
    ASSERT_NE(c.Hands().charge, 0u);
    ASSERT_TRUE(ResetBodyInput(*c.registry.Find(kPlayer), *c.profile, 0));
    EXPECT_EQ(c.Hands().object, kParcel);
    EXPECT_EQ(c.Hands().charge, 0u);
    EXPECT_EQ(c.Hands().ticks, 0);
    ASSERT_EQ(c.Run().status, StepStatus::Published);
    EXPECT_EQ(c.Hands().object, kParcel);
}

TEST(HeldObjectCustody, Transfer) {
    CheckRotation();
    CheckWall();
    CheckCoverageAndCounts();
    CheckDrop(true);
    CheckDrop(false);
    CheckMovingOccupant();
    CheckUnsupportedDrop();
    CheckThrowReplay();
}

// Two terrain faces from `a`, spanned by `p` and `q`, with the normal p x q upwards.
void AddGround(CandidateSet& scene, std::uint16_t cell, Vec3i a, Vec3i p, Vec3i q) {
    WorkBudget budget;
    for (std::uint8_t i = 0; i < 2; ++i) {
        SweepCandidate face;
        face.kind = face.target.kind = CandidateKind::Triangle;
        face.priority = Obstruction::Terrain;
        face.target.geometry = {.kind = GeometryKind::TerrainFace,
                                .face = i,
                                .cell = cell,
                                .generation = 1,
                                .subshape = 0,
                                .primary = 7};
        const auto from = i ? a + p + q : a;
        face.origin_mm = {from.x, from.y, from.z};
        face.p = i ? Vec3i{-p.x, -p.y, -p.z} : p;
        face.q = i ? Vec3i{-q.x, -q.y, -q.z} : q;
        ASSERT_EQ(AddCandidate(scene, face, budget), SweepFault::None);
    }
}

// A lying capsule of 40 mm radius, or a ball when `half` is 0, let go 500 mm up.
constexpr std::int64_t kItemRadius = 40;
HeldPath PutDown(CandidateSet scene, std::int64_t half) {
    FinalizeCandidates(scene);
    GripBinding grip;
    grip.solids.count = 1;
    grip.solids.shapes[0].a = {-half, 0, 0};
    grip.solids.shapes[0].b = {half, 0, 0};
    grip.solids.shapes[0].radius = kItemRadius;
    HeldPath path;
    path.pose.position_mm = {0, 500, 0};
    WorkBudget budget;
    HeldWork work;
    EXPECT_EQ(PlaceHeld(grip, scene, budget, work, path), SweepFault::None);
    return path;
}

// An item must neither hang nor sink. It may hang by the contact gap that every body keeps, and
// sink by the one millimetre to which distances are rounded.
constexpr double kMostGapMm = static_cast<double>(kContactGapMm);
constexpr double kMostOverlapMm = 1.0;
void ExpectAtRest(double gap_mm) {
    EXPECT_LE(gap_mm, kMostGapMm) << "the item hangs";
    EXPECT_GE(gap_mm, -kMostOverlapMm) << "the item is in the ground";
}

TEST(HeldObjectCustody, APutDownItemNeitherHangsNorSinks) {
    constexpr Vec3i kEast{4000, 0, 0};
    constexpr Vec3i kNorth{0, 0, 4000};
    for (const std::int64_t step : {0, 3, 6, 9, 12, 30}) {
        SCOPED_TRACE(step);
        // Its other end lies over ground that is this much higher.
        CandidateSet ground;
        AddGround(ground, 1, {-2000, 0, -2000}, kNorth, kEast);
        // Ground out of reach has no part in it.
        AddGround(ground, 3, {3000, 0, -2000}, kNorth, kEast);
        if (step)
            AddGround(ground, 2, {50, step, -2000}, kNorth, kEast);
        const auto on_ground = PutDown(ground, 150);
        ASSERT_TRUE(on_ground.clear());
        ExpectAtRest(static_cast<double>(on_ground.pose.position_mm[1] - kItemRadius - step));

        // It lies on a solid thing of this height.
        CandidateSet solid;
        WorkBudget budget;
        ASSERT_EQ(AddCandidate(solid, Box(1, {0, step - 500, 0}, {2000, 500, 2000}), budget),
                  SweepFault::None);
        const auto on_solid = PutDown(solid, 150);
        ASSERT_TRUE(on_solid.clear());
        ExpectAtRest(static_cast<double>(on_solid.pose.position_mm[1] - kItemRadius - step));

        // A solid thing under one end only would carry it at a tilt. The hand keeps it.
        if (step) {
            CandidateSet mixed;
            AddGround(mixed, 1, {-2000, 0, -2000}, kNorth, kEast);
            ASSERT_EQ(AddCandidate(mixed, Box(1, {550, step - 500, 0}, {500, 500, 500}), budget),
                      SweepFault::None);
            EXPECT_FALSE(PutDown(mixed, 150).clear());
        }
    }
}

TEST(HeldObjectCustody, APutDownItemRestsOnSlopesAndInFolds) {
    for (const std::int64_t rise : {100, 577, 800, 990}) {
        SCOPED_TRACE(rise);
        const double cosine = 1000.0 / std::hypot(1000.0, static_cast<double>(rise));
        const auto gap = [&](const HeldPath& path) {
            return static_cast<double>(path.pose.position_mm[1]) * cosine -
                   static_cast<double>(kItemRadius);
        };
        CandidateSet slope;
        AddGround(slope, 1, {-2000, -2 * rise, -2000}, {0, 4 * rise, 4000}, {4000, 0, 0});
        const auto on_slope = PutDown(slope, 0);
        ASSERT_TRUE(on_slope.clear());
        ExpectAtRest(gap(on_slope));

        // Two slopes that meet below it. Both carry it.
        CandidateSet fold;
        AddGround(fold, 1, {-2000, 0, 0}, {0, 2 * rise, 2000}, {4000, 0, 0});
        AddGround(fold, 2, {-2000, 2 * rise, -2000}, {0, -2 * rise, 2000}, {4000, 0, 0});
        const auto in_fold = PutDown(fold, 0);
        ASSERT_TRUE(in_fold.clear());
        ExpectAtRest(gap(in_fold));
    }
}
} // namespace
