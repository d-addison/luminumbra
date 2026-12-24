// The buffers that passes keep and fill themselves, made and drawn without any OpenGL.
#include "../support/UniqueTempPath.h"
#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/rendering/SkyAtmosphereLut.h"
#include "luminumbra_client/rendering/passes/DecalBoxPass.h"
#include "luminumbra_client/rendering/passes/FoliagePass.h"
#include "luminumbra_client/rendering/passes/GlassOitPass.h"
#include "luminumbra_client/rendering/passes/ParticlePass.h"
#include "luminumbra_client/rendering/passes/SkyboxPass.h"
#include "luminumbra_client/rendering/passes/WaterPass.h"
#include "luminumbra_client/rendering/passes/WaterfallPass.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "rendering/rhi/FoliageDraw.h"
#include "rendering/rhi/FrameStages.h"
#include "rendering/rhi/ParticleDraw.h"
#include "rendering/rhi/SceneStorage.h"
#include "rendering/rhi/WaterDraw.h"
#include "rendering/rhi/WaterfallDraw.h"
#include "synthetic_mesh_fixture.h"
#include "vulkan_scene_fixture.h"

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>

namespace {
using namespace VulkanTest;

class RhiVulkanStreams : public VulkanScene {
protected:
    using Half = std::array<std::uint16_t, 4>;
    using Sides = std::array<std::size_t, 2>;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanScene::SetUp());
        ASSERT_NO_FATAL_FAILURE(open_scene());
    }
    void TearDown() override {
        if (target)
            Rhi::PassResources::current()->release(target);
        close_scene();
        VulkanScene::TearDown();
    }

    // An empty lit image. Its depth is its own, because draws read that of the scene.
    void open_lit() {
        draw_scene();
        lit = image<Half>("lit", Rhi::StorageFormat::RGBA16F, {{}}, wide, high);
        const auto own_depth = Rhi::create_depth(*registry, "lit_depth", {wide, high}, "lit.depth");
        ASSERT_TRUE(own_depth);
        target = Rhi::PassResources::current()->create_target({{&lit, 1}, {}, own_depth});
        ASSERT_TRUE(target);
        context.fullscreen.scene.target = target;
        context.point_lights = &lights;
        context.sun.direction = {0, -1, 0};
        context.sun.color = glm::vec3(1);
        context.sun.intensity = 1;
    }
    // Nothing but the depth of the scene, as at the start of a frame.
    void empty_lit() {
        EXPECT_TRUE(Rhi::PassResources::current()->clear(lit, 0));
        const Rhi::Extent extent{wide, high};
        EXPECT_TRUE(Rhi::current_device().graphics().copy_depth(
            {*registry, pass.gbuffer().target, target, extent, extent}, false))
            << draws->last_refusal();
    }
    // How many texels of the left and of the right half hold something.
    template<class T>
    Sides covered(Rhi::TextureHandle from) {
        std::vector<T> texels(std::size_t{wide} * high);
        EXPECT_TRUE(Rhi::PassResources::current()->read(
            from, 0, std::as_writable_bytes(std::span(texels))));
        Sides result{};
        for (std::size_t i = 0; i < texels.size(); ++i)
            result[i % wide >= wide / 2] += texels[i] != T{};
        return result;
    }
    Sides solid() {
        return covered<float>(pass.gbuffer().depth());
    }

    Rhi::TextureHandle lit;
    Rhi::TargetHandle target;
    std::vector<PointLight> lights;
};

TEST_F(RhiVulkanStreams, DrawsTheParticlesOfEachFrame) {
    ASSERT_NO_FATAL_FAILURE(open_lit());
    ParticlePass particles;
    particles.init_shader(LUMINUMBRA_SOURCE_ROOT);
    particles.init_buffers();
    const auto show = [&](float x) {
        ParticlePass::EffectInstance spark;
        spark.record.pos[0] = x;
        spark.record.pos[2] = -4;
        spark.record.size = 1;
        std::ranges::fill(spark.record.color, std::uint8_t{255});
        particles.set_effect_instances({&spark, 1});
        particles.update(.016f);
        empty_lit();
        return particles.execute(context, camera, {.cull_enabled = 1});
    };
    // Each frame fills the other half of the buffer. The third fills the first half again.
    for (const float x : {-4.f, 4.f, -4.f}) {
        SCOPED_TRACE(x);
        ASSERT_EQ(show(x), 1u);
        const auto [left, right] = covered<Half>(lit);
        EXPECT_GT(x < 0 ? left : right, 4u);
        EXPECT_EQ(x < 0 ? right : left, 0u);
    }
    particles.destroy_buffers();
    EXPECT_EQ(show(4), 0u);
    particles.reset_shader();
}

