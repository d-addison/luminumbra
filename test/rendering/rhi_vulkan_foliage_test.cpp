#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/SurfaceWeatherFrame.h"
#include "luminumbra_client/rendering/passes/FoliagePass.h"
#include "luminumbra_client/rendering/passes/LuminanceMeterPass.h"
#include "pass_resource_probe.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
#include <numeric>

namespace VulkanTest {
namespace {

// The shipped plant program over a scene whose left quarter hides every plant.
class RhiVulkanFoliage : public VulkanLockstep {
protected:
    static constexpr unsigned wide = 48, high = 32;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        image_tolerance = 4e-3f;
        const auto allocate = [&](GLenum format) {
            GLuint name = 0;
            glCreateTextures(GL_TEXTURE_2D, 1, &name);
            names.push_back(name);
            glTextureStorage2D(name, 1, format, wide, high);
            glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            return name;
        };
        color = allocate(GL_RGBA16F);
        motion = allocate(GL_RG16F);
        depth = allocate(GL_DEPTH_COMPONENT32F);
        glCreateFramebuffers(1, &frame);
        glNamedFramebufferTexture(frame, GL_COLOR_ATTACHMENT0, color, 0);
        glNamedFramebufferTexture(frame, GL_DEPTH_ATTACHMENT, depth, 0);
        context.registry = &registry;
        scene.target = RenderProbe::Target(context, frame);
        color_image = RenderProbe::Texture(context, "plant color", color);
        motion_image = RenderProbe::Texture(context, "plant motion", motion);
        clear_scene();

        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.shader() && pass.shader()->IsValid());
        buffers.init();
        sun.direction = {0, -1, 0};
        sun.color = glm::vec3(1);
        sun.intensity = 1;
        view = camera.GetViewMatrix();
        projection = ReversedZPerspective(
            glm::radians(60.f), float(wide) / float(high), camera.GetNearPlane(), 200.f);
        // The camera moved a little since the last frame.
        previous = glm::translate(glm::mat4(1), glm::vec3(.05f, .02f, 0)) * projection * view;
        projection[2][0] += jitter.x;
        projection[2][1] += jitter.y;
    }
    void TearDown() override {
        vulkan_vertices.reset();
        opengl_vertices.reset();
        placed.reset();
        indirect.reset();
        placer = {};
        buffers.reset();
        pass.reset_shader();
        glDeleteFramebuffers(1, &frame);
        VulkanLockstep::TearDown();
    }

    // Every frame plants into a scene without plants. Drawn over themselves they would pass or
    // fail the depth test by rounding.
    void clear_scene() {
        const std::array background{.1f, .15f, .2f, .5f};
        const std::array still{0.f, 0.f};
        const float far_away = 0, near_by = .9f;
        glClearTexImage(color, 0, GL_RGBA, GL_FLOAT, background.data());
        glClearTexImage(motion, 0, GL_RG, GL_FLOAT, still.data());
        glClearTexImage(depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &far_away);
        glClearTexSubImage(
            depth, 0, 0, 0, 0, wide / 4, high, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &near_by);
    }

    // Three rows of blades with their own size, tint, wind, phase and turn.
    // `page` is the one-based cover surface page the plants carry above the palette index.
    void plant(unsigned page = 0) {
        blades.clear();
        for (int row = 0; row < 3; ++row)
            for (int i = 0; i < 7; ++i) {
                Rhi::FoliageInstance blade{};
                blade.pos[0] = float(i) - 3;
                blade.pos[2] = -2.f * float(row);
                blade.size[0] = .15f + .02f * float(i);
                blade.size[1] = .8f + .2f * float(row);
                blade.color[0] = static_cast<Luminumbra::u8>(40 + 25 * i);
                blade.color[1] = static_cast<Luminumbra::u8>(200 - 40 * row);
                blade.color[2] = 60;
                blade.color[3] = i % 3 ? 255 : 0;
                blade.sway[0] = 1.5f;
                blade.sway[1] = -.5f;
                blade.phase = glm::packHalf1x16(.7f * float(i));
                blade.facing = glm::packHalf1x16(.4f * float(i) + .1f);
                blade.rampIndex = float(i % 3) + 1024.f * float(page);
                blades.push_back(blade);
            }
        ASSERT_EQ(buffers.upload(blades), blades.size());
    }

