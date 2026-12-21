#include "luminumbra_client/rendering/DrawHistory.h"
#include "luminumbra_client/rendering/RenderHistory.h"

#include <gtest/gtest.h>

#include <array>

namespace {
using namespace Luminumbra::Rendering;

constexpr std::array kResources{HistoryResource::Color,
                                HistoryResource::Depth,
                                HistoryResource::Motion,
                                HistoryResource::AmbientOcclusion,
                                HistoryResource::Volumetrics,
                                HistoryResource::Exposure};
static_assert(kResources.size() == HistoryWrites{}.size());

TEST(RenderHistory, EveryDrawClassNamesItsMotionPath) {
    const auto check = [](HistoryClass tag, std::string_view name, std::string_view path) {
        const auto route = HistoryRouteFor(tag);
        EXPECT_EQ(route.name, name);
        EXPECT_EQ(route.motion_path, path);
    };
    check(HistoryClass::Rigid, "rigid", "previous_model_view_projection");
    check(HistoryClass::Skinned, "skinned", "previous_joint_palette");
    check(HistoryClass::Foliage, "foliage", "previous_wind_deformation");
    check(HistoryClass::Water, "water", "previous_water_surface_and_flow");
    check(HistoryClass::Particles, "particles", "previous_particle_position");
    check(HistoryClass::Transparent,
          "transparent",
          "underlying_motion_with_reactive_and_composition_masks");
    check(HistoryClass::Sky, "sky", "previous_view_rotation");
    check(HistoryClass::Other, "other", "preserve_scene_motion");
}

TEST(RenderHistory, OnlyCompletedWritesOfTheLastRenderedFrameAreReadable) {
    RenderHistory history(42);
    EXPECT_FALSE(history.publish(RenderHistory(99).next_write(), {}));
    EXPECT_EQ(history.last_reset(), HistoryReset::FirstVisibility);
    for (auto resource : kResources) {
        EXPECT_FALSE(history.read(resource));
    }
    for (auto plane : kResources) {
        const auto key = history.next_write();
        HistoryWrites writes;
        writes.set(static_cast<std::size_t>(plane));
        ASSERT_TRUE(history.publish(key, writes));
        for (auto resource : kResources) {
            if (resource == plane) {
                EXPECT_EQ(history.read(resource), key);
            } else {
                EXPECT_FALSE(history.read(resource));
            }
        }
        EXPECT_EQ(history.next_write().rendered_frame, key.rendered_frame + 1);
        EXPECT_FALSE(history.publish(key, writes));
    }
    ASSERT_TRUE(history.publish(history.next_write(), {}));
    EXPECT_FALSE(history.read(HistoryResource::Exposure));
}

TEST(RenderHistory, EveryResetRejectsAllReadsAndStaleWritesUntilRepublished) {
    constexpr std::array reasons{HistoryReset::FirstVisibility,
                                 HistoryReset::Reuse,
                                 HistoryReset::MeshChange,
                                 HistoryReset::SkeletonChange,
                                 HistoryReset::Teleport,
                                 HistoryReset::CameraCut,
                                 HistoryReset::Resize,
                                 HistoryReset::RenderScaleChange,
                                 HistoryReset::WindowModeChange,
                                 HistoryReset::DeviceReset};
    RenderHistory history(42);
    HistoryWrites all;
    all.set();
    for (auto reason : reasons) {
        SCOPED_TRACE(static_cast<int>(reason));
        const auto key = history.next_write();
        ASSERT_TRUE(history.publish(key, all));
        const auto in_flight = history.next_write();
        for (auto resource : kResources) {
            EXPECT_EQ(history.read(resource), key);
        }
        history.reset(reason);
        EXPECT_EQ(history.last_reset(), reason);
        EXPECT_EQ(history.next_write(),
                  (HistoryKey{42, key.generation + 1, in_flight.rendered_frame}));
        EXPECT_FALSE(history.publish(in_flight, all));
        for (auto resource : kResources) {
            EXPECT_FALSE(history.read(resource));
        }
    }
}
} // namespace
