#pragma once

#include "luminumbra_common/ai/BodyWish.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/game/BodyItemProfile.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace aim_fixture {
using namespace luminumbra::body;
using namespace luminumbra::game;
namespace ai = luminumbra::ai;

inline constexpr BodyKey kOwner{BodyKind::Creature, 17, 1};
inline constexpr BodyKey kOther{BodyKind::Avatar, 23, 1};
inline constexpr BodyKey kItem{BodyKind::Other, 47, 3};
inline constexpr auto kType = ItemTypeId("marker");
inline constexpr std::uint64_t kSeed = 41;
inline constexpr auto kRig = "A6.2/eye1700/arm@150,1350,0/450+450/grip600/r40/sight30,1680,90";

inline RigGeometry Rig() {
    RigGeometry rig;
    rig.capabilities = kCapView | kCapBipedGait | kCapItemUse;
    rig.envelope = {1800000, 150000, 350000};
    rig.roles.resize(5);
    for (std::size_t i = 0; i < rig.roles.size(); ++i) {
        auto& role = rig.roles[i];
        role.id = "role" + std::to_string(i);
        role.parent = i == 0 ? -1 : i < 3 ? 0 : static_cast<std::int16_t>(i - 1);
    }
    rig.viewOrigin = {0, 1700000, 0};
    rig.roles[1].local.position = rig.viewOrigin;
    rig.eyeRoles = {1};
    rig.roles[2].local.position = {150000, 1350000, 0};
    rig.roles[3].local.position.z = rig.roles[4].local.position.z = 450000;
    auto& arm = rig.chains.emplace_back();
    arm.id = "arm";
    arm.roles = {2, 3, 4};
    arm.effector = 4;
    arm.reach = 900000;
    arm.pole.y = -kRigUnit;
    rig.sockets.push_back(
        {"handle", SocketKind::Grip, 2, {{0, 0, 600000}, {}}, kOccupantItem, 0, 600000});
    rig.sockets.push_back(
        {"optic", SocketKind::Sight, 2, {{-120000, 330000, 90000}, {}}, kOccupantItem});
    RigShape ball;
    ball.role = 2;
    ball.kind = ShapeKind::Sphere;
    ball.local.position.z = 600000;
    ball.dimensions.x = 40000;
    rig.heldShapes.push_back({0, ball});
    for (const int h : {1800, 1200, 600}) {
        RigShape shape;
        shape.local.position.y = h * 500;
        shape.dimensions = {150000, h * 500 - 150000, 0};
        rig.stances.push_back({std::to_string(h), {shape}});
    }
    return rig;
}

inline std::shared_ptr<const BodyProfile> Profile(const RigGeometry& rig,
                                                  std::string_view motion = "balanced",
                                                  bool assist = true,
                                                  std::string_view restriction = {}) {
    const auto pin = Sha256Hex(kRig);
    const std::string json =
        R"({"schema":"luminumbra.body_profile.v1","id":"handling","revision":1,
        "rig":{"plan":"biped","authority":")" +
        pin + R"("},
        "physical":{"mass_g":80000,"media":["ground"],"materials":[1]},
        "features":[{"id":"hands","module":19,"api":{"major":1,"minor":0},
        "phase":"constraint","state":{"schema":1,"bytes":28},"queries":16,"events":1,
        "sockets":["handle"],"capabilities":["item_use"],"writes":["constraint"],
        "verbs":["handling.grab","handling.use","module"]},
        {"id":"ads","module":20,"api":{"major":1,"minor":0},
        "phase":"constraint","state":{"schema":1,"bytes":55},"queries":2,"events":1,
        "sockets":["optic"],"writes":["constraint"]},
        {"id":"stamina","module":21,"api":{"major":1,"minor":0},"phase":"cost"},
        {"id":"motion.)" +
        std::string(motion) + R"(","module":42,"api":{"major":1,"minor":0},
        "state":{"schema":1,"bytes":52},"phase":"motion","queries":8,
        "writes":["root","posture","gait","camera","cost"]})" +
        (assist ? R"(,{"id":"aim_assist","module":22,"api":{"major":1,"minor":0},
         "phase":"constraint","queries":8,"writes":["constraint"]})"
                : "") +
        "]}";
    ProfileInputs inputs;
    inputs.profile = json;
    inputs.rig = &rig;
    inputs.rig_authority = pin;
    inputs.server = restriction;
    ProfileError error;
    std::shared_ptr<const BodyProfile> profile;
    if (!CompileBodyProfile(inputs, profile, error))
        throw std::runtime_error(error.rule + " " + error.message);
    return profile;
}

inline SweepCandidate Box(std::uint32_t id, Vec3i at, Vec3i half) {
    SweepCandidate box;
    box.kind = box.target.kind = CandidateKind::Box;
    box.target.geometry = detail::SolidId({id, 1, 0}, 0);
    box.priority = Obstruction::Solid;
    box.origin_mm = {at.x, at.y, at.z};
    box.half_mm = half;
    return box;
}

inline BodyEdge Use() {
    BodyEdge edge;
    edge.verb_namespace = verbs::kHandling;
    edge.verb = verbs::kUse;
    return edge;
}

