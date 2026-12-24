#include "foliage_rebuild_fixture.h"
#include "luminumbra_client/app/TraceEvents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/fields/SimulatedTraceField.h"
#include "pass_resource_probe.h"
#include "rendering/passes/GroundDecalPass.h"
#include "rhi_7nl_gbuffer.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace FoliageTest {
namespace {
using Luminumbra::Client::TraceEvents;
using Luminumbra::Rendering::GroundDecalPass;
using Luminumbra::Rendering::TraceFieldRenderMirror;
using Record = FoliagePass::InstanceRecord;

bool on_loop(const Record& blade) {
    const auto x = std::floor(blade.pos[0]);
    const auto z = std::floor(blade.pos[2]);
    return ((x == 4 || x == 27) && z >= 4 && z <= 27) || ((z == 4 || z == 27) && x >= 4 && x <= 27);
}

TEST_F(FoliageRebuildTest, TraceWalkThinsAndShortensOnlyTheLoopAndBurnRegrows) {
    for (bool gpu : {true, false}) {
        SCOPED_TRACE(gpu);
        TraceEvents events;
        GroundDecalPass decals;
        decals.init_buffers();
        ScopedPass scoped;
        auto& grass = scoped.pass();
        Initialize(grass, gpu);
        ASSERT_FALSE(HasFatalFailure());
        auto chunks = Chunks(1);
        chunks.front().extent_m = 32;
        const auto build = [&](std::uint64_t frame) {
            grass.set_traces(decals.update_traces(events.mirror));
            const auto stats = RebuildAttributed(
                grass, chunks, frame, kCamera, FoliagePass::Preparation::Complete);
            using Path = Attribution::FoliagePath;
            EXPECT_EQ(stats.path,
                      gpu ? (frame == 4 ? Path::ReusedGpu : Path::Gpu)
                          : (frame == 4 ? Path::ReusedCpu : Path::Cpu));
            return Records(grass, gpu);
        };
        const auto before = build(1);
        const auto original = std::ranges::count_if(before, on_loop);
        ASSERT_GT(original, 20);
        entt::registry registry;
        std::uint64_t tick = 0;
        const auto walk = [&](int x, int z) {
            events.observe(registry,
                           ++tick,
                           glm::vec3(static_cast<float>(x) + .5f, 10, static_cast<float>(z) + .5f));
        };
        walk(4, 4);
        for (int lap = 0; lap < 4; ++lap) {
            for (int x = 5; x <= 27; ++x)
                walk(x, 4);
            for (int z = 5; z <= 27; ++z)
                walk(27, z);
            for (int x = 26; x >= 4; --x)
                walk(x, 27);
            for (int z = 26; z >= 4; --z)
                walk(4, z);
        }
        events.mirror.publish(tick);
        ASSERT_EQ(events.mirror.updates().size(), 92u);
        const auto walked = build(2);
        const auto remaining = std::ranges::count_if(walked, on_loop);
        EXPECT_GT(remaining, 0);
        EXPECT_LT(remaining, original / 2);
        std::vector<Record> expected;
        for (auto blade : before) {
            if (on_loop(blade)) {
                if (events.mirror.grass_scale({blade.pos[0], blade.pos[1], blade.pos[2]}) == 0)
                    continue;
                blade.size[1] *= .25f;
            }
            expected.push_back(blade);
        }
        ExpectSame(expected, walked);

        const auto spot = std::ranges::find_if_not(walked, on_loop);
        ASSERT_NE(spot, walked.end());
        events.mirror.burn({spot->pos[0], spot->pos[1], spot->pos[2]}, tick);
        events.mirror.publish(tick);
        const auto burnt = build(3);
        EXPECT_LT(burnt.size(), walked.size());
        events.mirror.publish(tick + TraceFieldRenderMirror::regrowth_ticks - 1);
        ExpectSame(burnt, build(4));
        events.mirror.publish(tick + TraceFieldRenderMirror::regrowth_ticks);
        ExpectSame(walked, build(5));
        events = {};
        ExpectSame(before, build(6));
        decals.destroy_buffers();
    }
}

TEST_F(FoliageRebuildTest, TraceDecalScorchesUntilExpiryAndPreservesOtherChannels) {
    using namespace Luminumbra::Components;
    Luminumbra::TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                                     luminumbra_shieldrt::GlString(GL_VERSION));
    Luminumbra::TestSupport::MigrationGBuffer scene(output, false);
    ASSERT_NE(RenderProbe::Framebuffer(scene.target), 0u);
    scene.camera.Position = glm::vec3(0);
    GroundDecalPass decals;
    decals.init_shader(LUMINUMBRA_SOURCE_ROOT);
    decals.init_buffers();
    TraceEvents events;
    entt::registry registry;
    const auto fuel = registry.create();
    registry.emplace<TransformComponent>(fuel).position = {-.5f, 2, -.5f};
    registry.emplace<CombustibleComponent>(fuel).set_state(BurnState::Burning);
    const auto prey = registry.create();
    registry.emplace<TransformComponent>(prey).position = {.5f, 2, -.5f};
    registry.emplace<CreatureComponent>(prey).eaten = true;
    events.mirror.seed_road({1.5f, 2, -.5f});
    std::vector<glm::vec3> position;
    for (unsigned z = 0; z < scene.h; ++z)
        for (unsigned x = 0; x < scene.w; ++x)
            position.emplace_back(static_cast<float>(x) - .5f, 2, static_cast<float>(z) - .5f);
    const auto render = [&](std::uint64_t tick) {
        events.observe<CreatureComponent>(registry, tick, std::nullopt);
        events.mirror.publish(tick);
        decals.update_traces(events.mirror);
        scene.reset(true, false);
        glTextureSubImage2D(RenderProbe::Name(scene.target, scene.target.position()),
                            0,
                            0,
                            0,
                            static_cast<GLsizei>(scene.w),
                            static_cast<GLsizei>(scene.h),
                            GL_RGB,
                            GL_FLOAT,
                            position.data());
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
        decals.execute(scene.ctx, true);
        return scene.read_pixels().albedo;
    };
    const auto scorched = render(1);
    const auto base = scene.base;
    ASSERT_GE(scorched.size(), 4u);
    EXPECT_LT(scorched[0][0], base[0]);
    EXPECT_LT(scorched[0][1], base[1]);
    EXPECT_LT(scorched[0][2], base[2]);
    EXPECT_EQ(scorched[0][3], base[3]);
    EXPECT_GT(scorched[1][0], base[0]);
    EXPECT_LT(scorched[1][1], base[1]);
    EXPECT_NE(scorched[2], base);
    EXPECT_EQ(scorched[3], base);
    registry.get<CombustibleComponent>(fuel).set_state(BurnState::Burnt);
    EXPECT_EQ(render(2), scorched);
    EXPECT_EQ(render(2 + TraceFieldRenderMirror::regrowth_ticks - 1), scorched);
    auto recovered = scorched;
    recovered.front() = base;
    EXPECT_EQ(render(2 + TraceFieldRenderMirror::regrowth_ticks), recovered);
    decals.destroy_buffers();
}

