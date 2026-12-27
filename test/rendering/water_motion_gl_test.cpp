#include "../performance/shieldrt_gl_harness.h"
#include "core/PresentationClock.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/GhostingMetrics.h"
#include "luminumbra_client/rendering/MotionFixtures.h"
#include "luminumbra_client/rendering/MotionVectors.h"
#include "luminumbra_client/rendering/RenderPipeline.h"
#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_client/rendering/WaterMotion.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"
#include "luminumbra_client/rendering/passes/LightingPass.h"
#include "luminumbra_client/rendering/passes/TaauPass.h"
#include "luminumbra_client/rendering/passes/WaterPass.h"
#include "luminumbra_client/rendering/rhi/gl/Resources.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "pass_resource_probe.h"

#include <glad/glad.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <iostream>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::Motion;

constexpr int kFixtureW = 40;
constexpr int kFixtureH = 24;
constexpr int kWaterTopRow = 8;

glm::mat4 ReversedZOrtho(float half_width, float half_height, float depth_span) {
    glm::mat4 proj(0.0f);
    proj[0][0] = 1.0f / half_width;
    proj[1][1] = 1.0f / half_height;
    proj[2][2] = 1.0f / depth_span;
    proj[3][2] = 1.0f;
    proj[3][3] = 1.0f;
    return proj;
}

GhostingMetrics CommittedWaterLimits() {
    static const auto manifest = nlohmann::json::parse(
        std::ifstream(LUMINUMBRA_SOURCE_ROOT "/test/rendering/fixtures/motion_reference.json"));
    const auto& row = manifest.at("fixtures").at("water");
    return {row.at("trail_px").get<int>(), row.at("max_error").get<int>()};
}

std::vector<glm::vec2> ReadMotionTopDown(GLuint texture, int width, int height) {
    std::vector<float> raw(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 2u);
    glGetTextureImage(
        texture, 0, GL_RG, GL_FLOAT, static_cast<GLsizei>(raw.size() * sizeof(float)), raw.data());
    std::vector<glm::vec2> top_down(static_cast<std::size_t>(width) *
                                    static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        const int gl_y = height - 1 - y;
        for (int x = 0; x < width; ++x) {
            const std::size_t src =
                (static_cast<std::size_t>(gl_y) * static_cast<std::size_t>(width) +
                 static_cast<std::size_t>(x)) *
                2u;
            const std::size_t dst = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                    static_cast<std::size_t>(x);
            top_down[dst] = {raw[src], raw[src + 1u]};
        }
    }
    return top_down;
}

std::vector<std::uint8_t> ReadLumaTopDown(GLuint texture, int width, int height) {
    std::vector<float> rgba(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
                            4u);
    glGetTextureImage(texture,
                      0,
                      GL_RGBA,
                      GL_FLOAT,
                      static_cast<GLsizei>(rgba.size() * sizeof(float)),
                      rgba.data());
    std::vector<std::uint8_t> top_down(static_cast<std::size_t>(width) *
                                       static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        const int gl_y = height - 1 - y;
        for (int x = 0; x < width; ++x) {
            const std::size_t src =
                (static_cast<std::size_t>(gl_y) * static_cast<std::size_t>(width) +
                 static_cast<std::size_t>(x)) *
                4u;
            const std::size_t dst = static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                    static_cast<std::size_t>(x);
            const float value = std::clamp(rgba[src] * 255.0f, 0.0f, 255.0f);
            top_down[dst] = static_cast<std::uint8_t>(std::lround(value));
        }
    }
    return top_down;
}

void UploadLumaTopDownToRgba16f(GLuint texture,
                                int width,
                                int height,
                                const ReferenceFrame& frame) {
    std::vector<float> rgba(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
                            4u);
    for (int y = 0; y < height; ++y) {
        const int gl_y = height - 1 - y;
        for (int x = 0; x < width; ++x) {
            const float level = static_cast<float>(frame.pixels[frame.index({x, y})].luma) / 255.0f;
            const std::size_t dst =
                (static_cast<std::size_t>(gl_y) * static_cast<std::size_t>(width) +
                 static_cast<std::size_t>(x)) *
                4u;
            rgba[dst] = level;
            rgba[dst + 1u] = level;
            rgba[dst + 2u] = level;
            rgba[dst + 3u] = 0.0f;
        }
    }
    glTextureSubImage2D(texture, 0, 0, 0, width, height, GL_RGBA, GL_FLOAT, rgba.data());
}

struct WaterMotionFixtureHost {
    RenderResourceRegistry resources;
    GBufferPass gbuffer;
    LightingPass lighting;
    WaterPass water;
    TaauPass taau;
    GLuint quad_vao = 0;
    GLuint mesh_vao = 0;
    Rhi::GeometryHandle mesh_geometry;
    std::array<GLuint, 3> buffers{};
    u32 mesh_indices = 0;
    int width = 0;
    int height = 0;

