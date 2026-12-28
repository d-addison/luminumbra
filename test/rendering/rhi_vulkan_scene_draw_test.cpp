#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/app/PlantGrowthMotion.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/GBufferTargets.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_client/rendering/ScentFieldRenderMirror.h"
#include "luminumbra_client/rendering/passes/GroundDecalPass.h"
#include "luminumbra_client/rendering/passes/PlantProcgenPass.h"
#include "luminumbra_client/rendering/rhi/Program.h"
#include "pass_resource_probe.h"

#include <fstream>
#include <limits>
#include <memory>

namespace VulkanTest {
namespace {

// The passes that describe a whole draw, over a scene that is already there.
class RhiVulkanSceneDraw : public VulkanLockstep {
protected:
    static constexpr unsigned wide = 48, high = 32;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        image_tolerance = 4e-3f;
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        CreateGBufferTargets(scene, registry, wide, high);
        ASSERT_TRUE(scene.target);
        camera.Zoom = 90;
        camera.Front = {0, 0, -1};
        camera.Position = {0, 0, 0};
        context.camera = &camera;
        context.registry = &registry;
        context.gbuffer_fbo = scene.target;
        context.gbuffer_position = scene.position();
        context.fullscreen.sampled_depth = scene.depth();
        context.screen_width = context.internal_width = wide;
        context.screen_height = context.internal_height = high;
        // The ground falls away from the camera, with another height in each row.
        const std::array<float, 4> half{.2f, .4f, .6f, .5f};
        std::vector<float> ground;
        for (unsigned y = 0; y < high; ++y)
            for (unsigned x = 0; x < wide; ++x)
                ground.insert(ground.end(),
                              {float(x) / 6 - 4, float(y) / 16 - 2, -float(y) / 4 - .5f});
        glTextureSubImage2D(RenderProbe::Name(scene, scene.position()),
                            0,
                            0,
                            0,
                            wide,
                            high,
                            GL_RGB,
                            GL_FLOAT,
                            ground.data());
        for (const auto image : {scene.normal(), scene.albedo(), scene.material(), scene.motion()})
            glClearTexImage(RenderProbe::Name(scene, image), 0, GL_RGBA, GL_FLOAT, half.data());
        const float depth = .025f;
        glClearTexImage(RenderProbe::DepthImage(scene), 0, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
    }
    void TearDown() override {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        DestroyGBufferTargets(scene, registry);
        VulkanLockstep::TearDown();
    }

    // The state the scene pass leaves for the draws that continue it.
    void continue_scene(bool decal) {
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(scene));
        glViewport(0, 0, wide, high);
        glDisable(GL_CULL_FACE);
        if (decal) {
            const GLenum albedo = GL_COLOR_ATTACHMENT2;
            glDrawBuffers(1, &albedo);
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            glEnable(GL_BLEND);
            return;
        }
        constexpr std::array<GLenum, 4> buffers{
            GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2, GL_COLOR_ATTACHMENT3};
        glDrawBuffers(4, buffers.data());
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_GREATER);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    GBuffer scene;
    Camera camera;
    RenderContext context;
};

struct Branches {
    std::vector<PlantProcgenPass::Vertex> vertices;
    std::vector<std::uint32_t> indices;

