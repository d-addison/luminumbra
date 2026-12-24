// The meshes, plants and ground decals of a scene, made and drawn without any OpenGL.
#include "luminumbra_client/rendering/ScentFieldRenderMirror.h"
#include "luminumbra_client/rendering/TraceFieldRenderMirror.h"
#include "luminumbra_client/rendering/passes/GroundDecalPass.h"
#include "luminumbra_client/rendering/passes/PlantProcgenPass.h"
#include "rendering/rhi/SceneDraw.h"
#include "vulkan_scene_fixture.h"

#include <fstream>

namespace {
using namespace VulkanTest;
using Luminumbra::Rendering::Vertex;

class RhiVulkanSceneMesh : public VulkanScene {
protected:
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanScene::SetUp());
        color = image<Texel>("color", Rhi::StorageFormat::RGBA8Unorm, {{}}, wide, high);
        target = Rhi::PassResources::current()->create_target({{&color, 1}, {}, {}});
        ASSERT_TRUE(target);
    }
    void TearDown() override {
        program.reset();
        if (auto* resources = Rhi::PassResources::current(); resources && target)
            resources->release(target);
        VulkanScene::TearDown();
    }

    // A vertex shader that shows its attributes as a color.
    void show(const std::string& inputs, const std::string& position, const std::string& shown) {
        const auto file = [](const char* name, const std::string& text) {
            const auto path = testing::TempDir() + name;
            std::ofstream(path) << text;
            return path;
        };
        program = std::make_unique<Shader>(
            file("scene_mesh.vert",
                 "#version 450 core\n" + inputs +
                     "out vec4 v_color;\nvoid main() {\n    v_color = " + shown +
                     ";\n    gl_Position = vec4(" + position + ", 0, 1);\n}\n")
                .c_str(),
            file("scene_mesh.frag",
                 "#version 450 core\nin vec4 v_color;\nlayout(location = 0) out vec4 color;\n"
                 "void main() { color = v_color; }\n")
                .c_str());
        ASSERT_TRUE(program->IsValid()) << program->Diagnostic();
        ASSERT_TRUE(program->ValidateLayout({"scene_mesh", {}, {}, {}}));
    }
    using Range = decltype(Rhi::SceneDraw::range);
    bool draw(Rhi::GeometryHandle mesh, Range range) {
        EXPECT_TRUE(Rhi::PassResources::current()->clear(color, 0));
        Rhi::SceneDraw command{HistoryClass::Rigid,
                               resources(),
                               program->handle(),
                               mesh,
                               {target, {wide, high}},
                               range};
        command.raster.cull = Rhi::Cull::None;
        command.raster.depth = Rhi::DepthTest::Disabled;
        command.raster.depth_write = false;
        return Rhi::current_device().graphics().draw_scene(command);
    }
    std::vector<Texel> texels(Rhi::TextureHandle from) {
        std::vector<Texel> result(std::size_t{wide} * high);
        EXPECT_TRUE(Rhi::PassResources::current()->read(
            from, 0, std::as_writable_bytes(std::span(result))));
        return result;
    }
    // One color in the left half, one in the right.
    void expect_halves(Texel left, Texel right) {
        const auto pixels = texels(color);
        for (std::size_t i = 0; i < pixels.size(); ++i)
            ASSERT_EQ(pixels[i], i % wide < wide / 2 ? left : right) << "pixel " << i;
    }

    static constexpr std::array<std::uint32_t, 6> quad{0, 1, 2, 0, 2, 3};
    static constexpr std::array<glm::vec2, 4> corners{{{-1, -1}, {0, -1}, {0, 1}, {-1, 1}}};
    Rhi::TextureHandle color;
    Rhi::TargetHandle target;
    std::unique_ptr<Shader> program;
};

