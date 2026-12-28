#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/SkyAtmosphereLut.h"
#include "luminumbra_client/rendering/rhi/PassResources.h"
#include "rhi_vulkan_pass_fixture.h"

#include <glm/gtc/packing.hpp>
#include <optional>

// The sky tables, made by the same code on both devices.
namespace VulkanTest {
namespace {
using Table = std::vector<glm::vec3>;

class RhiVulkanAtmosphere : public RhiVulkanPass {
protected:
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(RhiVulkanPass::SetUp());
        reference.emplace();
        sky.emplace();
    }
    void TearDown() override {
        reference.reset();
        sky.reset();
        RhiVulkanPass::TearDown();
    }

    template<class Run>
    void on_both(const Run& run) {
        run(*reference);
        const Rhi::DeviceScope scope(*draws);
        run(*sky);
    }
    static Table gl_table(GLuint texture, int wide, int high) {
        Table values(static_cast<std::size_t>(wide * high));
        glGetTextureImage(texture,
                          0,
                          GL_RGB,
                          GL_FLOAT,
                          static_cast<GLsizei>(values.size() * sizeof(glm::vec3)),
                          values.data());
        return values;
    }
    Table table(Rhi::TextureHandle handle) const {
        auto* image = draws->texture(handle);
        EXPECT_TRUE(image);
        const auto bytes = image ? vulkan->read(*image, 8) : std::vector<std::byte>{};
        std::vector<std::uint16_t> halves(bytes.size() / 2);
        std::memcpy(halves.data(), bytes.data(), halves.size() * 2);
        Table values;
        for (std::size_t i = 0; i + 3 < halves.size(); i += 4)
            values.emplace_back(glm::unpackHalf1x16(halves[i]),
                                glm::unpackHalf1x16(halves[i + 1]),
                                glm::unpackHalf1x16(halves[i + 2]));
        return values;
    }
    std::pair<Table, Table> published() const {
        auto context = std::make_unique<RenderContext>();
        RenderResourceRegistry resources;
        context->registry = &resources;
        sky->populate_sky(*context);
        return {table(context->transmittance), table(context->sky_view)};
    }
    static void expect_close(const Table& actual, const Table& expected) {
        ASSERT_EQ(actual.size(), expected.size());
        float highest = 0;
        for (const auto& value : expected)
            highest = std::max({highest, value.r, value.g, value.b});
        ASSERT_GT(highest, 0);
        for (std::size_t i = 0; i < actual.size(); ++i)
            for (int channel = 0; channel < 3; ++channel)
                ASSERT_NEAR(actual[i][channel], expected[i][channel], highest * 2e-3f)
                    << i << " channel " << channel;
    }
    void expect_same_sky() const {
        using Lut = SkyAtmosphereLut;
        const auto [transmittance, view] = published();
        expect_close(transmittance,
                     gl_table(reference->transmittance_texture(),
                              Lut::kTransmittanceWidth,
                              Lut::kTransmittanceHeight));
        expect_close(
            view, gl_table(reference->sky_view_texture(), Lut::kSkyViewWidth, Lut::kSkyViewHeight));
        for (int channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(sky->sky_ambient()[channel], reference->sky_ambient()[channel], 2e-3f);
        EXPECT_EQ(sky->sky_view_sun_dir(), reference->sky_view_sun_dir());
    }

    static constexpr auto deferred = SkyAtmosphereLut::Publication::Deferred;
    static constexpr auto same_frame =
        SkyAtmosphereLut::select_publication({.interactive = true, .capture = true});
    const glm::vec3 noon{0, 1, 0}, dusk = glm::normalize(glm::vec3(-1, .05f, -.2f));
    std::optional<SkyAtmosphereLut> reference, sky;
};

TEST_F(RhiVulkanAtmosphere, MatchesTheTablesMadeOnTheCpu) {
    on_both([&](auto& lut) { ASSERT_TRUE(lut.initialize(noon)); });
    expect_same_sky();
    on_both([&](auto& lut) { ASSERT_TRUE(lut.refresh_sky_view(dusk, nullptr, same_frame)); });
    expect_same_sky();
    EXPECT_EQ(sky->completed_synchronous_tag(), 0u);
}

TEST_F(RhiVulkanAtmosphere, MatchesTheTablesMadeOnTheGpu) {
    on_both([&](auto& lut) {
        lut.set_gpu_skyview_enabled(true);
        lut.prewarm_gpu_compute();
        ASSERT_TRUE(lut.initialize(noon));
        // Zero would mean that the CPU had to step in.
        ASSERT_NE(lut.completed_synchronous_tag(), 0u);
    });
    expect_same_sky();
    const auto tag = sky->completed_synchronous_tag();
    on_both([&](auto& lut) { ASSERT_TRUE(lut.refresh_sky_view(dusk, nullptr, same_frame)); });
    EXPECT_GT(sky->completed_synchronous_tag(), tag);
    expect_same_sky();
}

TEST_F(RhiVulkanAtmosphere, PublishesALateTableOnlyWhenItIsDone) {
    const Rhi::DeviceScope scope(*draws);
    sky->set_gpu_skyview_enabled(true);
    ASSERT_TRUE(sky->initialize(noon));
    const auto before = published().second;
    const auto ambient = sky->sky_ambient();
    ASSERT_FALSE(sky->refresh_sky_view(dusk, nullptr, deferred));
    ASSERT_TRUE(sky->readback_pending());
    // Nothing was handed to the device yet, so it cannot be done.
    ASSERT_FALSE(sky->refresh_sky_view(noon, nullptr, deferred));
    EXPECT_EQ(sky->sky_ambient(), ambient);
    EXPECT_EQ(published().second, before);
    vulkan->finish();
    ASSERT_TRUE(sky->refresh_sky_view(noon, nullptr, deferred));
    EXPECT_FALSE(sky->readback_pending());
    EXPECT_TRUE(sky->deferred_mapping_retained());
    EXPECT_EQ(sky->sky_view_sun_dir(), dusk);
    const auto late = published().second;
    const auto late_ambient = sky->sky_ambient();
    EXPECT_NE(late, before);
    // The same table as one that is waited for.
    ASSERT_TRUE(sky->refresh_sky_view(noon, nullptr, same_frame));
    EXPECT_EQ(published().second, before);
    ASSERT_TRUE(sky->refresh_sky_view(dusk, nullptr, same_frame));
    EXPECT_EQ(published().second, late);
    EXPECT_EQ(sky->sky_ambient(), late_ambient);

    // Whoever drops a late table never sees it.
    ASSERT_FALSE(sky->refresh_sky_view(noon, nullptr, deferred));
    sky->discard_pending_readback();
    EXPECT_FALSE(sky->readback_pending());
    EXPECT_FALSE(sky->deferred_mapping_retained());
    vulkan->finish();
    EXPECT_EQ(sky->sky_view_sun_dir(), dusk);
    sky->destroy();
    EXPECT_FALSE(sky->ready());
}

TEST_F(RhiVulkanAtmosphere, HasNoTablesOnALostDevice) {
    vulkan->lose("removed by the test");
    const Rhi::DeviceScope scope(*draws);
    EXPECT_FALSE(sky->initialize(noon));
    EXPECT_FALSE(sky->ready());
}
} // namespace
} // namespace VulkanTest
