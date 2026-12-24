#include "../performance/shieldrt_gl_harness.h"
#include "core/IsolationConfig.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/FarLodSystem.h"
#include "rendering/FoliageSway.h"
#include "rendering/GhostingMetrics.h"
#include "rendering/Mesh.h"
#include "rendering/MotionFixtures.h"
#include "rendering/MotionVectors.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/Shader.h"
#include "rendering/passes/FoliagePass.h"
#include "rendering/passes/GBufferPass.h"
#include "rendering/passes/LightingPass.h"
#include "rendering/rhi/DrawResources.h"
#include "rendering/rhi/FoliageDraw.h"

#include <glad/glad.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <optional>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>

namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::Motion;

constexpr float kMaxVectorErrorPx = 1.0f / 16.0f;

GLint GlInt(GLenum key) {
    GLint value = -1;
    glGetIntegerv(key, &value);
    return value;
}

GhostingMetrics CommittedFoliageLimits() {
    const auto manifest = nlohmann::json::parse(
        std::ifstream(LUMINUMBRA_SOURCE_ROOT "/test/rendering/fixtures/motion_reference.json"));
    const auto& row = manifest.at("fixtures").at("foliage");
    return {row.at("trail_px").get<int>(), row.at("max_error").get<int>()};
}

struct ProjectedTriangle {
    std::array<glm::vec2, 3> screen_px{};
    std::array<float, 3> depth{};
    std::array<float, 3> clip_w{};
    std::array<glm::vec3, 3> curr_world{};
    std::array<glm::vec3, 3> prev_world{};
};

std::array<ProjectedTriangle, 4> BuildBladeTriangles(const Rhi::FoliageInstance& blade,
                                                     float amplitude,
                                                     float speed,
                                                     float curr_time,
                                                     float prev_time,
                                                     const glm::mat4& view,
                                                     const glm::mat4& jittered_proj,
                                                     glm::ivec2 extent) {
    constexpr std::array<glm::vec2, 6> kCorners{
        {{-1.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 1.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f}}};
    const glm::vec3 anchor(blade.pos[0], blade.pos[1], blade.pos[2]);
    FoliageSwayParams params{};
    params.wind = {blade.sway[0], blade.sway[1]};
    params.amplitude = amplitude;
    params.speed = speed;
    params.phase = glm::unpackHalf1x16(blade.phase);
    params.height = blade.size[1];
    params.sway_scale = static_cast<float>(blade.color[3]) / 255.0f;
    const float facing = glm::unpackHalf1x16(blade.facing);

    std::array<ProjectedTriangle, 4> triangles{};
    for (int quad = 0; quad < 2; ++quad) {
        const float yaw = facing + (quad == 1 ? 1.5707963f : 0.0f);
        const glm::vec3 card_right(std::cos(yaw), 0.0f, std::sin(yaw));
        const glm::vec3 card_up(0.0f, 1.0f, 0.0f);
        for (int tri = 0; tri < 2; ++tri) {
            auto& out = triangles[static_cast<std::size_t>(quad * 2 + tri)];
            for (int k = 0; k < 3; ++k) {
                const glm::vec2 q = kCorners[static_cast<std::size_t>(tri * 3 + k)];
                const glm::vec3 local =
                    card_right * (q.x * blade.size[0]) + card_up * (q.y * blade.size[1]);
                const glm::vec3 undisplaced = anchor + local;
                const glm::vec3 curr_pos = EvaluateFoliageSway(undisplaced, q.y, params, curr_time);
                const glm::vec3 prev_pos = EvaluateFoliageSway(undisplaced, q.y, params, prev_time);
                const glm::vec4 clip = jittered_proj * (view * glm::vec4(curr_pos, 1.0f));
                const glm::vec3 ndc = glm::vec3(clip) / clip.w;
                out.screen_px[static_cast<std::size_t>(k)] = {
                    (ndc.x * 0.5f + 0.5f) * static_cast<float>(extent.x),
                    (ndc.y * 0.5f + 0.5f) * static_cast<float>(extent.y)};
                out.depth[static_cast<std::size_t>(k)] = ndc.z;
                out.clip_w[static_cast<std::size_t>(k)] = clip.w;
                out.curr_world[static_cast<std::size_t>(k)] = curr_pos;
                out.prev_world[static_cast<std::size_t>(k)] = prev_pos;
            }
        }
    }
    return triangles;
}

