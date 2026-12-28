#include "core/scenarios/BodyViewStage.h"

#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/body/MediumView.h"
#include "luminumbra_common/game/BipedRoster.h"
#include "rendering/Camera.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>

namespace Luminumbra::Client::ScenarioHarness {
namespace {
using namespace luminumbra::body;
namespace anim = luminumbra::animation;
using anim::BodyQuat;
using anim::BodyVec3;
using luminumbra::game::BipedPolicy;

// --- generated rig ---

enum Joint : std::uint8_t {
    kBase,
    kPelvis,
    kChest,
    kHead,
    kArm,            // upper arm, forearm, hand for +x, then the same for -x
    kLeg = kArm + 6, // thigh, shin, foot for +x, then the same for -x
    kProp = kLeg + 6,
    kJoints
};

struct Bind {
    const char* name;
    int parent;
    glm::vec3 at; // model space; every bind rotation is the identity
};
// The head joint sits on the shipped rig's view origin. Knees are bent at bind
// so a planted foot can travel under the hip without overreaching.
const std::array<Bind, kJoints> kBind{{{"body_base", -1, {0, 0, 0}},
                                       {"body_pelvis", kBase, {0, .92f, 0}},
                                       {"body_chest", kPelvis, {0, 1.15f, 0}},
                                       {"body_head", kChest, {0, 1.7f, .09f}},
                                       {"body_upper_arm_a", kChest, {.2f, 1.45f, 0}},
                                       {"body_forearm_a", kArm, {.25f, 1.18f, -.05f}},
                                       {"body_hand_a", kArm + 1, {.25f, .93f, .05f}},
                                       {"body_upper_arm_b", kChest, {-.2f, 1.45f, 0}},
                                       {"body_forearm_b", kArm + 3, {-.25f, 1.18f, -.05f}},
                                       {"body_hand_b", kArm + 4, {-.25f, .93f, .05f}},
                                       {"body_thigh_a", kPelvis, {.1f, .92f, 0}},
                                       {"body_shin_a", kLeg, {.1f, .5f, .211f}},
                                       {"body_foot_a", kLeg + 1, {.1f, .08f, 0}},
                                       {"body_thigh_b", kPelvis, {-.1f, .92f, 0}},
                                       {"body_shin_b", kLeg + 3, {-.1f, .5f, .211f}},
                                       {"body_foot_b", kLeg + 4, {-.1f, .08f, 0}},
                                       {"body_prop", kChest, {0, 1.3f, 0}}}};
constexpr float kAnkle = .08f;
constexpr float kLegReach = .94f; // thigh plus shin
constexpr float kHipHeight = .92f;

struct Builder {
    std::vector<anim::SkinnedVertexData> vertices;
    std::vector<std::uint32_t> indices;

