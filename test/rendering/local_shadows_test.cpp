#include "rendering/LocalShadows.h"

#include <gtest/gtest.h>

#include <vector>

namespace Luminumbra::Rendering {
namespace {

constexpr glm::vec3 kForward{0.0f, 0.0f, -1.0f};

PointLight Fire(std::uint32_t id, glm::vec3 position, float intensity = 4.0f) {
    return {position, 7.0f, glm::vec3(1.0f), intensity, id, true};
}

TEST(LocalShadows, ChoosesOnlyALitFireInRange) {
    LocalShadowChooser chooser;
    EXPECT_EQ(chooser.Choose({}, {}, kForward), -1);
    auto lamp = Fire(1, {0.0f, 0.0f, -4.0f});
    lamp.casts_shadow = false;
    // Its reach would leave the area whose casters are known.
    const auto distant = Fire(2, {0.0f, 0.0f, -33.5f});
    const auto dead = Fire(3, {0.0f, 0.0f, -4.0f}, 0.0f);
    EXPECT_EQ(chooser.Choose(std::vector{lamp, distant, dead}, {}, kForward), -1);
    EXPECT_EQ(chooser.Choose(std::vector{lamp, distant, Fire(4, {0, 0, -32.5f})}, {}, kForward), 2);
}

TEST(LocalShadows, TwoFiresKeepTheirChoice) {
    LocalShadowChooser chooser;
    std::vector fires{Fire(1, {-3.0f, 0.0f, -5.0f}), Fire(2, {3.0f, 0.0f, -5.0f})};
    ASSERT_EQ(chooser.Choose(fires, {-0.5f, 0.0f, 0.0f}, kForward), 0);
    for (int step = 0; step < 20; ++step) {
        // Walking a little to and fro between them, with their order in the list changing.
        std::swap(fires[0], fires[1]);
        const int chosen =
            chooser.Choose(fires, {step % 2 == 0 ? 0.3f : -0.3f, 0.0f, 0.0f}, kForward);
        ASSERT_GE(chosen, 0);
        ASSERT_EQ(fires[static_cast<std::size_t>(chosen)].source_id, 1u) << step;
    }
    // Clearly nearer to the other one.
    const int chosen = chooser.Choose(fires, {4.0f, 0.0f, -4.0f}, kForward);
    ASSERT_GE(chosen, 0);
    EXPECT_EQ(fires[static_cast<std::size_t>(chosen)].source_id, 2u);
    // A fire that goes out makes way at once.
    fires[static_cast<std::size_t>(chosen)].intensity = 0.0f;
    EXPECT_EQ(chooser.Choose(fires, {4.0f, 0.0f, -4.0f}, kForward), 1 - chosen);
}

} // namespace
} // namespace Luminumbra::Rendering