// The atmosphere owns the sky tables, not the registry of the scene.
TEST_F(RhiVulkanStreams, DrawsTheSmallSkyFromTheTablesOfTheAtmosphere) {
    SkyboxPass sky;
    sky.init_shader(LUMINUMBRA_SOURCE_ROOT);
    sky.init_geometry(&*registry);
    ASSERT_TRUE(sky.shader() && sky.shader()->IsValid());
    SkyAtmosphereLut tables;
    ASSERT_TRUE(tables.initialize({0, 1, 0}));
    auto clouds = Rhi::FrameStages::create_cloud(*registry, {wide / 2, high}, 2);
    ASSERT_TRUE(clouds.target && clouds.color);

    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    WeatherRenderState weather;
    std::size_t domes = 0;
    context.isolation = &isolation;
    context.weather_state = &weather;
    context.skybox_draw_counter = &domes;
    context.moon_illumination = 1;
    context.moon_direction = {0, -1, 0};
    context.sky_lut_ready = true;
    tables.populate_sky(context);
    const auto show = [&] {
        return sky.execute_dome(context,
                                camera,
                                {.cull_enabled = true,
                                 .target = clouds.target,
                                 .extent = clouds.extent,
                                 .reduced = true},
                                clouds.color);
    };
    const auto picture = [&] {
        std::vector<Half> texels(std::size_t{clouds.extent.width} * clouds.extent.height);
        EXPECT_TRUE(Rhi::PassResources::current()->read(
            clouds.color, 0, std::as_writable_bytes(std::span(texels))));
        return texels;
    };
    context.sky_day_factor = 1;
    EXPECT_FALSE(show());
    EXPECT_EQ(domes, 1u) << draws->last_refusal();
    const auto day = picture();
    EXPECT_TRUE(show()) << "the same sky was drawn again";
    EXPECT_EQ(picture(), day);

    context.sky_day_factor = 0;
    context.sun.direction = {0, 1, 0};
    EXPECT_FALSE(show());
    EXPECT_EQ(domes, 2u);
    EXPECT_NE(picture(), day);

    // Tables that are gone draw nothing, and nothing is kept for later.
    tables.destroy();
    EXPECT_FALSE(show());
    EXPECT_FALSE(show());
    EXPECT_EQ(domes, 2u);
    Rhi::FrameStages::destroy_cloud(*registry, clouds);
    sky.destroy_geometry();
}

TEST_F(RhiVulkanStreams, DrawsThePlantsThatTheProcessorPlaced) {
    ASSERT_NO_FATAL_FAILURE(open_lit());
    FoliagePass plants;
    plants.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(plants.shader() && plants.shader()->IsValid());
    Rhi::FoliageBuffers buffers;
    buffers.init();
    const auto view = camera.GetViewMatrix();
    const auto projection = context.gbuffer_projection;
    DirectionalLight sun = context.sun;
    CloudRenderState clouds{};
    const auto show = [&](Rhi::GeometryHandle geometry) {
        const Rhi::FoliageDraw draw{
            .resources = *registry,
            .inputs = {context.fullscreen.scene, sun, {.3f, .3f, .3f}, {0, -1, 0}, {}, 0, clouds},
            .extent = {wide, high},
            .program = plants.shader()->handle(),
            .geometry = geometry,
            .view = view,
            .projection = projection,
            .camera = camera.Position,
            .time = 0,
            .sway_amplitude = 0,
            .sway_speed = 0,
            .fade_start = 50,
            .fade_end = 100,
            .cull_enabled = false,
            .instance_limit = 1};
        // Without the plants of the frame before, whose depth would hide the new ones.
        draw_scene();
        empty_lit();
        return Rhi::current_device().graphics().draw_foliage(draw).draws;
    };
    for (const float x : {-4.f, 4.f}) {
        SCOPED_TRACE(x);
        Rhi::FoliageInstance blade{};
        blade.pos[0] = x;
        blade.pos[1] = -1;
        blade.pos[2] = -4;
        blade.size[0] = 1;
        blade.size[1] = 2;
        std::ranges::fill(blade.color, Luminumbra::u8{200});
        ASSERT_EQ(buffers.upload({&blade, 1}), 1u);
        ASSERT_EQ(show(buffers.handle()), 1u);
        const auto [left, right] = covered<Half>(lit);
        EXPECT_GT(x < 0 ? left : right, 4u);
        EXPECT_EQ(x < 0 ? right : left, 0u);
    }
    const auto gone = buffers.handle();
    buffers.reset();
    EXPECT_EQ(show(gone), 0u);
    plants.reset_shader();
}