    // A box along `from` to `to`, fully weighted to one joint.
    void Limb(glm::vec3 from, glm::vec3 to, glm::vec2 half, std::uint8_t joint) {
        const auto along = glm::normalize(to - from);
        const auto side = glm::normalize(
            glm::cross(along, std::abs(along.z) > .9f ? glm::vec3(0, 1, 0) : glm::vec3(0, 0, 1)));
        Box((from + to) * .5f,
            {side * half.x,
             along * (glm::length(to - from) * .5f),
             glm::cross(side, along) * half.y},
            joint);
    }
    void Box(glm::vec3 center, const std::array<glm::vec3, 3>& axes, std::uint8_t joint) {
        for (int face = 0; face < 6; ++face) {
            const auto axis = static_cast<std::size_t>(face / 2);
            const float sign = face % 2 ? -1.0f : 1.0f;
            const auto normal = axes[axis] * sign;
            const auto u = axes[(axis + 1) % 3] * sign;
            const auto v = axes[(axis + 2) % 3];
            const auto base = static_cast<std::uint32_t>(vertices.size());
            for (const auto& corner : {glm::vec2(-1, -1), {1, -1}, {1, 1}, {-1, 1}}) {
                anim::SkinnedVertexData vertex{};
                const auto at = center + normal + u * corner.x + v * corner.y;
                std::copy_n(glm::value_ptr(at), 3, vertex.pos);
                std::copy_n(glm::value_ptr(glm::normalize(normal)), 3, vertex.norm);
                vertex.uv[0] = corner.x * .5f + .5f;
                vertex.uv[1] = corner.y * .5f + .5f;
                vertex.joints[0] = joint;
                vertex.weights[0] = 255;
                vertices.push_back(vertex);
            }
            for (const std::uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u})
                indices.push_back(base + i);
        }
    }
};

// Head first, so the interior range is known; then the parts a coarser level drops.
Builder BodyMesh(int level) {
    Builder mesh;
    const auto at = [](int joint) {
        return kBind[static_cast<std::size_t>(joint)].at;
    };
    mesh.Limb({0, 1.58f, .02f}, {0, 1.82f, .02f}, {.08f, .1f}, kHead);
    mesh.Limb({0, .88f, 0}, {0, 1.15f, 0}, {.15f, .1f}, kPelvis);
    mesh.Limb({0, 1.15f, 0}, {0, 1.52f, 0}, {.19f, .11f}, kChest);
    for (const int arm : {kArm + 0, kArm + 3}) {
        const auto joint = static_cast<std::uint8_t>(arm);
        mesh.Limb(at(arm), at(arm + 1), {.045f, .045f}, joint);
        mesh.Limb(at(arm + 1), at(arm + 2), {.04f, .04f}, static_cast<std::uint8_t>(joint + 1));
        if (level < 2)
            mesh.Limb(at(arm + 2) + glm::vec3(0, .04f, 0),
                      at(arm + 2) - glm::vec3(0, .07f, 0),
                      {.045f, .03f},
                      static_cast<std::uint8_t>(joint + 2));
    }
    for (const int leg : {kLeg + 0, kLeg + 3}) {
        const auto joint = static_cast<std::uint8_t>(leg);
        mesh.Limb(at(leg), at(leg + 1), {.075f, .075f}, joint);
        mesh.Limb(at(leg + 1), at(leg + 2), {.055f, .055f}, static_cast<std::uint8_t>(joint + 1));
        mesh.Limb(at(leg + 2) + glm::vec3(0, -.04f, -.08f),
                  at(leg + 2) + glm::vec3(0, -.04f, .18f),
                  {.05f, .04f},
                  static_cast<std::uint8_t>(joint + 2));
    }
    if (level < 3)
        mesh.Box(
            at(kProp), {glm::vec3(.12f, 0, 0), glm::vec3(0, .1f, 0), glm::vec3(0, 0, .12f)}, kProp);
    return mesh;
}
constexpr Rendering::BodyIndexRange kHeadRange{0, 36};

template<class T>
void Put(std::ostream& out, const std::vector<T>& values) {
    out.write(reinterpret_cast<const char*>(values.data()),
              static_cast<std::streamsize>(values.size() * sizeof(T)));
}

bool WriteMesh(const std::filesystem::path& path,
               const Builder& mesh,
               const std::vector<anim::Lms2Joint>& joints,
               const std::vector<Builder>& levels = {}) {
    anim::Lms2Header header{};
    header.version = levels.empty() ? anim::kLms2Version : anim::kLms2LodVersion;
    header.vertexCount = static_cast<std::uint32_t>(mesh.vertices.size());
    header.indexCount = static_cast<std::uint32_t>(mesh.indices.size());
    header.jointCount = static_cast<std::uint32_t>(joints.size());
    float reach = 0;
    for (const auto& vertex : mesh.vertices)
        reach = std::max(reach, glm::length(glm::make_vec3(vertex.pos)));
    header.boundingSphere[3] = reach;
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    Put(out, mesh.vertices);
    Put(out, mesh.indices);
    Put(out, joints);
    if (!levels.empty()) {
        std::vector<std::uint32_t> slots(joints.size());
        for (std::size_t i = 0; i < slots.size(); ++i)
            slots[i] = static_cast<std::uint32_t>(i);
        Put(out, std::vector<std::uint32_t>{0, static_cast<std::uint32_t>(levels.size() + 1)});
        for (const auto& level : levels) {
            Put(out,
                std::vector<std::uint32_t>{header.jointCount,
                                           static_cast<std::uint32_t>(level.vertices.size()),
                                           static_cast<std::uint32_t>(level.indices.size())});
            Put(out, slots);
            Put(out, level.vertices);
            Put(out, level.indices);
        }
    }
    out.flush();
    return static_cast<bool>(out);
}

std::vector<anim::Lms2Joint> BodyJoints() {
    std::vector<anim::Lms2Joint> joints(kJoints);
    for (std::size_t i = 0; i < joints.size(); ++i) {
        const auto& bind = kBind[i];
        joints[i].nameHash = anim::HashJointName(bind.name);
        joints[i].parentIndex = bind.parent;
        const auto parent =
            bind.parent < 0 ? glm::vec3(0) : kBind[static_cast<std::size_t>(bind.parent)].at;
        for (int axis = 0; axis < 3; ++axis) {
            joints[i].localTranslation[axis] = bind.at[axis] - parent[axis];
            joints[i].inverseBind[12 + axis] = -bind.at[axis];
        }
    }
    return joints;
}

// --- pose ---

enum class Hold {
    Nothing,
    Carry,
    Sights
};

BodyVec3 ToArray(glm::vec3 v) {
    return {v.x, v.y, v.z};
}

void Turn(anim::Pose& pose, int joint, const BodyQuat& rotation) {
    std::copy_n(rotation.data(), 4, pose.joints[static_cast<std::size_t>(joint)].rotation);
}

BodyQuat Pitch(float degrees) {
    return anim::BodyQuatAxisAngle({1, 0, 0}, glm::radians(degrees));
}

// Undo the parent's rotation, so a foot lies flat and a head looks level.
void Level(const anim::Skeleton& skeleton, anim::Pose& pose, int joint) {
    anim::BodyModelPose model;
    anim::ComputeBodyModelPose(skeleton, pose, model);
    const auto parent = skeleton.joints[static_cast<std::size_t>(joint)].parentIndex;
    Turn(pose, joint, anim::BodyQuatConjugate(model.rotation[static_cast<std::size_t>(parent)]));
}

anim::BodyChainGoal Chain(anim::BodyConstraintKind kind, int first, BodyVec3 goal, BodyVec3 pole) {
    anim::BodyChainGoal chain;
    chain.kind = kind;
    chain.joints = {first, first + 1, first + 2};
    chain.goal = goal;
    chain.pole = pole;
    return chain;
}

glm::vec3 GripOffset(int hand, Hold hold) {
    const float side = hand ? -1.0f : 1.0f;
    return hold == Hold::Sights ? glm::vec3(side * .03f, -.05f, hand ? .06f : -.08f)
                                : glm::vec3(side * .13f, 0, 0);
}

struct Posed {
    anim::Pose pose;
    bool flat = false; // lying or swimming, so the feet stand on nothing
};

// The pose of the committed state. Feet are left for the gait when it is walking.
bool PoseBody(const anim::Skeleton& skeleton,
              const BodyState& state,
              Hold hold,
              bool walking,
              Posed& out,
              std::string& error) {
    auto pose = anim::MakeBindPose(skeleton);
    const auto action = SampleActionPose(ActiveGroundAction(state), state.action_phase);
    const float torso = static_cast<float>(action.torso_pitch) / 256.0f;
    const float knee = static_cast<float>(action.knee_flexion) / 256.0f;
    const bool swimming = state.medium != 0;
    out.flat = swimming || state.posture == 2 || torso >= 60.0f;

    auto& pelvis = pose.joints[kPelvis];
    std::vector<anim::BodyChainGoal> goals;
    if (out.flat) {
        pelvis.translation[1] = swimming ? 1.2f : .16f;
        Turn(pose, kPelvis, Pitch(swimming ? 70.0f : 85.0f));
        Turn(pose, kChest, Pitch(-35.0f));
        for (const float side : {1.0f, -1.0f})
            goals.push_back(
                Chain(anim::BodyConstraintKind::Support,
                      side > 0 ? kLeg + 0 : kLeg + 3,
                      {side * .1f, pelvis.translation[1] - (swimming ? .25f : .05f), -.88f},
                      {0, 1, 0}));
    } else {
        const float bent = kHipHeight - kAnkle - kLegReach * std::cos(glm::radians(knee * .5f));
        const float drop = state.posture == 1 ? .48f : std::max(0.0f, bent);
        pelvis.translation[1] -= drop;
        Turn(pose, kChest, Pitch(state.posture == 1 ? 25.0f : torso));
        if (!walking && state.support.kind != SupportKind::None)
            for (const int leg : {kLeg + 0, kLeg + 3}) {
                auto rest = kBind[static_cast<std::size_t>(leg + 2)].at;
                goals.push_back(
                    Chain(anim::BodyConstraintKind::Support, leg, ToArray(rest), {0, 0, 1}));
            }
    }

    auto& prop = pose.joints[kProp];
    const glm::vec3 held =
        hold == Hold::Sights ? glm::vec3(0, .43f, .42f) : glm::vec3(0, .1f, .36f);
    const glm::vec3 size = hold == Hold::Sights  ? glm::vec3(.12f, .25f, 1.8f)
                           : hold == Hold::Carry ? glm::vec3(1)
                                                 : glm::vec3(.01f); // tucked inside the chest
    if (hold != Hold::Nothing)
        std::copy_n(glm::value_ptr(held), 3, prop.translation);
    std::copy_n(glm::value_ptr(size), 3, prop.scale);
    if (hold != Hold::Nothing) {
        anim::BodyModelPose model;
        anim::ComputeBodyModelPose(skeleton, pose, model);
        for (int hand = 0; hand < 2; ++hand) {
            const auto offset =
                anim::BodyQuatRotate(model.rotation[kProp], ToArray(GripOffset(hand, hold)));
            const auto& at = model.position[kProp];
            goals.push_back(Chain(anim::BodyConstraintKind::Grip,
                                  kArm + 3 * hand,
                                  {at[0] + offset[0], at[1] + offset[1], at[2] + offset[2]},
                                  {hand ? -.5f : .5f, -1, 0}));
        }
    }
    std::vector<anim::BodyChainResult> solved;
    if (!goals.empty() &&
        !anim::ApplyBodyConstraints(skeleton, goals, pose, &solved, nullptr, &error))
        return false;
    for (const auto& chain : solved)
        if (chain.clamped) {
            error = "a limb cannot reach its goal";
            return false;
        }
    if (!out.flat && !walking)
        for (const int foot : {kLeg + 2, kLeg + 5})
            Level(skeleton, pose, foot);
    Level(skeleton, pose, kHead);
    out.pose = std::move(pose);
    return true;
}

glm::mat4 ModelMatrix(glm::vec3 at, std::int32_t yaw) {
    return glm::rotate(glm::translate(glm::mat4(1), at),
                       glm::radians(static_cast<float>(yaw) / 256.0f),
                       glm::vec3(0, 1, 0));
}

// Where a bind-space point is drawn by a palette.
glm::vec3
Drawn(const std::vector<float>& palette, const glm::mat4& model, int joint, glm::vec3 at) {
    return glm::vec3(model * glm::make_mat4(palette.data() + 16 * joint) * glm::vec4(at, 1));
}
glm::vec3 DrawnJoint(const std::vector<float>& palette, const glm::mat4& model, int joint) {
    return Drawn(palette, model, joint, kBind[static_cast<std::size_t>(joint)].at);
}
glm::vec3 DrawnSole(const std::vector<float>& palette, const glm::mat4& model, int foot) {
    const int joint = kLeg + 2 + 3 * foot;
    return Drawn(
        palette, model, joint, kBind[static_cast<std::size_t>(joint)].at - glm::vec3(0, kAnkle, 0));
}

// --- scenes ---

SweepCandidate Solid(std::uint32_t id, Vec3i at, Vec3i half) {
    SweepCandidate box;
    box.kind = box.target.kind = CandidateKind::Box;
    box.target.geometry = detail::SolidId({id, 1, 0}, 0);
    box.priority = Obstruction::Solid;
    box.origin_mm = {at.x, at.y, at.z};
    box.half_mm = half;
    return box;
}

BodyIntentV1 Forward(std::uint16_t pace = 65535) {
    BodyIntentV1 command;
    command.axes[1] = 32767;
    command.pace = pace;
    return command;
}

struct Moment {
    const BodyState& state;
    const BipedMemory& memory;
    std::uint64_t tick;
};

struct Scene {
    const char* name;
    std::function<BodyIntentV1(const BodyState&, std::uint64_t)> input;
    std::function<bool(const Moment&)> ready;
    std::vector<SweepCandidate> solids{Solid(1, {0, -500, 0}, {12000, 500, 12000})};
    Vec3i spawn{0, 2, 0};
    int look_down = 0;            // degrees
    std::optional<float> water{}; // metres above the stage origin
    Hold hold = Hold::Nothing;
    bool walk = false;
    glm::vec3 observer{3.2f, 1.5f, 2.4f}; // from the body, metres
};

// One owner stepping through the shipped policy over a scene's solids.
struct Actor {
    std::shared_ptr<const BipedPolicy> policy;
    const Scene& scene;
    Vec3i origin;
    BodyRegistry registry;
    CandidateSet cover;
    std::string commands;