    void add(glm::vec3 at, glm::vec3 color, bool reverse) {
        const auto first = static_cast<std::uint32_t>(vertices.size());
        for (const auto corner : {glm::vec2(-.7f, -.9f),
                                  glm::vec2(.7f, -.8f),
                                  glm::vec2(.5f, 1.1f),
                                  glm::vec2(-.6f, .8f)})
            vertices.push_back(
                {at + glm::vec3(corner, 0), {0, 0, 1}, {corner.y > 0 ? 1.f : -1.f, 0}, color});
        constexpr std::array<std::uint32_t, 6> quad{0, 1, 2, 0, 2, 3};
        for (std::size_t i = 0; i < quad.size(); ++i)
            indices.push_back(first + quad[reverse ? quad.size() - 1 - i : i]);
    }
};

TEST_F(RhiVulkanSceneDraw, MatchesPlantsThatGrowShrinkAndSway) {
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.plant_scale", "plant_scale.comp"));
    PlantProcgenPass pass;
    pass.set_enabled(true);
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    Branches all;
    // Not at -1.5: an edge would pass through a pixel's centre, and the image that Vulkan draws
    // upside down gives such a pixel to the other side.
    all.add({-1.47f, .02f, -2}, {1, .25f, 0}, false);
    all.add({0, .5f, -9}, {0, 0, 1}, false); // Behind the ground.
    all.add({1.8f, -.3f, -3}, {0, 1, .25f}, true);
    std::vector<Luminumbra::Vec3> offsets;
    for (std::size_t i = 0; i < 4; ++i)
        offsets.push_back(all.vertices[8 + i].pos - glm::vec3(1.8f, -.3f, -3));
    const auto frame = [&] {
        continue_scene(false);
        lockstep([&] { pass.execute(context, camera); });
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    };
    const auto before = gl_values(registry.texture("gbuffer_albedo"));
    pass.set_plants(all.vertices, all.indices, 1, offsets);
    frame();
    EXPECT_NE(gl_values(registry.texture("gbuffer_albedo")), before);
    context.time_seconds = 1.5f;
    const std::array changes{Rhi::PlantScale{0, 4, {1.8f, -.3f, -3}, 1.4f}};
    lockstep([&] { EXPECT_TRUE(pass.scale_plants(changes, 2)); });
    frame();
    // A smaller mesh reuses the larger buffers.
    Branches one;
    one.add({.2f, .2f, -1.5f}, {.5f, .5f, 1}, true);
    pass.set_plants(one.vertices, one.indices, 3);
    frame();
    EXPECT_EQ(scene_draws(), 3u);
    pass.destroy_buffers();
}

// The kernel that plays a stage change. Vulkan must write what OpenGL writes, and both
// must write what the CPU reference says. A kernel that cannot be built or dispatched
// on one backend leaves every plant snapping to its new model, with no other sign.
class RhiVulkanPlantGrowth : public VulkanLockstep {};

TEST_F(RhiVulkanPlantGrowth, MatchesTheReferenceAtEveryProgressAndEndsWhereTheScaleKernelPuts) {
    namespace M = Luminumbra::Client::App::GrowthMotion;
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.plant_scale", "plant_scale.comp"));
    ASSERT_NO_FATAL_FAILURE(compute_source("shader.plant_grow", "plant_grow.comp"));
    buffer_tolerance = 1e-5f;
    PlantProcgenPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    ASSERT_TRUE(pass.has_growth_kernel());

    // Three plants of one quad each. The middle one is not changing.
    const std::array<glm::vec3, 3> roots{{{-1.47f, .02f, -2}, {0, .5f, -9}, {1.8f, -.3f, -3}}};
    Branches all;
    for (const auto& root : roots)
        all.add(root, {.5f, .5f, .5f}, false);
    std::vector<Luminumbra::Vec3> offsets;
    for (std::size_t i = 0; i < all.vertices.size(); ++i)
        offsets.push_back(all.vertices[i].pos - roots[i / 4]);
    pass.set_plants(all.vertices, all.indices, 1, offsets);

    // The first plant has start places (rounded to halves, as the client packs them). The
    // third has none and grows out of its root.
    const auto order = std::to_array<float>({0.f, .3f, .7f, 1.f, .1f, .5f, .9f, 1.f});
    const std::array<glm::vec3, 4> starts{
        {{.3f, -.2f, .9f}, {-.6f, .4f, .1f}, {1.1f, .7f, -.3f}, {0.f, -1.3f, .5f}}};
    std::vector<std::uint32_t> words;
    for (const auto& start : starts) {
        const auto packed = M::PackStart(start);
        words.insert(words.end(), {packed.xy, packed.zw});
    }
    ASSERT_TRUE(pass.set_growth_streams(order, words));

    constexpr float scale = 1.4f;
    const auto records = [&](float progress) {
        return std::array<Rhi::PlantGrow, 2>{
            {{0, 4, roots[0], 1.f, progress, 0, 0},
             {8, 4, roots[2], scale, progress, 4, Rhi::PlantGrow::kNoStart}}};
    };
    const auto expected = [&](std::size_t vertex, float progress) {
        const bool second = vertex >= 8;
        const auto point = vertex - (second ? 8 : 0);
        const auto start = second ? M::CollapsedStart(offsets[vertex])
                                  : M::UnpackStart(M::PackStart(starts[point]));
        return M::Pose(offsets[vertex],
                       start,
                       order[(second ? 4 : 0) + point],
                       progress,
                       roots[second ? 2 : 0],
                       second ? scale : 1.f);
    };

    std::vector<PlantProcgenPass::Vertex> done;
    for (const float progress : {0.f, .5f, 1.f}) {
        const auto plants = records(progress);
        lockstep([&] { EXPECT_TRUE(pass.grow_plants(plants)); });
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
        done = pass.read_vertex_store();
        ASSERT_GE(done.size(), all.vertices.size());
        for (std::size_t v = 0; v < all.vertices.size(); ++v) {
            const glm::vec3 want =
                v >= 4 && v < 8 ? glm::vec3(all.vertices[v].pos) : expected(v, progress);
            EXPECT_LT(glm::distance(glm::vec3(done[v].pos), want), 1e-5f)
                << "vertex " << v << " at progress " << progress;
        }
    }

    // The end of a change is the pose the scale kernel gives, so the next rebuild does not jump.
    const std::array changes{Rhi::PlantScale{0, 4, roots[0], 1.f},
                             Rhi::PlantScale{8, 4, roots[2], scale}};
    lockstep([&] { EXPECT_TRUE(pass.scale_plants(changes, 2)); });
    const auto scaled = pass.read_vertex_store();
    ASSERT_GE(scaled.size(), done.size());
    for (std::size_t v = 0; v < all.vertices.size(); ++v)
        EXPECT_LT(glm::distance(glm::vec3(scaled[v].pos), glm::vec3(done[v].pos)), 4e-6f) << v;
    pass.destroy_buffers();
}

TEST_F(RhiVulkanSceneDraw, MatchesScentOnTheGround) {
    GroundDecalPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    ScentFieldRenderMirror mirror;
    constexpr int cells = 6;
    mirror.resize(cells);
    mirror.cell_size = 1.5f;
    mirror.origin_x = -4;
    mirror.origin_z = -8.5f;
    mirror.valid = mirror.any_scent = true;
    for (std::size_t i = 0; i < mirror.rg.size(); ++i)
        mirror.rg[i] = float(i * 7 % 11) / 11;
    pass.update_scent(mirror);
    const auto before = gl_values(registry.texture("gbuffer_albedo"));
    continue_scene(true);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    lockstep([&] { pass.execute(context); });
    EXPECT_NE(gl_values(registry.texture("gbuffer_albedo")), before);
    EXPECT_EQ(scene_draws(), 1u);
    EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    pass.destroy_buffers();
}

// Draws written out by hand, for the states that no pass uses yet.
class RhiVulkanDrawRange : public VulkanLockstep {
protected:
    static constexpr unsigned wide = 32, high = 24;
    static constexpr std::array<Rhi::SceneColor, 2> two{Rhi::SceneColor::Float,
                                                        Rhi::SceneColor::Float};

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        image_tolerance = 4e-3f;
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        const std::string vertex = R"(#version 450 core
layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in vec2 uv;
uniform vec2 u_move;
out vec3 v_color;
void main() {
    v_color = vec3(uv, normal.z);
    gl_Position = vec4(position.xy + u_move, position.z, 1);
})";
        const std::string fragment = R"(#version 450 core
in vec3 v_color;
layout(location = 0) out vec4 color;
layout(location = 1) out vec4 other;
void main() {
    color = vec4(v_color, .5);
    other = vec4(v_color.zyx * .5, .25);
})";
        const auto file = [](const char* name, const std::string& text) {
            const auto path = testing::TempDir() + name;
            std::ofstream(path) << text;
            return path;
        };
        program = std::make_unique<Shader>(file("draw_range.vert", vertex).c_str(),
                                           file("draw_range.frag", fragment).c_str());
        ASSERT_TRUE(program->IsValid()) << program->Diagnostic();
        ASSERT_TRUE(program->ValidateLayout({"draw_range", {}, {}, {}})); // Samples nothing.
        // Two triangles as a strip, then two more a little nearer.
        std::vector<Vertex> corners;
        for (const float z : {.4f, .7f})
            for (const auto at : {glm::vec2(-.8f, -.7f),
                                  glm::vec2(.3f, -.6f),
                                  glm::vec2(-.7f, .5f),
                                  glm::vec2(.4f, .8f)})
                corners.push_back(
                    {{at.x + z / 2, at.y - z / 4, z}, {0, 0, z}, {at.x / 2 + .5f, at.y / 2 + .5f}});
        constexpr auto indices = std::to_array<std::uint32_t>({0, 1, 2, 2, 1, 3, 0, 2, 1, 1, 2, 3});
        mesh = Rhi::SceneGeometry::upload(corners, indices);
        ASSERT_TRUE(mesh.handle());

        glCreateFramebuffers(1, &frame);
        const std::array<GLenum, 3> formats{GL_RGBA8, GL_RGBA16F, GL_DEPTH_COMPONENT32F};
        for (std::size_t i = 0; i < formats.size(); ++i) {
            glCreateTextures(GL_TEXTURE_2D, 1, &images[i]);
            names.push_back(images[i]);
            glTextureStorage2D(images[i], 1, formats[i], wide, high);
            glTextureParameteri(images[i], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTextureParameteri(images[i], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glNamedFramebufferTexture(frame,
                                      i == 2 ? GL_DEPTH_ATTACHMENT
                                             : GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(i),
                                      images[i],
                                      0);
        }
        target = Resources::import_target(registry, "range", frame);
    }
    void TearDown() override {
        glUseProgram(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &frame);
        mesh = {};
        program.reset();
        VulkanLockstep::TearDown();
    }

    void reset() {
        const std::array<float, 4> color{.1f, .3f, .2f, .6f};
        glClearTexImage(images[0], 0, GL_RGBA, GL_FLOAT, color.data());
        glClearTexImage(images[1], 0, GL_RGBA, GL_FLOAT, color.data());
        const float depth = .5f;
        glClearTexImage(images[2], 0, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
    }
    Rhi::SceneDraw command() const {
        Rhi::SceneDraw draw{HistoryClass::Rigid,
                            registry,
                            program->handle(),
                            mesh.handle(),
                            {target, {wide, high}},
                            Rhi::IndexedRange{12}};
        draw.target.colors = two;
        draw.raster.cull = Rhi::Cull::None;
        draw.parameters = parameters;
        return draw;
    }
    // Both devices take it, and it leaves a mark.
    void expect_drawn(const Rhi::SceneDraw& draw) {
        reset();
        const auto before = std::pair{bytes(0), bytes(2)};
        lockstep([&] { EXPECT_TRUE(Rhi::current_device().graphics().draw_scene(draw)); });
        EXPECT_NE((std::pair{bytes(0), bytes(2)}), before) << "nothing was drawn";
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    }
    void expect_refused(const Rhi::SceneDraw& draw) {
        reset();
        expect_accepted = false;
        lockstep([&] { EXPECT_FALSE(Rhi::current_device().graphics().draw_scene(draw)); });
        expect_accepted = true;
    }
    std::vector<float> bytes(std::size_t image) const {
        std::vector<float> values(std::size_t{wide} * high * 4);
        glGetTextureImage(images[image],
                          0,
                          image == 2 ? GL_DEPTH_COMPONENT : GL_RGBA,
                          GL_FLOAT,
                          static_cast<GLsizei>(values.size() * sizeof(float)),
                          values.data());
        return values;
    }

    std::vector<Rhi::Parameter> parameters{{"u_move", glm::vec2(.1f, -.05f)}};
    std::unique_ptr<Shader> program;
    Rhi::SceneGeometry mesh;
    std::array<GLuint, 3> images{};
    GLuint frame = 0;
    Rhi::TargetHandle target;
};

TEST_F(RhiVulkanDrawRange, MatchesEveryRasterState) {
    using enum Rhi::SceneBlend;
    for (const auto blend :
         {Disabled, SourceAlpha, Additive, SourceAlphaAdditive, AccumulateAndReveal}) {
        SCOPED_TRACE("blend " + std::to_string(static_cast<int>(blend)));
        auto draw = command();
        draw.raster.blend = blend;
        draw.range = Rhi::IndexedRange{6, 1, 0, 4};
        expect_drawn(draw);
    }
    for (const auto depth : {Rhi::DepthTest::Disabled,
                             Rhi::DepthTest::Less,
                             Rhi::DepthTest::Greater,
                             Rhi::DepthTest::GreaterEqual,
                             Rhi::DepthTest::Always})
        for (const bool write : {false, true}) {
            SCOPED_TRACE("depth " + std::to_string(static_cast<int>(depth)));
            auto draw = command();
            draw.raster.depth = depth;
            draw.raster.depth_write = write;
            // The second half is nearer than the first and than the cleared depth.
            draw.range = Rhi::IndexedRange{6, 1, 0, depth == Rhi::DepthTest::Less ? 0 : 4};
            expect_drawn(draw);
        }
    for (const auto cull : {Rhi::Cull::Back, Rhi::Cull::Front}) {
        SCOPED_TRACE("cull " + std::to_string(static_cast<int>(cull)));
        auto draw = command();
        draw.raster.cull = cull;
        draw.raster.depth = Rhi::DepthTest::Always;
        expect_drawn(draw);
    }
}

TEST_F(RhiVulkanDrawRange, MatchesRangesStripsAndDepthAlone) {
    auto draw = command();
    draw.range = Rhi::IndexedRange{6, 1, 6};
    draw.raster.depth = Rhi::DepthTest::Always;
    expect_drawn(draw);
    draw.range = Rhi::ArrayRange{4, 1, 4};
    draw.raster.topology = Rhi::Topology::TriangleStrip;
    expect_drawn(draw);
    draw.target.colors = {};
    expect_drawn(draw);
}

// The shader asks for large points. OpenGL is never told to listen, so each covers one pixel.
TEST_F(RhiVulkanDrawRange, MatchesPoints) {
    const auto path = testing::TempDir() + "draw_points.vert";
    std::ofstream(path) << R"(#version 450 core
layout(location = 0) in vec3 position;
uniform vec2 u_move;
out vec3 v_color;
void main() {
    v_color = vec3(1, .5, .25);
    gl_PointSize = 7.0;
    // The centre of a pixel, so that no driver has to round.
    vec2 pixel = floor((position.xy + u_move + 1.0) * vec2(16, 12)) + .5;
    gl_Position = vec4(pixel / vec2(16, 12) - 1.0, position.z, 1);
})";
    const auto fragment = testing::TempDir() + "draw_range.frag";
    Shader points(path.c_str(), fragment.c_str());
    ASSERT_TRUE(points.IsValid()) << points.Diagnostic();
    ASSERT_TRUE(points.ValidateLayout({"draw_points", {}, {}, {}}));
    auto draw = command();
    draw.program = points.handle();
    draw.raster.topology = Rhi::Topology::Points;
    draw.raster.depth = Rhi::DepthTest::Always;
    using Range = decltype(draw.range);
    for (const Range range : {Range(Rhi::ArrayRange{4, 1, 4}), Range(Rhi::IndexedRange{3})}) {
        draw.range = range;
        expect_drawn(draw);
        const auto colors = bytes(0);
        std::size_t marked = 0;
        for (std::size_t i = 0; i < colors.size(); i += 4)
            marked += colors[i] > .9f;
        EXPECT_EQ(marked, std::holds_alternative<Rhi::ArrayRange>(range) ? 4u : 3u);
    }
}

