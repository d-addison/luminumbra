#include "rhi_vulkan_terrain.h"

#include "../support/UniqueTempPath.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/GBufferTargets.h"
#include "luminumbra_client/rendering/LocalShadows.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_client/rendering/PerfLeverProbe.h"
#include "luminumbra_client/rendering/Shader.h"
#include "luminumbra_client/rendering/StaticCasters.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"
#include "luminumbra_client/rendering/passes/LocalShadowPass.h"
#include "luminumbra_client/rendering/passes/ShadowPass.h"
#include "luminumbra_client/rendering/passes/StaticDrawPass.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "pass_resource_probe.h"
#include "synthetic_mesh_fixture.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <functional>
#include <luminumbra/rendering/RenderView.h>

namespace VulkanTest {
namespace {

// The real shadow pass. Its tree callback draws whatever the test puts in `cast`.
class RhiVulkanShadow : public VulkanLockstep {
protected:
    static constexpr unsigned side = 32;
    static constexpr std::size_t layer_texels = side * side;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        image_tolerance = 4e-3f;
        pass.shadow_map().resolution = side;
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.init_shadow_map(registry));
        // Every cascade looks from another place, and depth is not symmetric in it.
        for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i)
            input.light_space_matrices.push_back(
                glm::translate(glm::mat4(1), glm::vec3(.1f * float(i), -.05f * float(i), .1f)));
        input.submit_terrain = [](const glm::vec4*) {
            return TerrainSubmitStats{};
        };
        pass.set_tree_casters_enabled(true);
        pass.set_tree_caster_draw([this](Shader& shader, int cascade) {
            if (cast)
                cast(shader, cascade);
        });

