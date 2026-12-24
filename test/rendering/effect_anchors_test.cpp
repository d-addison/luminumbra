// Selection of world anchors for place-bound particle emitters, and the
// producers that offer them.

#include "app/PlaceMotes.h"
#include "rendering/EffectAnchors.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace {

using Luminumbra::Client::App::PlaceMotes;
using Luminumbra::Rendering::EffectAnchor;
using Luminumbra::Rendering::EffectAnchorSet;
using Luminumbra::Rendering::EffectSource;
using Luminumbra::Rendering::Landmark;

const std::filesystem::path kParticles =
    std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/particles";

EffectAnchor Anchor(EffectSource source, std::uint64_t parent, float x) {
    EffectAnchor anchor;
    anchor.source = source;
    anchor.parent = parent;
    anchor.emitter = "e.json";
    anchor.position.x = x;
    return anchor;
}

std::vector<std::uint64_t> Parents(EffectAnchorSet& set) {
    std::vector<std::uint64_t> parents;
    for (const auto& anchor : set.select(glm::vec3(0.0f))) {
        parents.push_back(anchor.parent);
    }
    return parents;
}

TEST(EffectAnchors, RankBySourceThenDistanceInAnyOfferOrder) {
    std::vector offers{Anchor(EffectSource::Biome, 1, 0.0f),
                       Anchor(EffectSource::Wildlife, 2, 1.0f),
                       Anchor(EffectSource::CaveDressing, 3, 30.0f),
                       Anchor(EffectSource::CaveDressing, 4, 5.0f),
                       Anchor(EffectSource::Landmark, 6, 60.0f),
                       Anchor(EffectSource::Landmark, 5, -60.0f)};
    const std::vector<std::uint64_t> expected{5, 6, 4, 3, 2, 1};
    std::mt19937 shuffle(7u);
    for (int i = 0; i < 20; ++i) {
        std::ranges::shuffle(offers, shuffle);
        EffectAnchorSet set;
        for (const auto& offer : offers) {
            set.offer(offer);
        }
        ASSERT_EQ(Parents(set), expected);
    }
}

TEST(EffectAnchors, DropUnusableRepeatedAndDistantOffers) {
    EffectAnchorSet set;
    set.offer(Anchor(EffectSource::Landmark, 1, 3.0f));
    set.offer(Anchor(EffectSource::Landmark, 1, 4.0f)); // the same place again
    set.offer(Anchor(EffectSource::Landmark, 2, EffectAnchorSet::kReachM + 1.0f));
    set.offer(Anchor(EffectSource::Landmark, 3, std::numeric_limits<float>::quiet_NaN()));
    auto weak = Anchor(EffectSource::Landmark, 4, 0.0f);
    weak.strength = 0.0f;
    set.offer(weak);
    auto empty = Anchor(EffectSource::Landmark, 5, 0.0f);
    empty.emitter.clear();
    set.offer(empty);
    auto second = Anchor(EffectSource::Landmark, 1, 5.0f);
    second.index = 1;
    set.offer(second);

    const auto selected = set.select(glm::vec3(0.0f));
    ASSERT_EQ(selected.size(), 2u);
    EXPECT_EQ(selected[0].position.x, 3.0f);
    EXPECT_EQ(selected[1].index, 1u);
}

TEST(EffectAnchors, AParentThatIsNotOfferedAgainIsGone) {
    EffectAnchorSet set;
    set.offer(Anchor(EffectSource::Wildlife, 1, 0.0f));
    set.offer(Anchor(EffectSource::Wildlife, 2, 0.0f));
    EXPECT_EQ(Parents(set), (std::vector<std::uint64_t>{1, 2}));
    set.offer(Anchor(EffectSource::Wildlife, 2, 0.0f));
    EXPECT_EQ(Parents(set), (std::vector<std::uint64_t>{2}));
    EXPECT_TRUE(Parents(set).empty());
}

TEST(EffectAnchors, OffersAreBoundedAndCounted) {
    EffectAnchorSet set;
    for (std::size_t i = 0; i < EffectAnchorSet::kMaxOffers + 5; ++i) {
        set.offer(Anchor(EffectSource::Wildlife, i, 0.0f));
    }
    EXPECT_EQ(set.select(glm::vec3(0.0f)).size(), EffectAnchorSet::kMaxOffers);
    EXPECT_EQ(set.refused_offers(), 5u);
}

TEST(PlaceMotes, LitLandmarksOfferTheirLightColour) {
    std::vector<Landmark> landmarks(2);
    landmarks[0].site = 11u;
    landmarks[0].light = {glm::vec3(1.0f, 2.0f, 3.0f), 8.0f, glm::vec3(4.0f, 2.0f, 1.0f), 2.0f};
    landmarks[1].site = 12u; // unlit
    landmarks[1].light = {glm::vec3(1.0f, 2.0f, 3.0f), 8.0f, glm::vec3(1.0f), 0.0f};
    EffectAnchorSet set;
    PlaceMotes::OfferLandmarks(set, landmarks);
    const auto selected = set.select(glm::vec3(0.0f));
    ASSERT_EQ(selected.size(), 1u);
    EXPECT_EQ(selected[0].source, EffectSource::Landmark);
    EXPECT_EQ(selected[0].parent, 11u);
    EXPECT_EQ(selected[0].position, landmarks[0].light.position);
    EXPECT_EQ(selected[0].tint, glm::vec3(1.0f, 0.5f, 0.25f));
    EXPECT_TRUE(std::filesystem::exists(kParticles / selected[0].emitter));
}

TEST(PlaceMotes, BiomesShareTheGridAndFollowTheCamera) {
    PlaceMotes motes;
    EffectAnchorSet set;
    int reads = 0;
    const auto biome_at = [&](float x, float) -> std::uint8_t {
        ++reads;
        return x < 0.0f ? 1u : (x < 16.0f ? 2u : 3u);
    };
    const auto name_of = [](std::uint8_t id) -> std::string {
        return id == 1u ? "desert" : (id == 2u ? "alpine" : "no such biome");
    };
    const auto at = [&](const glm::vec3& camera, std::uint64_t seed) {
        motes.offer_biomes(set, kParticles, camera, seed, biome_at, name_of);
        const auto selected = set.select(camera);
        return std::vector<EffectAnchor>(selected.begin(), selected.end());
    };

    const auto border = at({8.0f, 50.0f, 8.0f}, 1u);
    ASSERT_EQ(border.size(), 2u); // The biome without a look offers nothing.
    EXPECT_EQ(reads, 9);
    EXPECT_EQ(border[0].parent, 2u);
    EXPECT_EQ(border[1].parent, 1u);
    EXPECT_NE(border[0].emitter, border[1].emitter);
    for (const auto& anchor : border) {
        EXPECT_EQ(anchor.source, EffectSource::Biome);
        EXPECT_FLOAT_EQ(anchor.strength, 1.0f / 3.0f);
        EXPECT_TRUE(std::filesystem::exists(kParticles / anchor.emitter)) << anchor.emitter;
    }

    at({9.0f, 50.0f, 9.0f}, 1u);
    EXPECT_EQ(reads, 9); // Same cell: nothing is read again.
    at({9.0f, 50.0f, 9.0f}, 2u);
    EXPECT_EQ(reads, 18); // Another world.
    const auto inside = at({-100.0f, 50.0f, 8.0f}, 2u);
    ASSERT_EQ(inside.size(), 1u);
    EXPECT_EQ(inside[0].parent, 1u);
    EXPECT_FLOAT_EQ(inside[0].strength, 1.0f);
}

} // namespace
