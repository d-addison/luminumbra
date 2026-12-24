#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/passes/WaterfallPass.h"

#include <glm/gtc/matrix_transform.hpp>

namespace VulkanTest {
namespace {

// The production waterfall program and geometry, drawn straight on. World X and Y map
// to the image, and larger Z is nearer.
class RhiVulkanWaterfall : public VulkanLockstep {
protected:
    static constexpr int wide = 40, high = 24;
    static constexpr std::size_t sites = 3;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.shader() && pass.shader()->IsValid());

        // Each sheet spans 12 units. The second one overlaps the first.
        for (std::size_t site = 0; site < sites; ++site) {
            const float left = 2.f + 10.f * static_cast<float>(site);
            const float depth = .4f + .1f * static_cast<float>(site);
            add_quad(left, 6, 12, 14, depth, {0, 0, 1});
            add_quad(left - 1, 2, 14, 4, depth, {0, 1, 0});
        }
        geometry.begin(sites);
        geometry.append(vertices);
        ASSERT_TRUE(geometry.handle());
        const std::span<const std::byte> contents[] = {std::as_bytes(std::span(vertices))};
        ASSERT_TRUE(draws->bind_mesh(
            geometry.handle(),
            {{{0, 0, 3}, {1, 0, 3, Diligent::VT_FLOAT32, false, 12}}, {{6 * sizeof(float)}}},
            contents));

        glCreateTextures(GL_TEXTURE_2D, 2, images.data());
        names.insert(names.end(), images.begin(), images.end());
        glTextureStorage2D(images[0], 1, GL_RGBA16F, wide, high);
        glTextureStorage2D(images[1], 1, GL_DEPTH_COMPONENT32F, wide, high);
        glCreateFramebuffers(1, &frame);
        glNamedFramebufferTexture(frame, GL_COLOR_ATTACHMENT0, images[0], 0);
        glNamedFramebufferTexture(frame, GL_DEPTH_ATTACHMENT, images[1], 0);
        scene = Resources::import_target(registry, "waterfall scene", frame);
        const std::array background{.05f, .1f, .15f, .5f};
        glDepthMask(GL_TRUE);
        glClearNamedFramebufferfv(frame, GL_COLOR, 0, background.data());
        // The cliff touches the first sheet and hides the bottom rows of all of them.
        glClearNamedFramebufferfv(frame, GL_DEPTH, 0, &cliff);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, wide, 3);
        const float nearer = .95f;
        glClearNamedFramebufferfv(frame, GL_DEPTH, 0, &nearer);
        glDisable(GL_SCISSOR_TEST);
    }
    void TearDown() override {
        glDeleteFramebuffers(1, &frame);
        geometry.reset();
        VulkanLockstep::TearDown();
    }

    void add_quad(float left, float bottom, float span, float rise, float z, glm::vec3 normal) {
        const float right = left + span, top = bottom + rise;
        for (const auto& corner : {glm::vec2(left, bottom),
                                   {right, bottom},
                                   {right, top},
                                   {left, bottom},
                                   {right, top},
                                   {left, top}})
            vertices.insert(vertices.end(), {corner.x, corner.y, z, normal.x, normal.y, normal.z});
    }

    Rhi::WaterfallSheet sheet(std::size_t index) const {
        const float left = 2.f + 10.f * static_cast<float>(index);
        return {index,
                {.live_factor = 1.f - .25f * static_cast<float>(index),
                 .crest_y = 20,
                 .foot_y = 5,
                 .frame = {left + 6, 0, 0, 1},
                 .extent = {6, 1, 7}}};
    }

    bool run(std::span<const Rhi::WaterfallSheet> sheets, unsigned drawn_width = wide) {
        const auto write = [](Rhi::ProgramHandle program) {
            const auto projection = glm::translate(glm::mat4(1), glm::vec3(-1, -1, 0)) *
                                    glm::scale(glm::mat4(1), glm::vec3(2.f / wide, 2.f / high, 1));
            Rhi::set_uniform(program, "model", glm::mat4(1));
            Rhi::set_uniform(program, "view", glm::mat4(1));
            Rhi::set_uniform(program, "projection", projection);
            Rhi::set_uniform(program, "normalMatrix", glm::mat3(1));
            Rhi::set_uniform(program, "u_time", 1.5f);
            Rhi::set_uniform(program, "u_camera_pos", glm::vec3(20, 12, 30));
            Rhi::set_uniform(program, "u_sun_color", glm::vec3(1, .9f, .8f));
            Rhi::set_uniform(program, "u_scene_light", glm::vec3(.8f));
        };
        submitted = {};
        const Rhi::WaterfallDraw command{.resources = registry,
                                         .target = scene,
                                         .window = to_window,
                                         .extent = {drawn_width, high},
                                         .program = pass.shader()->handle(),
                                         .bindings = bindings,
                                         .geometry = geometry.handle(),
                                         .sheets = sheets,
                                         .submitted = submitted,
                                         .write = Rhi::ParameterWriter(write),
                                         .diagnostic_source = pass.shader().get()};
        bool accepted = false;
        lockstep([&] { accepted = Rhi::current_device().graphics().draw_waterfalls(command); });
        return accepted;
    }

    std::vector<float> colors() const {
        std::vector<float> result(std::size_t{wide} * high * 4);
        glGetTextureImage(images[0],
                          0,
                          GL_RGBA,
                          GL_FLOAT,
                          static_cast<GLsizei>(result.size() * sizeof(float)),
                          result.data());
        return result;
    }

    static constexpr float cliff = .4f;
    WaterfallPass pass;
    Rhi::WaterfallGeometry geometry;
    Rhi::WaterfallBindings bindings;
    std::vector<float> vertices;
    std::array<GLuint, 2> images{};
    GLuint frame = 0;
    Rhi::TargetHandle scene;
    bool to_window = false;
    std::array<unsigned char, sites> submitted{};
};