        // The left half is solid and the right half is cut away.
        constexpr std::array<std::array<std::uint8_t, 4>, 4> texels{
            {{255, 255, 255, 255}, {255, 255, 255, 0}, {255, 255, 255, 255}, {255, 255, 255, 0}}};
        GLuint image = 0;
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &image);
        names.push_back(image);
        // A registry image with one layer is not an array on Vulkan.
        glTextureStorage3D(image, 1, GL_RGBA8, 2, 2, 2);
        for (const int layer : {0, 1})
            glTextureSubImage3D(
                image, 0, 0, 0, layer, 2, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
        glTextureParameteri(image, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(image, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        albedo = RenderProbe::Array(registry, "caster_albedo", image);
        streams.create();
        card = MeshLoader::CreateFromArrays({{{-.3f, -.4f, 0}, {0, 0, 1}, {0, 0}},
                                             {{.3f, -.4f, 0}, {0, 0, 1}, {1, 0}},
                                             {{.3f, .5f, 0}, {0, 0, 1}, {1, 1}},
                                             {{-.3f, .5f, 0}, {0, 0, 1}, {0, 1}}},
                                            {0, 2, 1, 0, 3, 2}); // Casters show their back.
        ASSERT_TRUE(card);
    }
    void TearDown() override {
        cast = {};
        glBindVertexArray(0);
        glDeleteVertexArrays(1, &pane_array);
        glDeleteBuffers(1, &pane_buffer);
        pass.reset_shader();
        pass.destroy_shadow_map(registry);
        VulkanLockstep::TearDown();
    }

    void glass(std::vector<GlassPaneItem> items) {
        if (!pane_array) {
            constexpr auto corners = std::to_array<float>({-.5f,
                                                           -.5f,
                                                           0,
                                                           .5f,
                                                           -.5f,
                                                           0,
                                                           .5f,
                                                           .5f,
                                                           0,
                                                           -.5f,
                                                           -.5f,
                                                           0,
                                                           .5f,
                                                           .5f,
                                                           0,
                                                           -.5f,
                                                           .5f,
                                                           0});
            glCreateVertexArrays(1, &pane_array);
            glCreateBuffers(1, &pane_buffer);
            glNamedBufferData(pane_buffer, sizeof(corners), corners.data(), GL_STATIC_DRAW);
            glVertexArrayVertexBuffer(pane_array, 0, pane_buffer, 0, 3 * sizeof(float));
            glEnableVertexArrayAttrib(pane_array, 0);
            glVertexArrayAttribFormat(pane_array, 0, 3, GL_FLOAT, GL_FALSE, 0);
            glVertexArrayAttribBinding(pane_array, 0, 0);
            input.pane = Resources::import_geometry(registry, "shadow_quad", pane_array);
        }
        panes = std::move(items);
        input.glass_items = &panes;
    }

    Rhi::CasterDraw trees(Shader& shader, std::span<const glm::mat4> matrices) {
        return {shader.handle(),
                &registry,
                albedo,
                {streams.handle(), card->geometry(), 6, matrices},
                0,
                0,
                0,
                false};
    }
    static bool plant(const Rhi::CasterDraw& command, float time = 0) {
        if (!Rhi::bind_casters(
                command.program, command.batch.streams, time, command.resources, command.albedo))
            return false;
        const bool accepted = Rhi::current_device().graphics().draw_casters(command);
        Rhi::finish_casters();
        return accepted;
    }

    // Every cascade is drawn again, whatever the schedule would keep.
    void frame() {
        ++context.frame_index;
        ++input.frame_index;
        pass.set_tree_casters_enabled(false);
        pass.set_tree_casters_enabled(true);
        lockstep([&] { pass.execute_external(context, input); });
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    }
    std::size_t covered(int cascade) const {
        const auto depth = gl_values(pass.shadow_map().targets.depth);
        const auto first = depth.begin() + std::ptrdiff_t(layer_texels) * cascade;
        return static_cast<std::size_t>(std::count_if(
            first, first + std::ptrdiff_t(layer_texels), [](float z) { return z < 1; }));
    }
    bool tinted() const {
        return std::ranges::any_of(gl_values(pass.shadow_map().targets.tint),
                                   [](float value) { return value < .99f; });
    }

    ShadowPass pass;
    ShadowPassInput input;
    RenderContext context;
    Rhi::InstanceStreams streams;
    Rhi::TextureHandle albedo;
    std::unique_ptr<Mesh> card;
    std::function<void(Shader&, int)> cast;
    std::vector<GlassPaneItem> panes;
    GLuint pane_array = 0, pane_buffer = 0;
};

TEST_F(RhiVulkanShadow, MatchesTreesInTheNearCascades) {
    const std::array places{glm::translate(glm::mat4(1), glm::vec3(-.4f, 0, .2f)),
                            glm::translate(glm::mat4(1), glm::vec3(.4f, .1f, -.5f))};
    cast = [&](Shader& shader, int) {
        EXPECT_TRUE(plant(trees(shader, places))) << draws->last_refusal();
    };
    frame();
    EXPECT_GT(covered(0), 0u);
    EXPECT_GT(covered(1), 0u);
    EXPECT_EQ(covered(ShadowMap::CASCADE_COUNT - 1), 0u) << "trees are near only";
    EXPECT_GT(shadow_casters(), 0u);
}

TEST_F(RhiVulkanPass, BushShadowBackgroundLifetime) {
    // Use each device's own registry. Lockstep imports images for individual commands.
    const auto check = [&](bool nativeVulkan) {
        SCOPED_TRACE(nativeVulkan);
        RenderResourceRegistry own;
        ShadowPass sun;
        sun.shadow_map().resolution = 32;
        sun.init_shader(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(sun.init_shadow_map(own));
        sun.set_tree_casters_enabled(true);
        GBufferPass scene;
        scene.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
        scene.register_cached_mesh(
            "procgen://bush_0.lod2",
            MeshLoader::CreateFromArrays({{{-.5f, -.5f, 0}, {0, 0, 1}, {0, 0}},
                                          {{.5f, -.5f, 0}, {0, 0, 1}, {1, 0}},
                                          {{0, .5f, 0}, {0, 0, 1}, {.5f, 1}}},
                                         {0, 2, 1}));
        Camera camera;
        RenderContext context;
        context.camera = &camera;
        entt::registry entities;
        const auto bush = entities.create();
        entities.emplace<Luminumbra::Components::TransformComponent>(bush);
        entities.emplace<Luminumbra::Components::StaticMeshComponent>(bush).meshPath =
            "procgen://bush_0";
        ShadowPassInput input;
        input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1));
        input.terrain_revision = 1;
        input.bush_casters = &scene;
        input.submit_terrain = [](const glm::vec4*) {
            return TerrainSubmitStats{};
        };
        ModelDetailFrame detail;
        input.cascade_detail = detail.shadow_cascades;
        const auto render = [&](bool visible) {
            ++input.frame_index;
            detail = {};
            entities.patch<Luminumbra::Components::TransformComponent>(
                bush, [visible](auto& transform) { transform.position.x = visible ? 0.f : 8.f; });
            scene.prepare_shadow_casters(context, entities, false);
            sun.execute_external(context, input);
            return own.texture("shadow_background");
        };
        const auto baseline = own.allocated_bytes();
        EXPECT_FALSE(render(false));
        const auto saved = render(true);
        ASSERT_TRUE(saved);
        if (nativeVulkan) {
            EXPECT_TRUE(draws->texture(saved));
        }
        EXPECT_EQ(detail.shadow_cascades[0].submitted_triangles, 1u);
        EXPECT_EQ(own.allocated_bytes(), baseline + 2 * 32 * 32 * sizeof(float));
        EXPECT_EQ(render(false), saved);
        EXPECT_EQ(render(true), saved);
        // Settled, reusable layers still need their copy even when no overlay runs.
        for (int frame = 0; frame < 128; ++frame) {
            ASSERT_EQ(render(true), saved);
        }
        EXPECT_EQ(detail.shadow_cascades[0].submitted_triangles, 0u);
        // Rewind and then repeat an index. Count only the empty frames actually drawn.
        for (int frame = 1; frame < 120; ++frame) {
            input.frame_index = 0;
            ASSERT_EQ(render(false), saved);
        }
        input.frame_index = 0;
        EXPECT_FALSE(render(false));
        EXPECT_EQ(own.allocated_bytes(), baseline);
        EXPECT_FALSE(own.valid(saved));
        if (nativeVulkan) {
            EXPECT_FALSE(draws->texture(saved));
        }
        // Removing the terrain revision forces a fresh base on every layer. Bushes
        // still draw, but none can use the old background.
        const auto unused = render(true);
        ASSERT_TRUE(unused);
        input.terrain_revision.reset();
        for (int frame = 1; frame < 120; ++frame) {
            ASSERT_EQ(render(true), unused);
            EXPECT_EQ(detail.shadow_cascades[0].submitted_triangles, 1u);
        }
        EXPECT_FALSE(render(true));
        EXPECT_EQ(detail.shadow_cascades[0].submitted_triangles, 1u);
        EXPECT_FALSE(own.valid(unused));
        EXPECT_EQ(own.allocated_bytes(), baseline);
        input.terrain_revision = 2;
        ASSERT_TRUE(render(true));
        {
            const auto off = PerfLeverSwitches::Parse("bush_shadows");
            ASSERT_TRUE(off.Error().empty());
            const PerfLeverProbe::Queries ids{};
            PerfLeverProbe disable(off, ids, [](std::uint32_t) {});
            EXPECT_FALSE(render(true));
            EXPECT_EQ(detail.shadow_cascades[0].submitted_triangles, 0u);
            EXPECT_EQ(own.allocated_bytes(), baseline);
        }
        ASSERT_TRUE(render(true));
        own.reset();
        ASSERT_TRUE(sun.init_shadow_map(own));
        ASSERT_TRUE(render(true));
        EXPECT_EQ(detail.shadow_cascades[0].submitted_triangles, 1u);
        input.unshadowed = true;
        EXPECT_FALSE(render(true));
        EXPECT_EQ(own.allocated_bytes(), baseline);
        scene.destroy_instanced_static_mesh();
        sun.destroy_shadow_map(own);
    };
    ASSERT_NO_FATAL_FAILURE(check(false));
    const Rhi::DeviceScope scope(*draws);
    ASSERT_NO_FATAL_FAILURE(check(true));
}