std::optional<glm::vec2> ReferenceMotionAtPixel(const std::array<ProjectedTriangle, 4>& triangles,
                                                int ix,
                                                int iy_bottom_left,
                                                float gpu_depth,
                                                const glm::mat4& curr_vp_unjittered,
                                                const glm::mat4& prev_vp_unjittered,
                                                glm::ivec2 extent,
                                                glm::dvec2 curr_jitter_px,
                                                glm::dvec2 prev_jitter_px,
                                                float& matched_depth_error) {
    const glm::vec2 p(static_cast<float>(ix) + 0.5f, static_cast<float>(iy_bottom_left) + 0.5f);
    float best_depth_diff = std::numeric_limits<float>::infinity();
    std::optional<glm::vec2> best_motion;

    for (const auto& tri : triangles) {
        const glm::vec2 a = tri.screen_px[0];
        const glm::vec2 b = tri.screen_px[1];
        const glm::vec2 c = tri.screen_px[2];
        const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
        if (std::abs(area) < 1e-6f) {
            continue;
        }
        const float l0 = ((b.x - p.x) * (c.y - p.y) - (b.y - p.y) * (c.x - p.x)) / area;
        const float l1 = ((c.x - p.x) * (a.y - p.y) - (c.y - p.y) * (a.x - p.x)) / area;
        const float l2 = 1.0f - l0 - l1;
        if (l0 < -1e-4f || l1 < -1e-4f || l2 < -1e-4f) {
            continue;
        }
        const float depth = l0 * tri.depth[0] + l1 * tri.depth[1] + l2 * tri.depth[2];
        const float depth_diff = std::abs(depth - gpu_depth);
        if (depth_diff >= best_depth_diff) {
            continue;
        }
        const float w0 = l0 / tri.clip_w[0];
        const float w1 = l1 / tri.clip_w[1];
        const float w2 = l2 / tri.clip_w[2];
        const float inv_sum = 1.0f / (w0 + w1 + w2);
        const glm::vec3 curr_world =
            (w0 * tri.curr_world[0] + w1 * tri.curr_world[1] + w2 * tri.curr_world[2]) * inv_sum;
        const glm::vec3 prev_world =
            (w0 * tri.prev_world[0] + w1 * tri.prev_world[1] + w2 * tri.prev_world[2]) * inv_sum;
        const glm::vec4 curr_clip = curr_vp_unjittered * glm::vec4(curr_world, 1.0f);
        const glm::vec4 prev_clip = prev_vp_unjittered * glm::vec4(prev_world, 1.0f);
        if (curr_clip.w <= 1e-5f || prev_clip.w <= 1e-5f) {
            continue;
        }
        const glm::dvec2 curr_ndc(static_cast<double>(curr_clip.x) / curr_clip.w,
                                  static_cast<double>(curr_clip.y) / curr_clip.w);
        const glm::dvec2 prev_ndc(static_cast<double>(prev_clip.x) / prev_clip.w,
                                  static_cast<double>(prev_clip.y) / prev_clip.w);
        const glm::dvec2 curr_px((curr_ndc.x * 0.5 + 0.5) * extent.x,
                                 (0.5 - curr_ndc.y * 0.5) * extent.y);
        const glm::dvec2 prev_px((prev_ndc.x * 0.5 + 0.5) * extent.x,
                                 (0.5 - prev_ndc.y * 0.5) * extent.y);
        best_depth_diff = depth_diff;
        best_motion = VectorPixels({curr_px + curr_jitter_px, curr_jitter_px},
                                   {prev_px + prev_jitter_px, prev_jitter_px});
    }
    matched_depth_error = best_depth_diff;
    return best_motion;
}

struct FoliageFrameReadback {
    glm::ivec2 extent{0, 0};
    std::vector<float> depth_bl;      // bottom-left row order
    std::vector<glm::vec2> motion_px; // top-down row order, v1 contract pixels (RG16F)
};

struct FoliageMotionRig {
    RenderResourceRegistry registry;
    LightingPass lighting;
    GBufferPass gbuffer;
    FoliagePass foliage;
    Rhi::FoliageBuffers buffers;
    DirectionalLight sun{};
    CloudRenderState clouds{};
    glm::ivec2 screen_size{64, 48};
    glm::ivec2 render_size{64, 48};

    FoliageMotionRig() {
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        sun.direction = {0.0f, -1.0f, 0.0f};
        sun.color = {1.0f, 1.0f, 1.0f};
        sun.intensity = 1.0f;
        foliage.init_shader(LUMINUMBRA_SOURCE_ROOT);
        buffers.init();
        resize(64, 48, 64, 48);
    }

    ~FoliageMotionRig() {
        glUseProgram(0);
        buffers.reset();
        foliage.reset_shader();
        gbuffer.destroy_gbuffer(registry);
        lighting.destroy_lighting_fbo(registry);
    }

    void resize(int screen_w, int screen_h, int render_w, int render_h) {
        if (RenderProbe::Framebuffer(gbuffer.gbuffer())) {
            gbuffer.destroy_gbuffer(registry);
        }
        if (RenderProbe::Framebuffer(lighting.lighting_fbo())) {
            lighting.destroy_lighting_fbo(registry);
        }
        screen_size = {screen_w, screen_h};
        render_size = {render_w, render_h};
        lighting.init_lighting_fbo(registry,
                                   static_cast<Luminumbra::u32>(render_w),
                                   static_cast<Luminumbra::u32>(render_h));
        gbuffer.init_gbuffer(registry,
                             static_cast<Luminumbra::u32>(render_w),
                             static_cast<Luminumbra::u32>(render_h));
    }

    FoliageFrameReadback draw_blade(const Rhi::FoliageInstance& blade,
                                    const Camera& camera,
                                    const glm::mat4& jittered_proj,
                                    const glm::mat4& prev_vp_unjittered,
                                    glm::vec2 jitter_ndc,
                                    float curr_time,
                                    float prev_time,
                                    float sway_amplitude,
                                    float sway_speed,
                                    bool sway_motion_enabled) {
        const auto lit_fbo = RenderProbe::Framebuffer(lighting.lighting_fbo());
        glBindFramebuffer(GL_FRAMEBUFFER, lit_fbo);
        glViewport(0, 0, render_size.x, render_size.y);
        glClearColor(0.0625f, 0.0625f, 0.0625f, 1.0f);
        glClearDepth(0.0);
        glDepthMask(GL_TRUE);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        constexpr std::array<float, 2> zero_motion{0.0f, 0.0f};
        glClearTexImage(RenderProbe::Name(gbuffer.gbuffer(), gbuffer.gbuffer().motion()),
                        0,
                        GL_RG,
                        GL_FLOAT,
                        zero_motion.data());

        const std::array<Rhi::FoliageInstance, 1> span{blade};
        const std::size_t uploaded = buffers.upload(span);
        EXPECT_EQ(uploaded, 1u);

        const glm::mat4 view = camera.GetViewMatrix();
        const Rhi::FoliageInputs inputs{registry.lit_scene(),
                                        sun,
                                        {0.25f, 0.25f, 0.25f},
                                        {0.0f, -1.0f, 0.0f},
                                        {0.0f, 0.0f, 0.0f},
                                        0.0f,
                                        clouds,
                                        registry.texture("gbuffer_motion")};
        const Rhi::FoliageDraw draw{.resources = registry,
                                    .inputs = inputs,
                                    .extent = {static_cast<Luminumbra::u32>(render_size.x),
                                               static_cast<Luminumbra::u32>(render_size.y)},
                                    .program = foliage.shader()->handle(),
                                    .geometry = buffers.handle(),
                                    .view = view,
                                    .projection = jittered_proj,
                                    .camera = camera.Position,
                                    .time = curr_time,
                                    .sway_amplitude = sway_amplitude,
                                    .sway_speed = sway_speed,
                                    .fade_start = 48.0f,
                                    .fade_end = 96.0f,
                                    .cull_enabled = true,
                                    .instance_limit = 1,
                                    .prev_view_proj = prev_vp_unjittered,
                                    .jitter_ndc = jitter_ndc,
                                    .prev_time = prev_time,
                                    .sway_motion_enabled = sway_motion_enabled};
        const auto result = Rhi::current_device().graphics().draw_foliage(draw);
        EXPECT_EQ(result.draws, 1u);
        EXPECT_EQ(GlInt(GL_DRAW_FRAMEBUFFER_BINDING), static_cast<GLint>(lit_fbo));

        FoliageFrameReadback out;
        out.extent = render_size;
        const std::size_t pixel_count =
            static_cast<std::size_t>(render_size.x) * static_cast<std::size_t>(render_size.y);
        out.depth_bl.resize(pixel_count);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, lit_fbo);
        glReadPixels(
            0, 0, render_size.x, render_size.y, GL_DEPTH_COMPONENT, GL_FLOAT, out.depth_bl.data());

