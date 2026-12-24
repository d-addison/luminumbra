#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/passes/ParticlePass.h"
#include "pass_resource_probe.h"

namespace VulkanTest {
namespace {

// The real particle pass over a scene that ramps from dark to bright. The left quarter
// is nearer than every particle and hides them.
class RhiVulkanParticle : public VulkanLockstep {
protected:
    static constexpr int wide = 40, high = 24;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        image_tolerance = 4e-3f;
        particle_buffers = [this](std::size_t ring) {
            return std::array{pass.instance_buffer(ring), pass.history_buffer(ring)};
        };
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
        opaque_depth = allocate(GL_DEPTH_COMPONENT32F);
        glCreateFramebuffers(1, &frame);
        glNamedFramebufferTexture(frame, GL_COLOR_ATTACHMENT0, color, 0);
        glNamedFramebufferTexture(frame, GL_DEPTH_ATTACHMENT, depth, 0);

        context.registry = &registry;
        context.screen_width = context.internal_width = wide;
        context.screen_height = context.internal_height = high;
        context.fullscreen.scene.target = RenderProbe::Target(context, frame);
        context.fullscreen.sampled_depth =
            RenderProbe::Texture(context, "gbuffer_depth", opaque_depth);
        context.motion_vectors = RenderProbe::Texture(context, "motion_vectors", motion);
        context.point_lights = &lights;
        context.sky_ambient_color = glm::vec3(.6f, .7f, .8f);
        context.sun.direction = {0, -1, 0};
        context.sun.color = glm::vec3(1);
        context.sun.intensity = 1;
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.init_buffers();
        ASSERT_TRUE(pass.shader() && pass.shader()->IsValid());
        fill_scene();
    }
    void TearDown() override {
        pass.destroy_buffers();
        pass.reset_shader();
        glDeleteFramebuffers(1, &frame);
        VulkanLockstep::TearDown();
    }

    void fill_scene() {
        std::vector<float> ramp;
        for (int y = 0; y < high; ++y)
            for (int x = 0; x < wide; ++x)
                ramp.insert(ramp.end(),
                            {.05f + .4f * float(x) / wide, .3f * float(y) / high, .2f, .5f});
        glTextureSubImage2D(color, 0, 0, 0, wide, high, GL_RGBA, GL_FLOAT, ramp.data());
        const std::array still{0.f, 0.f};
        glClearTexImage(motion, 0, GL_RG, GL_FLOAT, still.data());
        const float far_away = 0, near_by = .9f;
        for (const auto image : {depth, opaque_depth}) {
            glClearTexImage(image, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &far_away);
            glClearTexSubImage(
                image, 0, 0, 0, 0, wide / 4, high, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &near_by);
        }
    }

    std::size_t run(const Camera& camera) {
        context.camera = &camera;
        const auto projection = ReversedZPerspective(glm::radians(camera.Zoom),
                                                     float(wide) / float(high),
                                                     camera.GetNearPlane(),
                                                     camera.GetFarPlane());
        // The camera moved a little since the last frame.
        context.prev_view_proj = glm::translate(glm::mat4(1), glm::vec3(.05f, .02f, 0)) *
                                 projection * camera.GetViewMatrix();
        context.prev_view_proj_valid = true;
        std::size_t drawn = 0;
        lockstep([&] { drawn = pass.execute(context, camera, ParticlePass::CallerState{}); });
        return drawn;
    }

    ParticlePass pass;
    RenderContext context;
    std::vector<PointLight> lights;
    GLuint color = 0, motion = 0, depth = 0, opaque_depth = 0, frame = 0;
};

TEST_F(RhiVulkanParticle, MatchesABurstInBothFramesOfTheRing) {
    const auto before = gl_values(context.motion_vectors);
    ASSERT_NE(pass.add_emitter(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                   "data/common/particles/fixture_sparkle.json",
                               {0, 0, 0}),
              ParticlePass::kInvalidEmitter);
    pass.update(1);
    const Camera camera({0, 2, 4}, {0, 1, 0}, -90, 0);
    EXPECT_GT(run(camera), 20u);
    fill_scene();
    pass.update(.1f);
    EXPECT_GT(run(camera), 20u);
    EXPECT_EQ(compared(), 2u);
    EXPECT_NE(gl_values(context.motion_vectors), before);
}

TEST_F(RhiVulkanParticle, MatchesWithoutAMotionImage) {
    context.motion_vectors = {};
    ASSERT_NE(pass.add_emitter(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                   "data/common/particles/precip_snow.json",
                               {0, 0, 0}),
              ParticlePass::kInvalidEmitter);
    pass.update(1);
    const auto live = pass.live_particle_states();
    ASSERT_FALSE(live.empty());
    const Camera camera(live.front().pos + glm::vec3(0, 0, 1), {0, 1, 0}, -90, 0);
    EXPECT_GT(run(camera), 0u);
}

TEST_F(RhiVulkanParticle, MatchesSunlitDust) {
    pass.update_ambient_motes(LUMINUMBRA_SOURCE_ROOT, {});
    pass.update(2.25f);
    const auto live = pass.live_particle_states();
    ASSERT_FALSE(live.empty());
    const Camera camera(live.front().pos + glm::vec3(0, 0, .5f), {0, 1, 0}, -90, 0);
    // Dust only shows against surfaces, so put one five metres away instead of the sky.
    const float surface = camera.GetNearPlane() / 5;
    glClearTexImage(opaque_depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &surface);
    EXPECT_GT(run(camera), 0u);

    GLuint shadows = 0;
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &shadows);
    names.push_back(shadows);
    glTextureStorage3D(shadows, 1, GL_DEPTH_COMPONENT32F, 1, 1, 4);
    glTextureParameteri(shadows, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(shadows, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    const float sunlit = 1;
    glClearTexImage(shadows, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &sunlit);
    // Small enough that every mote lies inside the cascades.
    const std::vector<glm::mat4> matrices(4, glm::scale(glm::mat4(1), glm::vec3(.001f)));
    context.shadow_depth_array = RenderProbe::Array(registry, "shadow_depth_array", shadows);
    context.gbuffer_normal = input("gbuffer_normal", 1, 1, GL_RGBA16F, GL_RGBA, {.5f, 1, .5f, 1});
    context.gbuffer_albedo = input("gbuffer_albedo", 1, 1, GL_RGBA16F, GL_RGBA, {.5f, .4f, .3f, 1});
    context.light_space_matrices = &matrices;
    context.cascade_splits = {4, 16, 64, 512};
    context.gbuffer_inverse_projection =
        glm::inverse(ReversedZPerspective(glm::radians(camera.Zoom),
                                          float(wide) / float(high),
                                          camera.GetNearPlane(),
                                          camera.GetFarPlane()));
    const auto before = gl_values(RenderProbe::Texture(context, "particle color", color));
    EXPECT_GT(run(camera), 0u);
    EXPECT_NE(gl_values(RenderProbe::Texture(context, "particle color", color)), before);
}

} // namespace
} // namespace VulkanTest
