#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/EffectHost.h"
#include "luminumbra_client/rendering/GhostingMetrics.h"
#include "luminumbra_client/rendering/MotionFixtures.h"
#include "luminumbra_client/rendering/MotionVectors.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_client/rendering/Shader.h"
#include "luminumbra_client/rendering/passes/ParticlePass.h"
#include "luminumbra_client/rendering/rhi/DrawResources.h"
#include "luminumbra_client/rendering/rhi/GraphicsDevice.h"
#include "luminumbra_client/rendering/rhi/ParticleDraw.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "pass_resource_probe.h"

#include "../performance/shieldrt_gl_harness.h"
#include "../support/AllocationScope.h"
#include "../support/UniqueTempPath.h"

#include <glad/glad.h>
#include <glm/common.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using Luminumbra::Rendering::Camera;
using Luminumbra::Rendering::ParticlePass;
using Luminumbra::Rendering::PointLight;
using Luminumbra::Rendering::RenderContext;
using Luminumbra::Rendering::RenderResourceRegistry;
using Luminumbra::Rendering::ReversedZPerspective;
using Luminumbra::Rendering::Rhi::TextureHandle;
namespace Motion = Luminumbra::Rendering::Motion;
namespace Rhi = Luminumbra::Rendering::Rhi;

constexpr int kBurstWidth = 40;
constexpr int kBurstHeight = 24;
constexpr float kBurstPlaneZ = -12.0f;
constexpr float kBurstDt = 0.125f;
constexpr float kMotionTolerancePx = 1.0f / 16.0f;

Motion::GhostingMetrics ParticleLimits() {
    const auto manifest = nlohmann::json::parse(
        std::ifstream(LUMINUMBRA_SOURCE_ROOT "/test/rendering/fixtures/motion_reference.json"));
    const auto& row = manifest.at("fixtures").at("particles");
    return {row.at("trail_px").get<int>(), row.at("max_error").get<int>()};
}

void WriteBurstEmitterJson(const std::filesystem::path& path,
                           glm::vec3 velocity,
                           float size_world) {
    const nlohmann::json doc{
        {"name", "burst_particle"},
        {"type", 0u},
        {"spawn_rate", 1.0f / kBurstDt},
        {"lifetime", 4.0f},
        {"origin", {0.0f, 0.0f, 0.0f}},
        {"origin_extent", {0.0f, 0.0f, 0.0f}},
        {"base_velocity", {velocity.x, velocity.y, velocity.z}},
        {"velocity_jitter", 0.0f},
        {"size_curve", {size_world, size_world, size_world, size_world, size_world}},
        {"color_r_curve", {1.0f, 1.0f, 1.0f, 1.0f, 1.0f}},
        {"color_g_curve", {1.0f, 1.0f, 1.0f, 1.0f, 1.0f}},
        {"color_b_curve", {1.0f, 1.0f, 1.0f, 1.0f, 1.0f}},
        {"color_a_curve", {1.0f, 1.0f, 1.0f, 1.0f, 1.0f}},
        {"atlas_layer", 0u},
        {"blend", "alpha"},
        {"wind_response", 0.0f},
        {"streak_aspect", 1.0f},
        {"impact_splash", false},
    };
    std::ofstream output(path);
    output << doc.dump();
    output.close();
    ASSERT_TRUE(output);
}

struct ParticleMotionRig {
    ParticlePass pass;
    Camera camera;
    RenderResourceRegistry registry;
    RenderContext ctx;
    std::vector<PointLight> lights;
    GLuint fbo = 0;
    GLuint color = 0;
    GLuint depth = 0;
    GLuint sampled_depth = 0;
    GLuint motion = 0;
    int width = kBurstWidth;
    int height = kBurstHeight;

    ParticleMotionRig(int render_w, int render_h)
        : camera({0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, -90.0f, 0.0f)
        , width(render_w)
        , height(render_h) {
        camera.Zoom = 90.0f;
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glCreateFramebuffers(1, &fbo);
        const auto allocate = [&](GLuint& name, GLenum format) {
            glCreateTextures(GL_TEXTURE_2D, 1, &name);
            glTextureStorage2D(
                name, 1, format, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
            glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        };
        allocate(color, GL_RGBA16F);
        allocate(depth, GL_DEPTH_COMPONENT32F);
        allocate(sampled_depth, GL_DEPTH_COMPONENT32F);
        allocate(motion, GL_RG16F);
        glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, color, 0);
        glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, depth, 0);
        EXPECT_EQ(glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);

        ctx.registry = &registry;
        ctx.screen_width = static_cast<Luminumbra::u32>(width);
        ctx.screen_height = static_cast<Luminumbra::u32>(height);
        ctx.internal_width = ctx.screen_width;
        ctx.internal_height = ctx.screen_height;
        ctx.fullscreen.scene.target = RenderProbe::Target(ctx, fbo);
        ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", sampled_depth);
        ctx.motion_vectors = RenderProbe::Texture(ctx, "motion_vectors", motion);
        ctx.point_lights = &lights;
        ctx.sky_ambient_color = glm::vec3(1.0f);
        ctx.sun.direction = {0.0f, -1.0f, 0.0f};
        ctx.sun.color = glm::vec3(1.0f);
        ctx.sun.intensity = 1.0f;

        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.init_buffers();
    }

    ~ParticleMotionRig() {
        pass.destroy_buffers();
        pass.reset_shader();
        registry.reset();
        glDeleteFramebuffers(1, &fbo);
        for (GLuint tex : {color, depth, sampled_depth, motion}) {
            glDeleteTextures(1, &tex);
        }
    }

    glm::mat4 UnjitteredViewProj() const {
        const glm::mat4 proj =
            ReversedZPerspective(glm::radians(camera.Zoom),
                                 static_cast<float>(width) / static_cast<float>(height),
                                 camera.GetNearPlane(),
                                 camera.GetFarPlane());
        return proj * camera.GetViewMatrix();
    }

    void ClearTargets() {
        constexpr std::array<float, 4> kZeroColor{0.0f, 0.0f, 0.0f, 1.0f};
        constexpr float kZeroDepth = 0.0f;
        constexpr std::array<float, 2> kZeroMotion{0.0f, 0.0f};
        glClearTexImage(color, 0, GL_RGBA, GL_FLOAT, kZeroColor.data());
        glClearTexImage(depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &kZeroDepth);
        glClearTexImage(sampled_depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &kZeroDepth);
        glClearTexImage(motion, 0, GL_RG, GL_FLOAT, kZeroMotion.data());
    }

    std::vector<glm::vec2> ReadMotionTopDown() const {
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        std::vector<std::uint32_t> packed(static_cast<std::size_t>(width * height), 0u);
        glGetTextureImage(motion,
                          0,
                          GL_RG,
                          GL_HALF_FLOAT,
                          static_cast<GLsizei>(packed.size() * sizeof(std::uint32_t)),
                          packed.data());
        std::vector<glm::vec2> result(packed.size(), glm::vec2(0.0f));
        for (int y = 0; y < height; ++y) {
            const int gl_y = height - 1 - y;
            for (int x = 0; x < width; ++x) {
                const auto src_idx = static_cast<std::size_t>(gl_y * width + x);
                const auto dst_idx = static_cast<std::size_t>(y * width + x);
                result[dst_idx] = glm::unpackHalf2x16(packed[src_idx]);
            }
        }
        return result;
    }
};