    Rhi::FoliageDraw command() {
        return {.resources = registry,
                .inputs = {scene,
                           sun,
                           {.25f, .3f, .35f},
                           {.3f, -.9f, 0},
                           {.05f, .05f, .1f},
                           .5f,
                           clouds,
                           motion_image},
                .extent = {wide, high},
                .program = pass.shader()->handle(),
                .geometry = buffers.handle(),
                .view = view,
                .projection = projection,
                .camera = camera.Position,
                .time = 1.25f,
                .sway_amplitude = .6f,
                .sway_speed = 2,
                .fade_start = 4,
                .fade_end = 24,
                .cull_enabled = true,
                .instance_limit = blades.size(),
                .prev_view_proj = previous,
                .jitter_ndc = jitter,
                .prev_time = 1.2f};
    }
    std::size_t run(const Rhi::FoliageDraw& draw) {
        Rhi::FoliageResult result;
        lockstep([&] { result = Rhi::current_device().graphics().draw_foliage(draw); });
        return result.draws;
    }

    // A compute pass places the plants and writes the draw, as the real scatter does.
    Rhi::FoliageDraw place(std::size_t count, Rhi::NextUse blades_next) {
        const auto source = "#version 450 core\n#define PLANTS " + std::to_string(count) + R"(
layout(local_size_x = 1) in;
layout(std430, binding = 2) buffer Blades { uint data[]; };
layout(std430, binding = 3) buffer Command { uint args[]; };
void main() {
    for (int i = 0; i < PLANTS; ++i) {
        int at = i * 10;
        data[at] = floatBitsToUint(float(i % 5) - 2.0);
        data[at + 1] = floatBitsToUint(0.0);
        data[at + 2] = floatBitsToUint(-1.0 - 0.1 * float(i / 5));
        data[at + 3] = floatBitsToUint(0.3);
        data[at + 4] = floatBitsToUint(1.5);
        data[at + 5] = 0xff20c040u;
        data[at + 6] = floatBitsToUint(1.0);
        data[at + 7] = floatBitsToUint(0.5);
        data[at + 8] = packHalf2x16(vec2(0.5, 0.3 * float(i)));
        data[at + 9] = floatBitsToUint(0.0);
    }
    args[0] = uint(PLANTS); args[1] = 12u; args[2] = uint(PLANTS); args[3] = 0u; args[4] = 0u;
}
)";
        using enum Rhi::NextUse;
        using Rhi::Access;
        const auto label = "test.plants" + std::to_string(count);
        placer = create_compute_program(source.c_str());
        EXPECT_TRUE(placer);
        glObjectLabel(GL_PROGRAM, Rhi::Gl::program_name(placer.handle()), -1, label.c_str());
        EXPECT_TRUE(Rhi::prepare_compute(
            placer.handle(),
            {.name = "plants",
             .buffers = {{2, Access::Write, count * sizeof(Rhi::FoliageInstance)},
                         {3, Access::Write, 5 * sizeof(GLuint)}}}));
        compute_text(label, source);
        if (!placed.handle()) {
            EXPECT_TRUE(
                placed.allocate(Rhi::FoliageBuffers::capacity * sizeof(Rhi::FoliageInstance),
                                "test.placed",
                                Rhi::BufferUsage::Vertex));
            EXPECT_TRUE(indirect.allocate(
                5 * sizeof(GLuint), "test.plant_command", Rhi::BufferUsage::Indirect));
        }
        const std::array<Rhi::BufferView, 2> bound{
            {{placed.handle(), blades_next}, {indirect.handle(), Indirect | CopySource}}};
        lockstep([&] {
            EXPECT_TRUE(Rhi::current_device().graphics().dispatch(
                {.program = placer.handle(), .x = 1, .buffers = bound}));
        });
        auto draw = command();
        draw.instance_limit = Rhi::FoliageBuffers::capacity;
        draw.indirect = Rhi::FoliageIndirect{placed.handle(), indirect.handle(), sizeof(GLuint)};
        return draw;
    }

    // The vertices that a draw reported, once the graphics card is done with it.
    static std::vector<float> reported(Rhi::AsyncReadbackRing& ring, Luminumbra::u64 frame) {
        const void* data = nullptr;
        std::size_t bytes = 0;
        std::uint64_t tag = 0;
        if (!ring.consume(&data, &bytes, &tag) || tag != frame)
            return {};
        std::vector<float> result(bytes / sizeof(float));
        std::memcpy(result.data(), data, bytes);
        return result;
    }

    // One cover page of 4 by 4 pixels: opaque green, a flat normal, occlusion of one, and the
    // given thickness in the alpha of the surface image. The page vectors stay in `cover_pages`.
    Rhi::CoverMaps cover(float transmitted, unsigned thickness) {
        const auto layered = [&](const char* key, std::array<std::uint8_t, 4> texel) {
            GLuint name = 0;
            glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &name);
            names.push_back(name);
            // Two pages: the mirror makes a plain image of a single layer.
            glTextureStorage3D(name, 1, GL_RGBA8, 4, 4, 2);
            glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            std::vector<std::uint8_t> texels;
            for (int i = 0; i < 32; ++i)
                texels.insert(texels.end(), texel.begin(), texel.end());
            glTextureSubImage3D(
                name, 0, 0, 0, 0, 4, 4, 2, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
            return RenderProbe::Array(registry, key, name);
        };
        cover_pages = {{.3f, .9f, .3f, transmitted}, {.8f, .9f, .8f, .5f}, {1.f, 1.f, 1.f, 0.f}};
        return {.maps = {layered("cover color", {70, 190, 60, 255}),
                         layered("cover normal", {128, 128, 255, 255}),
                         layered("cover orm", {255, 160, 0, static_cast<std::uint8_t>(thickness)})},
                .pages = cover_pages};
    }

    static float total(const std::vector<float>& values) {
        return std::accumulate(values.begin(), values.end(), 0.f);
    }

    std::vector<Luminumbra::Vec4> cover_pages;
    FoliagePass pass;
    std::optional<Rhi::AsyncReadbackRing> opengl_vertices;
    Rhi::Program placer;
    Rhi::StorageBuffer placed, indirect;
    Rhi::FoliageBuffers buffers;
    RenderContext context;
    Rhi::LitScene scene;
    DirectionalLight sun{};
    CloudRenderState clouds{};
    Camera camera{{0, 1.2f, 4}, {0, 1, 0}, -90, 0};
    glm::mat4 view{1}, projection{1}, previous{1};
    const glm::vec2 jitter{.01f, -.015f};
    GLuint color = 0, motion = 0, depth = 0, frame = 0;
    Rhi::TextureHandle color_image, motion_image;
};

