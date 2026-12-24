// The free camera is presentation only: it never changes the pose the player update reads,
// and leaving it puts the player's own view back.
#include "app/UiInputRouter.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/FreeCamera.h"
#include "player/PlayerCommands.h"
#include "rendering/Camera.h"

#include <glm/glm.hpp>
#include <gtest/gtest.h>

namespace {
using Luminumbra::Client::FreeCamera;
using Luminumbra::Rendering::Camera;

Camera PlayerView() {
    Camera camera;
    camera.Position = {3.0f, 5.0f, 7.0f};
    camera.updateCameraVectors();
    return camera;
}

void ExpectPose(const Camera& camera, const Camera& expected) {
    EXPECT_EQ(camera.Position, expected.Position);
    EXPECT_EQ(camera.Yaw, expected.Yaw);
    EXPECT_EQ(camera.Pitch, expected.Pitch);
    EXPECT_EQ(camera.Front, expected.Front);
}

TEST(FreeCamera, StartsAtTheCurrentViewAndExitRestoresIt) {
    const Camera player = PlayerView();
    Camera camera = player;
    FreeCamera view;
    view.Enter(camera);
    EXPECT_TRUE(view.active());
    ExpectPose(camera, player);

    view.Move(camera, {0.0f, 0.0f, 1.0f}, false, 0.5f);
    view.Look(camera, 40.0f, 10.0f);
    view.Apply(camera);
    EXPECT_NE(camera.Position, player.Position);
    EXPECT_NE(camera.Yaw, player.Yaw);

    // A second Enter must not save the detached view as the player's.
    view.Enter(camera);
    view.Exit(camera);
    EXPECT_FALSE(view.active());
    ExpectPose(camera, player);
}

TEST(FreeCamera, ThePlayerUpdateNeverSeesTheDetachedView) {
    Camera camera = PlayerView();
    FreeCamera view;
    view.Enter(camera);
    view.Move(camera, {1.0f, 0.0f, 0.0f}, false, 1.0f);
    view.Apply(camera);
    const Camera detached = camera;

    view.ShowPlayer(camera);
    ExpectPose(camera, PlayerView());
    // Mouse motion while the player's pose is shown turns only the detached view.
    view.Look(camera, 25.0f, 0.0f);
    ExpectPose(camera, PlayerView());
    // The player update moves its own eye, for example while it falls.
    camera.Position.y -= 2.0f;
    view.Apply(camera);
    EXPECT_EQ(camera.Position, detached.Position);
    EXPECT_NE(camera.Yaw, detached.Yaw);

    view.Exit(camera);
    EXPECT_FLOAT_EQ(camera.Position.y, PlayerView().Position.y - 2.0f);
    EXPECT_EQ(camera.Yaw, PlayerView().Yaw);
}

TEST(FreeCamera, MovesAlongTheDetachedViewAtAFixedSpeed) {
    Camera camera = PlayerView();
    const glm::vec3 start = camera.Position;
    FreeCamera view;
    const auto travel = [&](glm::vec3 wish, bool fast, float seconds) {
        Camera shown = camera;
        FreeCamera moved = view;
        moved.Move(shown, wish, fast, seconds);
        moved.Apply(shown);
        return shown.Position - start;
    };
    EXPECT_EQ(travel({0, 0, 1}, false, 1.0f), glm::vec3(0.0f)) << "inactive";
    view.Enter(camera);

    const glm::vec3 forward = travel({0, 0, 1}, false, 0.5f);
    EXPECT_NEAR(glm::length(forward), FreeCamera::kSpeed * 0.5f, 1e-4f);
    EXPECT_GT(glm::dot(glm::normalize(forward), camera.Front), 0.999f);
    EXPECT_GT(glm::dot(travel({1, 0, 0}, false, 0.5f), camera.Right), 0.0f);
    EXPECT_NEAR(travel({0, 1, 0}, false, 0.5f).y, FreeCamera::kSpeed * 0.5f, 1e-4f);
    EXPECT_NEAR(glm::length(travel({0, 0, 1}, true, 0.5f)), FreeCamera::kFastSpeed * 0.5f, 1e-3f);
    EXPECT_NEAR(glm::length(travel({1, 0, 1}, false, 0.5f)), FreeCamera::kSpeed * 0.5f, 1e-4f)
        << "a diagonal is not faster";
    EXPECT_EQ(travel({0, 0, 0}, true, 0.5f), glm::vec3(0.0f));
    EXPECT_EQ(travel({0, 0, 1}, true, 0.0f), glm::vec3(0.0f));
    EXPECT_EQ(travel({0, 0, 1}, true, -1.0f), glm::vec3(0.0f));
}

TEST(FreeCamera, OneRequestIsOneScreenshotAndExitDropsIt) {
    Camera camera = PlayerView();
    FreeCamera view;
    view.RequestScreenshot();
    EXPECT_FALSE(view.TakeScreenshotRequest()) << "refused while inactive";
    view.Enter(camera);
    view.RequestScreenshot();
    EXPECT_TRUE(view.TakeScreenshotRequest());
    EXPECT_FALSE(view.TakeScreenshotRequest());
    view.RequestScreenshot();
    view.Exit(camera);
    view.Enter(camera);
    EXPECT_FALSE(view.TakeScreenshotRequest());
}

TEST(FreeCamera, KeysArePolledOnlyWhileItOwnsInput) {
    namespace App = Luminumbra::Client::App;
    constexpr int kW = 87;
    App::UiInputRouter router;
    App::UiInputOwnership ownership;
    ownership.in_world = true;
    router.SetOwnership(ownership);
    EXPECT_FALSE(router.FreeCameraKeyAllowed(kW));
    ownership.free_camera = true;
    router.SetOwnership(ownership);
    EXPECT_TRUE(router.FreeCameraKeyAllowed(kW));
    EXPECT_FALSE(router.GameplayAllowed());
    EXPECT_FALSE(router.FreeCameraKeyAllowed(-1));
    EXPECT_FALSE(router.FreeCameraKeyAllowed(100000));
    ownership.console_open = true;
    router.SetOwnership(ownership);
    EXPECT_FALSE(router.FreeCameraKeyAllowed(kW));
}

// Settings written before photography was removed still name its actions.
TEST(FreeCamera, OldPhotoBindingsInSettingsChangeNothing) {
    luminumbra::core::SystemConfig current;
    luminumbra::core::SystemConfig old;
    for (const char* name : {"TogglePhotoMode", "Shutter", "ToggleCodex", "LensIsoUp"})
        old.user().keybinds[name] = 87;
    EXPECT_EQ(Luminumbra::Client::ResolvePlayerKeys(old),
              Luminumbra::Client::ResolvePlayerKeys(current));
}
} // namespace
