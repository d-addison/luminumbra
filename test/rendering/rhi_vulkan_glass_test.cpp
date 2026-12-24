#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_client/rendering/passes/GlassOitPass.h"
#include "luminumbra_client/rendering/rhi/DrawResources.h"
#include "pass_resource_probe.h"

namespace VulkanTest {
namespace {

// The real glass pass over a striped opaque scene. The left quarter is nearer than all
// glass and hides it.
class RhiVulkanGlass : public VulkanLockstep {
protected:
    static constexpr int wide = 40, high = 24;
    static constexpr Rhi::Extent extent{wide, high};

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        image_tolerance = 4e-3f;
        constexpr auto pane =
            std::to_array<float>({-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0});
        constexpr auto quad =
            std::to_array<float>({-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1});
        glCreateVertexArrays(2, arrays.data());
        glCreateBuffers(2, buffers.data());
        const auto geometry = [&](std::size_t slot, const auto& vertices, GLsizei stride) {
            glNamedBufferStorage(buffers[slot], sizeof(vertices), vertices.data(), 0);
            glVertexArrayVertexBuffer(arrays[slot], 0, buffers[slot], 0, stride);
            glEnableVertexArrayAttrib(arrays[slot], 0);
            glVertexArrayAttribFormat(arrays[slot], 0, 3, GL_FLOAT, GL_FALSE, 0);
            glVertexArrayAttribBinding(arrays[slot], 0, 0);
        };
        geometry(0, pane, 3 * sizeof(float));
        geometry(1, quad, 5 * sizeof(float));
        glEnableVertexArrayAttrib(arrays[1], 1);
        glVertexArrayAttribFormat(arrays[1], 1, 2, GL_FLOAT, GL_FALSE, 3 * sizeof(float));
        glVertexArrayAttribBinding(arrays[1], 1, 0);

        const auto image = [&](const char* key, Rhi::ColorFormat format) {
            return Resources::name(
                registry,
                Rhi::create_color(
                    registry, key, extent, format, Rhi::Sampling::NearestRepeat, key));
        };
        color = image("lighting_color", Rhi::ColorFormat::RGBA16);
        motion = image("gbuffer_motion", Rhi::ColorFormat::RG16);
        opaque = image("lighting_opaque_color", Rhi::ColorFormat::RGBA16);
        TextureDesc desc;
        desc.width = wide;
        desc.height = high;
        desc.format = Rhi::StorageFormat::Depth32F;
        desc.min_filter = desc.mag_filter = Rhi::SamplerFilter::Nearest;
        depth = Resources::name(registry, registry.create_texture("gbuffer_depth", desc));
        ASSERT_TRUE(color && motion && opaque && depth);
        ASSERT_TRUE(Rhi::create_depth(registry, "lighting_depth", extent, "lighting.depth"));
        ASSERT_TRUE(Rhi::create_color_target(
            registry, "lighting_fbo", "lighting_color", "lighting", "lighting_depth"));

        context.registry = &registry;
        context.camera = &camera;
        context.screen_width = context.internal_width = wide;
        context.screen_height = context.internal_height = high;
        context.prev_view_proj = glm::mat4(1);
        context.fullscreen = Resources::fullscreen_inputs(registry, arrays[1]);
        context.motion_vectors = RenderProbe::Texture(context, "motion_vectors", motion);
        ASSERT_TRUE(glass.prewarm(context, LUMINUMBRA_SOURCE_ROOT));
        fill_scene();
    }
    void TearDown() override {
        glass.destroy_targets();
        glDeleteVertexArrays(2, arrays.data());
        glDeleteBuffers(2, buffers.data());
        VulkanLockstep::TearDown();
    }