TEST_F(RhiVulkanFoliage, MatchesPlantsThatSwayWithTheirMotion) {
    plant();
    const auto bare = gl_values(color_image);
    const auto still = gl_values(motion_image);
    EXPECT_EQ(run(command()), 1u);
    EXPECT_NE(gl_values(color_image), bare);
    EXPECT_NE(gl_values(motion_image), still);
}

// Plants of a kit with a surface page take the page's colour, and light that crosses the leaf
// from the far side reaches the eye on both devices. Without the page they stay plain blades.
TEST_F(RhiVulkanFoliage, MatchesCoverPagesLitFromBehind) {
    plant();
    const auto bare = gl_values(color_image);
    EXPECT_EQ(run(command()), 1u);
    const auto blades_only = gl_values(color_image);
    EXPECT_NE(blades_only, bare);

    // The sun shines toward the eye, through the plants.
    const auto daylight = sun.direction;
    sun.direction = glm::normalize(glm::vec3(0, -.3f, .95f));
    plant(1);
    auto draw = command();
    draw.cover = cover(0, 255);
    clear_scene();
    EXPECT_EQ(run(draw), 1u);
    const auto dark = gl_values(color_image);
    EXPECT_NE(dark, blades_only);

    draw.cover = cover(.8f, 255);
    clear_scene();
    EXPECT_EQ(run(draw), 1u);
    const auto lit = gl_values(color_image);
    EXPECT_GT(total(lit), total(dark));

    // A page with no bound maps leaves the plants as drawn blades, as before the surface.
    sun.direction = daylight;
    plant(1);
    auto plain = command();
    plain.cover = {};
    clear_scene();
    EXPECT_EQ(run(plain), 1u);
    EXPECT_EQ(gl_values(color_image), blades_only);
}

TEST_F(RhiVulkanFoliage, MatchesWithoutAMotionImage) {
    plant();
    auto draw = command();
    draw.inputs.motion_vectors = {};
    draw.sway_motion_enabled = false;
    EXPECT_EQ(run(draw), 1u);
}