TEST_F(RhiVulkanShadow, MatchesBushDepthCutoutWindAndRemoval) {
    GBufferPass scene;
    scene.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    scene.init_gbuffer(registry, side, side);
    scene.register_cached_mesh("procgen://bush_0.lod2", std::move(card));
    Camera camera;
    context.camera = &camera;
    context.registry = &registry;
    entt::registry entities;
    const auto bush = entities.create();
    entities.emplace<Luminumbra::Components::TransformComponent>(bush).position = {0, 0, 0};
    entities.emplace<Luminumbra::Components::StaticMeshComponent>(bush).meshPath =
        "procgen://bush_0";
    StaticModelTex leaves;
    leaves.albedoLayer = 0;
    leaves.doubleSided = true;
    input.static_model_texture_array = albedo;
    input.static_model_tex = [&](const std::string& path) -> const StaticModelTex* {
        return path == "procgen://bush_0" ? &leaves : nullptr;
    };
    input.bush_casters = &scene;
    input.terrain_revision = 1;
    pass.set_tree_caster_frame(camera.Position, 0, false);
    const auto render = [&] {
        scene.prepare_shadow_casters(context, entities, false);
        ++input.frame_index;
        lockstep([&] { pass.execute_external(context, input); });
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    };
    scene.prepare_shadow_casters(context, entities, false);
    for (int frameIndex = 1; frameIndex < 8; ++frameIndex) {
        ++input.frame_index;
        scene.prepare_bush_casters(context, input);
    }
    render();
    const auto whole = covered(0);
    EXPECT_GT(whole, 0u);
    EXPECT_GT(covered(1), 0u);
    EXPECT_EQ(covered(2), 0u);
    EXPECT_EQ(covered(3), 0u);
    EXPECT_EQ(shadow_casters(), 2u);
    leaves.alphaTest = true;
    render();
    EXPECT_GT(covered(0), 0u);
    EXPECT_LT(covered(0), whole);
    const auto still = gl_values(pass.shadow_map().targets.depth);
    const auto count = shadow_casters();
    render();
    EXPECT_EQ(shadow_casters(), count);
    EXPECT_EQ(gl_values(pass.shadow_map().targets.depth), still);
    context.time_seconds = 1.3f;
    render();
    EXPECT_NE(gl_values(pass.shadow_map().targets.depth), still);

    // The pane is behind the card. Its tint must show through the cutout only.
    glass({{.model = glm::translate(glm::mat4(1), glm::vec3(0, 0, .4f)),
            .tint = {.25f, .5f, .75f},
            .thickness = 1}});
    pass.set_cascade_update_intervals({1, 8, 1, 1});
    render();
    const auto occluded = gl_values(pass.shadow_map().targets.tint);
    ASSERT_EQ(occluded.size(), layer_texels * ShadowMap::CASCADE_COUNT * 4);
    const auto red = [](const auto& colors, std::size_t layer, std::size_t x) {
        return colors[4 * (layer * layer_texels + side * (side / 2) + x)];
    };
    EXPECT_EQ(red(occluded, 0, 14), 1.f);
    EXPECT_LT(red(occluded, 0, 18), .5f);
    EXPECT_EQ(red(occluded, 1, 14), 1.f);
    EXPECT_LT(red(occluded, 1, 20), .5f);
    EXPECT_LT(red(occluded, 2, 14), .5f);
    // A pane moving alone waits for the schedule. Make the fresh projection miss
    // the pane so a skipped layer can only tint correctly with its retained matrix.
    const auto retained = input.light_space_matrices[1];
    input.light_space_matrices[1][3].x = 4.f;
    panes.front().model[3].z = -.4f;
    render();
    const auto inFront = gl_values(pass.shadow_map().targets.tint);
    ASSERT_EQ(inFront.size(), occluded.size());
    EXPECT_LT(red(inFront, 0, 14), .5f);
    EXPECT_EQ(red(inFront, 1, 14), 1.f) << "Layer one kept its previous tint";

    // Move the opaque half of the card from one sample to the other.
    const auto moveBush = [&](float x) {
        entities.patch<Luminumbra::Components::TransformComponent>(
            bush, [x](auto& transform) { transform.position.x = x; });
    };
    panes.front().model[3].z = .4f;
    moveBush(.32f);
    context.time_seconds += .1f;
    render();
    EXPECT_EQ(pass.shadow_map().light_space_matrices[1], retained);
    const auto moved = gl_values(pass.shadow_map().targets.tint);
    ASSERT_EQ(moved.size(), occluded.size());
    EXPECT_LT(red(moved, 1, 14), .5f);
    EXPECT_EQ(red(moved, 1, 20), 1.f);

    // With no bushes left, the restore and glass draw share the first command.
    moveBush(8.f);
    const auto beforeRestore = compared();
    render();
    EXPECT_EQ(compared(), beforeRestore + 1);
    EXPECT_EQ(pass.shadow_map().light_space_matrices[1], retained);
    EXPECT_EQ(covered(1), 0u);
    const auto restored = gl_values(pass.shadow_map().targets.tint);
    ASSERT_EQ(restored.size(), occluded.size());
    EXPECT_LT(red(restored, 1, 20), .5f);

    // Refresh layer one with a settled bush and glass, then restore layer one while
    // a second bush updates cascade zero on a skipped frame (updateBushes == true).
    input.light_space_matrices[1] = retained;
    moveBush(0.f);
    for (int settle = 0; settle < 4; ++settle) {
        context.time_seconds += .04f;
        render();
    }
    ASSERT_GT(covered(1), 0u);
    const auto beforeSplitTint = gl_values(pass.shadow_map().targets.tint);
    ASSERT_EQ(beforeSplitTint.size(), occluded.size());
    ASSERT_EQ(red(beforeSplitTint, 1, 14), 1.f);
    const auto savedCascade0 = input.light_space_matrices[0];
    const auto nearOnly = entities.create();
    entities.emplace<Luminumbra::Components::TransformComponent>(nearOnly).position = {8.f, 0, 0};
    entities.emplace<Luminumbra::Components::StaticMeshComponent>(nearOnly).meshPath =
        "procgen://bush_0";
    input.light_space_matrices[0][3].x = -8.f;
    input.light_space_matrices[1][3].x = 4.f;
    moveBush(-8.f);
    context.time_seconds += .04f;
    const auto beforeSplitRestore = compared();
    render();
    EXPECT_EQ(compared(), beforeSplitRestore + 2);
    EXPECT_EQ(pass.shadow_map().light_space_matrices[1], retained);
    EXPECT_GT(covered(0), 0u);
    EXPECT_EQ(covered(1), 0u);
    const auto splitRestored = gl_values(pass.shadow_map().targets.tint);
    ASSERT_EQ(splitRestored.size(), occluded.size());
    EXPECT_LT(red(splitRestored, 1, 14), .5f);
    entities.destroy(nearOnly);
    input.light_space_matrices[0] = savedCascade0;

    // Re-enter layer one with both present, then remove both during the skip.
    input.light_space_matrices[1] = retained;
    moveBush(0.f);
    context.time_seconds += .04f;
    render();
    ASSERT_GT(covered(1), 0u);
    ASSERT_TRUE(tinted());
    input.light_space_matrices[1][3].x = 4.f;
    panes.clear();
    entities.destroy(bush);
    const auto beforeClear = compared();
    render();
    EXPECT_EQ(compared(), beforeClear + 1);
    EXPECT_EQ(pass.shadow_map().light_space_matrices[1], retained);
    EXPECT_EQ(covered(0), 0u);
    EXPECT_EQ(covered(1), 0u);
    EXPECT_FALSE(tinted());
    EXPECT_FALSE(pass.tint_dirty());
    input.light_space_matrices[1] = retained;
    pass.set_cascade_update_intervals(ShadowCascadeSchedule::kEveryFrame);

    // A separate patch of ground must survive both bush admission and removal.
    TerrainChunks ground;
    ASSERT_NO_FATAL_FAILURE(ground.add({-.7f, -.4f, .2f}, .2f, 3));
    input.submit_terrain = [&](const glm::vec4*) {
        submit_terrain(ground.pool, ground.stream, ground.submission());
        return TerrainSubmitStats{};
    };
    glDisable(GL_CULL_FACE);
    input.terrain_revision = 2;
    render();
    const auto terrain = gl_values(pass.shadow_map().targets.depth);
    const auto groundPixels = covered(0);
    ASSERT_GT(groundPixels, 0u);
    const auto submitted = terrain_draws();
    ASSERT_GT(submitted, 0u);
    const auto replacement = entities.create();
    entities.emplace<Luminumbra::Components::TransformComponent>(replacement).position = {0, 0, 0};
    entities.emplace<Luminumbra::Components::StaticMeshComponent>(replacement).meshPath =
        "procgen://bush_0";
    render();
    EXPECT_GT(covered(0), groundPixels);
    EXPECT_EQ(terrain_draws(), submitted);
    // Read Vulkan's Save before the next command imports OpenGL's background.
    const auto background = registry.texture("shadow_background");
    ASSERT_TRUE(background);
    const auto saved = vulkan_values(background);
    ASSERT_EQ(saved.size(), layer_texels * kTreeCasterCascades);
    ASSERT_GE(terrain.size(), saved.size());
    EXPECT_TRUE(std::ranges::equal(saved, std::span(terrain).first(saved.size())));
    const auto mixed = gl_values(pass.shadow_map().targets.depth);
    ASSERT_EQ(mixed.size(), terrain.size());
    for (std::size_t i = 0; i < terrain.size(); ++i) {
        if (terrain[i] < 1.f) {
            EXPECT_EQ(mixed[i], terrain[i]);
        }
    }
    entities.destroy(replacement);
    render();
    EXPECT_EQ(terrain_draws(), submitted);
    EXPECT_EQ(gl_values(pass.shadow_map().targets.depth), terrain);
    scene.destroy_instanced_static_mesh();
    scene.destroy_gbuffer(registry);
}

