#include "player/BodyBindings.h"
#include "player/BodyCapture.h"
#include "player/BodyView.h"

#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "rendering/Camera.h"

#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>

#include <cmath>
#include <stdexcept>

namespace {
using namespace Luminumbra::Rendering;
using namespace luminumbra::body;
namespace anim = luminumbra::animation;

// The generated LMS2 palette uses identity inverse binds so a vertex at the
// origin of a mapped joint directly measures its submitted world position.
struct Observer {
    BodyProfile profile;
    RigGeometry rig;
    anim::Skeleton skeleton;
    anim::BodyRoleMap roles;
    anim::Pose pose;
    BodyState state;
    BipedMemory memory;
    BodyViewInput input{profile, rig, roles, skeleton, pose, state, memory, 1, {6, 3}};
    CandidateSet cover;

    explicit Observer(const char* id = "balanced") {
        profile.capabilities = kCapView;
        profile.features.emplace_back().id = std::string("motion.") + id;
        state.key = {BodyKind::Avatar, 17, 1};
        state.gait = 1;
        RigVisualBinding visual;
        const auto positions = std::to_array<glm::vec3>({{0, 0, 0},
                                                         {0, 1.65f, 0},
                                                         {-.032f, 0, .09f},
                                                         {.032f, 0, .09f},
                                                         {-.4f, 1, .2f},
                                                         {.4f, 1, .2f},
                                                         {-.2f, .1f, 0},
                                                         {.2f, .1f, 0}});
        for (std::uint16_t i = 0; i < positions.size(); ++i) {
            auto& role = rig.roles.emplace_back();
            role.id = "slot" + std::to_string(i);
            role.parent = i == 0 ? -1 : i == 2 || i == 3 ? 1 : 0;
            auto& joint = skeleton.joints.emplace_back();
            joint.parentIndex = role.parent;
            std::copy_n(glm::value_ptr(positions[i]), 3, joint.bindPose.translation);
            auto& binding = visual.bindings.emplace_back();
            binding.role = i;
            binding.joint = i;
        }
        rig.eyeRoles = {2, 3};
        if (!anim::BuildBodyRoleMap(rig, visual, positions.size(), roles))
            throw std::runtime_error("generated role map");
        pose = anim::MakeBindPose(skeleton);
    }

