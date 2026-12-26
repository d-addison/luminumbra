#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/DrawPreparation.h"
#include "luminumbra_client/rendering/PerfLeverSwitches.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"
#include "luminumbra_client/rendering/passes/LightingPass.h"
#include "luminumbra_client/rendering/passes/WaterPass.h"
#include "pass_resource_probe.h"

#include <glm/gtc/matrix_transform.hpp>

namespace VulkanTest {
namespace {

// The real water pass over a lit scene, looking straight down. The left quarter of the
// scene is nearer than the water and must hide it.
class RhiVulkanWater : public VulkanLockstep {
protected:
    static constexpr int wide = 40, high = 24;
    static constexpr float bed = 0.4f;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        gbuffer.init_gbuffer(registry, wide, high);
        lighting.init_lighting_fbo(registry, wide, high);
        water.init_shader(LUMINUMBRA_SOURCE_ROOT);
        water.init_water_fallback_textures(registry);

        // Position and normal of a sheet that ends inside the image.
        constexpr auto vertices = std::to_array<float>(
            {0, 0, 8, 0, 1, 0, 40, 0, 8, .1f, .99f, 0, 40, 0, 24, 0, .99f, .1f, 0, 0, 24, 0, 1, 0});
        constexpr auto indices = std::to_array<unsigned>({0, 1, 2, 0, 2, 3});
        glCreateBuffers(2, buffers.data());
        glNamedBufferStorage(buffers[0], sizeof(vertices), vertices.data(), 0);
        glNamedBufferStorage(buffers[1], sizeof(indices), indices.data(), 0);
        glGenVertexArrays(1, &mesh);
        glBindVertexArray(mesh);
        glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
        for (GLuint attribute : {0u, 1u}) {
            glEnableVertexAttribArray(attribute);
            glVertexAttribPointer(attribute,
                                  3,
                                  GL_FLOAT,
                                  GL_FALSE,
                                  6 * sizeof(float),
                                  reinterpret_cast<const void*>(attribute * 3 * sizeof(float)));
        }
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[1]);
        glBindVertexArray(0);
        sheet = Resources::import_geometry(registry, "water sheet", mesh);
        fill_scene();
    }
    void TearDown() override {
        water.destroy_water_fallback_textures(registry);
        lighting.destroy_lighting_fbo(registry);
        gbuffer.destroy_gbuffer(registry);
        glDeleteVertexArrays(1, &mesh);
        glDeleteBuffers(2, buffers.data());
        VulkanLockstep::TearDown();
    }

