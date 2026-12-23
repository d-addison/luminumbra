#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "core/Log.h"
#include "core/ScenarioRunnerImpl.h"
#include "core/scenarios/PerfLeverTiming.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "rendering/BenchmarkGpuQueries.h"
#include "rendering/Camera.h"
#include "rendering/UploadBudget.h"
#include "rendering/rhi/ReadPixels.h"

#include <fstream>
#include <utility>

namespace Luminumbra::Client::ScenarioHarness {

void ScenarioRunnerImpl::runPerfLeverTiming() {
    using namespace Luminumbra::Rendering;
    try {
        auto* world = gameSession->GetWorldSystem();
        const auto& metadata = gameSession->GetMetadata();
        if (!world || metadata.worldType != "flat_lands" || world->get_seed() != 424242)
            throw std::runtime_error("unexpected perf lever world");
        if (!g_app.hardwareInfo)
            throw std::runtime_error("missing GL adapter for perf lever timing");
        auto report = PerfLeverTimingHeader(g_app.hardwareInfo->inputs);
        LUMINUMBRA_CORE_INFO("Perf lever timing gl_renderer={}", report.at("gl_renderer").dump());
        const auto tick = gameSession->GetSimulationTickCount();
        const auto eye = glm::vec3(metadata.spawnPoint) + glm::vec3(0, 3, 0);
        constexpr float pitch = -10;
        // No simulation or streaming updates inside this synchronous sweep. Keep
        // projection, geometry, exposure and weather independent of arm history.
        renderPipeline.set_far_world_submission(false);
        renderPipeline.set_taau_enabled(false);
        renderPipeline.set_auto_exposure_metered(false);
        renderPipeline.set_sky_lut_gpu_enabled(true);
        renderPipeline.set_time_of_day_hold(true);
        const auto draw = [&](PerfLeverPose pose) {
            const Camera camera(eye, {0, 1, 0}, pose.yaw, pitch);
            renderPipeline.set_time_of_day(pose.solar_time);
            // Timing-only QA explicitly exercises the interactive readback path.
            // All pixel capture, replay and benchmark guards in the pipeline remain active.
            const auto sky_publication = SkyAtmosphereLut::select_publication(
                {.interactive = PerfLeverProbe::current &&
                                PerformanceLevers().Enabled(PerfLever::SkyLutAsyncReadback)});
            Rhi::clear_capture_frame();
            renderPipeline.render_frame(gameSession->GetRegistry(),
                                        *world,
                                        camera,
                                        0.0f,
                                        false,
                                        UploadPresentation::Settled,
                                        RenderPipeline::DiagnosticCapturePolicy::Complete,
                                        sky_publication);
            if (Rhi::capture_error())
                throw std::runtime_error("perf lever render failed");
        };
        const auto settle = [&] {
            draw(kPerfLeverPath.back());
        };
        settle();
        if (!settle_uploads(
                [&] {
                    const auto& work = renderPipeline.get_last_mesh_upload_stats();
                    return std::pair{work.terrain_uploads_deferred + work.water_uploads_deferred +
                                         work.asset_uploads_deferred,
                                     work.terrain_budget.adopted + work.water_budget.adopted +
                                         work.asset_budget.adopted};
                },
                settle))
            throw std::runtime_error("perf lever uploads did not settle");

        auto path = nlohmann::json::array();
        for (const auto pose : kPerfLeverPath)
            path.push_back({pose.yaw, pitch, pose.solar_time});
        report["preset"] = metadata.worldType;
        report["seed"] = world->get_seed();
        report["tick"] = tick;
        report["eye"] = {eye.x, eye.y, eye.z};
        report["path"] = std::move(path);
        report["rounds"] = MeasurePerfLevers<GlBenchmarkTimestamps>([&](PerfLeverPose pose) {
            draw(pose);
            if (!renderPipeline.render_uploads_settled() ||
                gameSession->GetSimulationTickCount() != tick)
                throw std::runtime_error("perf lever scene changed");
            glfwPollEvents();
            if (glfwWindowShouldClose(window))
                throw std::runtime_error("perf lever capture interrupted");
        });
        std::filesystem::create_directories(scenario_config.artifact_dir);
        std::ofstream output(scenario_config.artifact_dir / "perf-lever-timing.json");
        output << report.dump(2) << '\n';
        output.close();
        if (!output)
            throw std::runtime_error("cannot write perf-lever-timing.json");
        scenario_timed_run_complete = true;
    } catch (const std::exception& error) {
        scenario_failed = true;
        scenario_failure_reason = "perf_lever_timing_failed";
        LUMINUMBRA_CORE_ERROR("Perf lever timing failed: {}", error.what());
    }
    glfwSetWindowShouldClose(window, true);
}

} // namespace Luminumbra::Client::ScenarioHarness
