// The prints and soot drawn from the tracks of the world. No GL.
#include "luminumbra_client/rendering/TraceFieldRenderMirror.h"
#include "luminumbra_client/rendering/TraceStamps.h"

#include <gtest/gtest.h>

#include <filesystem>

namespace {
using namespace Luminumbra::Rendering;
using Luminumbra::Materials::DecalManifest;
using Luminumbra::world::SimulatedTraceField;
using Luminumbra::world::TraceActorKind;

const DecalManifest& Shipped() {
    static const auto manifest = DecalManifest::LoadFile(
        (std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/decal_stamps.json").string());
    return manifest;
}

TEST(TraceStampsTest, EveryWalkerLeavesItsOwnPrintAlongItsWay) {
    SimulatedTraceField field;
    ASSERT_TRUE(field.stamp_step({2.5f, 1.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 0));
    ASSERT_TRUE(
        field.stamp_step({6.5f, 1.0f, 0.5f}, {0.0f, 0.0f, 1.0f}, 0, TraceActorKind::Creature));
    ASSERT_TRUE(field.stamp_burn({9.5f, 1.0f, 0.5f}, 0, 100));
    ASSERT_TRUE(field.seed_road({12.5f, 1.0f, 0.5f}, 0));
    const auto stamps = BuildTraceStamps(Shipped(), field, {0, 1, 0}, 0);
    ASSERT_EQ(stamps.size(), 5u) << "two boots, two paws, one patch of soot, no road";
    int boots = 0, paws = 0, soot = 0;
    for (const auto& stamp : stamps) {
        const auto& kind = Shipped().Stamps()[stamp.stamp_index].id;
        const glm::vec3 forward = glm::normalize(glm::vec3(stamp.box_to_world[1]));
        if (kind == "footprint_boot") {
            ++boots;
            EXPECT_NEAR(forward.x, 1.0f, 1e-4f);
        } else if (kind == "footprint_paw") {
            ++paws;
            EXPECT_NEAR(forward.z, 1.0f, 1e-4f);
        } else if (kind == "scorch_soot") {
            ++soot;
        }
        EXPECT_FLOAT_EQ(stamp.weight, 1.0f);
        EXPECT_NEAR(stamp.box_to_world[3].y, 1.0f, 0.5f) << "on the ground of the track";
    }
    EXPECT_EQ(boots, 2);
    EXPECT_EQ(paws, 2);
    EXPECT_EQ(soot, 1);
}

TEST(TraceStampsTest, PrintsFadeAndFarOnesAreNotDrawn) {
    SimulatedTraceField field;
    ASSERT_TRUE(field.stamp_step({2.5f, 1.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 0));
    const auto half =
        BuildTraceStamps(Shipped(), field, {}, SimulatedTraceField::kDefaultTrackMaxAgeTicks / 2);
    ASSERT_EQ(half.size(), 2u);
    EXPECT_NEAR(half[0].weight, 0.5f, 0.02f);
    EXPECT_TRUE(
        BuildTraceStamps(Shipped(), field, {}, SimulatedTraceField::kDefaultTrackMaxAgeTicks)
            .empty());
    EXPECT_TRUE(BuildTraceStamps(Shipped(), field, {200, 1, 0}, 0).empty());
}

TEST(TraceStampsTest, TheListIsRebuiltOnlyForAChange) {
    SimulatedTraceField field;
    TraceStamps stamps;
    ASSERT_TRUE(field.stamp_step({2.5f, 1.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 0));
    ASSERT_TRUE(stamps.Update(Shipped(), field, {}, 0).has_value());
    EXPECT_FALSE(stamps.Update(Shipped(), field, {0.2f, 0, 0.2f}, 1).has_value());
    ASSERT_TRUE(field.stamp_step({3.5f, 1.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, 2));
    const auto next = stamps.Update(Shipped(), field, {}, 2);
    if (!next)
        FAIL() << "the list was not rebuilt";
    EXPECT_EQ(next->size(), 4u);
}

// The mirror copies only what changed, and must end where a full copy ends.
TEST(TraceMirrorTest, FollowingChangesEqualsAFullCopy) {
    SimulatedTraceField field;
    TraceFieldRenderMirror following;
    following.bind_simulated(&field);
    for (std::uint64_t tick = 1; tick <= 40; ++tick) {
        const float x = static_cast<float>(tick % 13) + 0.5f;
        ASSERT_TRUE(field.stamp_step({x, 2.0f, 0.5f}, {1.0f, 0.0f, 0.0f}, tick));
        if (tick % 7 == 0) {
            ASSERT_TRUE(field.stamp_burn({x, 2.0f, 3.5f}, tick, 0));
        }
        following.publish(tick);
    }
    const std::uint64_t later = 40 + SimulatedTraceField::kDefaultRegrowthTicks;
    field.advance(later);
    following.publish(later);
    TraceFieldRenderMirror fresh;
    fresh.bind_simulated(&field);
    fresh.publish(later);
    for (int x = 0; x < 14; ++x)
        for (const float z : {0.5f, 3.5f}) {
            const glm::vec3 at(static_cast<float>(x) + 0.5f, 2.0f, z);
            EXPECT_EQ(following.sample(at), fresh.sample(at)) << x << ' ' << z;
        }
}

} // namespace