    void fill_scene() {
        std::vector<float> stripes, vectors;
        for (int y = 0; y < high; ++y)
            for (int x = 0; x < wide; ++x) {
                const float light = x / 4 % 2 ? .6f : .15f;
                stripes.insert(stripes.end(), {light, .3f * float(y) / high, .2f, .5f});
                vectors.insert(vectors.end(), {x > wide / 2 ? .05f : 0.f, 0.f});
            }
        for (const auto image : {color, opaque})
            glTextureSubImage2D(image, 0, 0, 0, wide, high, GL_RGBA, GL_FLOAT, stripes.data());
        glTextureSubImage2D(motion, 0, 0, 0, wide, high, GL_RG, GL_FLOAT, vectors.data());
        const auto target = Resources::target_name(registry, "lighting_fbo");
        const float far_away = 0, near_by = .95f;
        glClearTexImage(depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &far_away);
        glClearTexSubImage(
            depth, 0, 0, 0, 0, wide / 4, high, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &near_by);
        glBindFramebuffer(GL_FRAMEBUFFER, target);
        glDepthMask(GL_TRUE);
        glClearNamedFramebufferfv(target, GL_DEPTH, 0, &far_away);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, wide / 4, high);
        glClearNamedFramebufferfv(target, GL_DEPTH, 0, &near_by);
        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    static GlassPaneItem pane(glm::vec3 at, glm::vec2 size, glm::vec3 tint, float opacity) {
        GlassPaneItem result;
        result.model = glm::scale(glm::translate(glm::mat4(1), at), glm::vec3(size, 1));
        result.tint = tint;
        result.opacity = opacity;
        return result;
    }

    std::vector<float> lit() {
        return gl_values(context.fullscreen.scene.color);
    }

    // Draws and resolves. Both commands must reach Vulkan and the picture must change.
    void run(bool changes = true) {
        const auto before = lit();
        const auto commands = compared();
        const GlassOitPassInput input{&panes,
                                      RenderProbe::Pane(registry, arrays[0]),
                                      LUMINUMBRA_SOURCE_ROOT,
                                      {.runtime = meshes}};
        lockstep([&] {
            glass.execute_accum(context, input);
            glass.execute_resolve(context, input);
        });
        EXPECT_EQ(compared(), commands + 2);
        EXPECT_EQ(lit() != before, changes);
    }

    // A pyramid, so that a wrong winding shows other faces than it should.
    Rhi::SceneGeometry pyramid(const MeshMaps* maps = nullptr) {
        const std::array corners{
            glm::vec3(-.5f, -.5f, 0), glm::vec3(.5f, -.5f, 0), glm::vec3(0, .6f, 0)};
        const glm::vec3 tip(.1f, 0, .2f);
        std::vector<Vertex> vertices;
        const auto face = [&](glm::vec3 a, glm::vec3 b, glm::vec3 c) {
            const auto normal = glm::normalize(glm::cross(b - a, c - a));
            for (const auto& at : {a, b, c})
                vertices.push_back({at, normal, glm::vec2(at) + .5f});
        };
        face(corners[0], corners[1], tip);
        face(corners[1], corners[2], tip);
        face(corners[2], corners[0], tip);
        face(corners[2], corners[1], corners[0]);
        std::vector<Luminumbra::u32> indices(vertices.size());
        for (std::size_t i = 0; i < indices.size(); ++i)
            indices[i] = static_cast<Luminumbra::u32>(i);
        return Rhi::SceneGeometry::upload(vertices, indices, {}, maps);
    }
    static Rhi::RuntimeGlassBatch batch(const Rhi::SceneGeometry& mesh,
                                        std::vector<glm::mat4> models) {
        Rhi::RuntimeGlassBatch result{};
        result.geometry = mesh.handle();
        result.indices = 12;
        result.material.alpha_mode = Luminumbra::Authoring::LMeshAlphaMode::Blend;
        result.material.base_color = {.4f, .8f, .6f, .7f};
        result.material.emissive = {.2f, .1f, 0};
        result.material.emission_intensity = 1;
        result.optics.transmission = .8f;
        result.optics.ior = 1.5f;
        result.optics.thickness = .2f;
        result.optics.attenuation_distance = .5f;
        result.optics.attenuation_color = {.9f, .7f, .5f};
        result.optics.roughness = .3f;
        result.models = std::move(models);
        return result;
    }

