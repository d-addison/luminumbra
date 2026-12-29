#include "core/scenarios/BodyViewStage.h"
#include "rendering/Camera.h"

#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace Luminumbra::Client::ScenarioHarness;
using Luminumbra::Rendering::BodyPass;
using Luminumbra::Rendering::BodyViewFrame;

constexpr int kWidth = 1280, kHeight = 720;
// The view list of tools/ci/check_body_a_evidence.py, in its order.
constexpr auto kViews = std::to_array<std::string_view>({"stance",
                                                         "peek",
                                                         "ads",
                                                         "carry",
                                                         "wall_stop",
                                                         "traversal",
                                                         "planted_feet",
                                                         "lod",
                                                         "swim",
                                                         "reactions",
                                                         "knockdown_proxy",
                                                         "recovery"});

const BodyViewShot& Find(const BodyViewStage& stage, std::string_view name) {
    const auto at = std::ranges::find(stage.shots, name, &BodyViewShot::name);
    if (at == stage.shots.end())
        throw std::runtime_error("no shot named " + std::string(name));
    return *at;
}

float EyeHeight(const BodyViewShot& shot) {
    return static_cast<float>(shot.frame->eye_mm.y) * .001f - shot.frame->model[3].y;
}

TEST(BodyAQualification, Views) {
    const auto dir = std::filesystem::path(testing::TempDir()) / "body_view_stage";
    const luminumbra::body::Vec3i origin{37000, 82000, -21000};
    BodyViewStage stage;
    std::string error;
    ASSERT_TRUE(BuildBodyViewStage(dir, origin, stage, error)) << error;
    ASSERT_EQ(stage.shots.size(), kViews.size());
    for (std::size_t i = 0; i < kViews.size(); ++i) {
        const auto& shot = stage.shots[i];
        SCOPED_TRACE(shot.name);
        EXPECT_EQ(shot.name, kViews[i]);
        EXPECT_EQ(CheckBodyViewShot(shot, kWidth, kHeight), "");
        EXPECT_GT(shot.tick, 0u);
        EXPECT_EQ(shot.input_sha256.size(), 64u);
        EXPECT_TRUE(std::filesystem::exists(shot.stage_mesh));
        // The observer camera must really look at the body.
        Luminumbra::Rendering::Camera camera;
        AimBodyViewCamera(shot, false, camera);
        EXPECT_GT(glm::dot(camera.Front, glm::normalize(shot.focus - shot.observer)), .9999f);
    }

    // Each view shows what it is named after.
    const auto& up = Find(stage, "recovery");
    EXPECT_NEAR(EyeHeight(up), 1.7f, .03f);
    EXPECT_LT(EyeHeight(Find(stage, "stance")), 1.25f);
    EXPECT_LT(EyeHeight(Find(stage, "knockdown_proxy")), .6f);
    EXPECT_LT(EyeHeight(Find(stage, "reactions")), 1.68f);
    const auto& peek = Find(stage, "peek");
    EXPECT_GE(std::abs(peek.frame->eye_mm.x - origin.x), 200);
    EXPECT_NE(peek.frame->roll, 0);
    // Body radius 150 mm against a wall face 2.5 m ahead.
    EXPECT_NEAR(Find(stage, "wall_stop").frame->model[3].z - stage.origin.z, 2.35f, .02f);
    EXPECT_NEAR(Find(stage, "traversal").frame->model[3].y - stage.origin.y, .3f, .01f);
    const auto& walk = Find(stage, "planted_feet");
    EXPECT_GE(walk.contacts.size(), 5u) << "two strides of two feet, and the next touchdown";
    const auto& far = Find(stage, "lod");
    EXPECT_GT(glm::distance(far.observer, far.focus), 25.0f) << "selects a coarser level";

    // Red controls: the same shot with one defect each.
    const auto refuse = [&](const BodyViewShot& shot, std::string_view reason) {
        const auto found = CheckBodyViewShot(shot, kWidth, kHeight);
        EXPECT_NE(found.find(reason), std::string::npos) << "got: " << found;
    };
    auto hidden = walk;
    auto frame = std::make_shared<BodyViewFrame>(*walk.frame);
    frame->palette.clear();
    hidden.frame = frame;
    refuse(hidden, "does not draw the local body");

    // Move the drawn hand 2 cm. The palette is what the renderer receives.
    auto offset = Find(stage, "carry");
    const auto grip =
        std::ranges::find(offset.sockets, std::string("grip_a"), &BodyViewSocket::name);
    ASSERT_NE(grip, offset.sockets.end());
    grip->drawn.x += .02f;
    refuse(offset, "grip_a is not on its socket");

    auto doubled = walk;
    doubled.contacts.push_back(doubled.contacts.back());
    refuse(doubled, "two contacts");
    auto missed = walk;
    missed.contacts.pop_back();
    refuse(missed, "contact count");
    auto sliding = walk;
    sliding.stance_drift_m = .021f;
    refuse(sliding, "slides");
    auto floating = walk;
    floating.ground_error_m = .021f;
    refuse(floating, "off the ground");
}
} // namespace
