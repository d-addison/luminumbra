#include "PlantProcgenPass.h"
#include "../DiagnosticDrawTable.h"
#include "../GBufferTargets.h"
#include "../SurfaceWeatherFrame.h"
#include "core/Profiler.h"

#include "rendering/Camera.h"
#include "rendering/Shader.h"

#include <glm/gtc/matrix_transform.hpp>

#include <optional>

namespace Luminumbra::Rendering {

PlantProcgenPass::PlantProcgenPass() = default;
PlantProcgenPass::~PlantProcgenPass() = default;

void PlantProcgenPass::init_shader(const std::filesystem::path& root_path) {
    const std::string vert = (root_path / "res/shaders/plant_procgen.vert").string();
    const std::string frag = (root_path / "res/shaders/plant_procgen.frag").string();
    m_shader = std::make_unique<Shader>(vert.c_str(), frag.c_str());
}

void PlantProcgenPass::init_buffers() {
    m_draw.init_buffers();
}

void PlantProcgenPass::destroy_buffers() {
    m_draw.destroy_buffers();
}

void PlantProcgenPass::reset_shader() {
    m_shader.reset();
}

void PlantProcgenPass::set_plants(const std::vector<Vertex>& vertices,
                                  const std::vector<std::uint32_t>& indices,
                                  std::uint64_t signature) {
    m_draw.set_plants(vertices, indices, signature);
}

void PlantProcgenPass::execute(const RenderContext& ctx, const Camera& camera) {
    LUMIN_PROFILE_ZONE_N("GL PlantProcgenPass.execute");
    if (!m_enabled || index_count() == 0) {
        return;
    }
    if (!m_shader || !m_shader->IsValid()) {
        return;
    }

    const glm::mat4 view = camera.GetViewMatrix();
    const glm::mat4 projection =
        ctx.far_world_ladder ? ctx.gbuffer_projection
                             : camera.GetProjectionMatrix(static_cast<int>(ctx.screen_width),
                                                          static_cast<int>(ctx.screen_height));

    Shader* draw_shader = m_shader.get();
    std::optional<GBufferDiagnosticAttachment> diagnostic_attachment;
    auto draw = m_draw.prepare(ctx, draw_shader->handle(), diagnostic_attachment);
    if (!draw.has_value())
        return;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        draw_shader = capture->variant(draw_shader, false);
        draw->program = draw_shader->handle();
    }
    if (!draw_shader->DeclaredLayout() &&
        !draw_shader->ValidateLayout({"plant_procgen", {}, {}, {}}))
        return;

    const auto write = [&](Rhi::ProgramHandle) {
        if (draw_shader != m_shader.get()) {
            draw_shader->setMat4("projection", projection);
        } else {
            m_shader->setMat4("projection", projection);
        }
        draw_shader->setMat4("view", view);
        draw_shader->setMat4("u_view", view);
        UploadSurfaceWeather(*draw_shader, ctx.surface_weather, "wood_dry");
        draw_shader->setMat3("u_normalViewMatrix", glm::mat3(view));
        draw_shader->setFloat("u_time", ctx.time_seconds); // render-only leaf sway
        draw_shader->setFloat("u_windStrength", 1.0f);
        // This pass now draws ONLY the gameplay marker octahedra (creatures / foragers /
        // crystals). Make them self-luminous beacons so they read as glowing motes in dark
        // caves where there is no sky light. Packed into gNormalMaterial.b; the lighting
        // pass adds an albedo-tinted glow faded by daylight. (Default uniform is 0.0, so
        // the G-buffer is pixel-identical whenever this is not set.)
        draw_shader->setFloat("u_markerEmissive", 0.55f);

        if (auto* capture = GBufferDiagnosticCapture::Current()) {
            // Fixed numeric inputs keep this actual uploaded-batch key below 96 bytes.
            const std::string mesh_key = "plants/batch/" + std::to_string(signature()) +
                                         "/indices/" + std::to_string(index_count());
            capture->write(*draw_shader,
                           {.mesh_path = {},
                            .shader_variant = "plant_procgen",
                            .chunk = {},
                            .lod = 0,
                            .ownership = DiagnosticOwnership::Live,
                            .pass = DiagnosticPass::GBuffer,
                            .provenance = DiagnosticProvenance::Mesh,
                            .generated_mesh = mesh_key});
        }
    };
    draw->write = Rhi::ParameterWriter(write);
    if (!Rhi::current_device().graphics().draw_scene(*draw)) {
        if (auto* capture = GBufferDiagnosticCapture::Current())
            capture->abort();
    }
}

} // namespace Luminumbra::Rendering