TEST_F(RhiVulkanDrawRange, MatchesDrawsToTheWindow) {
    glfwSetWindowSize(glfwGetCurrentContext(), wide, high);
    auto draw = command();
    draw.target = {{}, {wide, high}};
    draw.target.destination = Rhi::SceneDestination::Window;
    draw.target.colors = std::span(two).first(1);
    draw.raster.depth = Rhi::DepthTest::Disabled; // This Vulkan window has no depth image yet.
    {
        const Rhi::DeviceScope scope(*draws);
        EXPECT_FALSE(draws->graphics().draw_scene(draw)) << "there is no window yet";
    }
    open_window(wide, high);
    for (const auto blend : {Rhi::SceneBlend::Disabled, Rhi::SceneBlend::SourceAlpha}) {
        clear_windows({.1f, .3f, .2f, 1});
        draw.raster.blend = blend;
        lockstep([&] { EXPECT_TRUE(Rhi::current_device().graphics().draw_scene(draw)); });
    }
    // The second draw meets the depth that the first one left.
    open_window(wide, high, true);
    clear_windows({.1f, .3f, .2f, 1});
    draw.raster.blend = Rhi::SceneBlend::Additive;
    draw.raster.depth_write = true;
    for (const auto depth :
         {Rhi::DepthTest::Greater, Rhi::DepthTest::Greater, Rhi::DepthTest::GreaterEqual}) {
        draw.raster.depth = depth;
        lockstep([&] { EXPECT_TRUE(Rhi::current_device().graphics().draw_scene(draw)); });
    }
    expect_accepted = false;
    draw.target.framebuffer = target;
    lockstep([&] { EXPECT_FALSE(Rhi::current_device().graphics().draw_scene(draw)); });
    draw.target.framebuffer = {};
    draw.target.colors = two;
    lockstep([&] { EXPECT_FALSE(Rhi::current_device().graphics().draw_scene(draw)); });
    expect_accepted = true;
}