TEST_F(RhiVulkanSceneMesh, DrawsWhatItsVerticesSay) {
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
    for (const float side : {0.f, 1.f}) {
        for (const auto index : quad)
            indices.push_back(static_cast<std::uint32_t>(vertices.size()) + index);
        for (const auto corner : corners)
            vertices.push_back(
                {{corner.x + side, corner.y, 0}, {0, 0, 1}, {.2f, .4f + side * .2f}});
    }
    const std::vector<std::array<std::uint8_t, 4>> wind(vertices.size(), {153, 0, 0, 204});
    const std::string inputs = "layout(location = 0) in vec3 position;\n"
                               "layout(location = 2) in vec2 uv;\n"
                               "layout(location = 8) in vec4 wind;\n";
    ASSERT_NO_FATAL_FAILURE(show(inputs, "position.xy", "vec4(uv, wind.xw)"));
    auto mesh = Rhi::SceneGeometry::upload(vertices, indices, wind);
    ASSERT_TRUE(mesh.handle());
    ASSERT_TRUE(draw(mesh.handle(), Rhi::IndexedRange{12}));
    expect_halves({51, 102, 153, 204}, {51, 153, 153, 204});

    // Commands choose among the triangles.
    const std::array ranges{Rhi::IndexedRange{6}, Rhi::IndexedRange{6, 1, 6}};
    auto commands = Rhi::SceneCommands::upload(mesh.handle(), std::span(ranges));
    ASSERT_TRUE(commands.handle());
    const auto part = [&](std::size_t first, unsigned count) {
        return Rhi::IndirectRange{commands.handle(),
                                  Rhi::SceneIndexing::Indexed,
                                  first * sizeof(Rhi::IndexedRange),
                                  count};
    };
    ASSERT_TRUE(draw(mesh.handle(), part(1, 1)));
    expect_halves({}, {51, 153, 153, 204});
    ASSERT_TRUE(draw(mesh.handle(), part(0, 2)));
    expect_halves({51, 102, 153, 204}, {51, 153, 153, 204});
    const std::array outside{Rhi::IndexedRange{6, 1, 7}};
    EXPECT_FALSE(Rhi::SceneCommands::upload(mesh.handle(), std::span(outside)).handle());

    // The same corners without indices.
    std::vector<Vertex> loose;
    for (const auto index : indices)
        loose.push_back(vertices[index]);
    ASSERT_NO_FATAL_FAILURE(show(inputs, "position.xy", "vec4(uv, 0, 1)"));
    const auto plain = Rhi::SceneGeometry::upload(loose);
    ASSERT_TRUE(plain.handle());
    ASSERT_TRUE(draw(plain.handle(), Rhi::ArrayRange{6, 1, 6}));
    expect_halves({}, {51, 153, 0, 255});

    // Neither outlives its owner.
    const auto range = part(0, 1);
    commands = {};
    EXPECT_FALSE(draw(mesh.handle(), range));
    const auto handle = mesh.handle();
    mesh = {};
    EXPECT_FALSE(draw(handle, Rhi::IndexedRange{12}));
}

TEST_F(RhiVulkanSceneMesh, DrawsBodiesWithEveryMorphTarget) {
    std::vector<SkinnedVertex> vertices;
    for (const auto corner : corners)
        vertices.push_back({{corner, 0}, {0, 0, 1}, {}, {0, 51, 0, 0}, {153, 102, 0, 0}});
    // Two targets: the second moves the body to the right half.
    std::vector<luminumbra::animation::MorphDelta> morph(8);
    for (std::size_t i = 0; i < 4; ++i) {
        morph[i].normal = {0, 0, .8f};
        morph[4 + i].position = {1, 0, 0};
    }
    ASSERT_NO_FATAL_FAILURE(show("layout(location = 0) in vec3 position;\n"
                                 "layout(location = 3) in uvec4 joints;\n"
                                 "layout(location = 4) in vec4 weights;\n"
                                 "layout(location = 6) in vec3 moved;\n"
                                 "layout(location = 9) in vec3 turned;\n",
                                 "position.xy + moved.xy",
                                 "vec4(float(joints.y) / 255.0, weights.xy, turned.z)"));
    const auto body = Rhi::SceneGeometry::upload(vertices, 52, quad, morph);
    ASSERT_TRUE(body.handle());
    ASSERT_TRUE(draw(body.handle(), Rhi::IndexedRange{6}));
    expect_halves({}, {51, 153, 102, 204});
    EXPECT_FALSE(
        Rhi::SceneGeometry::upload(vertices, 52, quad, std::span(morph).first(7)).handle());
}

