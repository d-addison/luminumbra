#include "../support/AllocationScope.h"
#include "luminumbra_client/rendering/DrawHistory.h"
#include "luminumbra_client/rendering/GhostingMetrics.h"
#include "luminumbra_client/rendering/HistoryStorage.h"
#include "luminumbra_client/rendering/RenderHistory.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"

#include <gtest/gtest.h>

#include <array>
#include <limits>
#include <new>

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

TEST(RenderHistory, ResetsRejectDependentReadsAndAllStaleWrites) {
    constexpr std::array reasons{HistoryReset::FirstVisibility,
                                 HistoryReset::Reuse,
                                 HistoryReset::MeshChange,
                                 HistoryReset::SkeletonChange,
                                 HistoryReset::Teleport,
                                 HistoryReset::CameraCut,
                                 HistoryReset::Resize,
                                 HistoryReset::RenderScaleChange,
                                 HistoryReset::WindowModeChange,
                                 HistoryReset::WorldSwap,
                                 HistoryReset::DeviceReset};
    HistoryWrites all;
    all.set();
    for (auto reason : reasons) {
        SCOPED_TRACE(static_cast<int>(reason));
        RenderHistory history(42);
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
            const bool retained =
                resource == HistoryResource::Exposure &&
                (reason == HistoryReset::Resize || reason == HistoryReset::RenderScaleChange ||
                 reason == HistoryReset::WindowModeChange);
            if (retained) {
                EXPECT_EQ(history.read(resource), key);
                EXPECT_EQ(history.last_reset(resource), HistoryReset::FirstVisibility);
            } else {
                EXPECT_FALSE(history.read(resource));
                EXPECT_EQ(history.last_reset(resource), reason);
            }
        }
    }
}

TEST(RenderHistory, ResetOnePlanePreservesOtherKeysAndReasons) {
    for (auto plane : kResources) {
        RenderHistory history(5);
        history.reset(HistoryReset::WorldSwap);
        const auto key = history.next_write();
        HistoryWrites all;
        all.set();
        ASSERT_TRUE(history.publish(key, all));
        const auto pending = history.next_write();
        history.reset(plane, HistoryReset::Reuse);
        EXPECT_FALSE(history.publish(pending, all));
        for (auto resource : kResources) {
            if (resource == plane) {
                EXPECT_FALSE(history.read(resource));
                EXPECT_EQ(history.last_reset(resource), HistoryReset::Reuse);
            } else {
                EXPECT_EQ(history.read(resource), key);
                EXPECT_EQ(history.last_reset(resource), HistoryReset::WorldSwap);
            }
        }
        ASSERT_TRUE(history.publish(history.next_write(), all));
        EXPECT_TRUE(history.read(plane));
        EXPECT_EQ(history.last_reset(plane), HistoryReset::Reuse);
    }
}

TEST(RenderHistory, CameraDepthChangePreservesCorrespondenceOnlyAfterProjection) {
    auto script = Motion::MakeScript({"occluder", Motion::Scene::Occluder});
    for (auto& layer : script[1].layers)
        layer.depth /= 2;
    const auto raw = Motion::Rasterize(script);
    script[1].previous_clip[2][2] = 2.0f;
    auto projected = Motion::Rasterize(script);
    const auto wall = projected[1].index({0, 0});
    const auto edge = projected[1].index({9, 8});
    const auto actor = projected[1].index({15, 8});
    EXPECT_TRUE(raw[1].pixels[wall].disoccluded);
    EXPECT_FALSE(projected[1].pixels[wall].disoccluded);
    EXPECT_TRUE(projected[1].pixels[edge].disoccluded);
    EXPECT_FALSE(projected[1].pixels[actor].disoccluded);
    projected[1].pixels[wall].luma = 0;
    const auto resolved = Motion::Resolve(projected, false);
    EXPECT_EQ(resolved[1][wall], 96);
}