TEST_F(RhiVulkanShadow, MatchesTerrainInEveryCascade) {
    TerrainChunks ground;
    ASSERT_NO_FATAL_FAILURE(ground.add({-.4f, 0, .2f}, .4f, 3));
    ASSERT_NO_FATAL_FAILURE(ground.add({.4f, .2f, -.5f}, .3f, 9));
    input.submit_terrain = [&](const glm::vec4*) {
        submit_terrain(ground.pool, ground.stream, ground.submission());
        return TerrainSubmitStats{};
    };
    glDisable(GL_CULL_FACE);
    frame();
    for (int i = 0; i < ShadowMap::CASCADE_COUNT; ++i)
        EXPECT_GT(covered(i), 0u) << i;
    const auto both = covered(0);
    // Now only what faces away from the light casts, and nothing here does.
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    frame();
    EXPECT_LT(covered(0), both);
    EXPECT_EQ(terrain_draws(), 2u * ShadowMap::CASCADE_COUNT);
}

TEST_F(RhiVulkanShadow, LeavesOutTerrainBehindAWall) {
    TerrainChunks ground;
    ASSERT_NO_FATAL_FAILURE(ground.add_wall({0, 0, -.5f}, {.6f, 0, 0}, {0, .6f, 0}));
    constexpr std::size_t behind = 40;
    for (std::size_t i = 0; i < behind; ++i)
        ASSERT_NO_FATAL_FAILURE(
            ground.add({-.28f + .08f * float(i % 8), -.2f + .1f * float(i / 8), .3f}, .03f, 9));
    const auto chunks = ground.commands.size();
    CullingStreams culling;
    ASSERT_NO_FATAL_FAILURE(culling.prepare(*draws, ground.stream));
    std::vector<std::size_t> hidden, left;
    input.submit_terrain = [&](const glm::vec4*) {
        submit_terrain(ground.pool, ground.stream, ground.submission(), &culling.vulkan);
        if (context.frame_index > 1 && &Rhi::current_device() == draws.get()) {
            hidden.push_back(culling.hidden(*vulkan, chunks));
            left.push_back(culling.left(*vulkan));
        }
        return TerrainSubmitStats{};
    };
    glDisable(GL_CULL_FACE);
    const auto next = [&] {
        hidden.clear();
        left.clear();
        culling.begin({.resources = &registry,
                       .depth = pass.shadow_map().targets.depth,
                       .width = side,
                       .height = side,
                       .frame = context.frame_index + 1,
                       .forward = {0, 0, -1},
                       .cascades = input.light_space_matrices});
        frame();
        return gl_values(pass.shadow_map().targets.depth);
    };
    const std::vector<std::size_t> all(ShadowMap::CASCADE_COUNT, behind),
        none(ShadowMap::CASCADE_COUNT, 0);
    const auto walled = next();
    EXPECT_EQ(next(), walled);
    EXPECT_EQ(hidden, all);
    EXPECT_EQ(left, none);
    ground.origins[0].x = 5;
    EXPECT_NE(next(), walled);
    EXPECT_EQ(hidden, all);
    EXPECT_EQ(left, all);
}

