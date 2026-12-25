// The captures that read a frame back or draw it again, on Vulkan: coverage, parity and the
// replay of the far world.
#include "luminumbra_client/rendering/FarWorldReplay.h"
#include "luminumbra_client/rendering/passes/AerialPass.h"
#include "rendering/rhi/Compute.h"
#include "rendering/rhi/CoverageCapture.h"
#include "rendering/rhi/ParityTargets.h"
#include "rendering/rhi/Program.h"
#include "rendering/rhi/Replay.h"
#include "rendering/rhi/SceneStorage.h"
#include "vulkan_scene_fixture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <string>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using Rhi::StorageFormat;
using VulkanTest::Texel;

class RhiVulkanCapture : public VulkanTest::VulkanScene {
protected:
    // Values of the first texel of each layer, by the name of the plane.
    using Seen = std::map<std::string, std::vector<std::vector<float>>>;
    static Rhi::CoverageSink keep(Seen& seen) {
        return [&seen](const Rhi::CoveragePlane& plane) {
            auto& layers = seen[plane.name];
            if (!plane.texture)
                return true;
            EXPECT_EQ(plane.layer, layers.size()) << plane.name;
            EXPECT_EQ(plane.values.size(),
                      std::size_t{plane.extent.width} * plane.extent.height *
                          static_cast<std::size_t>(plane.channels))
                << plane.name;
            layers.emplace_back(plane.values.begin(), plane.values.begin() + plane.channels);
            return true;
        };
    }

