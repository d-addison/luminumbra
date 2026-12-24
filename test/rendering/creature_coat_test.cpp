#include "luminumbra_client/rendering/kit/CreatureCoat.h"

#include <glm/ext/matrix_transform.hpp>
#include <glm/geometric.hpp>
#include <gtest/gtest.h>
#include <limits>

using namespace Luminumbra::Rendering::SurfaceStateModel;

TEST(CreatureCoat, SpeciesWordsChooseFeathersFurOrBareSkin) {
    for (const char* bird : {"finch", "marsh_heron", "carrion-corvid"})
        EXPECT_EQ(CoatFor(bird).strength, kFeathers.strength) << bird;
    for (const char* beast : {"grovestrider", "gloomstalker", "elder.grazer"})
        EXPECT_EQ(CoatFor(beast).strength, kFur.strength) << beast;
    for (const char* bare : {"", "_", "ember_skink", "crowned_lurker", "unknown"})
        EXPECT_EQ(CoatFor(bare).strength, 0) << bare;
}

TEST(CreatureCoat, HairLiesBackAndDownAndFadesWithDistance) {
    const auto turned = glm::rotate(glm::mat4(1), glm::radians(90.f), {0, 1, 0}) *
                        glm::scale(glm::mat4(1), glm::vec3(3));
    const auto near = CoatUniform(kFur, turned, {5, 0});
    EXPECT_NEAR(glm::length(glm::vec3(near)), 1, 1e-5f);
    EXPECT_GT(near.x, .8f) << "follows the turned body";
    EXPECT_LT(near.y, -.4f) << "hangs down";
    EXPECT_FLOAT_EQ(near.w, kFur.strength);
    const auto middle = CoatUniform(kFur, turned, {35, 0});
    EXPECT_GT(middle.w, 0);
    EXPECT_LT(middle.w, near.w);
    EXPECT_EQ(CoatUniform(kFur, turned, {40, 0}), glm::vec4(0));
    EXPECT_EQ(CoatUniform(kFur, turned, {5, 2}), glm::vec4(0)) << "distant mesh";
}

TEST(CreatureCoat, BareSkinAndBrokenTransformsWriteNothing) {
    EXPECT_EQ(CoatUniform({}, glm::mat4(1), {1, 0}), glm::vec4(0));
    EXPECT_EQ(CoatUniform(kFur, glm::mat4(0), {1, 0}), glm::vec4(0));
    glm::mat4 broken(1);
    broken[2].x = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(CoatUniform(kFur, broken, {1, 0}), glm::vec4(0));
    EXPECT_EQ(CoatUniform({1, 1}, glm::mat4(1), {std::numeric_limits<float>::infinity(), 0}),
              glm::vec4(0));
}