    void fill_scene() {
        const auto& lit = lighting.lighting_fbo();
        const auto& scene = gbuffer.gbuffer();
        std::vector<float> opaque, depth;
        for (int y = 0; y < high; ++y)
            for (int x = 0; x < wide; ++x) {
                const float tile = (x / 4 + y / 3) % 2 ? .2f : .7f;
                opaque.insert(opaque.end(), {tile, .1f + float(y) / high, float(x) / wide, 0});
                depth.push_back(bed - .1f * float(x) / wide);
            }
        glTextureSubImage2D(RenderProbe::Name(lit, lit.scene.opaque),
                            0,
                            0,
                            0,
                            wide,
                            high,
                            GL_RGBA,
                            GL_FLOAT,
                            opaque.data());
        glTextureSubImage2D(RenderProbe::DepthImage(scene),
                            0,
                            0,
                            0,
                            wide,
                            high,
                            GL_DEPTH_COMPONENT,
                            GL_FLOAT,
                            depth.data());
        const std::array still{0.f, 0.f, 0.f, 0.f};
        glClearTexImage(
            RenderProbe::Name(scene, scene.motion()), 0, GL_RGBA, GL_FLOAT, still.data());

        const auto target_name = RenderProbe::Framebuffer(lit);
        const std::array background{.05f, .1f, .15f, .5f};
        const float nearer = .9f;
        glDepthMask(GL_TRUE);
        glClearNamedFramebufferfv(target_name, GL_COLOR, 0, background.data());
        glClearNamedFramebufferfv(target_name, GL_DEPTH, 0, &bed);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, wide / 4, high);
        glClearNamedFramebufferfv(target_name, GL_DEPTH, 0, &nearer);
        glDisable(GL_SCISSOR_TEST);
    }

    WaterDrawStats run(const WaterPassInput& input, bool visibility = false, float offset = 0) {
        const Camera camera({20 + offset, 10, 12}, {0, 0, -1}, -90, -89);
        glm::mat4 projection(0);
        projection[0][0] = 1.f / 20;
        projection[1][1] = 1.f / 12;
        projection[2][2] = 1.f / 20;
        projection[3][2] = projection[3][3] = 1;
        RenderContext context;
        context.registry = &registry;
        context.camera = &camera;
        context.view = glm::lookAt(camera.Position, glm::vec3(20 + offset, 0, 12), {0, 0, -1});
        context.projection = context.gbuffer_projection = projection;
        context.gbuffer_inverse_projection = glm::inverse(projection);
        context.far_world_ladder = true;
        context.screen_width = context.internal_width = wide;
        context.screen_height = context.internal_height = high;
        context.fullscreen.quad = quad;
        context.fullscreen.scene = lighting.lighting_fbo().scene;
        context.fullscreen.sampled_depth = gbuffer.gbuffer().depth();
        context.motion_vectors = gbuffer.gbuffer().motion();
        context.prev_view_proj =
            glm::translate(glm::mat4(1), glm::vec3(.05f, .02f, 0)) * projection * context.view;
        context.time_seconds = 1.5f + offset;
        context.prev_time = 1.45f + offset;
        context.motion_history_valid = true;
        context.sun.direction = glm::normalize(glm::vec3(0, -1, -.5f));
        context.sun.color = glm::vec3(1);
        context.sun.intensity = 1;
        WaterDrawStats stats;
        lockstep([&] { stats = water.execute(context, input, camera, visibility); });
        return stats;
    }

    WaterPassInput sheets(int count = 1) const {
        WaterPassInput input;
        for (int i = 0; i < count; ++i)
            input.draw_items.push_back(
                {glm::translate(glm::mat4(1), glm::vec3(0, .5f * float(i), 6.f * float(i))),
                 sheet,
                 6});
        input.flow_velocity = {2, 0};
        return input;
    }

    // A pixel in the hidden quarter, and one in the open water beside it.
    float color_at(int x, int y, int channel) const {
        const auto values = gl_values(lighting.lighting_fbo().scene.color);
        return values[static_cast<std::size_t>((y * wide + x) * 4 + channel)];
    }

    GBufferPass gbuffer;
    LightingPass lighting;
    WaterPass water;
    std::array<GLuint, 2> buffers{};
    GLuint mesh = 0;
    Rhi::GeometryHandle sheet;
};

TEST_F(RhiVulkanWater, MatchesTheSurfacePatternAndMotion) {
    image_tolerance = 2e-3f;
    const auto stats = run(sheets());
    EXPECT_EQ(stats.water_draws, 1u);
    EXPECT_TRUE(water.motion_written());
    // The scene hides the water at the left, and the water covers it at the right.
    EXPECT_FLOAT_EQ(color_at(4, 6, 3), .5f);
    EXPECT_LT(color_at(24, 6, 3), .45f);
    expect_detail(gl_values(lighting.lighting_fbo().scene.color), .1f, "water color");
    expect_detail(gl_values(gbuffer.gbuffer().motion()), 1e-3f, "water motion");
}