TEST_F(RhiVulkanStreams, ComputePlacesThePlantsThatTheProcessorPlaces) {
    camera.Position.y = 11; // One metre above ground that is well clear of the water.
    ASSERT_NO_FATAL_FAILURE(open_lit());
    std::array<std::vector<Half>, 2> pictures;
    for (const bool compute : {false, true}) {
        SCOPED_TRACE(compute ? "compute" : "processor");
        FoliagePass plants;
        plants.init_shader(LUMINUMBRA_SOURCE_ROOT);
        plants.init_buffers();
        if (compute)
            plants.init_compute(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_EQ(plants.gpu_scatter_active(), compute) << draws->last_refusal();
        ASSERT_TRUE(plants.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                            "data/common/foliage/scatter_set.json"));
        plants.set_enabled(true);
        plants.set_density_scale(1.6f);
        plants.set_fade_distances(100, 200);
        FoliagePass::ChunkScatter chunk;
        chunk.chunk_xz = {-1, -1};
        chunk.origin = {-32, 0, -32};
        chunk.density = 1;
        chunk.biome_id = 1;
        plants.rebuild_instances(
            {chunk},
            +[](void*, float, float) { return FoliagePass::SurfaceSample{10, 0, 1, true}; },
            nullptr,
            camera.Position,
            FoliagePass::Preparation::Complete);
        // Without the plants of the turn before, whose depth would hide the new ones.
        draw_scene();
        empty_lit();
        // Compute knows the number of plants after a readback, so ask for the draws instead.
        plants.execute(context, camera, {.cull_enabled = 1});
        EXPECT_EQ(plants.last_draw_calls(), 1u) << draws->last_refusal();
        const auto [left, right] = covered<Half>(lit);
        EXPECT_GT(left, 20u) << plants.instances().size() << " plants";
        EXPECT_LT(right, left); // Only a blade beside the middle may lean across it.
        auto& picture = pictures[compute];
        picture.resize(std::size_t{wide} * high);
        EXPECT_TRUE(Rhi::PassResources::current()->read(
            lit, 0, std::as_writable_bytes(std::span(picture))));
        plants.destroy_compute();
        plants.destroy_buffers();
        plants.reset_shader();
    }
    // The compute program shades and packs each plant again, so allow for its rounding.
    std::size_t other = 0;
    for (std::size_t i = 0; i < pictures[0].size(); ++i)
        for (std::size_t channel = 0; channel < 4; ++channel)
            other += std::abs(pictures[0][i][channel] - pictures[1][i][channel]) > 16;
    EXPECT_EQ(other, 0u);
}

TEST_F(RhiVulkanStreams, DrawsActorsInTheirPose) {
    Luminumbra::TestSupport::ScopedTempFile asset{"vulkan-pose-", ".lmesh"};
    luminumbra::test::WriteTwoBoneMesh(asset.Path());
    const auto actor = entities.create();
    entities.emplace<Components::TransformComponent>(actor).position = {-6, 0, -4};
    auto& mesh = entities.emplace<Components::SkinnedMeshComponent>(actor);
    mesh.meshPath = asset.Path().filename().string();
    mesh.materialId = 17;
    auto& palette =
        entities.emplace<luminumbra::animation::AnimationPlayerComponent>(actor).palette;
    palette.assign(32, 0);
    for (std::size_t i = 0; i < 16; i += 5)
        palette[i] = palette[i + 16] = 1;
    pass.prepare_meshes(entities, asset.Path().parent_path(), UploadPresentation::Settled);

    draw_scene();
    const auto before = solid();
    EXPECT_GT(before[0], 4u);
    EXPECT_EQ(before[1], 0u);
    palette[12] = palette[28] = 4; // Both bones carry the body to the other side.
    draw_scene();
    const auto after = solid();
    EXPECT_EQ(after[0], 0u);
    EXPECT_GT(after[1], 4u);
}