TEST_F(RhiVulkanDrawRange, MatchesIndirectDraws) {
    const std::array indexed{
        Rhi::IndexedRange{3}, Rhi::IndexedRange{3, 1, 3}, Rhi::IndexedRange{6, 1, 6}};
    const std::array arrays{Rhi::ArrayRange{3}, Rhi::ArrayRange{3, 1, 4}, Rhi::ArrayRange{3, 1, 5}};
    const auto triangles = Rhi::SceneCommands::upload(mesh.handle(), std::span(indexed));
    const auto loose = Rhi::SceneCommands::upload(mesh.handle(), std::span(arrays));
    auto draw = command();
    draw.raster.depth = Rhi::DepthTest::Always;
    // The commands are private to OpenGL, so the test gives Vulkan its own.
    mirror_runtime_mesh(mesh.handle());
    ASSERT_TRUE(draws->bind_commands(triangles.handle(), mesh.handle(), std::span(indexed)));
    ASSERT_TRUE(draws->bind_commands(loose.handle(), mesh.handle(), std::span(arrays)));
    using enum Rhi::SceneIndexing;
    constexpr auto size = sizeof(Rhi::IndexedRange);
    draw.range = Rhi::IndirectRange{triangles.handle(), Indexed, size, 2};
    expect_drawn(draw);
    draw.range = Rhi::IndirectRange{triangles.handle(), Indexed, 0, 2, 2 * size};
    expect_drawn(draw);
    draw.range = Rhi::IndirectRange{loose.handle(), Arrays, 0, 3};
    expect_drawn(draw);
    for (const auto wrong : {Rhi::IndirectRange{triangles.handle(), Arrays, 0, 1},
                             Rhi::IndirectRange{triangles.handle(), Indexed, 4, 1},
                             Rhi::IndirectRange{triangles.handle(), Indexed, size, 3},
                             Rhi::IndirectRange{triangles.handle(), Indexed, 0, 0}}) {
        draw.range = wrong;
        expect_refused(draw);
    }
}