TEST(RenderHistory, MovingOccluderResolveMatchesEveryReferenceDepthDecision) {
    auto frames = Motion::Rasterize(Motion::MakeScript({"occluder", Motion::Scene::Occluder}));
    const auto truth = frames;
    // A known contrast exposes every blend. Withhold the reference mask so
    // disabling depth rejection cannot be hidden by a precomputed decision.
    for (std::size_t i = 0; i < frames.size(); ++i) {
        for (auto& pixel : frames[i].pixels) {
            pixel.luma = i % 2 == 0 ? 32 : 224;
            pixel.disoccluded = false;
        }
    }
    const auto resolved = Motion::Resolve(frames, false);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        SCOPED_TRACE(i);
        std::size_t rejected = 0;
        for (std::size_t j = 0; j < frames[i].pixels.size(); ++j) {
            const bool current_only = resolved[i][j] == frames[i].pixels[j].luma;
            EXPECT_EQ(current_only, truth[i].pixels[j].disoccluded) << j;
            if (current_only)
                ++rejected;
        }
        if (i == 0) {
            EXPECT_EQ(rejected, frames[i].pixels.size());
        } else {
            EXPECT_GT(rejected, 0u);
            EXPECT_LT(rejected, frames[i].pixels.size());
        }
    }
}

static_assert(kHistoryPaletteBytes == luminumbra::animation::kMaxJointsPerSkeleton * 64u);

TEST(HistoryStorage, OutputAndRoundedRenderPixelsHaveIndependentCosts) {
    struct Case {
        std::uint32_t width, height;
        float scale;
        std::uint32_t render_width, render_height, cap;
    };
    constexpr auto cases = std::to_array<Case>({
        {1, 1, 0.5f, 1, 1, 0},
        {65, 49, 0.25f, 33, 25, 1},
        {52, 35, 0.7f, 36, 25, 4},
        {1279, 719, 0.75f, 959, 539, 16},
        {1920, 1080, 1.0f, 1920, 1080, 64},
        {3840, 2160, 0.5f, 1920, 1080, 128},
        {16384, 16384, 2.0f, 16384, 16384, 256},
    });
    for (const auto& c : cases) {
        SCOPED_TRACE(c.width);
        const auto bound = HistoryStorageBound(c.width, c.height, c.scale, c.cap);
        ASSERT_TRUE(bound);
        if (!bound) {
            return;
        }
        HistoryStorage usage;
        usage.add_target(4ull * c.render_width * c.render_height);
        usage.add_target(8ull * c.width * c.height);
        usage.add_target(8ull * c.width * c.height);
        usage.add_target(4ull * c.width * c.height);
        usage.add_target(4ull * c.width * c.height);
        usage.palette_bytes = 32768ull * c.cap;
        EXPECT_EQ(bound->bytes(), usage.texture_bytes + usage.palette_bytes);
        EXPECT_TRUE(usage.within(*bound));
        ++usage.palette_bytes;
        EXPECT_FALSE(usage.within(*bound));
        --usage.palette_bytes;
        ++usage.texture_bytes;
        EXPECT_FALSE(usage.within(*bound));
        --usage.texture_bytes;
        usage.add_target(1);
        EXPECT_FALSE(usage.within(*bound));
    }
    EXPECT_FALSE(HistoryStorageBound(0, 10, 1, 0));
    EXPECT_FALSE(HistoryStorageBound(10, 0, 1, 0));
    EXPECT_FALSE(HistoryStorageBound(1, 1, std::numeric_limits<float>::quiet_NaN(), 0));
    EXPECT_FALSE(HistoryStorageBound(1000000000, 1000000000, 1, 0));
}