TEST_F(RhiVulkanShadow, MatchesLeavesWithHolesThatSway) {
    const std::array places{glm::mat4(1)};
    float wind = 0;
    int alpha = 0;
    cast = [&](Shader& shader, int) {
        auto command = trees(shader, places);
        command.alpha_test = alpha;
        command.wind = wind;
        command.two_sided = true;
        EXPECT_TRUE(plant(command, 1.3f)) << draws->last_refusal();
    };
    frame();
    const auto whole = covered(0);
    alpha = 3; // Cut out by the picture. 1 leaves the card whole.
    frame();
    EXPECT_GT(covered(0), 0u);
    EXPECT_LT(covered(0), whole) << "the holes let light through";
    const auto still = gl_values(pass.shadow_map().targets.depth);
    wind = 1;
    frame();
    EXPECT_NE(gl_values(pass.shadow_map().targets.depth), still) << "the leaves did not move";
}

TEST_F(RhiVulkanShadow, MatchesBothFacesOfATurnedCard) {
    const std::array places{glm::rotate(glm::mat4(1), 2.8f, glm::vec3(0, 1, 0))};
    bool both = false;
    cast = [&](Shader& shader, int) {
        auto command = trees(shader, places);
        command.two_sided = both;
        EXPECT_TRUE(plant(command)) << draws->last_refusal();
    };
    frame();
    const auto one = covered(0);
    both = true;
    frame();
    EXPECT_GE(covered(0), one);
    EXPECT_GT(covered(0), 0u);
}

TEST_F(RhiVulkanShadow, MatchesABodyInItsPose) {
    Luminumbra::TestSupport::ScopedTempFile asset{"vulkan-shadow-", ".lmesh"};
    luminumbra::test::WriteTwoBoneMesh(asset.Path());
    entt::registry entities;
    const auto actor = entities.create();
    entities.emplace<Luminumbra::Components::SkinnedMeshComponent>(actor).meshPath =
        asset.Path().filename().string();
    GBufferPass scene;
    scene.prepare_meshes(entities, asset.Path().parent_path(), UploadPresentation::Settled);
    const auto mesh = scene.cached_mesh(asset.Path().filename().string(), true);
    ASSERT_TRUE(mesh.has_value());
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    Shader body((root / "shadow_map.vert").string().c_str(),
                (root / "shadow_map.frag").string().c_str(),
                std::vector<std::string>{},
                std::vector<std::string>{"LUMIN_SHADOW_CASTER 1", "LUMIN_BODY_CASTER 1"});
    ASSERT_TRUE(body.IsValid());
    Rhi::JointPalette storage;
    storage.create();
    std::vector<float> bones(32);
    for (std::size_t i = 0; i < 16; i += 5)
        bones[i] = bones[i + 16] = 1;
    // The mesh stands four metres to the side and faces forward; casters show their back.
    const auto model =
        glm::translate(glm::rotate(glm::mat4(1), glm::radians(180.f), glm::vec3(0, 1, 0)) *
                           glm::scale(glm::mat4(1), glm::vec3(.5f)),
                       glm::vec3(-4, 0, 0));
    const std::array split{Rhi::IndexRange{0, 3}, Rhi::IndexRange{3, 3}};
    const auto command = [&](int cascade) {
        return Rhi::SkinnedCasterDraw{body.handle(),
                                      mesh->geometry,
                                      storage.handle(),
                                      6,
                                      2,
                                      bones,
                                      input.light_space_matrices[std::size_t(cascade)],
                                      model,
                                      split};
    };
    cast = [&](Shader&, int cascade) {
        body.use();
        EXPECT_TRUE(Rhi::current_device().graphics().draw_skinned_caster(command(cascade)))
            << draws->last_refusal();
    };
    frame();
    EXPECT_GT(covered(0), 0u);
    const auto rest = gl_values(pass.shadow_map().targets.depth);
    bones[28] = .6f; // The second bone has moved.
    frame();
    EXPECT_NE(gl_values(pass.shadow_map().targets.depth), rest);

    // Both devices turn the same bad bodies away and leave the shadow empty.
    const std::array past{Rhi::IndexRange{3, 6}};
    const std::vector<float> many(std::size_t(luminumbra::animation::kMaxJointsPerSkeleton + 1) *
                                  16);
    cast = [&](Shader&, int cascade) {
        body.use();
        const auto refused = [&](auto change) {
            auto bad = command(cascade);
            change(bad);
            EXPECT_FALSE(Rhi::current_device().graphics().draw_skinned_caster(bad));
        };
        refused([&](auto& bad) {
            bad.joints = luminumbra::animation::kMaxJointsPerSkeleton + 1;
            bad.matrices = many;
        });
        refused([](auto& bad) { bad.joints = 1; });
        refused([&](auto& bad) { bad.ranges = past; });
        refused([](auto& bad) { bad.geometry = {}; });
        refused([](auto& bad) { bad.palette = {}; });
    };
    frame();
    EXPECT_EQ(covered(0), 0u);
}