    Actor(std::shared_ptr<const BipedPolicy> compiled, const Scene& from, Vec3i at)
        : policy(std::move(compiled))
        , scene(from)
        , origin(at) {
        WorkBudget work;
        for (auto solid : scene.solids) {
            solid.origin_mm = {solid.origin_mm[0] + origin.x,
                               solid.origin_mm[1] + origin.y,
                               solid.origin_mm[2] + origin.z};
            if (AddCandidate(cover, solid, work) != SweepFault::None)
                return;
        }
        FinalizeCandidates(cover);
        BodyState state;
        state.key = {BodyKind::Avatar, 17, 1};
        state.stamina = 10000;
        state.session_epoch = state.control_epoch = 1;
        const auto feet = origin + scene.spawn;
        state.position_mm = {feet.x, feet.y, feet.z};
        state.pitch = -scene.look_down * 256;
        if (scene.spawn.y == 2) {
            state.support.kind = SupportKind::Rigid;
            state.support.normal[1] = kQ15One;
        }
        BodyEntry entry(state, policy->stances.sets.at(state.posture));
        entry.profile = policy->motion;
        entry.ledger = IntentLedger(state, policy->profile->verbs);
        (void)registry.Add(std::move(entry));
    }

    [[nodiscard]] const BodyState& state() const {
        return registry.entries().front().ledger.state();
    }