    Camera camera{glm::vec3(0, 0, 100)};
    RenderContext context;
    GlassOitPass glass;
    std::vector<GlassPaneItem> panes;
    std::vector<Rhi::RuntimeGlassBatch> meshes;
    std::array<GLuint, 2> arrays{}, buffers{};
    GLuint color = 0, motion = 0, depth = 0, opaque = 0;
};

TEST_F(RhiVulkanGlass, MatchesOverlappingPanes) {
    panes = {pane({-.3f, 0, .5f}, {.6f, .7f}, {.9f, .4f, .3f}, .4f),
             pane({.2f, .1f, .6f}, {.5f, .5f}, {.2f, .5f, .9f}, .7f)};
    run();
}

TEST_F(RhiVulkanGlass, MatchesTheMasksOfMovingGlassOverTwoFrames) {
    context.transparency = Rhi::prepare_transparency_masks(registry, extent, false);
    ASSERT_TRUE(context.transparency);
    panes = {pane({0, 0, .5f}, {.8f, .7f}, {.9f, .4f, .3f}, .5f)};
    run();
    fill_scene();
    context.prev_view_proj = glm::translate(glm::mat4(1), glm::vec3(.1f, 0, 0));
    panes.push_back(pane({.3f, .1f, .6f}, {.4f, .5f}, {.2f, .5f, .9f}, .7f));
    run();
}

TEST_F(RhiVulkanGlass, MatchesMeshesAlsoWhenMirrored) {
    const auto mesh = pyramid();
    const auto place = [](float x, float mirror) {
        return glm::scale(glm::translate(glm::mat4(1), glm::vec3(x, 0, .5f)),
                          glm::vec3(mirror, 1.2f, 1));
    };
    meshes = {batch(mesh, {place(-.1f, .8f)})};
    run();
    fill_scene();
    meshes = {batch(mesh, {place(.4f, -.8f)})};
    run();
    // A flat model is left out, the one after it is drawn.
    fill_scene();
    meshes = {batch(mesh, {place(0, 0), place(.4f, .8f)})};
    panes = {pane({.1f, 0, .4f}, {.6f, .7f}, {.9f, .4f, .3f}, .4f)};
    run();
}

TEST_F(RhiVulkanGlass, ForgetsOldGlassWhenEveryMeshIsFlat) {
    const auto mesh = pyramid();
    meshes = {batch(mesh, {glm::translate(glm::mat4(1), glm::vec3(0, 0, .5f))})};
    run();
    fill_scene();
    meshes = {batch(mesh, {glm::scale(glm::mat4(1), glm::vec3(0, 1, 1))})};
    run(false);
}

TEST_F(RhiVulkanGlass, MatchesTheMapsOfAMesh) {
    const auto picture = [](const char* name, std::array<std::uint8_t, 16> pixels) {
        auto texture = std::make_shared<StaticTexture>();
        texture->identity = name;
        texture->encoding = StaticEncoding::Srgb;
        texture->mips = {{2, 2, {pixels.begin(), pixels.end()}}};
        StaticTextureBinding binding;
        binding.texture = std::move(texture);
        binding.sampler.min_filter = binding.sampler.mag_filter = 9728;
        return binding;
    };
    const MeshMaps maps{
        picture("glass-base",
                {255, 40, 40, 255, 40, 255, 40, 128, 40, 40, 255, 255, 255, 255, 40, 64}),
        picture("glass-emission", {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 0, 0, 0, 255})};
    const auto mesh = pyramid(&maps);
    ASSERT_TRUE(Resources::mesh_names(mesh.handle()).base);
    meshes = {batch(mesh, {glm::translate(glm::mat4(1), glm::vec3(.1f, 0, .5f))})};
    run();
}

} // namespace
} // namespace VulkanTest