        std::vector<std::uint16_t> raw_motion(pixel_count * 2);
        glGetTextureImage(RenderProbe::Name(gbuffer.gbuffer(), gbuffer.gbuffer().motion()),
                          0,
                          GL_RG,
                          GL_HALF_FLOAT,
                          static_cast<GLsizei>(raw_motion.size() * sizeof(std::uint16_t)),
                          raw_motion.data());
        out.motion_px.resize(pixel_count);
        for (int y_td = 0; y_td < render_size.y; ++y_td) {
            const int y_bl = render_size.y - 1 - y_td;
            for (int x = 0; x < render_size.x; ++x) {
                const std::size_t bl_idx =
                    static_cast<std::size_t>(y_bl) * static_cast<std::size_t>(render_size.x) +
                    static_cast<std::size_t>(x);
                const std::size_t td_idx =
                    static_cast<std::size_t>(y_td) * static_cast<std::size_t>(render_size.x) +
                    static_cast<std::size_t>(x);
                out.motion_px[td_idx] = {glm::unpackHalf1x16(raw_motion[bl_idx * 2]),
                                         glm::unpackHalf1x16(raw_motion[bl_idx * 2 + 1])};
            }
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return out;
    }
};

Rhi::FoliageInstance
MakeGrassBlade(glm::vec3 anchor, glm::vec2 size, glm::vec2 wind, std::uint8_t sway_byte = 255) {
    Rhi::FoliageInstance blade{};
    blade.pos[0] = anchor.x;
    blade.pos[1] = anchor.y;
    blade.pos[2] = anchor.z;
    blade.size[0] = size.x;
    blade.size[1] = size.y;
    blade.color[0] = 64;
    blade.color[1] = 176;
    blade.color[2] = 48;
    blade.color[3] = sway_byte;
    blade.sway[0] = wind.x;
    blade.sway[1] = wind.y;
    blade.phase = glm::packHalf1x16(0.0f);
    blade.facing = glm::packHalf1x16(0.0f);
    blade.rampIndex = 0.0f;
    return blade;
}

TEST(FoliageMotionGl, SwayVectorsMatchCpuReferenceWithinSixteenthPixelAndFailWhenDisabled) {
    luminumbra_shieldrt::HiddenGlContext gl("foliage-motion-sway");
    ASSERT_TRUE(gl.ready()) << gl.error();

    FoliageMotionRig rig;
    ASSERT_TRUE(rig.foliage.shader()->IsValid());

    Camera camera({0.0f, 0.0f, 4.0f}, {0.0f, 1.0f, 0.0f}, -90.0f, 0.0f);
    camera.Zoom = 60.0f;
    const glm::mat4 unjit_proj =
        ReversedZPerspective(glm::radians(camera.Zoom), 64.0f / 48.0f, 0.1f, 100.0f);
    const glm::mat4 unjit_vp = unjit_proj * camera.GetViewMatrix();
    const auto blade = MakeGrassBlade({0.0f, -1.6f, 0.0f}, {1.2f, 3.2f}, {3.0f, 0.0f});
    constexpr float kAmplitude = 0.35f;
    constexpr float kSpeed = 1.8f;
    constexpr std::array<float, kFrameCount> kTimes{0.0f, 0.4f, 0.8f, 1.2f, 1.6f, 2.0f, 2.4f};

    float max_error_enabled = 0.0f;
    float max_error_disabled = 0.0f;
    float max_sway_px = 0.0f;
    std::size_t total_covered = 0;

    for (std::size_t frame = 1; frame < kFrameCount; ++frame) {
        const glm::vec2 jitter_ndc = HaltonJitterNdc(frame, rig.render_size);
        const glm::mat4 jittered_proj = ApplyJitterToPerspective(unjit_proj, jitter_ndc);
        const auto enabled_rb = rig.draw_blade(blade,
                                               camera,
                                               jittered_proj,
                                               unjit_vp,
                                               jitter_ndc,
                                               kTimes[frame],
                                               kTimes[frame - 1],
                                               kAmplitude,
                                               kSpeed,
                                               true);
        const auto disabled_rb = rig.draw_blade(blade,
                                                camera,
                                                jittered_proj,
                                                unjit_vp,
                                                jitter_ndc,
                                                kTimes[frame],
                                                kTimes[frame - 1],
                                                kAmplitude,
                                                kSpeed,
                                                false);
        const auto triangles = BuildBladeTriangles(blade,
                                                   kAmplitude,
                                                   kSpeed,
                                                   kTimes[frame],
                                                   kTimes[frame - 1],
                                                   camera.GetViewMatrix(),
                                                   jittered_proj,
                                                   rig.render_size);
        const glm::dvec2 curr_jitter_px = JitterPixels(frame);
        const glm::dvec2 prev_jitter_px = JitterPixels(frame - 1);

        std::size_t frame_covered = 0;
        for (int y_td = 0; y_td < rig.render_size.y; ++y_td) {
            const int y_bl = rig.render_size.y - 1 - y_td;
            for (int x = 0; x < rig.render_size.x; ++x) {
                const std::size_t bl_idx =
                    static_cast<std::size_t>(y_bl) * static_cast<std::size_t>(rig.render_size.x) +
                    static_cast<std::size_t>(x);
                const float gpu_depth = enabled_rb.depth_bl[bl_idx];
                if (gpu_depth <= 0.0f) {
                    continue;
                }
                ++frame_covered;
                float depth_err = 0.0f;
                const auto ref = ReferenceMotionAtPixel(triangles,
                                                        x,
                                                        y_bl,
                                                        gpu_depth,
                                                        unjit_vp,
                                                        unjit_vp,
                                                        rig.render_size,
                                                        curr_jitter_px,
                                                        prev_jitter_px,
                                                        depth_err);
                if (!ref) {
                    ADD_FAILURE() << "covered pixel (" << x << "," << y_td
                                  << ") missed CPU triangle reference on frame " << frame;
                    continue;
                }
                EXPECT_LT(depth_err, 1e-4f);
                const std::size_t td_idx =
                    static_cast<std::size_t>(y_td) * static_cast<std::size_t>(rig.render_size.x) +
                    static_cast<std::size_t>(x);
                const glm::vec2 gpu_on = enabled_rb.motion_px[td_idx];
                const glm::vec2 gpu_off = disabled_rb.motion_px[td_idx];
                const float err_x = std::abs(gpu_on.x - ref->x);
                const float err_y = std::abs(gpu_on.y - ref->y);
                max_error_enabled = std::max({max_error_enabled, err_x, err_y});
                max_error_disabled = std::max({max_error_disabled,
                                               std::abs(gpu_off.x - ref->x),
                                               std::abs(gpu_off.y - ref->y)});
                max_sway_px = std::max(max_sway_px, std::abs(ref->x));
                EXPECT_LE(err_x, kMaxVectorErrorPx)
                    << "frame=" << frame << " px=(" << x << "," << y_td << ")";
                EXPECT_LE(err_y, kMaxVectorErrorPx)
                    << "frame=" << frame << " px=(" << x << "," << y_td << ")";
            }
        }
        EXPECT_GT(frame_covered, 100u);
        total_covered += frame_covered;
    }

    EXPECT_GT(total_covered, 600u);
    EXPECT_GT(max_sway_px, 1.5f);
    EXPECT_LE(max_error_enabled, kMaxVectorErrorPx);
    // Negative control: disabling sway motion breaks the 1/16 px contract.
    EXPECT_GT(max_error_disabled, 1.5f);
}

