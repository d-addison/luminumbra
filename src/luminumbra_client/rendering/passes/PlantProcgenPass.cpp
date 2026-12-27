#include "PlantProcgenPass.h"
#include "../DiagnosticDrawTable.h"
#include "../GBufferTargets.h"
#include "../SurfaceWeatherFrame.h"
#include "core/Log.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#include "rendering/Camera.h"
#include "rendering/Shader.h"
#include "rendering/rhi/Compute.h"

#include <glm/gtc/matrix_transform.hpp>

#include <optional>
#include <sstream>
#include <utility>

namespace Luminumbra::Rendering {

PlantProcgenPass::PlantProcgenPass() = default;
PlantProcgenPass::~PlantProcgenPass() = default;

void PlantProcgenPass::init_shader(const std::filesystem::path& root_path) {
    const std::string vert = (root_path / "res/shaders/plant_procgen.vert").string();
    const std::string frag = (root_path / "res/shaders/plant_procgen.frag").string();
    m_shader = std::make_unique<Shader>(vert.c_str(), frag.c_str());

    m_scale_program.reset();
    m_grow_program.reset();
    // Each kernel is optional. Without the scale kernel the plants are composed on
    // the CPU; without the growth kernel a stage change shows at once.
    const auto compile =
        [&](const char* file, const char* label, const char* without, Rhi::ComputeLayout layout) {
            Filesystem::ContentInput input(root_path / "res/shaders" / file);
            if (!input) {
                LUMINUMBRA_CORE_WARN("Missing {} kernel, {}", label, without);
                return Rhi::Program{};
            }
            std::ostringstream source;
            source << input.rdbuf();
            auto result = CreateCachedComputeProgram(source.str());
            layout.name = label;
            if (!result.program ||
                !Rhi::prepare_compute(result.program.handle(), std::move(layout))) {
                LUMINUMBRA_CORE_WARN("{} kernel unavailable, {}: {}", label, without, result.log);
                return Rhi::Program{};
            }
            result.program.label(std::string("shader.") + label);
            return std::move(result.program);
        };
    m_scale_program = compile("plant_scale.comp",
                              "plant_scale",
                              "using CPU composition",
                              {.buffers = {{0, Rhi::Access::Read, sizeof(Vec3)},
                                           {1, Rhi::Access::Read, sizeof(Rhi::PlantScale)},
                                           {2, Rhi::Access::Write, sizeof(Vertex)}},
                               .constants = {{"u_liveBase", Rhi::ValueType::Uint}}});
    m_grow_program = compile("plant_grow.comp",
                             "plant_grow",
                             "stage changes show at once",
                             {.buffers = {{0, Rhi::Access::Read, sizeof(Vec3)},
                                          {1, Rhi::Access::Read, sizeof(Rhi::PlantGrow)},
                                          {2, Rhi::Access::Write, sizeof(Vertex)},
                                          {3, Rhi::Access::Read, sizeof(float)},
                                          {4, Rhi::Access::Read, 2 * sizeof(std::uint32_t)}},
                              .constants = {{"u_liveBase", Rhi::ValueType::Uint}}});
}

void PlantProcgenPass::init_buffers() {
    m_draw.init_buffers();
}

void PlantProcgenPass::destroy_buffers() {
    m_draw.destroy_buffers();
}

void PlantProcgenPass::reset_shader() {
    m_shader.reset();
    m_scale_program.reset();
    m_grow_program.reset();
}

void PlantProcgenPass::set_plants(const std::vector<Vertex>& vertices,
                                  const std::vector<std::uint32_t>& indices,
                                  std::uint64_t signature,
                                  std::span<const Vec3> live_offsets) {
    m_draw.set_plants(vertices, indices, signature, live_offsets);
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
        // Only marker vertices receive the emissive glow in the fragment shader.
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
