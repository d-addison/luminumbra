#pragma once

#include <filesystem>
#include <glm/vec3.hpp>

struct GLFWwindow;

namespace luminumbra::core {
struct ResolvedGraphics;
}

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Rendering {

class RenderPipeline;
class CaptureVerdict;
class Camera;

// A fixed amount of regional water evolution at the feature, independent of
// camera stand-off and the number of upload retries.
inline constexpr int kSurveyWaterTicks = 30;
[[nodiscard]] bool AdvanceSurveyWater(world::GameSession& session, const glm::vec3& poi);

// ===========================================================================
// SceneSurvey — autonomous "tour the world and screenshot every scene type".
//
// The owner ask: the engine should be able to get scene screenshots on its own
// (a waterfall, a rocky cliff, a grass field, a lake) instead of being stuck at
// the spawn pose. This DISCOVERS points of interest in the already-generated
// world using only public, deterministic world queries:
//   * waterfalls  -> baked sheets (river/lake-outlet drops)
//   * cliffs/rock -> steepest terrain slope (central-difference gradient scan)
//   * grass field -> a flat, above-water cell
//   * lake/water  -> a cell where WaterLevelAt > terrain
// then for each POI it teleports the camera + streaming anchor there, streams +
// settles the region (EnsureSurfaceReadyNear + wait_for_streaming_jobs + a few
// rendered settle frames), and writes a labelled screenshot (.ppm) + frame-scan
// (.json) plus a survey index. This advances the survey session at each POI.
// Returns false when world systems are missing or surface preparation is refused.
// ===========================================================================
// False means the survey is incomplete; callers must report capture failure.
bool RunSceneSurvey(GLFWwindow* window,
                    world::GameSession& session,
                    RenderPipeline& pipeline,
                    Camera& camera,
                    const std::filesystem::path& out_dir,
                    const std::filesystem::path& materials_json,
                    const luminumbra::core::ResolvedGraphics& graphics,
                    bool wireframe,
                    CaptureVerdict* capture_verdict = nullptr);

} // namespace Luminumbra::Rendering