// Mirrors TAAU's 3x3 neighborhood AABB clamp with history reprojection driven by
// the GPU-emitted motion plane and frame disocclusion mask.
Motion::LumaSequence
ResolveWithGpuMotion(const Motion::Reference& truth,
                     const std::array<std::vector<glm::vec2>, Motion::kFrameCount>& gpu_motion) {
    Motion::LumaSequence resolved;
    for (std::size_t i = 0; i < truth.size(); ++i) {
        const auto& frame = truth[i];
        auto& out = resolved[i];
        out.resize(frame.pixels.size(), 0u);
        const bool valid = i > 0 && !frame.reset;
        for (int y = 0; y < frame.size.y; ++y) {
            for (int x = 0; x < frame.size.x; ++x) {
                const glm::ivec2 p(x, y);
                const auto idx = frame.index(p);
                const auto& pixel = frame.pixels[idx];
                int luma = pixel.luma;
                if (valid && !pixel.disoccluded) {
                    const glm::ivec2 prev = p + glm::ivec2(glm::round(gpu_motion[i][idx]));
                    if (truth[i - 1].contains(prev)) {
                        int low = pixel.luma;
                        int high = pixel.luma;
                        for (int dy = -1; dy <= 1; ++dy) {
                            for (int dx = -1; dx <= 1; ++dx) {
                                const glm::ivec2 q = p + glm::ivec2(dx, dy);
                                if (frame.contains(q)) {
                                    const int sample = frame.pixels[frame.index(q)].luma;
                                    low = std::min(low, sample);
                                    high = std::max(high, sample);
                                }
                            }
                        }
                        const int prior = std::clamp(
                            static_cast<int>(resolved[i - 1][truth[i - 1].index(prev)]), low, high);
                        luma = (prior + pixel.luma + 1) / 2;
                    }
                }
                out[idx] = static_cast<std::uint8_t>(luma);
            }
        }
    }
    return resolved;
}

float MaxBurstVectorError(const Motion::Reference& truth,
                          const std::array<std::vector<glm::vec2>, Motion::kFrameCount>& gpu_motion,
                          bool assert_exact_stationary) {
    float max_error = 0.0f;
    for (std::size_t i = 0; i < truth.size(); ++i) {
        const auto& frame = truth[i];
        for (std::size_t idx = 0; idx < frame.pixels.size(); ++idx) {
            const glm::vec2 expected = frame.pixels[idx].motion;
            const glm::vec2 actual = gpu_motion[i][idx];
            if (assert_exact_stationary && expected == glm::vec2(0.0f)) {
                EXPECT_EQ(actual, glm::vec2(0.0f)) << "frame " << i << " pixel " << idx;
            }
            max_error = std::max(max_error, std::abs(actual.x - expected.x));
            max_error = std::max(max_error, std::abs(actual.y - expected.y));
        }
    }
    return max_error;
}

std::array<std::vector<glm::vec2>, Motion::kFrameCount>
RunBurstSequence(ParticleMotionRig& rig, bool geometry_expanded, bool emit_particle_motion) {
    rig.pass.clear_emitters();
    rig.pass.set_geometry_expansion(geometry_expanded);
    const Luminumbra::TestSupport::ScopedTempFile emitter_file("burst-motion-", ".json");
    std::array<std::uint32_t, 4> emitter_ids{};
    std::size_t emitter_slot = 0;
    for (int dx : {-2, 2}) {
        for (int dy : {-1, 1}) {
            const glm::vec3 vel(
                static_cast<float>(dx) / kBurstDt, static_cast<float>(-dy) / kBurstDt, 0.0f);
            WriteBurstEmitterJson(emitter_file.Path(), vel, 1.0f);
            const glm::vec3 spawn_origin(
                static_cast<float>(-dx), static_cast<float>(dy), kBurstPlaneZ);
            emitter_ids[emitter_slot++] = rig.pass.add_emitter(emitter_file.Path(), spawn_origin);
        }
    }
    for (std::uint32_t id : emitter_ids) {
        EXPECT_NE(id, ParticlePass::kInvalidEmitter);
    }
    rig.pass.rebuild_emitter_descriptors(2454u, 0u);

    std::array<std::vector<glm::vec2>, Motion::kFrameCount> captured;
    const glm::mat4 vp = rig.UnjitteredViewProj();
    const ParticlePass::CallerState caller{.cull_enabled = GL_FALSE};
    for (std::size_t frame = 0; frame < Motion::kFrameCount; ++frame) {
        rig.pass.update(kBurstDt);
        if (frame == 0) {
            for (std::uint32_t id : emitter_ids) {
                rig.pass.set_emitter_spawn_scale(id, 0.0f);
            }
        }
        EXPECT_EQ(rig.pass.frame_instance_count(), 4u);
        rig.ClearTargets();
        rig.ctx.motion_vectors = emit_particle_motion
                                     ? RenderProbe::Texture(rig.ctx, "motion_vectors", rig.motion)
                                     : TextureHandle{};
        rig.ctx.prev_view_proj = vp;
        rig.ctx.prev_view_proj_valid = frame > 0;
        rig.ctx.taau_jitter_ndc = glm::vec2(0.0f);
        const std::size_t drawn = rig.pass.execute(rig.ctx, rig.camera, caller);
        EXPECT_EQ(drawn, 4u);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        captured[frame] = rig.ReadMotionTopDown();
    }
    return captured;
}