// The world's authored models go through a pass that the scene pass makes on its own.
TEST_F(RhiVulkanStreams, DrawsAuthoredModels) {
    const auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "card";
    mesh->vertices = {{{-1, -1, 0}, {0, 0, 1}, {0, 0}},
                      {{1, -1, 0}, {0, 0, 1}, {1, 0}},
                      {{1, 1, 0}, {0, 0, 1}, {1, 1}},
                      {{-1, 1, 0}, {0, 0, 1}, {0, 1}}};
    mesh->indices = {0, 1, 2, 0, 2, 3};
    const auto material = std::make_shared<StaticMaterial>();
    material->identity = "plain";
    StaticDraw card;
    card.key = {"instance", "node", 0};
    card.mesh = mesh;
    card.material = material;
    for (const std::size_t i : {0, 5, 10, 15})
        card.model[i] = 1;
    for (const std::size_t i : {0, 4, 8})
        card.normal[i] = 1;
    card.model[12] = -2;
    card.model[14] = -4;
    auto models = std::make_shared<StaticDrawSnapshot>();
    models->revision = 1;
    models->draws.push_back(card);
    RenderViewDescription eye;
    eye.width = wide;
    eye.height = high;
    eye.revision = 1;
    eye.near_plane = 1;
    eye.far_plane = 9;
    const auto lens = glm::orthoRH_ZO(-4., 4., -2., 2., 9., 1.);
    std::copy_n(glm::value_ptr(lens), 16, eye.projection.begin());
    const auto view = RenderView::Validate(eye);
    input.authored_view = &view;
    input.authored_draws = models;

    draw_scene();
    const auto [left, right] = solid();
    EXPECT_GT(left, 100u);
    EXPECT_EQ(right, 0u);
}

// The sheets arrive in pages, and later their heights follow the water.
TEST_F(RhiVulkanStreams, DrawsWaterfallsAndMovesOneSite) {
    ASSERT_NO_FATAL_FAILURE(open_lit());
    WaterfallPass falls;
    falls.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(falls.shader() && falls.shader()->IsValid());
    constexpr auto per_site = Rhi::WaterfallGeometry::kFloatsPerSite;
    constexpr auto page = Rhi::WaterfallGeometry::kSitesPerPage;
    constexpr auto last = page; // The only site of the second page.
    const auto site = [](float left) {
        std::array<float, per_site> floats{};
        for (std::size_t corner = 0; corner < 12; ++corner) {
            constexpr std::array<std::array<float, 2>, 6> quad{
                {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}}};
            const auto [x, y] = quad[corner % 6];
            const std::array values{left + 2 * x, 2 * y - 1, 0.f, 0.f, corner < 6 ? 0.f : 1.f, 0.f};
            std::ranges::copy(values, floats.begin() + static_cast<std::ptrdiff_t>(corner * 6));
        }
        return floats;
    };
    std::vector<float> corners;
    for (std::size_t i = 0; i <= last; ++i)
        std::ranges::copy(site(i == last ? -3.f : 100.f), std::back_inserter(corners));

    Rhi::WaterfallGeometry geometry;
    geometry.begin(last + 1);
    geometry.append(std::span(corners).first(page * per_site));
    EXPECT_FALSE(geometry.handle()) << "half of the sites are not a waterfall yet";
    geometry.append(std::span(corners).subspan(page * per_site));
    ASSERT_TRUE(geometry.handle());

    Rhi::WaterfallBindings bindings;
    std::vector<unsigned char> submitted(last + 1);
    const std::array sheets{Rhi::WaterfallSheet{last,
                                                {.live_factor = 1,
                                                 .crest_y = 1,
                                                 .foot_y = -1,
                                                 .frame = {0, 0, 0, 1},
                                                 .extent = {4, 1, 4}}}};
    const auto write = [](Rhi::ProgramHandle program) {
        Rhi::set_uniform(program, "model", glm::mat4(1));
        Rhi::set_uniform(program, "view", glm::mat4(1));
        Rhi::set_uniform(program, "projection", glm::orthoRH_ZO(-4.f, 4.f, -2.f, 2.f, 1.f, -1.f));
        Rhi::set_uniform(program, "normalMatrix", glm::mat3(1));
        Rhi::set_uniform(program, "u_camera_pos", glm::vec3(0, 0, 4));
        Rhi::set_uniform(program, "u_sun_color", glm::vec3(1));
        Rhi::set_uniform(program, "u_scene_light", glm::vec3(1));
    };
    const auto show = [&] {
        empty_lit();
        EXPECT_TRUE(Rhi::current_device().graphics().draw_waterfalls(
            {.resources = *registry,
             .target = target,
             .window = false,
             .extent = {wide, high},
             .program = falls.shader()->handle(),
             .bindings = bindings,
             .geometry = geometry.handle(),
             .sheets = sheets,
             .submitted = submitted,
             .write = Rhi::ParameterWriter(write),
             .diagnostic_source = falls.shader().get()}))
            << draws->last_refusal();
        return covered<Half>(lit);
    };
    const auto before = show();
    EXPECT_GT(before[0], 4u);
    EXPECT_EQ(before[1], 0u);
    const auto moved = site(1);
    geometry.update(last, moved);
    const auto after = show();
    EXPECT_EQ(after[0], 0u);
    EXPECT_GT(after[1], 4u);
    EXPECT_THROW(geometry.update(last + 1, moved), std::out_of_range);
    geometry.reset();
    EXPECT_FALSE(geometry.handle());
    falls.reset_shader();
}

