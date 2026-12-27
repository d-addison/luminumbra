#include "rhi_vulkan_terrain.h"

#include "../support/UniqueTempPath.h"
#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/Canopy.h"
#include "luminumbra_client/rendering/GBufferTargets.h"
#include "luminumbra_client/rendering/InstanceCulling.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_client/rendering/PassShaderLayouts.h"
#include "luminumbra_client/rendering/Shader.h"
#include "luminumbra_client/rendering/StaticModelTex.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"
#include "luminumbra_client/rendering/rhi/SceneTextures.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/LogDispatcherSink.h"
#include "pass_resource_probe.h"
#include "synthetic_mesh_fixture.h"

#include <glm/gtc/matrix_transform.hpp>
#include <spdlog/sinks/base_sink.h>

#include <cstdlib>
#include <mutex>

namespace VulkanTest {
namespace {
namespace Components = Luminumbra::Components;
using Place = Components::TransformComponent;
using Player = luminumbra::animation::AnimationPlayerComponent;

// The real scene pass with a few props and actors in front of the camera.
class RhiVulkanGBuffer : public VulkanLockstep {
protected:
    static constexpr unsigned wide = 64, high = 32;
    using Texel = std::array<std::uint8_t, 4>;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        image_tolerance = 4e-3f;
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glViewport(0, 0, wide, high);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        camera.Zoom = 90;
        camera.Front = {0, 0, -1};
        camera.Position = {0, 0, 0};
        context.camera = &camera;
        context.registry = &registry;
        context.frustum_planes = planes.data();
        context.isolation = &isolation;
        context.screen_width = context.internal_width = wide;
        context.screen_height = context.internal_height = high;
        input.root_path = LUMINUMBRA_SOURCE_ROOT;
        input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
            return TerrainSubmitStats{};
        };
        input.submit_ladder = [](const FarWorldPrepareDraw&) {
            return FarWorldSubmitStats{};
        };
        pass.init_geometry_shader(input.root_path);
        pass.init_instanced_static_mesh(input.root_path);
        pass.init_skinned_mesh(input.root_path);
        pass.init_gbuffer(registry, wide, high);
        ASSERT_TRUE(pass.gbuffer().target);