TEST(ParticleMotionGl, ParticleBurstVectorsAndTrailMatchReferenceOnBothPipelines) {
    luminumbra_shieldrt::HiddenGlContext context("particle-motion-burst");
    ASSERT_TRUE(context.ready()) << context.error();

    ParticleMotionRig rig(kBurstWidth, kBurstHeight);
    ASSERT_TRUE(rig.pass.shader() && rig.pass.shader()->IsValid());
    ASSERT_TRUE(rig.pass.geometry_shader() && rig.pass.geometry_shader()->IsValid());

    const auto truth =
        Motion::Rasterize(Motion::MakeScript({"particles", Motion::Scene::Particles}));
    const auto limits = ParticleLimits();

    for (const bool geometry_expanded : {false, true}) {
        SCOPED_TRACE(geometry_expanded ? "geometry_expanded" : "billboard_strip");
        const auto gpu_motion = RunBurstSequence(rig, geometry_expanded, true);
        const float max_vec_err = MaxBurstVectorError(truth, gpu_motion, true);
        EXPECT_LE(max_vec_err, kMotionTolerancePx);

        const auto resolved = ResolveWithGpuMotion(truth, gpu_motion);
        const auto metrics = Motion::MeasureGhosting(truth, resolved);
        ASSERT_TRUE(metrics.has_value());
        if (!metrics) {
            return;
        }
        EXPECT_TRUE(metrics->within(limits))
            << "trail_px=" << metrics->trail_px << " limit=" << limits.trail_px
            << " max_error=" << metrics->max_error << " limit=" << limits.max_error;

        // Also confirm the CPU reference Resolve stays within limits with GPU vectors.
        auto gpu_truth = truth;
        for (std::size_t frame = 0; frame < truth.size(); ++frame) {
            for (std::size_t idx = 0; idx < truth[frame].pixels.size(); ++idx) {
                gpu_truth[frame].pixels[idx].motion = gpu_motion[frame][idx];
            }
        }
        const auto cpu_resolved_metrics =
            Motion::MeasureGhosting(truth, Motion::Resolve(gpu_truth));
        ASSERT_TRUE(cpu_resolved_metrics.has_value());
        if (!cpu_resolved_metrics) {
            return;
        }
        EXPECT_TRUE(cpu_resolved_metrics->within(limits));

        // Negative control: excluding particle motion vectors breaches both vector
        // tolerance and the committed trail/error thresholds.
        const auto excluded_motion = RunBurstSequence(rig, geometry_expanded, false);
        const float excluded_vec_err = MaxBurstVectorError(truth, excluded_motion, false);
        EXPECT_GT(excluded_vec_err, 1.0f);

        const auto excluded_resolved = ResolveWithGpuMotion(truth, excluded_motion);
        const auto excluded_metrics = Motion::MeasureGhosting(truth, excluded_resolved);
        ASSERT_TRUE(excluded_metrics.has_value());
        if (!excluded_metrics) {
            return;
        }
        EXPECT_GT(excluded_metrics->trail_px, limits.trail_px);
        EXPECT_GT(excluded_metrics->max_error, limits.max_error);
        EXPECT_FALSE(excluded_metrics->within(limits));
    }
}

