#include "rendering/LandmarkVolumes.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace {
using Luminumbra::Rendering::LandmarkVolumes;

TEST(LandmarkVolumes, ProtectionIncludesEdgesAndOnlyRejectsAboveTheCeiling) {
    LandmarkVolumes volumes;
    volumes.protect_radius({-3, 4}, 5, 2);
    volumes.protect_cone({{10, 10}, {10, 18}, 0.5f}, 1);
    EXPECT_TRUE(volumes.allows({0, 0}, 2, 0));
    EXPECT_FALSE(volumes.allows({0, 0}, 2.01, 0));
    EXPECT_TRUE(volumes.allows({0, -1}, 3, 0));
    EXPECT_FALSE(volumes.allows({10, 10}, 3, 0));
    EXPECT_FALSE(volumes.allows({6, 18}, 3, 0));
    EXPECT_TRUE(volumes.allows({12, 14}, 1, 0));
    EXPECT_FALSE(volumes.allows({12, 14}, 1.01, 0));
    EXPECT_TRUE(volumes.allows({12.01, 14}, 3, 0));
    EXPECT_TRUE(volumes.allows({10, 19}, 3, 0));
    EXPECT_TRUE(volumes.allows({10, 9}, 3, 0));
}

TEST(LandmarkVolumes, FrameRetainsIncreasingCountsAcrossVistaBandsInEitherVisitOrder) {
    LandmarkVolumes volumes;
    volumes.frame({{0, 0}, {20, 0}, 0.5f});
    const auto counts = [&](bool reverse) {
        std::array<unsigned, 5> result{};
        for (unsigned i = 0; i < 4096; ++i) {
            const auto site = reverse ? 4095 - i : i;
            for (unsigned band = 0; band < result.size(); ++band) {
                const double z = 2.0 * band;
                const bool keep = volumes.allows({16, z}, 8, site);
                EXPECT_EQ(keep, volumes.allows({16, -z}, 8, site));
                result[band] += keep;
            }
        }
        return result;
    };
    const auto bands = counts(false);
    EXPECT_EQ(bands, counts(true));
    EXPECT_EQ(bands.front(), 0u);
    EXPECT_EQ(bands.back(), 4096u);
    for (std::size_t i = 1; i < bands.size(); ++i)
        EXPECT_GT(bands[i], bands[i - 1]);
    EXPECT_TRUE(volumes.allows({21, 0}, 8, 1));
    EXPECT_TRUE(volumes.allows({-1, 0}, 8, 1));
}

TEST(LandmarkVolumes, BreadcrumbsFollowBothLegsAndRespectEarlierReservations) {
    const std::array<glm::vec2, 3> path{{{0, 0}, {8, 0}, {14, 8}}};
    LandmarkVolumes volumes;
    const auto trail = volumes.attract(path, 2, 4, 0, 0.5f);
    ASSERT_EQ(trail.size(), 8u);
    EXPECT_EQ(trail, volumes.attract(path, 2, 4, 0, 0.5f));
    EXPECT_NE(trail, volumes.attract(path, 2, 4, 1, 0.5f));
    EXPECT_NE(trail, volumes.attract(path, 1, 4, 0, 0.5f));
    EXPECT_EQ(trail.front(), glm::dvec2(1, 1.533203125));
    for (std::size_t i = 0; i < trail.size(); ++i) {
        const glm::dvec2 a(path[i / 4]), b(path[i / 4 + 1]);
        const auto d = b - a;
        const auto t = glm::dot(trail[i] - a, d) / glm::dot(d, d);
        EXPECT_NEAR(t, (static_cast<double>(i % 4) + 0.5) / 4, 1e-12);
        EXPECT_LE(glm::length(trail[i] - (a + t * d)), 2);
    }
    volumes.protect_radius({1, 0}, 2, 0);
    auto expected = trail;
    expected.erase(expected.begin());
    EXPECT_EQ(volumes.attract(path, 2, 4, 0, 0.5f), expected);
}

TEST(LandmarkVolumes, ExplicitPropExclusionUsesContactFootprintAndIgnoresCosmeticFraming) {
    Luminumbra::Client::App::KitProp prop;
    prop.footprint = {{2, -1}, {4, -1}, {4, 1}, {2, 1}};
    prop.contactCentroid = {3, 0};
    LandmarkVolumes volumes;
    volumes.frame({{0, 0}, {20, 0}, 1});
    EXPECT_TRUE(volumes.allows_prop(prop, {6, 0}, 2));
    volumes.protect_radius({0, 0}, 5, 1);
    EXPECT_TRUE(volumes.allows_prop(prop, {6, 0}, 1));
    EXPECT_FALSE(volumes.allows_prop(prop, {6, 0}, 2));
    EXPECT_TRUE(volumes.allows_prop(prop, {7, 0}, 2));
    volumes.protect_cone({{0, 0}, {0, 10}, 0.5f}, 0);
    EXPECT_FALSE(volumes.allows_prop(prop, {5, 8}, 2));
    EXPECT_TRUE(volumes.allows_prop(prop, {7, 8}, 2));
}

TEST(LandmarkVolumes, RejectsMalformedProtectAndFrameRulesWithoutPublishingAPartialResult) {
    LandmarkVolumes volumes;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    for (float bad : {-1.f, nan, inf}) {
        EXPECT_THROW(volumes.protect_radius({0, 0}, bad, 1), std::invalid_argument);
        EXPECT_THROW(volumes.protect_radius({0, 0}, 1, bad), std::invalid_argument);
        EXPECT_THROW(volumes.protect_cone({{0, 0}, {1, 1}, 1}, bad), std::invalid_argument);
        EXPECT_THROW(volumes.frame({{0, 0}, {1, 1}, bad}), std::invalid_argument);
    }
    EXPECT_THROW(volumes.protect_radius({nan, 0}, 1, 1), std::invalid_argument);
    EXPECT_THROW(volumes.frame({{0, 0}, {0, inf}, 1}), std::invalid_argument);
    EXPECT_THROW(volumes.frame({{0, 0}, {1, 0}, 0}), std::invalid_argument);
    EXPECT_THROW(volumes.protect_cone({{1, 1}, {1, 1}, 1}, 1), std::invalid_argument);
    EXPECT_TRUE(volumes.allows({0, 0}, 100, 0));
}

TEST(LandmarkVolumes, RejectsMalformedAttractRulesWithoutPublishingAPartialResult) {
    LandmarkVolumes volumes;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    std::array<glm::vec2, 3> path{{{0, 0}, {1, 1}, {1, 1}}};
    EXPECT_THROW(volumes.attract(path, 1, 1, 0, 1), std::invalid_argument);
    path.back().y = nan;
    EXPECT_THROW(volumes.attract(path, 1, 1, 0, 1), std::invalid_argument);
    path.back().y = 2;
    EXPECT_THROW(volumes.attract({}, 1, 1, 0, 1), std::invalid_argument);
    EXPECT_THROW(volumes.attract(path, inf, 1, 0, 1), std::invalid_argument);
    EXPECT_THROW(volumes.attract(path, -1, 1, 0, 1), std::invalid_argument);
    EXPECT_THROW(volumes.attract(path, 1, 0, 0, 1), std::invalid_argument);
    EXPECT_THROW(volumes.attract(path, 1, 4096, 0, 1), std::invalid_argument);
    EXPECT_TRUE(volumes.allows({0, 0}, 100, 0));
}
} // namespace