    WaterMotionFixtureHost(int w, int h)
        : width(w)
        , height(h) {
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        gbuffer.init_gbuffer(resources, static_cast<u32>(w), static_cast<u32>(h));
        lighting.init_lighting_fbo(resources, static_cast<u32>(w), static_cast<u32>(h));
        water.init_shader(LUMINUMBRA_SOURCE_ROOT);
        water.init_water_fallback_textures(resources);
        taau.init_shader(LUMINUMBRA_SOURCE_ROOT);
        taau.init(resources, static_cast<u32>(w), static_cast<u32>(h));

        constexpr auto screen_quad =
            std::to_array<float>({-1.0f, 1.0f, 0.0f, 0.0f, 1.0f, -1.0f, -1.0f, 0.0f, 0.0f, 0.0f,
                                  1.0f,  1.0f, 0.0f, 1.0f, 1.0f, 1.0f,  -1.0f, 0.0f, 1.0f, 0.0f});
        glCreateBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
        glNamedBufferStorage(buffers[0], sizeof(screen_quad), screen_quad.data(), 0);
        glGenVertexArrays(1, &quad_vao);
        glBindVertexArray(quad_vao);
        glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1,
                              2,
                              GL_FLOAT,
                              GL_FALSE,
                              5 * sizeof(float),
                              reinterpret_cast<const void*>(3 * sizeof(float)));
        glBindVertexArray(0);
        glGenVertexArrays(1, &mesh_vao);
        mesh_geometry = Rhi::Gl::Resources::import_geometry(resources, "water", mesh_vao);
    }

    ~WaterMotionFixtureHost() {
        taau.destroy(resources);
        water.destroy_water_fallback_textures(resources);
        lighting.destroy_lighting_fbo(resources);
        gbuffer.destroy_gbuffer(resources);
        glDeleteVertexArrays(1, &mesh_vao);
        glDeleteVertexArrays(1, &quad_vao);
        glDeleteBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
    }

    void UploadMesh(const std::vector<float>& positions, const std::vector<u32>& indices) {
        mesh_indices = static_cast<u32>(indices.size());
        glBindVertexArray(mesh_vao);
        glBindBuffer(GL_ARRAY_BUFFER, buffers[1]);
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(positions.size() * sizeof(float)),
                     positions.data(),
                     GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
        glVertexAttrib3f(1, 0.0f, 1.0f, 0.0f);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[2]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(indices.size() * sizeof(u32)),
                     indices.data(),
                     GL_STATIC_DRAW);
        glBindVertexArray(0);
    }

    void ClearTargets(float bed_depth, glm::vec2 bed_motion = {0.0f, 0.0f}) {
        const auto& lit = lighting.lighting_fbo();
        const auto& gbuf = gbuffer.gbuffer();
        const std::array<float, 4> motion_clear{bed_motion.x, bed_motion.y, 0.0f, 0.0f};
        glClearTexImage(
            RenderProbe::Name(gbuf, gbuf.motion()), 0, GL_RGBA, GL_FLOAT, motion_clear.data());
        glClearTexImage(RenderProbe::DepthImage(gbuf), 0, GL_DEPTH_COMPONENT, GL_FLOAT, &bed_depth);

        const std::array<float, 4> opaque_color{0.1f, 0.2f, 0.3f, 0.0f};
        glClearTexImage(
            RenderProbe::Name(lit, lit.scene.opaque), 0, GL_RGBA, GL_FLOAT, opaque_color.data());

        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(lit));
        glViewport(0, 0, width, height);
        glDepthMask(GL_TRUE);
        glClearColor(0.05f, 0.1f, 0.15f, 0.0f);
        glClearDepth(static_cast<double>(bed_depth));
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }

    RenderContext BaseContext(const Camera& camera,
                              const glm::mat4& view,
                              const glm::mat4& unjittered_proj,
                              const glm::mat4& jittered_proj,
                              const glm::mat4& prev_view_proj,
                              float time_seconds,
                              float prev_time,
                              bool history_valid) {
        const auto& lit = lighting.lighting_fbo();
        const auto& gbuf = gbuffer.gbuffer();
        RenderContext ctx;
        ctx.registry = &resources;
        ctx.camera = &camera;
        ctx.view = view;
        ctx.projection = unjittered_proj;
        ctx.far_world_ladder = true;
        ctx.gbuffer_projection = jittered_proj;
        ctx.gbuffer_inverse_projection = glm::inverse(jittered_proj);
        ctx.screen_width = static_cast<u32>(width);
        ctx.screen_height = static_cast<u32>(height);
        ctx.internal_width = static_cast<u32>(width);
        ctx.internal_height = static_cast<u32>(height);
        ctx.fullscreen.quad = RenderProbe::Quad(ctx, quad_vao);
        ctx.fullscreen.scene = lit.scene;
        ctx.fullscreen.sampled_depth = gbuf.depth();
        ctx.motion_vectors = gbuf.motion();
        ctx.prev_view_proj = prev_view_proj;
        ctx.time_seconds = time_seconds;
        ctx.prev_time = prev_time;
        ctx.motion_history_valid = history_valid;
        ctx.sun.direction = glm::normalize(glm::vec3(0.0f, -1.0f, -0.5f));
        ctx.sun.color = glm::vec3(1.0f);
        ctx.sun.intensity = 1.0f;
        return ctx;
    }

    WaterPassInput BaseInput() const {
        WaterPassInput input;
        input.draw_items = {{glm::mat4(1.0f), mesh_geometry, mesh_indices}};
        return input;
    }
};

bool RejectsHistory(glm::vec2 pixels, int width, int height) {
    const glm::vec2 scale{-2.0f / static_cast<float>(width), 2.0f / static_cast<float>(height)};
    return IsWaterRejectHistoryNdc(pixels * scale);
}

struct ScrollingRunResult {
    Reference gpu_motion_reference;
    LumaSequence gpu_taau_luma;
    float max_water_vector_error_px = 0.0f;
    int max_interior_taau_error = 0;
    bool frame0_all_water_rejected = true;
};