TEST_F(RhiVulkanWaterfall, BlendsEverySheetAndPool) {
    image_tolerance = 4e-3f;
    const std::array all{sheet(0), sheet(1), sheet(2)};
    EXPECT_TRUE(run(all));
    EXPECT_EQ(submitted, (std::array<unsigned char, sites>{1, 1, 1}));
    const auto values = colors();
    expect_detail(values, .2f, "waterfall color");
    // The first sheet lies exactly on the cliff, so only the depth bias shows it.
    const auto pixel = [&](int x, int y) {
        return values[static_cast<std::size_t>((y * wide + x) * 4)];
    };
    EXPECT_NE(pixel(6, 14), .05f);
    EXPECT_NEAR(pixel(6, 1), .05f, 1e-3f); // Hidden by the nearer rows.
}

TEST_F(RhiVulkanWaterfall, SkipsTheSitesThatAreDry) {
    image_tolerance = 4e-3f;
    const std::array last{sheet(2)};
    EXPECT_TRUE(run(last));
    EXPECT_EQ(submitted, (std::array<unsigned char, sites>{0, 0, 1}));
    EXPECT_TRUE(run({}));
    EXPECT_EQ(submitted, (std::array<unsigned char, sites>{}));
}

TEST_F(RhiVulkanWaterfall, FallsStraightIntoTheWindow) {
    glfwSetWindowSize(glfwGetCurrentContext(), wide, high);
    const std::array all{sheet(0), sheet(1), sheet(2)};
    expect_accepted = false;
    to_window = true; // While it still names an image.
    EXPECT_FALSE(run(all));
    expect_accepted = true;
    scene = {};
    open_window(wide, high);
    clear_windows({0, 0, 0, 1});
    image_tolerance = 1.5f / 255;
    EXPECT_TRUE(run(all));
    EXPECT_EQ(submitted, (std::array<unsigned char, sites>{1, 1, 1}));
}

TEST_F(RhiVulkanWaterfall, RefusesAWrongOrderSiteOrSize) {
    expect_accepted = false;
    const std::array reversed{sheet(1), sheet(0)};
    EXPECT_FALSE(run(reversed));
    const std::array repeated{sheet(1), sheet(1)};
    EXPECT_FALSE(run(repeated));
    const std::array unknown{sheet(sites)};
    EXPECT_FALSE(run(unknown));
    const std::array first{sheet(0)};
    EXPECT_FALSE(run(first, wide - 1));
    EXPECT_EQ(submitted, (std::array<unsigned char, sites>{}));
}

} // namespace
} // namespace VulkanTest
