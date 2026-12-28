#include "WaterPass.h"
#include "../DiagnosticDrawTable.h"
#include "../GBufferTargets.h"
#include "../PassShaderLayouts.h"
#include "../rhi/DrawResources.h"
#include "core/Profiler.h"
#include "rendering/Camera.h"
#include "rendering/PerfLeverEnvironment.h"
#include "rendering/Shader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {

WaterPass::WaterPass() = default;
WaterPass::~WaterPass() = default;

void WaterPass::init_shader(const std::filesystem::path& root_path) {
    m_caustics_valid = false;
    m_motion_written = false;
    m_water_shader =
        std::make_unique<Shader>((root_path / "res/shaders/water.vert").string().c_str(),
                                 (root_path / "res/shaders/water.frag").string().c_str());
    // validate water.frag's sampler bindings (the caustics generator
    // program binds no samplers, so it has no registry entry).
    if (m_water_shader && m_water_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("water");
            layout && !m_water_shader->ValidateLayout(*layout)) {
            m_water_shader.reset();
        }
    }
    m_water_motion_shader =
        std::make_unique<Shader>((root_path / "res/shaders/water_motion.vert").string().c_str(),
                                 (root_path / "res/shaders/water_motion.frag").string().c_str());
    if (m_water_motion_shader && m_water_motion_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("water_motion");
            layout && !m_water_motion_shader->ValidateLayout(*layout)) {
            m_water_motion_shader.reset();
        }
    }
    // offscreen caustics generation reuses the shared fullscreen
    // quad layout (lighting_pass.vert) with the dormant caustics fragment
    // shader.
    m_caustics_shader = std::make_unique<Shader>(
        (root_path / "res/shaders/lighting_pass.vert").string().c_str(),
        (root_path / "res/shaders/caustics_generator.frag").string().c_str());
}

void WaterPass::init_water_fallback_textures(RenderResourceRegistry& registry) {
    m_caustics_valid = false;
    m_registry = &registry;
    m_textures = Rhi::create_water_textures(registry, kCausticsResolution);
    m_inventory = Rhi::water_inventory(registry, m_textures);
}

void WaterPass::destroy_water_fallback_textures(RenderResourceRegistry& registry) {
    m_caustics_valid = false;
    Rhi::destroy_water_textures(registry, m_textures);
    m_inventory = {};
    m_registry = nullptr;
}

void WaterPass::reset_shader() {
    m_caustics_valid = false;
    m_motion_written = false;
    m_water_shader.reset();
    m_water_motion_shader.reset();
    m_caustics_shader.reset();
}

namespace {
struct WaterPassMatrices {
    glm::mat4 unjittered_projection{1.0f};
    glm::mat4 projection{1.0f};
    glm::mat4 view{1.0f};
};

WaterPassMatrices ResolveWaterMatrices(const RenderContext& ctx, const Camera& camera) {
    const glm::mat4 unjittered_projection =
        ctx.projection != glm::mat4(1.0f)
            ? ctx.projection
            : ReversedZPerspective(glm::radians(camera.Zoom),
                                   static_cast<float>(ctx.screen_width) /
                                       static_cast<float>(ctx.screen_height),
                                   camera.GetNearPlane(),
                                   camera.GetFarPlane());
    glm::mat4 projection = ctx.far_world_ladder ? ctx.gbuffer_projection : unjittered_projection;
    if (!ctx.far_world_ladder && (ctx.taau_jitter_ndc.x != 0.0f || ctx.taau_jitter_ndc.y != 0.0f)) {
        projection[2][0] += ctx.taau_jitter_ndc.x;
        projection[2][1] += ctx.taau_jitter_ndc.y;
    }
    const glm::mat4 view = ctx.view != glm::mat4(1.0f) ? ctx.view : camera.GetViewMatrix();
    return {unjittered_projection, projection, view};
}

void WriteWaterMotionUniforms(Shader& shader,
                              const RenderContext& ctx,
                              const WaterPassInput& input,
                              const Camera& camera,
                              const WaterPassMatrices& matrices,
                              const WaterMotionParameters& params,
                              WaterMotionPolicy policy) {
    const bool reject = policy != WaterMotionPolicy::EmitVectors;
    const float delta_time = reject ? 0.0f : (ctx.time_seconds - ctx.prev_time);
    shader.setMat4("u_view", matrices.view);
    shader.setMat4("u_projection", matrices.projection);
    shader.setMat4("u_inverse_view", glm::inverse(matrices.view));
    shader.setMat4("u_inverse_projection", glm::inverse(matrices.projection));
    shader.setMat4("u_unjittered_view_projection", params.unjittered_view_proj);
    shader.setMat4("u_prev_view_projection", ctx.prev_view_proj);
    shader.setVec3("u_camera_pos", camera.Position);
    shader.setVec3("u_prev_camera_pos", reject ? params.eye : params.prev_eye);
    shader.setVec2("u_screen_size", glm::vec2(ctx.internal_w(), ctx.internal_h()));
    shader.setFloat("u_time", ctx.time_seconds);
    shader.setFloat("u_prev_time", reject ? ctx.time_seconds : ctx.prev_time);
    shader.setFloat("u_wave_scale", input.wave_scale);
    shader.setFloat("u_delta_time", delta_time);
    shader.setFloat("u_flow_scale", input.flow_scale);
    shader.setVec2("u_flow_velocity", input.flow_velocity);
    shader.setInt("u_reject_history", reject ? 1 : 0);
}
} // namespace