struct Course {
    RigGeometry rig = Rig();
    std::shared_ptr<const BodyProfile> profile = Profile(rig);
    BipedStances stances;
    ItemCatalogue catalogue;
    BodyItemProfile item{kType, {0, {}, 2000, 80000000}, 1};
    std::shared_ptr<const AimItem> compiled;
    BodyRegistry registry;
    BodyCustody custody;
    CustodyReport report;
    std::vector<AimSample> samples;
    std::vector<SweepCandidate> world{Box(1, {0, -500, 0}, {10000, 500, 10000}),
                                      Box(2, {-4000, 500, 0}, {5, 500, 500})};
    CustodyInputs inputs{{*profile, rig, stances, {}, {}, {}, {}}, catalogue};
    IntentCapture capture{kOwner, 2, 3, profile->verbs};
    ai::BodyWishSource source{kOwner};
    std::vector<AimTarget> targets;
    AssistPermission policy;
    std::uint64_t seed = kSeed;
    std::uint64_t commands = kSeed;
    std::uint64_t publications = kSeed;
    std::uint64_t geometry = kSeed;
    bool reversed;

    explicit Course(bool reverse = false,
                    std::uint16_t stamina = 10000,
                    std::uint32_t mass = 2000,
                    AimTuning tuning = {})
        : reversed(reverse) {
        std::string error;
        if (!ItemCatalogue::parse(
                R"({"schema":"luminumbra.game.items.v1","items":[{"id":"marker",)"
                R"("mass_g":2000,"volume_ml":1000,"despawn_after":900,"payload":42}]})"
                "\n",
                catalogue,
                error))
            throw std::runtime_error(error);
        item.grip.mass_g = mass;
        item.tuning = tuning;
        compiled = CompileBodyItemProfile(item, catalogue, *profile, rig);
        if (!compiled || CompileStances(rig, stances) != SweepFault::None)
            throw std::runtime_error("item or stance admission");
        source.profile = profile;
        for (const auto key : {reverse ? kOwner : kOther, reverse ? kOther : kOwner}) {
            BodyState state;
            state.key = key;
            state.session_epoch = 2;
            state.control_epoch = 3;
            state.stamina = stamina;
            state.position_mm[0] = key == kOwner ? 0 : -2000;
            state.support.kind = SupportKind::Rigid;
            state.support.support_id = TargetDigest(world.front().target);
            BodyEntry entry(state, stances.sets[0]);
            entry.ledger = IntentLedger(state, profile->verbs);
            if (!registry.Add(std::move(entry)))
                throw std::runtime_error("invalid owner");
        }
        CarryObject object;
        object.key = kItem;
        object.grip = item.grip;
        object.type = kType;
        custody.objects.push_back(object);
        if (!custody.ground.insert({47, kType, 150, 1350, 600, 1, 0, 900, 42, 1}))
            throw std::runtime_error("bad ground record");
    }
    const BodyState& State() const {
        return registry.Find(kOwner)->ledger.state();
    }
    BodyIntentV1 Queue(PollInput poll, bool npc = false) {
        if (!State().tick) {
            auto grab = Use();
            grab.verb = verbs::kGrab;
            grab.target = kItem;
            poll.edges.insert(poll.edges.begin(), grab);
        }
        auto& entry = *registry.Find(kOwner);
        BodyIntentV1 command;
        if (npc) {
            source.requests = poll;
            if (!ai::SubmitBodyWish(source, 0, 0, false, nullptr, entry))
                throw std::runtime_error("AI seal");
            command = source.sealed;
        } else {
            if (!capture.Capture(poll).refused.empty())
                throw std::runtime_error("capture refused");
            command = capture.Seal(State().tick + 1, 1).commands.at(0);
        }
        std::vector<std::uint8_t> bytes;
        if (!EncodeIntent(command, bytes).ok() || !DecodeIntent(bytes, command).ok())
            throw std::runtime_error("command codec");
        detail::fold(commands, HashBytes(bytes));
        if (!npc && entry.ledger.Admit(command).status != AdmitStatus::Accepted)
            throw std::runtime_error("admission refused");
        return command;
    }
    BodyStepResult Run(std::span<const std::uint32_t> confirmations = {}) {
        auto scene = world;
        if (reversed)
            std::reverse(scene.begin(), scene.end());
        inputs.obstacles = scene;
        const AimRequest request{kOwner, policy.opt_in, confirmations};
        const AimInputs aim{*compiled, seed, {&request, 1}, policy.server, policy.mode, targets};
        auto step = StepItemAim(registry, State().tick + 1, inputs, custody, report, aim, samples);
        inputs.obstacles = {};
        if (step.status == StepStatus::Published) {
            detail::fold(publications, HashPublications(step.published));
            detail::fold(publications, HashVisits(step.visits));
            for (const auto& box : world) {
                detail::fold(geometry, TargetDigest(box.target));
                for (auto v : box.origin_mm)
                    detail::fold(geometry, static_cast<std::uint64_t>(v));
                for (auto v : {box.half_mm.x, box.half_mm.y, box.half_mm.z})
                    detail::fold(geometry, static_cast<std::uint64_t>(v));
            }
        }
        return step;
    }
    AimSample
    Tick(PollInput poll, std::span<const std::uint32_t> confirmations = {}, bool npc = false) {
        Queue(std::move(poll), npc);
        const auto step = Run(confirmations);
        if (step.status != StepStatus::Published || samples.size() != 2 ||
            samples.back().owner != kOwner)
            throw std::runtime_error("step " + std::to_string(step.tick) + " " +
                                     std::string(SweepFaultName(step.fault)));
        return samples.back();
    }
};
} // namespace aim_fixture
