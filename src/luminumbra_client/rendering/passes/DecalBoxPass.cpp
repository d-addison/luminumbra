#include "DecalBoxPass.h"

#include "../RenderContext.h"
#include "../Shader.h"
#include "core/Profiler.h"

#include <algorithm>
#include <array>

namespace Luminumbra::Rendering {
namespace {
// Terrain material ids 1 to 5 (g_buffer.frag) are ground. Everything else, water and plants
// included, keeps a zero mask and receives nothing.
constexpr std::uint32_t kFirstTerrainMaterial = 1;
constexpr std::uint32_t kLastTerrainMaterial = 5;
constexpr const char* kTerrainClass = "earth";

glm::vec3 CameraPosition(const glm::mat4& view) {
    return glm::vec3(glm::inverse(view)[3]);
}

std::array<Materials::DecalFrustumPlane, 6> FrustumPlanes(const glm::mat4& view_projection) {
    // Gribb-Hartmann extraction. Reversed-Z and the standard projection both give a symmetric
    // left, right, bottom, top set; near and far are skipped because the distance cap bounds depth.
    const glm::mat4 m = glm::transpose(view_projection);
    const std::array<glm::vec4, 4> sides = {m[3] + m[0], m[3] - m[0], m[3] + m[1], m[3] - m[1]};
    std::array<Materials::DecalFrustumPlane, 6> planes{};
    for (std::size_t i = 0; i < sides.size(); ++i) {
        const float length = glm::length(glm::vec3(sides[i]));
        const glm::vec4 plane = length > 0.0f ? sides[i] / length : sides[i];
        planes[i] = {plane.x, plane.y, plane.z, plane.w};
    }
    return planes;
}
} // namespace

DecalBoxPass::DecalBoxPass() = default;
DecalBoxPass::~DecalBoxPass() = default;

void DecalBoxPass::init_shader(const std::filesystem::path& root_path) {
    const std::string vert = (root_path / "res/shaders/decal_box.vert").string();
    const std::string frag = (root_path / "res/shaders/decal_box.frag").string();
    m_shader = std::make_unique<Shader>(vert.c_str(), frag.c_str());
    if (m_shader && !m_shader->IsValid())
        m_shader.reset();
}

void DecalBoxPass::init_buffers() {
    m_draw.init_buffers();
    if (m_manifest)
        configure(*m_manifest);
}

void DecalBoxPass::destroy_buffers() {
    m_draw.destroy_buffers();
}

void DecalBoxPass::reset_shader() {
    m_shader.reset();
}

void DecalBoxPass::configure(const Materials::DecalManifest& manifest) {
    m_manifest = &manifest;
    const auto atlas = Materials::BakeProceduralAtlas(manifest);
    m_draw.upload_atlas(atlas.width, atlas.height, atlas.rgba);
    std::array<std::uint16_t, Rhi::kDecalReceiverTableSize> table{};
    const std::uint16_t terrain = manifest.ClassBit(kTerrainClass);
    for (std::uint32_t id = kFirstTerrainMaterial; id <= kLastTerrainMaterial; ++id)
        table[id] = terrain;
    m_draw.upload_receiver_table(table);
}

void DecalBoxPass::execute(const RenderContext& ctx,
                           const GBuffer& gbuffer,
                           const glm::mat4& view) {
    LUMIN_PROFILE_ZONE_N("GL DecalBoxPass.execute");
    m_stats = {};
    m_stats.submitted = static_cast<std::uint32_t>(m_instances.size());
    if (!active() || !m_shader || !m_shader->IsValid() || !m_draw.ready())
        return;

    // Deterministic budget: distance and frustum cull, then the nearest N by count.
    std::vector<Materials::DecalCandidate> candidates;
    candidates.reserve(m_instances.size());
    for (const auto& instance : m_instances)
        candidates.push_back(DecalCandidateFor(instance));
    const glm::vec3 eye = CameraPosition(view);
    const auto planes = FrustumPlanes(ctx.gbuffer_projection * view);
    const auto selection = Materials::SelectDecals(
        candidates, {eye.x, eye.y, eye.z}, Materials::BudgetFor(m_quality), planes);
    m_stats.culled_by_distance = selection.culledByDistance;
    m_stats.culled_by_frustum = selection.culledByFrustum;
    m_stats.culled_by_cap = selection.culledByCap;
    if (selection.indices.empty())
        return;

    std::vector<Rhi::DecalBoxInstance> gpu;
    gpu.reserve(selection.indices.size());
    for (const std::uint32_t index : selection.indices)
        gpu.push_back(MakeDecalBoxInstance(*m_manifest, m_instances[index], view));

    if (!m_draw.begin(gbuffer, ctx.internal_width, ctx.internal_height))
        return;
    m_shader->use();
    m_shader->setInt("u_gPosition", 0);
    m_shader->setInt("u_gDepth", 1);
    m_shader->setInt("u_normalCopy", 2);
    m_shader->setInt("u_authoredSurface", 3);
    m_shader->setInt("u_decalAtlas", 4);
    m_shader->setInt("u_receiverLut", 5);
    m_shader->setInt("u_authoredReceiverMask", static_cast<int>(m_authored_mask));
    m_shader->setInt("u_farWorldLadder", ctx.far_world_ladder ? 1 : 0);
    m_shader->setMat4("u_gbufferInverseProjection", ctx.gbuffer_inverse_projection);
    m_shader->setMat4("u_projection", ctx.gbuffer_projection);

    constexpr std::array<Rhi::DecalBoxPass, 3> passes = {Rhi::DecalBoxPass::Colour,
                                                         Rhi::DecalBoxPass::RoughnessPlus,
                                                         Rhi::DecalBoxPass::RoughnessMinus};
    for (std::size_t first = 0; first < gpu.size(); first += Rhi::kDecalBatchSize) {
        const std::size_t count = std::min<std::size_t>(Rhi::kDecalBatchSize, gpu.size() - first);
        const std::span<const Rhi::DecalBoxInstance> batch(gpu.data() + first, count);
        const bool any_plus = std::any_of(
            batch.begin(), batch.end(), [](const auto& d) { return d.shape[1] > 0.0f; });
        const bool any_minus = std::any_of(
            batch.begin(), batch.end(), [](const auto& d) { return d.shape[1] < 0.0f; });
        for (const Rhi::DecalBoxPass pass : passes) {
            if ((pass == Rhi::DecalBoxPass::RoughnessPlus && !any_plus) ||
                (pass == Rhi::DecalBoxPass::RoughnessMinus && !any_minus))
                continue;
            m_shader->setInt("u_decalPass", static_cast<int>(pass));
            m_draw.draw(batch, pass);
            ++m_stats.draw_calls;
        }
    }
    m_stats.drawn = static_cast<std::uint32_t>(gpu.size());
    m_draw.end();
}

} // namespace Luminumbra::Rendering