TEST_F(RhiVulkanStreams, KeepsTheImagesThatWaterFallsBackOn) {
    auto textures = Rhi::create_water_textures(*registry, 8);
    auto& device_images = *Rhi::PassResources::current();
    const auto texel = [&](Rhi::TextureHandle from) {
        Texel value{1, 1, 1, 1};
        EXPECT_TRUE(device_images.read(from, 0, std::as_writable_bytes(std::span(value))));
        return value;
    };
    EXPECT_EQ(texel(textures.normal), (Texel{128, 128, 255, 255}));
    EXPECT_EQ(texel(textures.flow), (Texel{128, 128, 0, 0}));
    EXPECT_EQ(texel(textures.black), (Texel{0, 0, 0, 255}));
    EXPECT_EQ(texel(textures.underwater), (Texel{5, 28, 48, 255}));
    ASSERT_TRUE(textures.pattern && textures.generator && textures.motion_target);
    std::vector<Texel> pattern(64, Texel{1, 1, 1, 1});
    EXPECT_TRUE(
        device_images.read(textures.pattern, 0, std::as_writable_bytes(std::span(pattern))));
    EXPECT_EQ(pattern, std::vector<Texel>(64));
    const auto gone = textures.normal;
    Rhi::destroy_water_textures(*registry, textures);
    EXPECT_FALSE(textures.normal);
    EXPECT_FALSE(Rhi::PassResources::owner(gone));
}