TEST(ParticleMotionGl, StationaryParticleIsExactZeroAcrossHaltonJitterWrap) {
    luminumbra_shieldrt::HiddenGlContext context("particle-motion-jitter");
    ASSERT_TRUE(context.ready()) << context.error();

    ParticleMotionRig rig(kBurstWidth, kBurstHeight);
    ASSERT_TRUE(rig.pass.shader() && rig.pass.shader()->IsValid());
    ASSERT_TRUE(rig.pass.geometry_shader() && rig.pass.geometry_shader()->IsValid());

    const Luminumbra::TestSupport::ScopedTempFile stationary_file("stationary-particle-", ".json");
    WriteBurstEmitterJson(stationary_file.Path(), glm::vec3(0.0f), 3.0f);

    const glm::mat4 vp = rig.UnjitteredViewProj();
    const ParticlePass::CallerState caller{.cull_enabled = GL_FALSE};
    const auto center_idx =
        static_cast<std::size_t>((kBurstHeight / 2) * kBurstWidth + (kBurstWidth / 2));

    for (const bool geometry_expanded : {false, true}) {
        SCOPED_TRACE(geometry_expanded ? "geometry_expanded" : "billboard_strip");
        rig.pass.clear_emitters();
        rig.pass.set_geometry_expansion(geometry_expanded);
        const std::uint32_t id =
            rig.pass.add_emitter(stationary_file.Path(), glm::vec3(0.0f, 0.0f, kBurstPlaneZ));
        ASSERT_NE(id, ParticlePass::kInvalidEmitter);
        rig.pass.rebuild_emitter_descriptors(2454u, 1u);

        for (unsigned frame = 0; frame <= Motion::kJitterPeriod; ++frame) {
            rig.pass.update(kBurstDt);
            if (frame == 0) {
                rig.pass.set_emitter_spawn_scale(id, 0.0f);
            }
            rig.ClearTargets();
            const glm::dvec2 jitter_px = Motion::JitterPixels(frame);
            rig.ctx.motion_vectors = RenderProbe::Texture(rig.ctx, "motion_vectors", rig.motion);
            rig.ctx.prev_view_proj = vp;
            rig.ctx.prev_view_proj_valid = frame > 0;
            rig.ctx.taau_jitter_ndc =
                glm::vec2(static_cast<float>(-jitter_px.x * 2.0 / kBurstWidth),
                          static_cast<float>(jitter_px.y * 2.0 / kBurstHeight));
            ASSERT_EQ(rig.pass.execute(rig.ctx, rig.camera, caller), 1u);
            const auto motion = rig.ReadMotionTopDown();
            EXPECT_EQ(motion[center_idx], glm::vec2(0.0f, 0.0f)) << "jitter frame " << frame;
        }
    }

    // Negative control: a moving particle under jitter emits non-zero exact displacement.
    const Luminumbra::TestSupport::ScopedTempFile moving_file("moving-jitter-", ".json");
    WriteBurstEmitterJson(
        moving_file.Path(), glm::vec3(2.0f / kBurstDt, -1.0f / kBurstDt, 0.0f), 3.0f);
    rig.pass.clear_emitters();
    rig.pass.set_geometry_expansion(false);
    const std::uint32_t moving_id =
        rig.pass.add_emitter(moving_file.Path(), glm::vec3(-2.0f, 1.0f, kBurstPlaneZ));
    ASSERT_NE(moving_id, ParticlePass::kInvalidEmitter);
    rig.pass.rebuild_emitter_descriptors(2454u, 2u);
    rig.pass.update(kBurstDt);
    rig.pass.set_emitter_spawn_scale(moving_id, 0.0f);
    rig.pass.update(kBurstDt);
    rig.ClearTargets();
    const glm::dvec2 jitter_px = Motion::JitterPixels(5);
    rig.ctx.motion_vectors = RenderProbe::Texture(rig.ctx, "motion_vectors", rig.motion);
    rig.ctx.prev_view_proj = vp;
    rig.ctx.prev_view_proj_valid = true;
    rig.ctx.taau_jitter_ndc = glm::vec2(static_cast<float>(-jitter_px.x * 2.0 / kBurstWidth),
                                        static_cast<float>(jitter_px.y * 2.0 / kBurstHeight));
    ASSERT_EQ(rig.pass.execute(rig.ctx, rig.camera, caller), 1u);
    const auto moving_motion = rig.ReadMotionTopDown();
    const auto moved_idx =
        static_cast<std::size_t>((kBurstHeight / 2 + 1) * kBurstWidth + (kBurstWidth / 2 + 2));
    EXPECT_NEAR(moving_motion[moved_idx].x, -2.0f, kMotionTolerancePx);
    EXPECT_NEAR(moving_motion[moved_idx].y, -1.0f, kMotionTolerancePx);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(ParticleMotionGl, ParticleHistoryAllocationCounterAndHeapStayFlatAcrossFrames) {
    luminumbra_shieldrt::HiddenGlContext context("particle-motion-budget");
    ASSERT_TRUE(context.ready()) << context.error();

    ParticleMotionRig rig(kBurstWidth, kBurstHeight);
    ASSERT_TRUE(rig.pass.shader() && rig.pass.shader()->IsValid());
    const std::uint64_t baseline_gpu_allocs = rig.pass.history_allocations();
    EXPECT_EQ(baseline_gpu_allocs, ParticlePass::kRingFrames);
    EXPECT_EQ(rig.pass.history_storage_bytes(),
              ParticlePass::kRingFrames * ParticlePass::kMaxInstances *
                  sizeof(ParticlePass::HistoryRecord));

    const Luminumbra::TestSupport::ScopedTempFile emitter_file("budget-particle-", ".json");
    WriteBurstEmitterJson(emitter_file.Path(), glm::vec3(1.0f / kBurstDt, 0.0f, 0.0f), 1.0f);
    ASSERT_NE(rig.pass.add_emitter(emitter_file.Path(), glm::vec3(0.0f, 0.0f, kBurstPlaneZ)),
              ParticlePass::kInvalidEmitter);
    rig.pass.rebuild_emitter_descriptors(2454u, 3u);

    const glm::mat4 vp = rig.UnjitteredViewProj();
    const ParticlePass::CallerState caller{.cull_enabled = GL_FALSE};
    for (int frame = 0; frame < 16; ++frame) {
        std::size_t heap_allocs = 0;
        {
            const Luminumbra::TestSupport::AllocationScope allocations;
            rig.pass.update(kBurstDt);
            heap_allocs = allocations.calls();
        }
        EXPECT_EQ(heap_allocs, 0u) << "frame " << frame;
        EXPECT_EQ(rig.pass.history_allocations(), baseline_gpu_allocs) << "frame " << frame;
        EXPECT_EQ(rig.pass.history_storage_bytes(), Rhi::ParticleBuffers::kTotalHistoryBytes);

        rig.ClearTargets();
        rig.ctx.motion_vectors = RenderProbe::Texture(rig.ctx, "motion_vectors", rig.motion);
        rig.ctx.prev_view_proj = vp;
        rig.ctx.prev_view_proj_valid = frame > 0;
        ASSERT_GT(rig.pass.execute(rig.ctx, rig.camera, caller), 0u);
        EXPECT_EQ(rig.pass.history_allocations(), baseline_gpu_allocs) << "frame " << frame;
    }

    // Negative controls: both allocation probes observe real allocations.
    std::size_t probe_allocs = 0;
    {
        const Luminumbra::TestSupport::AllocationScope allocations;
        ::operator delete(::operator new(32));
        probe_allocs = allocations.calls();
    }
    EXPECT_GT(probe_allocs, 0u);

    rig.pass.init_buffers();
    EXPECT_EQ(rig.pass.history_allocations(), baseline_gpu_allocs + ParticlePass::kRingFrames);
    rig.pass.destroy_buffers();
    EXPECT_EQ(rig.pass.history_storage_bytes(), 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(ParticleMotionGl, ParticleDrawRefusesInvalidMotionTargetBeforeBinding) {
    luminumbra_shieldrt::HiddenGlContext context("particle-motion-refusal");
    ASSERT_TRUE(context.ready()) << context.error();

    ParticleMotionRig rig(kBurstWidth, kBurstHeight);
    ASSERT_TRUE(rig.pass.shader() && rig.pass.shader()->IsValid());
    const Luminumbra::TestSupport::ScopedTempFile emitter_file("refusal-particle-", ".json");
    WriteBurstEmitterJson(emitter_file.Path(), glm::vec3(0.0f), 1.0f);
    ASSERT_NE(rig.pass.add_emitter(emitter_file.Path(), glm::vec3(0.0f, 0.0f, kBurstPlaneZ)),
              ParticlePass::kInvalidEmitter);
    rig.pass.rebuild_emitter_descriptors(2454u, 4u);
    rig.pass.update(kBurstDt);
    ASSERT_EQ(rig.pass.frame_instance_count(), 1u);

    GLuint wrong_format = 0;
    GLuint wrong_extent = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &wrong_format);
    glTextureStorage2D(wrong_format, 1, GL_RGBA16F, kBurstWidth, kBurstHeight);
    glCreateTextures(GL_TEXTURE_2D, 1, &wrong_extent);
    glTextureStorage2D(wrong_extent, 1, GL_RG16F, kBurstWidth + 1, kBurstHeight);

    const auto check_refused = [&](TextureHandle bad_motion) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glUseProgram(0);
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_CULL_FACE);
        rig.ctx.motion_vectors = bad_motion;
        rig.ctx.prev_view_proj = rig.UnjitteredViewProj();
        rig.ctx.prev_view_proj_valid = true;
        const ParticlePass::CallerState caller{.cull_enabled = GL_TRUE};
        EXPECT_EQ(rig.pass.execute(rig.ctx, rig.camera, caller), 0u);
        GLint bound_fbo = -1;
        GLint bound_program = -1;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &bound_fbo);
        glGetIntegerv(GL_CURRENT_PROGRAM, &bound_program);
        EXPECT_EQ(bound_fbo, 0);
        EXPECT_EQ(bound_program, 0);
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };

    check_refused(RenderProbe::Texture(rig.ctx, "motion_vectors", wrong_format));
    check_refused(RenderProbe::Texture(rig.ctx, "motion_vectors", wrong_extent));
    check_refused(RenderProbe::Texture(rig.ctx, "motion_vectors", rig.color));
    check_refused(RenderProbe::Texture(rig.ctx, "motion_vectors", rig.sampled_depth));

    glDeleteTextures(1, &wrong_format);
    glDeleteTextures(1, &wrong_extent);
}

// Unshadowed sunlit ground 40 m behind the particles. The dust shading scales
// the scene behind it, so it draws nothing over a black or empty target.
struct SunlitBackdrop {
    std::array<GLuint, 3> textures{}; // shadow cascades, normal, albedo
    std::vector<glm::mat4> light_matrices =
        std::vector<glm::mat4>(4, glm::scale(glm::mat4(1.0f), glm::vec3(0.005f)));