WaterDrawStats WaterPass::execute(const RenderContext& ctx,
                                  const WaterPassInput& input,
                                  const Camera& camera,
                                  bool capture_visibility_requested) {
    LUMIN_PROFILE_ZONE_N("GL WaterPass.execute");
    const PerfLeverProbe::Interval timing(PerfLeverProbe::Pass::Water);
    m_visibility_mask = {};
    m_caustics_valid = false;
    m_motion_written = false;
    m_last_motion_policy = WaterMotionPolicy::RejectInvalidHistory;
    Shader* draw_shader = m_water_shader.get();
    if (!draw_shader || !draw_shader->IsValid()) {
        if (auto* capture = GBufferDiagnosticCapture::Current()) {
            capture->unsupported(
                "water_shader_unavailable", 0, DiagnosticOwnership::Live, DiagnosticPass::Forward);
            Rhi::water_shader_unavailable();
        }
        return {};
    }
    auto* registry = ctx.registry ? ctx.registry : m_registry;
    if (!registry)
        return {};
    const auto resolved_inputs = Rhi::draw_inputs(ctx, *registry);
    const auto& [scene, depth, quad] = resolved_inputs.shared;
    // Bound: the prepared water draw list, with the exact submission count rule.
    const bool water_draws =
        std::any_of(input.draw_items.begin(), input.draw_items.end(), [](const auto& item) {
            return WaterPreparationDrawConsumes(item.element_count);
        });
    const WaterPreparationConsumers consumers{.water = water_draws,
                                              .capture = capture_visibility_requested};
    Rhi::CausticsDraw caustics{};
    if ((consumers.caustics() || !PerformanceLevers().Enabled(PerfLever::WaterCausticsSkip)) &&
        m_textures.generator && m_caustics_shader && m_caustics_shader->IsValid()) {
        caustics = {m_caustics_shader->handle(),
                    m_textures.generator,
                    quad,
                    kCausticsResolution,
                    ctx.time_seconds};
    }

    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    if (auto* capture = GBufferDiagnosticCapture::Current(); capture && water_draws) {
        Rhi::attach_forward(
            diagnostic_attachment, *registry, scene.target, {ctx.internal_w(), ctx.internal_h()});
        draw_shader = capture->variant(draw_shader, false);
        if (!draw_shader->DeclaredLayout() &&
            !draw_shader->ValidateLayout(*FindPassExpectedLayout("water")))
            return {};
    }
    const WaterPassMatrices matrices = ResolveWaterMatrices(ctx, camera);
    const WaterMotionParameters motion_params{
        .unjittered_view_proj = matrices.unjittered_projection * matrices.view,
        .prev_view_proj = ctx.prev_view_proj,
        .time_seconds = ctx.time_seconds,
        .prev_time_seconds = ctx.prev_time,
        .wave_scale = input.wave_scale,
        .flow_scale = input.flow_scale,
        .flow_velocity = input.flow_velocity,
        .history_valid = ctx.motion_history_valid,
        .surface_servable = input.surface_servable,
        .eye = camera.Position,
        .prev_eye = ctx.prev_eye.value_or(camera.Position),
    };
    const WaterMotionPolicy motion_policy = EvaluateWaterMotionPolicy(motion_params);
    m_last_motion_policy = motion_policy;

    const auto write = [&](Rhi::ProgramHandle) {
        // Set matrices
        draw_shader->setMat4("u_view", matrices.view);
        draw_shader->setMat4("u_projection", matrices.projection);
        draw_shader->setMat4("u_inverse_view", glm::inverse(matrices.view));
        draw_shader->setMat4("u_inverse_projection", glm::inverse(matrices.projection));
        draw_shader->setMat4("u_view_projection", matrices.projection * matrices.view);

        draw_shader->setVec3("u_camera_pos", camera.Position);
        draw_shader->setVec2(
            "u_screen_size",
            glm::vec2(ctx.internal_w(), ctx.internal_h())); // samples the internal scene
        draw_shader->setFloat("u_time", ctx.time_seconds);
        draw_shader->setVec3("u_sun_direction", ctx.sun.direction);
        const auto& cloud = ctx.cloud_state;
        draw_shader->setInt("u_cloudShadowEnabled", cloud.enabled && cloud.shadow_enabled);
        draw_shader->setVec3("u_cloudFieldMap", ctx.cloud_field.map);
        draw_shader->setFloat("u_cloudPlaneHeight", cloud.plane_height);
        draw_shader->setFloat("u_cloudShadowStrength", cloud.shadow_strength);
        draw_shader->setVec3("u_cloudSunDir", cloud.sun_travel_dir);
        draw_shader->setVec3("u_sun_color", ctx.sun.color);
        const glm::vec3 incident =
            incident_light(ctx.sun.color, ctx.sun.direction, ctx.sky_ambient_color);
        draw_shader->setVec3("u_incident_light", incident);
        draw_shader->setVec3(
            "u_sky_color",
            approximate_sky_reflection_color(ctx.sun.intensity, incident, ctx.sky_ambient_color));
        // The far sheet uses the same tints and reflection gain in lighting_pass.frag.
        draw_shader->setVec3("u_shallow_color", glm::vec3(0.06, 0.16, 0.13));
        draw_shader->setVec3("u_deep_color", glm::vec3(0.015, 0.065, 0.095));
        draw_shader->setFloat("u_water_depth_scaler", 0.45f);
        draw_shader->setFloat("u_reflection_power", 0.92f);
    };
    const auto attribute = [](const WaterDrawItem& item) {
        if (auto* capture = GBufferDiagnosticCapture::Current()) {
            // The input contract is a chunk translation, never a guessed asset or GL name.
            // Recover only exact integral coordinates; check bounds before conversion.
            std::array<std::int32_t, 3> chunk{};
            constexpr std::array<int, 3> sizes{CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z};
            glm::mat4 translated(1.0f);
            translated[3] = item.model[3];
            // A refused submission records unsupported coverage and still draws. It writes no
            // identity (the draw must not inherit the previous one) and never throws, so the
            // original draw and the state restore below are unaffected.
            std::string_view refusal;
            if (item.model != translated || item.model[3].w != 1.0f) {
                refusal = "water_submission_transform_unavailable";
            }
            for (int axis = 0; axis < 3 && refusal.empty(); ++axis) {
                const auto index = static_cast<std::size_t>(axis);
                const double coordinate = static_cast<double>(item.model[3][axis]) / sizes[index];
                if (!std::isfinite(coordinate) || std::trunc(coordinate) != coordinate ||
                    // Beyond this range adjacent integer chunks alias in float model origins.
                    coordinate <= -16777216.0 || coordinate >= 16777216.0 ||
                    coordinate < std::numeric_limits<std::int32_t>::min() ||
                    coordinate > std::numeric_limits<std::int32_t>::max()) {
                    refusal = "water_submission_chunk_unavailable";
                    break;
                }
                chunk[index] = static_cast<std::int32_t>(coordinate);
            }
            if (!refusal.empty()) {
                capture->unsupported(
                    refusal, 0, DiagnosticOwnership::Live, DiagnosticPass::Forward);
                capture->clear_current_identity();
            } else {
                // At most three int32 coordinates and one uint32 count: under 96 bytes.
                const std::string mesh_key = "water/chunk/" + std::to_string(chunk[0]) + "/" +
                                             std::to_string(chunk[1]) + "/" +
                                             std::to_string(chunk[2]) + "/indices/" +
                                             std::to_string(item.element_count);
                capture->write_current({.mesh_path = {},
                                        .shader_variant = "water",
                                        .chunk = chunk,
                                        .lod = 0,
                                        .ownership = DiagnosticOwnership::Live,
                                        .pass = DiagnosticPass::Forward,
                                        .provenance = DiagnosticProvenance::Mesh,
                                        .generated_mesh = mesh_key});
            }
        }
    };

    // Some direct hosts only exercise uniforms or diagnostic identities.
    // Once inputs are provisioned, none may silently turn into an unbound slot.
    const bool unbound = !m_registry && (!water_draws || GBufferDiagnosticCapture::Current());
    const Rhi::TextureHandle flow_texture = input.flow_map ? input.flow_map : m_textures.flow;
    const Rhi::SampledTexture textures[] = {
        {"u_opaque_scene_color",
         scene.opaque,
         Rhi::ViewDimension::Image2D,
         unbound || !water_draws},
        {"u_opaque_depth", depth, Rhi::ViewDimension::Image2D, unbound || !water_draws},
        {"u_normal_map", m_textures.normal, Rhi::ViewDimension::Image2D, unbound},
        {"u_flow_map", flow_texture, Rhi::ViewDimension::Image2D, unbound},
        {"u_caustics_texture", m_textures.caustics(), Rhi::ViewDimension::Image2D, unbound},
        {"u_cloudField", ctx.cloud_field.texture, Rhi::ViewDimension::Image2D, true, 15},
        {"u_underwater_texture", m_textures.underwater, Rhi::ViewDimension::Image2D, unbound, 5},
    };
    const Rhi::SampledTexture motion_textures[] = {
        {"u_opaque_depth", depth, Rhi::ViewDimension::Image2D, unbound},
        {"u_flow_map", flow_texture, Rhi::ViewDimension::Image2D, unbound},
    };
    const auto write_motion = [&](Rhi::ProgramHandle) {
        WriteWaterMotionUniforms(
            *m_water_motion_shader, ctx, input, camera, matrices, motion_params, motion_policy);
    };
    Rhi::WaterMotionDraw motion{};
    if (water_draws && input.emit_motion_vectors && resolved_inputs.motion) {
        if (m_water_motion_shader && m_water_motion_shader->IsValid() && m_textures.motion_target) {
            motion = {
                .program = m_water_motion_shader->handle(),
                .target = m_textures.motion_target,
                .motion_vectors = resolved_inputs.motion,
                .textures = motion_textures,
                .write = Rhi::ParameterWriter(write_motion),
            };
        } else {
            m_last_motion_policy = WaterMotionPolicy::RejectUnservableSurface;
            if (auto* capture = GBufferDiagnosticCapture::Current()) {
                capture->unsupported("water_motion_shader_unavailable",
                                     0,
                                     DiagnosticOwnership::Live,
                                     DiagnosticPass::Forward);
            }
        }
    }
    auto result = Rhi::current_device().graphics().draw_water({
        .resources = *registry,
        .program = draw_shader->handle(),
        .target = scene.target,
        .depth = scene.depth,
        .extent = {ctx.internal_w(), ctx.internal_h()},
        .textures = textures,
        .items = input.draw_items,
        .write = Rhi::ParameterWriter(write),
        .attribute = GBufferDiagnosticCapture::Current() ? +attribute : nullptr,
        .caustics = caustics,
        .motion = motion,
        .capture_visibility = capture_visibility_requested && !ctx.frozen_replay &&
                              ctx.fullscreen.scene.depth &&
                              WaterVisibilityMask::valid_extent(ctx.internal_w(), ctx.internal_h()),
    });
    m_visibility_mask = std::move(result.visibility);
    m_caustics_valid = result.generated;
    m_motion_written = result.motion_written;
    if (m_caustics_valid) {
        if (auto* probe = PerfLeverProbe::current)
            ++probe->caustics_draws;
    }
    return result.stats;
}

} // namespace Luminumbra::Rendering