TEST_F(RhiVulkanSceneMesh, DrawsTrianglesThatTheProgramMakes) {
    ASSERT_NO_FATAL_FAILURE(show("",
                                 "vec2(gl_VertexID & 1, gl_VertexID >> 1) * vec2(1, 2) - vec2(1)",
                                 "vec4(.2, .4, .6, .8)"));
    const auto mesh = Rhi::SceneGeometry::generated(3);
    ASSERT_TRUE(mesh.handle());
    ASSERT_TRUE(draw(mesh.handle(), Rhi::ArrayRange{3}));
    const auto pixels = texels(color);
    EXPECT_EQ(pixels.front(), (Texel{51, 102, 153, 204}));
    EXPECT_EQ(pixels.back(), Texel{});
    EXPECT_FALSE(draw(mesh.handle(), Rhi::ArrayRange{4}));
}

// Props with their own image, which nothing but the mesh keeps.
TEST_F(RhiVulkanSceneMesh, DrawsPropsWithTheirOwnImages) {
    ASSERT_NO_FATAL_FAILURE(open_scene());
    const auto prop = [&](const char* key, float x, std::vector<std::uint8_t> rgba) {
        MeshPayload payload;
        for (const auto corner : corners)
            payload.vertices.push_back({{corner.x * 2 + 1, corner.y, 0}, {0, 0, 1}, {.5f, .5f}});
        payload.indices.assign(quad.begin(), quad.end());
        payload.boundingSphere = {0, 0, 0, 2};
        auto base = std::make_shared<StaticTexture>();
        base->identity = key;
        base->mips = {{1, 1, std::move(rgba)}};
        base->encoding = StaticEncoding::Srgb;
        payload.maps.base.texture = payload.maps.emission.texture = std::move(base);
        auto mesh = MeshLoader::Adopt(payload);
        ASSERT_TRUE(mesh);
        pass.register_cached_mesh(key, std::move(mesh));
        const auto entity = entities.create();
        entities.emplace<Components::TransformComponent>(entity).position = {x, 0, -4};
        auto& component = entities.emplace<Components::StaticMeshComponent>(entity);
        component.meshPath = key;
        component.materialId = 17;
    };
    ASSERT_NO_FATAL_FAILURE(prop("procgen://red", -3, {255, 0, 0, 255}));
    ASSERT_NO_FATAL_FAILURE(prop("procgen://green", 3, {0, 255, 0, 255}));
    draw_scene();
    const auto albedo = texels(pass.gbuffer().albedo());
    unsigned red = 0, green = 0;
    for (std::size_t i = 0; i < albedo.size(); ++i) {
        const bool left = i % wide < wide / 2;
        red += left && albedo[i][0] > 100 && albedo[i][1] < 30;
        green += !left && albedo[i][1] > 100 && albedo[i][0] < 30;
    }
    EXPECT_GT(red, 50u);
    EXPECT_GT(green, 50u);
    close_scene();
}