TEST_F(RhiVulkanFoliage, MatchesSeasonsCloudsAndWetPlants) {
    plant();
    const auto bare = gl_values(color_image);
    EXPECT_EQ(run(command()), 1u);
    const auto plain = gl_values(color_image);
    EXPECT_NE(plain, bare);

    // Two palettes, so an array packed too tightly would tint the second one wrongly.
    const std::array<Luminumbra::u32, 6> ramps{
        0x40404040u, 0x20406080u, 0x10203040u, 0x80604020u, 0x40404040u, 0x60402010u};
    SurfaceWeatherFrame weather;
    weather.profiles["fibre"] = {.8f, .6f, .4f, .2f};
    weather.history = {.7f, .5f, .3f, .2f};
    weather.grid = {-8, -8, .25f};
    weather.film = weather.pores = glm::mat4(.6f);
    weather.dust = weather.moss = glm::mat4(.3f);
    // One at a time first, so a difference names its cause.
    for (const int input : {0, 1, 2, 3}) {
        SCOPED_TRACE("season, clouds, weather, all: " + std::to_string(input));
        clouds.enabled = clouds.shadow_enabled = input == 1 || input == 3;
        clouds.coverage_amount = .8f;
        clouds.shadow_strength = .7f;
        auto draw = command();
        if (input == 0 || input == 3) {
            draw.packed_ramps = ramps;
            draw.season_phase = .4f;
        }
        if (input >= 2)
            draw.surface_weather = &weather;
        clear_scene();
        EXPECT_EQ(run(draw), 1u);
        EXPECT_NE(gl_values(color_image), plain);
    }
}

TEST_F(RhiVulkanFoliage, MatchesPlantsPlacedOnTheGraphicsCard) {
    using enum Rhi::NextUse;
    // Made for another use, so neither device may draw from it.
    const auto unprepared = place(5, Storage);
    expect_accepted = false;
    EXPECT_EQ(run(unprepared), 0u);
    expect_accepted = true;
    const auto draw = place(5, Storage | CopySource | Vertex);
    const auto bare = gl_values(color_image);
    EXPECT_EQ(run(draw), 1u);
    EXPECT_NE(gl_values(color_image), bare);
}

// OpenGL reports the vertices by transform feedback, Vulkan from the vertex stage.
TEST_F(RhiVulkanFoliage, ReportsWhereSampledPlantsPutTheirVertices) {
    using enum Rhi::NextUse;
    ASSERT_TRUE(Rhi::foliage_feedback_supported());
    auto draw = place(80, Storage | CopySource | Vertex);
    std::string vertex, fragment, error;
    ASSERT_TRUE(mirror_program(draw.program));
    ASSERT_TRUE(program_sources(draw.program, vertex, fragment));
    ASSERT_TRUE(draws->add_foliage_feedback(draw.program, vertex, fragment, error)) << error;
    vulkan_vertices.emplace();
    opengl_vertices.emplace();

    // Plants before and after the sampled ones, then none before them.
    for (const Luminumbra::u32 first : {7u, 0u}) {
        SCOPED_TRACE(first);
        clear_scene();
        const Luminumbra::u64 frame = 40 + first;
        draw.feedback.emplace(*opengl_vertices, frame, first, 80);
        EXPECT_EQ(run(draw), first ? 3u : 2u);
        glFinish();
        vulkan->finish();
        const auto expected = reported(*opengl_vertices, frame);
        ASSERT_EQ(expected.size(), Rhi::FoliageFeedback::bytes / sizeof(float));
        EXPECT_GT(std::ranges::max(expected), 0.f);
        expect_same(reported(*vulkan_vertices, frame), expected, 1e-3f, "plant vertices");
        EXPECT_TRUE(vulkan_vertices->consumed(frame, Rhi::FoliageFeedback::bytes));
    }

    // While both slots are in flight the plants are drawn without a report.
    vulkan_vertices->shutdown();
    opengl_vertices->shutdown();
    const Rhi::DeviceScope scope(*draws);
    for (const bool captured : {true, true, false}) {
        draw.feedback.emplace(*vulkan_vertices, 1, 7u, 80);
        const auto result = Rhi::current_device().graphics().draw_foliage(draw);
        EXPECT_EQ(result.captured, captured);
        EXPECT_EQ(result.draws, captured ? 3u : 1u);
    }
    // Nothing has been handed to the graphics card yet, and asking must not wait for it.
    EXPECT_FALSE(vulkan_vertices->poll());
}

TEST_F(RhiVulkanFoliage, RefusesWhatOpenGLRefuses) {
    plant();
    expect_accepted = false;
    auto too_many = command();
    ++too_many.instance_limit;
    EXPECT_EQ(run(too_many), 0u);
    auto other_size = command();
    ++other_size.extent.width;
    EXPECT_EQ(run(other_size), 0u);
    const std::array<Luminumbra::u32, 4> odd{};
    auto broken_ramp = command();
    broken_ramp.packed_ramps = odd;
    EXPECT_EQ(run(broken_ramp), 0u);
}

} // namespace
} // namespace VulkanTest