// Authored models cast from what their own draw left on each device.
TEST_F(RhiVulkanShadow, MatchesAuthoredModels) {
    const auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "card";
    mesh->vertices = {{{-.3f, -.4f, 0}, {0, 0, 1}, {0, 0}},
                      {{.3f, -.4f, 0}, {0, 0, 1}, {1, 0}},
                      {{.3f, .5f, 0}, {0, 0, 1}, {1, 1}},
                      {{-.3f, .5f, 0}, {0, 0, 1}, {0, 1}}};
    mesh->indices = {0, 2, 1, 0, 3, 2};
    const auto swaying = std::make_shared<StaticMesh>(*mesh);
    swaying->identity = "swaying card";
    swaying->wind = {{0, 0, 0, 0}, {0, 0, 0, 0}, {255, 255, 200, 90}, {255, 255, 200, 90}};
    const auto solid = std::make_shared<StaticMaterial>();
    solid->identity = "solid";
    const auto cut = std::make_shared<StaticMaterial>(*solid);
    cut->identity = "cut";
    cut->alpha_mode = StaticAlphaMode::Mask;
    const auto holes = std::make_shared<StaticTexture>();
    holes->identity = "holes";
    holes->mips = {{2, 1, {255, 255, 255, 255, 255, 255, 255, 0}}, {1, 1, {255, 255, 255, 255}}};
    cut->textures[0].texture = holes;
    cut->textures[0].sampler = {33071, 33071, 9728, 9728};

    StaticCasterGroup group{mesh, solid, false, 0, {glm::mat4(1)}};
    StaticDrawPass authored(LUMINUMBRA_SOURCE_ROOT);
    bool resident = false;
    cast = [&](Shader& shader, int) {
        ASSERT_TRUE(Rhi::bind_casters(shader.handle(), streams.handle(), 1.3f, &registry, albedo));
        EXPECT_EQ(authored.DrawCasters(shader.handle(), group), resident) << draws->last_refusal();
        Rhi::finish_casters();
    };
    frame();
    EXPECT_EQ(covered(0), 0u) << "nothing is there before the models were drawn once";

    GBuffer scene;
    CreateGBufferTargets(scene, registry, 16, 16, true);
    auto snapshot = std::make_shared<StaticDrawSnapshot>();
    snapshot->revision = 1;
    for (const auto& [shape, surface] :
         {std::pair{mesh, solid}, std::pair{mesh, cut}, std::pair{swaying, solid}}) {
        StaticDraw draw;
        draw.key = {"instance", "node", std::uint32_t(snapshot->draws.size())};
        draw.mesh = shape;
        draw.material = surface;
        for (const std::size_t i : {0u, 5u, 10u, 15u})
            draw.model[i] = 1;
        for (const std::size_t i : {0u, 4u, 8u})
            draw.normal[i] = 1;
        snapshot->draws.push_back(std::move(draw));
    }
    RenderViewDescription eye;
    eye.width = eye.height = 16;
    eye.revision = 1;
    eye.near_plane = 1;
    eye.far_plane = 9;
    const auto lens = glm::orthoRH_ZO(-1., 1., -1., 1., 9., 1.);
    std::copy_n(glm::value_ptr(lens), 16, eye.projection.begin());
    const std::shared_ptr<const StaticDrawSnapshot> shown = snapshot;
    lockstep([&] { authored.Render(RenderView::Validate(eye), shown, scene, false, nullptr); });

    resident = true;
    const auto depth = [&] {
        frame();
        return gl_values(pass.shadow_map().targets.depth);
    };
    const auto still = depth();
    const auto whole = covered(0);
    EXPECT_GT(whole, 0u);
    group.material = cut;
    depth();
    EXPECT_GT(covered(0), 0u);
    EXPECT_LT(covered(0), whole) << "the holes let light through";
    group.material = solid;
    group.mesh = swaying;
    EXPECT_NE(depth(), still) << "the leaves did not move";
    group.mesh = mesh;
    // A mirrored placement winds the other way, and two more share its draw.
    group.models = {glm::scale(glm::mat4(1), glm::vec3(-1, 1, 1)),
                    glm::translate(glm::mat4(1), glm::vec3(.5f, .2f, -.3f)),
                    glm::translate(glm::mat4(1), glm::vec3(-.5f, .1f, .3f))};
    depth();
    const auto one_sided = covered(0);
    group.reversed = true;
    depth();
    EXPECT_GT(covered(0), one_sided);
    DestroyGBufferTargets(scene, registry);
}