    void Wall(Vec3i at, Vec3i half) {
        auto& box = cover.items[0];
        cover.count = 1;
        box.target.kind = box.kind = CandidateKind::Box;
        box.target.geometry = detail::SolidId({1, 1, 0}, 0);
        box.priority = Obstruction::Solid;
        box.origin_mm = {at.x, at.y, at.z};
        box.half_mm = half;
    }
    std::shared_ptr<const BodyViewFrame> Frame() const {
        WorkBudget work;
        auto frame = BuildBodyView(input, cover, work);
        if (!frame)
            throw std::runtime_error("missing body frame");
        return frame;
    }
};

// Drive real captured input through the ledger, biped and sweeps on a level floor.
void Drive(Observer& actor, Luminumbra::Client::BodyCapture& capture, unsigned ticks) {
    actor.profile.physical.mass_g = 80000;
    auto& motion = actor.profile.features.front();
    motion.module = 42;
    motion.api_major = 1;
    motion.state_schema = kBipedSchema;
    motion.state_bytes = kBipedBytes;
    motion.queries = 8;
    motion.writes = kWriteRoot | kWritePosture | kWriteGait | kWriteCamera | kWriteCost;
    actor.rig.viewOrigin = {0, 1650000, 90000};
    for (const int height : {1800, 1200, 600}) {
        RigShape capsule;
        capsule.local.position.y = height * 500;
        capsule.dimensions = {150000, height * 500 - 150000, 0};
        actor.rig.stances.push_back({std::to_string(height), {capsule}});
    }
    BipedStances stances;
    ASSERT_EQ(CompileStances(actor.rig, stances), SweepFault::None);
    BipedModules modules{actor.profile, stances};
    BodyRegistry registry;
    actor.state.support.kind = SupportKind::Rigid;
    ASSERT_TRUE(registry.Add(BodyEntry(actor.state, stances.sets[0])));
    actor.Wall({0, -500, 0}, {5000, 500, 5000});
    StepHooks hooks;
    hooks.candidates =
        [&](const BodyKey&, const BodyState&, CandidateSet& set, WorkBudget& budget) {
            return AddCandidate(set, actor.cover.items[0], budget);
        };
    hooks.decide_modules = [&](const auto& in, auto& state, auto& decision) {
        return modules.Decide(in, state, decision);
    };
    hooks.posture = [&](const auto& in, auto& state, auto& shapes, const auto& set, auto& budget) {
        return modules.Posture(in, state, shapes, set, budget);
    };
    auto& ledger = registry.entries().front().ledger;
    for (unsigned t = 1; t <= ticks; ++t) {
        const auto command = capture.Seal({0, actor.state.key, 0, t, t});
        ASSERT_EQ(ledger.Admit(command).status, AdmitStatus::Accepted);
        ASSERT_EQ(StepBodies(registry, t, hooks).status, StepStatus::Published);
    }
    actor.state = ledger.state();
    ASSERT_TRUE(ReadBiped(actor.profile, actor.state, actor.memory));
}

void CheckPose(const BodyViewFrame& frame) {
    const auto joint = [&](std::size_t index) {
        return glm::vec3(frame.model * glm::make_mat4(frame.palette.data() + index * 16)[3]);
    };
    const auto mid = (joint(2) + joint(3)) * 500.0f;
    EXPECT_NEAR(mid.x, static_cast<double>(frame.eye_mm.x), 0.501);
    EXPECT_NEAR(mid.y, static_cast<double>(frame.eye_mm.y), 0.501);
    EXPECT_NEAR(mid.z, static_cast<double>(frame.eye_mm.z), 0.501);
    Camera camera;
    frame.Apply(camera);
    EXPECT_NEAR(camera.Position.x * 1000, static_cast<double>(frame.camera_mm.x), 0.001);
    EXPECT_NEAR(camera.Position.y * 1000, static_cast<double>(frame.camera_mm.y), 0.001);
    EXPECT_NEAR(camera.Position.z * 1000, static_cast<double>(frame.camera_mm.z), 0.001);
    const auto view = camera.GetViewMatrix();
    frame.Apply(camera);
    EXPECT_EQ(view, camera.GetViewMatrix());
    if (!frame.third_person) {
        EXPECT_EQ(frame.camera_mm, frame.eye_mm);
    }

    for (auto pass :
         {BodyPass::Local, BodyPass::Observer, BodyPass::Shadow, BodyPass::Reflection}) {
        SCOPED_TRACE(static_cast<int>(pass));
        const auto plan = PlanBodyDraw(frame, pass, 8, 18);
        ASSERT_EQ(plan.palette.data(), frame.palette.data());
        EXPECT_EQ(plan.palette.size(), 128u);
        // Two hands, interior, legs and exterior. Evaluate actual submitted indices.
        for (unsigned i = 0; i < 18; ++i) {
            unsigned draws = 0;
            for (const auto range : plan.ranges)
                if (range.first <= i && i < range.first + range.count)
                    ++draws;
            const bool hidden = pass == BodyPass::Local && !frame.third_person && i >= 6 && i < 9;
            ASSERT_EQ(draws, hidden ? 0u : 1u) << "index " << i;
        }
    }
}

void CheckHandedness(const char* preset, int yaw, bool third, int side) {
    SCOPED_TRACE(::testing::Message()
                 << preset << " yaw " << yaw << " third " << third << " side " << side);
    Observer actor(preset);
    actor.state.yaw = yaw * 256;
    Luminumbra::Client::BodyCapture capture;
    capture.OnKey(side > 0 ? GLFW_KEY_D : GLFW_KEY_A, GLFW_PRESS);
    capture.OnKey(side > 0 ? GLFW_KEY_E : GLFW_KEY_Q, GLFW_PRESS);
    ASSERT_NO_FATAL_FAILURE(Drive(actor, capture, 4));
    const auto& p = actor.state.position_mm;
    const Vec3i step{p[0], p[1], p[2]};

    // Milsim forbids a local boom. Observe its actual step and eye through
    // an allowed third-person camera without relaxing that policy.
    Observer observer(third && std::string_view(preset) == "milsim" ? "balanced" : preset);
    observer.input.third_person = observer.input.server_allows_third = third;
    observer.state.yaw = yaw * 256;
    const auto neutral = observer.Frame();
    ASSERT_EQ(neutral->third_person, third);
    Camera camera;
    neutral->Apply(camera);
    const auto vp = camera.GetProjectionMatrix(800, 600) * camera.GetViewMatrix();
    // Move a point two metres in front of the neutral eye by each measured
    // displacement. Projecting at the eye itself would divide by zero.
    const auto project = [&](Vec3i offset) {
        const auto point = neutral->eye_mm + offset;
        const auto world = glm::vec3(point.x, point.y, point.z) * .001f + camera.Front * 2.0f;
        const auto clip = vp * glm::vec4(world, 1.0f);
        EXPECT_GT(clip.w, 0.0f);
        return clip.x / clip.w;
    };
    observer.state = actor.state;
    observer.memory = actor.memory;
    const auto leaned = observer.Frame();
    ASSERT_EQ(leaned->third_person, third);
    EXPECT_EQ(leaned->eye_mm, actor.Frame()->eye_mm);
    const auto eye = leaned->eye_mm - neutral->eye_mm - step;
    const auto step_x = project(step);
    const auto eye_x = project(eye);
    const auto sign = static_cast<float>(side);
    if (yaw == 0) {
        const auto key =
            std::string(preset) + (third ? "_third" : "_first") + (side > 0 ? "_right" : "_left");
        ::testing::Test::RecordProperty(key, std::to_string(step_x) + "," + std::to_string(eye_x));
    }
    EXPECT_NEAR(project({}), 0.0f, .001f);
    EXPECT_GT(sign * step_x, 0) << "step NDC x " << step_x;
    EXPECT_GT(sign * eye_x, 0) << "lean NDC x " << eye_x;
    EXPECT_EQ(leaned->camera_mm - neutral->camera_mm - step, eye);
    Camera rolled;
    leaned->Apply(rolled);
    EXPECT_GT(sign * glm::dot(rolled.Up, camera.Right), 0);

    if (yaw == 0) {
        observer.Wall({step.x - side * 200, 1650, 0}, {5, 500, 500});
        const auto peek = observer.Frame();
        EXPECT_TRUE(peek->retracted);
        const auto partial = project(peek->eye_mm - neutral->eye_mm - step);
        EXPECT_GT(sign * partial, 0);
        EXPECT_LT(sign * partial, sign * eye_x);
        EXPECT_EQ(peek->camera_mm - leaned->camera_mm, peek->eye_mm - leaned->eye_mm);
    }
}

TEST(BipedFeelOracle, ScreenHandedness) {
    for (const auto* preset : {"balanced", "agile", "milsim"})
        for (int yaw : {0, 90, 217})
            for (bool third : {false, true})
                for (int side : {1, -1})
                    CheckHandedness(preset, yaw, third, side);
}

TEST(BipedFeelOracle, LookHandedness) {
    for (bool free : {false, true}) {
        for (int side : {1, -1}) {
            Observer actor;
            Camera before, after;
            actor.Frame()->Apply(before);
            Luminumbra::Client::BodyCapture capture;
            if (free)
                capture.OnKey(GLFW_KEY_LEFT_ALT, GLFW_PRESS);
            capture.OnLook(side * 100, 0);
            ASSERT_NO_FATAL_FAILURE(Drive(actor, capture, 1));
            actor.Frame()->Apply(after);
            EXPECT_EQ(actor.state.yaw == 0, free);
            EXPECT_GT(static_cast<float>(side) * glm::dot(after.Front, before.Right), 0);
        }
    }
}

TEST(BipedFeelOracle, Eye) {
    for (const auto* preset : {"balanced", "agile", "milsim"}) {
        SCOPED_TRACE(preset);
        Observer rig(preset);
        rig.input.root_correction = {.01f, .02f, -.01f};
        for (int tick = 0; tick < 60; ++tick) {
            SCOPED_TRACE(tick);
            rig.state.gait_phase = static_cast<std::uint16_t>((tick * 65536 + 30) / 60);
            std::vector<std::uint8_t> before, after;
            ASSERT_TRUE(EncodeState(rig.state, before).ok());
            for (bool aim : {false, true}) {
                rig.input.aiming = aim;
                const int peak = aim ? 8 : 25;
                // The network phase is quantized before sampling the signed
                // triangle. Work from its three line segments independently.
                const int gait = rig.state.gait_phase;
                const int triangle = gait <= 16384   ? gait
                                     : gait <= 49152 ? 32768 - gait
                                                     : gait - 65536;
                for (int gain : {0, 500000, 1000000}) {
                    rig.input.comfort_ppm = gain;
                    const auto frame = rig.Frame();
                    const int numerator = triangle * peak * (gain / 500000);
                    const int bob = (numerator + (numerator < 0 ? -16384 : 16384)) / 32768;
                    EXPECT_EQ(frame->eye_mm.y, 1670 + bob);
                    EXPECT_EQ(frame->eye_mm.x, 10);
                    EXPECT_EQ(frame->eye_mm.z, 80);
                    EXPECT_LE(std::abs(frame->eye_mm.y - 1670), peak);
                    CheckPose(*frame);
                }
            }
            ASSERT_TRUE(EncodeState(rig.state, after).ok());
            EXPECT_EQ(before, after);
        }

        SCOPED_TRACE("owner 17 clearance course");
        rig.input.root_correction = {};
        rig.state.gait_phase = 0;
        rig.memory.pose.lean_quarters = 1000;
        auto frame = rig.Frame();
        EXPECT_EQ(frame->eye_mm.x, 250);
        EXPECT_EQ(frame->roll, 12 * 256);
        CheckPose(*frame);
        rig.Wall({200, 1650, 0}, {5, 500, 500});
        frame = rig.Frame();
        ASSERT_LT(frame->eye_mm.x, 100) << "wall tick 5";
        EXPECT_GT(frame->eye_mm.x, 0);
        EXPECT_TRUE(frame->retracted);
        CheckPose(*frame);

        rig.memory.pose = {};
        rig.cover = {};
        rig.input.third_person = true;
        rig.input.server_allows_third = true;
        const bool permitted = std::string_view(preset) != "milsim";
        frame = rig.Frame();
        EXPECT_EQ(frame->third_person, permitted);
        EXPECT_EQ(frame->camera_mm.z, permitted ? -2910 : 90);
        CheckPose(*frame);
        rig.input.server_allows_third = false;
        frame = rig.Frame();
        ASSERT_FALSE(frame->third_person) << "permission revoked tick 7";
        EXPECT_EQ(frame->camera_mm.z, 90);
        rig.input.server_allows_third = true;
        rig.profile.policy.camera = kCameraFirstPerson;
        EXPECT_FALSE(rig.Frame()->third_person);
        rig.profile.policy.camera = kAllCameraModes;
        rig.Wall({0, 1650, -900}, {500, 500, 5});
        frame = rig.Frame();
        if (permitted) {
            EXPECT_TRUE(frame->third_person);
            EXPECT_GT(frame->camera_mm.z, -800);
            EXPECT_LT(frame->camera_mm.z, -700);
        }
        // Five millimetres of actual head clearance, one inside distance
        // slack. The boom must collapse without losing the eye frame.
        rig.Wall({0, 1650, -120}, {500, 500, 5});
        frame = rig.Frame();
        EXPECT_FALSE(frame->third_person);
        EXPECT_EQ(frame->camera_mm, frame->eye_mm);
        CheckPose(*frame);
    }
}

// A body touching a wall holds its posed head inside it. The eye must come back
// to the near side; refusing the frame would show the far side of the wall.
TEST(BipedFeelOracle, EyeStaysOnItsSideOfATouchedWall) {
    Observer rig("balanced");
    // The shipped rig carries its head ahead of the body's 150 mm radius.
    rig.pose.joints[1].translation[2] = .09f;
    const int face = 155;
    rig.Wall({0, 1650, face + 5}, {500, 500, 5});
    const auto frame = rig.Frame();
    ASSERT_TRUE(frame);
    EXPECT_TRUE(frame->retracted);
    EXPECT_LE(frame->eye_mm.z, face - 100);
    EXPECT_GE(frame->eye_mm.z, 0);
    CheckPose(*frame);
    // A wall through the body's axis leaves no clear start, so it still refuses.
    rig.Wall({0, 1650, 0}, {500, 500, 5});
    WorkBudget work;
    EXPECT_FALSE(BuildBodyView(rig.input, rig.cover, work));
}

TEST(BipedFeelOracle, MappedEye) {
    Observer rig;
    rig.state.yaw = 90 * 256;
    rig.memory.pose.look_pitch = 30 * 256;
    rig.memory.pose.look_yaw = 15 * 256;
    auto frame = rig.Frame();
    CheckPose(*frame);
    Camera camera;
    frame->Apply(camera);
    EXPECT_NEAR(camera.Front.y, .5f, .00001f);
    EXPECT_NEAR(camera.Front.x, .8365163f, .00001f);
    EXPECT_EQ(frame->eye_mm.y, 1695);
    rig.rig.eyeRoles = {2};
    rig.roles.roleJoint[2] = -1;
    auto& eye = rig.rig.roles[2];
    eye.isVirtual = true;
    eye.local.position = {0, 0, 90000};
    EXPECT_EQ(rig.Frame()->eye_mm, frame->eye_mm);
    rig.input.interior = {20, 3};
    const auto invalid = rig.Frame();
    EXPECT_EQ(PlanBodyDraw(*invalid, BodyPass::Local, 8, 18).ranges[0].count, 18u);
    EXPECT_TRUE(PlanBodyDraw(*invalid, BodyPass::Shadow, 7, 18).palette.empty());
    WorkBudget work;
    rig.Wall({0, 1650, 0}, {500, 500, 5});
    EXPECT_FALSE(BuildBodyView(rig.input, rig.cover, work));
    rig.cover = {};
    rig.rig.eyeRoles.clear();
    EXPECT_FALSE(BuildBodyView(rig.input, rig.cover, work));
}

TEST(BipedFeelOracle, GazeLimits) {
    Observer rig;
    // Add a mapped neck. Distribute 45 degrees across a head limited to 15
    // and neck limited to 20. The locomotion root must stay fixed.
    auto& joints = rig.skeleton.joints;
    anim::SkeletonJoint neck;
    neck.parentIndex = 0;
    neck.bindPose.translation[1] = 1.4f;
    joints.insert(joints.begin() + 1, neck);
    joints[2].bindPose.translation[1] = .25f;
    joints[2].parentIndex = 1;
    joints[3].parentIndex = joints[4].parentIndex = 2;
    rig.pose = anim::MakeBindPose(rig.skeleton);
    rig.rig.roles.insert(rig.rig.roles.begin() + 1, RigRole{});
    rig.rig.roles[1].parent = 0;
    rig.rig.roles[1].twistMilliDeg = 20000;
    rig.rig.roles[2].parent = 1;
    rig.rig.roles[2].twistMilliDeg = 15000;
    rig.rig.roles[3].parent = rig.rig.roles[4].parent = 2;
    rig.rig.eyeRoles = {3, 4};
    rig.roles.roleJoint.push_back(8);
    rig.input.head_role = 2;
    rig.memory.pose.look_yaw = 45 * 256;
    const auto frame = rig.Frame();
    ASSERT_EQ(frame->palette.size(), 9u * 16);
    EXPECT_FLOAT_EQ(frame->palette[0], 1.0f);
    EXPECT_NEAR(frame->palette[16], .9396926f, .00001f);
    EXPECT_NEAR(frame->palette[32], .8191520f, .00001f);
    EXPECT_EQ(frame->eye_mm.x, 52);
    EXPECT_EQ(frame->eye_mm.z, 74);
}

// The common oracle consumes these exact V1 commands. Check both device
// adapters against those bytes for every tick of each reference course.
TEST(BipedFeelOracle, DeviceCommands) {
    namespace client = Luminumbra::Client;
    using Action = client::InputAction;
    enum class Case {
        Rest,
        Walk,
        Brake,
        Sprint,
        Reverse,
        Roof,
        Lean
    };
    for (const auto run : {Case::Rest,
                           Case::Walk,
                           Case::Brake,
                           Case::Sprint,
                           Case::Reverse,
                           Case::Roof,
                           Case::Lean}) {
        for (unsigned t = 1; t <= 60; ++t) {
            SCOPED_TRACE(::testing::Message()
                         << "case " << static_cast<int>(run) << " owner 17 tick " << t);
            const int forward =
                run == Case::Rest || run == Case::Roof || (run == Case::Brake && t > 16) ? 0
                : run == Case::Reverse && t > 16                                         ? -1
                                                                                         : 1;
            // The common course starts with positive rig X (screen-left).
            const int lean = run != Case::Lean ? 0 : t <= 4 ? 1 : t <= 12 ? -1 : 0;
            BodyIntentV1 command;
            command.key = {BodyKind::Avatar, 17, 1};
            command.tick = command.command_sequence = t;
            command.axes[1] = static_cast<std::int16_t>(32767 * forward);
            command.axes[3] = static_cast<std::int16_t>(32767 * lean);
            command.pace = forward ? 65535 : 0;
            client::BodyControlSample keys;
            client::Input::GamepadFrame pad;
            pad.move_y = static_cast<float>(forward);
            pad.lean = static_cast<float>(-lean);
            if (forward)
                keys.active.set(
                    static_cast<std::size_t>(forward > 0 ? Action::MoveForward : Action::MoveBack));
            if (lean)
                keys.active.set(
                    static_cast<std::size_t>(lean > 0 ? Action::LeanLeft : Action::LeanRight));
            if (run == Case::Sprint) {
                keys.active.set(static_cast<std::size_t>(Action::Sprint));
                pad.held.set(static_cast<std::size_t>(Action::Sprint));
                command.held = kHeldSprint;
            }
            if (run == Case::Lean && (t <= 3 || (t >= 8 && t <= 10))) {
                keys.active.set(static_cast<std::size_t>(Action::FreeLook));
                pad.held.set(static_cast<std::size_t>(Action::FreeLook));
                command.held = kHeldFreeLook;
                command.look_yaw = command.look_pitch = t <= 3 ? 30 * 256 : -30 * 256;
            }
            std::vector<std::uint8_t> expected;
            ASSERT_TRUE(EncodeIntent(command, expected).ok());
            for (const auto& sample : {keys, client::BodySampleFromGamepad(pad)}) {
                auto packet = command;
                const auto axes = client::ComposeBodyMotion(sample);
                packet.axes = axes.axes;
                packet.pace = axes.pace;
                packet.held = client::ComposeBodyHeld(sample.active);
                std::vector<std::uint8_t> actual;
                ASSERT_TRUE(EncodeIntent(packet, actual).ok());
                ASSERT_EQ(actual, expected);
            }
        }
    }
}

TEST(BipedFeelOracle, LegacyCamera) {
    for (auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
        Camera legacy({1, 2, 3}, {0, 1, 0}, YAW, PITCH);
        Camera scalar(1, 2, 3, 0, 1, 0, YAW, PITCH);
        glm::vec3 position{1, 2, 3};
        float yaw = -90, pitch = 0, zoom = 45;
        for (int t = 0; t < 60; ++t) {
            const float dy = t < 30 ? 45.0f : -75.0f;
            const float scroll = t < 30 ? 2.0f : -2.0f;
            yaw += 12.0f * .1f;
            pitch = std::clamp(pitch + dy * .1f, -89.0f, 89.0f);
            zoom = std::clamp(zoom - scroll, 1.0f, 45.0f);
            const auto y = glm::radians(yaw), p = glm::radians(pitch);
            const auto front = glm::normalize(glm::vec3(cos(y) * cos(p), sin(p), sin(y) * cos(p)));
            const auto right = glm::normalize(glm::cross(front, glm::vec3(0, 1, 0)));
            const auto up = glm::normalize(glm::cross(right, front));
            const auto direction = static_cast<Camera_Movement>(t % 4);
            position += (direction == FORWARD    ? front
                         : direction == BACKWARD ? -front
                         : direction == LEFT     ? -right
                                                 : right) *
                        .125f;
            for (auto* camera : {&legacy, &scalar}) {
                camera->SelectFarWorldPlane(mode);
                camera->ProcessMouseMovement(12, dy);
                camera->ProcessMouseScroll(scroll);
                camera->ProcessKeyboard(direction, .05f);
                EXPECT_EQ(camera->GetViewMatrix(), glm::lookAt(position, position + front, up));
                EXPECT_EQ(camera->GetProjectionMatrix(800, 600),
                          glm::perspectiveRH_ZO(
                              glm::radians(zoom), 800.0f / 600.0f, FarWorldPlane(mode), .1f));
            }
        }
    }
}
} // namespace