TEST_F(RhiVulkanWater, DrawPreparationPreservesColorAndMotionOnBothDevices) {
    image_tolerance = 2e-3f;
    WaterDrawPreparation cached, reference;
    DrawPreparationStats hits, baseline;
    const auto enabled = PerfLeverSwitches::Parse("");
    const auto disabled = PerfLeverSwitches::Parse("draw_preparation_reuse");
    ASSERT_TRUE(disabled.Error().empty());
    Rhi::SceneStorage scene(registry);
    struct Owner {
        Luminumbra::ChunkID id;
        Luminumbra::IVec3 coords;
    };
    std::vector<Owner> chunks{{1, {0, 0, 0}}};
    WaterDrawPreparation::Inputs inputs{1, true, false, true};
    std::size_t created = 0, grown = 0, reused = 0, failures = 0;
    const auto publish = [&](Owner owner, std::uint32_t version, float level) {
        Rhi::ChunkMeshPayload payload;
        payload.mesh_version = version;
        payload.vertices = {{{0, level, 8}, {0, 1, 0}, 0u},
                            {{16, level, 8}, {.1f, .99f, 0}, 0u},
                            {{16, level, 16}, {0, .99f, .1f}, 0u},
                            {{0, level, 16}, {0, 1, 0}, 0u}};
        payload.indices = {0, 1, 2, 0, 2, 3};
        scene.upload_water_mesh(
            owner.id, owner.coords, payload, true, false, {created, grown, reused, failures});
        EXPECT_EQ(failures, 0u);
    };
    const auto compare = [&](float offset, bool expect_hit, std::size_t expected_count) {
        SCOPED_TRACE(baseline.water_lists_rebuilt);
        const auto before = hits.water_lists_reused;
        constexpr auto lever = PerfLever::DrawPreparationReuse;
        cached.prepare(chunks, scene, inputs, enabled.Enabled(lever), hits);
        reference.prepare(chunks, scene, inputs, disabled.Enabled(lever), baseline);
        const auto& retained = cached.input();
        const auto& rebuilt = reference.input();
        EXPECT_EQ(hits.water_lists_reused - before, expect_hit ? 1u : 0u);
        ASSERT_EQ(rebuilt.draw_items.size(), expected_count);
        ASSERT_EQ(retained.draw_items.size(), rebuilt.draw_items.size());
        for (std::size_t i = 0; i < rebuilt.draw_items.size(); ++i) {
            const auto& item = retained.draw_items.at(i);
            const auto& expected = rebuilt.draw_items.at(i);
            EXPECT_EQ(item.model, expected.model);
            EXPECT_EQ(item.geometry, expected.geometry);
            EXPECT_EQ(item.geometry, scene.water.at(chunks.at(i).id).geometry);
            EXPECT_EQ(item.element_count, expected.element_count);
        }
        if (rebuilt.draw_items.empty()) {
            return;
        }
        const auto pixels = [&](const WaterPassInput& prepared) {
            fill_scene();
            const auto stats = run(prepared, false, offset);
            EXPECT_EQ(stats.water_draws, prepared.draw_items.size());
            EXPECT_TRUE(water.motion_written());
            const auto color =
                attachment(RenderProbe::Framebuffer(lighting.lighting_fbo()), GL_COLOR_ATTACHMENT0);
            const auto motion = gbuffer.gbuffer().motion();
            return std::to_array(
                {gl_values(color), gl_values(motion), vulkan_values(color), vulkan_values(motion)});
        };
        const auto expected_pixels = pixels(rebuilt);
        for (const auto& values : expected_pixels) {
            expect_detail(values, 1e-3f, "prepared water color or motion");
        }
        EXPECT_EQ(pixels(retained), expected_pixels);
    };
    publish(chunks.front(), 1, 0);
    compare(0, false, 1);
    compare(1, true, 1);
    chunks.push_back({2, {1, 0, 0}});
    publish(chunks.back(), 1, 0);
    ++inputs.chunk_order;
    compare(1, false, 2);
    std::swap(chunks.front(), chunks.back());
    ++inputs.chunk_order;
    compare(1, false, 2);
    compare(0, true, 2);
    publish(chunks.front(), 2, .5f);
    compare(0, false, 2);
    inputs.enabled = false;
    compare(0, false, 0);
    inputs.enabled = true;
    compare(0, false, 2);
    inputs.ladder = true;
    compare(0, false, 2);
    inputs.shader_ready = false;
    compare(0, false, 0);
    inputs.shader_ready = true;
    compare(0, false, 2);
    scene.clear();
    compare(0, false, 0);
    publish(chunks.front(), 2, .5f);
    publish(chunks.back(), 1, 0);
    compare(0, false, 2);
    compare(1, true, 2);
    EXPECT_EQ(hits.water_lists_reused, 3u);
    EXPECT_EQ(hits.water_lists_rebuilt, 11u);
    EXPECT_EQ(baseline.water_lists_reused, 0u);
    EXPECT_EQ(baseline.water_lists_rebuilt, 14u);
}

TEST_F(RhiVulkanWater, BlendsOverlappingSheetsInTheirOrder) {
    image_tolerance = 2e-3f;
    auto input = sheets(2);
    input.draw_items.insert(input.draw_items.begin() + 1, {glm::mat4(1), sheet, 0});
    const auto stats = run(input);
    EXPECT_EQ(stats.water_draws, 2u); // The empty one is skipped.
    EXPECT_EQ(stats.water_indices, 12u);
}

TEST_F(RhiVulkanWater, MatchesTheVisibleWaterMask) {
    image_tolerance = 2e-3f;
    run(sheets(), true);
    const auto& mask = water.visibility_mask();
    ASSERT_TRUE(mask.valid());
    EXPECT_GT(mask.visible_pixels_in_target(), 0u);
    EXPECT_NE(std::ranges::find(mask.pixels, 0), mask.pixels.end());
}

TEST_F(RhiVulkanWater, AnswersAnEmptyWaterListAlike) {
    const auto stats = run({}, true);
    EXPECT_EQ(stats.water_draws, 0u);
    EXPECT_FALSE(water.motion_written());
}

} // namespace
} // namespace VulkanTest