TEST_F(RhiVulkanShadow, MatchesColoredGlassAndItsRemoval) {
    const std::array places{glm::translate(glm::mat4(1), glm::vec3(-.4f, 0, -.6f))};
    cast = [&](Shader& shader, int) {
        EXPECT_TRUE(plant(trees(shader, places))) << draws->last_refusal();
    };
    // Two panes overlap, and the tree stands before part of the first.
    glass({{.model = glm::mat4(1), .tint = {.25f, .5f, .75f}, .thickness = 1},
           {.model = glm::translate(glm::mat4(1), glm::vec3(.3f, .2f, .3f)),
            .tint = {.9f, .4f, .6f},
            .thickness = 2}});
    frame();
    EXPECT_TRUE(tinted());
    panes.clear();
    frame();
    EXPECT_FALSE(tinted()) << "glass that is gone still colors the light";
}

TEST_F(RhiVulkanShadow, RefusesPanesWithoutATintLayerBeforeDrawingDepth) {
    frame();
    glass({{.tint = {.25f, .5f, .75f}}});
    Rhi::ShadowParameters parameters;
    int submissions = 0;
    const auto submit = [&](int) {
        ++submissions;
    };
    Rhi::ShadowDraw draw{.resources = registry,
                         .targets = pass.shadow_map().targets,
                         .resolution = side,
                         .caller = Rhi::RasterState::QueryExternal(),
                         .terrain = pass.shader()->handle(),
                         .tint = pass.tint_shader()->handle(),
                         .parameters = parameters,
                         .matrices = input.light_space_matrices,
                         .layers = {},
                         .submit_terrain = Rhi::ShadowSubmit(submit),
                         .submit_caster = Rhi::ShadowSubmit(submit),
                         .quad = input.pane,
                         .panes = panes};
    draw.layers[0].depth = true;
    const auto run = [&] {
        EXPECT_EQ(Rhi::current_device().graphics().draw_shadow(draw), expect_accepted);
    };
    expect_accepted = false;
    lockstep(run);
    EXPECT_EQ(submissions, 0);
    draw.layers[0].tint = true;
    expect_accepted = true;
    lockstep(run);
    EXPECT_EQ(submissions, 2); // Once per backend.
    EXPECT_TRUE(tinted());
}

TEST_F(RhiVulkanShadow, RefusesUnusedBackgroundBeforeDrawingDepth) {
    frame();
    const auto background = Rhi::create_shadow_background(registry, side, kTreeCasterCascades);
    ASSERT_TRUE(background);
    Rhi::ShadowParameters parameters;
    int submissions = 0;
    const auto submit = [&](int) {
        ++submissions;
    };
    Rhi::ShadowDraw draw{.resources = registry,
                         .targets = pass.shadow_map().targets,
                         .resolution = side,
                         .caller = Rhi::RasterState::QueryExternal(),
                         .terrain = pass.shader()->handle(),
                         .parameters = parameters,
                         .matrices = input.light_space_matrices,
                         .layers = {},
                         .submit_terrain = Rhi::ShadowSubmit(submit),
                         .submit_caster = Rhi::ShadowSubmit(submit),
                         .background = background};
    draw.layers[0].depth = true;
    const auto run = [&] {
        EXPECT_EQ(Rhi::current_device().graphics().draw_shadow(draw), expect_accepted);
    };
    expect_accepted = false;
    lockstep(run);
    EXPECT_EQ(submissions, 0);
    draw.layers[0].load = Rhi::ShadowLoad::Keep;
    lockstep(run);
    EXPECT_EQ(submissions, 0);
    draw.layers[0].load = Rhi::ShadowLoad::Save;
    expect_accepted = true;
    lockstep(run);
    EXPECT_EQ(submissions, 0);
    EXPECT_TRUE(registry.release(background));
}

TEST_F(RhiVulkanShadow, RefusesTheSameBrokenCasters) {
    const std::array places{glm::mat4(1)};
    std::size_t tried = 0;
    cast = [&](Shader& shader, int) {
        const auto refused = [&](auto change) {
            auto command = trees(shader, places);
            change(command);
            ++tried;
            EXPECT_FALSE(plant(command));
        };
        refused([](auto& command) { command.batch.matrices = {}; });
        refused([](auto& command) { ++command.batch.indices; });
        refused([](auto& command) { command.batch.geometry = {}; });
        refused([](auto& command) { command.program = {}; });
    };
    frame();
    EXPECT_GT(tried, 0u);
    EXPECT_EQ(covered(0), 0u);
}