    explicit SunlitBackdrop(ParticleMotionRig& rig) {
        const float lit = 1.0f;
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &textures[0]);
        glTextureStorage3D(textures[0], 1, GL_DEPTH_COMPONENT32F, 1, 1, 4);
        glClearTexImage(textures[0], 0, GL_DEPTH_COMPONENT, GL_FLOAT, &lit);
        // View-space up in the octahedral encoding, then a mid-tone surface.
        constexpr std::array<std::array<float, 4>, 2> kSurface{
            {{0.5f, 1.0f, 0.0f, 0.0f}, {0.4f, 0.4f, 0.4f, 1.0f}}};
        for (std::size_t i = 0; i < kSurface.size(); ++i) {
            glCreateTextures(GL_TEXTURE_2D, 1, &textures[i + 1]);
            glTextureStorage2D(textures[i + 1], 1, GL_RGBA16F, rig.width, rig.height);
            glClearTexImage(textures[i + 1], 0, GL_RGBA, GL_FLOAT, kSurface[i].data());
        }
        auto& ctx = rig.ctx;
        ctx.shadow_depth_array =
            RenderProbe::Array(rig.registry, "shadow_depth_array", textures[0]);
        ctx.gbuffer_normal = RenderProbe::Texture(ctx, "gbuffer_normal", textures[1]);
        ctx.gbuffer_albedo = RenderProbe::Texture(ctx, "gbuffer_albedo", textures[2]);
        ctx.light_space_matrices = &light_matrices;
        ctx.cascade_splits = {100.0f, 200.0f, 300.0f, 400.0f};
        ctx.gbuffer_inverse_projection =
            glm::inverse(rig.UnjitteredViewProj() * glm::inverse(rig.camera.GetViewMatrix()));
    }
    SunlitBackdrop(const SunlitBackdrop&) = delete;
    SunlitBackdrop& operator=(const SunlitBackdrop&) = delete;
    ~SunlitBackdrop() {
        glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
    }

    void Clear(const ParticleMotionRig& rig) const {
        constexpr std::array<float, 4> kGrey{0.5f, 0.5f, 0.5f, 1.0f};
        const float near_m = rig.camera.GetNearPlane();
        const float far_m = rig.camera.GetFarPlane();
        const float ground_depth = (near_m * far_m / 40.0f - near_m) / (far_m - near_m);
        glClearTexImage(rig.color, 0, GL_RGBA, GL_FLOAT, kGrey.data());
        glClearTexImage(rig.sampled_depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &ground_depth);
    }
};

struct FixedStepRun {
    std::uint64_t descriptors = 0;
    std::uint64_t pixels = 0;
};

// 120 fixed steps of ambient motes, waterfall spray and the hosted effect.
FixedStepRun RunFixedStepFrames(std::uint64_t world_seed, bool heat_shimmer) {
    constexpr int kWidth = 160;
    constexpr int kHeight = 96;
    ParticleMotionRig rig(kWidth, kHeight);
    rig.camera.Position = {0.0f, 1.0f, 0.0f};
    const SunlitBackdrop backdrop(rig);
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    rig.pass.add_waterfall_spray(
        root / "data/common/particles/waterfall_spray.json", {0.0f, 0.0f, -10.0f}, 6.0f, 3.0f);
    Luminumbra::Rendering::EffectHost host;
    FixedStepRun run{Luminumbra::Core::kFnv1a64StandardBasis,
                     Luminumbra::Core::kFnv1a64StandardBasis};
    std::vector<std::uint16_t> pixels(static_cast<std::size_t>(kWidth * kHeight) * 4u);
    for (int frame = 0; frame < 120; ++frame) {
        rig.pass.update_ambient_motes(root, rig.camera.Position);
        host.update(rig.pass,
                    {.heat_shimmer = heat_shimmer,
                     .world_seed = world_seed,
                     .time_s = frame / 30.0,
                     .camera = rig.camera.Position,
                     .ground_warmth = 1.0f},
                    [](float, float) { return 0.0f; });
        rig.pass.rebuild_emitter_descriptors(world_seed, static_cast<std::uint64_t>(frame));
        rig.pass.update(1.0f / 30.0f);
        rig.ClearTargets();
        backdrop.Clear(rig);
        EXPECT_GT(rig.pass.execute(rig.ctx, rig.camera), 0u);
        glGetTextureImage(rig.color,
                          0,
                          GL_RGBA,
                          GL_HALF_FLOAT,
                          static_cast<GLsizei>(pixels.size() * sizeof(std::uint16_t)),
                          pixels.data());
        const std::uint64_t descriptors = rig.pass.emitter_descriptor_hash();
        run.descriptors =
            Luminumbra::Core::Fnv1a64(&descriptors, sizeof(descriptors), run.descriptors);
        run.pixels = Luminumbra::Core::Fnv1a64(
            pixels.data(), pixels.size() * sizeof(std::uint16_t), run.pixels);
    }
    return run;
}

TEST(ParticleMotionGl, FixedStepFramesRepeatPixelForPixelForAWorldSeed) {
    luminumbra_shieldrt::HiddenGlContext context("particle-fixed-step");
    ASSERT_TRUE(context.ready()) << context.error();

    const FixedStepRun first = RunFixedStepFrames(77u, true);
    const FixedStepRun second = RunFixedStepFrames(77u, true);
    EXPECT_EQ(first.descriptors, second.descriptors);
    EXPECT_EQ(first.pixels, second.pixels);

    const FixedStepRun other_seed = RunFixedStepFrames(78u, true);
    EXPECT_NE(first.descriptors, other_seed.descriptors);
    EXPECT_NE(first.pixels, other_seed.pixels);

    // The hosted effect is visible, not only submitted.
    EXPECT_NE(first.pixels, RunFixedStepFrames(77u, false).pixels);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

// D3D12 fetches an attribute only from a 32-bit boundary and has no three-component
// 8-bit or 16-bit format. A layered driver converts the whole buffer for each draw
// when any enabled attribute breaks either rule (issue 2935).
TEST(ParticleLayout, EveryAttributeIsFetchedWithoutDriverConversion) {
    luminumbra_shieldrt::HiddenGlContext context("particle-layout");
    ASSERT_TRUE(context.ready()) << context.error();
    ParticlePass pass;
    pass.init_buffers();
    ASSERT_NE(pass.vao(), 0u);
    glBindVertexArray(pass.vao());
    GLint limit = 0;
    GLint checked = 0;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &limit);
    for (GLuint i = 0; i < static_cast<GLuint>(limit); ++i) {
        const auto get = [i](GLenum name) {
            GLint value = 0;
            glGetVertexAttribiv(i, name, &value);
            return value;
        };
        if (get(GL_VERTEX_ATTRIB_ARRAY_ENABLED) == 0) {
            continue;
        }
        SCOPED_TRACE(i);
        ++checked;
        const auto slot = static_cast<GLuint>(get(GL_VERTEX_ATTRIB_BINDING));
        GLint64 start = 0;
        GLint stride = 0;
        glGetInteger64i_v(GL_VERTEX_BINDING_OFFSET, slot, &start);
        glGetIntegeri_v(GL_VERTEX_BINDING_STRIDE, slot, &stride);
        EXPECT_EQ((start + get(GL_VERTEX_ATTRIB_RELATIVE_OFFSET)) % 4, 0);
        EXPECT_EQ(stride % 4, 0);
        const auto type = static_cast<GLenum>(get(GL_VERTEX_ATTRIB_ARRAY_TYPE));
        const bool words = type == GL_FLOAT || type == GL_INT || type == GL_UNSIGNED_INT;
        EXPECT_TRUE(words || get(GL_VERTEX_ATTRIB_ARRAY_SIZE) != 3);
    }
    EXPECT_EQ(checked, 5); // position, size, colour, packed word, history
    glBindVertexArray(0);
    pass.destroy_buffers();
}

