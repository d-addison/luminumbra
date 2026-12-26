#include "LocalShadowPass.h"

#include "../RenderResourceRegistry.h"
#include "../rhi/GraphicsDevice.h"
#include "PassGlHelpers.h"
#include "ShadowPass.h"
#include "core/Profiler.h"
#include "rendering/Shader.h"

namespace Luminumbra::Rendering {

TerrainSubmitStats LocalShadowPass::execute(RenderResourceRegistry& registry,
                                            const ShadowPass& sun,
                                            const LocalShadowInput& input,
                                            const Rhi::RasterState& caller) {
    LUMIN_PROFILE_ZONE_N("GL LocalShadowPass.execute");
    PassGl::ScopedDebugGroup group("local_shadow");
    m_ready = false;
    TerrainSubmitStats stats;
    if (!input.light || !input.submit_terrain || !sun.shader() || !sun.shader()->IsValid())
        return stats;
    if (!m_targets.depth)
        m_targets = Rhi::create_local_shadow(registry, kLocalShadowSize);
    if (!m_targets.depth)
        return stats;

    m_matrices = LocalShadowFaces(input.light->position, input.light->radius);
    using Planes = glm::vec4[6];
    std::array<Planes, Rhi::kLocalShadowFaces> planes;
    for (std::size_t i = 0; i < planes.size(); ++i)
        PassGl::ExtractFrustumPlanes(m_matrices[i], planes[i], PassGl::ClipDepth::NegativeOneToOne);
    const bool casts =
        input.submit_casters && sun.caster_shader() && sun.caster_shader()->IsValid();
    std::array<Rhi::ShadowLayer, Rhi::kLocalShadowFaces> layers{};
    layers.fill({.depth = true, .caster = casts});

    const auto terrain = [&](int face) {
        const auto index = static_cast<std::size_t>(face);
        const auto drawn = input.submit_terrain(planes[index]);
        stats.visible_chunks += drawn.visible_chunks;
        stats.draws += drawn.draws;
        stats.indices += drawn.indices;
        // The adapter binds no program between this callback and the next view.
        if (input.submit_skinned) {
            const auto skinned = input.submit_skinned(m_matrices[index], planes[index]);
            stats.draws += skinned.draws;
            stats.indices += skinned.indices;
            sun.shader()->use();
        }
    };
    const auto caster = [&](int face) {
        input.submit_casters(*sun.caster_shader(), planes[static_cast<std::size_t>(face)]);
    };
    const Rhi::LocalShadowDraw draw{
        .resources = registry,
        .targets = m_targets,
        .parameters = m_parameters,
        .faces = {.resolution = kLocalShadowSize,
                  .caller = caller,
                  .terrain = sun.shader()->handle(),
                  .caster = casts ? sun.caster_shader()->handle() : Rhi::ProgramHandle{},
                  .matrices = m_matrices,
                  .layers = layers,
                  .submit_terrain = Rhi::ShadowSubmit(terrain),
                  .submit_caster = Rhi::ShadowSubmit(caster)}};
    m_ready = Rhi::current_device().graphics().draw_local_shadow(draw);
    return stats;
}

void LocalShadowPass::destroy(RenderResourceRegistry& registry) {
    Rhi::destroy_local_shadow(registry, m_targets);
    m_ready = false;
}

} // namespace Luminumbra::Rendering