TEST_F(RhiVulkanDrawRange, RefusesTheSameMistakes) {
    constexpr auto most = std::numeric_limits<std::uint32_t>::max();
    for (const auto wrong : {Rhi::IndexedRange{0},
                             Rhi::IndexedRange{12, 0},
                             Rhi::IndexedRange{12, 1, 1},
                             Rhi::IndexedRange{3, 1, 0, 8},
                             Rhi::IndexedRange{3, 1, 0, -1},
                             Rhi::IndexedRange{3, 2, 0, 0, most}}) {
        auto draw = command();
        draw.range = wrong;
        expect_refused(draw);
    }
    const auto refused = [&](const auto& change) {
        auto draw = command();
        change(draw);
        expect_refused(draw);
    };
    refused([](auto& draw) { draw.range = Rhi::ArrayRange{4, 1, 5}; });
    refused([](auto& draw) { draw.target.extent = {wide + 1, high}; });
    refused([](auto& draw) {
        draw.target.colors = {};
        draw.raster.depth = Rhi::DepthTest::Disabled;
    });
    refused([](auto& draw) {
        draw.target.colors = std::span(two).first(1);
        draw.raster.blend = Rhi::SceneBlend::AccumulateAndReveal;
    });
    refused([](auto& draw) { draw.target.first_color = 1; });
    static constexpr std::array ids{Rhi::SceneColor::Uint};
    refused([](auto& draw) { draw.target.colors = ids; });
}
} // namespace
} // namespace VulkanTest