// A flat piece of ground made of plants, seen from above, with marks on it.
TEST_F(RhiVulkanSceneMesh, DrawsPlantsAndTheMarksOnThem) {
    ASSERT_NO_FATAL_FAILURE(open_scene());
    camera = Camera({.5f, 4, .5f}, {0, 1, 0}, -90, -89);
    camera.Zoom = 90;
    camera.SelectFarWorldPlane(FarWorldMode::Legacy);
    const auto projection = camera.GetProjectionMatrix(float(wide), float(high));
    context.set_gbuffer_depth_contract(false, projection, context.taau_jitter_ndc);

    PlantProcgenPass plants;
    plants.set_enabled(true);
    plants.init_shader(LUMINUMBRA_SOURCE_ROOT);
    plants.init_buffers();
    std::vector<PlantProcgenPass::Vertex> vertices;
    std::vector<Vec3> offsets;
    for (const auto corner :
         {glm::vec2(-1, 1), glm::vec2(1, 1), glm::vec2(1, -1), glm::vec2(-1, -1)}) {
        offsets.push_back(glm::vec3(corner.x, 0, corner.y) * 2.f);
        vertices.push_back({offsets.back(), {0, 1, 0}, {-1, 0}, {.5f, .5f, .5f}});
    }
    plants.set_plants(vertices, {quad.begin(), quad.end()}, 1, offsets);
    const auto covered = [&] {
        draw_scene();
        plants.execute(context, camera);
        std::size_t count = 0;
        for (const auto& pixel : texels(pass.gbuffer().albedo()))
            count += pixel[0] > 0 || pixel[1] > 0 || pixel[2] > 0;
        return count;
    };
    const auto small = covered();
    EXPECT_GT(small, 50u);
    const std::array changes{Rhi::PlantScale{0, 4, {}, 2}};
    ASSERT_TRUE(plants.scale_plants(changes, 2));
    const auto large = covered();
    EXPECT_GT(large, small * 3 / 2);

    // Marks change the colors, and only of the ground.
    GroundDecalPass decals;
    decals.init_shader(LUMINUMBRA_SOURCE_ROOT);
    decals.init_buffers();
    const auto marked = [&](bool traces) {
        const auto before = texels(pass.gbuffer().albedo());
        decals.execute(context, traces);
        const auto after = texels(pass.gbuffer().albedo());
        std::size_t count = 0;
        for (std::size_t i = 0; i < after.size(); ++i) {
            count += after[i] != before[i];
            // The alpha holds the roughness of the ground.
            if (traces) {
                EXPECT_EQ(after[i][3], before[i][3]) << "pixel " << i;
            }
            if (before[i][0] == 0 && before[i][1] == 0 && before[i][2] == 0) {
                EXPECT_EQ(after[i], before[i]) << "pixel " << i << " has no ground";
            }
        }
        return count;
    };
    ScentFieldRenderMirror scent;
    scent.resize(4);
    scent.origin_x = scent.origin_z = -2;
    scent.valid = scent.any_scent = true;
    // Only the half with x below zero.
    for (std::size_t i = 0; i < scent.rg.size(); ++i)
        scent.rg[i] = i / 2 % 4 < 2 ? 1.f : 0.f;
    decals.update_scent(scent);
    const auto smelly = marked(false);
    EXPECT_GT(smelly, 10u);
    EXPECT_LT(smelly, large);

    ASSERT_EQ(covered(), large);
    TraceFieldRenderMirror traces;
    traces.burn({.5f, 0, .5f}, 0);
    traces.publish(0);
    EXPECT_TRUE(decals.update_traces(traces).texture);
    const auto one = marked(true);
    EXPECT_GT(one, 0u);
    // The second publication names only the new cell. The first stays.
    traces.burn({1.5f, 0, .5f}, 0);
    traces.publish(0);
    ASSERT_EQ(traces.updates().size(), 1u);
    EXPECT_TRUE(decals.update_traces(traces).texture);
    ASSERT_EQ(covered(), large);
    EXPECT_GT(marked(true), one);

    decals.destroy_buffers();
    decals.reset_shader();
    plants.destroy_buffers();
    plants.reset_shader();
    close_scene();
}
} // namespace