    [[nodiscard]] bool Step() {
        if (registry.entries().size() != 1)
            return false;
        auto& owner = registry.entries().front();
        const auto tick = state().tick + 1;
        auto command = scene.input(state(), tick);
        command.key = state().key;
        command.session_epoch = state().session_epoch;
        command.control_epoch = state().control_epoch;
        command.tick = tick;
        command.command_sequence = static_cast<std::uint32_t>(tick);
        std::vector<std::uint8_t> bytes;
        BodyIntentV1 decoded;
        if (!EncodeIntent(command, bytes).ok() || !DecodeIntent(bytes, decoded).ok() ||
            owner.ledger.Admit(decoded).status != AdmitStatus::Accepted)
            return false;
        commands.append(bytes.begin(), bytes.end());

        const CollisionLease lease{tick + 100, tick, 7, 44};
        MediumView medium;
        medium.valid = true;
        medium.generation = lease.generation;
        medium.tick = tick;
        medium.edit_revision = lease.edit_revision;
        medium.count = 1;
        medium.samples_taken = 2;
        medium.samples[0].token = 0;
        if (scene.water)
            medium.samples[0].water = {
                FieldStatus::Present, static_cast<float>(origin.y) * .001f + *scene.water, {}};
        else
            medium.samples[0].water = {FieldStatus::Absent, -1000.0f, {}};
        medium.content_hash = HashMedium(medium);

        luminumbra::game::BipedRoster roster;
        const auto gather = [&](const PathBox&, CandidateSet& set, WorkBudget& work) {
            for (const auto& solid : cover.view())
                if (const auto fault = AddCandidate(set, solid, work); fault != SweepFault::None)
                    return fault;
            FinalizeCandidates(set);
            return SweepFault::None;
        };
        if (!roster.Add(owner, policy, {}, medium, lease, 0, gather))
            return false;
        StepHooks hooks;
        roster.Bind(hooks);
        const auto result = StepBodies(registry, tick, hooks);
        roster.End();
        return result.status == StepStatus::Published;
    }
    [[nodiscard]] glm::vec3 local() const {
        const auto& p = state().position_mm;
        return glm::vec3(static_cast<float>(p[0] - origin.x),
                         static_cast<float>(p[1] - origin.y),
                         static_cast<float>(p[2] - origin.z)) *
               .001f;
    }
};

BodyIntentV1 Pressed(std::uint8_t verb) {
    BodyIntentV1 command;
    BodyEdge edge;
    edge.sequence = 1;
    edge.verb_namespace = verbs::kCore;
    edge.verb = verb;
    command.edges.push_back(edge);
    return command;
}

std::vector<Scene> Scenes() {
    const auto idle = [](const BodyState&, std::uint64_t) {
        return BodyIntentV1{};
    };
    const auto settled = [](const Moment& now) {
        return now.tick >= 12;
    };
    std::vector<Scene> scenes;
    const auto add = [&](const char* name, auto input, auto ready) -> Scene& {
        scenes.push_back({name, input, ready});
        return scenes.back();
    };

    add(
        "stance",
        [](const BodyState&, std::uint64_t tick) {
            return tick == 2 ? Pressed(verbs::kStanceStep) : BodyIntentV1{};
        },
        [](const Moment& now) { return now.tick >= 30 && now.state.posture == 1; })
        .look_down = 50;

    auto& peek = add(
        "peek",
        [](const BodyState&, std::uint64_t) {
            BodyIntentV1 command;
            command.axes[3] = 32767;
            return command;
        },
        [](const Moment& now) { return std::abs(now.memory.pose.lean_mm()) >= 200; });
    peek.solids.push_back(Solid(2, {0, 1100, 1200}, {120, 1100, 120}));

    add("ads", idle, settled).hold = Hold::Sights;

    auto& carry = add("carry", idle, settled);
    carry.hold = Hold::Carry;
    carry.look_down = 35;

    auto& wall = add(
        "wall_stop",
        [](const BodyState&, std::uint64_t) { return Forward(); },
        [](const Moment& now) {
            return now.tick >= 30 && now.state.velocity_mm_s[2] == 0 &&
                   now.state.position_mm[2] != 0;
        });
    wall.solids.push_back(Solid(2, {0, 1200, 2700}, {1500, 1200, 200}));

    auto& climb = add(
        "traversal",
        [](const BodyState&, std::uint64_t tick) { return tick < 28 ? Forward() : BodyIntentV1{}; },
        [](const Moment& now) {
            return now.tick >= 40 && now.state.velocity_mm_s[2] == 0 &&
                   now.state.support.kind != SupportKind::None;
        });
    climb.solids.push_back(Solid(2, {0, 150, 3500}, {1500, 150, 2000}));
    climb.look_down = 50;

    auto& walk = add(
        "planted_feet", [](const BodyState&, std::uint64_t) { return Forward(26214); }, settled);
    walk.walk = true;
    walk.look_down = 60;
    walk.spawn.z = -8000;

    add("lod", idle, settled).observer = {20.0f, 5.0f, 22.0f};

    auto& swim = add(
        "swim",
        [](const BodyState&, std::uint64_t) { return Forward(); },
        [](const Moment& now) { return now.tick >= 45 && now.state.medium != 0; });
    swim.solids = {Solid(1, {0, -5500, 0}, {12000, 500, 12000})};
    swim.spawn = {0, -1400, -2000};
    swim.water = 0.0f;
    swim.look_down = 30;

    const auto fell = [](GroundAction action) {
        return [action](const Moment& now) {
            return ActiveGroundAction(now.state) == action && now.state.action_phase >= 1;
        };
    };
    auto& react = add("reactions", idle, fell(GroundAction::Stumble));
    react.spawn.y = 2000;
    react.look_down = 40;
    add("knockdown_proxy", idle, fell(GroundAction::Downed)).spawn.y = 4500;

    bool downed = false;
    int standing = 0;
    add("recovery", idle, [downed, standing](const Moment& now) mutable {
        const auto action = ActiveGroundAction(now.state);
        downed |= action == GroundAction::Downed;
        const bool up = action == GroundAction::None && now.state.posture == 0;
        standing = downed && up ? standing + 1 : 0;
        return standing >= 15; // the view has risen with the body
    }).spawn.y = 4500;
    scenes.back().look_down = 40;
    return scenes;
}

// Two strides of the controller's own walk, posed four times per tick.
struct Walk {
    anim::BodyGait gait;
    std::vector<anim::BodyContactEvent> contacts;
    std::array<std::optional<std::pair<std::int64_t, glm::vec3>>, 2> planted;
    float drift = 0;
    float ground = 0;
    anim::BodyGaitReport report;

