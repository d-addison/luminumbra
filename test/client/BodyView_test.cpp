#include "player/BodyBindings.h"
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
            pad.lean = static_cast<float>(lean);
            if (forward)
                keys.active.set(
                    static_cast<std::size_t>(forward > 0 ? Action::MoveForward : Action::MoveBack));
            if (lean)
                keys.active.set(
                    static_cast<std::size_t>(lean > 0 ? Action::LeanRight : Action::LeanLeft));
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