        constexpr std::array<Texel, 4> rows{
            {{64, 128, 192, 0}, {}, {0, 255, 0, 0}, {255, 255, 255, 255}}};
        GLuint table = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &table);
        names.push_back(table);
        glTextureStorage2D(table, 1, GL_RGBA8, 1, 4);
        glTextureSubImage2D(table, 0, 0, 0, 1, 4, GL_RGBA, GL_UNSIGNED_BYTE, rows.data());
        glTextureParameteri(table, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(table, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        context.material_lut = RenderProbe::Texture(context, "material_lut", table);
        context.terrain_textures = context.terrain_normals = RenderProbe::Array(
            registry, "terrain", array({{61, 177, 99, 255}, {128, 128, 255, 255}}));
        input.far_selection =
            SelectFarWorld(FarWorldMode::Legacy, FarWorldPurpose::World, FarWorldRefusal::None);
        camera.SelectFarWorldPlane(FarWorldMode::Legacy);
        look();
    }
    void TearDown() override {
        glUseProgram(0);
        pass.reset_shaders();
        pass.destroy_skinned_mesh();
        pass.destroy_instanced_static_mesh();
        pass.destroy_gbuffer(registry);
        VulkanLockstep::TearDown();
    }

    // The camera of this frame, and of the last one a little to the side.
    void look() {
        const auto projection = camera.GetProjectionMatrix(float(wide), float(high));
        context.prev_view_proj = glm::translate(projection, {.25f, 0, 0});
        context.set_gbuffer_depth_contract(false, projection, context.taau_jitter_ndc);
    }

    // Layers of one flat color each.
    GLuint array(const std::vector<Texel>& layers) {
        GLuint image = 0;
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &image);
        names.push_back(image);
        glTextureStorage3D(image, 1, GL_RGBA8, 1, 1, static_cast<GLsizei>(layers.size()));
        glTextureSubImage3D(image,
                            0,
                            0,
                            0,
                            0,
                            1,
                            1,
                            static_cast<GLsizei>(layers.size()),
                            GL_RGBA,
                            GL_UNSIGNED_BYTE,
                            layers.data());
        glTextureParameteri(image, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(image, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return image;
    }

    static std::unique_ptr<Mesh> card(float size) {
        return MeshLoader::CreateFromArrays({{{-size, -size, 0}, {0, 0, 1}, {0, 0}},
                                             {{size, -size, 0}, {0, 0, 1}, {1, 0}},
                                             {{size, size, 0}, {0, .6f, .8f}, {1, 1}},
                                             {{-size, size, 0}, {0, 0, 1}, {0, 1}}},
                                            {0, 1, 2, 0, 2, 3});
    }
    entt::entity prop(const std::string& key, glm::vec3 at, unsigned material) {
        const auto entity = entities.create();
        entities.emplace<Place>(entity).position = {at.x, at.y, at.z};
        auto& mesh = entities.emplace<Components::StaticMeshComponent>(entity);
        mesh.meshPath = key;
        mesh.materialId = material;
        return entity;
    }

    // One frame. The commands compare themselves; this makes sure there was a picture.
    void frame() {
        ++context.frame_index;
        lockstep([&] {
            const auto stats = pass.execute(context, entities, input, {.cull_enabled = GL_TRUE});
            EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        });
        const auto depth = gl_values(registry.texture("gbuffer_depth"));
        EXPECT_TRUE(std::ranges::any_of(depth, [](float z) { return z > 0; })) << "empty";
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    }
    bool moved() const {
        return std::ranges::any_of(gl_values(registry.texture("gbuffer_motion")),
                                   [](float value) { return value != 0; });
    }

    Rhi::GBufferBegin stage() {
        return {registry,
                pass.gbuffer().target,
                {wide, high},
                false,
                context.gbuffer_samples(registry)};
    }

    Camera camera;
    entt::registry entities;
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    std::array<glm::vec4, 6> planes{};
    RenderContext context;
    GBufferPassInput input;
    GBufferPass pass;
};

TEST_F(RhiVulkanGBuffer, MatchesPropsThatRestMoveAndSway) {
    pass.register_cached_mesh("procgen://tree_test_leaf", card(1));
    pass.register_cached_mesh("procgen://card", card(1.5f));
    prop("procgen://tree_test_leaf", {-3, -.5f, -4}, 23);
    prop("procgen://tree_test_leaf", {-4.5f, .5f, -5}, 23);
    const auto mover = prop("procgen://card", {2, 0, -4}, 17);
    auto& turned = entities.get<Place>(prop("procgen://card", {4, 1, -6}, 17));
    turned.rotation = glm::angleAxis(.6f, glm::vec3(0, 1, 0));
    frame();
    EXPECT_GE(instanced(), 2u);
    context.time_seconds = 1;
    entities.patch<Place>(mover, [](auto& place) { place.position = {2.5f, .4f, -4}; });
    frame();
    EXPECT_TRUE(moved());
}

TEST_F(RhiVulkanGBuffer, MatchesModelTexturesWithHolesAndBothSides) {
    // The second layer is cut away by its alpha.
    StaticModelTex solid, cut;
    solid.albedoLayer = solid.surfaceLayer = 0;
    solid.normalLayer = 1;
    solid.metallicFactor = .5f;
    cut.albedoLayer = cut.surfaceLayer = 1;
    cut.normalLayer = 0;
    cut.alphaTest = cut.doubleSided = true;
    input.static_model_texture_array = RenderProbe::Array(
        registry, "model_texture", array({{190, 50, 17, 255}, {130, 82, 51, 0}}));
    input.static_model_normal_array = RenderProbe::Array(
        registry, "model_normal", array({{108, 121, 251, 255}, {153, 129, 249, 255}}));
    input.static_model_surface_array = RenderProbe::Array(
        registry, "model_surface", array({{71, 191, 24, 255}, {99, 148, 122, 255}}));
    input.static_model_tex = [&](const std::string& key) -> const StaticModelTex* {
        return key == "procgen://solid" ? &solid : key == "procgen://cut" ? &cut : nullptr;
    };
    pass.register_cached_mesh("procgen://solid", card(1));
    pass.register_cached_mesh("procgen://cut", card(1));
    prop("procgen://solid", {-2, 0, -4}, 17);
    const auto hidden = prop("procgen://cut", {2, 0, -4}, 18);
    frame();
    // From behind and no longer cut away.
    cut.albedoLayer = 0;
    entities.patch<Place>(
        hidden, [](auto& place) { place.rotation = glm::angleAxis(3.f, glm::vec3(0, 1, 0)); });
    frame();
}

// A bush is lit alike from both sides, so its leaves keep one normal. A sheet of cloth turns its
// normal to the viewer. Both are drawn two-sided.
TEST_F(RhiVulkanGBuffer, KeepsTheNormalsOfBushesSeenFromBehind) {
    StaticModelTex leaf;
    leaf.albedoLayer = 0;
    leaf.doubleSided = true;
    input.static_model_texture_array = RenderProbe::Array(
        registry, "model_texture", array({{190, 50, 17, 255}, {130, 82, 51, 255}}));
    input.static_model_tex = [&](const std::string& key) -> const StaticModelTex* {
        return key == "procgen://leaf" ? &leaf : nullptr;
    };
    pass.register_cached_mesh("procgen://leaf", card(1));
    const auto bush = prop("procgen://leaf", {0, 0, -4}, 18);
    entities.get<Place>(bush).rotation = glm::angleAxis(3.f, glm::vec3(0, 1, 0));

    leaf.flipBackNormals = true;
    frame();
    const auto turned = gl_values(registry.texture("gbuffer_normal"));
    leaf.flipBackNormals = false;
    frame();
    const auto kept = gl_values(registry.texture("gbuffer_normal"));
    EXPECT_NE(turned, kept) << "the setting has to reach the picture";
}

TEST_F(RhiVulkanGBuffer, MatchesKitPagesAndLeavesThatPassLight) {
    // A page has its own three maps, so the shared arrays and other layers must not show through.
    const Texel shared{255, 0, 255, 255};
    const auto page = [&](const std::string& name, Texel color, Texel normal, Texel surface) {
        StaticModelTex tex;
        tex.albedoLayer = tex.normalLayer = tex.surfaceLayer = 0;
        tex.maps = {
            RenderProbe::Array(registry, (name + "_color").c_str(), array({color, shared})),
            RenderProbe::Array(registry, (name + "_normal").c_str(), array({normal, shared})),
            RenderProbe::Array(registry, (name + "_surface").c_str(), array({surface, shared}))};
        return tex;
    };
    auto bark = page("bark", {120, 70, 30, 255}, {108, 121, 251, 255}, {200, 180, 10, 255});
    auto leaf = page("leaf", {40, 160, 60, 255}, {153, 129, 249, 255}, {240, 120, 0, 255});
    leaf.leafLight = {.4f, .9f, .2f, .7f};
    leaf.doubleSided = true;
    input.static_model_texture_array =
        RenderProbe::Array(registry, "model_texture", array({shared, shared}));
    input.static_model_normal_array =
        RenderProbe::Array(registry, "model_normal", array({shared, shared}));
    input.static_model_surface_array =
        RenderProbe::Array(registry, "model_surface", array({shared, shared}));
    input.static_model_tex = [&](const std::string& key) -> const StaticModelTex* {
        return key == "procgen://bark"                            ? &bark
               : key == "procgen://leaf" || key == Canopy::Key(2) ? &leaf
                                                                  : nullptr;
    };
    pass.register_cached_mesh("procgen://bark", card(1));
    // The length of a normal above one says how much light a leaf passes.
    const glm::vec3 thin{0, 0, 1.6f};
    pass.register_cached_mesh("procgen://leaf",
                              MeshLoader::CreateFromArrays({{{-1, -1, 0}, thin, {0, 0}},
                                                            {{1, -1, 0}, thin, {1, 0}},
                                                            {{1, 1, 0}, thin, {1, 1}},
                                                            {{-1, 1, 0}, thin, {0, 1}}},
                                                           {0, 1, 2, 0, 2, 3}));
    prop("procgen://bark", {-2, 0, -4}, 17);
    prop("procgen://leaf", {2, 0, -4}, 23);
    frame();
    EXPECT_GE(instanced(), 2u);
    ASSERT_TRUE(pass.gbuffer().authored()) << "leaves keep their light in the authored plane";
    const auto lit = gl_values(pass.gbuffer().authored());
    leaf.leafLight = {.9f, .3f, .2f, .7f};
    frame();
    EXPECT_NE(gl_values(pass.gbuffer().authored()), lit);
    // Now the light goes, but the plane stays.
    leaf.leafLight.a = 0;
    frame();
    EXPECT_NE(gl_values(pass.gbuffer().authored()), lit);
}

TEST_F(RhiVulkanGBuffer, MatchesActorsWithTheirPreviousPose) {
    Luminumbra::TestSupport::ScopedTempFile asset{"vulkan-skin-", ".lmesh"};
    luminumbra::test::WriteTwoBoneMesh(asset.Path());
    ASSERT_TRUE(registry.reserve_palette_history(2));
    const auto pose = [](float root, float wing) {
        std::vector<float> bones(32);
        for (std::size_t i = 0; i < 16; i += 5)
            bones[i] = bones[i + 16] = 1;
        bones[12] = root;
        bones[28] = wing;
        return bones;
    };
    std::array<entt::entity, 2> actors{};
    for (std::size_t i = 0; i < actors.size(); ++i) {
        actors[i] = entities.create();
        entities.emplace<Place>(actors[i]).position = {i ? -2.f : -6.f, i ? 0.f : .25f, -4};
        auto& mesh = entities.emplace<Components::SkinnedMeshComponent>(actors[i]);
        mesh.meshPath = asset.Path().filename().string();
        mesh.materialId = 17;
        mesh.tintR = .5f;
        entities.emplace<Player>(actors[i]).palette = pose(i ? -.5f : 0, i ? -.5f : .5f);
    }
    pass.prepare_meshes(entities, asset.Path().parent_path(), UploadPresentation::Settled);
    context.skinned_textures =
        RenderProbe::Array(registry,
                           "skinned_textures",
                           array({{255, 0, 255, 255}, {88, 172, 224, 255}, {227, 128, 210, 255}}));
    context.skinned_albedo_layer = 1;
    context.skinned_normal_layer = 2;
    context.prev_view_proj = context.gbuffer_projection * camera.GetViewMatrix();
    frame();
    EXPECT_EQ(skinned(), 2u);
    for (const auto actor : actors)
        entities.get<Player>(actor).palette = pose(0, 0);
    frame();
    EXPECT_EQ(skinned(), 4u);
    EXPECT_TRUE(moved()); // Only the bones have moved.

    // One of them gets a page of its own, and the other keeps the shared array behind it.
    const auto shared = gl_values(registry.texture("gbuffer_albedo"));
    const std::filesystem::path made = std::filesystem::path(KIT_FIXTURE_DIR) / "moving_model";
    Rhi::SceneTextures textures(registry);
    textures.skinned_pages().configure({4096, 64 * kTextureMiB});
    ASSERT_TRUE(textures.load_skinned_texture_sets(
        {{made / "color.ktx2", made / "normal.ktx2", made / "orm.ktx2"}, {}}));
    textures.populate_gbuffer(context);
    entities.get<Components::SkinnedMeshComponent>(actors[1]).textureSet = 1;
    frame();
    EXPECT_EQ(skinned(), 6u);
    EXPECT_NE(gl_values(registry.texture("gbuffer_albedo")), shared);
    for (int i = 0; i < 20; ++i) {
        textures.skinned_pages().request(0, 1000);
        textures.skinned_pages().update();
    }
    EXPECT_EQ(textures.skinned_pages().view(0)->side, 512u);
    textures.populate_gbuffer(context);
    frame();
    // The page goes to the second actor, so the first must find the shared array again.
    std::swap(entities.get<Components::SkinnedMeshComponent>(actors[0]).textureSet,
              entities.get<Components::SkinnedMeshComponent>(actors[1]).textureSet);
    frame();
    EXPECT_EQ(skinned(), 10u);
    // Changing only the shared normal must reach the G-buffer even beside a private page.
    const auto flat = gl_values(pass.gbuffer().normal());
    const auto colour = gl_values(pass.gbuffer().albedo());
    context.skinned_normals = RenderProbe::Array(
        registry, "tilted_normals", array({{227, 128, 210, 255}, {227, 128, 210, 255}}));
    frame();
    EXPECT_EQ(skinned(), 12u);
    EXPECT_NE(gl_values(pass.gbuffer().normal()), flat);
    const auto tilted = gl_values(pass.gbuffer().albedo());
    ASSERT_EQ(tilted.size(), colour.size());
    for (std::size_t i = 0; i < colour.size(); ++i) {
        if (i % 4 != 3) { // Alpha holds roughness, which can depend on the normal.
            EXPECT_EQ(tilted[i], colour[i]);
        }
    }

    // With both palettes at rest, moving one body changes only its own motion.
    const auto check = [&](float left, float right) {
        frame();
        const auto depth = gl_values(pass.gbuffer().depth());
        const auto motion = gl_values(pass.gbuffer().motion());
        ASSERT_EQ(depth.size(), wide * high);
        ASSERT_EQ(motion.size(), depth.size() * 2);
        const auto pixel = [&](unsigned x, float expected) {
            const auto at = wide * (high / 2) + x;
            ASSERT_GT(depth[at], 0.f);
            EXPECT_NEAR(motion[2 * at], expected, 4e-3f);
            EXPECT_NEAR(motion[2 * at + 1], 0.f, 4e-3f);
        };
        pixel(24, left);
        pixel(40, right);
    };
    entities.patch<Place>(actors[0], [](auto& transform) { transform.position.x += .5f; });
    check(-2, 0);
    camera.Position.x = .5f;
    check(2, 2);
    context.scene_textures = nullptr;
    context.skinned_textures = {};
    context.skinned_normals = {};
}

TEST_F(RhiVulkanGBuffer, MatchesTerrainBesideAProp) {
    TerrainChunks ground;
    ASSERT_NO_FATAL_FAILURE(ground.add({-3, 0, -5}, 1.5f, 3));
    ASSERT_NO_FATAL_FAILURE(ground.add({1, .5f, -4}, .8f, 9));
    ASSERT_NO_FATAL_FAILURE(ground.add({3, -.5f, -7}, 2, 17));
    unsigned submitted = 0;
    input.submit_terrain_chunks = [&](const glm::vec4(&)[6]) {
        ++submitted;
        submit_terrain(ground.pool, ground.stream, ground.submission());
        return TerrainSubmitStats{};
    };
    pass.register_cached_mesh("procgen://card", card(1));
    prop("procgen://card", {0, 0, -4.5f}, 17);
    frame();
    const auto first = gl_values(registry.texture("gbuffer_depth"));
    // Two chunks trade places, so each must find its own origin.
    std::swap(ground.origins[0], ground.origins[2]);
    frame();
    EXPECT_NE(gl_values(registry.texture("gbuffer_depth")), first);
    EXPECT_EQ(submitted, 2u);
    EXPECT_EQ(terrain_draws(), 2u);
}

TEST_F(RhiVulkanGBuffer, LeavesOutTerrainBehindAWall) {
    TerrainChunks ground;
    ASSERT_NO_FATAL_FAILURE(ground.add_wall({-1.5f, 0, -3}, {1.5f, 0, 0}, {0, 1.5f, 0}));
    ASSERT_NO_FATAL_FAILURE(ground.add({2, 0, -5}, .8f, 9));
    // More chunks than one word of the visibility mask holds.
    constexpr std::size_t behind = 40;
    for (std::size_t i = 0; i < behind; ++i)
        ASSERT_NO_FATAL_FAILURE(
            ground.add({-5 + .6f * float(i % 8), -1.2f + .6f * float(i / 8), -6}, .15f, 17));
    const auto chunks = ground.commands.size();
    CullingStreams culling;
    ASSERT_NO_FATAL_FAILURE(culling.prepare(*draws, ground.stream));
    input.submit_terrain_chunks = [&](const glm::vec4(&)[6]) {
        submit_terrain(ground.pool, ground.stream, ground.submission(), &culling.vulkan);
        return TerrainSubmitStats{};
    };
    const auto next = [&] {
        culling.begin({.resources = &registry,
                       .depth = registry.texture("gbuffer_depth"),
                       .width = wide,
                       .height = high,
                       .frame = context.frame_index + 1,
                       .eye = camera.Position,
                       .forward = camera.Front,
                       .projection = context.gbuffer_projection,
                       .view = camera.GetViewMatrix()});
        frame();
        return gl_values(registry.texture("gbuffer_depth"));
    };
    const auto walled = next(); // Draws all, as nothing is known yet.
    EXPECT_EQ(next(), walled);
    EXPECT_EQ(culling.hidden(*vulkan, chunks), behind);
    EXPECT_EQ(culling.left(*vulkan), 0u) << "nothing had to be drawn after all";
    // The wall is gone, and what it hid must appear in this very frame.
    ground.origins[0].x = 5;
    EXPECT_NE(next(), walled);
    EXPECT_EQ(culling.hidden(*vulkan, chunks), behind);
    EXPECT_EQ(culling.left(*vulkan), behind);
    next();
    EXPECT_EQ(culling.hidden(*vulkan, chunks), 0u);
}

// The lines of LUMIN_HIZ_STATS.
class TriangleLines {
public:
    TriangleLines() {
        setenv("LUMIN_HIZ_STATS", "1", 1);
        Log::GetDispatcherSink()->Attach(sink_);
    }
    ~TriangleLines() {
        Log::GetDispatcherSink()->Detach(sink_);
        unsetenv("LUMIN_HIZ_STATS");
    }
    TriangleLines(const TriangleLines&) = delete;
    TriangleLines& operator=(const TriangleLines&) = delete;
    std::vector<std::string> take() {
        return std::exchange(sink_->lines, {});
    }

private:
    struct Sink final : spdlog::sinks::base_sink<std::mutex> {
        std::vector<std::string> lines;
        void sink_it_(const spdlog::details::log_msg& message) override {
            const std::string_view text(message.payload.data(), message.payload.size());
            if (text.starts_with("Hi-Z enabled="))
                lines.emplace_back(text);
        }
        void flush_() override {}
    };
    const std::shared_ptr<Sink> sink_ = std::make_shared<Sink>();
};

TEST_F(RhiVulkanGBuffer, CountsTheTrianglesOfTerrain) {
    TerrainChunks ground;
    ASSERT_NO_FATAL_FAILURE(ground.add_wall({-1.5f, 0, -3}, {1.5f, 0, 0}, {0, 1.5f, 0}));
    ASSERT_NO_FATAL_FAILURE(ground.add({-1.5f, 0, -6}, .15f, 17)); // Behind the wall.
    for (const bool culled : {false, true}) {
        SCOPED_TRACE(culled);
        TriangleLines lines;
        Rhi::TerrainStream opengl, vulkan_stream;
        EXPECT_EQ(opengl.prewarm_occlusion(LUMINUMBRA_SOURCE_ROOT, culled), culled);
        {
            const Rhi::DeviceScope scope(*draws);
            EXPECT_EQ(vulkan_stream.prewarm_occlusion(LUMINUMBRA_SOURCE_ROOT, culled), culled);
        }
        std::vector<std::string> on_opengl, on_vulkan;
        input.submit_terrain_chunks = [&](const glm::vec4(&)[6]) {
            submit_terrain(ground.pool, opengl, ground.submission(), &vulkan_stream, [&](bool vk) {
                auto& kept = vk ? on_vulkan : on_opengl;
                for (auto& line : lines.take())
                    kept.push_back(std::move(line));
            });
            return TerrainSubmitStats{};
        };
        for (int i = 0; i < 8; ++i) {
            const Rhi::TerrainStream::OcclusionView view{.resources = &registry,
                                                         .depth = registry.texture("gbuffer_depth"),
                                                         .width = wide,
                                                         .height = high,
                                                         .frame = context.frame_index + 1,
                                                         .eye = camera.Position,
                                                         .forward = camera.Front,
                                                         .projection = context.gbuffer_projection,
                                                         .view = camera.GetViewMatrix()};
            opengl.begin_occlusion(view);
            vulkan_stream.begin_occlusion(view);
            frame();
            gl_values(registry.texture("gbuffer_depth"));
        }
        ASSERT_EQ(on_opengl.size(), 4u) << "each count is read when its slot comes round";
        EXPECT_EQ(on_vulkan, on_opengl);
        EXPECT_TRUE(on_opengl.back().ends_with(culled ? "triangles=2" : "triangles=4"))
            << on_opengl.back();
    }
}

TEST_F(RhiVulkanGBuffer, MatchesManyPropsDrawnFromTheCullingResult) {
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.hiz_pyramid", "hiz_pyramid.comp"));
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.instance_cull", "instance_cull.comp"));
    // Instances of one bin land in any order.
    constexpr std::size_t population = 128;
    arrange[{"shader.instance_cull", 5u}] = [](std::vector<std::byte>& bytes) {
        std::vector<Rhi::IndexedRange> commands(bytes.size() / sizeof(Rhi::IndexedRange));
        std::memcpy(commands.data(), bytes.data(), commands.size() * sizeof(commands[0]));
        for (std::size_t at = 0; at + population <= commands.size(); at += population)
            std::ranges::sort(
                std::span(commands).subspan(at, population), {}, [](const auto& command) {
                    return std::pair(command.count == 0, command.base_instance);
                });
        std::memcpy(bytes.data(), commands.data(), commands.size() * sizeof(commands[0]));
    };
    context.lod_view = LodView::FromProjection(float(high), context.gbuffer_projection[1][1]);
    pass.register_cached_mesh("procgen://card", card(.15f));
    for (std::size_t i = 0; i < population; ++i)
        prop("procgen://card",
             {(float(i % 16) - 7.5f) * .45f, (float(i / 16) - 3.5f) * .45f, -4},
             i % 16 < 8 ? 17u : 23u);
    std::size_t indirect = 0;
    const auto draw = [&] {
        ++context.frame_index;
        lockstep([&] {
            const auto stats = pass.execute(context, entities, input, {});
            EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
            indirect += stats.instances.indirect_calls;
        });
    };
    draw();
    draw(); // The second frame also tests against the depth of the first.
    EXPECT_GT(indirect, 0u);
    EXPECT_GT(instanced(), 0u);
}

TEST_F(RhiVulkanGBuffer, MatchesDistantTreesAndRefusesTheSameMistakes) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    Shader shader((root / "tree_impostor.vert").string().c_str(),
                  (root / "tree_impostor.frag").string().c_str());
    ASSERT_TRUE(shader.IsValid());
    const auto* layout = FindPassExpectedLayout("gbuffer_impostor");
    ASSERT_TRUE(layout && shader.ValidateLayout(*layout));
    constexpr int side = 64, grid = 4;
    const auto picture = [&](const char* key, bool silhouette) {
        std::vector<Texel> pixels;
        for (int y = 0; y < side; ++y)
            for (int x = 0; x < side; ++x) {
                const int u = x % 16, v = y % 16;
                const bool inside = u > 2 && u < 13 && v < 14;
                pixels.push_back(silhouette ? Texel{std::uint8_t(40 + 10 * u),
                                                    std::uint8_t(200 - 8 * v),
                                                    std::uint8_t(30 + x),
                                                    std::uint8_t(inside ? 255 : 0)}
                                            : Texel{std::uint8_t(120 + u), 130, 180, 255});
            }
        GLuint image = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &image);
        names.push_back(image);
        glTextureStorage2D(image, 1, GL_RGBA8, side, side);
        glTextureSubImage2D(image, 0, 0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glTextureParameteri(image, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(image, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return Resources::import_texture(registry, key, image);
    };
    const Rhi::ImpostorImages images{picture("tree_color", true), picture("tree_normal", false)};
    std::vector<ImpostorInstance> trees;
    for (const float x : {-3.f, 0.f, 2.5f})
        trees.push_back(
            {glm::scale(glm::translate(glm::mat4(1), glm::vec3(x, -1, -6 - x)), glm::vec3(1.5f)),
             glm::vec4(1, .9f, .8f + .05f * x, 1)});
    const auto view = camera.GetViewMatrix();
    unsigned written = 0;
    const auto parameters = [&](Rhi::ProgramHandle) {
        ++written;
        shader.setInt("u_lodFade", 0);
        shader.setMat4("u_proj", context.gbuffer_projection);
        shader.setMat4("u_view", view);
        shader.setMat4("u_prev_view_proj", context.prev_view_proj);
        shader.setMat4("u_current_view_proj", context.gbuffer_projection * view);
        shader.setVec2("u_render_size", glm::vec2(wide, high));
        shader.setVec2("u_quadExtent", glm::vec2(1));
        shader.setVec3("u_cameraPos", camera.Position);
        shader.setFloat("u_radius", 1);
        shader.setVec3("u_center", glm::vec3(0, 1, 0));
        shader.setFloat("u_grid", float(grid));
        shader.setFloat("u_materialId", 19.f / 255);
        shader.setInt("u_albedo", 0);
        shader.setInt("u_normal", 1);
    };
    const Rhi::ParameterWriter writer(parameters);
    Rhi::InstanceStreams streams;
    streams.create();
    const auto scene = stage();
    lockstep([&] {
        auto& encoder = Rhi::current_device().graphics();
        ASSERT_TRUE(encoder.begin_gbuffer(scene));
        const auto draw = [&](Rhi::ImpostorImages pair, int tiles) {
            return encoder.draw_impostors(
                {scene, shader.handle(), false, streams.handle(), pair, tiles, trees, writer});
        };
        EXPECT_TRUE(draw(images, grid));
        EXPECT_EQ(written, 2u) << "once on each device";
        const auto depth = gl_values(registry.texture("gbuffer_depth"));
        EXPECT_TRUE(std::ranges::any_of(depth, [](float z) { return z > 0; }));

        expect_accepted = false;
        EXPECT_FALSE(draw(images, 0));
        EXPECT_FALSE(draw(images, 5));
        EXPECT_FALSE(draw({images.normal, images.normal}, grid));
        EXPECT_FALSE(draw({images.albedo, {}}, grid));
        // An image that the draw also writes.
        EXPECT_FALSE(draw({registry.texture("gbuffer_normal"), images.normal}, grid));
        EXPECT_EQ(written, 2u);
    });
    Rhi::finish_gbuffer();
    EXPECT_EQ(impostors(), 6u);
}

TEST_F(RhiVulkanGBuffer, RefusesInstancesThatDoNotFitTogether) {
    pass.register_cached_mesh("procgen://card", card(1));
    const auto mesh = pass.cached_mesh("procgen://card");
    if (!mesh)
        FAIL() << "the mesh is not cached";
    const auto scene = stage();
    const Rhi::GBufferProgram program{
        scene, pass.instanced_static_mesh_shader()->handle(), false, Rhi::GBufferProducer::Static};
    Rhi::InstanceStreams streams;
    streams.create();
    const std::array models{glm::translate(glm::mat4(1), glm::vec3(0, 0, -4))};
    const std::array surfaces{StaticInstanceSurface{}};
    const auto nothing = [](Rhi::ProgramHandle) {
    };
    const Rhi::InstanceDraw good{program,
                                 {streams.handle(), mesh->geometry, 6, models},
                                 surfaces,
                                 17,
                                 nullptr,
                                 0,
                                 0,
                                 false,
                                 false,
                                 true,
                                 false,
                                 Rhi::ParameterWriter(nothing)};
    lockstep([&] {
        auto& encoder = Rhi::current_device().graphics();
        ASSERT_TRUE(encoder.begin_gbuffer(scene));
        ASSERT_TRUE(encoder.bind_gbuffer(program));
        EXPECT_TRUE(encoder.draw_instances(good));
        expect_accepted = false;
        const auto refused = [&](auto change) {
            auto draw = good;
            change(draw);
            EXPECT_FALSE(encoder.draw_instances(draw));
        };
        refused([](auto& draw) { draw.surfaces = {}; });
        refused([](auto& draw) { draw.batch.matrices = {}; });
        refused([](auto& draw) { ++draw.batch.indices; });
        refused([](auto& draw) { draw.batch.geometry = {}; });
        const std::array<glm::mat4, 2> many{};
        refused([&](auto& draw) { draw.previous_models = many; });
    });
    Rhi::finish_gbuffer();
}

} // namespace
} // namespace VulkanTest