// The shipped unpacking against the fixed-function conversion it replaced.
TEST(ParticleLayout, PackedWordDecodesLikeSeparateAttributes) {
    luminumbra_shieldrt::HiddenGlContext context("particle-unpack");
    ASSERT_TRUE(context.ready()) << context.error();
    std::ostringstream text;
    text << std::ifstream(LUMINUMBRA_SOURCE_ROOT "/res/shaders/magical_particles.vert").rdbuf();
    const std::string shipped = text.str();
    const auto begin = shipped.find("void unpackTail(");
    ASSERT_NE(begin, std::string::npos);
    const std::string unpack = shipped.substr(begin, shipped.find("\n}\n", begin) + 3 - begin);
    const std::string source = "#version 450 core\n"
                               "layout (location = 0) in uint word;\n"
                               "layout (location = 1) in uint layer;\n"
                               "layout (location = 2) in float rotation;\n"
                               "layout (location = 3) in float streak;\n"
                               "layout (location = 4) in int code;\n"
                               "out vec4 delta;\n" +
                               unpack + R"GLSL(
void main() {
    uint l; int c; float s;
    unpackTail(word, l, c, s);
    delta = vec4(l == layer ? 0.0 : 1.0, c == code ? 0.0 : 1.0,
                 abs(s - streak), abs(max(float(c) / 127.0, -1.0) - rotation));
}
)GLSL";
    const GLuint shader = glCreateShader(GL_VERTEX_SHADER);
    const char* const code = source.c_str();
    glShaderSource(shader, 1, &code, nullptr);
    glCompileShader(shader);
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    const char* const varying = "delta";
    glTransformFeedbackVaryings(program, 1, &varying, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_NE(linked, 0) << source;

    std::vector<Rhi::ParticleInstance> records(256);
    for (std::size_t i = 0; i < records.size(); ++i) {
        records[i].atlas_layer = static_cast<std::uint16_t>(i * 257u);
        records[i].rotation = static_cast<std::int8_t>(static_cast<int>(i) - 128);
        records[i].streak = static_cast<std::uint8_t>(255u - i);
    }
    std::vector<glm::vec4> deltas(records.size(), glm::vec4(9.0f));
    GLuint vao = 0;
    std::array<GLuint, 2> buffers{};
    glCreateVertexArrays(1, &vao);
    glCreateBuffers(2, buffers.data());
    glNamedBufferStorage(buffers[0],
                         static_cast<GLsizeiptr>(records.size() * sizeof(records[0])),
                         records.data(),
                         0);
    glNamedBufferStorage(
        buffers[1], static_cast<GLsizeiptr>(deltas.size() * sizeof(deltas[0])), deltas.data(), 0);
    glVertexArrayVertexBuffer(vao, 0, buffers[0], 0, sizeof(records[0]));
    glVertexArrayAttribIFormat(vao, 0, 1, GL_UNSIGNED_INT, 20);
    glVertexArrayAttribIFormat(vao, 1, 1, GL_UNSIGNED_SHORT, 20);
    glVertexArrayAttribFormat(vao, 2, 1, GL_BYTE, GL_TRUE, 22);
    glVertexArrayAttribFormat(vao, 3, 1, GL_UNSIGNED_BYTE, GL_TRUE, 23);
    glVertexArrayAttribIFormat(vao, 4, 1, GL_BYTE, 22);
    for (GLuint i = 0; i < 5; ++i) {
        glVertexArrayAttribBinding(vao, i, 0);
        glEnableVertexArrayAttrib(vao, i);
    }
    glBindVertexArray(vao);
    glUseProgram(program);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffers[1]);
    glEnable(GL_RASTERIZER_DISCARD);
    glBeginTransformFeedback(GL_POINTS);
    glDrawArrays(GL_POINTS, 0, static_cast<GLsizei>(records.size()));
    glEndTransformFeedback();
    glDisable(GL_RASTERIZER_DISCARD);
    glGetNamedBufferSubData(
        buffers[1], 0, static_cast<GLsizeiptr>(deltas.size() * sizeof(deltas[0])), deltas.data());
    for (std::size_t i = 0; i < deltas.size(); ++i) {
        EXPECT_EQ(deltas[i].x, 0.0f) << i;
        EXPECT_EQ(deltas[i].y, 0.0f) << i;
        EXPECT_LE(deltas[i].z, 1.0e-6f) << i;
        EXPECT_LE(deltas[i].w, 1.0e-6f) << i;
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glUseProgram(0);
    glBindVertexArray(0);
    glDeleteBuffers(2, buffers.data());
    glDeleteVertexArrays(1, &vao);
    glDeleteProgram(program);
    glDeleteShader(shader);
}

std::filesystem::path ParticleFiles() {
    return std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/particles";
}

// The shipped catalogue around a fixed camera, driven as the game drives it.
struct Catalogue {
    ParticleMotionRig& rig;
    Luminumbra::Rendering::EffectHost host;
    Luminumbra::Rendering::EffectAnchorSet anchors;

    explicit Catalogue(ParticleMotionRig& target)
        : rig(target) {}

    void step(int frame, std::uint64_t world_seed, float rain, float snow) {
        using Luminumbra::Rendering::EffectSource;
        const glm::vec3 camera = rig.camera.Position;
        rig.pass.update_ambient_motes(LUMINUMBRA_SOURCE_ROOT, camera);
        rig.pass.set_precipitation(ParticleFiles(), camera, rain, snow);
        Luminumbra::Rendering::EffectHostFrame input;
        input.heat_shimmer = true;
        input.world_seed = world_seed;
        input.time_s = frame / 30.0;
        input.camera = camera;
        input.ground_warmth = 1.0f;
        host.update(rig.pass, input, [](float, float) { return 0.0f; });
        rig.pass.follow_rain_ground(camera, [](int, int) { return 0.0f; });
        std::uint64_t parent = 0;
        for (const char* file :
             {"landmark_motes.json", "biome_pollen.json", "biome_dust.json", "biome_frost.json"}) {
            Luminumbra::Rendering::EffectAnchor anchor;
            anchor.source = parent == 0 ? EffectSource::Landmark : EffectSource::Biome;
            anchor.position = parent == 0 ? glm::vec3(1.0f, 1.0f, -6.0f) : camera;
            anchor.parent = parent++;
            anchor.emitter = file;
            anchors.offer(anchor);
        }
        anchors.offer({.source = EffectSource::CaveDressing,
                       .parent = 41,
                       .emitter = "landmark_motes.json",
                       .position = {0, 2, -6},
                       .strength = 0.35f});
        if (frame < 100) {
            anchors.offer({.source = EffectSource::Wildlife,
                           .parent = 42,
                           .emitter = "ground_dust.json",
                           .position = {-1.f + frame * 0.02f, 0.1f, -4.f}});
        }
        rig.pass.bind_effect_anchors(ParticleFiles(), anchors.select(camera));
        rig.pass.rebuild_emitter_descriptors(world_seed, static_cast<std::uint64_t>(frame));
        rig.pass.update(1.0f / 30.0f);
    }
};