    // A frame under water: one color everywhere, and thicker where the ground is far.
    void open_fog() {
        scene.emplace(resources());
        ASSERT_TRUE(scene->init_screen_quad()) << draws->last_refusal();
        lit = image<std::array<u16, 4>>("lighting_color", StorageFormat::RGBA16F, {{}}, wide, high);
        context.fullscreen.scene.color = lit;
        context.fullscreen.scene.target =
            Rhi::PassResources::current()->create_target({{&lit, 1}, {}, {}});
        ASSERT_TRUE(context.fullscreen.scene.target);
        context.fullscreen.sampled_depth =
            image<float>("nearest_depth", StorageFormat::R32F, {0.f}, wide, high);
        context.fullscreen.quad = scene->screen();
        context.sky_view =
            image<Texel>("sky_view_lut", StorageFormat::RGBA8Unorm, {{51, 0, 0, 255}});
        context.transmittance =
            image<Texel>("transmittance_lut", StorageFormat::RGBA8Unorm, {{0, 255, 0, 255}});
        context.sky_lut_ready = true;
        context.underwater_factor = 1;
        aerial.init_shader(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(aerial.shader() && aerial.shader()->IsValid());
        fog();
    }
    void fog() {
        const auto before = draws->draws();
        aerial.execute(context);
        ASSERT_EQ(draws->draws(), before + 1) << draws->last_refusal();
    }
    void close_fog() {
        aerial.reset_shader();
        Rhi::PassResources::current()->release(context.fullscreen.scene.target);
        scene.reset();
    }
    std::vector<std::array<u16, 4>> texels() {
        std::vector<std::array<u16, 4>> result(std::size_t{wide} * high);
        EXPECT_TRUE(
            Rhi::PassResources::current()->read(lit, 0, std::as_writable_bytes(std::span(result))));
        return result;
    }
    float uniform(const char* name) {
        const auto values = Rhi::capture_coverage_uniforms(aerial.shader()->handle());
        const auto found = values.find(name);
        if (found == values.end()) {
            ADD_FAILURE() << name << " is missing in " << values.dump();
            return std::numeric_limits<float>::quiet_NaN();
        }
        return found->is_array() ? found->at(0).get<float>() : found->get<float>();
    }

    std::optional<Rhi::SceneStorage> scene;
    Rhi::TextureHandle lit;
    AerialPass aerial;
};

TEST_F(RhiVulkanCapture, ReadsOnlyALivingGBuffer) {
    ASSERT_NO_FATAL_FAILURE(open_scene());
    draw_scene();
    const Rhi::Extent extent{wide, high};
    EXPECT_TRUE(Rhi::coverage_target_valid(pass.gbuffer(), extent));
    EXPECT_FALSE(Rhi::coverage_target_valid(pass.gbuffer(), {high, wide}));
    auto other = pass.gbuffer();
    other.images[1] = other.images[5] = {};
    EXPECT_FALSE(Rhi::coverage_target_valid(other, extent));

    float depth = std::numeric_limits<float>::quiet_NaN();
    Rhi::read_coverage_peak(other, extent, depth);
    EXPECT_TRUE(std::isnan(depth));
    Rhi::read_coverage_peak(pass.gbuffer(), extent, depth);
    EXPECT_EQ(depth, 0) << "nothing was drawn, and zero is the farthest";

    const auto stale = pass.gbuffer();
    close_scene();
    EXPECT_FALSE(Rhi::coverage_target_valid(stale, extent));
    depth = std::numeric_limits<float>::quiet_NaN();
    Rhi::read_coverage_peak(stale, extent, depth);
    EXPECT_TRUE(std::isnan(depth));
}

TEST_F(RhiVulkanCapture, ReadsEverySliceAndRefusesWrongVolumes) {
    Rhi::StorageImage volume;
    const auto allocate = [&](Rhi::ImageFormat format, u32 layers, Rhi::ViewDimension dimension) {
        return volume.allocate({format, 3, 2, layers, 1, dimension}, "coverage.volume");
    };
    Seen seen;
    const auto capture = [&](Rhi::TextureHandle handle) {
        seen.clear();
        return Rhi::capture_coverage_sources(context, handle, {}, keep(seen));
    };
    using enum Rhi::ViewDimension;
    ASSERT_TRUE(allocate(Rhi::ImageFormat::R32Float, 1, Volume3D));
    EXPECT_FALSE(capture(volume.handle())) << "one channel";
    ASSERT_TRUE(allocate(Rhi::ImageFormat::Rgba16Float, 1, Image2D));
    EXPECT_FALSE(capture(volume.handle())) << "no volume";
    ASSERT_TRUE(allocate(Rhi::ImageFormat::Rgba16Float, 65, Volume3D));
    const auto retired = volume.handle();
    EXPECT_FALSE(capture(retired)) << "too deep";
    ASSERT_TRUE(allocate(Rhi::ImageFormat::Rgba16Float, 4, Volume3D));
    EXPECT_FALSE(capture(retired)) << "gone";
    EXPECT_TRUE(seen["fog-inscatter"].empty());

    // Each slice has its own value.
    std::vector<float> values;
    for (int slice = 0; slice < 4; ++slice)
        for (int texel = 0; texel < 6; ++texel)
            values.insert(values.end(), {.25f * float(slice), .5f, 2, .75f - .25f * float(slice)});
    ASSERT_TRUE(Rhi::PassResources::current()->write(volume.handle(), values));
    context.shadow_tint_array = {};
    ASSERT_TRUE(capture(volume.handle())) << draws->last_refusal();
    ASSERT_EQ(seen["fog-inscatter"].size(), 4u);
    ASSERT_EQ(seen["fog-transmittance"].size(), 4u);
    for (std::size_t slice = 0; slice < 4; ++slice) {
        const auto step = .25f * float(slice);
        EXPECT_EQ(seen["fog-inscatter"][slice], (std::vector{step, .5f, 2.f}));
        EXPECT_EQ(seen["fog-transmittance"][slice], (std::vector{.75f - step}));
    }
    for (const auto* missing : {"lit-scene", "sky-view", "ambient-ssao", "shadow-depth"})
        EXPECT_TRUE(seen.contains(missing) && seen[missing].empty()) << missing;

    unsigned visits = 0;
    EXPECT_FALSE(Rhi::capture_coverage_sources(
        context, volume.handle(), {}, [&](const Rhi::CoveragePlane& plane) {
            return !plane.texture || ++visits < 2;
        }));
    EXPECT_EQ(visits, 2u) << "the capture goes on after the sink asked it to stop";
}

TEST_F(RhiVulkanCapture, DrawsTheFogOfTheFrameAgain) {
    ASSERT_NO_FATAL_FAILURE(open_fog());
    const auto frame = texels();
    Seen seen;
    const auto program = aerial.shader()->handle();
    ASSERT_TRUE(Rhi::capture_coverage_sources(context, {}, program, keep(seen)))
        << draws->last_refusal();
    ASSERT_EQ(seen["aerial-inscatter"].size(), 1u);
    ASSERT_EQ(seen["aerial-opacity"].size(), 1u);
    // The color comes unblended, so it is the one in the shader.
    const auto& color = seen["aerial-inscatter"][0];
    EXPECT_NEAR(color[0], .04f, 1e-5f);
    EXPECT_NEAR(color[1], .18f, 1e-5f);
    EXPECT_NEAR(color[2], .26f, 1e-5f);
    EXPECT_NEAR(seen["aerial-opacity"][0][0], .92f, 1e-5f);
    EXPECT_NEAR(seen["sky-view"].at(0).at(0), .2f, 1e-5f);
    EXPECT_NEAR(seen["transmittance"].at(0).at(1), 1, 1e-5f);
    EXPECT_EQ(texels(), frame) << "the capture must not touch the picture";

    EXPECT_EQ(uniform("u_underwater"), 1);
    EXPECT_EQ(uniform("u_volumetricMode"), 0);
    const auto values = Rhi::capture_coverage_uniforms(program);
    EXPECT_EQ(values.at("u_inverseView").size(), 16u);
    EXPECT_EQ(values.at("u_viewPos").size(), 3u);
    EXPECT_TRUE(Rhi::capture_coverage_uniforms({}).empty());

    // Without the sky the fog cannot be drawn again, and the receipt must not pass.
    const auto sky = std::exchange(context.sky_view, {});
    seen.clear();
    EXPECT_FALSE(Rhi::capture_coverage_sources(context, {}, program, keep(seen)));
    context.sky_view = sky;
    close_fog();
    EXPECT_EQ(Rhi::capture_coverage_uniforms(program).value("status", ""), "invalid_program");
}

TEST_F(RhiVulkanCapture, PutsTheParametersBackAfterAReplay) {
    ASSERT_NO_FATAL_FAILURE(open_fog());
    const auto replay = Rhi::make_replay_state();
    ASSERT_TRUE(replay);
    replay->Save();
    context.underwater_factor = 0;
    context.aerial_density = .5f;
    fog();
    EXPECT_EQ(uniform("u_underwater"), 0);
    EXPECT_EQ(uniform("u_aerialDensity"), .5f);
    replay->PreserveObject(ReplayObjectKind::VertexArray, 1);
    replay->Restore();
    EXPECT_EQ(uniform("u_underwater"), 1);
    EXPECT_NE(uniform("u_aerialDensity"), .5f);

    // A program that went away in between is left alone.
    replay->Save();
    close_fog();
    replay->Restore();
}

TEST_F(RhiVulkanCapture, GivesTheParityFramesATargetOfTheirOwn) {
    std::weak_ptr<const RenderResourceRegistry> owner;
    {
        ASSERT_TRUE(Rhi::ParityTargets::clean());
        Rhi::ParityTargets targets(resources());
        const Rhi::Extent extent{wide, high};
        const auto target = targets.create_rgba(extent);
        ASSERT_TRUE(target);
        const auto output = targets.output(target, extent);
        EXPECT_EQ(output.extent.width, wide);
        EXPECT_EQ(output.extent.height, high);
        EXPECT_EQ(output.preview, target);
        EXPECT_EQ(output.external, 0u);
        owner = output.owner;
        ASSERT_FALSE(owner.expired());
        EXPECT_TRUE(owner.lock()->valid(target));
        EXPECT_FALSE(targets.output({}, extent).extent.width);

        const auto* made = draws->images().find(target);
        ASSERT_TRUE(made && made->color);
        const float color[4] = {.2f, .4f, .6f, 1};
        auto* view = made->color->GetDefaultView(Diligent::TEXTURE_VIEW_RENDER_TARGET);
        auto& commands = device->context();
        constexpr auto transition = Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
        commands.SetRenderTargets(1, &view, nullptr, transition);
        commands.ClearRenderTarget(view, color, transition);
        commands.SetRenderTargets(
            0, nullptr, nullptr, Diligent::RESOURCE_STATE_TRANSITION_MODE_NONE);
        std::vector<std::uint8_t> pixels(std::size_t{wide} * high * 4);
        ASSERT_TRUE(targets.read_rgba(target, extent, pixels)) << draws->last_refusal();
        EXPECT_EQ((Texel{pixels[0], pixels[1], pixels[2], pixels[3]}), (Texel{51, 102, 153, 255}));
        EXPECT_FALSE(targets.read_rgba(target, {high, wide}, pixels));
        EXPECT_FALSE(targets.read_rgba({}, extent, pixels));
        EXPECT_TRUE(Rhi::ParityTargets::clean());
    }
    EXPECT_TRUE(owner.expired()) << "a frame may still try to draw into the capture";
}
} // namespace