TEST(FoliageMotionGl, FoliageFixtureGhostingPassesAndBreachesWhenSwayDisabled) {
    luminumbra_shieldrt::HiddenGlContext gl("foliage-motion-ghosting");
    ASSERT_TRUE(gl.ready()) << gl.error();

    const GhostingMetrics limits = CommittedFoliageLimits();
    FoliageMotionRig rig;
    ASSERT_TRUE(rig.foliage.shader()->IsValid());
    rig.resize(64, 48, 64, 48);

    // Choose camera depth so 1.0 world unit equals exactly 1.0 render pixel at z = 0.
    const float z_cam = 24.0f / std::tan(glm::radians(30.0f));
    Camera camera({0.0f, 0.0f, z_cam}, {0.0f, 1.0f, 0.0f}, -90.0f, 0.0f);
    camera.Zoom = 60.0f;
    const glm::mat4 unjit_proj =
        ReversedZPerspective(glm::radians(camera.Zoom), 64.0f / 48.0f, 0.1f, 200.0f);
    const glm::mat4 unjit_vp = unjit_proj * camera.GetViewMatrix();

    // 32 px tall grass tuft aligned to pixel rows so exact +/-2 px tip steps stay
    // bounded away from half-integer rounding ties across all 7 Halton frames.
    const auto blade = MakeGrassBlade({0.0f, -16.0f, 0.0f}, {12.0f, 32.0f}, {10.0f, 0.0f});
    constexpr float kAmplitude = 1.0f;
    constexpr float kSpeed = 1.0f;
    // disp_x(t) = 6.0 + 4.0 * sin(t) px (maxBend = 14.4 px, never clipped).
    constexpr std::array<float, kFrameCount> kTargetTipPx{
        6.0f, 8.0f, 10.0f, 8.0f, 6.0f, 4.0f, 6.0f};
    std::array<float, kFrameCount> times{};
    for (std::size_t i = 0; i < kFrameCount; ++i) {
        times[i] = std::asin(std::clamp((kTargetTipPx[i] - 6.0f) / 4.0f, -1.0f, 1.0f));
    }

    Reference truth;
    Reference gpu_enabled_ref;
    Reference gpu_disabled_ref;

    for (std::size_t frame = 0; frame < kFrameCount; ++frame) {
        const glm::vec2 jitter_ndc = HaltonJitterNdc(frame, rig.render_size);
        const glm::mat4 jittered_proj = ApplyJitterToPerspective(unjit_proj, jitter_ndc);
        const glm::mat4 prev_vp = frame == 0 ? glm::mat4(0.0f) : unjit_vp;
        const float prev_time = frame == 0 ? times[0] : times[frame - 1];

        const auto enabled_rb = rig.draw_blade(blade,
                                               camera,
                                               jittered_proj,
                                               prev_vp,
                                               jitter_ndc,
                                               times[frame],
                                               prev_time,
                                               kAmplitude,
                                               kSpeed,
                                               true);
        const auto disabled_rb = rig.draw_blade(blade,
                                                camera,
                                                jittered_proj,
                                                prev_vp,
                                                jitter_ndc,
                                                times[frame],
                                                prev_time,
                                                kAmplitude,
                                                kSpeed,
                                                false);
        const auto triangles = BuildBladeTriangles(blade,
                                                   kAmplitude,
                                                   kSpeed,
                                                   times[frame],
                                                   prev_time,
                                                   camera.GetViewMatrix(),
                                                   jittered_proj,
                                                   rig.render_size);
        const glm::dvec2 curr_jitter_px = JitterPixels(frame);
        const glm::dvec2 prev_jitter_px = frame == 0 ? glm::dvec2(0.0) : JitterPixels(frame - 1);

        auto& tf = truth[frame];
        tf.size = rig.render_size;
        if (frame == 0) {
            tf.reset = HistoryReset::FirstVisibility;
        }
        tf.pixels.resize(static_cast<std::size_t>(rig.render_size.x * rig.render_size.y));

        for (int y_td = 0; y_td < rig.render_size.y; ++y_td) {
            const int y_bl = rig.render_size.y - 1 - y_td;
            for (int x = 0; x < rig.render_size.x; ++x) {
                const std::size_t bl_idx =
                    static_cast<std::size_t>(y_bl) * static_cast<std::size_t>(rig.render_size.x) +
                    static_cast<std::size_t>(x);
                const std::size_t td_idx = tf.index({x, y_td});
                auto& px = tf.pixels[td_idx];
                const float gpu_depth = enabled_rb.depth_bl[bl_idx];
                if (gpu_depth > 0.0f) {
                    // Depth rejection hides silhouette errors. Stripes inside the blade share
                    // its depth, so only a correct vector carries them without ghosting.
                    px.luma = x % 4 < 2 ? 176 : 80;
                    px.depth = 128;
                    if (frame > 0) {
                        float depth_err = 0.0f;
                        const auto ref = ReferenceMotionAtPixel(triangles,
                                                                x,
                                                                y_bl,
                                                                gpu_depth,
                                                                unjit_vp,
                                                                unjit_vp,
                                                                rig.render_size,
                                                                curr_jitter_px,
                                                                prev_jitter_px,
                                                                depth_err);
                        if (!ref) {
                            ADD_FAILURE() << "missing CPU reference on covered pixel";
                            continue;
                        }
                        px.motion = *ref;
                        EXPECT_LE(std::abs(enabled_rb.motion_px[td_idx].x - ref->x),
                                  kMaxVectorErrorPx);
                        EXPECT_LE(std::abs(enabled_rb.motion_px[td_idx].y - ref->y),
                                  kMaxVectorErrorPx);
                    }
                } else {
                    px.luma = 16;
                    px.depth = 0;
                    px.motion = glm::vec2(0.0f);
                }
            }
        }
        if (frame > 0) {
            const auto& last = truth[frame - 1];
            for (int y_td = 0; y_td < rig.render_size.y; ++y_td) {
                for (int x = 0; x < rig.render_size.x; ++x) {
                    auto& px = tf.pixels[tf.index({x, y_td})];
                    const glm::ivec2 prev = tf.previous_pixel({x, y_td});
                    px.disoccluded =
                        !last.contains(prev) || last.pixels[last.index(prev)].depth != px.depth;
                    if (px.depth > 0 && !px.disoccluded) {
                        // The stripes are fixed to the blade and move with it.
                        px.luma = last.pixels[last.index(prev)].luma;
                    }
                }
            }
        }

        gpu_enabled_ref[frame] = tf;
        gpu_disabled_ref[frame] = tf;
        for (std::size_t i = 0; i < tf.pixels.size(); ++i) {
            gpu_enabled_ref[frame].pixels[i].motion = enabled_rb.motion_px[i];
            gpu_disabled_ref[frame].pixels[i].motion = disabled_rb.motion_px[i];
        }
    }

    const auto enabled_metrics = MeasureGhosting(truth, Resolve(gpu_enabled_ref));
    ASSERT_TRUE(enabled_metrics.has_value());
    if (!enabled_metrics) {
        return;
    }
    EXPECT_TRUE(enabled_metrics->within(limits))
        << "trail_px=" << enabled_metrics->trail_px << " limit=" << limits.trail_px
        << " max_error=" << enabled_metrics->max_error << " limit=" << limits.max_error;

    // Negative control: with sway vector disabled, ghosting breaches the committed foliage gate.
    const auto disabled_metrics = MeasureGhosting(truth, Resolve(gpu_disabled_ref));
    ASSERT_TRUE(disabled_metrics.has_value());
    if (!disabled_metrics) {
        return;
    }
    EXPECT_FALSE(disabled_metrics->within(limits))
        << "expected sway-disabled ghosting breach; trail_px=" << disabled_metrics->trail_px
        << " max_error=" << disabled_metrics->max_error;
    EXPECT_GT(disabled_metrics->max_error, limits.max_error);
}