float Luminance(const glm::vec4& c) {
    return glm::dot(glm::vec3(c), glm::vec3(0.2126f, 0.7152f, 0.0722f));
}

// Draws the current particles over grey columns `band` pixels wide.
std::vector<glm::vec4>
DrawOver(ParticleMotionRig& rig, const SunlitBackdrop& backdrop, float even, float odd, int band) {
    backdrop.Clear(rig);
    std::vector<glm::vec4> pixels(static_cast<std::size_t>(rig.width * rig.height));
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        const int column = static_cast<int>(i) % rig.width / band;
        pixels[i] = glm::vec4(glm::vec3(column % 2 == 0 ? even : odd), 1.0f);
    }
    glTextureSubImage2D(
        rig.color, 0, 0, 0, rig.width, rig.height, GL_RGBA, GL_FLOAT, pixels.data());
    EXPECT_GT(rig.pass.execute(rig.ctx, rig.camera), 0u);
    glGetTextureImage(rig.color,
                      0,
                      GL_RGBA,
                      GL_FLOAT,
                      static_cast<GLsizei>(pixels.size() * sizeof(glm::vec4)),
                      pixels.data());
    return pixels;
}

void SetNight(ParticleMotionRig& rig) {
    rig.ctx.sky_ambient_color = glm::vec3(0.02f, 0.025f, 0.04f);
    rig.ctx.sun.intensity = 0.0f;
}

TEST(ParticleMotionGl, FullCatalogueRepeatsPixelForPixel) {
    luminumbra_shieldrt::HiddenGlContext context("particle-catalogue");
    ASSERT_TRUE(context.ready()) << context.error();
    const std::string renderer(reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    const std::string version(reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    std::printf("Particle renderer %s / %s\n", renderer.c_str(), version.c_str());
    if (std::getenv("LUM_REQUIRE_LLVMPIPE")) {
        ASSERT_TRUE(renderer.starts_with("llvmpipe"));
    }
    if (const auto* pin = std::getenv("LUM_PARTICLE_RENDERER")) {
        ASSERT_EQ(renderer + " / " + version, pin);
    }
    struct Frame {
        std::uint64_t descriptors, instances, pixels;
        std::size_t bound, retired; // the anchors the pass holds, and those it released this frame
        bool operator==(const Frame&) const = default;
    };
    const auto run = [](std::uint64_t world_seed) {
        ParticleMotionRig rig(160, 96);
        rig.camera.Position = {0.0f, 1.7f, 0.0f};
        const SunlitBackdrop backdrop(rig);
        rig.pass.add_waterfall_spray(
            ParticleFiles() / "waterfall_spray.json", {0.0f, 0.0f, -10.0f}, 6.0f, 3.0f);
        Catalogue catalogue(rig);
        std::vector<Frame> frames;
        std::vector<ParticlePass::InstanceRecord> records;
        for (int frame = 0; frame < 120; ++frame) {
            const bool rain = frame < 80;
            catalogue.step(frame, world_seed, rain ? 1.0f : 0.0f, rain ? 0.0f : 1.0f);
            const auto pixels = DrawOver(rig, backdrop, 0.5f, 0.5f, 1);
            records.resize(rig.pass.frame_instance_count());
            EXPECT_FALSE(records.empty()) << frame;
            const auto bytes = records.size() * sizeof(ParticlePass::InstanceRecord);
            glGetNamedBufferSubData(rig.pass.instance_buffer(static_cast<std::size_t>(frame + 1)),
                                    0,
                                    static_cast<GLsizeiptr>(bytes),
                                    records.data());
            constexpr auto basis = Luminumbra::Core::kFnv1a64StandardBasis;
            frames.push_back(
                {rig.pass.emitter_descriptor_hash(),
                 Luminumbra::Core::Fnv1a64(records.data(), bytes, basis),
                 Luminumbra::Core::Fnv1a64(pixels.data(), pixels.size() * sizeof(glm::vec4), basis),
                 rig.pass.anchor_stats().bound,
                 rig.pass.anchor_stats().retired});
            EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR)) << frame;
        }
        return frames;
    };
    const auto first = run(77u);
    const auto second = run(77u);
    const auto other = run(78u);
    ASSERT_EQ(first.size(), 120u);
    ASSERT_EQ(first.size(), second.size());
    ASSERT_EQ(first.size(), other.size());
    // The walker's dust stops being offered at frame 100. The descriptor projection ignores
    // anchor binding, so the transition is asserted on the binding itself.
    for (std::size_t i = 1; i < first.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(first.at(i).retired, i == 100 ? 1u : 0u);
        EXPECT_EQ(first.at(i).bound, first.at(1).bound - (i >= 100 ? 1u : 0u));
    }
    for (std::size_t i = 0; i < first.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(first.at(i), second.at(i));
        if (std::getenv("LUM_REQUIRE_LLVMPIPE")) {
            const auto& frame = first.at(i);
            std::printf("Particle frame %zu %016llx %016llx %016llx\n",
                        i,
                        static_cast<unsigned long long>(frame.descriptors),
                        static_cast<unsigned long long>(frame.instances),
                        static_cast<unsigned long long>(frame.pixels));
        }
    }
    EXPECT_NE(first.back().descriptors, other.back().descriptors);
    EXPECT_NE(first.back().instances, other.back().instances);
    EXPECT_NE(first.back().pixels, other.back().pixels);
}

TEST(ParticleMotionGl, PassingTheDustAndSprayKeepsTheRouteVisible) {
    luminumbra_shieldrt::HiddenGlContext context("particle-route");
    ASSERT_TRUE(context.ready()) << context.error();
    ParticleMotionRig rig(160, 96);
    const SunlitBackdrop backdrop(rig);
    Catalogue catalogue(rig);
    rig.pass.add_waterfall_spray(
        ParticleFiles() / "waterfall_spray.json", {1.0f, 0.0f, -8.0f}, 6.0f, 3.0f);
    std::size_t peak = 0;
    std::size_t visible = 0;
    for (int frame = 0; frame < 120; ++frame) {
        rig.camera.Position = {0.f, 1.7f, 2.f - frame / 15.f};
        if (frame == 60)
            SetNight(rig);
        catalogue.step(frame, 77u, 0, 0);
        if (frame < 15 && rig.pass.frame_instance_count() == 0)
            continue;
        ASSERT_GT(rig.pass.frame_instance_count(), 0u) << frame;
        const auto dark = DrawOver(rig, backdrop, 0, 0, 1);
        const auto bright = DrawOver(rig, backdrop, 1, 1, 1);
        std::size_t covered = 0;
        for (std::size_t i = 0; i < dark.size(); ++i) {
            covered += bright[i].g - dark[i].g <= 0.5f ? 1u : 0u;
            visible += Luminance(dark[i]) > 1e-3f ? 1u : 0u;
        }
        EXPECT_LE(covered * 20u, dark.size()) << frame;
        peak = std::max(peak, covered);
    }
    EXPECT_GT(visible, 0u);
    std::printf("Particle route peak %zu of %d pixels\n", peak, rig.width * rig.height);
}