TEST(HistoryStorage, SubmittedPalettesAndHistoryPublicationNeverGrowTheHeap) {
    std::array<float, 256 * 16> pose{};
    std::array<float, 257 * 16> oversized{};
    for (const auto cap : {0u, 1u, 8u, 128u}) {
        SCOPED_TRACE(cap);
        PaletteHistorySlots slots;
        slots.reserve(cap);
        RenderHistory history(7);
        HistoryWrites written;
        written.set();
        for (unsigned frame = 0; frame < 32; ++frame) {
            std::size_t calls = 0;
            bool valid = true;
            {
                const Luminumbra::TestSupport::AllocationScope allocations;
                slots.begin();
                valid &= !slots.append(0, oversized);
                valid &= !slots.append(0, std::span(pose).first(15));
                for (unsigned i = 0; i < cap; ++i) {
                    const auto offset = slots.append(frame + i, pose);
                    valid &= offset == 16384ull * ((frame % 2) * cap + i);
                    if (frame) {
                        const auto* previous = slots.find(frame - 1 + i, {}, 0, 256, false);
                        valid &= previous &&
                                 previous->offset == 16384ull * (((frame + 1) % 2) * cap + i);
                    }
                }
                valid &= !slots.append(cap, pose);
                valid &= slots.publish();
                valid &= history.publish(history.next_write(), written);
                valid &= history.read(HistoryResource::Motion).has_value();
                calls = allocations.calls();
            }
            EXPECT_TRUE(valid);
            EXPECT_EQ(calls, 0u);
            ASSERT_EQ(slots.slots().size(), cap);
            if (cap) {
                EXPECT_EQ(slots.slots().front().entity, frame);
                EXPECT_EQ(slots.slots().back().joints, 256u);
            }
        }
    }
}

TEST(HistoryStorage, OnlyMatchingPublishedPosesCanBeReadOrReplayed) {
    PaletteHistorySlots slots;
    slots.reserve(2);
    const std::array<float, 32> pose{};
    PalettePose first;
    first.skeleton = 17;
    first.model[3].x = 2.f;
    slots.begin();
    ASSERT_TRUE(slots.append(5, pose, first));
    EXPECT_EQ(slots.find(5, {}, 17, 2, false), nullptr);
    ASSERT_TRUE(slots.publish());
    EXPECT_FALSE(slots.publish());
    const auto* published = slots.find(5, {}, 17, 2, false);
    ASSERT_NE(published, nullptr);
    EXPECT_EQ(published->pose.model[3].x, 2.f);
    EXPECT_EQ(slots.find(5, {}, 18, 2, false), nullptr);
    EXPECT_EQ(slots.find(5, {}, 17, 1, false), nullptr);
    EXPECT_EQ(slots.find(5, {}, 17, 2, true), nullptr);
    slots.begin();
    ASSERT_TRUE(slots.append(6, pose, first));
    EXPECT_EQ(slots.find(5, {}, 17, 2, false), published);
    ASSERT_TRUE(slots.publish());
    EXPECT_EQ(slots.find(5, {}, 17, 2, true), published);
    EXPECT_EQ(slots.find(5, {}, 17, 2, false), nullptr);
    EXPECT_NE(slots.find(6, {}, 17, 2, false), nullptr);
    slots.begin();
    const auto stale = slots.next_write();
    slots.clear(HistoryReset::CameraCut);
    EXPECT_FALSE(slots.publish());
    EXPECT_NE(slots.next_write().generation, stale.generation);
    EXPECT_EQ(slots.next_write().rendered_frame, stale.rendered_frame);
    EXPECT_EQ(slots.find(6, {}, 17, 2, false), nullptr);
    EXPECT_EQ(slots.find(5, {}, 17, 2, true), nullptr);
}

TEST(HistoryStorage, AllocationProbeDetectsTemporaryFreedWithinFrame) {
    std::size_t calls = 0;
    {
        const Luminumbra::TestSupport::AllocationScope allocations;
        ::operator delete(::operator new(16));
        calls = allocations.calls();
    }
    EXPECT_GT(calls, 0u);
}
} // namespace