TEST(FoliageMotionGl, StationaryBladesAndClutterEmitZeroMotionAcrossHaltonCycle) {
    luminumbra_shieldrt::HiddenGlContext gl("foliage-motion-stationary");
    ASSERT_TRUE(gl.ready()) << gl.error();

    FoliageMotionRig rig;
    ASSERT_TRUE(rig.foliage.shader()->IsValid());

    Camera camera({0.0f, 0.0f, 4.0f}, {0.0f, 1.0f, 0.0f}, -90.0f, 0.0f);
    camera.Zoom = 60.0f;
    const glm::mat4 unjit_proj =
        ReversedZPerspective(glm::radians(camera.Zoom), 64.0f / 48.0f, 0.1f, 100.0f);
    const glm::mat4 unjit_vp = unjit_proj * camera.GetViewMatrix();

    // Non-swaying clutter (sway_byte = 0) under strong wind must still emit zero motion.
    const auto clutter = MakeGrassBlade({0.0f, -1.2f, 0.0f}, {1.0f, 2.4f}, {8.0f, 2.0f}, 0);
    // Calm grass blade (zero wind) must emit zero motion across all 16 Halton phases.
    const auto calm_grass = MakeGrassBlade({0.0f, -1.2f, 0.0f}, {1.0f, 2.4f}, {0.0f, 0.0f}, 255);

    for (const auto& instance : {clutter, calm_grass}) {
        for (std::uint64_t frame = 0; frame < kJitterPeriod; ++frame) {
            const glm::vec2 jitter_ndc = HaltonJitterNdc(frame, rig.render_size);
            const glm::mat4 jittered_proj = ApplyJitterToPerspective(unjit_proj, jitter_ndc);
            const auto rb = rig.draw_blade(instance,
                                           camera,
                                           jittered_proj,
                                           unjit_vp,
                                           jitter_ndc,
                                           2.5f,
                                           1.0f,
                                           0.35f,
                                           1.8f,
                                           true);
            std::size_t covered = 0;
            for (int y_td = 0; y_td < rig.render_size.y; ++y_td) {
                const int y_bl = rig.render_size.y - 1 - y_td;
                for (int x = 0; x < rig.render_size.x; ++x) {
                    const std::size_t bl_idx = static_cast<std::size_t>(y_bl) *
                                                   static_cast<std::size_t>(rig.render_size.x) +
                                               static_cast<std::size_t>(x);
                    if (rb.depth_bl[bl_idx] <= 0.0f) {
                        continue;
                    }
                    ++covered;
                    const std::size_t td_idx = static_cast<std::size_t>(y_td) *
                                                   static_cast<std::size_t>(rig.render_size.x) +
                                               static_cast<std::size_t>(x);
                    EXPECT_EQ(rb.motion_px[td_idx], glm::vec2(0.0f));
                }
            }
            EXPECT_GT(covered, 50u);
        }
    }
}