TEST(ParticleMotionGl, CatalogueTimingSamples) {
    if (!std::getenv("LUM_PARTICLE_TIMING")) {
        GTEST_SKIP() << "Opt in on the measurement GPU";
    }
    luminumbra_shieldrt::HiddenGlContext context("particle-timing");
    ASSERT_TRUE(context.ready()) << context.error();
    ParticleMotionRig rig(160, 96);
    rig.camera.Position = {0.0f, 1.7f, 0.0f};
    const SunlitBackdrop backdrop(rig);
    Catalogue catalogue(rig);
    rig.pass.add_waterfall_spray(
        ParticleFiles() / "waterfall_spray.json", {0.0f, 0.0f, -10.0f}, 6.0f, 3.0f);
    GLuint query = 0;
    glGenQueries(1, &query);
    std::vector<double> cpu, gpu;
    using Clock = std::chrono::steady_clock;
    for (int i = 0; i < 660; ++i) {
        backdrop.Clear(rig);
        const int frame = i % 120;
        const auto start = Clock::now();
        catalogue.step(frame, 77u, frame < 80 ? 1.f : 0.f, frame < 80 ? 0.f : 1.f);
        const auto end = Clock::now();
        glBeginQuery(GL_TIME_ELAPSED, query);
        const auto count = rig.pass.execute(rig.ctx, rig.camera);
        glEndQuery(GL_TIME_ELAPSED);
        GLuint64 ns = 0;
        glGetQueryObjectui64v(query, GL_QUERY_RESULT, &ns);
        ASSERT_GT(count, 0u);
        ASSERT_GT(ns, 0u);
        if (i >= 60) {
            cpu.push_back(std::chrono::duration<double, std::milli>(end - start).count());
            gpu.push_back(static_cast<double>(ns) / 1e6);
        }
    }
    glDeleteQueries(1, &query);
    ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    std::ranges::sort(cpu);
    std::ranges::sort(gpu);
    std::printf("Particle p95 CPU %.6f ms, GPU %.6f ms\n", cpu.at(569), gpu.at(569));
    EXPECT_LE(cpu.at(569), 0.2);
    EXPECT_LE(gpu.at(569), 0.5);
}

// The dry catalogue at eye height hides at most 5% of the view. At night it
// neither flattens the contrast of the scene nor clips it.
TEST(ParticleMotionGl, DryCatalogueKeepsTheViewClearByDayAndNight) {
    luminumbra_shieldrt::HiddenGlContext context("particle-coverage");
    ASSERT_TRUE(context.ready()) << context.error();
    constexpr int kBand = 8;
    ParticleMotionRig rig(320, 184);
    rig.camera.Position = {0.0f, 1.7f, 0.0f};
    const SunlitBackdrop backdrop(rig);
    Catalogue catalogue(rig);
    for (int frame = 0; frame < 300; ++frame) {
        catalogue.step(frame, 77u, 0.0f, 0.0f);
    }
    const auto check_coverage = [&](const char* when) {
        // What still shows of the scene is the difference it makes to the image.
        const auto dark = DrawOver(rig, backdrop, 0.0f, 0.0f, 1);
        const auto bright = DrawOver(rig, backdrop, 1.0f, 1.0f, 1);
        std::size_t covered = 0;
        for (std::size_t i = 0; i < dark.size(); ++i) {
            covered += bright[i].g - dark[i].g <= 0.5f ? 1u : 0u;
        }
        EXPECT_LE(covered * 20u, dark.size()) << when;
    };
    check_coverage("day");
    SetNight(rig);
    check_coverage("night");

    // Steps marked by a 2:1 luminance difference must keep at least 1.5:1.
    const auto night = DrawOver(rig, backdrop, 0.04f, 0.08f, kBand);
    std::size_t pairs = 0;
    std::size_t readable = 0;
    std::size_t clipped = 0;
    std::size_t changed = 0;
    for (int y = 0; y < rig.height; ++y) {
        for (int x = 0; x < rig.width; ++x) {
            const auto& here = night[static_cast<std::size_t>(y * rig.width + x)];
            clipped += std::max({here.r, here.g, here.b}) >= 1.0f ? 1u : 0u;
            const float authored = x / kBand % 2 == 0 ? 0.04f : 0.08f;
            changed += std::abs(Luminance(here) - authored) > 1.0e-3f ? 1u : 0u;
            if (x % kBand == kBand - 1 && x + 1 < rig.width) {
                const float a = Luminance(here);
                const float b = Luminance(night[static_cast<std::size_t>(y * rig.width + x + 1)]);
                ++pairs;
                readable += std::max(a, b) >= 1.5f * std::min(a, b) ? 1u : 0u;
            }
        }
    }
    EXPECT_GT(changed, 0u); // The effects are in view.
    EXPECT_GE(readable * 100u, pairs * 95u);
    EXPECT_LT(clipped * 100u, night.size());
}

TEST(ParticleMotionGl, RainSplashIsDimAtNightAndPaleByDay) {
    luminumbra_shieldrt::HiddenGlContext context("particle-night-splash");
    ASSERT_TRUE(context.ready()) << context.error();
    ParticleMotionRig rig(160, 96);
    rig.camera.Position = {0.0f, 1.7f, 0.0f};
    const SunlitBackdrop backdrop(rig);
    // The shipped splash as one large, still sprite in front of the camera.
    auto doc = nlohmann::json::parse(std::ifstream(ParticleFiles() / "precip_splash.json"));
    ASSERT_GT(doc.at("atlas_layer").get<int>(), 3);
    const auto zero = nlohmann::json::array({0.0f, 0.0f, 0.0f});
    doc["spawn_rate"] = 30.0f;
    doc["lifetime"] = 10.0f;
    doc["origin"] = zero;
    doc["origin_extent"] = zero;
    doc["base_velocity"] = zero;
    doc["velocity_jitter"] = 0.0f;
    doc["size_curve"] = nlohmann::json::array({3.0f, 3.0f, 3.0f, 3.0f, 3.0f});
    doc["color_a_curve"] = nlohmann::json::array({1.0f, 1.0f, 1.0f, 1.0f, 1.0f});
    const auto path = Luminumbra::TestSupport::UniqueTempFilePath("night_splash", ".json");
    std::ofstream(path) << doc.dump();
    ASSERT_NE(rig.pass.add_emitter(path, {0.0f, 1.7f, -6.0f}), ParticlePass::kInvalidEmitter);
    rig.pass.update(1.0f / 30.0f);
    rig.pass.update(1.0f / 30.0f);

    const auto peak = [&] {
        float value = 0.0f;
        for (const auto& pixel : DrawOver(rig, backdrop, 0.0f, 0.0f, 1)) {
            value = std::max(value, Luminance(pixel));
        }
        return value;
    };
    const float day = peak();
    EXPECT_GT(day, 0.3f);
    SetNight(rig);
    EXPECT_LT(peak(), 0.1f * day);
    std::filesystem::remove_all(path.parent_path());
}

} // namespace