TEST_F(FoliageRebuildTest, SimulatedTraceFieldDrivesRenderMirrorAndDecalsWithFallback) {
    Luminumbra::world::SimulatedTraceField simulated;
    ASSERT_TRUE(simulated.stamp_burn({-.5f, 2, -.5f}, 1, 0));
    ASSERT_TRUE(simulated.stamp_spill({.5f, 2, -.5f}, 1));
    ASSERT_TRUE(simulated.seed_road({1.5f, 2, -.5f}, 1));

    Luminumbra::TestSupport::MigrationCapture output(luminumbra_shieldrt::GlString(GL_RENDERER),
                                                     luminumbra_shieldrt::GlString(GL_VERSION));
    Luminumbra::TestSupport::MigrationGBuffer scene(output, false);
    ASSERT_NE(RenderProbe::Framebuffer(scene.target), 0u);
    scene.camera.Position = glm::vec3(0);
    GroundDecalPass decals;
    decals.init_shader(LUMINUMBRA_SOURCE_ROOT);
    decals.init_buffers();

    TraceEvents events;
    events.bind_simulated(&simulated);
    std::vector<glm::vec3> position;
    for (unsigned z = 0; z < scene.h; ++z) {
        for (unsigned x = 0; x < scene.w; ++x) {
            position.emplace_back(static_cast<float>(x) - .5f, 2, static_cast<float>(z) - .5f);
        }
    }
    const auto render = [&](std::uint64_t tick) {
        events.mirror.publish(tick);
        decals.update_traces(events.mirror);
        scene.reset(true, false);
        glTextureSubImage2D(RenderProbe::Name(scene.target, scene.target.position()),
                            0,
                            0,
                            0,
                            static_cast<GLsizei>(scene.w),
                            static_cast<GLsizei>(scene.h),
                            GL_RGB,
                            GL_FLOAT,
                            position.data());
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
        decals.execute(scene.ctx, true);
        return scene.read_pixels().albedo;
    };

    const auto rendered = render(1);
    const auto base = scene.base;
    ASSERT_GE(rendered.size(), 4u);
    // Scorched cell darkens albedo; spill reddens; road alters albedo; untouched stays base.
    EXPECT_LT(rendered[0][0], base[0]);
    EXPECT_GT(rendered[1][0], base[0]);
    EXPECT_NE(rendered[2], base);
    EXPECT_EQ(rendered[3], base);

    // Expiring the simulated burn clears pixel 0 while preserving spill and road.
    const std::uint64_t expiry = 1 + Luminumbra::world::SimulatedTraceField::kDefaultRegrowthTicks;
    ASSERT_EQ(simulated.advance(expiry), 1u);
    auto recovered = rendered;
    recovered.front() = base;
    EXPECT_EQ(render(expiry), recovered);

    // Unbinding restores render-only fallback cleanly.
    events.bind_simulated(nullptr);
    const auto cleared = render(expiry + 1);
    ASSERT_GE(cleared.size(), 4u);
    EXPECT_EQ(cleared[0], base);
    EXPECT_EQ(cleared[1], base);
    EXPECT_EQ(cleared[2], base);
    decals.destroy_buffers();
}

} // namespace
} // namespace FoliageTest