TEST(FoliageMotionGl, MovingCameraWithWindSwayAndHalfRenderScaleMatchesReference) {
    luminumbra_shieldrt::HiddenGlContext gl("foliage-motion-camera-half-scale");
    ASSERT_TRUE(gl.ready()) << gl.error();

    FoliageMotionRig rig;
    ASSERT_TRUE(rig.foliage.shader()->IsValid());
    // Half internal render scale: 48x36 render target for a 96x72 screen.
    rig.resize(96, 72, 48, 36);

    Camera prev_camera({-0.12f, 0.05f, 4.0f}, {0.0f, 1.0f, 0.0f}, -90.0f, 0.0f);
    Camera curr_camera({0.08f, -0.04f, 4.0f}, {0.0f, 1.0f, 0.0f}, -90.0f, 0.0f);
    prev_camera.Zoom = curr_camera.Zoom = 60.0f;

    const glm::mat4 unjit_proj =
        ReversedZPerspective(glm::radians(60.0f), 96.0f / 72.0f, 0.1f, 100.0f);
    const glm::mat4 curr_unjit_vp = unjit_proj * curr_camera.GetViewMatrix();
    const glm::mat4 prev_unjit_vp = unjit_proj * prev_camera.GetViewMatrix();
    const glm::vec2 jitter_ndc = HaltonJitterNdc(5, rig.render_size);
    const glm::mat4 jittered_proj = ApplyJitterToPerspective(unjit_proj, jitter_ndc);

    const auto blade = MakeGrassBlade({0.0f, -1.5f, 0.0f}, {1.2f, 3.0f}, {3.0f, 0.0f});
    const auto enabled_rb = rig.draw_blade(blade,
                                           curr_camera,
                                           jittered_proj,
                                           prev_unjit_vp,
                                           jitter_ndc,
                                           0.8f,
                                           0.4f,
                                           0.35f,
                                           1.8f,
                                           true);
    const auto disabled_rb = rig.draw_blade(blade,
                                            curr_camera,
                                            jittered_proj,
                                            prev_unjit_vp,
                                            jitter_ndc,
                                            0.8f,
                                            0.4f,
                                            0.35f,
                                            1.8f,
                                            false);
    const auto triangles = BuildBladeTriangles(blade,
                                               0.35f,
                                               1.8f,
                                               0.8f,
                                               0.4f,
                                               curr_camera.GetViewMatrix(),
                                               jittered_proj,
                                               rig.render_size);

    std::size_t covered = 0;
    float max_disabled_err = 0.0f;
    for (int y_td = 0; y_td < rig.render_size.y; ++y_td) {
        const int y_bl = rig.render_size.y - 1 - y_td;
        for (int x = 0; x < rig.render_size.x; ++x) {
            const std::size_t bl_idx =
                static_cast<std::size_t>(y_bl) * static_cast<std::size_t>(rig.render_size.x) +
                static_cast<std::size_t>(x);
            if (enabled_rb.depth_bl[bl_idx] <= 0.0f) {
                continue;
            }
            ++covered;
            float depth_err = 0.0f;
            const auto ref = ReferenceMotionAtPixel(triangles,
                                                    x,
                                                    y_bl,
                                                    enabled_rb.depth_bl[bl_idx],
                                                    curr_unjit_vp,
                                                    prev_unjit_vp,
                                                    rig.render_size,
                                                    JitterPixels(5),
                                                    JitterPixels(4),
                                                    depth_err);
            if (!ref) {
                ADD_FAILURE() << "missing CPU reference on half-scale covered pixel";
                continue;
            }
            const std::size_t td_idx =
                static_cast<std::size_t>(y_td) * static_cast<std::size_t>(rig.render_size.x) +
                static_cast<std::size_t>(x);
            EXPECT_LE(std::abs(enabled_rb.motion_px[td_idx].x - ref->x), kMaxVectorErrorPx);
            EXPECT_LE(std::abs(enabled_rb.motion_px[td_idx].y - ref->y), kMaxVectorErrorPx);
            max_disabled_err =
                std::max(max_disabled_err, std::abs(disabled_rb.motion_px[td_idx].x - ref->x));
        }
    }
    EXPECT_GT(covered, 60u);
    EXPECT_GT(max_disabled_err, 0.5f);
}