TEST_F(RhiVulkanStreams, StampsDecalsFromItsOwnAtlas) {
    context.set_gbuffer_depth_contract(
        false, glm::perspective(glm::radians(90.f), 2.f, .1f, 100.f), glm::vec2(0));
    GBuffer scene;
    scene.owner = &*registry;
    auto& device_images = *Rhi::PassResources::current();
    std::vector<glm::vec4> positions;
    for (unsigned y = 0; y < high; ++y)
        for (unsigned x = 0; x < wide; ++x)
            positions.emplace_back(
                (float(x) + .5f) / wide * 20 - 10, (float(y) + .5f) / high * 10 - 5, -5, 1);
    using Rhi::StorageFormat;
    scene.images[0] = image<glm::vec4>("decal.position", StorageFormat::RGBA32F, {{}}, wide, high);
    ASSERT_TRUE(device_images.write(scene.images[0], 0, 0, std::as_bytes(std::span(positions))));
    const Texel ground{200, 200, 200, 100};
    scene.images[1] =
        image<Texel>("decal.normal", StorageFormat::RGBA8Unorm, {{128, 128, 0, 1}}, wide, high);
    scene.images[2] = image<Texel>("decal.albedo", StorageFormat::RGBA8Unorm, {ground}, wide, high);
    scene.images[5] = image<float>("decal.depth", StorageFormat::R32F, {.5f}, wide, high);
    const std::array colors{scene.images[1], scene.images[2]};
    scene.target = target = device_images.create_target({colors, {}, {}});
    ASSERT_TRUE(target);

    const auto manifest = Luminumbra::Materials::DecalManifest::Parse(
        R"({"schema": "luminumbra.decal_stamps.v1", "summary": "one", "classes": ["earth"],
            "atlas": {"cell_px": 32, "columns": 1}, "stamps": [{"id": "disc",
            "kind": "splatter", "layer": "damage", "size_m": [1.0, 1.0], "depth_m": 0.5,
            "tint": [0.2, 0.1, 0.05], "opacity": 0.8, "angle_fade_deg": [10.0, 75.0],
            "edge_fade": 0.1, "receivers": ["earth"], "normal_strength": 1.0,
            "roughness_delta": 0.0}], "rules": []})");
    DecalBoxPass decals;
    decals.init_shader(LUMINUMBRA_SOURCE_ROOT);
    decals.init_buffers();
    decals.configure(manifest);
    DecalWorldInstance stamp;
    stamp.id = 1;
    stamp.box_to_world = glm::scale(glm::translate(glm::mat4(1), {-5, 0, -5}), {6, 6, 8});
    decals.set_instances({stamp});
    decals.execute(context, scene, glm::mat4(1));
    EXPECT_EQ(decals.stats().drawn, 1u) << draws->last_refusal();
    std::vector<Texel> albedo(std::size_t{wide} * high);
    ASSERT_TRUE(device_images.read(scene.images[2], 0, std::as_writable_bytes(std::span(albedo))));
    Sides changed{};
    for (std::size_t i = 0; i < albedo.size(); ++i)
        changed[i % wide >= wide / 2] += albedo[i] != ground;
    EXPECT_GT(changed[0], 20u);
    EXPECT_EQ(changed[1], 0u);
    decals.destroy_buffers();
    decals.execute(context, scene, glm::mat4(1));
    EXPECT_EQ(decals.stats().drawn, 0u) << "its images are gone";
    decals.reset_shader();
}

TEST_F(RhiVulkanStreams, DrawsGlassAgainAfterItsImagesWereMadeAnew) {
    using Rhi::StorageFormat;
    auto& device_images = *Rhi::PassResources::current();
    Rhi::SceneStorage quads(*registry);
    ASSERT_TRUE(quads.init_screen_quad());
    const auto depth =
        Rhi::create_depth(*registry, "lighting_depth", {wide, high}, "lighting.depth");
    ASSERT_TRUE(depth);
    lit = image<Half>("lit", StorageFormat::RGBA16F, {{}}, wide, high);
    target = device_images.create_target({{&lit, 1}, {}, depth});
    ASSERT_TRUE(target);
    // An empty scene, as the lighting pass gets it.
    draw_scene();
    ASSERT_TRUE(Rhi::current_device().graphics().copy_depth(
        {*registry, pass.gbuffer().target, target, {wide, high}, {wide, high}}, false));
    const auto opaque = image<Half>("opaque", StorageFormat::RGBA16F, {{}}, wide, high);
    context.fullscreen = {{target, lit, opaque, depth}, {}, quads.screen()};
    context.prev_view_proj = context.view = context.projection = glm::mat4(1);

    GlassOitPass glass;
    ASSERT_TRUE(glass.prewarm(context, LUMINUMBRA_SOURCE_ROOT));
    for (const float x : {-.5f, .5f}) {
        SCOPED_TRACE(x);
        GlassPaneItem pane;
        pane.model = glm::scale(glm::translate(glm::mat4(1), {x, -.5f, .5f}), glm::vec3(.5f, 1, 1));
        const std::vector panes{pane};
        const GlassOitPassInput drawn{&panes, quads.glass(), LUMINUMBRA_SOURCE_ROOT, {}};
        ASSERT_TRUE(device_images.clear(lit, 0));
        glass.execute_accum(context, drawn);
        glass.execute_resolve(context, drawn);
        const auto [left, right] = covered<Half>(lit);
        EXPECT_GT(x < 0 ? left : right, 20u) << draws->last_refusal();
        EXPECT_EQ(x < 0 ? right : left, 0u);
        // As after a new window size.
        glass.destroy_targets();
        EXPECT_FALSE(glass.has_targets());
    }
    glass.destroy();
    quads.destroy();
}
} // namespace