    bool Run(Actor& actor, const anim::Skeleton& skeleton, anim::Pose& last, std::string& error) {
        const auto step = [&] {
            const bool ok = actor.Step();
            if (!ok)
                error = "the walk was not published";
            return ok;
        };
        for (int tick = 0; tick < 30; ++tick)
            if (!step())
                return false;
        // The stride is measured, not copied: travel per controller gait cycle.
        const auto from = actor.state().position_mm[2];
        std::int64_t turned = 0;
        std::uint16_t before = actor.state().gait_phase;
        bool wrapped = false;
        for (int tick = 0; tick < 90 && !(tick >= 45 && wrapped); ++tick) {
            if (!step())
                return false;
            const auto phase = actor.state().gait_phase;
            turned += static_cast<std::uint16_t>(phase - before);
            wrapped = phase < before;
            before = phase;
        }
        const auto travel = actor.state().position_mm[2] - from;
        if (!wrapped || turned <= 0 || travel <= 0) {
            error = "the walk has no gait";
            return false;
        }
        anim::BodyGaitConfig config;
        config.strideUm = travel * 1000 * 65536 / turned;
        config.pelvis = kPelvis;
        for (int foot = 0; foot < 2; ++foot) {
            auto& out = config.feet.emplace_back();
            const int leg = kLeg + 3 * foot;
            out.joints = {leg, leg + 1, leg + 2};
            out.phase = foot * anim::kBodyGaitCycle / 2;
            // A foot stays under the hip for at most 0.7 m of travel.
            out.stance = std::min<std::int64_t>(anim::kBodyGaitCycle * 11 / 20,
                                                700'000 * anim::kBodyGaitCycle / config.strideUm);
            auto rest = kBind[static_cast<std::size_t>(leg + 2)].at;
            out.rest = {rest.x, 0, rest.z};
            out.effectorHeight = kAnkle;
        }
        const auto sample = [&](glm::vec3 at) {
            anim::BodyGaitSample now;
            now.body.position = ToArray(at);
            return now;
        };
        auto previous = actor.local();
        if (!gait.Reset(config, sample(previous), &error))
            return false;
        while (gait.Phase() < 2 * anim::kBodyGaitCycle) {
            if (!step())
                return false;
            const auto next = actor.local();
            for (int quarter = 1; quarter <= 4; ++quarter) {
                const auto at = glm::mix(previous, next, static_cast<float>(quarter) * .25f);
                Posed posed;
                if (!PoseBody(skeleton, actor.state(), Hold::Nothing, true, posed, error) ||
                    !gait.Evaluate(skeleton, sample(at), posed.pose, report, &error))
                    return false;
                for (const int foot : {kLeg + 2, kLeg + 5})
                    Level(skeleton, posed.pose, foot);
                contacts.insert(contacts.end(), report.contacts.begin(), report.contacts.end());
                std::vector<float> palette;
                anim::ComputeJointPalette(skeleton, posed.pose, palette);
                const auto model = ModelMatrix(at, actor.state().yaw);
                Measure(palette, model);
                last = std::move(posed.pose);
            }
            previous = next;
        }
        return true;
    }

    void Measure(const std::vector<float>& palette, const glm::mat4& model) {
        for (int foot = 0; foot < 2; ++foot) {
            auto& plant = planted[static_cast<std::size_t>(foot)];
            if (!report.planted[static_cast<std::size_t>(foot)]) {
                plant.reset();
                continue;
            }
            const auto cycle =
                (report.phase - foot * anim::kBodyGaitCycle / 2) / anim::kBodyGaitCycle;
            const auto sole = DrawnSole(palette, model, foot);
            if (!plant || plant->first != cycle)
                plant = {cycle, sole};
            drift = std::max(drift, glm::distance(plant->second, sole));
            ground = std::max(ground, std::abs(sole.y));
        }
    }
};

glm::vec3 Metres(Vec3i mm) {
    return glm::vec3(static_cast<float>(mm.x), static_cast<float>(mm.y), static_cast<float>(mm.z)) *
           .001f;
}

// Height of the solid under a point, from the scene geometry alone.
float GroundUnder(const Scene& scene, glm::vec3 at) {
    float height = -1000;
    for (const auto& solid : scene.solids) {
        const auto center = Metres({solid.origin_mm[0], solid.origin_mm[1], solid.origin_mm[2]});
        const auto half = Metres(solid.half_mm);
        const float top = center.y + half.y;
        if (std::abs(at.x - center.x) <= half.x && std::abs(at.z - center.z) <= half.z &&
            top <= at.y + .1f)
            height = std::max(height, top);
    }
    return height;
}

bool Shoot(const Scene& scene,
           const std::shared_ptr<const BipedPolicy>& policy,
           const anim::Skeleton& skeleton,
           Vec3i origin,
           BodyViewShot& shot,
           std::string& error) {
    Actor actor(policy, scene, origin);
    Walk walk;
    Posed posed;
    BipedMemory memory;
    if (scene.walk) {
        if (!walk.Run(actor, skeleton, posed.pose, error))
            return false;
        shot.contacts = walk.contacts;
        // One contact per foot and half cycle, the first at phase zero.
        shot.expected_contacts =
            static_cast<std::size_t>(walk.gait.Phase() / (anim::kBodyGaitCycle / 2)) + 1;
        shot.stance_drift_m = walk.drift;
        shot.ground_error_m = walk.ground;
    }
    if (!scene.walk) {
        auto ready = scene.ready;
        bool reached = false;
        for (int tick = 0; tick < 240 && !reached; ++tick) {
            if (!actor.Step()) {
                error = "a tick was not published";
                return false;
            }
            if (!ReadBiped(*policy->profile, actor.state(), memory)) {
                error = "the motion state is unreadable";
                return false;
            }
            reached = ready({actor.state(), memory, actor.state().tick});
        }
        if (!reached) {
            error = "the scene never reached its pose";
            return false;
        }
        if (!PoseBody(skeleton, actor.state(), scene.hold, false, posed, error))
            return false;
    }
    const auto& state = actor.state();
    if (!ReadBiped(*policy->profile, state, memory)) {
        error = "the motion state is unreadable";
        return false;
    }

    // The arm roles have no joints in this mesh, as in the live session.
    anim::BodyRoleMap roles;
    for (const auto& role : policy->rig.roles) {
        roles.roleIds.push_back(role.id);
        roles.roleJoint.push_back(-1);
    }
    roles.roleJoint[0] = kBase;
    roles.roleJoint[1] = kHead;
    Rendering::BodyViewInput input{
        *policy->profile, policy->rig, roles, skeleton, posed.pose, state, memory, 1, kHeadRange};
    input.aiming = scene.hold == Hold::Sights;
    WorkBudget budget;
    shot.frame = Rendering::BuildBodyView(input, actor.cover, budget);
    if (!shot.frame) {
        error = "the body view was refused";
        return false;
    }
    shot.tick = state.tick;
    shot.input_sha256 = Sha256Hex(actor.commands);

    const auto& frame = *shot.frame;
    const auto& palette = frame.palette;
    const auto body = glm::vec3(frame.model[3]);
    const bool grounded = !posed.flat && state.support.kind != SupportKind::None;
    shot.observer = body + scene.observer;
    shot.focus = body + glm::vec3(0, posed.flat && !scene.water ? .4f : .9f, 0);
    shot.sockets.push_back({"eye", Metres(frame.eye_mm), DrawnJoint(palette, frame.model, kHead)});
    if (scene.hold != Hold::Nothing)
        for (int hand = 0; hand < 2; ++hand)
            shot.sockets.push_back({hand ? "grip_b" : "grip_a",
                                    DrawnJoint(palette, frame.model, kProp) +
                                        glm::mat3(frame.model) * GripOffset(hand, scene.hold),
                                    DrawnJoint(palette, frame.model, kArm + 2 + 3 * hand)});
    for (int foot = 0; foot < 2 && grounded; ++foot) {
        const auto index = static_cast<std::size_t>(foot);
        if (scene.walk && !walk.planted[index])
            continue;
        const auto drawn = DrawnSole(palette, frame.model, foot);
        auto expected =
            scene.walk
                ? walk.planted[index]->second + Metres(origin)
                : glm::vec3(frame.model *
                            glm::vec4(kBind[static_cast<std::size_t>(kLeg + 2 + 3 * foot)].at -
                                          glm::vec3(0, kAnkle, 0),
                                      1));
        shot.sockets.push_back({foot ? "sole_b" : "sole_a", expected, drawn});
        const auto local = drawn - Metres(origin);
        shot.ground_error_m =
            std::max(shot.ground_error_m, std::abs(local.y - GroundUnder(scene, local)));
    }
    return true;
}

glm::vec2
Project(const glm::mat4& view_projection, glm::vec3 at, int width, int height, bool& front) {
    const auto clip = view_projection * glm::vec4(at, 1);
    front = clip.w > .05f;
    return {(clip.x / clip.w * .5f + .5f) * static_cast<float>(width),
            (clip.y / clip.w * .5f + .5f) * static_cast<float>(height)};
}

} // namespace

bool BuildBodyViewStage(const std::filesystem::path& dir,
                        Vec3i origin_mm,
                        BodyViewStage& out,
                        std::string& error) {
    std::error_code failed;
    std::filesystem::create_directories(dir, failed);
    const auto policy = luminumbra::game::CompileBalancedBiped(error);
    if (!policy)
        return false;
    // The generated mesh maps the first two roles. Another rig needs another mesh.
    if (policy->rig.roles.size() < 2 || policy->rig.roles[0].id != "base" ||
        policy->rig.roles[1].id != "eye") {
        error = "the shipped rig no longer has the two roles this stage binds";
        return false;
    }
    BodyViewStage stage;
    stage.origin = Metres(origin_mm);
    const auto mesh = BodyMesh(0);
    const auto body_path = dir / "body.lmesh";
    anim::SkinnedMeshAsset loaded;
    if (!WriteMesh(body_path, mesh, BodyJoints(), {BodyMesh(1), BodyMesh(2), BodyMesh(3)}) ||
        !anim::LoadSkinnedMeshAsset(body_path.string(), loaded)) {
        error = "the generated body mesh was not written";
        return false;
    }
    stage.body_mesh = body_path.string();
    const auto skeleton = anim::BuildSkeleton(loaded);
    for (const auto& scene : Scenes()) {
        BodyViewShot shot;
        shot.name = scene.name;
        shot.joints = kJoints;
        shot.indices = static_cast<std::uint32_t>(mesh.indices.size());
        Builder solids;
        for (const auto& solid : scene.solids) {
            const auto half = Metres(solid.half_mm);
            solids.Box(Metres({solid.origin_mm[0], solid.origin_mm[1], solid.origin_mm[2]}),
                       {glm::vec3(half.x, 0, 0), glm::vec3(0, half.y, 0), glm::vec3(0, 0, half.z)},
                       0);
        }
        const auto path = dir / (shot.name + "-stage.lmesh");
        anim::Lms2Joint root{};
        root.nameHash = anim::HashJointName("stage");
        if (!WriteMesh(path, solids, {root}) ||
            !anim::LoadSkinnedMeshAsset(path.string(), loaded)) {
            error = shot.name + ": the stage mesh was not written";
            return false;
        }
        shot.stage_mesh = path.string();
        if (!Shoot(scene, policy, skeleton, origin_mm, shot, error)) {
            error = shot.name + ": " + error;
            return false;
        }
        stage.shots.push_back(std::move(shot));
    }
    out = std::move(stage);
    return true;
}

void AimBodyViewCamera(const BodyViewShot& shot, bool eye, Rendering::Camera& camera) {
    if (eye) {
        shot.frame->Apply(camera);
        return;
    }
    const auto to = glm::normalize(shot.focus - shot.observer);
    camera.Zoom = 45.0f;
    // SetBodyFrame turns from +z; a yaw of zero looks along it.
    camera.SetBodyFrame(
        shot.observer, glm::degrees(std::atan2(to.x, to.z)), glm::degrees(std::asin(to.y)), 0.0f);
}

std::string CheckBodyViewShot(const BodyViewShot& shot, int width, int height) {
    if (!shot.frame || width <= 0 || height <= 0)
        return shot.name + ": no frame";
    const auto plan =
        Rendering::PlanBodyDraw(*shot.frame, Rendering::BodyPass::Local, shot.joints, shot.indices);
    const auto shown = plan.ranges[0].count + plan.ranges[1].count;
    if (plan.palette.empty() || shown != shot.indices - shot.frame->interior.count)
        return shot.name + ": the eye image does not draw the local body";
    for (const bool eye : {true, false}) {
        Rendering::Camera camera;
        AimBodyViewCamera(shot, eye, camera);
        const auto view_projection =
            camera.GetProjectionMatrix(width, height) * camera.GetViewMatrix();
        for (const auto& socket : shot.sockets) {
            bool wanted = false, drawn = false;
            const auto a = Project(view_projection, socket.expected, width, height, wanted);
            const auto b = Project(view_projection, socket.drawn, width, height, drawn);
            if (!eye && !wanted)
                return shot.name + ": the observer does not see " + socket.name;
            if (wanted != drawn || (wanted && !(glm::distance(a, b) <= kBodyViewPixelTolerance)))
                return shot.name + ": " + socket.name + " is not on its socket";
        }
    }
    for (std::size_t i = 0; i < shot.contacts.size(); ++i)
        for (std::size_t j = 0; j < i; ++j)
            if (shot.contacts[i].foot == shot.contacts[j].foot &&
                shot.contacts[i].cycle == shot.contacts[j].cycle)
                return shot.name + ": a step made two contacts";
    if (shot.contacts.size() != shot.expected_contacts)
        return shot.name + ": the contact count is wrong";
    if (!(shot.stance_drift_m <= kBodyViewFootTolerance))
        return shot.name + ": a planted foot slides";
    if (!(shot.ground_error_m <= kBodyViewFootTolerance))
        return shot.name + ": a planted foot is off the ground";
    return {};
}

} // namespace Luminumbra::Client::ScenarioHarness