TEST(FoliageMotionGl, RhiFoliageDrawRejectsInvalidMotionAttachmentsBeforeBinding) {
    luminumbra_shieldrt::HiddenGlContext gl("foliage-motion-rhi-guards");
    ASSERT_TRUE(gl.ready()) << gl.error();

    FoliageMotionRig rig;
    ASSERT_TRUE(rig.foliage.shader()->IsValid());
    const std::array<Rhi::FoliageInstance, 1> span{
        MakeGrassBlade({0.0f, -1.0f, 0.0f}, {1.0f, 2.0f}, {2.0f, 0.0f})};
    ASSERT_EQ(rig.buffers.upload(span), 1u);

    // Wrong-format texture (RGBA8 instead of RG16F) and wrong-size RG16F texture.
    const auto wrong_format = Rhi::create_color(rig.registry,
                                                "foliage_bad_format",
                                                {64, 48},
                                                Rhi::ColorFormat::RGBA16,
                                                Rhi::Sampling::Nearest,
                                                "test.bad_format");
    const auto wrong_size = Rhi::create_color(rig.registry,
                                              "foliage_bad_size",
                                              {32, 24},
                                              Rhi::ColorFormat::RG16,
                                              Rhi::Sampling::Nearest,
                                              "test.bad_size");
    const auto expired = Rhi::create_color(rig.registry,
                                           "foliage_expired_motion",
                                           {64, 48},
                                           Rhi::ColorFormat::RG16,
                                           Rhi::Sampling::Nearest,
                                           "test.expired");
    ASSERT_TRUE(rig.registry.release(expired));

    const glm::mat4 identity(1.0f);
    Rhi::FoliageInputs inputs{rig.registry.lit_scene(),
                              rig.sun,
                              {0.2f, 0.2f, 0.2f},
                              {0.0f, -1.0f, 0.0f},
                              {0.0f, 0.0f, 0.0f},
                              0.0f,
                              rig.clouds,
                              rig.registry.texture("gbuffer_motion")};
    Rhi::FoliageDraw draw{.resources = rig.registry,
                          .inputs = inputs,
                          .extent = {64, 48},
                          .program = rig.foliage.shader()->handle(),
                          .geometry = rig.buffers.handle(),
                          .view = identity,
                          .projection = identity,
                          .camera = {0.0f, 0.0f, 4.0f},
                          .time = 1.0f,
                          .sway_amplitude = 0.25f,
                          .sway_speed = 1.6f,
                          .fade_start = 48.0f,
                          .fade_end = 96.0f,
                          .cull_enabled = true,
                          .instance_limit = 1};

    auto& encoder = Rhi::current_device().graphics();
    const auto expect_rejected = [&](Rhi::TextureHandle bad_motion) {
        draw.inputs.motion_vectors = bad_motion;
        glUseProgram(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_CULL_FACE);
        EXPECT_EQ(encoder.draw_foliage(draw).draws, 0u);
        EXPECT_EQ(GlInt(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(GlInt(GL_CURRENT_PROGRAM), 0);
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };

    // Independent negative control for each guard.
    expect_rejected(expired);
    expect_rejected(wrong_format);
    expect_rejected(wrong_size);
    expect_rejected(rig.registry.lit_scene().color); // aliasing scene color

    // Valid RG16F handle succeeds and leaves lighting_fbo's COLOR_ATTACHMENT1 untouched.
    draw.inputs.motion_vectors = rig.registry.texture("gbuffer_motion");
    EXPECT_EQ(encoder.draw_foliage(draw).draws, 1u);
    GLint attachment1_type = GL_NONE;
    glGetNamedFramebufferAttachmentParameteriv(
        RenderProbe::Framebuffer(rig.lighting.lighting_fbo()),
        GL_COLOR_ATTACHMENT1,
        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
        &attachment1_type);
    EXPECT_EQ(attachment1_type, GL_NONE);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);

    rig.registry.destroy_owned("foliage_bad_format");
    rig.registry.destroy_owned("foliage_bad_size");
}

TEST(FoliageMotionGl, InstancedTreeSwayMatchesReferenceUnderJitterAndHalfScale) {
    luminumbra_shieldrt::HiddenGlContext gl("tree-sway-motion-half-scale");
    ASSERT_TRUE(gl.ready()) << gl.error();
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);

    RenderResourceRegistry registry;
    GBufferPass gbuffer;
    gbuffer.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
    gbuffer.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);

    // Half render scale (32x24 internal for 64x48 screen) verifies internal_w/internal_h fix.
    constexpr int kScreenW = 64;
    constexpr int kScreenH = 48;
    constexpr int kRenderW = 32;
    constexpr int kRenderH = 24;
    gbuffer.init_gbuffer(registry, kRenderW, kRenderH);
    ASSERT_NE(RenderProbe::Framebuffer(gbuffer.gbuffer()), 0u);

    // Create a flat quad with uniform authored trunk weight (255 -> 1.0) so all vertices
    // share identical wind displacement.
    MeshPayload payload;
    payload.vertices = {
        {{-0.6f, 1.4f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 0.0f}},
        {{0.6f, 1.4f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 0.0f}},
        {{0.6f, 2.6f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 1.0f}},
        {{-0.6f, 2.6f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 1.0f}},
    };
    payload.indices = {0, 1, 2, 0, 2, 3};
    payload.wind = {{255, 0, 0, 0}, {255, 0, 0, 0}, {255, 0, 0, 0}, {255, 0, 0, 0}};
    payload.boundingSphere = {0.0f, 2.0f, 0.0f, 1.5f};
    auto adopted = MeshLoader::Adopt(payload);
    ASSERT_NE(adopted, nullptr);
    ASSERT_TRUE(adopted->hasWind);

    Camera camera({0.0f, 2.0f, 1.5f}, {0.0f, 1.0f, 0.0f}, -90.0f, 0.0f);
    camera.Zoom = 60.0f;
    camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    const glm::mat4 unjit_proj = camera.GetProjectionMatrix(kScreenW, kScreenH);
    const glm::mat4 view = camera.GetViewMatrix();
    const glm::mat4 unjit_vp = unjit_proj * view;
    const glm::vec2 jitter_ndc = HaltonJitterNdc(3, {kRenderW, kRenderH});

    entt::registry entities;
    const auto entity = entities.create();
    auto& xform = entities.emplace<Luminumbra::Components::TransformComponent>(entity);
    xform.position = {0.0f, 0.0f, 0.0f};
    xform.scale = {1.0f, 1.0f, 1.0f};
    auto& comp = entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity);
    comp.meshPath = "test://sway-canopy-quad";
    comp.materialId = 3;
    gbuffer.register_cached_mesh(comp.meshPath, std::move(adopted));

    GLuint lut = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &lut);
    glTextureStorage2D(lut, 1, GL_RGBA8, 1, 4);
    constexpr auto lut_bytes = std::to_array<std::uint8_t>(
        {64, 128, 64, 0, 64, 128, 64, 0, 64, 128, 64, 0, 64, 128, 64, 0});
    glTextureSubImage2D(lut, 0, 0, 0, 1, 4, GL_RGBA, GL_UNSIGNED_BYTE, lut_bytes.data());
    glTextureParameteri(lut, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(lut, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    GLuint array_tex = 0;
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &array_tex);
    glTextureStorage3D(array_tex, 1, GL_RGBA8, 1, 1, 1);
    constexpr std::array<std::uint8_t, 4> tex_bytes{128, 180, 96, 255};
    glTextureSubImage3D(
        array_tex, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, tex_bytes.data());
    glTextureParameteri(array_tex, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(array_tex, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    SubmittedLiveTerrain support;
    support.add_origin({0.0f, 0.0f, 0.0f});
    glm::vec4 planes[6]{};
    // Wide frustum planes so the test quad is never culled.
    for (auto& plane : planes) {
        plane = {0.0f, 0.0f, 0.0f, 1.0f};
    }

    RenderContext ctx;
    ctx.camera = &camera;
    ctx.registry = &registry;
    ctx.screen_width = kScreenW;
    ctx.screen_height = kScreenH;
    ctx.internal_width = kRenderW;
    ctx.internal_height = kRenderH;
    ctx.frustum_planes = planes;
    ctx.isolation = &isolation;
    ctx.taau_jitter_ndc = jitter_ndc;
    ctx.prev_view_proj = unjit_vp;
    ctx.set_gbuffer_depth_contract(true, unjit_proj, jitter_ndc);
    ctx.material_lut = RenderProbe::Texture(ctx, "material_lut", lut);
    ctx.terrain_textures = RenderProbe::Array(*ctx.registry, "terrain_textures", array_tex);
    ctx.terrain_normals = ctx.terrain_textures;

    GBufferPassInput input;
    input.root_path = LUMINUMBRA_SOURCE_ROOT;
    input.resident_live_terrain = &support;
    input.far_selection =
        SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None);
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    input.submit_ladder = [](const FarWorldPrepareDraw&) {
        return FarWorldSubmitStats{};
    };

    const auto render_center_motion = [&](float curr_t, float prev_t) {
        ctx.time_seconds = curr_t;
        ctx.prev_time = prev_t;
        glDisable(GL_BLEND);
        glDisable(GL_DITHER);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glViewport(0, 0, kRenderW, kRenderH);
        const auto stats = gbuffer.execute(ctx, entities, input, {.cull_enabled = 0});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(stats.invalid_program_refusals, 0u);
        const std::size_t pixel_count = static_cast<std::size_t>(kRenderW * kRenderH);
        std::vector<float> depth(pixel_count);
        glGetTextureImage(RenderProbe::DepthImage(gbuffer.gbuffer()),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(depth.size() * sizeof(float)),
                          depth.data());
        const std::size_t center =
            static_cast<std::size_t>((kRenderH / 2) * kRenderW + (kRenderW / 2));
        EXPECT_GT(depth[center], 0.0f);
        std::vector<std::uint16_t> motion(pixel_count * 2);
        glGetTextureImage(RenderProbe::Name(gbuffer.gbuffer(), gbuffer.gbuffer().motion()),
                          0,
                          GL_RG,
                          GL_HALF_FLOAT,
                          static_cast<GLsizei>(motion.size() * sizeof(std::uint16_t)),
                          motion.data());
        return glm::vec2(glm::unpackHalf1x16(motion[center * 2]),
                         glm::unpackHalf1x16(motion[center * 2 + 1]));
    };

    const glm::vec2 gpu_enabled = render_center_motion(1.0f, 0.0f);
    const glm::vec2 gpu_disabled = render_center_motion(1.0f, 1.0f);

    TreeWindParams tree_params{};
    tree_params.instance_origin_xz = {0.0f, 0.0f};
    tree_params.wind_weights = {1.0f, 0.0f, 0.0f, 0.0f};
    tree_params.wind_strength = 1.0f;
    tree_params.has_wind = true;
    const glm::vec3 disp_curr = EvaluateTreeWindSway({0.0f, 2.0f, 0.0f}, tree_params, 1.0f);
    const glm::vec3 disp_prev = EvaluateTreeWindSway({0.0f, 2.0f, 0.0f}, tree_params, 0.0f);
    // Reconstruct the exact world point at the center pixel (16.5, 12.5) after jitter.
    const glm::vec2 center_ndc_unjit(
        (static_cast<float>(kRenderW / 2) + 0.5f) / static_cast<float>(kRenderW) * 2.0f - 1.0f +
            jitter_ndc.x,
        (static_cast<float>(kRenderH / 2) + 0.5f) / static_cast<float>(kRenderH) * 2.0f - 1.0f +
            jitter_ndc.y);
    const float z_curr = disp_curr.z;
    const float d_curr = camera.Position.z - z_curr;
    const glm::vec3 curr_world(center_ndc_unjit.x * d_curr / unjit_proj[0][0],
                               camera.Position.y + center_ndc_unjit.y * d_curr / unjit_proj[1][1],
                               z_curr);
    const glm::vec3 prev_world = curr_world + (disp_prev - disp_curr);
    const glm::vec4 prev_clip = unjit_vp * glm::vec4(prev_world, 1.0f);
    const glm::vec2 expected_ndc = center_ndc_unjit - glm::vec2(prev_clip) / prev_clip.w;
    const glm::vec2 expected_px = NdcMotionToContractPixels(expected_ndc, {kRenderW, kRenderH});

    EXPECT_GT(std::abs(expected_px.x), 0.5f);
    EXPECT_LE(std::abs(gpu_enabled.x - expected_px.x), kMaxVectorErrorPx);
    EXPECT_LE(std::abs(gpu_enabled.y - expected_px.y), kMaxVectorErrorPx);
    // Negative control: disabling sway (prev_time == curr_time) yields ~0 and fails 1/16 px.
    EXPECT_GT(std::abs(gpu_disabled.x - expected_px.x), 0.5f);

    glDeleteTextures(1, &lut);
    glDeleteTextures(1, &array_tex);
    gbuffer.reset_shaders();
    gbuffer.destroy_instanced_static_mesh();
    gbuffer.destroy_gbuffer(registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

} // namespace