// A light between two cards: each of its views sees only what stands on that side.
TEST_F(RhiVulkanShadow, MatchesTheSixViewsOfALight) {
    TerrainChunks ground;
    ASSERT_NO_FATAL_FAILURE(ground.add_wall({0, -2, 0}, {1.5f, 0, 0}, {0, 0, 1.5f}));
    auto targets = Rhi::create_local_shadow(registry, side);
    ASSERT_TRUE(targets.depth && targets.target);
    ASSERT_NE(pass.shader(), nullptr);
    ASSERT_NE(pass.caster_shader(), nullptr);
    glDisable(GL_CULL_FACE);
    const auto matrices = LocalShadowFaces({}, 7);
    std::array<Rhi::ShadowLayer, Rhi::kLocalShadowFaces> layers{};
    layers.fill({.depth = true, .caster = true});
    std::array places{glm::translate(glm::mat4(1), glm::vec3(0, 0, -2))};
    const auto terrain = [&](int) {
        submit_terrain(ground.pool, ground.stream, ground.submission());
    };
    const auto caster = [&](int) {
        auto command = trees(*pass.caster_shader(), places);
        command.two_sided = true;
        EXPECT_TRUE(plant(command)) << draws->last_refusal();
    };
    Rhi::ShadowParameters parameters;
    const auto draw = [&](auto change) {
        Rhi::LocalShadowDraw command{registry,
                                     targets,
                                     parameters,
                                     {side,
                                      Rhi::RasterState::QueryExternal(),
                                      pass.shader()->handle(),
                                      pass.caster_shader()->handle(),
                                      matrices,
                                      layers,
                                      Rhi::ShadowSubmit(terrain),
                                      Rhi::ShadowSubmit(caster)}};
        change(command);
        bool accepted = false;
        lockstep([&] { accepted = Rhi::current_device().graphics().draw_local_shadow(command); });
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
        return accepted;
    };
    const auto covered_faces = [&] {
        const auto depth = gl_values(targets.depth);
        std::array<bool, Rhi::kLocalShadowFaces> covered{};
        for (std::size_t i = 0; i < depth.size(); ++i)
            covered[i / layer_texels] |= depth[i] < 1;
        return covered;
    };
    const auto keep = [](auto&) {
    };
    ASSERT_TRUE(draw(keep));
    EXPECT_EQ(covered_faces(), (std::array{false, false, false, true, false, true}));
    places[0] = glm::rotate(glm::mat4(1), glm::radians(90.f), glm::vec3(0, 1, 0)) *
                glm::translate(glm::mat4(1), glm::vec3(0, 0, 2));
    ASSERT_TRUE(draw(keep));
    EXPECT_EQ(covered_faces(), (std::array{true, false, false, true, false, false}))
        << "the shadow did not follow what casts it";

    expect_accepted = false;
    EXPECT_FALSE(draw([](auto& bad) { bad.faces.resolution *= 2; }));
    EXPECT_FALSE(draw([](auto& bad) { bad.faces.matrices = bad.faces.matrices.first(5); }));
    EXPECT_FALSE(draw([](auto& bad) { bad.faces.terrain = {}; }));
    EXPECT_FALSE(draw([](auto& bad) { bad.faces.caster = {}; }));
    EXPECT_FALSE(draw([](auto& bad) { bad.targets.target = {}; }));
    Rhi::destroy_local_shadow(registry, targets);
    EXPECT_FALSE(targets.depth || targets.target);
}

TEST_F(RhiVulkanShadow, OnlyAChosenLightDrawsAndFollowsItsCasters) {
    LocalShadowPass local;
    LocalShadowInput around;
    std::size_t asked = 0;
    glm::mat4 place = glm::translate(glm::mat4(1), glm::vec3(2, 0, 0)) *
                      glm::rotate(glm::mat4(1), glm::radians(90.f), glm::vec3(0, 1, 0));
    around.submit_terrain = [&](const glm::vec4(&)[6]) {
        ++asked;
        return TerrainSubmitStats{.visible_chunks = 1, .draws = 2, .indices = 3};
    };
    around.submit_casters = [&](Shader& shader, const glm::vec4(&)[6]) {
        auto command = trees(shader, {&place, 1});
        command.two_sided = true;
        EXPECT_TRUE(plant(command)) << draws->last_refusal();
    };
    const auto draw = [&] {
        TerrainSubmitStats stats;
        const auto run = [&] {
            stats = local.execute(registry, pass, around, Rhi::RasterState::QueryExternal());
        };
        if (around.light) {
            lockstep(run);
        } else {
            const Rhi::DeviceScope scope(*this); // nothing reaches either backend
            run();
        }
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
        return stats.draws;
    };
    EXPECT_EQ(draw(), 0u);
    EXPECT_EQ(asked, 0u);
    EXPECT_EQ(local_shadows(), 0u);
    EXPECT_FALSE(local.ready() || local.targets().depth) << "no light, no images";

    const PointLight fire{.position = {0, 0, 0}, .radius = 7};
    around.light = &fire;
    EXPECT_GT(draw(), 0u);
    ASSERT_TRUE(local.ready());
    EXPECT_EQ(local_shadows(), 1u);
    const auto right = gl_values(local.targets().depth);
    EXPECT_TRUE(std::ranges::any_of(right, [](float z) { return z < 1; }));
    place = glm::translate(glm::mat4(1), glm::vec3(0, .5f, 0)) * place;
    EXPECT_GT(draw(), 0u);
    EXPECT_NE(gl_values(local.targets().depth), right) << "the caster moved";

    around.light = nullptr;
    EXPECT_EQ(draw(), 0u);
    EXPECT_FALSE(local.ready()) << "the fire is out";
    EXPECT_EQ(local_shadows(), 2u);
    local.destroy(registry);
    EXPECT_FALSE(local.targets().depth || local.targets().target);
}

TEST_F(RhiVulkanShadow, KeepsCastersInsideAShadowDraw) {
    const std::array places{glm::mat4(1)};
    ASSERT_NE(pass.caster_shader(), nullptr);
    ASSERT_TRUE(mirror_program(pass.caster_shader()->handle()));
    const Rhi::DeviceScope scope(*draws);
    auto command = trees(*pass.caster_shader(), places);
    command.albedo = {}; // Nothing else may be wrong with it.
    command.albedo_layer = -1;
    EXPECT_FALSE(plant(command));
    EXPECT_NE(draws->last_refusal().find("shadow"), std::string::npos) << draws->last_refusal();
}

} // namespace
} // namespace VulkanTest
