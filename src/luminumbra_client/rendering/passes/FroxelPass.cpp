#include "FroxelPass.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "rendering/rhi/GraphicsDevice.h"

#include "../FroxelGrid.h"
#include "core/Log.h"
#include "rendering/Camera.h"

#include <cmath>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <sstream>
#include <string>
#include <utility>

namespace Luminumbra::Rendering {

// Shared with the pipeline's luminance-meter compute stage.
Rhi::Program create_compute_program(const char* compute_source);

namespace {

// One initialization owns exactly two programs and two fixed-grid volumes.
// Unwind and every refusal release only resources created by this attempt.
struct PendingFroxelResources {
    Rhi::Program inject{};
    Rhi::Program integrate{};
    Rhi::StorageImage scatter;
    Rhi::StorageImage integrated;
};

} // namespace

FroxelPass::FroxelPass() = default;
FroxelPass::~FroxelPass() = default;

bool FroxelPass::ensure_initialized(const RenderContext& ctx,
                                    const std::filesystem::path& root_path) {
    if (m_initialization_state == InitializationState::Failed)
        return false;
    if (m_initialization_state == InitializationState::Uninitialized) {
        if (ctx.frozen_replay)
            return false;
        // Latch even an exception; only an explicit destroy permits a retry.
        m_initialization_state = InitializationState::Failed;
        PendingFroxelResources pending;
        // Lazy init: both kernels + both 3D volumes, together.
        auto load_comp = [&](const char* rel) -> Rhi::Program {
            Filesystem::ContentInput file(std::filesystem::path(root_path) / rel);
            if (!file) {
                LUMINUMBRA_CORE_ERROR("froxel: missing {}", rel);
                return {};
            }
            std::stringstream source;
            source << file.rdbuf();
            if (file.bad() || source.fail())
                return {};
            return create_compute_program(source.str().c_str());
        };
        pending.inject = load_comp("res/shaders/froxel_inject.comp");
        pending.integrate = load_comp("res/shaders/froxel_integrate.comp");
        if (!pending.inject || !pending.integrate) {
            LUMINUMBRA_CORE_ERROR("froxel: kernel compile failed; volumetrics disabled");
            return false;
        }
        pending.inject.label("shader.froxel_inject");
        pending.integrate.label("shader.froxel_integrate");
        using Rhi::ValueType;
        if (!Rhi::prepare_compute(
                pending.inject.handle(),
                {.name = "froxel_inject",
                 .samples = {{"u_shadowCascades", Rhi::ViewDimension::Array2D, true},
                             {"u_shadowTintCascades", Rhi::ViewDimension::Array2D, true}},
                 .images = {{Rhi::ImageFormat::Rgba16Float,
                             Rhi::Access::Write,
                             Rhi::ViewDimension::Volume3D}},
                 .constants = {{"u_shadowTintEnabled", ValueType::Int},
                               {"u_cascadeSplits", ValueType::Float4},
                               {"u_inverseView", ValueType::Matrix4},
                               {"u_cameraPos", ValueType::Float3},
                               {"u_tanHalfFovY", ValueType::Float},
                               {"u_aspect", ValueType::Float},
                               {"u_sunDirection", ValueType::Float3},
                               {"u_sunColor", ValueType::Float3},
                               {"u_ambientColor", ValueType::Float3},
                               {"u_baseDensity", ValueType::Float},
                               {"u_baseHeight", ValueType::Float},
                               {"u_densityFalloff", ValueType::Float},
                               {"u_lightSpaceMatrices[0]", ValueType::Matrix4, true},
                               {"u_lightSpaceMatrices[1]", ValueType::Matrix4, true},
                               {"u_lightSpaceMatrices[2]", ValueType::Matrix4, true},
                               {"u_lightSpaceMatrices[3]", ValueType::Matrix4, true}}}) ||
            !Rhi::prepare_compute(pending.integrate.handle(),
                                  {.images = {{Rhi::ImageFormat::Rgba16Float,
                                               Rhi::Access::Read,
                                               Rhi::ViewDimension::Volume3D},
                                              {Rhi::ImageFormat::Rgba16Float,
                                               Rhi::Access::Write,
                                               Rhi::ViewDimension::Volume3D}}}))
            return false;
        auto make_volume = [](Rhi::StorageImage& image, const char* label) {
            return image.allocate({Rhi::ImageFormat::Rgba16Float,
                                   Froxel::kGridX,
                                   Froxel::kGridY,
                                   Froxel::kGridZ,
                                   1,
                                   Rhi::ViewDimension::Volume3D},
                                  label);
        };
        if (!make_volume(pending.scatter, "froxel.scatter") ||
            !make_volume(pending.integrated, "froxel.integrated")) {
            LUMINUMBRA_CORE_ERROR("froxel: volume allocation failed; volumetrics disabled");
            return false;
        }
        m_inject_program = std::move(pending.inject);
        m_integrate_program = std::move(pending.integrate);
        m_scatter_tex = std::move(pending.scatter);
        m_integrated_tex = std::move(pending.integrated);
        m_initialization_state = InitializationState::Ready;
    }
    return true;
}

bool FroxelPass::prewarm(const RenderContext& ctx, const std::filesystem::path& root_path) {
    LUMIN_PROFILE_ZONE_N("GL FroxelPass.prewarm");
    // Same gates as the first injection: quality 0 is a zero-GL no-op, a latched failure
    // stays latched, and frozen replay never initializes.
    if (ctx.volumetric_quality <= 0) {
        return true;
    }
    return ensure_initialized(ctx, root_path);
}

bool FroxelPass::execute_inject(const RenderContext& ctx, const std::filesystem::path& root_path) {
    LUMIN_PROFILE_ZONE_N("GL FroxelPass.execute_inject");
    //  rendering: per-froxel media density + in-scatter into
    // the scatter volume, sampling the shadow depth AND the  tint cascade so
    // stained glass throws COLORED shafts. Quality 0 = zero-GL no-op.
    if (ctx.volumetric_quality <= 0) {
        return true;
    }
    if (!ensure_initialized(ctx, root_path)) {
        return false;
    }

    const std::array<Rhi::SampleView, 2> shadows{
        {{ctx.shadow_depth_array}, {ctx.shadow_tint_array}}};
    const Rhi::StorageView output[]{{m_scatter_tex.handle(), 0, Rhi::NextUse::Storage}};
    const Camera& camera = *ctx.camera;
    // Match the valley mist's low-sun window. The sun intensity is the daylight
    // envelope, so the extra extinction lifts again as the sun sets.
    const float low_sun = (1.0f - glm::smoothstep(0.08f, 0.42f, -ctx.sun.direction.y)) *
                          glm::clamp(ctx.sun.intensity, 0.0f, 1.0f);
    const float base_density = glm::mix(0.0018f, 0.010f, low_sun);
    // Preserve the toward-sun convention, medium and partial cascade updates.
    std::array<Rhi::ComputeValue, 16> constants{shadows[1].texture ? 1 : 0,
                                                ctx.cascade_splits,
                                                glm::inverse(camera.GetViewMatrix()),
                                                camera.Position,
                                                std::tan(glm::radians(camera.Zoom) * 0.5f),
                                                static_cast<float>(ctx.screen_width) /
                                                    static_cast<float>(ctx.screen_height),
                                                -ctx.sun.direction,
                                                ctx.sun.color,
                                                ctx.sky_ambient_color,
                                                base_density,
                                                22.0f,
                                                0.05f};
    if (ctx.light_space_matrices) {
        for (std::size_t i = 0; i < 4 && i < ctx.light_space_matrices->size(); ++i)
            constants[12 + i] = (*ctx.light_space_matrices)[i];
    }
    return Rhi::current_device().graphics().dispatch({.program = m_inject_program.handle(),
                                                      .x = Froxel::kGridX / 8,
                                                      .y = Froxel::kGridY / 8 + 1,
                                                      .z = Froxel::kGridZ,
                                                      .resources = ctx.registry,
                                                      .samples = shadows,
                                                      .images = output,
                                                      .constants = constants,
                                                      .preserve_for_replay = true});
}

void FroxelPass::execute_integrate(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL FroxelPass.execute_integrate");
    //  rendering: front-to-back march of the scatter volume —
    // per-column accumulated in-scatter L + transmittance T.
    if (ctx.volumetric_quality <= 0 || m_initialization_state != InitializationState::Ready) {
        return;
    }
    const Rhi::StorageView volumes[]{{m_scatter_tex.handle(), 0, Rhi::NextUse::None},
                                     {m_integrated_tex.handle(), 0, Rhi::NextUse::Sample}};
    (void)Rhi::current_device().graphics().dispatch({.program = m_integrate_program.handle(),
                                                     .x = Froxel::kGridX / 8,
                                                     .y = Froxel::kGridY / 8 + 1,
                                                     .images = volumes,
                                                     .preserve_for_replay = true});
}

void FroxelPass::destroy() {
    m_inject_program.reset();
    m_integrate_program.reset();
    m_scatter_tex.reset();
    m_integrated_tex.reset();
    m_initialization_state = InitializationState::Uninitialized;
}

} // namespace Luminumbra::Rendering