ScrollingRunResult RunScrollingWaterFixture(WaterMotionFixtureHost& host,
                                            const Reference& truth,
                                            bool include_water_vectors) {
    host.taau.invalidate_history();
    // Water quad spans X in [0, 40], Z in [8, 24] at Y = 0 (submerged bed at Y = -2 -> depth 0.4).
    const std::vector<float> quad_positions{
        0.0f, 0.0f, 8.0f, 40.0f, 0.0f, 8.0f, 40.0f, 0.0f, 24.0f, 0.0f, 0.0f, 24.0f};
    const std::vector<u32> quad_indices{0u, 1u, 2u, 0u, 2u, 3u};
    host.UploadMesh(quad_positions, quad_indices);

    const Camera camera({20.0f, 10.0f, 12.0f}, {0.0f, 0.0f, -1.0f}, -90.0f, -89.0f);
    const glm::mat4 view =
        glm::lookAt(glm::vec3(20.0f, 10.0f, 12.0f), glm::vec3(20.0f, 0.0f, 12.0f), {0, 0, -1});
    const glm::mat4 ortho_unjit = ReversedZOrtho(20.0f, 12.0f, 20.0f);
    const glm::mat4 unjit_vp = ortho_unjit * view;

    ScrollingRunResult result;
    result.gpu_motion_reference = truth;
    const auto reject_px = WaterMotionNdcToPixels(kWaterRejectHistoryNdc, {kFixtureW, kFixtureH});

    for (std::size_t t = 0; t < static_cast<std::size_t>(kFrameCount); ++t) {
        const glm::dvec2 jitter_px = JitterPixels(t);
        glm::mat4 ortho_jit = ortho_unjit;
        ortho_jit[3][0] += static_cast<float>(jitter_px.x * 2.0 / kFixtureW);
        ortho_jit[3][1] += static_cast<float>(-jitter_px.y * 2.0 / kFixtureH);

        host.ClearTargets(0.4f, {0.0f, 0.0f});
        const bool history_valid = t > 0u;
        RenderContext ctx = host.BaseContext(camera,
                                             view,
                                             ortho_unjit,
                                             ortho_jit,
                                             history_valid ? unjit_vp : glm::mat4(1.0f),
                                             static_cast<float>(t),
                                             history_valid ? static_cast<float>(t - 1u) : 0.0f,
                                             history_valid);
        WaterPassInput input = host.BaseInput();
        input.emit_motion_vectors = include_water_vectors;
        input.wave_scale = 0.0f;
        input.flow_velocity = {2.0f, 0.0f};

        const WaterDrawStats stats = host.water.execute(ctx, input, camera, false);
        EXPECT_EQ(stats.water_draws, 1u);
        EXPECT_EQ(host.water.motion_written(), include_water_vectors);

        const auto gpu_motion = ReadMotionTopDown(
            RenderProbe::Name(host.gbuffer.gbuffer(), host.gbuffer.gbuffer().motion()),
            kFixtureW,
            kFixtureH);
        for (int y = 0; y < kFixtureH; ++y) {
            for (int x = 0; x < kFixtureW; ++x) {
                const std::size_t idx =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(kFixtureW) +
                    static_cast<std::size_t>(x);
                const glm::vec2 gpu_px = gpu_motion[idx];
                const bool is_water = y >= kWaterTopRow;
                if (t == 0u) {
                    if (is_water && gpu_px != reject_px) {
                        result.frame0_all_water_rejected = false;
                    }
                    continue;
                }
                auto& dst = result.gpu_motion_reference[t].pixels[idx];
                dst.motion = gpu_px;
                dst.disoccluded = RejectsHistory(gpu_px, kFixtureW, kFixtureH);
                if (!dst.disoccluded) {
                    const glm::ivec2 prev = glm::ivec2(x, y) + glm::ivec2(glm::round(gpu_px));
                    dst.disoccluded =
                        !truth[t - 1u].contains(prev) ||
                        truth[t - 1u].pixels[truth[t - 1u].index(prev)].depth != dst.depth;
                }

                if (is_water) {
                    const glm::vec2 diff = glm::abs(gpu_px - truth[t].pixels[idx].motion);
                    result.max_water_vector_error_px =
                        std::max({result.max_water_vector_error_px, diff.x, diff.y});
                } else {
                    EXPECT_EQ(gpu_px, glm::vec2(0.0f));
                }
            }
        }

        // Feed the exact instantaneous frame luma + GPU motion buffer into real TaauPass.
        UploadLumaTopDownToRgba16f(RenderProbe::Name(host.lighting.lighting_fbo(),
                                                     host.lighting.lighting_fbo().scene.color),
                                   kFixtureW,
                                   kFixtureH,
                                   truth[t]);
        host.taau.execute(ctx);
        result.gpu_taau_luma[t] =
            ReadLumaTopDown(RenderProbe::Name(host.lighting.lighting_fbo(),
                                              host.lighting.lighting_fbo().scene.color),
                            kFixtureW,
                            kFixtureH);
        for (int y = kWaterTopRow + 1; y < kFixtureH - 1; ++y) {
            for (int x = 0; x < kFixtureW; ++x) {
                const std::size_t idx = truth[t].index({x, y});
                const int err = std::abs(static_cast<int>(result.gpu_taau_luma[t][idx]) -
                                         truth[t].pixels[idx].luma);
                result.max_interior_taau_error = std::max(result.max_interior_taau_error, err);
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    return result;
}

TEST(WaterMotionGl, ScrollingWaterFixtureMatchesCpuReferenceAndGhostingThreshold) {
    luminumbra_shieldrt::HiddenGlContext context("water-motion-scroll");
    ASSERT_TRUE(context.ready()) << context.error();
    WaterMotionFixtureHost host(kFixtureW, kFixtureH);
    ASSERT_TRUE(host.water.shader() && host.water.shader()->IsValid());
    ASSERT_TRUE(host.water.motion_shader() && host.water.motion_shader()->IsValid());

    const auto truth = Rasterize(MakeScript({"water", Scene::Water}));
    const auto limits = CommittedWaterLimits();

    // Green case: water included in the vector pass matches CPU reference within 1/16 px
    // and passes the committed water ghosting limits on software-GL.
    const auto included = RunScrollingWaterFixture(host, truth, true);
    EXPECT_TRUE(included.frame0_all_water_rejected);
    EXPECT_LE(included.max_water_vector_error_px, 1.0f / 16.0f);
    const auto included_metrics = MeasureGhosting(truth, Resolve(included.gpu_motion_reference));
    ASSERT_TRUE(included_metrics);
    if (!included_metrics) {
        return;
    }
    EXPECT_TRUE(included_metrics->within(limits)) << "trail_px=" << included_metrics->trail_px
                                                  << " max_error=" << included_metrics->max_error;
    EXPECT_EQ(included.max_interior_taau_error, 0);

    // Negative control (red): excluding water from the vector pass fails both vector tolerance
    // and ghosting limits (and causes severe smearing in real GPU TaauPass).
    const auto excluded = RunScrollingWaterFixture(host, truth, false);
    EXPECT_FALSE(excluded.frame0_all_water_rejected);
    EXPECT_GT(excluded.max_water_vector_error_px, 1.5f);
    const auto excluded_metrics = MeasureGhosting(truth, Resolve(excluded.gpu_motion_reference));
    ASSERT_TRUE(excluded_metrics);
    if (!excluded_metrics) {
        return;
    }
    EXPECT_FALSE(excluded_metrics->within(limits));
    EXPECT_GT(excluded.max_interior_taau_error, 40);
}

TEST(WaterMotionGl, FlowMapTextureDrivesGpuVectorsMatchingCpuReference) {
    luminumbra_shieldrt::HiddenGlContext context("water-motion-flowmap");
    ASSERT_TRUE(context.ready()) << context.error();
    WaterMotionFixtureHost host(kFixtureW, kFixtureH);
    ASSERT_TRUE(host.water.motion_shader() && host.water.motion_shader()->IsValid());

    const std::vector<float> quad_positions{
        0.0f, 0.0f, 8.0f, 40.0f, 0.0f, 8.0f, 40.0f, 0.0f, 24.0f, 0.0f, 0.0f, 24.0f};
    const std::vector<u32> quad_indices{0u, 1u, 2u, 0u, 2u, 3u};
    host.UploadMesh(quad_positions, quad_indices);

    // Upload a solid RGBA8 flow map encoding flow_vector = (-1, 0) at speed 1.0.
    // With flow_scale = 2.0 and dt = 1.0, surface velocity is (+2, 0) -> (-2, 0) px motion.
    GLuint flow_gl = 0;
    glGenTextures(1, &flow_gl);
    glBindTexture(GL_TEXTURE_2D, flow_gl);
    const std::array<unsigned char, 4> flow_texel{0, 128, 0, 255};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, flow_texel.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);
    const Rhi::TextureHandle flow_handle =
        Rhi::Gl::Resources::import_texture(host.resources, "test_water_flow", flow_gl);

    const Camera camera({20.0f, 10.0f, 12.0f}, {0.0f, 0.0f, -1.0f}, -90.0f, -89.0f);
    const glm::mat4 view =
        glm::lookAt(glm::vec3(20.0f, 10.0f, 12.0f), glm::vec3(20.0f, 0.0f, 12.0f), {0, 0, -1});
    const glm::mat4 ortho = ReversedZOrtho(20.0f, 12.0f, 20.0f);
    const glm::mat4 vp = ortho * view;

    host.ClearTargets(0.4f);
    RenderContext ctx = host.BaseContext(camera, view, ortho, ortho, vp, 2.0f, 1.0f, true);
    WaterPassInput input = host.BaseInput();
    input.wave_scale = 0.0f;
    input.flow_scale = 2.0f;
    input.flow_map = flow_handle;

    EXPECT_EQ(host.water.execute(ctx, input, camera, false).water_draws, 1u);
    EXPECT_TRUE(host.water.motion_written());
    EXPECT_EQ(host.water.last_motion_policy(), WaterMotionPolicy::EmitVectors);

    const auto gpu_motion = ReadMotionTopDown(
        RenderProbe::Name(host.gbuffer.gbuffer(), host.gbuffer.gbuffer().motion()),
        kFixtureW,
        kFixtureH);
    const glm::vec2 decoded = DecodeWaterFlowMapSample({flow_texel[0] / 255.0f,
                                                        flow_texel[1] / 255.0f,
                                                        flow_texel[2] / 255.0f,
                                                        flow_texel[3] / 255.0f});
    const WaterMotionParameters ref_params{
        .unjittered_view_proj = vp,
        .prev_view_proj = vp,
        .time_seconds = 2.0f,
        .prev_time_seconds = 1.0f,
        .wave_scale = 0.0f,
        .flow_scale = 2.0f,
        .flow_velocity = {0.0f, 0.0f},
        .history_valid = true,
        .surface_servable = true,
    };
    const glm::vec2 expected_px = WaterMotionNdcToPixels(
        ComputeWaterMotionNdc({20.5f, 0.0f, 16.5f}, decoded, ref_params), {kFixtureW, kFixtureH});
    const glm::vec2 actual_px = gpu_motion[16u * static_cast<std::size_t>(kFixtureW) + 20u];
    EXPECT_NEAR(actual_px.x, expected_px.x, 1.0f / 16.0f);
    EXPECT_NEAR(actual_px.y, expected_px.y, 1.0f / 16.0f);

    // Calm neutral fallback flow under Halton jitter must produce exact zero motion.
    for (std::uint64_t step = 1; step <= 4; ++step) {
        const glm::dvec2 jitter_px = JitterPixels(step);
        glm::mat4 ortho_jit = ortho;
        ortho_jit[3][0] += static_cast<float>(jitter_px.x * 2.0 / kFixtureW);
        ortho_jit[3][1] += static_cast<float>(-jitter_px.y * 2.0 / kFixtureH);
        host.ClearTargets(0.4f);
        RenderContext calm_ctx =
            host.BaseContext(camera, view, ortho, ortho_jit, vp, 3.0f, 2.5f, true);
        WaterPassInput calm_input = host.BaseInput();
        calm_input.wave_scale = 0.0f;
        EXPECT_EQ(host.water.execute(calm_ctx, calm_input, camera, false).water_draws, 1u);
        const auto calm_motion = ReadMotionTopDown(
            RenderProbe::Name(host.gbuffer.gbuffer(), host.gbuffer.gbuffer().motion()),
            kFixtureW,
            kFixtureH);
        EXPECT_EQ(calm_motion[16u * static_cast<std::size_t>(kFixtureW) + 20u], glm::vec2(0.0f));
    }

    (void)host.resources.release(flow_handle);
    glDeleteTextures(1, &flow_gl);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(WaterMotionGl, GerstnerWaveDisplacementAndCameraMotionMatchCpuReference) {
    luminumbra_shieldrt::HiddenGlContext context("water-motion-waves");
    ASSERT_TRUE(context.ready()) << context.error();
    constexpr int w = 128;
    constexpr int h = 96;
    WaterMotionFixtureHost host(w, h);
    ASSERT_TRUE(host.water.motion_shader() && host.water.motion_shader()->IsValid());

    // Subdivided 16 m x 16 m water grid (2 m spacing, matching live water chunks).
    constexpr int grid = 8;
    std::vector<float> positions;
    positions.reserve((grid + 1) * (grid + 1) * 3u);
    for (int gz = 0; gz <= grid; ++gz) {
        for (int gx = 0; gx <= grid; ++gx) {
            positions.push_back(static_cast<float>(gx * 2 - 8));
            positions.push_back(0.0f);
            positions.push_back(static_cast<float>(gz * 2 - 8));
        }
    }
    std::vector<u32> indices;
    indices.reserve(grid * grid * 6u);
    for (int gz = 0; gz < grid; ++gz) {
        for (int gx = 0; gx < grid; ++gx) {
            const u32 i0 = static_cast<u32>(gz * (grid + 1) + gx);
            const u32 i1 = i0 + 1u;
            const u32 i2 = i0 + static_cast<u32>(grid + 1);
            const u32 i3 = i2 + 1u;
            indices.insert(indices.end(), {i0, i2, i1, i1, i2, i3});
        }
    }
    host.UploadMesh(positions, indices);

    const Camera prev_camera({0.0f, 1.8f, 3.0f}, {0.0f, 1.0f, 0.0f}, -90.0f, -31.0f);
    const Camera curr_camera({0.15f, 1.8f, 3.0f}, {0.0f, 1.0f, 0.0f}, -90.0f, -31.0f);
    const glm::mat4 prev_view = prev_camera.GetViewMatrix();
    const glm::mat4 curr_view = curr_camera.GetViewMatrix();
    const glm::mat4 proj_unjit = ReversedZPerspective(glm::radians(curr_camera.Zoom),
                                                      static_cast<float>(w) / static_cast<float>(h),
                                                      curr_camera.GetNearPlane(),
                                                      curr_camera.GetFarPlane());
    const glm::dvec2 jitter_px = JitterPixels(3);
    glm::mat4 proj_jit = proj_unjit;
    proj_jit[2][0] += static_cast<float>(jitter_px.x * 2.0 / w);
    proj_jit[2][1] += static_cast<float>(-jitter_px.y * 2.0 / h);

    const float prev_time = 0.0f;
    const float curr_time = 1.0f;
    host.ClearTargets(0.001f); // deep bed beneath waves
    RenderContext ctx = host.BaseContext(curr_camera,
                                         curr_view,
                                         proj_unjit,
                                         proj_jit,
                                         proj_unjit * prev_view,
                                         curr_time,
                                         prev_time,
                                         true);
    WaterPassInput input = host.BaseInput();
    input.wave_scale = 1.0f;
    EXPECT_EQ(host.water.execute(ctx, input, curr_camera, false).water_draws, 1u);
    ASSERT_TRUE(host.water.motion_written());

    const auto gpu_motion = ReadMotionTopDown(
        RenderProbe::Name(host.gbuffer.gbuffer(), host.gbuffer.gbuffer().motion()), w, h);
    // Project the center grid vertex (0, 0, 0) displaced at curr_time to find its pixel.
    const glm::vec3 base_vertex(0.0f, 0.0f, 0.0f);
    const glm::vec3 displaced_curr =
        base_vertex + EvaluateWaterWaveDisplacement({0.0f, 0.0f}, curr_time, 1.0f);
    const glm::vec4 clip = proj_jit * curr_view * glm::vec4(displaced_curr, 1.0f);
    ASSERT_GT(clip.w, 1e-5f);
    const glm::vec2 ndc_pt = glm::vec2(clip.x, clip.y) / clip.w;
    const int px = static_cast<int>(std::floor((ndc_pt.x * 0.5f + 0.5f) * w));
    const int py = static_cast<int>(std::floor((1.0f - (ndc_pt.y * 0.5f + 0.5f)) * h));
    ASSERT_GE(px, 1);
    ASSERT_LT(px, w - 1);
    ASSERT_GE(py, 1);
    ASSERT_LT(py, h - 1);

    const WaterMotionParameters ref_params{
        .unjittered_view_proj = proj_unjit * curr_view,
        .prev_view_proj = proj_unjit * prev_view,
        .time_seconds = curr_time,
        .prev_time_seconds = prev_time,
        .wave_scale = 1.0f,
        .flow_scale = kWaterFlowAdvectionScale,
        .flow_velocity = {0.0f, 0.0f},
        .history_valid = true,
        .surface_servable = true,
    };
    const glm::vec2 expected_px = WaterMotionNdcToPixels(
        ComputeWaterMotionNdc(base_vertex, {0.0f, 0.0f}, ref_params), {w, h});
    const glm::vec2 actual_px =
        gpu_motion[static_cast<std::size_t>(py) * static_cast<std::size_t>(w) +
                   static_cast<std::size_t>(px)];
    EXPECT_NEAR(actual_px.x, expected_px.x, 0.25f);
    EXPECT_NEAR(actual_px.y, expected_px.y, 0.25f);

    // Negative control: camera-only reprojection (wave_scale = 0) differs measurably from
    // wave-displaced motion on the same moving swell.
    WaterMotionParameters no_wave = ref_params;
    no_wave.wave_scale = 0.0f;
    const glm::vec2 camera_only_px =
        WaterMotionNdcToPixels(ComputeWaterMotionNdc(base_vertex, {0.0f, 0.0f}, no_wave), {w, h});
    EXPECT_GT(glm::length(expected_px - camera_only_px), 0.5f);
    EXPECT_GT(glm::length(actual_px - camera_only_px), 0.25f);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(WaterMotionGl, ElevatedWaterKeepsItsSilhouetteAndMotionInStep) {
    luminumbra_shieldrt::HiddenGlContext context("water-inland-swell");
    ASSERT_TRUE(context.ready()) << context.error();
    constexpr int size = 128;
    WaterMotionFixtureHost host(size, size);
    host.UploadMesh({-.25f, 0, -.25f, -.25f, 0, .25f, .25f, 0, .25f, .25f, 0, -.25f},
                    {0, 1, 2, 0, 2, 3});

    // Move the camera and the sheet together. Only the model translation changes
    // the water level, so a fade based on chunk-local Y would give identical waves.
    const auto projection = ReversedZOrtho(.5f, .5f, 10.f);
    float ocean_motion = 0;
    for (const float level : {0.f, .5f, 16.f}) {
        SCOPED_TRACE(level);
        const glm::vec3 center(0, level, 0);
        const Camera camera(center + glm::vec3(0, 3, 4));
        const auto view = glm::lookAt(camera.Position, center, glm::vec3(0, 1, 0));
        const auto vp = projection * view;
        auto input = host.BaseInput();
        input.draw_items.front().model = glm::translate(glm::mat4(1), center);
        float rise = 0;
        for (const float time : {0.f, 1.f}) {
            host.ClearTargets(0.f);
            const auto ctx =
                host.BaseContext(camera, view, projection, projection, vp, time, 0.f, true);
            ASSERT_EQ(host.water.execute(ctx, input, camera, true).water_draws, 1u);
            ASSERT_TRUE(host.water.motion_written());
            const auto& mask = host.water.visibility_mask();
            ASSERT_TRUE(mask.valid());
            ASSERT_EQ(mask.width, size);
            ASSERT_EQ(mask.height, size);
            // Read the actual silhouette from the colour pass, in bottom-up rows.
            float sum = 0;
            int count = 0;
            for (int y = 0; y < size; ++y) {
                if (mask.pixels[static_cast<std::size_t>(y * size + size / 2)]) {
                    sum += static_cast<float>(y);
                    ++count;
                }
            }
            ASSERT_GT(count, 0);
            rise += (time == 0.f ? -sum : sum) / static_cast<float>(count);
        }
        const auto& gbuf = host.gbuffer.gbuffer();
        const auto motion = ReadMotionTopDown(RenderProbe::Name(gbuf, gbuf.motion()), size, size);
        const float dy = motion[(size / 2) * size + size / 2].y;
        const WaterMotionParameters params{.unjittered_view_proj = vp,
                                           .prev_view_proj = vp,
                                           .time_seconds = 1.f,
                                           .history_valid = true};
        const auto expected = WaterMotionNdcToPixels(
            ComputeWaterMotionNdc(center, glm::vec2(0), params), {size, size});
        EXPECT_NEAR(dy, expected.y, .35f);
        EXPECT_NEAR(rise, dy, 1.f) << "motion vectors left the visible surface";
        if (level == 0.f) {
            ASSERT_GT(dy, 6.f) << "the sea lost its swell";
            ocean_motion = dy;
        } else {
            EXPECT_NEAR(dy / ocean_motion, level == .5f ? .59f : .18f, .04f);
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// The ripples were sums of sines. From any height they drew evenly spaced bands across
// the river. A band is light that changes along one direction and not across it.
TEST(WaterMotionGl, RipplesDrawNoBandsAcrossTheWater) {
    luminumbra_shieldrt::HiddenGlContext context("water-ripple-bands");
    ASSERT_TRUE(context.ready()) << context.error();
    constexpr int size = 192;
    constexpr int grid = 48;
    WaterMotionFixtureHost host(size, size);
    std::vector<float> positions;
    std::vector<u32> indices;
    for (int z = 0; z <= grid; ++z)
        for (int x = 0; x <= grid; ++x)
            positions.insert(
                positions.end(),
                {static_cast<float>(x - grid / 2), 0.0f, static_cast<float>(z - grid / 2)});
    for (u32 z = 0; z < grid; ++z)
        for (u32 x = 0; x < grid; ++x) {
            const u32 at = z * (grid + 1) + x, below = at + grid + 1;
            indices.insert(indices.end(), {at, below, at + 1, at + 1, below, below + 1});
        }
    host.UploadMesh(positions, indices);

    const glm::vec3 eye(0.0f, 30.0f, 0.0f);
    const Camera camera(eye, {0.0f, 0.0f, -1.0f}, -90.0f, -89.0f);
    const glm::mat4 view = glm::lookAt(eye, glm::vec3(0.0f), {0, 0, -1});
    const glm::mat4 ortho = ReversedZOrtho(16.0f, 16.0f, 60.0f);
    for (const float seconds : {3.0f, 11.0f, 40.0f}) {
        host.ClearTargets(0.0f);
        const RenderContext ctx =
            host.BaseContext(camera, view, ortho, ortho, ortho * view, seconds, seconds, false);
        ASSERT_EQ(host.water.execute(ctx, host.BaseInput(), camera, false).water_draws, 1u);
        std::vector<glm::vec4> pixels(size * size);
        const auto& lit = host.lighting.lighting_fbo();
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(lit));
        glReadPixels(0, 0, size, size, GL_RGBA, GL_FLOAT, pixels.data());

        // The slow change of the view angle over the picture is not a band.
        constexpr int blur = 16;
        const auto light = [&](int x, int y) {
            const auto& p = pixels[static_cast<std::size_t>(y * size + x)];
            return .3 * p.r + .6 * p.g + .1 * p.b;
        };
        std::vector<glm::dvec3> field;
        double total = 0;
        for (int y = blur; y < size - blur; y += 2)
            for (int x = blur; x < size - blur; x += 2) {
                if (std::hypot(x - size / 2, y - size / 2) > size / 2 - blur)
                    continue;
                double mean = 0;
                for (int j = -blur; j < blur; j += 4)
                    for (int i = -blur; i < blur; i += 4)
                        mean += light(x + i, y + j) / 64;
                field.emplace_back(x - size / 2, y - size / 2, light(x, y) - mean);
                total += field.back().z * field.back().z;
            }
        total /= static_cast<double>(field.size());
        ASSERT_GT(std::sqrt(total), 1e-4) << "flat water shows no ripples at all";
        double worst = 0;
        for (int way = 0; way < 24; ++way) {
            const double angle = way * 3.14159265 / 24;
            std::map<int, glm::dvec2> lines;
            for (const auto& p : field) {
                auto& line = lines[static_cast<int>(
                    std::floor((p.x * std::cos(angle) + p.y * std::sin(angle)) / 3))];
                line += glm::dvec2(p.z, 1);
            }
            double banded = 0;
            for (const auto& [at, line] : lines)
                banded += line.x * line.x / line.y;
            worst = std::max(worst, banded / static_cast<double>(field.size()) / total);
        }
        std::cout << "share of the light in bands at " << seconds << " s: " << worst << '\n';
        EXPECT_LT(worst, .2) << seconds;
    }
}

TEST(WaterMotionGl, UnservableSurfacesAndInvalidStatesEmitRejectHistorySentinel) {
    luminumbra_shieldrt::HiddenGlContext context("water-motion-reject");
    ASSERT_TRUE(context.ready()) << context.error();
    WaterMotionFixtureHost host(kFixtureW, kFixtureH);
    ASSERT_TRUE(host.water.motion_shader() && host.water.motion_shader()->IsValid());

    const std::vector<float> quad_positions{
        0.0f, 0.0f, 8.0f, 40.0f, 0.0f, 8.0f, 40.0f, 0.0f, 24.0f, 0.0f, 0.0f, 24.0f};
    const std::vector<u32> quad_indices{0u, 1u, 2u, 0u, 2u, 3u};
    host.UploadMesh(quad_positions, quad_indices);

    const Camera camera({20.0f, 10.0f, 12.0f}, {0.0f, 0.0f, -1.0f}, -90.0f, -89.0f);
    const glm::mat4 view =
        glm::lookAt(glm::vec3(20.0f, 10.0f, 12.0f), glm::vec3(20.0f, 0.0f, 12.0f), {0, 0, -1});
    const glm::mat4 ortho = ReversedZOrtho(20.0f, 12.0f, 20.0f);
    const glm::mat4 vp = ortho * view;

    struct RejectCase {
        const char* label;
        bool history_valid;
        float time_seconds;
        float prev_time;
        bool surface_servable;
        WaterMotionPolicy expected_policy;
    };
    const std::array<RejectCase, 4> cases{{
        {"invalid_history", false, 2.0f, 1.0f, true, WaterMotionPolicy::RejectInvalidHistory},
        {"backward_clock", true, 1.0f, 2.0f, true, WaterMotionPolicy::RejectInvalidTimeStep},
        {"excessive_dt", true, 5.0f, 1.0f, true, WaterMotionPolicy::RejectInvalidTimeStep},
        {"unservable_surface", true, 2.0f, 1.0f, false, WaterMotionPolicy::RejectUnservableSurface},
    }};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.label);
        const glm::vec2 bed_motion{0.05f, -0.025f};
        host.ClearTargets(0.4f, bed_motion);
        RenderContext ctx = host.BaseContext(
            camera, view, ortho, ortho, vp, c.time_seconds, c.prev_time, c.history_valid);
        WaterPassInput input = host.BaseInput();
        input.wave_scale = 0.0f;
        input.surface_servable = c.surface_servable;
        EXPECT_EQ(host.water.execute(ctx, input, camera, false).water_draws, 1u);
        EXPECT_TRUE(host.water.motion_written());
        EXPECT_EQ(host.water.last_motion_policy(), c.expected_policy);

        const auto gpu_motion = ReadMotionTopDown(
            RenderProbe::Name(host.gbuffer.gbuffer(), host.gbuffer.gbuffer().motion()),
            kFixtureW,
            kFixtureH);
        const std::size_t water_idx = 16u * static_cast<std::size_t>(kFixtureW) + 20u;
        const std::size_t land_idx = 2u * static_cast<std::size_t>(kFixtureW) + 20u;
        EXPECT_EQ(gpu_motion[water_idx],
                  WaterMotionNdcToPixels(kWaterRejectHistoryNdc, {kFixtureW, kFixtureH}));
        EXPECT_NEAR(gpu_motion[land_idx].x, bed_motion.x, 1e-3f);
        EXPECT_NEAR(gpu_motion[land_idx].y, bed_motion.y, 1e-3f);
    }

    // Occluded water (foreground opaque depth 0.6 > water depth 0.5) must NEVER overwrite
    // the occluder's motion vector.
    {
        const glm::vec2 occluder_motion{-0.125f, 0.0625f};
        host.ClearTargets(0.6f, occluder_motion);
        RenderContext ctx = host.BaseContext(camera, view, ortho, ortho, vp, 2.0f, 1.0f, true);
        WaterPassInput input = host.BaseInput();
        input.wave_scale = 0.0f;
        input.flow_velocity = {2.0f, 0.0f};
        EXPECT_EQ(host.water.execute(ctx, input, camera, false).water_draws, 1u);
        const auto gpu_motion = ReadMotionTopDown(
            RenderProbe::Name(host.gbuffer.gbuffer(), host.gbuffer.gbuffer().motion()),
            kFixtureW,
            kFixtureH);
        const std::size_t idx = 16u * static_cast<std::size_t>(kFixtureW) + 20u;
        EXPECT_NEAR(gpu_motion[idx].x, occluder_motion.x, 1e-3f);
        EXPECT_NEAR(gpu_motion[idx].y, occluder_motion.y, 1e-3f);
    }

    // Submerged water under dry terrain (u_opaque_depth = 0.6 => background_y = +2 > water_y = 0)
    // must discard even when the hardware depth buffer is cleared, preserving terrain motion.
    {
        const glm::vec2 terrain_motion{0.0625f, -0.0625f};
        host.ClearTargets(0.0f, terrain_motion);
        const float dry_depth = 0.6f;
        glClearTexImage(RenderProbe::DepthImage(host.gbuffer.gbuffer()),
                        0,
                        GL_DEPTH_COMPONENT,
                        GL_FLOAT,
                        &dry_depth);
        RenderContext ctx = host.BaseContext(camera, view, ortho, ortho, vp, 2.0f, 1.0f, true);
        WaterPassInput input = host.BaseInput();
        input.wave_scale = 0.0f;
        input.flow_velocity = {2.0f, 0.0f};
        EXPECT_EQ(host.water.execute(ctx, input, camera, false).water_draws, 1u);
        const auto gpu_motion = ReadMotionTopDown(
            RenderProbe::Name(host.gbuffer.gbuffer(), host.gbuffer.gbuffer().motion()),
            kFixtureW,
            kFixtureH);
        const std::size_t idx = 16u * static_cast<std::size_t>(kFixtureW) + 20u;
        EXPECT_NEAR(gpu_motion[idx].x, terrain_motion.x, 1e-3f);
        EXPECT_NEAR(gpu_motion[idx].y, terrain_motion.y, 1e-3f);
    }

    // Verify that kWaterRejectHistoryNdc causes real GPU TaauPass to reject stale history
    // non-vacuously: alternating 32/224 checkerboard keeps both values inside every 3x3 clamp
    // box, so land pixels (zero motion) accept stale history while rejected water pixels take
    // the exact current value without clamping away the proof.
    {
        host.taau.invalidate_history();
        const glm::vec2 zero_motion{0.0f, 0.0f};
        host.ClearTargets(0.4f, zero_motion);
        RenderContext ctx = host.BaseContext(camera, view, ortho, ortho, vp, 1.0f, 0.0f, true);
        ReferenceFrame frame0;
        frame0.size = {kFixtureW, kFixtureH};
        frame0.pixels.resize(static_cast<std::size_t>(kFixtureW * kFixtureH));
        for (int y = 0; y < kFixtureH; ++y) {
            for (int x = 0; x < kFixtureW; ++x) {
                frame0.pixels[frame0.index({x, y})].luma = ((x + y) % 2 == 0) ? 32 : 224;
            }
        }
        UploadLumaTopDownToRgba16f(RenderProbe::Name(host.lighting.lighting_fbo(),
                                                     host.lighting.lighting_fbo().scene.color),
                                   kFixtureW,
                                   kFixtureH,
                                   frame0);
        host.taau.execute(ctx);
        ASSERT_TRUE(host.taau.history_valid());

        // Frame 1: invert the checkerboard so every pixel jumps by 192 levels while keeping
        // 3x3 bounds [32, 224]. Unservable water writes kWaterRejectHistoryNdc on y >= 8.
        host.ClearTargets(0.4f, zero_motion);
        WaterPassInput reject_input = host.BaseInput();
        reject_input.wave_scale = 0.0f;
        reject_input.surface_servable = false;
        EXPECT_EQ(host.water.execute(ctx, reject_input, camera, false).water_draws, 1u);
        ReferenceFrame frame1 = frame0;
        for (int y = 0; y < kFixtureH; ++y) {
            for (int x = 0; x < kFixtureW; ++x) {
                frame1.pixels[frame1.index({x, y})].luma = ((x + y) % 2 == 0) ? 224 : 32;
            }
        }
        UploadLumaTopDownToRgba16f(RenderProbe::Name(host.lighting.lighting_fbo(),
                                                     host.lighting.lighting_fbo().scene.color),
                                   kFixtureW,
                                   kFixtureH,
                                   frame1);
        host.taau.execute(ctx);
        const auto resolved =
            ReadLumaTopDown(RenderProbe::Name(host.lighting.lighting_fbo(),
                                              host.lighting.lighting_fbo().scene.color),
                            kFixtureW,
                            kFixtureH);
        const std::size_t land_even_idx = 2u * static_cast<std::size_t>(kFixtureW) + 20u;
        const std::size_t water_even_idx = 16u * static_cast<std::size_t>(kFixtureW) + 20u;
        // Land retains stale 32 history (blends well below 224); rejected water takes 224.
        EXPECT_LT(resolved[land_even_idx], 100u);
        EXPECT_EQ(resolved[water_even_idx], 224u);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(WaterMotionGl, RenderPipelineEmitsWaterMotionAndHonorsHistoryResetAndBudget) {
    luminumbra_shieldrt::HiddenGlContext context("water-motion-pipeline");
    ASSERT_TRUE(context.ready()) << context.error();
    struct RestoreClock {
        Client::PresentationClock saved = Client::presentation_clock();
        ~RestoreClock() {
            Client::presentation_clock() = saved;
        }
    } restore;

    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_render_scale(1.0f);
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(true);

    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    auto chunk = std::make_shared<Chunk>(IVec3(0));
    chunk->set_state(ChunkState::Ready);
    // Submerged opaque terrain bed at y = 2 and subdivided water mesh at y = 6.
    chunk->mesh_vertices = {{{0, 2, 0}, {0, 1, 0}, 4u},
                            {{0, 2, 16}, {0, 1, 0}, 4u},
                            {{16, 2, 0}, {0, 1, 0}, 4u},
                            {{16, 2, 16}, {0, 1, 0}, 4u}};
    chunk->mesh_indices = {0, 1, 2, 2, 1, 3};
    chunk->mesh_version.store(1);
    for (int gz = 0; gz <= 8; ++gz) {
        for (int gx = 0; gx <= 8; ++gx) {
            chunk->water_mesh_vertices.push_back(
                {{static_cast<float>(gx * 2), 6.0f, static_cast<float>(gz * 2)}, {0, 1, 0}, 0u});
        }
    }
    for (int gz = 0; gz < 8; ++gz) {
        for (int gx = 0; gx < 8; ++gx) {
            const u32 i0 = static_cast<u32>(gz * 9 + gx);
            chunk->water_mesh_indices.insert(chunk->water_mesh_indices.end(),
                                             {i0, i0 + 9u, i0 + 1u, i0 + 1u, i0 + 9u, i0 + 10u});
        }
    }
    chunk->water_mesh_version.store(1);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));

    entt::registry registry;
    Camera camera({8.0f, 10.0f, 14.0f}, {0.0f, 1.0f, 0.0f}, -90.0f, -45.0f);

    // Frame 0: history invalid -> water emits documented reject-history sentinel.
    Client::presentation_clock().set_capture_tick(30, 30);
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    ASSERT_EQ(pipeline.get_last_render_pass_stats().water_draws, 1u);
    const auto frame0_motion = ReadMotionTopDown(
        RenderProbe::Name(pipeline.gbuffer(), pipeline.gbuffer().motion()), 64, 48);
    EXPECT_EQ(frame0_motion[24u * 64u + 32u],
              WaterMotionNdcToPixels(kWaterRejectHistoryNdc, {64, 48}));

    // Frame 1: history valid + advancing presentation clock -> non-zero wave motion emitted
    // and HistoryStorage remains at exactly 5 targets with zero extra allocations.
    const auto steady_storage = pipeline.history_storage();
    EXPECT_EQ(steady_storage.targets, 5u);
    Client::presentation_clock().set_capture_tick(45, 30);
    pipeline.render_frame(registry, world, camera, 0.5f);
    ASSERT_EQ(pipeline.get_last_render_pass_stats().water_draws, 1u);
    const auto frame1_motion = ReadMotionTopDown(
        RenderProbe::Name(pipeline.gbuffer(), pipeline.gbuffer().motion()), 64, 48);
    const glm::vec2 center_motion = frame1_motion[24u * 64u + 32u];
    EXPECT_FALSE(RejectsHistory(center_motion, 64, 48));
    EXPECT_GT(glm::length(center_motion), 1e-4f);
    EXPECT_EQ(pipeline.history_storage(), steady_storage);

    // Resize resets history -> next frame emits reject-history sentinel, following frame resumes.
    pipeline.on_resize(80, 60);
    Client::presentation_clock().set_capture_tick(60, 30);
    pipeline.render_frame(registry, world, camera, 0.5f);
    const auto post_resize_motion = ReadMotionTopDown(
        RenderProbe::Name(pipeline.gbuffer(), pipeline.gbuffer().motion()), 80, 60);
    EXPECT_EQ(post_resize_motion[30u * 80u + 40u],
              WaterMotionNdcToPixels(kWaterRejectHistoryNdc, {80, 60}));

    Client::presentation_clock().set_capture_tick(75, 30);
    pipeline.render_frame(registry, world, camera, 0.5f);
    const auto resumed_motion = ReadMotionTopDown(
        RenderProbe::Name(pipeline.gbuffer(), pipeline.gbuffer().motion()), 80, 60);
    EXPECT_FALSE(RejectsHistory(resumed_motion[30u * 80u + 40u], 80, 60));
    EXPECT_GT(glm::length(resumed_motion[30u * 80u + 40u]), 1e-4f);

    pipeline.shutdown();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

} // namespace
