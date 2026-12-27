#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#if defined(_WIN32)
extern "C" {
__declspec(dllexport) extern const unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) extern const int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "WorldDressing.h" // background ambient-wildlife placement computation
#include "WorldScatterContent.h"
#include "WorldScatterStreamer.h"
#include "app/ActiveSession.h"
#include "app/AuthoringTools.h"
#include "app/BackendRestart.h"
#include "app/BodyTuning.h"
#include "app/CaveFlourishes.h"
#include "app/ClientAppContext.h"
#include "app/CrashHandler.h"
#include "app/CreatureBodyAttachment.h"
#include "app/DebugOverlays.h"
#include "app/EffectFrame.h"
#include "app/FrameAttribution.h"
#include "app/FrameAudio.h"
#include "app/GameAssets.h"
#include "app/GameScreens.h"
#include "app/GraphicsSessionOverrides.h"
#include "app/GraphicsStartup.h"
#include "app/HandsPresentation.h"
#include "app/HangWatchdog.h"
#include "app/HudGameState.h"
#include "app/InputCallbacks.h"
#include "app/KitBrowserPanel.h"
#include "app/KitGroundDraws.h"
#include "app/LocalBodySession.h"
#include "app/MenuScreens.h"
#include "app/PlayerChoices.h"
#include "app/ProcgenPalettes.h"
#include "app/PropSounds.h"
#include "app/PropUse.h"
#include "app/QualificationBake.h"
#include "app/RegionPanel.h"
#include "app/RegisterDeveloperWidgets.h"
#include "app/RenderBenchmarkReport.h"
#include "app/RenderConfiguration.h"
#include "app/RenderWorkload.h"
#include "app/RuntimeRoot.h"
#include "app/RuntimeStateRecorder.h"
#include "app/ServerBrowserIdentity.h"
#include "app/SessionExit.h"
#include "app/StrikePresentation.h"
#include "app/TraceEvents.h"
#include "app/TraversalSoak.h"
#include "app/WeatherPreview.h"
#include "app/WindowModeControls.h"
#include "audio/AudioManagerFactory.h"
#include "audio/AudioPropagationSystem.h"   // ComputeWaterfallRoar (static)
#include "audio/EnvironmentalAudioSystem.h" // /09: day/night beds + biome/weather reverb
#include "audio/IAudioManager.h"
#include "audio/NullAudioManager.h"
#include "core/BenchmarkPose.h"
#include "core/CaptureSizePolicy.h"
#include "core/Debug.h"
#include "core/EngineVersion.h"
#include "core/FoliageDirectory.h"
#include "core/FrameLimiter.h"
#include "core/GameState.h"
#include "core/GlRendererInfo.h"
#include "core/HardwareInfo.h"
#include "core/IsolationConfig.h" // ScenarioHarness::ParseIsolationConfig (render-only layer isolation)
#include "core/Log.h"
#include "core/NvmlSampler.h" //  optional GPU power/clock sampling
#include "core/PresentationClock.h"
#include "core/Profiler.h"
#include "core/RuntimeScenarioConfig.h"
#include "core/ScenarioRunner.h"
#include "core/StartupDisplay.h"
#include "core/Steps.h"
#include "core/StrictNumeric.h"
#include "core/TimelapseVista.h"
#include "debug/DebugCamera.h" // deterministic feature locator (--debug-goto cave|doline)
#include "debug/DeveloperConsole.h"
#include "debug/DeveloperLogAttachment.h"
#include "debug/LocalCapture.h"
#include "debug/WorldGenViewer.h"
#include "debug/widgets/DeveloperWidgetUi.h"
#include "debug/widgets/PassiveDeveloperWidgets.h"
#include "debug/widgets/RenderControlWidgets.h"
#include "game/WildlifePresentation.h"
#include "input/GamepadGate.h"
#include "input/GlfwGamepadBackend.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h" // species metadata for interactive spawning
#include "luminumbra_common/ai/SimTuningConfig.h" // full-control: resolve per-system creature tuning
#include "luminumbra_common/animation/AnimationRuntime.h" // skinned skeleton/clip loaders for ambient wildlife
#include "luminumbra_common/components/AlarmComponents.h"      // herd-alarm collective flee
#include "luminumbra_common/components/CircadianComponents.h"  // diurnal/nocturnal sleep clock
#include "luminumbra_common/components/CombustionComponents.h" // sim.fire demo markers
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"   //  creature markers
#include "luminumbra_common/components/DecayComponents.h"      // decomposition (carcass fades)
#include "luminumbra_common/components/ForagingComponents.h"   // ant-trail forager colonies
#include "luminumbra_common/components/LightingComponents.h"   // lumin-crystal cave point lights
#include "luminumbra_common/components/MigratoryComponents.h"  // seasonal drive
#include "luminumbra_common/components/MortalComponents.h"     // lifespan / natural death
#include "luminumbra_common/components/PackHunterComponents.h" // coordinated pack hunting
#include "luminumbra_common/components/PlantComponents.h"      //
#include "luminumbra_common/components/ScavengerComponent.h" // ambient-wildlife predator scavenging
#include "luminumbra_common/components/TerritoryComponents.h" // home-range homing
#include "luminumbra_common/components/ThirstComponents.h" // ambient-wildlife thirst + water holes
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/GraphicsPresets.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/SystemConfig.h" // user.* video/audio/controls settings
#include "luminumbra_common/core/WaterAttribution.h"
#include "luminumbra_common/network/NetworkLoopbackAuthority.h"
#include "luminumbra_common/persistence/CreatedWorldArtifacts.h"
#include "luminumbra_common/persistence/SavedInputFile.h"
#include "luminumbra_common/persistence/SavedJsonAdmission.h"
#include "luminumbra_common/persistence/SavedWorldCatalog.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/simulation/RegionObservation.h"
#include "luminumbra_common/systems/AetherFieldSystem.h" // Aether-field sampling.
#include "luminumbra_common/systems/FarmingSystem.h" //  MakePlantFromSpecies + SpeciesRegistry
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/PlantGrowthSystem.h" //  phenotype/genome
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/systems/WindFieldSystem.h"
#include "luminumbra_common/world/FarLodStore.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/KnobLayer.h" //  semantic-knob layer + startup invariant
#include "luminumbra_common/world/LooseProps.h"
#include "luminumbra_common/world/RockSites.h"
#include "luminumbra_common/world/ScriptPackages.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "nlohmann/json.hpp"
#include "platform/PlatformSession.h"
#include "player/BindingRules.h"
#include "player/RemoteBodySounds.h"
#include "rendering/Camera.h"
#include "rendering/CaptureManifestLive.h"
#include "rendering/CaptureVerdict.h"
#include "rendering/CelestialBodyModel.h"
#include "rendering/FarLodSystem.h"
#include "rendering/FarWorldDiagnostics.h"
#include "rendering/FarWorldSelection.h"
#include "rendering/FoliageSurface.h" // Rendering::FoliageScatterContext / FoliageSurfaceQuery
#include "rendering/FrameHealth.h" // auto frame-health anomaly verdict (black/unlit/blown), render-only
#include "rendering/FrameScan.h" // framescan: deterministic what's-in-frame scan tool (render-only)
#include "rendering/GeneratedTrees.h"
#include "rendering/ImpostorBake.h" // far-field tree impostor atlas bake (render-only)
#include "rendering/ImpostorCoverage.h"
#include "rendering/LightingReport.h"
#include "rendering/LightningBolt.h" // Deterministic bolt geometry.
#include "rendering/LiveStrikeComposer.h"
#include "rendering/LiveStrikeVisibility.h"
#include "rendering/LookFollower.h"
#include "rendering/PerfLeverEnvironment.h"
#include "rendering/PixelIo.h" // Rendering::WritePixelBufferPpm (capture artifact writer)
#include "rendering/ProgramBinaryCache.h"
#include "rendering/RenderPipeline.h"
#include "rendering/SceneSurvey.h" // survey: autonomous tour+screenshot of world POIs (render-only)
#include "rendering/ScentFieldRenderMirror.h" // one-way scent snapshot for the ground decal
#include "rendering/Shader.h"
#include "rendering/SnowCoverModel.h" // Render-only snow cover.
#include "rendering/TreeAtlas.h"
#include "rendering/TreeImpostorPolicy.h"
#include "rendering/UploadBudget.h"
#include "rendering/WeatherRenderBridge.h" // Live weather bridge.
#include "rendering/WorldLoadingVisualizer.h"
#include "rendering/kit/CreatureCoat.h"
#include "rendering/passes/DebugViewPass.h"
#include "rendering/passes/ParticlePass.h" //  EmitterDescriptor + accessor type
#include "rendering/passes/PassGlHelpers.h"
#include "rendering/passes/PlantProcgenPass.h" //  render-only procedural plant bake (flag-gated)
#include "rendering/passes/WaterPass.h"
#include "rendering/rhi/ClientBackend.h"
#include "rendering/rhi/DebugOutput.h" // KHR_debug annotations; callback opt-in via LUMIN_GL_DEBUG
#include "rendering/rhi/ImGuiBackend.h"
#include "rendering/rhi/ProgramInspection.h"
#include "rendering/rhi/ReadPixels.h"
#include "rendering/rhi/Startup.h"
#include "rendering/rhi/WindowHost.h"
#include "session/VisitActions.h"
#include "session/VisitClient.h"
#include "ui/FarWorldSettingMessage.h"
#include "ui/GraphicsSettingsState.h"
#include "ui/LightingSettingMessage.h"
#include "ui/Rml_UIManager.h"
#include "ui/core/UIDataStream.h"
#include "ui/core/UIHotReload.h"
#include "world/WorldEntry.h"
#include "world/WorldEntryPreparation.h"
#include "world/WorldPresentation.h"
#include "world/WorldgenOverride.h"
#include "world/WorldgenPreview.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <backends/imgui_impl_glfw.h>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <imgui.h>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Main-loop heartbeat for the opt-in hang watchdog (--hang-watchdog-seconds): bumped
// once per rendered frame and once per shutdown milestone, read from the watchdog
// thread. Relaxed atomics are enough; the watchdog only needs "did it change".
// A function-local static rather than a file-scope variable: the client is compiled
// with cppcoreguidelines-avoid-non-const-global-variables as an error.
namespace {
std::atomic<std::uint64_t>& MainLoopHeartbeat() {
    static std::atomic<std::uint64_t> beat{0};
    return beat;
}
} // namespace

using namespace Luminumbra::Client::ScenarioHarness;
using namespace Luminumbra::Client::App;
using Luminumbra::Rendering::WritePixelBufferPpm;
namespace Rhi = Luminumbra::Rendering::Rhi;

// Short human label for a GLFW key code (for the settings controls list). Printable keys use
// glfwGetKeyName; special keys are named explicitly.
// Derive the user-preset slug (and world-type id "user_<slug>") from a display name.
// Shared by the save/exists/rename bridges so collision detection matches save behaviour.
static std::string UserPresetSlug(const std::string& displayName) {
    std::string slug;
    for (char ch : displayName) {
        if (std::isalnum(static_cast<unsigned char>(ch)))
            slug += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        else if ((ch == ' ' || ch == '-' || ch == '_') && !slug.empty() && slug.back() != '_')
            slug += '_';
    }
    while (!slug.empty() && slug.back() == '_')
        slug.pop_back();
    if (slug.empty())
        slug = "preset";
    return slug.substr(0, 32);
}

static std::string KeyDisplayLabel(int key) {
    switch (key) {
        case GLFW_KEY_SPACE:
            return "Space";
        case GLFW_KEY_ENTER:
            return "Enter";
        case GLFW_KEY_LEFT_SHIFT:
        case GLFW_KEY_RIGHT_SHIFT:
            return "Shift";
        case GLFW_KEY_LEFT_CONTROL:
        case GLFW_KEY_RIGHT_CONTROL:
            return "Ctrl";
        case GLFW_KEY_LEFT_ALT:
        case GLFW_KEY_RIGHT_ALT:
            return "Alt";
        case GLFW_KEY_ESCAPE:
            return "Esc";
        case GLFW_KEY_TAB:
            return "Tab";
        case GLFW_KEY_LEFT_BRACKET:
            return "[";
        case GLFW_KEY_RIGHT_BRACKET:
            return "]";
        case GLFW_KEY_EQUAL:
            return "=";
        case GLFW_KEY_MINUS:
            return "-";
        default:
            break;
    }
    if (const char* n = glfwGetKeyName(key, 0); n && n[0]) {
        std::string s(n);
        for (char& c : s)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return s;
    }
    return "?";
}

// Ambient wildlife is placed once per world, by one background job that reads the
// world through raw pointers (see WorldDressing.h). The main thread polls the
// handle and spawns the animals over a few frames. Capture and scenario runs do
// both on the entry frame. Every world transition must wait for the job first and
// discard its results only after adoption. Trees, rocks and bushes stream by cell
// instead, in WorldScatterStreamer.
struct WorldDressingPending {
    const void* world = nullptr; // identity guard: consume only for the world computed
    Luminumbra::Client::WorldDressingResult result;
    std::size_t wildlife_done = 0;
    int creatures_spawned = 0;              // Kind::Creature consumed (the legacy wlSpawned log)
    bool synchronous = false;               // capture/scenario: consume everything on one frame
    bool wildlife = false;                  // interactive play + roster (gates spawn/colony/log)
    glm::vec3 sun_toward{0.0f, 1.0f, 0.0f}; // dispatch-time sun (palette build + phototropism)
    // render.creature_spawn values resolved at dispatch (consume-side; no RNG involved).
    float pred_speed = 4.0f, prey_speed = 2.6f, init_hunger = 0.2f;
};
static void DrainWorldDressing(Luminumbra::JobSystem& jobs,
                               std::shared_ptr<WorldDressingPending>& worldDressing,
                               Luminumbra::JobHandle& worldDressingHandle) {
    if (worldDressingHandle.counter) {
        jobs.wait(worldDressingHandle);
    }
    worldDressingHandle = {};
    worldDressing.reset();
}

// The host owns the live snapshot. The authoring
// panel only supplies the current draft, even when the preview lasts many frames.
struct AuthoringPreview {
    WeatherPreviewOverride weather;
    std::optional<float> time;

    void Apply(Luminumbra::Rendering::RenderPipeline& pipeline,
               const AuthoringTools::EnvironmentPreview& preview) {
        if (preview.time_of_day) {
            time = pipeline.get_time_of_day();
            pipeline.set_time_of_day(*preview.time_of_day);
        }
        const auto mode = WeatherPresetAt(preview.weather_index);
        if (mode.active)
            weather.Apply(pipeline, mode.weather, preview.intensity);
    }

    void Restore(Luminumbra::Rendering::RenderPipeline& pipeline) {
        weather.Restore(pipeline);
        if (time)
            pipeline.set_time_of_day(*time);
        time.reset();
    }
};

struct ClientRuntimeState {
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    std::unique_ptr<Luminumbra::Rendering::CaptureVerdict> capture_verdict;
    Luminumbra::Client::App::HudGameState hudGame;
    ClientAppContext app;
    Luminumbra::Client::CreatureBodyAttachmentCursor creatureBodyAttachmentCursor;
    luminumbra::core::SystemConfig systemConfig;
    std::shared_ptr<WorldDressingPending> worldDressing;
    Luminumbra::JobHandle worldDressingHandle;
    ProcgenPlantState procgen;
    std::unique_ptr<Luminumbra::Client::Rml_UIManager> uiManager;
    std::unique_ptr<Luminumbra::Client::WorldLoadingVisualizer> loadingVisualizer;
    WindowState windowState;
};

// Debounce window for framebuffer resizes (seconds). A drag emits a burst of
// framebuffer-size events; we coalesce them into one realloc once the size has
// been stable for this long.
constexpr double kResizeDebounceSeconds = 0.12;

using Luminumbra::Client::ScenarioHarness::WindowMode;

// Only an authored founder list replaces client dressing. Manually admitted
// creatures keep the ambient wildlife they had before regional population existed.
static bool UsesRegionalWildlife(const Luminumbra::world::GameSession& session) {
    const auto* policy = session.GetDistantPolicy();
    return session.ActiveRegionsEnabled() && policy && policy->Founders();
}

// Size and food of the ant colony, from systems.json render.foraging_colony.
static Luminumbra::Client::AntColonySize
ConfiguredAntColony(const luminumbra::core::SystemConfig& config) {
    using luminumbra::core::SysParam;
    if (!config.enabled(luminumbra::core::SysKey::RenderForagingColony))
        return {};
    const auto whole = [&config](SysParam key, float standard) {
        return static_cast<int>(config.param(key, standard));
    };
    return {.ants = std::max(0, whole(SysParam::ColonyAntCount, 24.0f)),
            .food = whole(SysParam::ColonyFoodAmount, 1000000.0f)};
}

// --timelapse-creatures photographs the living animals of a world that has them. In other
// worlds it places its own.
static bool PhotographsWildlife(const ClientAppContext& app,
                                const Luminumbra::world::GameSession* session) {
    return app.capture.timelapse_creatures && app.capture.timelapse_frames > 0 && session &&
           UsesRegionalWildlife(*session);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static void ConsumeWorldDressing(ClientAppContext& g_app,
                                 Luminumbra::Systems::SHIELD_WorldSystem* ws,
                                 Luminumbra::world::GameSession* gameSession,
                                 Luminumbra::Rendering::RenderPipeline& renderPipeline,
                                 const std::filesystem::path& root_dir,
                                 ProcgenPlantState& g_procgen,
                                 luminumbra::core::SystemConfig& g_systemConfig,
                                 std::shared_ptr<WorldDressingPending>& worldDressing,
                                 Luminumbra::JobHandle& worldDressingHandle) {
    namespace anim = luminumbra::animation;

    // Consume: non-blocking poll of the JobHandle counter (
    // pattern). The placement vector is replayed strictly in order under a
    // per-frame budget; the synchronous path consumes everything at once.
    if (worldDressing && ws && worldDressing->world == ws &&
        (!worldDressingHandle.counter ||
         worldDressingHandle.counter->load(std::memory_order_acquire) <= 0)) {
        WorldDressingPending& pend = *worldDressing;
        auto& reg = gameSession->GetRegistry();
        const Luminumbra::Vec3 anchor = gameSession->GetMetadata().spawnPoint;
        auto terr = [&](float x, float z) {
            return ws->GetTerrainHeightAt(x, z);
        };
        const std::size_t kNoBudget = std::numeric_limits<std::size_t>::max();
        const std::size_t kCreatureBudget = pend.synchronous ? kNoBudget : 64; // herd is ~12
        // LIVING WORLD consume: replay the wildlife placement vector in
        // order. Each is the grovestrider rig recolored by its species
        // base_color and scaled by its genome build — GameSession's
        // SamplePosesOnTick animates them, the CreatureBrain wanders them
        // (grounded via a Jolt avatar like the timelapse herd). Water-cell candidates became capped
        // drinking-spot WaterHoles in the computation. The EnTT emplaces + physics avatar creation
        // here are main-thread-only — that is why the consume (not the computation) stays on this
        // thread.
        if (pend.wildlife) {
            auto* phys = gameSession->GetPhysicsSystem();
            std::size_t budget = kCreatureBudget;
            while (pend.wildlife_done < pend.result.wildlife.size() && budget-- > 0) {
                const auto& c = pend.result.wildlife[pend.wildlife_done++];
                if (c.kind == Luminumbra::Client::CreaturePlacement::Kind::WaterHole) {
                    // A DRINKING SPOT at the water so the wired thirst
                    // system has somewhere to steer creatures.
                    const auto he = reg.create();
                    auto& htf = reg.emplace<Luminumbra::Components::TransformComponent>(he);
                    htf.position = c.position;
                    reg.emplace<Luminumbra::Components::WaterHoleComponent>(he).radius = 6.0f;
                    continue;
                }
                const auto& roster = g_app.hud.game->creatureSpecies.all();
                if (c.species_index < 0 ||
                    static_cast<std::size_t>(c.species_index) >= roster.size())
                    continue; // defensive: the roster never changes mid-session
                const auto& sp = roster[static_cast<std::size_t>(c.species_index)];
                const auto e = reg.create();
                auto& tf = reg.emplace<Luminumbra::Components::TransformComponent>(e);
                tf.position = c.position; // settle onto ground (gy + 1.2)
                tf.scale = Luminumbra::Vec3(c.build_scale.x, c.build_scale.y, c.build_scale.z);
                tf.rotation = glm::angleAxis(c.yaw, glm::vec3(0.0f, 1.0f, 0.0f));
                Luminumbra::Client::AttachWildlifeModel(
                    reg, e, sp, g_app.worldDressing.wildlife, c.anim_phase);
                auto& cr = reg.emplace<Luminumbra::Components::CreatureComponent>(e);
                cr.species_id = sp.species_id();
                cr.is_predator = sp.predator;
                cr.hunger = pend.init_hunger;
                cr.move_speed = sp.predator ? pend.pred_speed : pend.prey_speed;
                const auto life =
                    luminumbra::ai::DrawStartingLife(gameSession->GetReproductionTuning(),
                                                     luminumbra::core::DeterministicRng::mix(
                                                         gameSession->GetMetadata().resolvedSeed) ^
                                                         pend.wildlife_done);
                auto& gn = reg.emplace<Luminumbra::Components::CreatureGenomeComponent>(e);
                gn.move_speed = cr.move_speed;
                gn.size_scale = c.size;
                gn.female = c.female;
                gn.age_ticks = life.age_ticks;
                gn.reproduce_cooldown = life.cooldown_ticks;
                // Survival: every creature thirsts (seeks the drinking spots
                // above); predators also scavenge carrion. Activates the wired
                // Thirst/Scavenging tick systems in the living world.
                auto& th = reg.emplace<Luminumbra::Components::ThirstComponent>(e);
                th.thirst = c.thirst;
                if (sp.predator)
                    reg.emplace<Luminumbra::Components::ScavengerComponent>(e);
                // a circadian clock -> the creature sleeps in its
                // off-phase (diurnal at night, nocturnal by day). The brain's
                // Sleep utility reads CircadianComponent.activity. Nocturnal is
                // now a per-species DATA flag (creatures/species/*.json), so a new
                // species can be nocturnal without a client recompile.
                reg.emplace<Luminumbra::Components::CircadianComponent>(e).nocturnal =
                    sp.nocturnal ? 1u : 0u;
                // the built-but-unstamped behavior
                // components join the CLIENT ambient roster (never feeds server
                // hashes — this registry is client decoration): prey herds get
                // ALARM vigilance (collective flee), predators get PACK-HUNTER
                // flank coordination; everyone claims a TERRITORY home range at
                // its spawn point and carries the MIGRATORY seasonal-drive slot.
                if (sp.predator) {
                    reg.emplace<Luminumbra::Components::PackHunterComponent>(e);
                } else {
                    reg.emplace<Luminumbra::Components::AlarmComponent>(e);
                }
                {
                    auto& terr_home = reg.emplace<Luminumbra::Components::TerritoryComponent>(e);
                    terr_home.home_x = c.position.x;
                    terr_home.home_z = c.position.z;
                    terr_home.radius = sp.predator ? 60.0f : 35.0f;
                    terr_home.established = 1;
                    reg.emplace<Luminumbra::Components::MigratoryComponent>(e);
                    auto& mort = reg.emplace<Luminumbra::Components::MortalComponent>(e);
                    mort.age_ticks = life.age_ticks;
                    mort.lifespan_ticks = life.lifespan_ticks;
                    reg.emplace<Luminumbra::Components::DecayComponent>(e).decay_duration = 900u;
                }
                if (phys) {
                    const std::size_t idx = phys->create_avatar_character(
                        glm::vec3(c.position.x, c.position.y, c.position.z));
                    if (idx != Luminumbra::Systems::PhysicsSystem::kInvalidAvatar) {
                        reg.emplace<Luminumbra::Components::CreaturePhysicsComponent>(e, idx);
                    }
                }
                ++pend.creatures_spawned;
            }
        }
        // One-shot TAIL — runs exactly once, when every lane has fully
        // drained (the synchronous path reaches it on this same frame,
        // matching the old inline block's single-frame bring-up).
        const bool dressing_complete = pend.wildlife_done == pend.result.wildlife.size();
        if (dressing_complete) {
            if (pend.wildlife) {
                if (!g_app.worldDressing.regionalWildlife) {
                    LUMINUMBRA_CORE_INFO("Living world: spawned {} skinned, species-varied ambient "
                                         "creatures around spawn",
                                         pend.creatures_spawned);
                }
                // a forager COLONY -- a nest + ants that shuttle to food,
                // laying pheromone trails. The wired-but-dormant ForagingSystem
                // (slot 2c, Deneubourg double-bridge) ticks once ForagerComponents
                // exist, so the colony self-organises onto the SHORTER nest->food
                // path. Cells are integers on the scent field; a per-frame mirror
                // gives each ant a world transform, and BuildAntMesh draws them
                // walking the trail. Client-only: no re-pin.
                {
                    const auto size = ConfiguredAntColony(g_systemConfig);
                    Luminumbra::Client::SpawnAntColony(
                        reg,
                        Luminumbra::Client::AntGroundOf(*gameSession),
                        gameSession->GetMetadata().spawnPoint,
                        size);
                    LUMINUMBRA_CORE_INFO("Forager colony: {} ants near the spawn", size.ants);
                }
            }

            g_procgen.sunDir = pend.sun_toward;
            g_procgen.plants.clear();
            if (g_app.capture.timelapse_grow || g_app.capture.timelapse_season) {
                for (auto hero : ShowcasePlants(g_procgen.sunDir)) {
                    hero.worldPos.x += anchor.x;
                    hero.worldPos.z += anchor.z;
                    hero.worldPos.y = terr(hero.worldPos.x, hero.worldPos.z);
                    g_procgen.plants.push_back(hero);
                }
            }
            //  SIM plant seeding for the REAL-growth showcase. Spawn a
            // hero cluster of LIVE PlantTag plants (data-driven species via the
            // MakePlantFromSpecies) into the SESSION registry, so the deterministic
            // PlantGrowthSystem advances them Seed->Fruiting each tick and
            // BakeSimPlants renders their TRUE stage. Under time-scale they visibly
            // grow on capture.
            if (g_app.capture.timelapse_simgrow) {
                luminumbra::foliage::SpeciesRegistry species;
                std::vector<std::string> sperr;
                species.LoadFromDirectory(FoliageDirectory(root_dir) / "species", sperr);
                // Alternate the first annual and perennial in stable filename order.
                const auto& templates = species.all();
                const glm::vec3 simOffsets[] = {{-5.0f, 0.0f, 9.0f},
                                                {0.0f, 0.0f, 12.0f},
                                                {5.0f, 0.0f, 8.0f},
                                                {-2.5f, 0.0f, 6.0f},
                                                {2.5f, 0.0f, 6.5f}};
                auto sgen = luminumbra::core::DeterministicRng::seeded(
                    luminumbra::foliage::kPlantSeedOffset, 4242u, 7u);
                int seeded = 0;
                for (std::size_t i = 0; i < 5; ++i) {
                    const auto tmpl =
                        std::find_if(templates.begin(), templates.end(), [i](const auto& item) {
                            return item.perennial == (i % 2 != 0);
                        });
                    if (tmpl == templates.end())
                        continue;
                    const float hx = anchor.x + simOffsets[i].x, hz = anchor.z + simOffsets[i].z;
                    luminumbra::foliage::MakePlantFromSpecies(
                        reg, Luminumbra::Vec3(hx, terr(hx, hz), hz), *tmpl, sgen, 0);
                    ++seeded;
                }
                LUMINUMBRA_CORE_INFO(" : seeded {} SIM plants (real growth tick)", seeded);
            }
            // World entry clears the render state. Resolve frame zero here, before the
            // first bake, using the same schedule as subsequent captures.
            g_procgen.set_capture_frame(g_app.capture.timelapse_grow,
                                        g_app.capture.timelapse_season,
                                        g_app.capture.timelapse_captured,
                                        g_app.capture.timelapse_frames);
            if (auto* pp = renderPipeline.plant_procgen()) {
                BakeProcgenPlants(g_procgen);
                LUMINUMBRA_CORE_INFO(": {} procedural scatter plants (stage {:.1f})",
                                     g_procgen.plants.size(),
                                     g_procgen.stageF);
                const std::size_t simPlants =
                    RebakeAllPlants(g_procgen, pp, reg, g_procgen.sunDir, g_procgen.season);
                if (simPlants > 0)
                    LUMINUMBRA_CORE_INFO("Plant unification: composited {} sim "
                                         "plants over the scatter",
                                         simPlants);
            }
            //  ecology demo: spawn a hungry predator above a row of prey, then
            // let the live CreatureBrain tick (GameSession) move them — predator
            // hunts toward, prey flee away — and render them as moving octahedron
            // markers via the procgen pass (baked per-frame in the loop).
            // Render/demo-only spawn.
            if (g_app.capture.timelapse_creatures && !UsesRegionalWildlife(*gameSession)) {
                // TRUE PHYSICS: each creature gets a deterministic Jolt avatar body
                // (CreaturePhysicsComponent). Spawn a little ABOVE the terrain so
                // it drops and settles on the surface; the brain's wish velocity
                // then drives it across the heightfield (gravity / collision /
                // slopes).
                auto* phys = gameSession->GetPhysicsSystem();
                int preyIdx = 0; // alternate founder sexes so a herd can pair up
                auto mkCreature = [&](float ox, float oz, bool predator, float hunger) {
                    const float cx = anchor.x + ox, cz = anchor.z + oz;
                    const float cy = terr(cx, cz) + 1.5f; // capsule centre above ground
                    const auto e = reg.create();
                    auto& tf = reg.emplace<Luminumbra::Components::TransformComponent>(e);
                    tf.position = Luminumbra::Vec3(cx, cy, cz);
                    auto& cr = reg.emplace<Luminumbra::Components::CreatureComponent>(e);
                    cr.is_predator = predator;
                    cr.species_id = Luminumbra::Components::CreatureSpeciesId16(
                        predator ? "ridgeback_stalker" : "grovestrider");
                    cr.hunger = hunger;
                    // The predator is a bit faster than the herd so it can run down
                    // a straggler (otherwise equal flee/hunt speeds never close the
                    // gap).
                    cr.move_speed = predator ? 4.2f : 3.0f;
                    if (predator)
                        reg.emplace<Luminumbra::Components::PackHunterComponent>(
                            e); // flank coordination
                    // Give prey a heritable genome so well-fed,
                    // healthy, mature prey reproduce (CreatureReproductionSystem,
                    // GameSession reproduction pass) and selection becomes visible
                    // over the timelapse. move_speed mirrors the CreatureComponent
                    // so behaviour is unchanged until traits drift in offspring.
                    // Offspring are created mid-sim WITHOUT a Jolt avatar body, so
                    // they fall back to the brain's direct X/Z integration (the
                    // CreatureBrainSystem path when no CreaturePhysicsComponent).
                    if (!predator) {
                        auto& gn = reg.emplace<Luminumbra::Components::CreatureGenomeComponent>(e);
                        gn.move_speed = cr.move_speed;
                        gn.female = (preyIdx++ % 2 == 0); // alternate M/F so pairs form
                        reg.emplace<Luminumbra::Components::AlarmComponent>(e); // herd vigilance
                        // Calm (evolution) demo: start the founders WELL-FED + near
                        // maturity so they court early and generations appear
                        // within the clip (markers are tinted by generation).
                        if (g_app.capture.timelapse_calm) {
                            cr.hunger = 0.05f;
                            cr.stamina = 1.0f;
                            gn.age_ticks = 80u; // just under the demo's own maturity
                        }
                    }
                    // Full LIFE CYCLE (calm demo): creatures age and die of old age
                    // (LifespanSystem), then decompose to nothing
                    // (DecompositionSystem) -- so the population self-bounds (birth
                    // -> life -> death -> decay) instead of growing without limit.
                    // Seeded lifespan per creature.
                    if (g_app.capture.timelapse_calm) {
                        auto& mort = reg.emplace<Luminumbra::Components::MortalComponent>(e);
                        const std::uint32_t jit =
                            static_cast<std::uint32_t>(entt::to_integral(e) * 2654435761u) % 240u;
                        mort.lifespan_ticks = 420u + jit; // ~14-22s @30Hz
                        auto& dec = reg.emplace<Luminumbra::Components::DecayComponent>(e);
                        dec.decay_duration = 120u; // carcass fades over ~4s after death
                    }
                    if (phys) {
                        const std::size_t idx =
                            phys->create_avatar_character(glm::vec3(cx, cy, cz));
                        if (idx != Luminumbra::Systems::PhysicsSystem::kInvalidAvatar) {
                            reg.emplace<Luminumbra::Components::CreaturePhysicsComponent>(e, idx);
                        }
                    }
                };
                if (g_app.capture.timelapse_calm) {
                    // The demo shows generations within seconds, whatever the live game uses.
                    auto fast = gameSession->GetReproductionTuning();
                    fast.maturity_ticks = 90;
                    fast.cooldown_ticks = 300;
                    fast.lifespan_min_ticks = 0;
                    fast.lifespan_max_ticks = 0;
                    gameSession->SetReproductionTuning(fast);
                    // Calm grazing herd, NO predator: prey graze (hunger falls),
                    // stay healthy, and reproduce over generations -> a visible
                    // population-growth / trait-drift evolution demo.
                    for (int i = 0; i < 6; ++i)
                        mkCreature(-9.0f + static_cast<float>(i) * 3.6f,
                                   0.0f,
                                   /*predator*/ false,
                                   /*hunger*/ 0.05f);
                    LUMINUMBRA_CORE_INFO(": spawned 6 grazing founders (no "
                                         "predator) for the evolution timelapse");
                } else {
                    // A PACK of 3 predators flanks the herd (PredatorPackSystem +
                    // the 2e-steer consumer surround the prey from different
                    // angles).
                    mkCreature(-6.0f, 9.0f, /*predator*/ true, /*hunger*/ 0.95f);
                    mkCreature(0.0f, 10.0f, /*predator*/ true, /*hunger*/ 0.95f);
                    mkCreature(6.0f, 9.0f, /*predator*/ true, /*hunger*/ 0.95f);
                    for (int i = 0; i < 7; ++i)
                        mkCreature(-7.0f + static_cast<float>(i) * 2.4f,
                                   -2.0f,
                                   /*predator*/ false,
                                   /*hunger*/ 0.3f);
                    LUMINUMBRA_CORE_INFO(": spawned a 3-predator PACK + 7 prey for "
                                         "the ecology timelapse");
                }
            }
            // sim.fire DEMO: a dry patch of combustible bushes with the centre
            // alight. The wired FireSpreadSystem advances the burn each tick (green
            // -> orange
            // -> charcoal); BakeCombustibleMarkers visualizes the deterministic
            // state.
            if (g_app.capture.timelapse_fire) {
                const int N = 24;
                const float sp = 2.0f;
                const float x0 = anchor.x - N * sp * 0.5f, z0 = anchor.z - N * sp * 0.5f;
                for (int iz = 0; iz < N; ++iz)
                    for (int ix = 0; ix < N; ++ix) {
                        const float cx = x0 + static_cast<float>(ix) * sp,
                                    cz = z0 + static_cast<float>(iz) * sp;
                        const auto e = reg.create();
                        auto& tf = reg.emplace<Luminumbra::Components::TransformComponent>(e);
                        tf.position = Luminumbra::Vec3(cx, terr(cx, cz), cz);
                        auto& cb = reg.emplace<Luminumbra::Components::CombustibleComponent>(e);
                        cb.fuel_milli = 1000;
                        cb.moisture_milli = 0;     // bone dry -> spreads readily
                        cb.ignition_radius = 3.0f; // reaches orthogonal + diagonal neighbours
                        if (ix >= N / 2 - 1 && ix <= N / 2 && iz >= N / 2 - 1 && iz <= N / 2) {
                            cb.set_state(Luminumbra::Components::BurnState::Burning);
                            cb.burn_ticks_remaining = 160u; // burns long enough to ignite outward
                        }
                    }
                LUMINUMBRA_CORE_INFO(
                    "sim.fire: spawned {}x{} combustible patch, centre alight", N, N);
            }
            // Fully consumed: release the pending result (idle again).
            worldDressing.reset();
            worldDressingHandle = {};
        }
    }
}

// Save just the two plant showcase endpoints. The normal attachment's alpha
// byte is the material ID. Match the PPM's top-down display coordinates even
// when the internal render scale differs, without filtering categorical IDs.
static bool WritePlantMaterials(const std::filesystem::path& path,
                                const Luminumbra::Rendering::RenderPipeline& pipeline,
                                int width,
                                int height) {
    const int w = static_cast<int>(pipeline.internal_width());
    const int h = static_cast<int>(pipeline.internal_height());
    std::vector<unsigned char> rgba;
    if (!Rhi::read_capture_normals(
            pipeline.gbuffer(), {pipeline.internal_width(), pipeline.internal_height()}, rgba))
        return false;

    std::ofstream file(path, std::ios::binary);
    file << "P5\n" << width << ' ' << height << "\n255\n";
    std::vector<unsigned char> row(static_cast<std::size_t>(width));
    const auto sample = [](int pixel, int source, int display) {
        return static_cast<std::size_t>((2LL * pixel + 1) * source / (2LL * display));
    };
    for (int y = height - 1; y >= 0; --y) {
        const auto offset = sample(y, h, height) * static_cast<std::size_t>(w);
        for (int x = 0; x < width; ++x)
            row[static_cast<std::size_t>(x)] = rgba[4 * (offset + sample(x, w, width)) + 3];
        file.write(reinterpret_cast<const char*>(row.data()), width);
    }
    return Luminumbra::Rendering::CloseCaptureFile(file);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static bool CaptureTimelapseFrame(ClientAppContext& g_app,
                                  const Rhi::WindowHost& window_host,
                                  GLFWwindow* window,
                                  GameState currentState,
                                  bool presentation_ready,
                                  Luminumbra::world::GameSession* gameSession,
                                  Luminumbra::Rendering::RenderPipeline& renderPipeline,
                                  const luminumbra::core::ResolvedGraphics& graphics,
                                  ProcgenPlantState& g_procgen) {
    auto* const capture_verdict = g_app.capture.verdict;
    // --timelapse: dump the rendered frame, then fast-forward sim-time (+ the day clock)
    // for the next one. Pair with --no-ui so no overlay is baked into the frame.
    if (g_app.capture.timelapse_frames > 0 && currentState == GameState::IN_GAME && gameSession) {
        // A scripted body is photographed once it stands as asked.
        if (presentation_ready && g_app.hud.game->bodyShot.enabled() &&
            !g_app.hud.game->bodyShot.Settled())
            presentation_ready = false;
        // --timelapse-settle frames still render after the gate reports ready.
        if (presentation_ready &&
            g_app.capture.timelapse_settle < g_app.capture.timelapse_settle_frames) {
            ++g_app.capture.timelapse_settle;
            presentation_ready = false;
            if (g_app.capture.timelapse_fixed_clock) {
                Luminumbra::Client::presentation_clock().set_capture_tick(
                    static_cast<std::uint64_t>(g_app.capture.timelapse_settle), 60);
                // Loading takes a different number of frames in every run.
                if (g_app.capture.timelapse_settle == 1)
                    renderPipeline.restart_taau();
            }
        }
        if (!presentation_ready) {
            renderPipeline.set_time_of_day(
                g_app.capture.timelapse_tod); // settle at the start time-of-day
            // The shared gate owns settling; keep the capture clock at frame zero.
        } else {
            int vw = 0, vh = 0;
            glfwGetFramebufferSize(window, &vw, &vh);
            if (capture_verdict) {
                using namespace Luminumbra::Client::ScenarioHarness;
                const auto size =
                    JudgeCaptureSize({kCapturePinnedWidth, kCapturePinnedHeight},
                                     {vw, vh},
                                     {static_cast<int>(renderPipeline.internal_width()),
                                      static_cast<int>(renderPipeline.internal_height())},
                                     {static_cast<int>(renderPipeline.screen_width()),
                                      static_cast<int>(renderPipeline.screen_height())});
                if (!size.accepted) {
                    LUMINUMBRA_CORE_ERROR("Capture refused: {}", size.detail);
                    capture_verdict->mark_unmeasured(size.detail);
                    return false;
                }
            }
            std::size_t pixel_bytes = 0;
            if (Luminumbra::Rendering::CapturePixelBytes(vw, vh, 3, pixel_bytes)) {
                char nm[32];
                std::snprintf(nm, sizeof(nm), "frame_%04d.ppm", g_app.capture.timelapse_captured);
                const auto capture_observation = [&] {
                    auto observation =
                        Luminumbra::Rendering::ObserveCaptureManifest(*gameSession,
                                                                      renderPipeline,
                                                                      vw,
                                                                      vh,
                                                                      graphics,
                                                                      g_app.overlay.wireframe_mode,
                                                                      g_app.overlay.imgui_enabled);
                    if (g_app.capture.timelapse_moon) {
                        observation.render_settings.emplace("timelapse_camera",
                                                            std::string("moon"));
                    }
                    return observation;
                }();
                const bool captured = Luminumbra::Rendering::WithCaptureManifest(
                    g_app.capture.timelapse_dir / nm, capture_observation, [&] {
                        std::vector<unsigned char> px;
                        if (!Rhi::read_backbuffer_rgb8(window_host, vw, vh, px) ||
                            !WritePixelBufferPpm(g_app.capture.timelapse_dir / nm, vw, vh, px))
                            return false;
                        const auto& capture = g_app.capture;
                        if ((capture.timelapse_season || capture.timelapse_grow) &&
                            (capture.timelapse_captured == 0 ||
                             capture.timelapse_captured == capture.timelapse_frames - 1)) {
                            auto mask = capture.timelapse_dir / nm;
                            mask.replace_extension(capture.timelapse_season ? ".season.pgm"
                                                                            : ".grow.pgm");
                            if (!WritePlantMaterials(mask, renderPipeline, vw, vh))
                                return false;
                        }
                        if (capture_verdict) {
                            const auto health =
                                Luminumbra::Rendering::AnalyzeFrameHealth(vw, vh, px);
                            if (!health.ok) {
                                capture_verdict->mark_unmeasured("frame health readback invalid");
                                return false;
                            }
                            const auto& clouds = renderPipeline.get_cloud_state();
                            Luminumbra::Rendering::CaptureVerdictFrame metrics{
                                .simulation_tick = gameSession->GetSimulationTickCount(),
                                .sun_elevation_degrees =
                                    glm::degrees(renderPipeline.get_sun_elevation_rad()),
                                .moon_illumination = renderPipeline.get_moon_illumination(),
                                .cloud_coverage = clouds.enabled ? clouds.coverage_amount : 0.0,
                                .mean_display_luma = health.mean_luminance * 255.0,
                                .ground_band_luma = health.ground_band_mean_luminance * 255.0,
                                .frame_health = health.verdict,
                                .defects = health.defects};
                            metrics.sky_band_luma = health.sky_band_mean_luminance * 255.0;
                            const double pitch = std::asin(std::clamp(
                                static_cast<double>(capture_observation.forward[1]), -1.0, 1.0));
                            const double horizon_row = Luminumbra::Rendering::HorizonRowFromTop(
                                vh,
                                glm::radians(
                                    static_cast<double>(capture_observation.vertical_fov_degrees)),
                                pitch);
                            const auto glow =
                                Luminumbra::Rendering::MeasureHorizonGlow(px, vw, vh, horizon_row);
                            const auto row_step = Luminumbra::Rendering::MeasureHorizonRowStep(
                                px, vw, vh, horizon_row);
                            metrics.set_horizon_band(vw, vh, glow, row_step);
                            const glm::vec3 eye(capture_observation.position[0],
                                                capture_observation.position[1],
                                                capture_observation.position[2]);
                            const auto water = renderPipeline.measure_water_horizon(eye);
                            metrics.water_mesh_horizon = water;
                            metrics.set_rendered_weather(
                                renderPipeline.get_weather_state(),
                                renderPipeline.get_weather_type(),
                                renderPipeline.get_weather_intensity(),
                                renderPipeline.live_precipitation_particle_count());
                            if (!capture_verdict->append(metrics)) {
                                return false;
                            }
                            if (water.unaudited_chunks != 0) {
                                capture_verdict->mark_unmeasured("water mesh audit incomplete");
                                return false;
                            }
                        }
                        return true;
                    });
                if (!captured)
                    return false;
                ++g_app.capture.timelapse_captured;
                if (const auto& shot = g_app.hud.game->wildlifeCapture.shot) {
                    const auto* table = gameSession->GetSpeciesTable();
                    const auto* kind = table ? table->Find(shot->species) : nullptr;
                    LUMINUMBRA_CORE_INFO(
                        "Timelapse-creatures: {} shows {} at {:.1f} m, {} animals in view",
                        nm,
                        kind ? kind->id : std::to_string(shot->species),
                        shot->distance,
                        shot->in_view);
                }
            } else {
                return false;
            }
            if (g_app.capture.timelapse_captured >= g_app.capture.timelapse_frames) {
                LUMINUMBRA_CORE_INFO("Timelapse: captured {} frames -> {}",
                                     g_app.capture.timelapse_captured,
                                     g_app.capture.timelapse_dir.string());
                glfwSetWindowShouldClose(window, GLFW_TRUE);
            } else {
                //  terraform demo: from the 3rd captured frame, carve a trench that
                // marches from +Z toward spawn (one sphere/frame), then let the fast-forward
                // ticks below drain/redirect any water into the freshly-cut channel. Carve
                // BEFORE the ticks so the water responds within this same frame's advance.
                if (g_app.capture.timelapse_dig && g_app.capture.timelapse_captured >= 2 &&
                    gameSession->GetWorldSystem()) {
                    const auto sp = gameSession->GetMetadata().spawnPoint;
                    const int dig_i = g_app.capture.timelapse_captured -
                                      2; // 0,1,2,... after a 2-frame establishing hold
                    const float surf =
                        gameSession->GetWorldSystem()->GetTerrainHeightAt(sp.x, sp.z);
                    // DEEPEN a crater at spawn: drop the sphere center ~1 m/frame so the pit
                    // visibly descends, with a generous radius so the excavation reads clearly
                    // at close range.
                    const float cy = surf - 0.5f - static_cast<float>(dig_i) * 1.0f;
                    const int n = gameSession->GetWorldSystem()->EditTerrainVoxel(
                        Luminumbra::Vec3(sp.x, cy, sp.z),
                        4.5f,
                        /*fill=*/false,
                        gameSession->GetPhysicsSystem());
                    LUMINUMBRA_CORE_INFO(
                        "Timelapse-dig: carved {} chunk(s), crater floor y={:.1f}", n, cy);
                }
                //  money shot: after a hold that shows the water body, breach the bank — step
                // a carve sphere from the water OUT along the downhill direction, cutting a
                // channel below the waterline so the body drains through it. The fast-forward
                // ticks below let the solver push water out each frame; the level visibly
                // drops.
                if (g_app.capture.timelapse_drain && g_app.capture.drain_state.init &&
                    gameSession->GetWorldSystem()) {
                    auto* wsd = gameSession->GetWorldSystem();
                    wsd->debug_force_water_remesh(); // smooth per-frame surface
                    // GROUND TRUTH: water volume in a disc over the INLAND target region (where
                    // the channel is cut). If the water really floods into the new cut, this
                    // RISES from ~0.
                    const Luminumbra::Vec3 inland(
                        g_app.capture.drain_state.P.x + g_app.capture.drain_state.dhx * 6.0f,
                        g_app.capture.drain_state.P.y,
                        g_app.capture.drain_state.P.z + g_app.capture.drain_state.dhz * 6.0f);
                    const std::int64_t vol = wsd->debug_water_volume_near(inland, 10.0f);
                    LUMINUMBRA_CORE_INFO(
                        "Timelapse-drain[f{}]: inland water volume (Sum depth) = {} mm-cells",
                        g_app.capture.timelapse_captured,
                        vol);
                    // Three acts: A) hold on the dry bank, B) carve a contained MODERATE-depth
                    // basin into it (touching the sea so it floods), C) STOP carving and hold
                    // while the sea fills the basin up to its level on camera. Moderate depth
                    // so it fills in-window.
                    const int holdN = std::max(6, g_app.capture.timelapse_frames / 5); // Act A end
                    const int carveN =
                        holdN + std::max(10, g_app.capture.timelapse_frames / 3); // Act B end
                    if (g_app.capture.timelapse_captured >= holdN &&
                        g_app.capture.timelapse_captured < carveN) {
                        const int k = g_app.capture.timelapse_captured - holdN;
                        // Bowl 3 m onto the bank, always touching the sea; WIDEN it (fixed 2 m
                        // depth) so a pool grows into the green bank and stays IN FRAME.
                        const float cx =
                            g_app.capture.drain_state.P.x + g_app.capture.drain_state.dhx * 3.0f;
                        const float cz =
                            g_app.capture.drain_state.P.z + g_app.capture.drain_state.dhz * 3.0f;
                        const float radius =
                            3.0f + 0.34f * static_cast<float>(k); // 3 -> ~11 m wide
                        const float floor_y = g_app.capture.drain_state.surf -
                                              1.5f; // shallow+wide -> fills fast, spreads
                        const int n = gameSession->GetWorldSystem()->EditTerrainVoxel(
                            Luminumbra::Vec3(cx, floor_y, cz),
                            radius,
                            /*fill=*/false,
                            gameSession->GetPhysicsSystem());
                        LUMINUMBRA_CORE_INFO(
                            "Timelapse-drain: breach {} chunk(s) at ({:.1f},{:.1f}); max depth "
                            "now {:.2f} m",
                            n,
                            cx,
                            cz,
                            static_cast<double>(
                                gameSession->GetWorldSystem()->debug_max_water_depth_mm()) /
                                1000.0);
                    }
                }
                //  FINITE HYDROLOGY demo: Act 1 turns on rain (no perpetual source) and the
                // land fills from rainfall — water collects in the low spots. Act 2 turns rain
                // OFF and evaporation ON: the water does NOT refill (finite) and slowly
                // recedes. The volume trace tells the story.
                if (g_app.capture.timelapse_rain && g_app.capture.drain_state.init &&
                    gameSession->GetWorldSystem()) {
                    auto* wsr = gameSession->GetWorldSystem();
                    wsr->debug_force_water_remesh();
                    const int rainOff =
                        (g_app.capture.timelapse_frames * 3) / 5; // Act 1 rains, Act 2 dries
                    if (g_app.capture.timelapse_captured == rainOff) {
                        wsr->SetWaterHydrology(/*finite=*/true, /*rain=*/0, /*evap=*/2);
                        LUMINUMBRA_CORE_INFO("Timelapse-rain: rain OFF + evaporation ON — "
                                             "water is finite, it recedes (no refill)");
                    }
                    const std::int64_t vol =
                        wsr->debug_water_volume_near(g_app.capture.drain_state.P, 14.0f);
                    LUMINUMBRA_CORE_INFO(
                        "Timelapse-rain[f{}]: basin vol = {}, LAND water = {} mm-cells",
                        g_app.capture.timelapse_captured,
                        vol,
                        wsr->debug_land_water_volume_mm());
                }
                // Fast-forward the SIM (weather/wind/creatures/plants) by K EXTRA fixed
                // ticks for the next frame (on top of the normal per-frame tick). Physics
                // runs normally each frame so the player stays grounded.
                for (int i = 0; i < g_app.capture.timelapse_ticks; ++i)
                    gameSession->TickSimulation(1.0 / 30.0);
                if (g_app.capture.timelapse_daystep >
                    0.0f) { // drift the sun/sky for shade-over-time
                    g_app.capture.timelapse_tod += g_app.capture.timelapse_daystep;
                    if (g_app.capture.timelapse_tod >= 1.0f)
                        g_app.capture.timelapse_tod -= 1.0f;
                    renderPipeline.set_time_of_day(g_app.capture.timelapse_tod);
                }
                if (g_app.capture.timelapse_grow || g_app.capture.timelapse_season) {
                    g_procgen.set_capture_frame(g_app.capture.timelapse_grow,
                                                g_app.capture.timelapse_season,
                                                g_app.capture.timelapse_captured,
                                                g_app.capture.timelapse_frames);
                    BakeProcgenPlants(g_procgen);
                }
                //  re-bake LIVE sim plants each captured frame so the timelapse
                // shows their REAL growth (the session tick advanced PlantGrowthSystem since
                // the last bake). Visual-only; sim/world_hash untouched.
                if (g_app.capture.timelapse_simgrow && gameSession) {
                    RebakeAllPlants(g_procgen,
                                    renderPipeline.plant_procgen(),
                                    gameSession->GetRegistry(),
                                    g_procgen.sunDir,
                                    g_procgen.season);
                }
            }
        }
    }
    return true;
}

// Capture, scenario and timelapse runs must see the full dressing in their first
// settled frames, so they compute and apply it on the frame that asks for it.
static bool CompleteWorldDressing(const ClientAppContext& app,
                                  const RuntimeScenarioConfig& scenario_config) {
    const auto& capture = app.capture;
    return scenario_config.active() || capture.frame_scan_active || capture.scene_active ||
           capture.play_paths || !capture.render_benchmark_path.empty() ||
           !capture.survey_dir.empty() || capture.timelapse_frames > 0 || capture.ui_thumbs > 0;
}

// --timelapse-creatures: simulated ticks (30 a second) before an animal is chosen, and the
// limits after which a world without one in sight is refused.
constexpr std::uint64_t kWildlifeSettleTicks = 60;
constexpr std::uint64_t kWildlifeSeekTicks = 900;
constexpr int kWildlifeSeekFrames = 20000;

// Fixed capture windows must not depend on worker scheduling. Complete
// preparation also bypasses the synchronous fallback's four-column cap.
static bool CompleteFoliagePreparation(const ClientAppContext& app,
                                       const RuntimeScenarioConfig& scenario_config,
                                       bool free_camera_active) {
    const auto& capture = app.capture;
    return (scenario_config.active() && !capture.play_paths) || capture.scene_active ||
           !capture.render_benchmark_path.empty() || capture.frame_scan_active ||
           capture.render_parity_active || capture.timelapse_frames > 0 || capture.survey_active ||
           free_camera_active;
}

static void UpdateFoliageScatter(ClientAppContext& g_app,
                                 const std::filesystem::path& root_dir,
                                 const RuntimeScenarioConfig& scenario_config,
                                 Luminumbra::Rendering::Camera* g_camera,
                                 Luminumbra::world::GameSession* gameSession,
                                 Luminumbra::Rendering::RenderPipeline& renderPipeline,
                                 bool free_camera_active,
                                 double& rb_scatter_ms,
                                 double& rb_foliage_ms,
                                 const std::function<bool()>& admit = nullptr) {
    // FOLIAGE in normal play: the GPU grass scatter was previously only
    // built for the foliage_visual_smoke gate, so the live world had no
    // grass. Load the scatter set once, then rebuild the per-chunk scatter
    // over the visible ring each frame (wind-swayed).  (one-way,
    // never hashed). rebuild_instances elides work when chunks are unchanged.
    auto* foliage = renderPipeline.foliage();
    if (foliage == nullptr)
        return;
    auto* fol_ws = gameSession->GetWorldSystem();
    if (fol_ws == nullptr || !g_camera)
        return;
    if (!g_app.foliage.loaded) {
        const bool grass_enabled = foliage->enabled();
        const glm::vec2 spawn(gameSession->GetMetadata().spawnPoint.x,
                              gameSession->GetMetadata().spawnPoint.z);
        const auto* kit = g_app.kits.Cover();
        if (!Luminumbra::Rendering::LoadWorldFoliage(
                *foliage, root_dir / "data", *fol_ws, spawn, kit) &&
            kit) {
            LUMINUMBRA_CORE_ERROR("The ground cover kit does not fit this world's cover "
                                  "rules. Using generated plants.");
            Luminumbra::Rendering::LoadWorldFoliage(*foliage, root_dir / "data", *fol_ws, spawn);
        }
        foliage->set_enabled(grass_enabled);
        g_app.foliage.loaded = true;
    }
    // skip the foliage CPU readback (a ~5 ms sync
    // stall — see FoliagePass::set_readback_enabled) in
    // scenario-LESS runs (normal play + the budget benchmark),
    // which draw straight from the SSBO. Any active scenario
    // (every gate, incl. FoliageInstancing's foliage_visual_smoke)
    // KEEPS the readback so instance_hash/coverage stay exact.
    foliage->set_readback_enabled(scenario_config.active() && !g_app.capture.play_paths);
    // Only the foliage qualification scenario consumes uploaded-input evidence.
    foliage->set_evidence_enabled(scenario_config.foliage_visual_smoke() &&
                                  !g_app.capture.play_paths);
    glm::vec2 wind_xz(0.0f, 0.0f);
    if (auto* wind = gameSession->GetWindFieldSystem()) {
        const auto& position = g_camera->Position;
        const auto biome = fol_ws->BiomeAtmosphereAt(position.x, position.z);
        const auto* weather = gameSession->GetWeatherSystem();
        const float storm =
            weather && biome.gust_scale != 1 ? weather->SampleAt(position).storm_intensity : 0.f;
        wind_xz = biome.wind(wind->SampleWind(position), storm);
    }
    foliage->set_wind(wind_xz);
    Luminumbra::Rendering::FoliageScatterContext fol_ctx{fol_ws, true};
    Luminumbra::Client::Attribution::StageTimer scatter_timer(rb_scatter_ms, true);
    const auto need_water = [&](const Luminumbra::Rendering::FoliageScatterInput& column) {
        if (!foliage->enabled())
            return false;
        return foliage->contributes_to_scatter(column, g_camera->Position) ||
               (g_app.kits.NeedsPlants(*foliage, column, g_camera->Position) &&
                foliage->has_finished_ground_samples(column));
    };
    const auto& chunk_scatter =
        g_app.foliage.columns.update(*fol_ws, fol_ws->renderable_chunks_view(), admit, need_water);
    if (!g_app.foliage.columns.complete())
        return;
    scatter_timer.stop();
    const auto _rb_fol_t0 = std::chrono::steady_clock::now(); //
    const bool complete = CompleteFoliagePreparation(g_app, scenario_config, free_camera_active);
    foliage->rebuild_instances(chunk_scatter,
                               &Luminumbra::Rendering::FoliageSurfaceQuery,
                               &fol_ctx,
                               g_camera->Position,
                               complete
                                   ? Luminumbra::Rendering::FoliagePass::Preparation::Complete
                                   : Luminumbra::Rendering::FoliagePass::Preparation::Deferred);
    g_app.kits.UpdatePlants(*foliage, chunk_scatter, g_camera->Position);
    rb_foliage_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - _rb_fol_t0)
            .count(); //
}

// Startup and upload-only waits have no world selection to report. A retained
// snapshot can only establish coverage for the frame that actually drew it.
static bool HasCurrentFarFrame(const Luminumbra::Rendering::RenderPipeline& pipeline) {
    const auto& diagnostic = pipeline.far_world_diagnostic();
    return diagnostic.captured && diagnostic.frame == pipeline.far_world_render_frame();
}

// Entry/capture only: the local query visits at most (2 * 12 + 1)^2 columns.
// No world-store traversal or allocation is added to the simulation tick path.
static Luminumbra::Client::WorldPresentationReadiness
ObserveWorldPresentation(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                         const Luminumbra::Rendering::RenderPipeline& pipeline,
                         const Luminumbra::Vec3& position,
                         int radius,
                         bool water_prepared) {
    const auto coverage = world.get_camera_local_coverage_stats(position, radius);
    const auto& streaming = world.get_streaming_telemetry_stats();
    const auto& uploads = pipeline.get_last_mesh_upload_stats();
    // Not `far`: <windows.h> defines `far` (and `near`) as empty macros.
    const auto far_world = pipeline.far_world_reporting_state();
    bool horizon = far_world.coverage_settled;
    if (HasCurrentFarFrame(pipeline) &&
        far_world.selection.effective == Luminumbra::Rendering::FarWorldMode::Legacy) {
        if (!far_world.selection.advance) {
            horizon = true; // Explicitly disabled optional far terrain.
        } else if (const auto* legacy = pipeline.legacy_far_compatibility()) {
            const auto& diagnostic = legacy->coverage_diagnostics();
            horizon = diagnostic.enabled && diagnostic.wanted > 0 && diagnostic.missing == 0 &&
                      diagnostic.stale == 0 && diagnostic.pending == 0 &&
                      diagnostic.resident == diagnostic.wanted;
        }
    }
    const auto* foliage = pipeline.foliage();
    return {.terrain = Luminumbra::Client::NearTerrainPrepared(coverage.expected_surface_chunks,
                                                               coverage.ready_surface_chunks,
                                                               coverage.pending_lod_chunks,
                                                               coverage.lod_unknown_chunks) &&
                       uploads.terrain_uploads_deferred == 0,
            .horizon = horizon,
            .water = Luminumbra::Client::InitialWaterPrepared(water_prepared,
                                                              uploads.water_uploads_deferred),
            .foliage = !foliage || !foliage->enabled() ||
                       (foliage->archetype_count() > 0 && !foliage->build_pending()),
            .uploads = pipeline.render_uploads_settled(),
            .streaming = streaming.quiescent()};
}

// The player's farming and terrain keys for one frame. Every verb is edge-triggered: one
// action per key press. Scenario and gate runs never reach these, so their determinism is
// unaffected.
namespace VerbEvent = Luminumbra::Client::Audio::VerbEvent;
static void PlayEvent(Luminumbra::Client::IAudioManager& audio,
                      Luminumbra::Client::Audio::SoundGaps& gaps,
                      const char* event,
                      const glm::vec3& at) {
    Luminumbra::Client::Audio::WorldSound sound{.event = event, .material = {}};
    sound.state.position = at;
    // False when the sound engine has nothing for it, so the older recording plays instead.
    if (!Luminumbra::Client::Audio::SendWorldSound(
            audio.Sounds(), audio.PhysicalMaterials(), sound, gaps))
        audio.PlayOneShot(event, at);
}

struct PlayerVerbs {
    ClientAppContext& app;
    GLFWwindow* window;
    const UiInputRouter& router;
    const Luminumbra::Client::LocalBodyHost& player;
    Luminumbra::Rendering::Camera& camera;
    Luminumbra::Client::IAudioManager* audio;
    Luminumbra::world::GameSession& session;
    // Where the action ray starts: the settled eye of the own body, as the host works it out,
    // and else the camera. The camera is smoothed on its way there.
    std::optional<glm::vec3> ray = {};

    [[nodiscard]] glm::vec3 Eye() const {
        return ray ? *ray : glm::vec3(camera.Position);
    }
    [[nodiscard]] bool Down(int key) const {
        return router.GameplayKeyAllowed(key) && glfwGetKey(window, key) == GLFW_PRESS;
    }
    // The action's key, or the mouse or controller button the player gave it.
    [[nodiscard]] bool Down(Luminumbra::Client::InputAction action) const {
        return Down(player.key(action)) || player.DeviceHeld(action);
    }
    [[nodiscard]] bool Pressed(Luminumbra::Client::InputAction action, bool& previous) const {
        const bool now = Down(action);
        const bool fired = now && !previous;
        previous = now;
        return fired;
    }
    // False when the sound engine has nothing for it, so the older recording plays instead.
    bool Send(Luminumbra::Client::Audio::WorldSound sound, const glm::vec3& at) const {
        sound.state.position = at;
        return Luminumbra::Client::Audio::SendWorldSound(
            audio->Sounds(), audio->PhysicalMaterials(), sound, app.audio.world.gaps);
    }
    void Play(const char* event, const glm::vec3& at) const {
        if (audio && !Send({.event = event, .material = {}}, at))
            audio->PlayOneShot(event, at);
    }
    void Strike(std::string_view material, const char* recording, const glm::vec3& at) const {
        if (audio && !Send({.event = {},
                            .material = std::string(material),
                            .contact = Luminumbra::Client::Audio::SurfaceContact::Impact},
                           at))
            audio->PlayOneShot(recording, at);
    }
};

static void UpdateFarmSpecies(ClientAppContext& g_app,
                              const std::filesystem::path& root_dir,
                              double frame_seconds) {
    if (!g_app.hud.game->farmSpecies.NeedsUpdate(frame_seconds))
        return;
    using SpeciesUpdate = Luminumbra::Client::App::FarmSpeciesCache::UpdateResult;
    const auto species_update =
        g_app.hud.game->farmSpecies.Update(frame_seconds, FoliageDirectory(root_dir) / "species");
    if (species_update == SpeciesUpdate::Unchanged)
        return;
    for (const auto& error : g_app.hud.game->farmSpecies.diagnostics())
        LUMINUMBRA_CORE_WARN("Farm species: {}", error);
    if (species_update == SpeciesUpdate::Recovered)
        LUMINUMBRA_CORE_INFO("Farm species: directory load recovered");
}

// FarmCycleSpecies (V) cycles the selected species to plant.
static void CycleFarmSpecies(const PlayerVerbs& verbs) {
    auto& hud = verbs.app.hud;
    const auto& species = hud.game->farmSpecies.all();
    if (!verbs.Pressed(Luminumbra::Client::InputAction::FarmCycleSpecies,
                       verbs.app.interactions.farmCycleSpecies) ||
        species.empty())
        return;
    hud.game->farmSelectedSpecies =
        (hud.game->farmSelectedSpecies + 1) % static_cast<int>(species.size());
    if (verbs.audio)
        verbs.audio->PlayOneShot2D("ui_button_click");
    LUMINUMBRA_CORE_INFO("Farm: selected species '{}'",
                         species[static_cast<std::size_t>(hud.game->farmSelectedSpecies)].id);
}

static void PlantAtAim(const PlayerVerbs& verbs, const Luminumbra::Vec3& aim) {
    auto& hud = verbs.app.hud;
    const auto& species = hud.game->farmSpecies.all();
    if (species.empty())
        return;
    const std::uint64_t tick = verbs.session.GetSimulationTickCount();
    const luminumbra::foliage::SpeciesTemplate& tmpl =
        species[static_cast<std::size_t>(hud.game->farmSelectedSpecies) % species.size()];
    auto rng = luminumbra::core::DeterministicRng::seeded(
        luminumbra::foliage::kPlantSeedOffset,
        static_cast<std::uint64_t>(static_cast<std::int64_t>(aim.x * 8.0f)),
        static_cast<std::uint64_t>(static_cast<std::int64_t>(aim.z * 8.0f)) ^ tick);
    if (hud.game->farming.Seed(verbs.session.GetRegistry(), aim, tmpl, rng, tick) == entt::null)
        return;
    verbs.Play(VerbEvent::kPlant, glm::vec3(aim.x, aim.y, aim.z));
    LUMINUMBRA_CORE_INFO("Farm: planted {} ({} seeds left)", tmpl.id, hud.game->farming.seeds);
}

// For trying a fire: a stand-in hearth on the ground two metres ahead of the player.
static Luminumbra::Client::Debug::CommandResult
PlaceHearthAhead(Luminumbra::world::GameSession& session,
                 const Luminumbra::Systems::SHIELD_WorldSystem& world,
                 const glm::vec3& feet,
                 const Luminumbra::Rendering::Camera& camera,
                 float sky_open) {
    glm::vec3 ahead(camera.Front.x, 0.0f, camera.Front.z);
    ahead = glm::length(ahead) > 0.01f ? glm::normalize(ahead) : glm::vec3(0.0f, 0.0f, -1.0f);
    glm::vec3 at = feet + 2.0f * ahead;
    const auto ground = world.LoadedSurfaceHeightAt(static_cast<int>(std::lround(at.x)),
                                                    static_cast<int>(std::lround(at.z)));
    // Under a roof the surface is overhead, so stay at the player's height there.
    if (ground && std::abs(*ground - feet.y) < 1.5f)
        at.y = *ground;
    const auto result =
        session.SubmitCommand(Luminumbra::Client::App::HearthPlaceCommand(at, sky_open),
                              {Luminumbra::Commands::EntryPoint::Console,
                               Luminumbra::Commands::Authority::Authoritative});
    const bool accepted = result.status == Luminumbra::Commands::Status::Queued ||
                          result.status == Luminumbra::Commands::Status::Ok;
    return {accepted, result.message, result.status};
}

// Use the hearth in reach, and write the prompt for it. Returns whether one is in reach.
// In a visited world the host decides.
static bool
HandleHearthVerbs(const PlayerVerbs& verbs, double now, Luminumbra::Client::VisitClient* visit) {
    using IA = Luminumbra::Client::InputAction;
    namespace App = Luminumbra::Client::App;
    auto& game = *verbs.app.hud.game;
    const int use_key = verbs.player.key(IA::Interact);
    const int other_key = verbs.player.key(IA::InteractOther);
    const bool use = verbs.Down(IA::Interact);
    const bool other = verbs.Down(IA::InteractOther);
    const auto* hearth =
        App::HearthInReach(verbs.session.PlacedHearths(), verbs.player.GetPosition());
    if (!hearth) {
        game.hearthUse.Leave(use, other);
        return false;
    }
    const auto offer = App::OfferAt(*hearth);
    if (const auto action = game.hearthUse.Update(offer, use, other, now); action && visit) {
        (void)visit->TendFire(hearth->id, hearth->Position(), *action);
    } else if (action) {
        const auto result =
            verbs.session.SubmitCommand(App::HearthCommand(offer.id, *action),
                                        {Luminumbra::Commands::EntryPoint::Shortcut,
                                         Luminumbra::Commands::Authority::Authoritative});
        if (result.status != Luminumbra::Commands::Status::Queued &&
            result.status != Luminumbra::Commands::Status::Ok)
            LUMINUMBRA_CORE_WARN("Hearth: {}", result.message);
    }
    game.usePrompt = App::HearthPrompt(
        offer, KeyDisplayLabel(use_key), KeyDisplayLabel(other_key), game.hearthUse.Progress());
    return true;
}

struct FoodUse {
    std::uint64_t body = 0;
    const Luminumbra::world::SessionHands* hands = nullptr; // what a visitor carries
    std::function<void()> eat;                              // asks the simulation
};

// The use key on the plant or wild tree at `aim`, or else on the food in the hand, with its
// prompt. Null `aim`: the player looks at no ground. `busy`: the key means something else.
static std::optional<Luminumbra::Client::App::PlantVerb> UsePlantOrFood(const PlayerVerbs& verbs,
                                                                        const Luminumbra::Vec3* aim,
                                                                        bool busy,
                                                                        const FoodUse& food) {
    using IA = Luminumbra::Client::InputAction;
    namespace App = Luminumbra::Client::App;
    auto& game = *verbs.app.hud.game;
    const std::string use_key = KeyDisplayLabel(verbs.player.key(IA::Interact));
    const bool use = verbs.Down(IA::Interact);
    const bool pressed = verbs.Pressed(IA::Interact, verbs.app.interactions.foodUse);
    const auto* world = verbs.session.GetWorldSystem();
    game.needsBody = food.body;
    const auto chosen = App::ChoosePlantOrFood(
        busy,
        world && aim && !busy ? game.plantUse.OfferAt(verbs.session.GetRegistry(), *world, *aim)
                              : std::nullopt,
        busy ? std::nullopt : App::FoodAtHand(verbs.session, food.body, food.hands));
    if (chosen.plant) {
        const auto verb = game.plantUse.Update(*chosen.plant, use, glfwGetTime());
        game.usePrompt = App::PlantPrompt(*chosen.plant, use_key, game.plantUse.Progress());
        return verb;
    }
    game.plantUse.Leave(use);
    if (chosen.food) {
        game.usePrompt = App::EatPrompt(*chosen.food, use_key);
        if (pressed)
            food.eat();
    }
    return std::nullopt;
}

// Plant / water / fertilize / harvest (K/G/H/J) the plant nearest the player's aim point,
// via the deterministic FarmingSystem verbs (FarmingController).
static void HandleFarmingVerbs(const PlayerVerbs& verbs,
                               ProcgenPlantState& g_procgen,
                               bool busy,
                               const FoodUse& food) {
    using IA = Luminumbra::Client::InputAction;
    CycleFarmSpecies(verbs);
    const auto& camera = verbs.camera;
    const glm::vec3 ahead = glm::normalize(glm::vec3(camera.Front.x, 0.0f, camera.Front.z));
    const glm::vec3 aimXZ = glm::vec3(camera.Position) + ahead * 3.0f;
    const auto* world = verbs.session.GetWorldSystem();
    const float aimY = world ? world->GetTerrainHeightAt(aimXZ.x, aimXZ.z) : aimXZ.y;
    const Luminumbra::Vec3 aim(aimXZ.x, aimY, aimXZ.z);
    const glm::vec3 aimSnd(aim.x, aim.y, aim.z);
    auto& registry = verbs.session.GetRegistry();
    auto& farming = verbs.app.hud.game->farming;
    auto& held = verbs.app.interactions;
    using PlantVerb = Luminumbra::Client::App::PlantVerb;
    const auto used = UsePlantOrFood(verbs, &aim, busy, food);
    // Settings saved before the use key existed may still plant with it. Using things wins.
    const bool plant_key_is_busy =
        !verbs.app.hud.game->usePrompt.empty() &&
        verbs.player.key(IA::FarmPlant) == verbs.player.key(IA::Interact);
    if (verbs.Pressed(IA::FarmPlant, held.farmPlant) && !plant_key_is_busy)
        PlantAtAim(verbs, aim);
    // Tend the nearest plant; if there's no SIM plant in reach but a wild scatter tree is,
    // PROMOTE it to a sim plant first (unification: one continuum).
    bool promoted = false;
    const auto pick = [&]() -> entt::entity {
        entt::entity e = luminumbra::foliage::FarmingController::NearestPlant(registry, aim, 3.0f);
        if (e != entt::null)
            return e;
        e = PromoteNearestScatter(
            g_procgen, registry, aim, 3.0f, verbs.session.GetSimulationTickCount());
        if (e != entt::null) {
            promoted = true;
            verbs.Play(VerbEvent::kPlant, aimSnd);
            LUMINUMBRA_CORE_INFO("Farm: promoted a wild plant to a tended crop");
            return e;
        }
        return world ? PlantToTend(registry, *world, aim, verbs.session.GetSimulationTickCount())
                     : e;
    };
    const auto asked = [&](IA key, bool& previous, PlantVerb verb) {
        return verbs.Pressed(key, previous) || used == verb;
    };
    if (asked(IA::FarmWater, held.farmWater, PlantVerb::Water) && farming.Water(registry, pick()))
        verbs.Play(VerbEvent::kWater, aimSnd);
    if (asked(IA::FarmFertilize, held.farmFertilize, PlantVerb::Feed) &&
        farming.Fertilize(registry, pick()))
        verbs.Play(VerbEvent::kFertilize, aimSnd);
    if (asked(IA::FarmHarvest, held.farmHarvest, PlantVerb::Harvest)) {
        const auto hr = luminumbra::game::HarvestIntoWorld(verbs.session, farming, pick());
        if (hr.harvestable) {
            verbs.Play(VerbEvent::kHarvest, aimSnd);
            LUMINUMBRA_CORE_INFO("Farm: harvested yield {:.2f} (+{} seeds, {} total)",
                                 hr.yield,
                                 hr.seeds,
                                 farming.harvests);
        }
    }
    // A promotion suppressed a scatter instance -> rebuild the scatter cache so
    // the next composite re-bake (RebakeAllPlants) drops the now-promoted dup.
    if (promoted)
        BakeProcgenPlants(g_procgen);
}

// Digging picks its sample from the material we're cutting into.
static const char* DigSound(Luminumbra::MaterialType material) {
    switch (material) {
        case Luminumbra::MaterialType::Stone:
        case Luminumbra::MaterialType::Deepslate:
        case Luminumbra::MaterialType::LuminCrystal:
            return "dig_stone";
        case Luminumbra::MaterialType::Sand:
            return "dig_sand";
        default:
            return "dig_soil";
    }
}

// Carve (R) or raise (T) the voxel terrain at the player's aim point via the
// deterministic SHIELD_WorldSystem::EditTerrainVoxel: it edits sdf_data, remeshes,
// rebuilds colliders, and couples the water bed so a dig DRAINS a river/lake and a fill
// DAMS it.
static void HandleTerraformVerbs(const PlayerVerbs& verbs) {
    using IA = Luminumbra::Client::InputAction;
    auto& held = verbs.app.interactions;
    const bool dig = verbs.Pressed(IA::TerrainDig, held.terraformDig);
    const bool fill = verbs.Pressed(IA::TerrainFill, held.terraformFill);
    auto* world = verbs.session.GetWorldSystem();
    if (!dig && !fill)
        return;
    // Aim where the player looks: a point ~5 m down the camera ray.
    constexpr float kReach = 5.0f, kRadius = 3.0f;
    const glm::vec3 aim = verbs.Eye() + glm::normalize(verbs.camera.Front) * kReach;
    const int n = world->EditTerrainVoxel(
        Luminumbra::Vec3(aim.x, aim.y, aim.z), kRadius, fill, verbs.session.GetPhysicsSystem());
    const float height = world->GetTerrainHeightAt(aim.x, aim.z);
    const auto ground = world->SurfaceVertexMaterial(aim.x, aim.z, height);
    if (fill)
        verbs.Play(VerbEvent::kPlaceTerrain, aim);
    else
        verbs.Strike(Luminumbra::Client::Audio::GroundMaterialId(ground), DigSound(ground), aim);
    // Water re-routes when the edit borders standing water (a dig DRAINS, a fill DAMS) ->
    // a one-shot rush so the coupling is heard, not just seen.
    const auto wet = [&](const auto& offset) {
        const float x = aim.x + offset[0], z = aim.z + offset[1];
        return world->WaterLevelAt(x, z) > world->GetTerrainHeightAt(x, z) + 0.4f;
    };
    if (std::ranges::any_of(held.waterProbeRing, wet))
        verbs.Play(VerbEvent::kPourWater, aim);
    LUMINUMBRA_CORE_INFO("Terraform: {} {} chunk(s) at ({:.1f},{:.1f},{:.1f})",
                         fill ? "filled" : "dug",
                         n,
                         aim.x,
                         aim.y,
                         aim.z);
}

static constexpr const char* kEatSound = "creature_feed"; // chewing

static const char* VisitActionSound(Luminumbra::world::GameSession& session,
                                    Luminumbra::world::SessionActionKind kind,
                                    const glm::vec3& at,
                                    bool prop) {
    using Kind = Luminumbra::world::SessionActionKind;
    switch (kind) {
        case Kind::Dig: {
            auto* world = session.GetWorldSystem();
            const float height = world->GetTerrainHeightAt(at.x, at.z);
            return DigSound(world->SurfaceVertexMaterial(at.x, at.z, height));
        }
        case Kind::Fill:
            return "terraform_place";
        case Kind::Plant:
            return "farm_plant";
        case Kind::Water:
            return "farm_water";
        case Kind::Fertilize:
            return "farm_fertilize";
        case Kind::Harvest:
            return "farm_harvest";
        case Kind::PickUp:
            return prop ? nullptr : "item_pick_up";
        case Kind::Throw:
            return prop ? nullptr : "item_throw";
        case Kind::StowInPack:
            return "item_pick_up";
        case Kind::Eat:
        case Kind::EatFromPack:
            return kEatSound;
        default:
            return nullptr;
    }
}

// What the other players do is heard where they do it, also while this player is in a menu.
static void HearVisitDeeds(Luminumbra::Client::VisitClient& visit,
                           Luminumbra::world::GameSession& session,
                           Luminumbra::Client::IAudioManager* audio,
                           Luminumbra::Client::Audio::SoundGaps& gaps,
                           std::vector<Luminumbra::Client::Audio::WorldSound>& handed) {
    using Kind = Luminumbra::world::SessionActionKind;
    for (const auto& deed : visit.TakeDeeds()) {
        glm::vec3 at(deed.at_mm[0], deed.at_mm[1], deed.at_mm[2]);
        at *= 0.001f;
        const char* const event = VisitActionSound(session, deed.kind, at, deed.item == 0);
        if (deed.kind == Kind::Throw || deed.kind == Kind::Equip || deed.kind == Kind::Eat ||
            deed.kind == Kind::StowInPack || deed.kind == Kind::EatFromPack)
            at = visit.HandsAt(deed).value_or(at);
        if (deed.kind == Kind::Equip)
            handed.push_back(Luminumbra::Client::Audio::EquipSound(
                {deed.player, deed.tick, deed.subject, true, at}));
        if (audio && event)
            PlayEvent(*audio, gaps, event, at);
    }
}

// Take, set down or let go of the loose prop in front of the player with the use key, and write
// the prompt for it. `body` is the player's own body. The throw and melee keys belong to that
// body, which moves props too. `send` asks the simulation, which checks it all. True while the
// use key means a prop.
static bool HandlePropVerbs(
    const PlayerVerbs& verbs,
    const Luminumbra::world::LooseProps* props,
    std::uint64_t body,
    bool at_hearth,
    const std::function<void(Luminumbra::Client::App::PropVerb, const glm::dvec3&)>& send) {
    using IA = Luminumbra::Client::InputAction;
    namespace App = Luminumbra::Client::App;
    const bool use = verbs.Pressed(IA::Interact, verbs.app.interactions.propUse);
    const auto* world = verbs.session.GetWorldSystem();
    if (at_hearth || !props || !world || body == 0)
        return false;
    const App::PropGroundHeight ground = [world](double x, double z) {
        return world->GetTerrainHeightAt(static_cast<float>(x), static_cast<float>(z));
    };
    const glm::dvec3 eye(verbs.Eye());
    const glm::dvec3 front(verbs.camera.Front);
    const auto held = props->HeldBy(body);
    const auto sight =
        App::PropInSight(*props, eye, front, App::kPropSightMetres, held ? held->id : 0);
    verbs.app.hud.game->usePrompt =
        App::PropPrompt(*props,
                        held,
                        sight,
                        {.take = KeyDisplayLabel(verbs.player.key(IA::Interact)),
                         .toss = KeyDisplayLabel(verbs.player.key(IA::Throw)),
                         .strike = KeyDisplayLabel(verbs.player.key(IA::Melee))});
    if (use && held)
        send(App::PropVerb::Release, App::PropSetDownAim(*props, held->id, ground, eye, front));
    else if (use && sight)
        send(App::PropVerb::PickUp, sight->aim);
    return held || sight;
}

// Open the container in front of the player with the use key, open the pack anywhere, and put the
// held item away. True while the use key means a container.
static bool HandleContainerVerbs(const PlayerVerbs& verbs,
                                 const Luminumbra::Client::App::ContainerHands& hands,
                                 bool busy,
                                 double now) {
    using IA = Luminumbra::Client::InputAction;
    namespace App = Luminumbra::Client::App;
    auto& game = *verbs.app.hud.game;
    auto& edges = verbs.app.interactions;
    const bool use = verbs.Pressed(IA::Interact, edges.containerUse);
    if (verbs.Pressed(IA::PutAway, edges.putAway))
        game.containerScreen.PutAway(hands, now);
    if (verbs.Pressed(IA::Pack, edges.pack) && game.containerScreen.OpenPack(hands)) {
        App::SetContainerOpen(verbs.window, App::ContainerScreen::kPackOnly);
        return true;
    }
    const auto* seen =
        busy
            ? nullptr
            : App::ContainerInSight(hands, glm::dvec3(verbs.Eye()), glm::dvec3(verbs.camera.Front));
    if (!seen)
        return false;
    game.usePrompt = App::ContainerPrompt(
        *seen, *verbs.session.PlacedContainers(), KeyDisplayLabel(verbs.player.key(IA::Interact)));
    if (use) {
        game.containerScreen.Open(hands, seen->id, now);
        Luminumbra::Client::App::SetContainerOpen(verbs.window, seen->id);
    }
    return true;
}

// Every frame in a world, also while the container's page owns the input.
static void RunContainerScreen(ClientAppContext& app,
                               GLFWwindow* window,
                               const Luminumbra::Client::App::ContainerHands& hands,
                               Luminumbra::Client::RmlUiManager& ui,
                               double now) {
    auto& screen = app.hud.game->containerScreen;
    if (screen.shown() == 0) {
        screen.Continue(hands, now);
        return;
    }
    if (app.hud.containerOpen != 0 && !screen.Update(hands, &ui, now))
        Luminumbra::Client::App::SetContainerOpen(window, 0);
    if (app.hud.containerOpen == 0)
        screen.Leave(hands);
}

static const std::string& FirstOf(const std::string& error, const std::string& other) {
    return error.empty() ? other : error;
}

// The use key means the first of these that is there: a hearth, a loose prop, a container, a plant
// that can use something now, the food in the hand. What the player looks at comes before what the
// hand holds, and the prompt names what the key will do.
//
// The same keys in a visited world. Nothing changes here: the host decides, and its answer
// arrives with a later tick.
static void HandleVisitVerbs(const PlayerVerbs& verbs,
                             Luminumbra::Client::VisitClient& visit,
                             Luminumbra::Client::RmlUiManager* ui,
                             double now) {
    using IA = Luminumbra::Client::InputAction;
    using Kind = Luminumbra::world::SessionActionKind;
    auto& hud = verbs.app.hud;
    auto& held = verbs.app.interactions;
    CycleFarmSpecies(verbs);
    const bool at_hearth = HandleHearthVerbs(verbs, now, &visit);
    using Luminumbra::Client::App::PropVerb;
    const bool at_prop =
        HandlePropVerbs(verbs,
                        visit.props(),
                        visit.body_id(),
                        at_hearth,
                        [&](PropVerb verb, const glm::dvec3& aim) {
                            (void)visit.ActAt(verb == PropVerb::PickUp ? Kind::PickUp : Kind::Throw,
                                              Luminumbra::Vec3(aim));
                        });
    const bool at_container = HandleContainerVerbs(
        verbs,
        Luminumbra::Client::App::LocalContainerHands(verbs.session, &visit, ui),
        at_hearth || at_prop,
        now);
    const auto& species = hud.game->farmSpecies.all();
    const auto send = [&](Kind kind) {
        std::string planted;
        if (kind == Kind::Plant) {
            if (species.empty())
                return;
            planted =
                species[static_cast<std::size_t>(hud.game->farmSelectedSpecies) % species.size()]
                    .id;
        }
        const glm::vec3 eye = verbs.Eye();
        (void)visit.Act(kind, eye, verbs.camera.Front, planted);
    };
    const auto ask = [&](IA key, bool& previous, Kind kind) {
        if (verbs.Pressed(key, previous))
            send(kind);
    };
    using PlantVerb = Luminumbra::Client::App::PlantVerb;
    const auto* world = verbs.session.GetWorldSystem();
    // The same point the request will aim at.
    const auto aimed = world ? Luminumbra::Client::AimVisitAction(Kind::Water,
                                                                  *world,
                                                                  verbs.session.GetGroundObjects(),
                                                                  verbs.Eye(),
                                                                  verbs.camera.Front,
                                                                  {},
                                                                  nullptr)
                             : std::nullopt;
    const auto used = UsePlantOrFood(verbs,
                                     aimed ? &aimed->aim : nullptr,
                                     at_hearth || at_prop || at_container,
                                     {.body = visit.body_id(), .hands = visit.hands(), .eat = [&] {
                                          send(Kind::Eat);
                                      }});
    if (used)
        send(*used == PlantVerb::Water  ? Kind::Water
             : *used == PlantVerb::Feed ? Kind::Fertilize
                                        : Kind::Harvest);
    // Settings saved before the use key existed may still plant with it. Using things wins.
    const bool plant_key_is_busy =
        !hud.game->usePrompt.empty() &&
        verbs.player.key(IA::FarmPlant) == verbs.player.key(IA::Interact);
    if (verbs.Pressed(IA::FarmPlant, held.farmPlant) && !plant_key_is_busy)
        send(Kind::Plant);
    ask(IA::FarmWater, held.farmWater, Kind::Water);
    ask(IA::FarmFertilize, held.farmFertilize, Kind::Fertilize);
    ask(IA::FarmHarvest, held.farmHarvest, Kind::Harvest);
    ask(IA::TerrainDig, held.terraformDig, Kind::Dig);
    ask(IA::TerrainFill, held.terraformFill, Kind::Fill);
    // Taking, throwing and hitting are the body's own, as in a world of its own. These two are
    // for items that a player already carried in a save from before that.
    const auto* carried = visit.hands();
    const auto carries = [](const auto& item) {
        return item.has_value();
    };
    const bool has_prop = visit.props() && visit.props()->HeldBy(visit.body_id());
    if (carried && !has_prop && !verbs.player.HoldsItem() &&
        std::ranges::any_of(carried->items, carries)) {
        ask(IA::Throw, held.visitThrow, Kind::Throw);
        ask(IA::Reload, held.visitEquip, Kind::Equip);
    }
}

// What the host said. Also while a page owns the input.
static void ShowVisitAnswers(const PlayerVerbs& verbs,
                             Luminumbra::Client::VisitClient& visit,
                             Luminumbra::Client::RmlUiManager* ui) {
    using Kind = Luminumbra::world::SessionActionKind;
    auto& hud = verbs.app.hud;
    while (const auto answer = visit.TakeAnswer()) {
        if (!answer->text.empty() && ui)
            ui->ShowMessage(answer->text);
        using Result = Luminumbra::world::SessionActionResult;
        if (answer->result != Result::Done)
            continue;
        if (answer->kind == Kind::Equip)
            verbs.app.audio.world.handed.push_back(Luminumbra::Client::Audio::EquipSound(
                {.owner = visit.body_id(),
                 .tick = verbs.session.GetSimulationTickCount(),
                 .position = glm::vec3(verbs.camera.Position)}));
        if (const auto* sound =
                VisitActionSound(verbs.session, answer->kind, answer->at, answer->prop))
            verbs.Play(sound, answer->at);
    }
    if (const auto* hands = visit.hands()) {
        hud.game->farming.seeds = hands->seeds;
        hud.game->farming.harvests = hands->harvests;
    }
}

static const std::optional<glm::vec3> kNoRayOrigin;

// Tells the world what death costs this player, whenever it does not know the saved choice.
static void TellDeathCost(Luminumbra::Client::App::DeathCostChoice& choice,
                          std::string_view chosen,
                          Luminumbra::world::GameSession& session,
                          Luminumbra::Client::VisitClient* visit,
                          const glm::vec3& eye) {
    const auto body = visit ? visit->body_id() : Luminumbra::Client::App::LoneAvatar(session);
    const auto cost = choice.Update(session, body, chosen, glfwGetTime());
    if (!cost)
        return;
    if (visit) {
        (void)visit->ChooseDeathCost(*cost, eye);
        return;
    }
    const auto result = session.SubmitCommand("health.death_cost " + std::to_string(body) + ' ' +
                                                  std::to_string(*cost),
                                              {Luminumbra::Commands::EntryPoint::Shortcut,
                                               Luminumbra::Commands::Authority::Authoritative});
    if (result.status != Luminumbra::Commands::Status::Queued &&
        result.status != Luminumbra::Commands::Status::Ok)
        LUMINUMBRA_CORE_WARN("The cost of death: {}", result.message);
}

// Tells the world whether this player looks through a free camera, whenever it does not know.
static void TellWatching(Luminumbra::Client::App::WatchingNotice& notice,
                         bool watching,
                         Luminumbra::world::GameSession& session,
                         Luminumbra::Client::VisitClient* visit,
                         const glm::vec3& eye) {
    const auto body = visit ? visit->body_id() : Luminumbra::Client::App::LoneAvatar(session);
    const auto now = notice.Update(session, body, watching, glfwGetTime());
    if (!now)
        return;
    if (visit) {
        (void)visit->Watch(*now, eye);
        return;
    }
    const auto result =
        session.SubmitCommand("hunters.watching " + std::to_string(body) + (*now ? " 1" : " 0"),
                              {Luminumbra::Commands::EntryPoint::Shortcut,
                               Luminumbra::Commands::Authority::Authoritative});
    if (result.status != Luminumbra::Commands::Status::Queued &&
        result.status != Luminumbra::Commands::Status::Ok)
        LUMINUMBRA_CORE_WARN("The free camera: {}", result.message);
}

static void HandlePlayerVerbs(ClientAppContext& g_app,
                              GLFWwindow* window,
                              GameState currentState,
                              const RuntimeScenarioConfig& scenario_config,
                              const std::filesystem::path& root_dir,
                              const Luminumbra::Client::LocalBodyHost* player,
                              const std::optional<glm::vec3>& rayOrigin,
                              Luminumbra::Rendering::Camera* g_camera,
                              Luminumbra::Client::IAudioManager* audioManager,
                              Luminumbra::world::GameSession* gameSession,
                              ProcgenPlantState& g_procgen,
                              const UiInputRouter& inputRouter,
                              double frame_seconds,
                              Luminumbra::Client::VisitClient* visit,
                              Luminumbra::Client::RmlUiManager* ui) {
    if (!player || currentState != GameState::IN_GAME || scenario_config.active() || !gameSession ||
        !g_camera) {
        g_app.hud.game->containerScreen = {};
        if (g_app.hud.containerOpen != 0) {
            g_app.hud.containerOpen = 0;
            Luminumbra::Client::App::RefreshInputOwnership(window);
        }
        return;
    }
    const PlayerVerbs verbs{
        g_app, window, inputRouter, *player, *g_camera, audioManager, *gameSession, rayOrigin};
    const auto container_hands =
        Luminumbra::Client::App::LocalContainerHands(*gameSession, visit, ui, [&verbs](auto act) {
            using enum Luminumbra::world::PackAct;
            if (act == Stow || act == Eat)
                verbs.Play(act == Eat ? kEatSound : "item_pick_up",
                           glm::vec3(verbs.camera.Position));
        });
    if (ui)
        RunContainerScreen(g_app, window, container_hands, *ui, frame_seconds);
    if (visit)
        ShowVisitAnswers(verbs, *visit, ui);
    if (!inputRouter.GameplayAllowed() || g_app.hud.paused)
        return;
    UpdateFarmSpecies(g_app, root_dir, frame_seconds);
    if (visit) {
        HandleVisitVerbs(verbs, *visit, ui, frame_seconds);
        return;
    }
    const bool at_hearth = HandleHearthVerbs(verbs, frame_seconds, nullptr);
    using Luminumbra::Client::App::PropVerb;
    const bool at_prop =
        HandlePropVerbs(verbs,
                        gameSession->Props(),
                        Luminumbra::Client::App::LoneAvatar(*gameSession),
                        at_hearth,
                        [&](PropVerb verb, const glm::dvec3& aim) {
                            const auto result = gameSession->SubmitCommand(
                                Luminumbra::Client::App::PropCommand(verb, aim),
                                {Luminumbra::Commands::EntryPoint::Shortcut,
                                 Luminumbra::Commands::Authority::Authoritative});
                            if (result.status != Luminumbra::Commands::Status::Queued &&
                                result.status != Luminumbra::Commands::Status::Ok)
                                LUMINUMBRA_CORE_WARN("Prop: {}", result.message);
                        });
    const bool at_container =
        HandleContainerVerbs(verbs, container_hands, at_hearth || at_prop, frame_seconds);
    const auto eat = [&] {
        const auto result =
            gameSession->SubmitCommand("needs.eat_held",
                                       {Luminumbra::Commands::EntryPoint::Shortcut,
                                        Luminumbra::Commands::Authority::Authoritative});
        if (result.status == Luminumbra::Commands::Status::Queued ||
            result.status == Luminumbra::Commands::Status::Ok)
            verbs.Play(kEatSound, glm::vec3(g_camera->Position));
        else
            LUMINUMBRA_CORE_WARN("Eating: {}", result.message);
    };
    HandleFarmingVerbs(
        verbs,
        g_procgen,
        at_hearth || at_prop || at_container,
        {.body = Luminumbra::Client::App::LoneAvatar(*gameSession), .hands = nullptr, .eat = eat});
    if (gameSession->GetWorldSystem())
        HandleTerraformVerbs(verbs);
}

// Grandfathered monolith: main() currently scores 1281 against the gate's 250 threshold.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
int main(int argc, char* argv[]) {
    if (luminumbra::core::PrintEngineVersionIfRequested(
            argc, argv, luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision)) {
        return 0;
    }
    Luminumbra::Client::BackendRestart backend_restart(argc, argv);
    // Engine previews and scenarios read foliage through the verified game pack.
    Luminumbra::Client::SetFoliageDirectoryResolver(&Luminumbra::Client::App::FoliageDirectory);
    // After --version (which runs nothing), a --verdict-out run replaces any stale verdict
    // before ANY admission or option check, so every later refusal (scenario, temporal,
    // path, benchmark, camera or capture options) leaves a complete, unmeasured verdict
    // rather than a previous run's pass. Only a missing path refuses first. The logger is
    // not initialized yet, so report on stderr.
    const std::string verdict_out_arg = GetCommandLineOption(argc, argv, "--verdict-out", "");
    const std::filesystem::path verdict_out = Luminumbra::Filesystem::PathFromUtf8(verdict_out_arg);
    const bool verdict_requested = HasCommandLineOption(argc, argv, "--verdict-out");
    const auto verdict_mode = GetCommandLineOption(argc, argv, "--survey", "").empty()
                                  ? Luminumbra::Rendering::CaptureVerdictMode::Timelapse
                                  : Luminumbra::Rendering::CaptureVerdictMode::Survey;
    if (verdict_requested) {
        if (verdict_out.empty() || verdict_out_arg.starts_with("--")) {
            std::fprintf(stderr, "--verdict-out requires a path\n");
            return 2;
        }
        if (!Luminumbra::Rendering::CaptureVerdict::WriteJson(
                verdict_out,
                Luminumbra::Rendering::CaptureVerdict::IncompleteRunJson(verdict_mode))) {
            std::fprintf(stderr,
                         "Cannot initialize capture verdict at %s\n",
                         Luminumbra::Filesystem::GenericUtf8PathString(verdict_out).c_str());
            return 2;
        }
    }
    // The client and QA app share this entry point. Refuse unknown scenarios before
    // the path parser or logger can create any other output.
    try {
        (void)ResolveRuntimeScenario(argc, argv);
    } catch (const std::invalid_argument& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 2;
    }
    const auto benchmark_process_start = std::chrono::steady_clock::now();
    ClientRuntimeState runtime;
    auto& g_camera = runtime.camera;
    auto& g_app = runtime.app;
    g_app.hud.game = &runtime.hudGame;
    auto& g_systemConfig = runtime.systemConfig;
    auto& s_worldDressing = runtime.worldDressing;
    auto& s_worldDressingHandle = runtime.worldDressingHandle;
    auto& g_procgen = runtime.procgen;
    auto& g_uiManager = runtime.uiManager;
    auto& g_loading_visualizer = runtime.loadingVisualizer;
    auto& g_windowState = runtime.windowState;

    // Temporal refusal precedes even logger/output initialization. The same
    // side-effect-free admission is also used by both public startup parsers.
    try {
        (void)ParseTemporalAuditRuntimeOptions(argc, argv);
    } catch (const std::invalid_argument& error) {
        std::fprintf(stderr, "Temporal admission refused: %s\n", error.what());
        return 2;
    }
    Log::Init();
    if (!Luminumbra::Rendering::PerformanceLevers().Error().empty()) {
        LUMINUMBRA_CORE_ERROR("{}", Luminumbra::Rendering::PerformanceLevers().Error());
        return 2;
    }
    Luminumbra::Client::Debug::DeveloperConsole developerConsole;
    Luminumbra::Client::Debug::DeveloperLogAttachment developerLogAttachment(
        developerConsole.Log());
    UiInputRouter uiInputRouter;
    // UI navigation and gameplay share one device sample and ownership revision.
    const auto gamepad = Luminumbra::Client::Input::CreateGamepadBackend();
    if (!gamepad.fallback_reason.empty())
        LUMINUMBRA_CORE_WARN("GameInput unavailable: {}. Falling back to GLFW.",
                             gamepad.fallback_reason);
    Luminumbra::Client::Input::GamepadInput gamepadInput(*gamepad.backend);
    RuntimePathOptions path_options;
    std::filesystem::path root_dir;
    try {
        path_options = ParseRuntimePathOptions(argc, argv);
        root_dir = ResolveRuntimeRoot(argc > 0 ? argv[0] : nullptr, path_options.runtime_root);
#if defined(LUMINUMBRA_PACKAGED_RUNTIME)
        using luminumbra::core::SystemConfig;
        if (path_options.save_root.empty())
            path_options.save_root = SystemConfig::DefaultUserSaveRoot();
        if (path_options.save_root.empty()) {
            LUMINUMBRA_CORE_ERROR("No user data directory. Supply an absolute --save-root.");
            return 2;
        }
        if (!Luminumbra::Filesystem::IsAbsolutePath(SystemConfig::DefaultUserOverlayPath())) {
            LUMINUMBRA_CORE_ERROR("No absolute user configuration directory.");
            return 2;
        }
#endif
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_ERROR("{}", error.what());
        return 2;
    }
    std::string root_path_str = RuntimeRootString(root_dir);
    LUMINUMBRA_CORE_INFO("Runtime root: {}", root_path_str);

    const bool benchmark_v4 =
        GetCommandLineOption(argc, argv, "--render-benchmark-schema", "v2") == "v4";
    if (benchmark_v4) {
        try {
            if (HasCommandLineOption(argc, argv, "--scene-config"))
                throw std::invalid_argument("schema v4 refuses --scene-config; the workload owns "
                                            "scene configuration");
            Luminumbra::Filesystem::capture_content_paths().enable(root_dir);
        } catch (const std::exception& error) {
            LUMINUMBRA_CORE_ERROR("Render benchmark content refused: {}", error.what());
            return 2;
        }
    }
    RuntimeScenarioConfig scenario_config;
    try {
        scenario_config = ParseRuntimeScenarioConfig(argc, argv, root_dir);
    } catch (const std::invalid_argument& error) {
        LUMINUMBRA_CORE_ERROR("{}", error.what());
        return 2;
    }
    scenario_config.packages_path = path_options.packages;
    // --timelapse-fixed-clock: water, sky and clouds show the same moment in every run.
    if (scenario_config.temporal_audit ||
        HasCommandLineFlag(argc, argv, "--timelapse-fixed-clock")) {
        Luminumbra::Client::presentation_clock().set_capture_tick(0, 60);
    }
    std::string override_error;
    if (HasCommandLineOption(argc, argv, "--systems-config")) {
        luminumbra::core::SystemConfig config;
        if (!luminumbra::core::SystemConfig::TryLoadFromFile(
                scenario_config.systems_config_path, config, override_error)) {
            LUMINUMBRA_CORE_ERROR("--systems-config: {}", override_error);
            return 2;
        }
        scenario_config.systems_config_override = std::move(config);
    }
    if (HasCommandLineOption(argc, argv, "--preset-json")) {
        std::string json_text;
        if (!Luminumbra::world::LoadTerrainPresetOverride(
                scenario_config.preset_json_path, root_dir / "data", json_text, override_error)) {
            LUMINUMBRA_CORE_ERROR("--preset-json: {}", override_error);
            return 2;
        }
        scenario_config.preset_json_override = std::move(json_text);
    }
    const ScenarioRunnerFactory scenario_runner_factory = GetScenarioRunnerFactory();
    // Refuse unavailable scenarios before any window/GL work.
    if (scenario_config.active() && !scenario_runner_factory) {
        // Exit code for a `--scenario` request against a binary compiled WITHOUT the
        // QA harness (the shipping luminumbra_client_app). Distinct from the scenario
        // exit codes the harness itself uses (2 = scenario failed, 3 = memory
        // watermark exceeded, 4 = readiness timeout, 5 = window closed before the
        // timed run completed) so a gate script pointed at the wrong binary fails
        // loudly and unambiguously. Scenario runs belong to luminumbra_client_qa_app.
        constexpr int kExitScenarioUnavailable = 6;
        // Both lines go through the logger. Its redirected console sink writes on its
        // own thread, so a direct stderr write here could land inside a queued line.
        LUMINUMBRA_CORE_ERROR("--scenario '{}' requested but this binary was built without the QA "
                              "scenario harness. Use luminumbra_client_qa_app for scenario runs.",
                              scenario_config.scenario);
        LUMINUMBRA_CORE_ERROR("error: --scenario is not available in luminumbra_client_app; "
                              "use luminumbra_client_qa_app (exit {})",
                              kExitScenarioUnavailable);
        return kExitScenarioUnavailable;
    }
    RuntimeStateRecorder runtime_state_recorder(scenario_config, g_camera);
    InstallRuntimeCrashHandler(runtime_state_recorder);
    std::unique_ptr<HangWatchdog> hang_watchdog;
    if (scenario_config.hang_watchdog_seconds > 0 &&
        !PrepareHangReport(scenario_config.crash_dir)) {
        LUMINUMBRA_CORE_ERROR("Hang watchdog NOT armed: crash directory {} could not be prepared "
                              "(must exist and, on Windows, have a short path without spaces)",
                              scenario_config.crash_dir.string());
    } else if (scenario_config.hang_watchdog_seconds > 0) {
        hang_watchdog = std::make_unique<HangWatchdog>(
            [] { return MainLoopHeartbeat().load(std::memory_order_relaxed); },
            std::chrono::seconds(scenario_config.hang_watchdog_seconds),
            [](std::uint64_t last_heartbeat, double stalled_seconds) {
                ReportMainThreadHang(last_heartbeat, stalled_seconds);
            });
        LUMINUMBRA_CORE_INFO(
            "Hang watchdog armed: main-loop stall threshold {} s (best-effort external "
            "minidump and hang-*.txt in {}); choose a threshold longer than the "
            "longest legitimate stage such as a large save",
            scenario_config.hang_watchdog_seconds,
            scenario_config.crash_dir.string());
    }
    g_app.overlay.imgui_enabled = g_app.capture.feature_policy.Apply({}, scenario_config.no_ui).ui;
    g_app.scenario_active = scenario_config.active();
    if (scenario_config.temporal_audit) {
        scenario_config.capture_heartbeat = &MainLoopHeartbeat();
    }
    runtime_state_recorder.capture("startup_requested", nullptr, nullptr, nullptr, 0, {});

    if (scenario_config.forced_crash()) {
        runtime_state_recorder.capture("forced_crash_requested", nullptr, nullptr, nullptr, 0, {});
        TriggerForcedCrash();
    }

    const bool runtime_boot_metrics_enabled =
        HasCommandLineFlag(argc, argv, "--runtime-boot-metrics");
    const int runtime_boot_frames =
        GetCommandLineIntOption(argc, argv, "--runtime-boot-frames", 300);
    const std::filesystem::path default_runtime_boot_output =
        root_dir / "build/debug/test-artifacts/performance";
    const std::filesystem::path runtime_boot_output = GetCommandLineOption(
        argc, argv, "--runtime-boot-output", default_runtime_boot_output.string());

    // --render-benchmark <path>: average per-pass GPU timers over N settled in-world
    // frames -> JSON (render-optimization budget-gate capture). Pair with
    // --auto-create-world --auto-enter-world.
    // --debug-view <albedo|normal|depth|material|position>: render-only G-buffer overlay (default
    // off).
    if (const std::string dv = GetCommandLineOption(argc, argv, "--debug-view", ""); !dv.empty()) {
        if (dv == "albedo")
            g_app.overlay.debug_view_mode = 1;
        else if (dv == "normal")
            g_app.overlay.debug_view_mode = 2;
        else if (dv == "depth")
            g_app.overlay.debug_view_mode = 3;
        else if (dv == "material")
            g_app.overlay.debug_view_mode = 4;
        else if (dv == "position")
            g_app.overlay.debug_view_mode = 5;
        else if (const int identity_mode = Luminumbra::Rendering::DebugViewPass::identity_mode(dv);
                 identity_mode != Luminumbra::Rendering::DebugViewPass::None) {
            auto& diagnostics = Luminumbra::Rendering::DebugViewPass::controls();
            diagnostics.enabled = true;
            diagnostics.view = identity_mode;
            diagnostics.refresh = true;
        }
    }
    g_app.capture.render_benchmark_path =
        GetCommandLineOption(argc, argv, "--render-benchmark", "");
    namespace Measurement = Luminumbra::Client::Measurement;
    const std::string benchmark_schema =
        GetCommandLineOption(argc, argv, "--render-benchmark-schema", "v2");
    const bool benchmark_v3 = benchmark_schema == "v3" || benchmark_v4;
    const std::string capture_size = GetCommandLineOption(argc, argv, "--capture-size", "");
    const std::string perf_profile = GetCommandLineOption(argc, argv, "--perf-profile", "");
    const std::string traversal_path = GetCommandLineOption(argc, argv, "--traversal", "");
    std::optional<Measurement::Traversal> traversal;
    std::string traversal_text;
    int capture_width = 0, capture_height = 0;
    nlohmann::json declared_overrides = nlohmann::json::object();
    nlohmann::json benchmark_content;
    const auto capture_content = [&]() {
        auto content = Measurement::workload_content(root_dir);
        if (!scenario_config.systems_config_path.empty())
            content["inputs/systems_config.json"] =
                Measurement::content_digest(scenario_config.systems_config_path);
        if (!scenario_config.preset_json_path.empty())
            content["inputs/preset.json"] =
                Measurement::content_digest(scenario_config.preset_json_path);
        const auto user_settings_path = luminumbra::core::SystemConfig::DefaultUserOverlayPath();
        if (!user_settings_path.empty() && std::filesystem::exists(user_settings_path))
            content["inputs/user_settings.json"] = Measurement::content_digest(user_settings_path);
        return content;
    };
    try {
        for (int index = 1; index < argc; ++index) {
            const std::string argument = argv[index];
            const auto assignment = argument.find('=');
            const std::string option = argument.substr(0, assignment);
            if (option == "--render-benchmark-schema" || option == "--capture-size" ||
                option == "--perf-profile" || option == "--traversal" ||
                option == "--declare-render-overrides") {
                if (assignment != std::string::npos
                        ? assignment + 1 == argument.size()
                        : index + 1 >= argc || std::string(argv[index + 1]).empty() ||
                              std::string(argv[index + 1]).rfind("--", 0) == 0)
                    throw std::invalid_argument("missing value for " + option);
            }
        }
        if (benchmark_schema != "v2" && !benchmark_v3)
            throw std::invalid_argument("unsupported render benchmark schema");
        if (HasCommandLineOption(argc, argv, "--load-world"))
            Measurement::require_workload_world_load(
                benchmark_v4, GetCommandLineOption(argc, argv, "--load-world", ""), {});
        if (benchmark_v3 && scenario_config.active())
            throw std::invalid_argument(
                "schema v3 cannot share a scenario-owned measurement window");
        if (benchmark_v3) {
            scenario_config.auto_create_world = true;
            scenario_config.auto_enter_world = true;
        }
        if ((!capture_size.empty() || !perf_profile.empty() || !traversal_path.empty() ||
             benchmark_v3) &&
            g_app.capture.render_benchmark_path.empty())
            throw std::invalid_argument("capture options require --render-benchmark");
        if (!perf_profile.empty() && perf_profile != "quality" && perf_profile != "performance")
            throw std::invalid_argument("--perf-profile must be quality or performance");
        if (!capture_size.empty()) {
            char trailing = 0;
            if (std::sscanf(
                    capture_size.c_str(), "%dx%d%c", &capture_width, &capture_height, &trailing) !=
                    2 ||
                capture_width < 1 || capture_height < 1 || capture_width > 16384 ||
                capture_height > 16384)
                throw std::invalid_argument("--capture-size requires WxH in 1..16384");
        }
        const std::string declaration =
            GetCommandLineOption(argc, argv, "--declare-render-overrides", "");
        if (!declaration.empty()) {
            if (!benchmark_v3)
                throw std::invalid_argument("override declarations require schema v3");
            std::ifstream input(declaration, std::ios::binary);
            input >> declared_overrides;
            if (!declared_overrides.is_object())
                throw std::invalid_argument("override declaration must be an object");
            for (const auto& value : declared_overrides)
                if (!value.is_string())
                    throw std::invalid_argument("override declaration values must be strings");
        }
        if (!traversal_path.empty()) {
            if (!benchmark_v3 || scenario_config.active() ||
                HasCommandLineOption(argc, argv, "--cam-pos") ||
                HasCommandLineOption(argc, argv, "--cam-yaw") ||
                HasCommandLineOption(argc, argv, "--cam-pitch") ||
                HasCommandLineOption(argc, argv, "--scene-config") ||
                HasCommandLineOption(argc, argv, "--debug-goto") ||
                HasCommandLineOption(argc, argv, "--profile-fly") ||
                HasCommandLineOption(argc, argv, "--timelapse-frames") ||
                HasCommandLineFlag(argc, argv, "--timelapse"))
                throw std::invalid_argument(
                    "traversal requires v3 and exclusive camera/world ownership");
            const auto script_size = std::filesystem::file_size(traversal_path);
            // Read exactly the checked size (at most 1 MiB); a changing file refuses.
            if (script_size > 1024u * 1024u)
                throw std::invalid_argument("traversal manifest exceeds 1 MiB");
            std::ifstream input(traversal_path, std::ios::binary);
            if (!input)
                throw std::invalid_argument("cannot read traversal manifest");
            traversal_text.resize(static_cast<std::size_t>(script_size));
            input.read(traversal_text.data(), static_cast<std::streamsize>(script_size));
            if (input.gcount() != static_cast<std::streamsize>(script_size) || input.bad() ||
                input.peek() != std::char_traits<char>::eof())
                throw std::invalid_argument("traversal manifest changed while reading");
            std::istringstream manifest(traversal_text);
            traversal = Measurement::Traversal::read(manifest);
            if ((traversal->kind != "traversal") != benchmark_v4)
                throw std::invalid_argument(
                    "scripted workloads require schema v4; v1 traversal requires v3");
            if (!scenario_config.world_preset.empty() &&
                scenario_config.world_preset != traversal->preset)
                throw std::invalid_argument("traversal preset disagrees with --world-preset");
            scenario_config.world_preset = traversal->preset;
            scenario_config.auto_create_world = true;
            scenario_config.auto_enter_world = true;
        }
        if (benchmark_v4 && !traversal)
            throw std::invalid_argument("schema v4 requires a workload traversal");
        if (benchmark_v4) {
            benchmark_content = capture_content();
            Luminumbra::Client::presentation_clock().set_capture_tick(
                0, static_cast<std::uint32_t>(traversal->tickRate));
        }
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_ERROR("Render benchmark: {}", error.what());
        return 2;
    }
    // --debug-goto cave|doline|spawn: after the world loads, deterministically locate the
    // feature + set the fixed camera to frame it (pair with --auto-create-world/--timelapse).
    g_app.capture.debug_goto = GetCommandLineOption(argc, argv, "--debug-goto", "");
    g_app.capture.play_paths = HasCommandLineFlag(
        argc,
        argv,
        "--play-paths"); // runtime telemetry: normal-play paths under a scripted scenario camera
    g_app.capture.heat_shimmer = HasCommandLineFlag(argc, argv, "--effect-heat-shimmer");
    g_app.capture.place_motes = HasCommandLineFlag(argc, argv, "--effect-place-motes");
    // stage the stained-glass capture subject near spawn.
    g_app.overlay.debug_glass_panes = HasCommandLineFlag(argc, argv, "--debug-glass-pane");
    // Opt-in GPU auto-exposure metering for capture diagnostics; the analytic
    // exposure curve remains the shipped gameplay default.
    g_app.overlay.auto_exposure_metered = HasCommandLineFlag(argc, argv, "--auto-exposure-metered");
    //  rendering (,  ): opt-in froxel volumetrics tier.
    const auto volumetric_option = GetCommandLineOption(argc, argv, "--volumetric-quality", "");
    std::optional<int> volumetric_override;
    g_app.capture.profile_fly_seconds = static_cast<double>(GetCommandLineIntOption(
        argc, argv, "--profile-fly", 0)); // runtime telemetry: constant-speed eye-level moving
                                          // profiler (normal-play, self-exits)
    try {
        if (!volumetric_option.empty()) {
            int quality = 0;
            if (!Luminumbra::Core::ParseNumber(volumetric_option, quality))
                throw std::invalid_argument("Invalid integer value for --volumetric-quality: " +
                                            volumetric_option);
            volumetric_override = quality;
        }
        g_app.capture.render_benchmark_frames = Measurement::benchmark_frame_count(argc, argv);
    } catch (const std::invalid_argument& error) {
        LUMINUMBRA_CORE_ERROR("{}", error.what());
        return 2;
    }
    g_app.capture.render_benchmark_warmup =
        GetCommandLineIntOption(argc, argv, "--render-benchmark-warmup", 60);
    if (traversal) {
        if (HasCommandLineOption(argc, argv, "--render-benchmark-frames")) {
            LUMINUMBRA_CORE_ERROR(
                "Traversal owns the measured duration; omit --render-benchmark-frames");
            return 2;
        }
        g_app.capture.render_benchmark_frames =
            benchmark_v4 ? traversal->expectedTicks : static_cast<int>(Measurement::kMaxFrames);
    }
    if (!g_app.capture.render_benchmark_path.empty() &&
        (g_app.capture.render_benchmark_frames < 1 ||
         g_app.capture.render_benchmark_frames > static_cast<int>(Measurement::kMaxFrames))) {
        LUMINUMBRA_CORE_ERROR("Render benchmark requires 1..18000 measured frames");
        return 2;
    }
    if (benchmark_v3 &&
        (g_app.capture.render_benchmark_frames < 1 ||
         g_app.capture.render_benchmark_frames > static_cast<int>(Measurement::kMaxFrames) ||
         g_app.capture.render_benchmark_warmup < 1 ||
         g_app.capture.render_benchmark_warmup > static_cast<int>(Measurement::kMaxFrames))) {
        LUMINUMBRA_CORE_ERROR(
            "Schema v3 requires 1..18000 measured frames and 1..18000 warmup frames");
        return 2;
    }
    if (!g_app.capture.render_benchmark_path.empty()) {
        try {
            const auto reloads = traversal ? std::count_if(traversal->actions.begin(),
                                                           traversal->actions.end(),
                                                           [](const auto& action) {
                                                               return action.name == "reload" ||
                                                                      action.name == "enter_world";
                                                           })
                                           : 0;
            Measurement::benchmark_observation_frames(
                static_cast<std::size_t>(std::max(0, g_app.capture.render_benchmark_warmup)),
                static_cast<std::size_t>(g_app.capture.render_benchmark_frames),
                runtime_boot_metrics_enabled
                    ? static_cast<std::size_t>(std::max(1, runtime_boot_frames))
                    : 0,
                static_cast<std::size_t>(reloads));
        } catch (const std::invalid_argument& error) {
            LUMINUMBRA_CORE_ERROR("Render benchmark admission refused: {}", error.what());
            return 2;
        }
    }
    RuntimeBootMetricsRecorder runtime_boot_recorder(
        runtime_boot_metrics_enabled, runtime_boot_frames, runtime_boot_output);
    const std::string terrain_coverage_dir =
        GetCommandLineOption(argc, argv, "--render-benchmark-aovs", "");
    const bool terrain_coverage_bypass_camera_region_guard =
        HasCommandLineFlag(argc, argv, "--render-benchmark-aovs-bypass-camera-region-guard");
    nlohmann::json terrain_coverage_frames = nlohmann::json::array();
    bool terrain_coverage_capture_ok = false;
    if ((terrain_coverage_bypass_camera_region_guard && terrain_coverage_dir.empty()) ||
        (!terrain_coverage_dir.empty() &&
         (g_app.capture.render_benchmark_path.empty() ||
          g_app.capture.render_benchmark_warmup < 0 || g_app.capture.render_benchmark_frames <= 0 ||
          static_cast<long long>(g_app.capture.render_benchmark_warmup) +
                  g_app.capture.render_benchmark_frames >=
              8192))) {
        LUMINUMBRA_CORE_ERROR(
            "Terrain AOV capture requires --render-benchmark, a fresh AOV directory, "
            "and 1..8191 warmup plus measured frames; bypass requires AOV capture");
        return 2;
    }
    g_app.capture.render_benchmark_screenshot =
        GetCommandLineOption(argc, argv, "--render-benchmark-screenshot", "");
    {
        try {
            if (const auto cp = ParseCommandLineFloat3Option(argc, argv, "--cam-pos")) {
                g_app.capture.fixed_cam_pos = glm::vec3((*cp)[0], (*cp)[1], (*cp)[2]);
                g_app.capture.fixed_cam = true;
            }
        } catch (const std::invalid_argument& error) {
            LUMINUMBRA_CORE_ERROR("Invalid --cam-pos value; refusing capture: {}", error.what());
            return 2;
        }
        try {
            if (const auto cy = ParseCommandLineFloatOption(argc, argv, "--cam-yaw")) {
                g_app.capture.fixed_cam_yaw = *cy;
            }
        } catch (const std::invalid_argument& error) {
            LUMINUMBRA_CORE_ERROR("Invalid --cam-yaw value; refusing capture: {}", error.what());
            return 2;
        }
        try {
            if (const auto cpi = ParseCommandLineFloatOption(argc, argv, "--cam-pitch")) {
                g_app.capture.fixed_cam_pitch = *cpi;
            }
        } catch (const std::invalid_argument& error) {
            LUMINUMBRA_CORE_ERROR("Invalid --cam-pitch value; refusing capture: {}", error.what());
            return 2;
        }
    }
    std::string scene_world_seed = traversal ? std::to_string(traversal->seed) : "424242";
    std::string scene_preset_hash;
    // --scene-config <json>: compose a full scene to match a reference, then capture.
    if (const std::string sc = GetCommandLineOption(argc, argv, "--scene-config", "");
        !sc.empty()) {
        try {
            std::ifstream f(sc);
            nlohmann::json j;
            f >> j;
            // Sweep captures replay the measured world. Leave scenario and benchmark
            // identities under their existing owners.
            if (j.contains("world_seed")) {
                const auto& seed = j.at("world_seed");
                if (!seed.is_number_unsigned() || seed.get<std::uint64_t>() > 2147483615 ||
                    !j.contains("preset_content_hash") ||
                    !j.at("preset_content_hash").is_string() || j.at("preset_content_hash") == "" ||
                    !scenario_config.auto_create_world || scenario_config.active() ||
                    !g_app.capture.render_benchmark_path.empty() ||
                    HasCommandLineOption(argc, argv, "--load-world")) {
                    LUMINUMBRA_CORE_ERROR("Invalid world identity or conflicting scene mode");
                    return 2;
                }
                scene_world_seed = std::to_string(seed.get<int>());
                scene_preset_hash = j.at("preset_content_hash").get<std::string>();
            }
            g_app.capture.scene_active = true;
            if (j.contains("camera")) {
                const auto& c = j["camera"];
                if (c.contains("pos") && c["pos"].size() == 3) {
                    g_app.capture.fixed_cam_pos = glm::vec3(c["pos"][0].get<float>(),
                                                            c["pos"][1].get<float>(),
                                                            c["pos"][2].get<float>());
                    g_app.capture.fixed_cam = true;
                }
                if (c.contains("yaw"))
                    g_app.capture.fixed_cam_yaw = c["yaw"].get<float>();
                if (c.contains("pitch"))
                    g_app.capture.fixed_cam_pitch = c["pitch"].get<float>();
                if (c.contains("fov"))
                    g_app.capture.scene_fov = c["fov"].get<float>();
            }
            if (j.contains("time_of_day"))
                g_app.capture.timelapse_tod = j["time_of_day"].get<float>();
            if (j.contains("moon"))
                g_app.capture.scene_moon = j["moon"].get<float>(); // rendering: night-mode capture
            if (j.contains("heat_shimmer"))
                g_app.capture.heat_shimmer = j["heat_shimmer"].get<bool>();
            if (j.contains("place_motes"))
                g_app.capture.place_motes = j["place_motes"].get<bool>();
            if (j.contains("weather")) {
                const auto& w = j["weather"];
                const std::string t = w.value("type", "none");
                g_app.capture.scene_weather = (t == "rain")    ? 1
                                              : (t == "snow")  ? 2
                                              : (t == "fog")   ? 3
                                              : (t == "storm") ? 4
                                                               : 0;
                g_app.capture.scene_weather_intensity = w.value("intensity", 0.0f);
            }
            if (j.contains("clouds")) {
                const auto& cl = j["clouds"];
                g_app.capture.scene_clouds = true;
                g_app.capture.scene_cloud_coverage = cl.value("coverage", 0.45f);
                g_app.capture.scene_cloud_biome = cl.value("biome_variation", 0.0f);
                g_app.capture.scene_cloud_plane = cl.value("plane_height", 900.0f);
                g_app.capture.scene_cloud_shadow = cl.value("shadow", false);
                g_app.capture.scene_cloud_shadow_strength = cl.value("shadow_strength", 0.0f);
            }
            // Drive the single-frame capture through the timelapse path.
            const std::string shot = j.value("screenshot", std::string("build/captures/scene.ppm"));
            std::filesystem::path shotPath(shot);
            shotPath.replace_extension(".ppm"); // WritePixelBufferPpm writes PPM
            g_app.capture.scene_shot = shotPath;
            g_app.capture.scene_dir =
                shotPath.has_parent_path() ? shotPath.parent_path() : std::filesystem::path(".");
            // Scene capture is self-contained (handled at the render site, own
            // g_app.capture.scene_dir so the later --timelapse-dir default can't clobber it). tod
            // applied per-frame.
            std::error_code _sc_ec;
            std::filesystem::create_directories(g_app.capture.scene_dir, _sc_ec);
            LUMINUMBRA_CORE_INFO(
                "Scene-config loaded: {} (tod {:.3f}, weather {}, clouds {}) -> {}",
                sc,
                g_app.capture.timelapse_tod,
                g_app.capture.scene_weather,
                g_app.capture.scene_clouds,
                g_app.capture.timelapse_dir.string());
        } catch (const std::exception& e) {
            LUMINUMBRA_CORE_ERROR("Scene-config parse failed: {}", e.what());
            if (!scene_preset_hash.empty())
                return 2;
        }
    }

    // framescan: --frame-scan <out.json>. Pin the same forest-dense pose the render
    // benchmark uses so the scan is reproducible + stresses real coverage, then write
    // the what's-in-frame report and exit. Render-only (no draws, no world_hash).
    if (const std::string fs = GetCommandLineOption(argc, argv, "--frame-scan", ""); !fs.empty()) {
        g_app.capture.frame_scan_active = true;
        g_app.capture.frame_scan_path = fs;
        // Self-sufficient: --frame-scan IMPLIES the auto-world boot it needs (it must reach IN_GAME
        // for the settle/capture to run). Without this, omitting
        // --auto-create-world/--auto-enter-world left the client looping in the menu forever. A
        // watchdog in the render loop is the backstop.
        scenario_config.auto_create_world = true;
        scenario_config.auto_enter_world = true;
        LUMINUMBRA_CORE_INFO(
            "Frame-scan armed -> {} (auto-world implied, fixed pose, settle {} frames)",
            g_app.capture.frame_scan_path,
            kFrameScanSettleFrames);
    }
    // --render-parity-frame <dir>. Same boot/settle, then the in-process
    // WHOLE-FRAME A/B — dispatch the settled prepared frame twice into twin targets,
    // FLIP in-process, demand exactly 0.0 (the  migration gate).
    if (const std::string rp = GetCommandLineOption(argc, argv, "--render-parity-frame", "");
        !rp.empty()) {
        g_app.capture.render_parity_active = true;
        g_app.capture.render_parity_dir = std::filesystem::path(rp);
        g_app.capture.render_parity_pass = "frame";
        g_app.capture.frame_scan_active = true;
        g_app.capture.frame_scan_path =
            (g_app.capture.render_parity_dir / "parity_scan.json").string();
        scenario_config.auto_create_world = true;
        scenario_config.auto_enter_world = true;
        LUMINUMBRA_CORE_INFO(
            "Render-parity (whole-frame) armed -> {} (auto-world implied, settle {} frames)",
            g_app.capture.render_parity_dir.string(),
            kFrameScanSettleFrames);
    }
    // native scale-1 reference vs exact scale-1 seam and the
    // scale-0.67 upscaled output, all in one process/context to avoid capture noise.
    if (const std::string rp = GetCommandLineOption(argc, argv, "--upscale-seam-parity", "");
        !rp.empty()) {
        g_app.capture.render_parity_active = true;
        g_app.capture.render_parity_dir = std::filesystem::path(rp);
        g_app.capture.render_parity_pass = "upscale_seam";
        g_app.capture.frame_scan_active = true;
        g_app.capture.frame_scan_path =
            (g_app.capture.render_parity_dir / "parity_scan.json").string();
        scenario_config.auto_create_world = true;
        scenario_config.auto_enter_world = true;
        LUMINUMBRA_CORE_INFO(
            "Upscale-seam parity armed -> {} (auto-world implied, settle {} frames)",
            g_app.capture.render_parity_dir.string(),
            kFrameScanSettleFrames);
    }
    // DIAGNOSTIC-only settle override (see g_app.capture.frame_scan_settle_target): let a
    // fully-loaded capture wait past the gate's 90-frame default. Gates never set this env.
    if (const auto settle_env = Luminumbra::Core::ReadEnvironment("LUMIN_FRAME_SCAN_SETTLE")) {
        int v = 0;
        Luminumbra::Core::ParseNumber(*settle_env, v);
        if (v > 0)
            g_app.capture.frame_scan_settle_target = v;
    }
    // -T02: --render-parity-ssao <dir>. Same boot/settle, captures the
    // SSAO ctx-mapping + seam-determinism parity gate.
    if (const std::string rp = GetCommandLineOption(argc, argv, "--render-parity-ssao", "");
        !rp.empty()) {
        g_app.capture.render_parity_active = true;
        g_app.capture.render_parity_dir = std::filesystem::path(rp);
        g_app.capture.render_parity_pass = "ssao";
        g_app.capture.frame_scan_active = true;
        g_app.capture.frame_scan_path =
            (g_app.capture.render_parity_dir / "parity_scan.json").string();
        scenario_config.auto_create_world = true;
        scenario_config.auto_enter_world = true;
        LUMINUMBRA_CORE_INFO(
            "Render-parity (SSAO) armed -> {} (auto-world implied, settle {} frames)",
            g_app.capture.render_parity_dir.string(),
            kFrameScanSettleFrames);
    }
    // --bake-tree-impostor <out.ppm>: bake the far-field tree impostor atlas (no world needed).
    if (const std::string bp = GetCommandLineOption(argc, argv, "--bake-tree-impostor", "");
        !bp.empty()) {
        g_app.capture.bake_impostor_path = bp;
        LUMINUMBRA_CORE_INFO("Impostor-bake armed -> {} (GL atlas bake on first frame, then exit)",
                             bp);
    }
    // --survey <dir>: autonomous POI tour + per-scene screenshot/frame-scan. Pair with
    // --auto-create-world --auto-enter-world --no-audio.
    if (const std::string sv = GetCommandLineOption(argc, argv, "--survey", ""); !sv.empty()) {
        g_app.capture.survey_active = true;
        g_app.capture.survey_dir = sv;
        LUMINUMBRA_CORE_INFO(
            "Scene survey armed -> {} (auto-world; tours waterfall/cliff/grass/lake)",
            g_app.capture.survey_dir);
    }

    // --ui-screenshot <screen> [--ui-screenshot-out <path>] [--ui-fixtures]: capture a single
    // UI screen for the fidelity gate. The render site (menu branch) loads the document, settles,
    // reads the back buffer and exits. Screen names map to the data/ui/*.rml documents.
    if (const std::string uss = GetCommandLineOption(argc, argv, "--ui-screenshot", "");
        !uss.empty()) {
        // Comma-separated list -> capture every screen in ONE window session (batch), minimising
        // display disruption. Each writes <dir>/ui-<screen>.ppm.
        for (std::size_t start = 0; start <= uss.size();) {
            const std::size_t comma = uss.find(',', start);
            const std::string name =
                uss.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!name.empty())
                g_app.capture.ui_screens.push_back(name);
            if (comma == std::string::npos)
                break;
            start = comma + 1;
        }
        g_app.capture.ui_fixtures = HasCommandLineFlag(argc, argv, "--ui-fixtures");
        g_app.capture.ui_screenshot_dir =
            GetCommandLineOption(argc, argv, "--ui-screenshot-dir", "build/captures/ui");
        std::error_code _ui_ec;
        std::filesystem::create_directories(g_app.capture.ui_screenshot_dir, _ui_ec);
        if (!g_app.capture.ui_screens.empty())
            g_app.capture.ui_screenshot_screen = g_app.capture.ui_screens.front();
        // --preview-live [--preview-weather rain]: for the world_creation screen, wait for the
        // live diorama (async candidate-world build + far field + precipitation) before capturing,
        // so the create-world UI redesign, the centre-anchored far field, and the preview rain are
        // VISUALLY CAPTURABLE headlessly (the default fixed-settle path captures a black backdrop
        // because the world is still building). Bounded by a wall-clock timeout (never hangs).
        g_app.capture.ui_preview_live = HasCommandLineFlag(argc, argv, "--preview-live");
        g_app.capture.ui_preview_weather =
            GetCommandLineOption(argc, argv, "--preview-weather", "");
        LUMINUMBRA_CORE_INFO("UI screenshot mode: {} screen(s), fixtures={}, preview_live={}, "
                             "preview_weather='{}' -> {}/ui-*.ppm",
                             g_app.capture.ui_screens.size(),
                             g_app.capture.ui_fixtures,
                             g_app.capture.ui_preview_live,
                             g_app.capture.ui_preview_weather,
                             g_app.capture.ui_screenshot_dir.string());
    }

    // --ui-thumbs N [--ui-thumbs-dir d]: capture N clean landscape thumbnails from the menu
    // backdrop world (varied yaw + time-of-day), one window session. For world tiles.
    if (const int n = GetCommandLineIntOption(argc, argv, "--ui-thumbs", 0); n > 0) {
        g_app.capture.ui_thumbs = n;
        g_app.capture.ui_thumbs_dir =
            GetCommandLineOption(argc, argv, "--ui-thumbs-dir", "captures/ui_thumbs");
        std::error_code _t_ec;
        std::filesystem::create_directories(g_app.capture.ui_thumbs_dir, _t_ec);
        LUMINUMBRA_CORE_INFO("UI thumbnail mode: {} thumbs -> {}/thumb_*.ppm",
                             g_app.capture.ui_thumbs,
                             g_app.capture.ui_thumbs_dir.string());
    }

    // --timelapse capture mode. Single-player; pair with
    // --auto-create-world --auto-enter-world (and --no-ui for a clean frame).
    g_app.capture.timelapse_frames = GetCommandLineIntOption(argc, argv, "--timelapse-frames", 0);
    g_app.capture.timelapse_ticks = GetCommandLineIntOption(argc, argv, "--timelapse-ticks", 60);
    g_app.capture.timelapse_grow = HasCommandLineFlag(argc, argv, "--timelapse-grow");
    g_app.capture.timelapse_simgrow = HasCommandLineFlag(argc, argv, "--timelapse-simgrow");
    g_app.capture.timelapse_season = HasCommandLineFlag(argc, argv, "--timelapse-season");
    g_app.capture.timelapse_creatures = HasCommandLineFlag(argc, argv, "--timelapse-creatures");
    // One species id for --timelapse-creatures in a world with regional animals.
    g_app.hud.game->wildlifeCapture.species =
        GetCommandLineOption(argc, argv, "--timelapse-species", "");
    g_app.capture.timelapse_living = HasCommandLineFlag(argc, argv, "--timelapse-living");
    g_app.capture.timelapse_calm = HasCommandLineFlag(argc, argv, "--timelapse-calm");
    if (g_app.capture.timelapse_calm)
        g_app.capture.timelapse_creatures = true; // calm mode is a creature scenario
    g_app.capture.timelapse_fire = HasCommandLineFlag(argc, argv, "--timelapse-fire");
    g_app.capture.timelapse_dig = HasCommandLineFlag(argc, argv, "--timelapse-dig");
    g_app.capture.timelapse_vista = HasCommandLineFlag(argc, argv, "--timelapse-vista");
    g_app.capture.timelapse_fixed_clock = HasCommandLineFlag(argc, argv, "--timelapse-fixed-clock");
    g_app.capture.timelapse_moon = HasCommandLineFlag(argc, argv, "--timelapse-moon");
    if (g_app.capture.timelapse_moon)
        g_app.capture.timelapse_tod = 0.5f; // midnight unless --timelapse-tod overrides it
    const int default_settle = g_app.capture.timelapse_settle_frames;
    g_app.capture.timelapse_settle_frames = Luminumbra::TimelapseVista::ClampSettleFrames(
        GetCommandLineIntOption(argc, argv, "--timelapse-settle", default_settle), default_settle);
    if (const auto pan = Luminumbra::TimelapseVista::ParsePanDegrees(
            GetCommandLineOption(argc, argv, "--timelapse-pan", ""))) {
        g_app.capture.timelapse_pan = *pan;
    }
    g_app.capture.timelapse_drain = HasCommandLineFlag(argc, argv, "--timelapse-drain");
    g_app.capture.timelapse_rain = HasCommandLineFlag(argc, argv, "--timelapse-rain");
    g_app.capture.timelapse_rain_mm =
        GetCommandLineIntOption(argc, argv, "--timelapse-rain-mm", 18);
    g_app.capture.timelapse_snow = Luminumbra::TimelapseVista::SettledSnow(
        HasCommandLineFlag(argc, argv, "--timelapse-snow"),
        GetCommandLineIntOption(argc, argv, "--timelapse-snow-percent", 100));
    const std::string timelapse_weather = GetCommandLineOption(
        argc, argv, "--timelapse-weather", g_app.capture.timelapse_moon ? "clear" : "");
    const bool pin_clear_weather = timelapse_weather == "clear";
    auto& capture_verdict = runtime.capture_verdict;
    if (verdict_requested) {
        // The placeholder was written at the top of main(); the in-process verdict uses the
        // same mode (--survey) and overwrites it only once the run is evaluated.
        capture_verdict = std::make_unique<Luminumbra::Rendering::CaptureVerdict>(verdict_mode);
        g_app.capture.verdict = capture_verdict.get();
    }
    const auto refuse_verdict_run = [&](std::string_view reason) {
        LUMINUMBRA_CORE_ERROR("Capture refused: {}", reason);
        if (!capture_verdict) {
            return 2;
        }
        capture_verdict->mark_unmeasured(reason);
        const auto result = capture_verdict->evaluate();
        LUMINUMBRA_CORE_INFO("Capture verdict: {}", result.json);
        return Luminumbra::Rendering::CaptureVerdict::WriteJson(verdict_out, result.json)
                   ? result.exit_code()
                   : 2;
    };
    {
        try {
            if (const auto ds = ParseCommandLineFloatOption(argc, argv, "--timelapse-daystep")) {
                g_app.capture.timelapse_daystep = *ds;
            }
        } catch (const std::invalid_argument& error) {
            LUMINUMBRA_CORE_ERROR("Invalid --timelapse-daystep value; refusing capture: {}",
                                  error.what());
            if (capture_verdict) {
                return refuse_verdict_run("invalid --timelapse-daystep value");
            }
            return 2;
        }
        try {
            if (const auto t0 = ParseCommandLineFloatOption(argc, argv, "--timelapse-tod")) {
                g_app.capture.timelapse_tod = *t0;
                g_app.capture.timelapse_tod_explicit = true;
            }
        } catch (const std::invalid_argument& error) {
            LUMINUMBRA_CORE_ERROR("Invalid --timelapse-tod value; refusing capture: {}",
                                  error.what());
            if (capture_verdict) {
                return refuse_verdict_run("invalid --timelapse-tod value");
            }
            return 2;
        }
        const std::string td = GetCommandLineOption(argc, argv, "--timelapse-dir", "");
        g_app.capture.timelapse_dir = !td.empty()
                                          ? std::filesystem::path(td)
                                          : (!scenario_config.artifact_dir.empty()
                                                 ? scenario_config.artifact_dir / "timelapse"
                                                 : std::filesystem::path("timelapse"));
    }
    const bool capture_region_panel = HasCommandLineFlag(argc, argv, "--timelapse-region-panel");
    if (capture_region_panel &&
        (g_app.capture.timelapse_frames <= 0 || !g_app.overlay.imgui_enabled || capture_verdict ||
         g_app.capture.scene_active || scenario_config.active())) {
        return refuse_verdict_run(
            "Region panel capture requires a standalone timelapse with UI enabled");
    }
    if (capture_verdict && ((g_app.capture.timelapse_frames <= 0 && !g_app.capture.survey_active) ||
                            (g_app.capture.timelapse_frames > 0 && g_app.capture.survey_active))) {
        return refuse_verdict_run("--verdict-out requires exactly one of timelapse or survey");
    }
    if (g_app.capture.timelapse_moon &&
        (g_app.capture.timelapse_frames <= 0 || g_app.capture.timelapse_vista)) {
        return refuse_verdict_run(
            "--timelapse-moon requires a timelapse without --timelapse-vista");
    }
    if (HasCommandLineOption(argc, argv, "--timelapse-weather") &&
        (!pin_clear_weather || g_app.capture.timelapse_frames <= 0)) {
        return refuse_verdict_run("--timelapse-weather accepts only clear in a timelapse run");
    }
    // --timelapse-falling: --timelapse-rain floods the land and --timelapse-snow only covers it.
    g_app.capture.timelapse_falling = GetCommandLineOption(argc, argv, "--timelapse-falling", "");
    if (HasCommandLineOption(argc, argv, "--timelapse-falling") &&
        ((g_app.capture.timelapse_falling != "rain" && g_app.capture.timelapse_falling != "snow") ||
         !g_app.capture.timelapse_fixed_clock || g_app.capture.timelapse_frames <= 0)) {
        return refuse_verdict_run("--timelapse-falling accepts rain or snow in a timelapse run "
                                  "with --timelapse-fixed-clock");
    }
    std::string hearth_error;
    const auto capture_hearth = Luminumbra::Client::App::ParseHearthCapture(
        argc, argv, g_app.capture.timelapse_frames, hearth_error);
    if (!capture_hearth)
        return refuse_verdict_run(hearth_error);
    std::string body_shot_error;
    const auto capture_body = Luminumbra::Client::App::ParseBodyShot(
        argc, argv, g_app.capture.timelapse_frames, body_shot_error);
    if (!capture_body)
        return refuse_verdict_run(body_shot_error);
    g_app.hud.game->playerRace.LoadLogged(root_dir);
    // A capture is drawn the same on every machine, whatever this player chose.
    if (g_app.capture.timelapse_frames == 0)
        g_app.hud.game->playerRace.LoadChoiceLogged();
    g_app.hud.game->playerRace.LoadModelsLogged(root_dir, g_app.hud.game->characters);
    g_app.hud.game->characterPreview.Bind(&g_app.hud.game->characters,
                                          &g_app.hud.game->playerRace.Table());
    if (capture_body->enabled) {
        // The capture plays the race it names, whatever this player chose.
        if (!g_app.hud.game->playerRace.Table().Has(capture_body->race))
            return refuse_verdict_run("--timelapse-body: no race is called " + capture_body->race);
        g_app.hud.game->playerRace.Choose(capture_body->race);
        g_app.hud.game->bodyShot.Configure(*capture_body);
        g_app.capture.timelapse_settle_frames = std::max(g_app.capture.timelapse_settle_frames, 30);
    }
    {
        auto hearth = *capture_hearth;
        hearth.eye_height = g_app.hud.game->playerRace.HearthEyeHeight(hearth.eye_height);
        g_app.hud.game->hearthCapture.Configure(hearth);
    }
    if (capture_hearth->enabled)
        g_app.capture.timelapse_settle_frames =
            std::max(g_app.capture.timelapse_settle_frames,
                     Luminumbra::Client::App::kHearthCaptureSettleFrames);
    // An authored look and a lighting preset, for captures and look development.
    Luminumbra::Rendering::LightingSettings lighting_settings;
    if (HasCommandLineOption(argc, argv, "--lighting-preset")) {
        const auto preset = Luminumbra::Rendering::ParseLightingPreset(
            GetCommandLineOption(argc, argv, "--lighting-preset", ""));
        if (!preset)
            return refuse_verdict_run("--lighting-preset accepts low, high or ultra-rt");
        lighting_settings.preset = *preset;
    }
    const bool lighting_from_command_line = HasCommandLineOption(argc, argv, "--lighting-preset");
    const bool look_from_command_line = HasCommandLineOption(argc, argv, "--look-model");
    Luminumbra::Rendering::LookFollower look_follower;
    look_follower.pin(GetCommandLineOption(argc, argv, "--look-biome", ""),
                      GetCommandLineOption(argc, argv, "--look-scene", ""));
    if (look_from_command_line) {
        std::ifstream look_file(GetCommandLineOption(argc, argv, "--look-model", ""),
                                std::ios::binary);
        const std::string look_bytes{std::istreambuf_iterator<char>(look_file), {}};
        std::string look_error;
        auto look = Luminumbra::Rendering::LookModel::Parse(look_bytes, look_error);
        if (!look)
            return refuse_verdict_run("--look-model: " + look_error);
        look_follower.set_model(*std::move(look));
    }
    // The verdict records at most kMaxFrames; plain time-lapses keep their old limit.
    if (capture_verdict &&
        g_app.capture.timelapse_frames >
            static_cast<int>(Luminumbra::Rendering::CaptureVerdict::kMaxFrames)) {
        return refuse_verdict_run("frame limit exceeded (10000)");
    }
    // Record the pin label only once the run is accepted.
    if (capture_verdict && pin_clear_weather) {
        capture_verdict->set_weather_pin(true);
    }
    if (g_app.capture.timelapse_frames > 0) {
        std::error_code _tl_ec;
        std::filesystem::create_directories(g_app.capture.timelapse_dir, _tl_ec);
        // NOTE: keep g_app.capture.timeScale = 1 so the player physics + collision settle each
        // frame (a frozen physics step makes the avatar fall through the streaming-in ground). The
        // capture loop adds EXTRA sim ticks for the fast-forward; the player stays grounded.
        LUMINUMBRA_CORE_INFO("Timelapse: {} frames, {} ticks/frame, daystep {:.4f} -> {}",
                             g_app.capture.timelapse_frames,
                             g_app.capture.timelapse_ticks,
                             g_app.capture.timelapse_daystep,
                             g_app.capture.timelapse_dir.string());
    }
    RuntimeScenarioFrameRecorder lod_ground_frame_recorder(scenario_config.lod_ground_smoke(),
                                                           scenario_config.coverage_radius,
                                                           scenario_config.artifact_dir,
                                                           g_camera);

    Rhi::WindowHost window_host;
    GLFWwindow* window = nullptr;
    std::unique_ptr<Luminumbra::Client::IAudioManager> audioManager;
    std::unique_ptr<Luminumbra::Rendering::RenderPipeline> render_pipeline_owner;
    std::unique_ptr<Luminumbra::Client::WorldGenViewer> worldGenViewer;
    std::unique_ptr<Luminumbra::Client::WorldgenPreview> worldgenPreview;
    // Preview orbit/drag bookkeeping consumed by app/MenuScreens.cpp.
    MenuSceneState menuPreviewState;

    // --- Window-mode resolution ---
    // GATE PROTECTION: any scenario/capture run PINS the window to the calibrated size so
    // every pixel-ROI gate sees the same framebuffer regardless of CLI flags.
    // Outside scenarios, --window-mode / --resolution select the arrangement.
    using Luminumbra::Client::ScenarioHarness::kCapturePinnedHeight;
    using Luminumbra::Client::ScenarioHarness::kCapturePinnedWidth;
    // RenderBudget is a native-resolution capture contract too. Pin it even
    // though it does not use a RuntimeScenarioHarness scenario, otherwise a
    // decorated 3840x1600 window yields a 3840x1581 framebuffer on this host.
    const bool capture_pinned = Luminumbra::Client::ScenarioHarness::IsCapturePinned(
        scenario_config.requires_pinned_capture(),
        !g_app.capture.render_benchmark_path.empty(),
        capture_verdict && g_app.capture.timelapse_frames > 0,
        capture_verdict && g_app.capture.survey_active);
    g_windowState.capture_pinned = capture_pinned;
    g_windowState.mode = scenario_config.window_mode;

    int create_width = kCapturePinnedWidth;
    int create_height = kCapturePinnedHeight;
    if (!capture_pinned && scenario_config.window_mode == WindowMode::Windowed) {
        create_width = scenario_config.windowed_width;
        create_height = scenario_config.windowed_height;
    }
    if (!capture_size.empty()) {
        if (scenario_config.active() || capture_verdict) {
            LUMINUMBRA_CORE_ERROR(
                "--capture-size cannot change a scenario or verdict's pinned framebuffer");
            const auto code =
                capture_verdict ? refuse_verdict_run(
                                      "--capture-size cannot change a verdict's pinned framebuffer")
                                : 2;
            return code;
        }
        create_width = capture_width;
        create_height = capture_height;
    }
    g_windowState.windowedWidth = create_width;
    g_windowState.windowedHeight = create_height;

    // Headless (and runtime-boot metrics) keep a hidden window. Capture-pinned
    // runs also create the window undecorated at the pinned size; the mode
    // application below is suppressed for them.
    const bool hidden_window = runtime_boot_recorder.enabled() || scenario_config.hidden_window ||
                               scenario_config.window_mode == WindowMode::Headless;
    // Load player settings (defaults + per-user overlay) before window setup so VSync etc.
    // can be applied immediately. Never hashed; missing overlay -> struct defaults.
    g_systemConfig = luminumbra::core::SystemConfig::LoadFromRuntimeRoot(
        root_dir, luminumbra::core::SystemConfig::DefaultUserOverlayPath());
    runtime_state_recorder.bind_audio_acceptance(audioManager,
                                                 g_systemConfig,
                                                 g_uiManager,
                                                 HasCommandLineFlag(argc, argv, "--enable-audio"));
    if (scenario_config.systems_config_override) {
        // Retain player settings and their load report, including Recovery save protection.
        g_systemConfig.ReplaceSystemsFrom(*scenario_config.systems_config_override);
    }
    // The game's layer goes over the runtime defaults. An explicit configuration is complete.
    auto game_package = Luminumbra::world::GameSession::ComposedPackage(root_dir);
    if (scenario_config.systems_config_override)
        game_package.config.clear();
    if (std::string package_error;
        !game_package.config.empty() &&
        !g_systemConfig.ApplyGamePackage(game_package.config, package_error)) {
        return refuse_verdict_run(package_error);
    }

    // The window is always created windowed, then ApplyWindowMode moves it to the chosen mode.
    auto startup_window_mode = scenario_config.window_mode;
    const std::string command_window_mode = GetCommandLineOption(argc, argv, "--window-mode", "");
    const std::string command_resolution = GetCommandLineOption(argc, argv, "--resolution", "");
    if (const auto display = Luminumbra::Client::ResolveStartupDisplay(
            {.interactive = !capture_pinned && !hidden_window && capture_size.empty() &&
                            !scenario_config.active() && !capture_verdict &&
                            !g_app.capture.automated(),
             .command_mode = command_window_mode.empty()
                                 ? std::nullopt
                                 : std::optional{scenario_config.window_mode},
             .command_resolution = command_resolution,
             .saved_mode = g_systemConfig.user().window_mode,
             .saved_resolution = g_systemConfig.user().resolution})) {
        startup_window_mode = display->mode;
        create_width = display->width;
        create_height = display->height;
        g_windowState.mode = WindowMode::Windowed;
        g_windowState.windowedWidth = create_width;
        g_windowState.windowedHeight = create_height;
    }

    // Extend the benchmark's presentation override to scenario/perf captures.
    // Keep saved player choices intact, including when either settings UI is used.
    const bool frame_csv_enabled = HasCommandLineFlag(argc, argv, "--frame-attribution-csv");
    const luminumbra::core::FramePacingOverrides pacing_overrides{
        .benchmark_active = !g_app.capture.render_benchmark_path.empty(),
        .scenario_active = scenario_config.active(),
        .profiling_active = g_app.capture.profile_fly_seconds > 0.0 || frame_csv_enabled};
    const bool gpu_pass_timing_enabled = HasCommandLineFlag(argc, argv, "--gpu-pass-timing");
    const bool frame_attribution_enabled =
        frame_csv_enabled || HasCommandLineFlag(argc, argv, "--frame-attribution");
    // All Ladder worlds need immutable session authority. The flag marks calibration
    // evidence, independently of the request and of successful attachment.
    const bool far_ladder_diagnostics = HasCommandLineFlag(argc, argv, "--far-ladder-diagnostics");
    std::optional<float> environment_render_scale;
    if (const auto value = Luminumbra::Core::ReadEnvironment("LUMIN_RENDER_SCALE")) {
        float scale = 0.0f; // Zero keeps malformed input from overriding the graphics settings.
        Luminumbra::Core::ParseNumber(*value, scale);
        environment_render_scale = scale;
    }
    // Scenario captures read their sky mask from the internal depth, which only aligns with the
    // output pixels at native scale, and verdict limits were calibrated without internal
    // upscaling. The pin wins over saved settings, profile and environment for this session,
    // including later graphics applies.
    const bool pin_native_render_scale =
        scenario_config.requires_pinned_capture() || capture_verdict;
    const auto graphics_session_overrides = Luminumbra::Client::GraphicsSessionOverrides(
        perf_profile, environment_render_scale, volumetric_override, pin_native_render_scale);

    Luminumbra::Client::GlRendererInfo gl_renderer;
    bool debug_installed = false;
    bool graphics_first_launch = false;
    bool graphics_detect_requested = false;
    int framebufferWidth = 0;
    int framebufferHeight = 0;
    bool temporal_weather_ready = true;
    std::string game_asset_startup_error;
    Luminumbra::Client::GraphicsSettingsState graphics_state({}, {});
    luminumbra::core::ResolvedGraphics resolved_graphics;
    std::string graphics_error;
    // The command line wins over the saved choices.
    const auto apply_lighting_choices = [&](luminumbra::core::GraphicsFeatures saved) {
        if (!lighting_from_command_line)
            lighting_settings.preset = Luminumbra::Client::LightingTierFor(saved.lighting);
        if (!look_from_command_line)
            look_follower.set_model(
                Luminumbra::Rendering::LookModel(Luminumbra::Client::LookFor(saved.look)));
        render_pipeline_owner->set_lighting_settings(lighting_settings);
    };
    const auto graphics_capabilities = [&] {
        const bool temporal_aa = !g_app.capture.render_parity_active &&
                                 terrain_coverage_dir.empty() &&
                                 g_systemConfig.enabled(luminumbra::core::SysKey::RenderTaau);
        return g_app.hardwareInfo ? Luminumbra::Client::ClientGraphicsCapabilities(
                                        *g_app.hardwareInfo, temporal_aa)
                                  : luminumbra::core::AdapterCapabilities{};
    };
    GameStateManager gameStateManager;
    Luminumbra::JobSystem jobSystem;
    // The session calls into the packages until it ends, so they are destroyed after it.
    Luminumbra::world::ScriptPackages script_packages;
    Luminumbra::Client::App::PropSounds prop_sounds;
    std::string prop_error; // a damaged prop kit blocks world entry
    if (!g_app.components.Register(g_app.hud.game->hearthLooks.Presentation()))
        LUMINUMBRA_CORE_ERROR("The hearths have no light: another adapter already draws them");
    if (!g_app.components.Register(g_app.hud.game->wildfireLooks.Presentation()))
        LUMINUMBRA_CORE_ERROR("Burning plants have no light: another adapter already draws them");
    Luminumbra::Client::ActiveSession gameSession;
    Luminumbra::Net::ServerBrowser serverBrowser;
    // Null unless LUMIN_PLAY_TOGETHER switches hosting and joining on.
    std::unique_ptr<Luminumbra::Client::VisitClient> together;
    // The local player, one per entered world. It borrows the session, so it ends first.
    std::unique_ptr<LocalBodySession> g_localPlayer;
    std::unique_ptr<Luminumbra::Client::EnvironmentalAudioSystem> envAudio;
    InputCallbackBindings inputCallbackBindings;
    // UI hot reload: watches data/ui and reloads the active document on.rml/.rcss edits
    // (opt-in via --ui-hot-reload, so the 1s filesystem poll is off during normal/gate runs).
    // main()-scoped (not a file-scope global) so its destructor — which logs via
    // LUMINUMBRA_CORE_INFO — runs before static destruction tears down the spdlog
    // logger; as a global it segfaulted in __run_exit_handlers logging through the
    // already-destroyed Log::s_CoreLogger.
    Luminumbra::Client::UI::UIHotReload uiHotReload;

    struct EntryRequest {
        bool create = false;
        std::string name;
        std::string seed;
        std::string world_type;
        std::vector<Luminumbra::Client::WorldGenParam> params;
        std::string id;
        bool wildfire = false; // the rule of a created world
        bool survival = false; // its other rules
        bool players_hurt = true;
        bool hunters_attack = true;
    };
    Luminumbra::Client::WorldEntry<EntryRequest> world_entry;
    // GLFW callbacks cannot capture main's locals. These point to the entry
    // owner and last painted button bounds for this window's lifetime.
    static Luminumbra::Client::WorldEntry<EntryRequest>* entry_input = nullptr;
    static const UiInputRouter* entry_router = nullptr;
    static ImVec4 entry_cancel_bounds{};
    static bool entry_cancel_visible = false;
    // The same for the loading screen of a visit: a press counts only while it shows.
    static bool visit_loading_visible = false;
    static bool visit_cancel_pressed = false;
    static double entry_cursor_x = 0.0;
    static double entry_cursor_y = 0.0;

    Rhi::Startup::Factory factory;
    auto selected_backend = Rhi::Backend::Gl;
    factory.select = [&](Rhi::Backend adapter) {
        selected_backend = adapter;
        return Rhi::BackendRefusal(adapter).empty();
    };
    factory.refusal = Rhi::BackendRefusal;
    factory.initialize = [&] {
        glfwSetErrorCallback(GLFWErrorCallback);
        if (window_host.initialize())
            return true;
        glfwSetErrorCallback(nullptr);
        return false;
    };
    factory.create_window = [&] {
        window =
            window_host.create({.width = create_width,
                                .height = create_height,
                                .hidden = hidden_window,
                                .pinned = capture_pinned,
                                .unfocused = scenario_config.active(),
                                .unscaled = !capture_size.empty() || capture_verdict != nullptr,
                                .opengl = selected_backend == Rhi::Backend::Gl});
        return window != nullptr;
    };
    factory.load_graphics = [&] {
#ifdef LUMINUMBRA_VULKAN_CLIENT
        if (selected_backend == Rhi::Backend::Vulkan) {
            std::string error;
            Rhi::VulkanOptions options;
            options.modules =
                Luminumbra::Filesystem::ExecutablePath("").parent_path() / "vulkan.modules";
#ifdef LUMINUMBRA_PACKAGED_RUNTIME
            options.require_modules = true;
#endif
            auto vulkan = Rhi::open_vulkan_client(*window, error, options);
            if (!vulkan) {
                LUMINUMBRA_CORE_ERROR("Vulkan cannot start: {}", error);
                return false;
            }
            if (!window_host.attach(std::move(vulkan)))
                return false;
        }
#endif
        const int initial_swap_interval =
            luminumbra::core::ResolveFramePacing(
                g_systemConfig.user().vsync, g_systemConfig.user().frame_cap, pacing_overrides)
                    .vsync
                ? 1
                : 0;
        window_host.set_swap_interval(initial_swap_interval);
        return window_host.load_graphics();
    };
    factory.inspect_adapter = [&] {
        g_app.hardwareInfo = Luminumbra::Client::DetectHardwareInfo(window);
        const auto& inputs = g_app.hardwareInfo->inputs;
        gl_renderer = {inputs.vendor, inputs.renderer, inputs.version};
        LUMINUMBRA_CORE_INFO("GL_VENDOR='{}' GL_RENDERER='{}' GL_VERSION='{}' software={}",
                             gl_renderer.vendor,
                             gl_renderer.renderer,
                             gl_renderer.version,
                             gl_renderer.software);
        if (gl_renderer.software) {
            const auto mode = scenario_config.software_renderer_refusal(
                {.render_benchmark = !g_app.capture.render_benchmark_path.empty(),
                 .runtime_boot = runtime_boot_recorder.enabled(),
                 .gpu_pass_timing = gpu_pass_timing_enabled,
                 .profile_fly = g_app.capture.profile_fly_seconds > 0.0,
                 .frame_csv = frame_csv_enabled,
                 .frame_attribution = frame_attribution_enabled});
            if (!mode.empty()) {
                const auto* reason = luminumbra::core::IsMesaD3D12GlRenderer(gl_renderer.renderer)
                                         ? "Mesa D3D12 translation layer"
                                         : "software GL renderer";
                LUMINUMBRA_CORE_ERROR(
                    "SoftwareGlRendererRefused: {} cannot use the {} for native GPU timing. "
                    "Use a native GPU driver or --allow-software-renderer for diagnostics only.",
                    mode,
                    reason);
                return 2;
            }
        }
        if (runtime_boot_recorder.enabled())
            runtime_boot_recorder.set_gl_renderer(gl_renderer.report());

        graphics_first_launch = g_systemConfig.settings_load_report().needs_first_launch_detection;
        graphics_detect_requested = HasCommandLineFlag(argc, argv, "--detect-and-apply-graphics");
        if (graphics_first_launch || graphics_detect_requested) {
            std::string error;
            if (Luminumbra::Client::SelectStartupGraphicsPreset(
                    g_systemConfig, graphics_detect_requested, g_app.hardwareInfo->inputs, error)) {
                if (graphics_detect_requested) {
                    LUMINUMBRA_CORE_INFO(
                        "{} | Recommended and selected: {}",
                        Luminumbra::Client::GraphicsHardwareSummary(g_app.hardwareInfo->inputs),
                        luminumbra::core::GraphicsPresetDisplayName(
                            g_app.hardwareInfo->recommendation.preset));
                }
            }
        }
        if (const auto diagnostics = Luminumbra::Client::FormatHardwareDiagnostics(
                *g_app.hardwareInfo, HasCommandLineFlag(argc, argv, "--hardware-diagnostics"));
            !diagnostics.empty()) {
            LUMINUMBRA_CORE_INFO("{}", diagnostics);
        }

        return 0;
    };
    if (g_app.overlay.imgui_enabled) {
        factory.create_imgui = [&] {
            IMGUI_CHECKVERSION();
            if (!ImGui::CreateContext())
                return false;
            ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
            // Keyboard navigation follows the owner. It must not retain ownership by itself.
            ImGui::GetIO().ConfigNavCaptureKeyboard = false;
            ImGui::GetIO().IniFilename = nullptr; // Layouts persist only through user.developer.
            Luminumbra::Client::Debug::ApplyDeveloperTheme({}, root_path_str);
            return true;
        };
        factory.start_platform = [&] {
            return Rhi::ImGuiBackend::initialize_platform(window);
        };
        factory.start_imgui_renderer = Rhi::ImGuiBackend::initialize_renderer;
    }
    factory.prepare_session = [&] {
        // KHR_debug driver-error/warning callback -> engine log, for finding GL issues. Env-gated
        // (LUMIN_GL_DEBUG=1) + default-OFF (synchronous debug output is slow); supersedes the old
        // LUMINUMBRA_DEBUG block. Also enables readable RenderDoc captures via debug groups/labels.
        debug_installed = Rhi::install_debug_output();

        glfwGetFramebufferSize(window, &framebufferWidth, &framebufferHeight);
        if (capture_verdict && (framebufferWidth != kCapturePinnedWidth ||
                                framebufferHeight != kCapturePinnedHeight)) {
            const auto code = refuse_verdict_run(
                "verdict capture size requires " + std::to_string(kCapturePinnedWidth) + "x" +
                std::to_string(kCapturePinnedHeight) + "; got framebuffer " +
                std::to_string(framebufferWidth) + "x" + std::to_string(framebufferHeight));
            return code;
        }
        if (!capture_size.empty() &&
            (framebufferWidth != capture_width || framebufferHeight != capture_height)) {
            LUMINUMBRA_CORE_ERROR("Requested capture framebuffer {}x{} is unavailable (got {}x{})",
                                  capture_width,
                                  capture_height,
                                  framebufferWidth,
                                  framebufferHeight);
            return 2;
        }

        jobSystem.startup();

        gameSession = std::make_unique<Luminumbra::world::GameSession>();
        g_app.audio.Reset();
        gameSession->SetJobSystem(&jobSystem);
        gameSession->SetGroundCacheRegions(
            Luminumbra::Systems::SHIELD_WorldSystem::kClientHydroCacheRegions);
        gameSession->SetRootPath(root_path_str);
        gameSession->SetSaveRootPath(path_options.save_root);
        gameSession->ApplySystemConfig(g_systemConfig);
        // Captures and benchmarks keep the marks of their own frames.
        gameSession->SetSimulatedTracesEnabled(!scenario_config.active() && !benchmark_v4 &&
                                               g_app.capture.timelapse_frames == 0);
        // g_systemConfig already holds the game's configuration layer.
        game_package.config.clear();
        Luminumbra::World::PropKinds prop_kinds;
        try {
            prop_kinds = Luminumbra::World::InstalledPropKinds(root_path_str);
        } catch (const std::exception& error) {
            prop_error = error.what();
        }
        if (std::string package_error;
            !gameSession->SetGamePackage(game_package, package_error) ||
            (gameSession->SetItems(
                 luminumbra::game::ItemCatalogue::Installed(root_path_str, package_error)),
             !package_error.empty()) ||
            !gameSession->RegisterPlayModules(package_error, std::move(prop_kinds)) ||
            !Luminumbra::world::LoadScriptPackages(
                *gameSession, path_options.packages, script_packages, package_error)) {
            return refuse_verdict_run(package_error);
        }
        if (!g_app.hud.game->hearthCapture.PinWeather(*gameSession))
            return refuse_verdict_run("--timelapse-hearth cannot set the weather");
        if (scenario_config.temporal_audit &&
            scenario_config.temporal_audit->plan.request.span ==
                Luminumbra::Rendering::TemporalAuditSpan::WeatherCycle) {
            const auto schedule =
                BuildTemporalAuditWeatherSchedule(*scenario_config.temporal_audit);
            temporal_weather_ready = gameSession->SetWeatherSchedule(schedule);
            if (!temporal_weather_ready) {
                LUMINUMBRA_CORE_ERROR("Temporal weather schedule refused before world creation");
            }
        }
        if (traversal && traversal->kind == "region_crossing")
            gameSession->SetRegionSchedulerConfig(
                {.work_limit = 0, .hold_ticks = 30, .reduced_shift = 1});

        // Load creature species metadata for interactive spawning and creature
        // audio. Missing or partial data leaves those species out.
        {
            std::vector<std::string> species_errors;
            const std::filesystem::path species_dir =
                std::filesystem::path(root_path_str) / "data" / gameSession->ContentRoots().species;
            const std::size_t loaded =
                g_app.hud.game->creatureSpecies.LoadFromDirectory(species_dir, species_errors);
            LUMINUMBRA_CORE_INFO(
                "Loaded {} creature species from {}", loaded, species_dir.string());
            for (const std::string& e : species_errors)
                LUMINUMBRA_CORE_WARN("creature species: {}", e);
        }
        //  asset-manifest split: the engine validates simulation
        // requirements only; the CLIENT declares the renderer/UI assets it needs
        // before any world create/load. This list matches the pre-split
        // engine-side manifest byte for byte.
        gameSession->SetRequiredClientAssets({
            std::filesystem::path("res") / "shaders" / "basic.vert",
            std::filesystem::path("res") / "shaders" / "g_buffer.frag",
            std::filesystem::path("data") / "ui" / "main_menu.rml",
            std::filesystem::path("data") / "fonts" / "Lora" / "static" / "Lora-Regular.ttf",
        });

        if (!scenario_config.audio_playback_enabled()) {
            audioManager = std::make_unique<Luminumbra::Client::NullAudioManager>(
                scenario_config.audio_telemetry_path,
                scenario_config.no_audio
                    ? Luminumbra::Client::NullAudioActivation::ExplicitNoAudio
                    : Luminumbra::Client::NullAudioActivation::ReleaseDefaultOff);
            LUMINUMBRA_CORE_INFO("Audio disabled by --no-audio.");
        } else {
            audioManager = Luminumbra::Client::CreateAudioManager(root_path_str);
            LUMINUMBRA_CORE_INFO("Audio playback enabled.");
        }
        if (!audioManager->Init()) {
            LUMINUMBRA_CORE_WARN("Audio initialization failed; playback unavailable.");
        }
        audioManager->SetMasterVolume(
            g_systemConfig.user().audio_master); // apply persisted master volume
        audioManager->SetMusicVolume(
            g_systemConfig.user().audio_music); // apply persisted music-bus volume
        audioManager->SetSfxVolume(
            g_systemConfig.user().audio_sfx); // apply persisted sfx-bus volume
        audioManager->SetListening(g_systemConfig.user().audio_listening);
        audioManager->SetSoundPreset(g_systemConfig.user().audio_preset);
        audioManager->LoadBank("data/audio/sfx_main.bank.json");
        audioManager->LoadBank("data/audio/music.bank.json");
        // Environmental audio (day/night beds and biome/weather reverb).
        // dynamic_cast is null under --no-audio (NullAudioManager) -> the system still
        // computes its model but plays nothing, matching central null suppression.
        envAudio = std::make_unique<Luminumbra::Client::EnvironmentalAudioSystem>(
            dynamic_cast<Luminumbra::Client::MiniaudioManager*>(audioManager.get()));
        envAudio->ConfigureDayNightBeds("ambient_birds", "ambient_night");
        envAudio->LoadSoundscape(root_dir / "data/audio/soundscape.json");
        envAudio->LoadPhysicalMaterials(root_dir / "data/common/physical_materials.json");
        return 0;
    };
    if (!scenario_config.no_ui) {
        factory.start_ui = [&] {
            g_uiManager = std::make_unique<Luminumbra::Client::Rml_UIManager>(root_path_str);
            if (!RegisterGameScreens(g_uiManager->Documents()))
                throw std::runtime_error("Could not register game UI");
            g_uiManager->Init(window, audioManager.get());
            if (!g_uiManager->GetContext())
                return false;
            // opt-in UI hot reload: watch data/ui and reload the active document on edits.
            if (HasCommandLineFlag(argc, argv, "--ui-hot-reload")) {
                uiHotReload.SetEnabled(true);
                uiHotReload.WatchDirectory(root_dir / "data/ui", "rml");
                uiHotReload.WatchDirectory(root_dir / "data/ui", "rcss");
                uiHotReload.SetReloadCallback([&g_uiManager](const std::string&) {
                    if (g_uiManager)
                        g_uiManager->ReloadActiveDocument();
                });
                LUMINUMBRA_CORE_INFO(
                    "UI hot reload enabled (watching data/ui for.rml/.rcss edits).");
            }
            return true;
        };
    }

    factory.start_renderer = [&] {
        render_pipeline_owner = std::make_unique<Luminumbra::Rendering::RenderPipeline>();
        auto& renderPipeline = *render_pipeline_owner;
        renderPipeline.set_water_mesh_audit(capture_verdict != nullptr);
        if (!g_app.hardwareInfo)
            return -1;
        const auto& inputs = g_app.hardwareInfo->inputs;
        const auto& gpu = g_app.hardwareInfo->recommendation;
        renderPipeline.set_texture_memory(inputs.dedicatedVideoMemoryBytes.value_or(0),
                                          g_app.hardwareInfo->nvxMemoryInfoAdvertised,
                                          !gpu.matchedModel.empty() &&
                                              gpu.reason.gpuCeiling ==
                                                  luminumbra::core::GraphicsPreset::Low);
        renderPipeline.set_capture_diagnostics(path_options.diagnostics);
        renderPipeline.set_diagnostic_capture_armed(g_app.capture.render_benchmark_path.empty());
        //  isolation/layer mode: parse CLI strings -> IsolationConfig (default
        // {All, Scene} when both empty = no-op). Drives the SkyboxPass backdrop override
        // + (next slice) scenario spawn-suppression.
        renderPipeline.set_isolation_config(
            Luminumbra::Client::ScenarioHarness::ParseIsolationConfig(
                scenario_config.isolation_layers, scenario_config.isolation_backdrop));
        renderPipeline.set_terrain_culling(scenario_config.terrain_culling);
        // far-LOD tile builds ride the JobSystem Normal lane.
        renderPipeline.attach_farlod_job_system(&jobSystem);
        renderPipeline.set_far_world_cave_policy(Luminumbra::Rendering::ResolveFarWorldCaveField(
            g_systemConfig.param(luminumbra::core::SysParam::FarWorldCaveField,
                                 Luminumbra::Rendering::kDefaultFarWorldCaveFieldCode)));
        // systems.json defaults to Ladder; enabled:false explicitly requests Legacy.
        renderPipeline.set_far_world_mode(Luminumbra::Rendering::RequestedFarWorldMode(
            g_systemConfig.enabled(luminumbra::core::SysKey::RenderFarWorldLadder)));
        // The producer serves the shown session, also a visited one: capturing reads the world
        // and may wait for its jobs, but changes nothing that the host decides.
        if (g_systemConfig.enabled(luminumbra::core::SysKey::RenderFarWorldLadder)) {
            const Luminumbra::Rendering::RenderPipeline::FarSessionHost far_session_host{
                .context = &gameSession,
                .ready =
                    [](void* context, const Luminumbra::Systems::SHIELD_WorldSystem& world) {
                        const auto& active =
                            *static_cast<Luminumbra::Client::ActiveSession*>(context);
                        auto* session = active.get();
                        return session && session->GetWorldSystem() == &world &&
                               session->IsSimulationTickBoundary();
                    },
                .attach =
                    [](void* context,
                       const Luminumbra::World::FarWorldAuthorityConfig& config,
                       std::string& error,
                       std::shared_ptr<Luminumbra::World::FarWorldAuthorityProducer>& producer,
                       std::shared_ptr<const Luminumbra::Systems::SHIELD_WorldSystem>& world) {
                        auto& session = **static_cast<Luminumbra::Client::ActiveSession*>(context);
                        if (!session.EnableFarWorldAuthorityProducer(config, error))
                            return false;
                        const auto binding = session.AcquireFarWorldCaptureBinding();
                        producer = binding.producer;
                        world = binding.world;
                        return binding.current();
                    },
                .prepare =
                    [](void* context, bool& stream_wait_requested) {
                        return (*static_cast<Luminumbra::Client::ActiveSession*>(context))
                            ->PumpFarWorldAuthorityCapture(
                                /*prepare_only=*/true, &stream_wait_requested);
                    },
                .fence =
                    [](void* context, bool paused) {
                        (*static_cast<Luminumbra::Client::ActiveSession*>(context))
                            ->FenceFarWorldAuthorityReads(paused);
                    },
                .benchmark_warmup =
                    [&g_app] {
                        return !g_app.capture.render_benchmark_path.empty() &&
                               g_app.benchmark.warmupFrames < g_app.capture.render_benchmark_warmup;
                    },
                .defer_loading_warmup = !g_app.capture.render_benchmark_path.empty()};
            renderPipeline.enable_far_world_session(jobSystem, far_session_host);
        }
        // Select the optional GPU path before startup precomputes the sky LUT.
        renderPipeline.set_sky_lut_gpu_enabled(
            g_systemConfig.enabled(luminumbra::core::SysKey::RenderSkyLutGpu));
        graphics_state = Luminumbra::Client::GraphicsSettingsState(
            g_systemConfig.user().graphics,
            graphics_session_overrides,
            g_systemConfig.settings_load_report().recovery_reason);
        bool graphics_ready = graphics_state.ResolveForApply(
            graphics_capabilities(),
            g_systemConfig.user().fov,
            g_systemConfig.user().ui_scale,
            resolved_graphics,
            graphics_error,
            {.vsync = g_systemConfig.user().vsync, .frame_cap = g_systemConfig.user().frame_cap});
        if (graphics_ready) {
            graphics_ready = renderPipeline.apply_graphics(resolved_graphics);
            g_app.overlay.volumetric_quality = resolved_graphics.values.volumetric_quality;
            g_app.menu.live_background = resolved_graphics.values.live_menu_preview;
            if (g_uiManager)
                g_uiManager->SetBackdropBlurQuality(resolved_graphics.values.ui_blur);
        } else {
            LUMINUMBRA_CORE_ERROR("Invalid graphics configuration: {}", graphics_error);
        }
        if (scenario_config.capture_feature_profile !=
            RuntimeScenarioConfig::FeatureProfile::None) {
            // Unimplemented adapters stay unsupported. A CLI selection alone must
            // never remove legacy pins or imply complete feature support.
            Luminumbra::Rendering::CaptureFeatureContext feature_context;
            using FeatureMode = Luminumbra::Rendering::CaptureFeatureMode;
            feature_context.mode =
                scenario_config.world_visual_sweep()      ? FeatureMode::WorldVisualSweep
                : scenario_config.timeofday_sweep_smoke() ? FeatureMode::TimeOfDaySweep
                : scenario_config.weather_visual_smoke()  ? FeatureMode::WeatherVisual
                : scenario_config.active()                ? FeatureMode::Scenario
                : g_app.capture.scene_active              ? FeatureMode::HeadlessScene
                : g_app.capture.frame_scan_active
                    ? (scenario_config.hidden_window ? FeatureMode::HeadlessScan
                                                     : FeatureMode::FrameScan)
                    : FeatureMode::Timelapse;
            try {
                const auto profile = Luminumbra::Rendering::CaptureFeatureProfile::Resolve(
                    scenario_config, g_systemConfig, resolved_graphics.values, feature_context);
                g_app.capture.feature_policy = CaptureFeaturePolicy::Resolve(
                    &profile, scenario_config.particle_emitter_determinism_smoke());
                LUMINUMBRA_CORE_WARN(
                    "Capture feature adapters are unavailable; retaining legacy feature policy");
            } catch (const std::invalid_argument& error) {
                // A snapshot refusal cannot change an unadmitted run's features.
                LUMINUMBRA_CORE_WARN("Capture feature policy unavailable: {}", error.what());
            }
        }
        if (graphics_ready && (graphics_first_launch || graphics_detect_requested))
            graphics_state.ScheduleSave(glfwGetTime());
        // Render-only sky-dome quality: unset -> 2 (quarter per axis), 1 = half,
        // 0 = full. LUMIN_CLOUD_QUALITY overrides the client default.
        // Applied after startup below once the GL targets exist. Render-only.
        // Render-optimization defaults are now ON. Quarter-res clouds retain the
        // depth-aware native-resolution composite and passed SkyboxVisual plus the
        // 48-cell WorldVisualSweep; half-vs-quarter FLIP stayed below 0.03 against
        // the unchanged 0.05 ceiling while restoring release RenderBudget margin.
        // GTAO remains the ground-truth AO. Set LUMIN_CLOUD_QUALITY=0 /
        // LUMIN_SSAO_QUALITY=0 to fall back to the legacy full-res paths for A/B.
        int cloud_quality = resolved_graphics.values.cloud_quality;
        if (const auto cq = Luminumbra::Core::ReadEnvironment("LUMIN_CLOUD_QUALITY")) {
            cloud_quality = 0; // Keep the existing malformed-value fallback.
            Luminumbra::Core::ParseNumber(*cq, cloud_quality);
        }
        int ssao_quality = resolved_graphics.values.ao_quality;
        if (const auto sq = Luminumbra::Core::ReadEnvironment("LUMIN_SSAO_QUALITY")) {
            ssao_quality = 0; // Keep the existing malformed-value fallback.
            Luminumbra::Core::ParseNumber(*sq, ssao_quality);
        }
        game_asset_startup_error = VerifyGameAssets(root_dir);
        if (const auto foliage_warning = FoliageFallbackWarning(root_dir); !foliage_warning.empty())
            LUMINUMBRA_CORE_WARN("{}", foliage_warning);
        renderPipeline.enable_static_model_content(game_asset_startup_error.empty());
        // Every forest stands on the engine's own trees unless a kit supplies others below.
        renderPipeline.set_canopy_variants(Luminumbra::Rendering::GenerateTrees());
        // A damaged kit blocks world entry with its message, like a damaged required pack.
        if (const auto refusal = g_app.kits.Load(root_dir, &InstalledKitPacks);
            game_asset_startup_error.empty())
            game_asset_startup_error = FirstOf(refusal, prop_error);
        if (auto& trees = g_app.kits.Content().trees) {
            renderPipeline.set_canopy_variants(
                trees->kit, trees->anchor, std::move(trees->variants));
            renderPipeline.set_canopy_pages(std::move(trees->pages));
        }
        // Ground cover keeps its drawn blades unless the kit brings a surface for it.
        if (auto& surface = g_app.kits.Content().coverSurface)
            renderPipeline.set_cover_surface(std::move(*surface));
        // Always: caves are dressed from the engine's own parts when no kit is installed.
        renderPipeline.set_world_static_draws(true);
        // Before any world opens: the drawn kit rocks also block.
        gameSession->SetRockFieldSource(
            Luminumbra::World::WorldRockFields(g_app.kits.CollisionShapes()));
        gameSession->SetSceneSolidSource(
            Luminumbra::World::WorldSceneSolids(g_app.kits.SceneShapes()));
        if (!game_asset_startup_error.empty())
            LUMINUMBRA_CORE_WARN("{}", game_asset_startup_error);
        // Share the existing startup refusal/teardown path; no world exists yet.
        graphics_ready = graphics_ready && temporal_weather_ready;
        if (!graphics_ready ||
            !renderPipeline.startup(static_cast<Luminumbra::u32>(framebufferWidth),
                                    static_cast<Luminumbra::u32>(framebufferHeight),
                                    root_dir)) {
            runtime_state_recorder.capture("render_pipeline_startup_failed",
                                           &jobSystem,
                                           gameSession.get(),
                                           &renderPipeline,
                                           0,
                                           {});
            return !temporal_weather_ready ||
                           Luminumbra::Filesystem::capture_content_paths().refused()
                       ? 2
                       : -1;
        }
        // Only startup can compare a kit tree with its reference views. A mismatch blocks world
        // entry with its message, like any other damaged kit.
        if (const auto& refusal = renderPipeline.canopy_refusal(); !refusal.empty()) {
            LUMINUMBRA_CORE_ERROR("World kit: {}", refusal);
            if (game_asset_startup_error.empty())
                game_asset_startup_error = "Invalid world kit: " + refusal;
        }
        if (gpu_pass_timing_enabled) {
            const nlohmann::json report = {{"schema", "luminumbra.gpu_pass_timing.v1"},
                                           {"gl_renderer", gl_renderer.report()}};
            renderPipeline.set_gpu_pass_timing(true, report.dump());
        }
        // Startup re-reads LUMIN_RENDER_SCALE after the pinned override above, so restore native
        // scale before any capture frame renders.
        if (pin_native_render_scale && renderPipeline.render_scale() != 1.0f) {
            renderPipeline.set_render_scale(1.0f);
        }
        renderPipeline.set_lighting_capabilities(
            {.hardware = Luminumbra::Rendering::GlLightingHardware(
                 inputs.vendor,
                 luminumbra::core::IsSoftwareGlRenderer(inputs.vendor, inputs.renderer),
                 inputs.dedicatedVideoMemoryBytes)});
        apply_lighting_choices(graphics_state.Settings().features);
        renderPipeline.set_look(look_follower.update({}, 0.0));
        look_follower.restart();
        for (const auto& entry :
             Luminumbra::Rendering::DescribeLighting(renderPipeline.resolve_lighting().report)) {
            if (!entry.applied)
                LUMINUMBRA_CORE_INFO("Lighting {}: requested {}, using {} ({}: {})",
                                     entry.name,
                                     entry.requested,
                                     entry.effective,
                                     entry.refusal,
                                     entry.reason);
        }
        // Render-optimization (cloud-raymarch-optimization): apply the reduced-res
        // sky-dome quality once the GL targets exist. No-op at 0 (full).
        renderPipeline.set_cloud_quality(cloud_quality); // default 1 (half); env can set 0
        renderPipeline.set_ssao_quality(ssao_quality);   // default 2 (GTAO High); env can set 0
        renderPipeline.set_lod_crossfade_all(g_systemConfig.user().lod_crossfade_all);
        renderPipeline.set_taau_enabled(resolved_graphics.values.taau);
        if (graphics_state.ConfirmCapabilities()) {
            g_systemConfig.user().graphics = graphics_state.Settings();
            if (g_systemConfig.settings_load_report().state ==
                luminumbra::core::SettingsLoadState::Loaded)
                graphics_state.ScheduleSave(glfwGetTime());
        }
        // (render.sky_lut_gpu is set BEFORE startup above so init_sky_lut also takes the GPU path.)
        // data-driven skinned-mesh texture set. The scenario
        // config resolved the.ltex paths (from the game archetype JSON or a generic
        // test texture); hand them to the generic RenderPipeline loader so no
        // creature/content name lives in engine source.
        if (!scenario_config.skinned_albedo_texture.empty()) {
            int skinned_albedo_layer = -1;
            int skinned_normal_layer = -1;
            renderPipeline.load_skinned_texture_set(
                root_dir / scenario_config.skinned_albedo_texture,
                scenario_config.skinned_normal_texture.empty()
                    ? std::filesystem::path{}
                    : (root_dir / scenario_config.skinned_normal_texture),
                skinned_albedo_layer,
                skinned_normal_layer);
        } else if (!scenario_config.active()) {
            // Table problems are reported when the library loads the same file.
            Luminumbra::Client::WildlifeTable table;
            std::vector<std::string> errors;
            Luminumbra::Client::ReadWildlifeTable(root_dir, table, errors);
            std::vector<Luminumbra::Rendering::RenderPipeline::SkinnedTextureFiles> sets;
            for (const auto& model : table.models)
                sets.push_back(
                    {root_dir / model.albedo,
                     root_dir / model.normal,
                     model.orm.empty() ? std::filesystem::path{} : root_dir / model.orm});
            g_app.hud.game->characters.AppendTextureSets(sets);
            if (!renderPipeline.load_skinned_texture_sets(sets))
                LUMINUMBRA_CORE_ERROR("Some moving models have no usable textures; see above");
        }
        return 0;
    };

    factory.restore_input = [&] {
        auto& renderPipeline = *render_pipeline_owner;
        // Rebind the application input router to the newly created window.
        inputCallbackBindings.app = &g_app;
        inputCallbackBindings.router = &uiInputRouter;
        inputCallbackBindings.developerConsole = &developerConsole;
        inputCallbackBindings.systemConfig = &g_systemConfig;
        inputCallbackBindings.windowState = &g_windowState;
        inputCallbackBindings.camera = &g_camera;
        inputCallbackBindings.uiManager = &g_uiManager;
        glfwSetWindowUserPointer(window, &inputCallbackBindings);
        RefreshInputSettings(window);
        gamepadInput.Bindings() = Luminumbra::Client::App::ResolvePadBindings(g_systemConfig);
        glfwSetFramebufferSizeCallback(window, framebuffer_size_callback);

        // Apply the requested interactive window mode now that the GL context and
        // render pipeline exist: the framebuffer-size callback this triggers drives
        // RenderPipeline::on_resize so all targets are reallocated to the real
        // framebuffer size. Capture-pinned runs are intentionally left at the
        // calibrated window size (ApplyWindowMode is a no-op for them).
        if (!capture_pinned && startup_window_mode != WindowMode::Headless) {
            ApplyWindowMode(window, g_windowState, startup_window_mode);
            // The framebuffer-size callback only fires on a real change; for the
            // borderless/fullscreen path it does, but resync the pipeline directly
            // in case GLFW coalesced the event so targets always match the window.
            int fbw = 0, fbh = 0;
            glfwGetFramebufferSize(window, &fbw, &fbh);
            if (fbw > 0 && fbh > 0) {
                renderPipeline.on_resize(static_cast<unsigned int>(fbw),
                                         static_cast<unsigned int>(fbh));
                framebufferWidth = fbw;
                framebufferHeight = fbh;
            }
        }

        entry_input = &world_entry;
        entry_router = &uiInputRouter;
        entry_cancel_visible = false;
        InstallInputCallbacks(window);
        glfwSetKeyCallback(
            window, [](GLFWwindow* callback_window, int key, int scancode, int action, int mods) {
                if (key == GLFW_KEY_ESCAPE && entry_router->LegacyScreenFocused())
                    entry_input->cancel_input(action == GLFW_PRESS);
                if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS && visit_loading_visible)
                    visit_cancel_pressed = true;
                key_callback(callback_window, key, scancode, action, mods);
            });
        glfwSetWindowCloseCallback(window, [](GLFWwindow*) { entry_input->cancel_input(true); });
        glfwSetCursorPosCallback(window, [](GLFWwindow* callback_window, double xpos, double ypos) {
            entry_cursor_x = xpos;
            entry_cursor_y = ypos;
            mouse_callback(callback_window, xpos, ypos);
        });
        glfwSetMouseButtonCallback(
            window, [](GLFWwindow* callback_window, int button, int action, int mods) {
                if (entry_input->active() && entry_cancel_visible &&
                    button == GLFW_MOUSE_BUTTON_LEFT && entry_router->LegacyScreenFocused()) {
                    const bool inside = entry_cursor_x >= entry_cancel_bounds.x &&
                                        entry_cursor_y >= entry_cancel_bounds.y &&
                                        entry_cursor_x < entry_cancel_bounds.z &&
                                        entry_cursor_y < entry_cancel_bounds.w;
                    entry_input->cancel_input(inside && action == GLFW_PRESS);
                }
                mouse_button_callback(callback_window, button, action, mods);
            });
    };
    if (g_app.overlay.imgui_enabled) {
        factory.start_loading = [&] {
            g_loading_visualizer = std::make_unique<Luminumbra::Client::WorldLoadingVisualizer>();
            g_loading_visualizer->Startup(root_dir, framebufferWidth, framebufferHeight);
        };
    }

    factory.stop_submissions = [&] {
        window_host.stop_submissions();
    };
    factory.make_current = [&] {
        window_host.make_current();
    };
    factory.release_ui = [&] {
        uiHotReload.SetReloadCallback({});
        // Init already unwinds RmlUi on context creation failure.
        if (g_uiManager && g_uiManager->GetContext())
            g_uiManager->Shutdown();
        g_uiManager.reset();
    };
    factory.release_loading = [&] {
        g_loading_visualizer->Shutdown();
        g_loading_visualizer.reset();
    };
    factory.release_audio = [&] {
        envAudio.reset();
        audioManager->Shutdown();
    };
    factory.retire_views = [&] {
        render_pipeline_owner->clear_offscreen_target();
    };
    factory.release_menu = [&] {
        menuPreviewState.scene_image.release_scene_image();
    };
    // The preview drains its worker and far-LOD reads through the live pipeline.
    factory.release_preview = [&] {
        worldgenPreview.reset();
    };
    factory.discard_samples = [&] {
        render_pipeline_owner->discard_gpu_pass_timing_presentation();
    };
    factory.shutdown_renderer = [&] {
        render_pipeline_owner->shutdown();
        render_pipeline_owner.reset();
    };
    factory.release_tools = [&] {
        Luminumbra::Rendering::LogShaderCacheSummary();
        developerLogAttachment.Detach();
        developerConsole.Shutdown();
        worldGenViewer.reset();
    };
    factory.detach_callbacks = [&] {
        glfwSetWindowCloseCallback(window, nullptr);
        glfwSetKeyCallback(window, nullptr);
        glfwSetCharCallback(window, nullptr);
        glfwSetMouseButtonCallback(window, nullptr);
        glfwSetCursorPosCallback(window, nullptr);
        glfwSetScrollCallback(window, nullptr);
        glfwSetWindowFocusCallback(window, nullptr);
        glfwSetFramebufferSizeCallback(window, nullptr);
        glfwSetWindowContentScaleCallback(window, nullptr);
        glfwSetCursorEnterCallback(window, nullptr);
        glfwSetWindowUserPointer(window, nullptr);
        entry_input = nullptr;
        entry_router = nullptr;
        if (debug_installed) {
            Rhi::uninstall_debug_output();
            debug_installed = false;
        }
    };
    factory.stop_imgui_renderer = Rhi::ImGuiBackend::shutdown_renderer;
    factory.stop_platform = Rhi::ImGuiBackend::shutdown_platform;
    factory.destroy_imgui = [] {
        ImGui::DestroyContext();
    };
    factory.release_session = [&] {
        prop_sounds.Attach(nullptr);
        gameSession.reset();
        jobSystem.shutdown();
    };
    factory.destroy_window = [&] {
        window_host.destroy_window();
        window = nullptr;
    };
    factory.terminate = [&] {
        glfwSetErrorCallback(nullptr);
        window_host.shutdown();
    };

    Rhi::Startup startup(std::move(factory));
    const auto backend_text = Luminumbra::Core::ReadEnvironment("LUMIN_RHI");
    const auto backend_request = Rhi::RequestedBackend(
        backend_text ? backend_text->c_str() : nullptr,
        g_systemConfig.user().graphics.features.backend == luminumbra::core::GraphicsBackend::Vulkan
            ? Rhi::Backend::Vulkan
            : Rhi::Backend::Gl);
    if (!backend_request.warning.empty())
        LUMINUMBRA_CORE_WARN("{}", backend_request.warning);
    const auto boot = startup.start(backend_request.backend);
    for (const auto& failure : boot.failures)
        LUMINUMBRA_CORE_ERROR(
            "Graphics backend {} failed: {}", Rhi::BackendName(failure.adapter), failure.reason);
    if (!boot.effective) {
        LUMINUMBRA_CORE_ERROR("FATAL: no graphics backend started");
        return boot.failures.back().exit_code;
    }
    LUMINUMBRA_CORE_INFO("Graphics backend requested={} effective={}",
                         Rhi::BackendName(boot.requested),
                         Rhi::BackendName(*boot.effective));
    auto& renderPipeline = *render_pipeline_owner;
    const auto& inputSettings = uiInputRouter.Contexts().Settings();

    // Arm before any world render can advance the far renderer, including loading.
    std::unique_ptr<Measurement::FarBudgetMeasurement> budget_measurement;
    if (!g_app.capture.render_benchmark_path.empty())
        budget_measurement = std::make_unique<Measurement::FarBudgetMeasurement>(
            Measurement::FarBudgetMeasurement::kMaxObservations);
    std::optional<std::chrono::steady_clock::time_point> budget_origin;
    std::optional<std::uint64_t> budget_timing_frame;
    bool budget_storage_complete = true;
    Measurement::FarRenderSample far_render;
    Luminumbra::Rendering::DrawPreparationStats tick_preparation;
    const auto begin_budget_frame = [&] {
        if (!budget_measurement)
            return std::chrono::steady_clock::time_point{};
        const auto begin = std::chrono::steady_clock::now();
        if (!budget_origin)
            budget_origin = begin;
        return begin;
    };
    const auto finish_budget_frame = [&](std::chrono::steady_clock::time_point begin) {
        if (!budget_measurement || !budget_origin)
            return;
        const auto end = std::chrono::steady_clock::now();
        const auto& s = renderPipeline.get_last_render_pass_stats();
        tick_preparation.add(s.preparation);
        far_render.session_ms += s.cpu_far_session_ms;
        far_render.wait_ms += s.cpu_far_wait_ms;
        far_render.pump_ms += s.cpu_far_pump_ms;
        far_render.submit_ms += s.cpu_far_submit_ms;
        far_render.mdi_commands += s.far_mdi_commands;
        far_render.mdi_indices += s.far_mdi_indices;
        auto observed =
            Measurement::ProjectFarBudget(renderPipeline.far_world_diagnostic(),
                                          !Luminumbra::Rendering::FarWorldReportSuppressed(
                                              renderPipeline.far_world_reporting_state()));
        if (observed.render_frame != renderPipeline.far_world_render_frame()) {
            observed = {};
            observed.render_frame = renderPipeline.far_world_render_frame();
        }
        if (!budget_measurement->record(
                observed,
                std::chrono::duration<double, std::milli>(end - *budget_origin).count(),
                std::chrono::duration<double, std::milli>(end - begin).count(),
                budget_timing_frame))
            budget_storage_complete = false;
    };
    std::optional<Luminumbra::Rendering::FarWorldReportingState> previous_far_report;
    const auto report_far_transition = [&] {
        using namespace Luminumbra::Rendering;
        const auto state = renderPipeline.far_world_reporting_state();
        if (FarWorldReportChanged(previous_far_report, state)) {
            LUMINUMBRA_CORE_INFO("Far world: requested={} effective={} refusal={} suppressed={} "
                                 "submission_refusal={}",
                                 FarWorldModeName(state.selection.requested),
                                 FarWorldModeName(state.selection.effective),
                                 FarWorldRefusalName(state.selection.refusal),
                                 FarWorldReportSuppressed(state),
                                 FarWorldSubmissionRefusalName(state.submission_refusal));
            previous_far_report = state;
        }
    };
    const auto save_graphics = [&] {
        const bool saved = g_systemConfig.SaveUserOverlay(
            luminumbra::core::SystemConfig::DefaultUserOverlayPath());
        graphics_state.Saved(saved);
        if (!saved)
            LUMINUMBRA_CORE_ERROR("Could not save graphics settings; current values remain active");
        if (g_uiManager) {
            g_uiManager->RefreshGraphicsSettings();
            if (!saved)
                g_uiManager->ShowMessage(graphics_state.Display().status);
        }
        return saved;
    };
    const auto apply_pending_graphics = [&] {
        if (!graphics_state.Pending())
            return true;
        luminumbra::core::ResolvedGraphics candidate;
        const bool applied =
            graphics_state.ResolveForApply(graphics_capabilities(),
                                           g_systemConfig.user().fov,
                                           g_systemConfig.user().ui_scale,
                                           candidate,
                                           graphics_error,
                                           {.vsync = g_systemConfig.user().vsync,
                                            .frame_cap = g_systemConfig.user().frame_cap}) &&
            renderPipeline.apply_graphics(candidate);
        graphics_state.Applied(applied, glfwGetTime());
        if (applied) {
            g_systemConfig.user().graphics = graphics_state.Settings();
            resolved_graphics = std::move(candidate);
            renderPipeline.set_taau_enabled(resolved_graphics.values.taau);
            apply_lighting_choices(graphics_state.Settings().features);
            g_app.overlay.volumetric_quality = resolved_graphics.values.volumetric_quality;
            g_app.menu.live_background = resolved_graphics.values.live_menu_preview;
            if (g_uiManager)
                g_uiManager->SetBackdropBlurQuality(resolved_graphics.values.ui_blur);
        } else {
            LUMINUMBRA_CORE_ERROR("Graphics apply failed: {}", graphics_error);
        }
        if (g_uiManager)
            g_uiManager->RefreshGraphicsSettings();
        return applied;
    };

    bool entry_save_allowed = true;
    bool entry_previous_save_allowed = true;
    bool scenario_failed = false;
    int exit_code = 0;
    // All persistence entry points share this decision. In particular, digest
    // refusal leaves the previous session loaded but must not rewrite its save.
    const auto session_persistence_allowed = [&]() {
        return entry_save_allowed && Luminumbra::Client::SessionPersistenceAllowed(
                                         benchmark_v4,
                                         exit_code,
                                         scenario_failed,
                                         Luminumbra::Filesystem::capture_content_paths().refused());
    };
    std::string scenario_failure_reason;
    bool scenario_ready = false;
    uint64_t scenario_frame_count = 0;
    std::chrono::steady_clock::time_point scenario_play_started_at{};
    RuntimeReadinessReport last_readiness_report;

    // Its jobs read the world, so it is declared after the session and the job system.
    std::unique_ptr<Luminumbra::Client::WorldScatterStreamer> world_scatter;
    std::shared_ptr<const Luminumbra::Client::WorldScatter> scatter_content; // what it streams
    std::uint64_t world_scatter_generation = 0;
    // Settling an entered world, a part per frame so that the loading screen keeps moving. No other
    // code may advance or replace the world while this is unfinished.
    std::optional<Luminumbra::Core::Steps> entry_steps;
    // The result once it has ended, nothing before.
    const auto advance_entry_steps = [&]() -> std::optional<bool> {
        constexpr auto kPartOfAFrame = std::chrono::milliseconds(25);
        const auto until = std::chrono::steady_clock::now() + kPartOfAFrame;
        entry_steps->pump([&] { return std::chrono::steady_clock::now() >= until; });
        if (!entry_steps->finished())
            return std::nullopt;
        const auto ended = std::exchange(entry_steps, std::nullopt);
        return ended->result();
    };
    auto prepare_world_entry = [&]() {
        entry_steps.reset();
        renderPipeline.prepare_world_swap();
        DrainBackgroundWorldScan(jobSystem);
        DrainWorldDressing(jobSystem, s_worldDressing, s_worldDressingHandle);
        world_scatter.reset();
        scatter_content.reset();
    };

    auto wait_for_world_entry_readers = [&]() {
        renderPipeline.wait_for_world_readers();
        WaitForBackgroundWorldScan(jobSystem);
        jobSystem.wait(s_worldDressingHandle);
        if (world_scatter)
            world_scatter->wait_for_jobs();
    };

    // Player ownership marks a live gameplay presentation. Retiring it is the
    // common boundary for menu exits, world replacements and failed-entry drains.
    auto release_player_controller = [&]() {
        g_app.audio.Reset(audioManager.get());
        envAudio->ResetAtmosphere();
        renderPipeline.set_biome_atmosphere({});
        look_follower.restart();
        renderPipeline.set_look(look_follower.update({}, 0.0));
        look_follower.restart();
        if (g_localPlayer) {
            if (g_camera)
                g_app.hud.freeCamera.Exit(*g_camera);
            inputCallbackBindings.localBody = nullptr;
            g_localPlayer.reset();
        }
    };

    auto entry_world_revision = gameSession->WorldRevision();
    auto finish_world_replacement = [&]() {
        renderPipeline.resume_far_world_readers();
        // An open can refuse before adoption. Preserve the still-live world's visuals/results.
        if (gameSession->WorldRevision() != entry_world_revision) {
            release_player_controller();
            prepare_world_entry();
        }
    };
    std::string world_entry_error;
    auto refuse_world_entry = [&](const std::string& fallback, bool use_world_error = true) {
        renderPipeline.resume_far_world_readers();
        const auto& detail = gameSession->GetWorldOpenError();
        const std::string error = !use_world_error || detail.empty() ? fallback : detail;
        world_entry_error = error;
        LUMINUMBRA_CORE_ERROR("World open refused: {}", error);
        if (g_uiManager)
            g_uiManager->ShowMessage(error);
        if (gameSession->WorldRevision() != entry_world_revision) {
            g_app.menu.menu_backdrop_active = false;
            release_player_controller();
        }
        scenario_failed = benchmark_v3 || scenario_config.active() ||
                          HasCommandLineOption(argc, argv, "--load-world") ||
                          HasCommandLineFlag(argc, argv, "--auto-create-world");
        scenario_failure_reason = error;
        runtime_state_recorder.capture("world_open_refused",
                                       &jobSystem,
                                       gameSession.get(),
                                       &renderPipeline,
                                       scenario_frame_count,
                                       {});
    };

    auto game_content_error = [&](bool assets_verified = false) -> std::string {
        if (!game_asset_startup_error.empty())
            return game_asset_startup_error;
        if (!assets_verified) {
            if (const auto error = VerifyGameAssets(root_dir); !error.empty())
                return error;
        }
        for (const std::string part : {"trunk", "branches", "leaves"}) {
            if (!renderPipeline.static_model_tex(Luminumbra::Rendering::TreeMeshPrefix() + part +
                                                 ".lmesh"))
                return "Required tree materials could not be loaded by the renderer. Check the "
                       "client log, reinstall the game files and restart.";
        }
        if (Luminumbra::Rendering::TreeImpostorsRequested(
                Luminumbra::Core::ReadEnvironment("LUMIN_TREE_IMPOSTORS")) &&
            !renderPipeline.tree_impostor_enabled() && !renderPipeline.tree_impostor_evicted() &&
            !renderPipeline.tree_impostor_coverage().refused())
            return "Required tree impostor baking failed. Check the client log for the renderer "
                   "error.";
        return {};
    };

    Luminumbra::Client::WorldPresentationGate entry_presentation_gate;
    Luminumbra::Client::WorldPresentationGate timelapse_presentation_gate;
    Luminumbra::Client::LateWorldNotice late_world_notice;
    std::chrono::steady_clock::time_point late_world_checked_at{};
    std::optional<bool> late_world_diagnostics; // The setting to put back.
    Luminumbra::Client::TimelapseWater timelapse_water;
    std::chrono::steady_clock::time_point entry_presentation_started_at{};
    std::chrono::steady_clock::time_point timelapse_presentation_started_at{};
    bool entry_presentation_started = false;
    bool entry_horizon_prepared = false;
    bool entry_water_prepared = false;
    bool timelapse_mode_prepared = false;
    bool timelapse_presentation_ready = false;
    Luminumbra::Client::TraceEvents trace_events;
    const bool traces_enabled =
        Luminumbra::Core::ReadEnvironment("LUMIN_TRACE_FIELDS").value_or("1") != "0";
    auto finish_world_entry = [&](bool staged_entry = false) {
        entry_presentation_gate = {};
        timelapse_presentation_gate = {};
        late_world_notice = {};
        if (auto* legacy = renderPipeline.legacy_far_compatibility();
            legacy && late_world_diagnostics)
            legacy->set_coverage_diagnostics_enabled(*late_world_diagnostics);
        late_world_diagnostics.reset();
        if (g_uiManager)
            g_uiManager->SetStandingMessage("");
        timelapse_water = {};
        entry_presentation_started = false;
        entry_horizon_prepared = false;
        entry_water_prepared = false;
        timelapse_mode_prepared = false;
        timelapse_presentation_ready = false;
        timelapse_presentation_started_at = {};
        scenario_ready = false;
        release_player_controller();
        g_procgen = {};
        g_procgen.live.load(FoliageDirectory(root_dir) / "scatter_set.json");
        g_app.worldDressing = {};
        g_app.foragers = {};
        g_app.kits.ResetWorld();
        g_app.propDraws.Clear();
        prop_sounds.Attach(nullptr);
        renderPipeline.set_authored_static_draws({});
        trace_events = {};
        renderPipeline.UpdateGroundTraces(trace_events.mirror);
        renderPipeline.SetDecalInstances({});
        const auto& world_type = gameSession->GetMetadata().worldType;
        if (traces_enabled && !world_type.empty() &&
            world_type.find_first_of("/\\:") == std::string::npos &&
            world_type.find("..") == std::string::npos) {
            nlohmann::json ecotope;
            bool missing = false;
            if (Luminumbra::Persistence::ReadSavedJson(
                    root_dir / "worlds/atlas/ecotopes" / (world_type + ".json"),
                    Luminumbra::Persistence::SavedInputLimits::kPresetBytes,
                    ecotope,
                    missing,
                    false) &&
                !missing)
                trace_events.seed(ecotope);
        }
        g_app.weather = {};
        // Thunder and the flash from the previous world must not carry over.
        g_app.audio.Reset(audioManager.get());
        envAudio->ResetAtmosphere();
        renderPipeline.set_lightning_state({});
        g_app.interactions = {};
        g_app.foliage.loaded = false;
        g_app.foliage.columns = {};
        // A real world replaces the  menu-backdrop world; stop the menu-branch from
        // rendering with the (now game-owned) camera/world.
        g_app.menu.menu_backdrop_active = false;
        if (auto* world_system = gameSession->GetWorldSystem()) {
            // Apply to both creation and reload before any entry/streaming work.
            // Explicit capture overrides bind this diagnostic to render identity.
            if (benchmark_v4)
                world_system->debug_set_streaming_radius_cap(
                    scenario_config.benchmark_stream_radius);
            if (!staged_entry) {
                // bake the live waterfall dressing once for this
                // world. Detection is a pure function of the generated world
                // (river course x steep height drop), so it is valid here even
                // before chunks stream in; the sheets +  spray are render-only
                // (never hashed). Covers both the runtime-scenario bypass path and
                // the interactive loading path below.
                renderPipeline.prepare_waterfalls(*world_system);
                LUMINUMBRA_CORE_INFO("Waterfall dressing prepared: {} site(s).",
                                     renderPipeline.waterfall_sites(*world_system).size());
            }
        }

        const bool bypass_loading_ui =
            !staged_entry && (benchmark_v4 || runtime_boot_recorder.enabled() ||
                              (scenario_config.active() && scenario_config.auto_enter_world));
        if (bypass_loading_ui) {
            LUMINUMBRA_CORE_INFO(
                "Runtime scenario mode: preparing world presentation before entry.");
            bool horizon_ready = true;
            if (gameSession->GetWorldSystem() && gameSession->GetPhysicsSystem()) {
                horizon_ready = gameSession->PrepareInitialSimulation(
                    scenario_config.horizon_radius, scenario_config.collision_radius);
            }
            if (!horizon_ready) {
                refuse_world_entry("Surface preparation exceeds the supported work budget.", false);
                return;
            }
            entry_horizon_prepared = true;
        }

        // Hide the main menu UI
        if (g_uiManager && g_uiManager->GetContext()) {
            for (int i = 0; i < g_uiManager->GetContext()->GetNumDocuments(); ++i) {
                if (auto* doc = g_uiManager->GetContext()->GetDocument(i)) {
                    doc->Hide();
                }
            }
            if (Rml::Element* focused_element = g_uiManager->GetContext()->GetFocusElement()) {
                focused_element->Blur();
            }
        }

        // Staged entry already owns the loading state and its input routing.
        if (!staged_entry)
            SetGameState(window, gameStateManager, GameState::WORLD_LOADING);

        // 3. Get the list of chunks to generate and start the visualizer
        if (bypass_loading_ui || runtime_boot_recorder.enabled()) {
            g_app.loading.initial_chunks_to_load.clear();
        } else {
            g_app.loading.initial_chunks_to_load = gameSession->TakeInitialChunkLoadList();
        }

        g_app.loading.generation_dispatch_index = 0;
        if (g_loading_visualizer && !staged_entry) {
            g_loading_visualizer->BeginVisualization(g_app.loading.initial_chunks_to_load);
        }
    };

    std::string benchmark_created_world_id;
    std::string benchmark_saved_world_digest;
    // Region freezes keep reading durable authority after the load callback returns.
    std::unique_ptr<Measurement::VerifiedSaveSnapshot> benchmark_loaded_snapshot;
    auto build_world_preset = [&](const std::string& name,
                                  const std::string& worldType,
                                  const std::vector<Luminumbra::Client::WorldGenParam>& params) {
        // If the customize form changed any param from the base preset, build a resolved preset
        // (base + only the real deltas) and hand it to CreateWorld, which embeds it in THIS world's
        // own save dir. No global custom files, no collisions, no dangling references. If nothing
        // changed, customPtr stays null and the curated base preset is used unchanged.
        std::string customPresetJson;
        if (!params.empty()) {
            try {
                const std::filesystem::path base_path = std::filesystem::path(root_path_str) /
                                                        "worlds" / "atlas" / "presets" /
                                                        (worldType + ".json");
                nlohmann::json base;
                bool missing = false;
                if (Luminumbra::Persistence::ReadSavedJson(
                        base_path,
                        Luminumbra::Persistence::SavedInputLimits::kPresetBytes,
                        base,
                        missing,
                        false) &&
                    !missing) {
                    //  the form carries semantic-knob entries
                    // ("knob.<id>"/type "knob") alongside any advanced raw
                    // overrides. If knobs are present, resolve through the engine
                    // KnobLayer (knobs -> response curves, then overlay the sparse
                    // override diff) and persist BOTH layers for exact reopen;
                    // otherwise keep the legacy raw-override-only path.
                    bool hasKnobs = false;
                    for (const auto& p : params)
                        if (p.type == "knob" || p.path.rfind("knob.", 0) == 0) {
                            hasKnobs = true;
                            break;
                        }
                    if (hasKnobs) {
                        Luminumbra::Client::KnobPresetResult kr =
                            Luminumbra::Client::BuildKnobResolvedPreset(base, params);
                        if (kr.changed) {
                            kr.json["name"] = name;
                            customPresetJson = kr.json.dump(2);
                            LUMINUMBRA_CORE_INFO("World knob layer: {} knob(s), {} override(s)",
                                                 kr.knob_count,
                                                 kr.override_count);
                        }
                    } else {
                        Luminumbra::Client::CustomPresetResult merged =
                            Luminumbra::Client::BuildCustomPreset(base, params);
                        if (merged.changed) {
                            merged.json["name"] = name;
                            customPresetJson = merged.json.dump(2);
                            LUMINUMBRA_CORE_INFO(
                                "World customized: {} override(s) applied, {} skipped",
                                merged.applied,
                                merged.skipped);
                        }
                    }
                }
            } catch (const std::exception& e) {
                LUMINUMBRA_CORE_ERROR(
                    "Custom preset build failed ({}); using base preset '{}'", e.what(), worldType);
            }
        }

        if (scenario_config.preset_json_override) {
            customPresetJson = *scenario_config.preset_json_override;
        }
        return customPresetJson;
    };

    auto start_world_creation = [&](const std::string& name,
                                    const std::string& seed,
                                    const std::string& worldType,
                                    const std::vector<Luminumbra::Client::WorldGenParam>& params) {
        const Luminumbra::Client::Attribution::PhaseScope callback_phase(
            Luminumbra::Client::Attribution::Phase::WorldCreateCallback);
        entry_world_revision = gameSession->WorldRevision();
        const auto customPresetJson = build_world_preset(name, worldType, params);
        const auto* customPtr = customPresetJson.empty() && !scenario_config.preset_json_override
                                    ? nullptr
                                    : &customPresetJson;
        const auto asset_error = game_content_error();
        if (!asset_error.empty()) {
            refuse_world_entry(asset_error, false);
            return;
        }
        wait_for_world_entry_readers();
        const bool created = gameSession->CreateWorld(
            name,
            seed,
            worldType,
            customPtr,
            scene_preset_hash.empty() ? Luminumbra::world::TerrainPresetUse::NewWorld
                                      : Luminumbra::world::TerrainPresetUse::Historical,
            scene_preset_hash);
        finish_world_replacement();
        if (!created) {
            refuse_world_entry("Could not create this world. Check the save location and preset.");
            return;
        }
        const bool opened =
            scenario_config.restores_session_directory()
                ? gameSession->LoadWorldStateFrom(scenario_config.persistence_session_dir)
                : gameSession->LoadWorldState();
        if (!opened) {
            refuse_world_entry("Could not restore saved world state.");
            return;
        }
        if (benchmark_v4)
            benchmark_created_world_id = gameSession->GetMetadata().worldId;
        finish_world_entry();
    };

    auto start_world_load = [&](const std::string& id) {
        const Luminumbra::Client::Attribution::PhaseScope callback_phase(
            Luminumbra::Client::Attribution::Phase::WorldLoadCallback);
        try {
            Measurement::require_workload_world_load(benchmark_v4, id, benchmark_created_world_id);
        } catch (const std::exception& error) {
            refuse_world_entry(error.what(), false);
            return;
        }
        entry_world_revision = gameSession->WorldRevision();
        const auto asset_error = game_content_error();
        if (!asset_error.empty()) {
            refuse_world_entry(asset_error, false);
            return;
        }
        std::unique_ptr<Measurement::VerifiedSaveSnapshot> snapshot;
        if (benchmark_v4) {
            try {
                snapshot = std::make_unique<Measurement::VerifiedSaveSnapshot>(
                    gameSession->GetWorldSaveDir(), benchmark_saved_world_digest, id);
            } catch (const std::exception& error) {
                refuse_world_entry(error.what(), false);
                return;
            }
        }
        // Verify the snapshot before waiting for readers or changing the current world.
        wait_for_world_entry_readers();
        const bool loaded = snapshot ? gameSession->LoadWorldFrom(id, snapshot->root())
                                     : gameSession->LoadWorld(id);
        finish_world_replacement();
        if (!loaded) {
            refuse_world_entry("Could not load this world.");
            return;
        }
        // Keep the verified directory alive for later region freezes. Replace it only after
        // the new session has loaded successfully; refusal retains the previous authority.
        benchmark_loaded_snapshot = std::move(snapshot);
        // LoadWorld restores saved authority before this shared entry path starts generation.
        finish_world_entry();
    };

    Luminumbra::Persistence::CreatedWorldArtifacts entry_artifacts;
    std::string entry_preset;
    std::unique_ptr<Measurement::VerifiedSaveSnapshot> entry_load_snapshot;
    std::shared_ptr<Luminumbra::world::GameSession::WorldPreparation> entry_prepared_world;
    std::stop_source entry_stop;
    Luminumbra::Client::WorldEntryPreparation entry_preparation(gameSession);
    Luminumbra::JobHandle entry_cpu_job;
    std::optional<Luminumbra::Rendering::WaterfallPass::PreparedGeometry> entry_geometry;
    std::string entry_worker_error;
    bool entry_validation_started = false;
    bool entry_validation_complete = false;
    bool entry_restore_started = false;
    bool entry_worker_started = false;
    bool entry_adoption_started = false;
    std::chrono::steady_clock::time_point entry_stage_started{};
    double entry_stage_main_ms = 0.0;

    if (g_uiManager) {
        g_uiManager->SetNavigationAwayCallback([&] { world_entry.cancel_input(true); });
        //  startup invariant — every semantic-knob spline endpoint
        // must lie within its mapped param's declared range (and splines be
        // monotone with neutral==default). A violation is a programming error in
        // the knob map, so fail loud at boot rather than ship a knob that drives a
        // param out of range.
        {
            std::vector<std::string> knob_errors;
            if (!Luminumbra::world::ValidateKnobEndpoints(knob_errors)) {
                for (const std::string& e : knob_errors)
                    LUMINUMBRA_CORE_ERROR("KnobLayer invariant violated: {}", e);
                throw std::runtime_error("KnobLayer endpoint validation failed (see log)");
            }
        }
        g_uiManager->SetWorldCreationCallback(
            [&](const std::string& name,
                const std::string& seed,
                const std::string& type,
                const std::vector<Luminumbra::Client::WorldGenParam>& params) {
                const Luminumbra::Client::Attribution::PhaseScope callback_phase(
                    Luminumbra::Client::Attribution::Phase::WorldCreateCallback);
                world_entry.request(EntryRequest{
                    .create = true,
                    .name = name,
                    .seed = seed,
                    .world_type = type,
                    .params = params,
                    .id = {},
                    .wildfire = g_uiManager->GetWorldCreationPreviewState().wildfire,
                    .survival = g_uiManager->GetWorldCreationPreviewState().survival,
                    .players_hurt = g_uiManager->GetWorldCreationPreviewState().players_hurt,
                    .hunters_attack = g_uiManager->GetWorldCreationPreviewState().hunters_attack});
            });
        g_uiManager->SetCharacterChoice(
            [&] {
                const auto& race = g_app.hud.game->playerRace;
                return Luminumbra::Client::UI::CharacterOptions{race.Startable(), race.chosen()};
            },
            [&](const std::string& id) {
                auto& race = g_app.hud.game->playerRace;
                std::string error;
                if (race.Pick(id, Luminumbra::Client::PlayerRace::ChoiceFile(), error))
                    return true;
                // Not kept on this machine, but this run still begins as the choice.
                LUMINUMBRA_CORE_WARN("{}", error);
                return race.TryChoose(id);
            });
        g_uiManager->SetServerBrowser(
            [&]() -> Luminumbra::Net::ServerBrowser& { return serverBrowser; },
            [&] {
                return Luminumbra::Client::ClientDiscoveryIdentity(
                    gameSession->SystemConfigIdentity(Luminumbra::world::WorldCalendar{}));
            });
        g_uiManager->SetLoadWorldCallback([&](const std::string& id) {
            const Luminumbra::Client::Attribution::PhaseScope callback_phase(
                Luminumbra::Client::Attribution::Phase::WorldLoadCallback);
            world_entry.request(EntryRequest{
                .create = false, .name = {}, .seed = {}, .world_type = {}, .params = {}, .id = id});
        });
        g_uiManager->SetSavedWorldList([save_root = gameSession->GetSaveRootPath(),
                                        root_path_str](const std::stop_token& stop) {
            return Luminumbra::Persistence::EnumerateSavedWorlds(save_root, root_path_str, stop);
        });
        // Seed the create-world customize form from a preset: read generation_params.<path>.
        g_uiManager->SetWorldParamGetter([root_path_str](const std::string& worldType,
                                                         const std::string& path) -> std::string {
            try {
                const std::filesystem::path pf = std::filesystem::path(root_path_str) / "worlds" /
                                                 "atlas" / "presets" / (worldType + ".json");
                nlohmann::json j;
                bool missing = false;
                if (!Luminumbra::Persistence::ReadSavedJson(
                        pf,
                        Luminumbra::Persistence::SavedInputLimits::kPresetBytes,
                        j,
                        missing,
                        false) ||
                    missing)
                    return "";
                j = Luminumbra::world::ResolveTerrainPresetDefaults(j);
                //  seed a semantic knob from the preset's persisted
                // knob layer (path "knob.<id>"). Curated presets carry none -> "" ->
                // the knob stays NEUTRAL (0.5), never inverse-lerped.
                if (path.rfind("knob.", 0) == 0) {
                    const std::string id = path.substr(5);
                    const auto klp =
                        nlohmann::json::json_pointer("/generation_params/knob_layer/knobs");
                    if (j.contains(klp) && j.at(klp).is_object() && j.at(klp).contains(id) &&
                        j.at(klp).at(id).is_number()) {
                        std::ostringstream os;
                        os << j.at(klp).at(id).get<double>();
                        return os.str();
                    }
                    return "";
                }
                // "biomes" toggle reflects whether the preset sets a biome table.
                if (path == "biomes.enabled") {
                    const nlohmann::json::json_pointer tjp("/generation_params/biomes/table");
                    const bool on = j.contains(tjp) && j.at(tjp).is_string() &&
                                    !j.at(tjp).get<std::string>().empty();
                    return on ? "true" : "false";
                }
                std::string ptr = "/generation_params/";
                for (char ch : path)
                    ptr += (ch == '.') ? '/' : ch;
                const nlohmann::json::json_pointer jp(ptr);
                if (!j.contains(jp))
                    return "";
                const nlohmann::json& v = j[jp];
                if (v.is_boolean())
                    return v.get<bool>() ? "true" : "false";
                if (v.is_number_integer())
                    return std::to_string(v.get<long long>());
                if (v.is_number()) {
                    std::ostringstream os;
                    os << v.get<double>();
                    return os.str();
                }
                if (v.is_string())
                    return v.get<std::string>();
                return "";
            } catch (...) {
                return "";
            }
        });
        // Save the current customize-form config as a reusable, named USER preset
        // (worlds/atlas/presets/user_<slug>.json). Worlds created from it still embed their own
        // resolved params, so the saved file is a starting template, not a load-bearing dependency.
        g_uiManager->SetWorldPresetSaver(
            [root_dir](const std::string& displayName,
                       const std::string& baseType,
                       const std::vector<Luminumbra::Client::WorldGenParam>& params,
                       bool overwrite_confirmed) -> std::string {
                if (displayName.size() > Luminumbra::Persistence::SavedInputLimits::kPresetBytes)
                    return "";
                try {
                    const std::filesystem::path presets_dir =
                        root_dir / "worlds" / "atlas" / "presets";
                    nlohmann::json base;
                    bool missing = false;
                    // ReadSavedJson releases the base handle before replacement on Windows.
                    if (!Luminumbra::Persistence::ReadSavedJson(
                            presets_dir / (baseType + ".json"),
                            Luminumbra::Persistence::SavedInputLimits::kPresetBytes,
                            base,
                            missing,
                            false) ||
                        missing)
                        return "";
                    //  persist BOTH the knob layer (knob vector +
                    // baseline + override diff) AND the resolved params, so reloading
                    // the saved user preset restores the exact knob positions. Falls
                    // back to the raw-override-only path when no knobs are present.
                    bool hasKnobs = false;
                    for (const auto& p : params)
                        if (p.type == "knob" || p.path.rfind("knob.", 0) == 0) {
                            hasKnobs = true;
                            break;
                        }
                    nlohmann::json saved;
                    if (hasKnobs) {
                        saved = Luminumbra::Client::BuildKnobResolvedPreset(base, params).json;
                    } else {
                        saved = Luminumbra::Client::BuildCustomPreset(base, params).json;
                    }
                    const std::string worldType = "user_" + UserPresetSlug(displayName);
                    saved["name"] = displayName.empty() ? std::string("Custom") : displayName;
                    const auto destination = presets_dir / (worldType + ".json");
                    std::string bytes;
                    if (!Luminumbra::Persistence::BoundedJsonDump(
                            saved,
                            Luminumbra::Persistence::SavedInputLimits::kPresetBytes,
                            bytes,
                            2,
                            false))
                        return "";
                    using Writer = Luminumbra::Persistence::WorldSaveService;
                    const bool published = overwrite_confirmed
                                               ? Writer::write_file_durably(destination, bytes)
                                               : Writer::create_file_durably(destination, bytes);
                    if (!published)
                        return "";
                    LUMINUMBRA_CORE_INFO("Saved user world preset: {}", worldType);
                    return worldType;
                } catch (const std::exception& e) {
                    LUMINUMBRA_CORE_ERROR("Save preset failed: {}", e.what());
                    return "";
                }
            });
        // Enumerate saved user presets (user_*.json) so create-world can offer them as chips.
        g_uiManager->SetWorldPresetList([root_dir]()
                                            -> std::vector<std::pair<std::string, std::string>> {
            std::vector<std::pair<std::string, std::string>> out;
            const auto report_name_failure = [] {
                // At most one diagnostic across all presets and UI refreshes.
                static std::atomic_flag reported{};
                if (!reported.test_and_set(std::memory_order_relaxed))
                    LUMINUMBRA_CORE_WARN("Cannot read user preset name; using filename");
            };
            try {
                const std::filesystem::path presets_dir = root_dir / "worlds" / "atlas" / "presets";
                if (!std::filesystem::exists(presets_dir))
                    return out;
                for (const auto& entry : std::filesystem::directory_iterator(presets_dir)) {
                    if (entry.path().extension() != ".json")
                        continue;
                    const std::string stem = entry.path().stem().string();
                    if (stem.rfind("user_", 0) != 0)
                        continue;
                    std::string name = stem;
                    try {
                        nlohmann::json j;
                        bool missing = false;
                        if (Luminumbra::Persistence::ReadSavedJson(
                                entry.path(),
                                Luminumbra::Persistence::SavedInputLimits::kPresetBytes,
                                j,
                                missing,
                                false) &&
                            !missing) {
                            name = j.value("name", stem);
                        } else {
                            report_name_failure();
                        }
                    } catch (...) {
                        report_name_failure();
                    }
                    out.emplace_back(name, stem);
                }
            } catch (...) {
                // At most one diagnostic even if the menu repeatedly refreshes the list.
                static std::atomic_flag reported{};
                if (!reported.test_and_set(std::memory_order_relaxed))
                    LUMINUMBRA_CORE_WARN("Cannot enumerate user presets; list may be incomplete");
            }
            return out;
        });
        // Collision check: does saving under this display name target an existing user preset?
        // The saver also enforces no replacement unless the UI supplies explicit consent.
        g_uiManager->SetWorldPresetExists([root_dir](const std::string& displayName) -> bool {
            try {
                const std::filesystem::path pf = root_dir / "worlds" / "atlas" / "presets" /
                                                 ("user_" + UserPresetSlug(displayName) + ".json");
                return std::filesystem::exists(pf);
            } catch (...) {
                return false;
            }
        });
        // Delete a saved user preset by its world-type id (user_<slug>). Guards against deleting
        // anything that isn't a user preset.
        g_uiManager->SetWorldPresetDeleter([root_dir](const std::string& worldType) -> bool {
            try {
                if (worldType.rfind("user_", 0) != 0)
                    return false;
                const std::filesystem::path pf =
                    root_dir / "worlds" / "atlas" / "presets" / (worldType + ".json");
                std::error_code ec;
                const bool existed = std::filesystem::exists(pf, ec);
                if (ec)
                    return false;
                const bool removed =
                    Luminumbra::Persistence::WorldSaveService::remove_file_and_staging(pf);
                if (removed)
                    LUMINUMBRA_CORE_INFO("Deleted user world preset: {}", worldType);
                return existed && removed;
            } catch (...) {
                return false;
            }
        });
        // Rename a saved user preset: rewrite its "name" field and move it to the new slug-derived
        // id (user_<newslug>.json), removing the old file. Returns the new world-type id, "" on
        // fail.
        g_uiManager->SetWorldPresetRenamer(
            [root_dir](const std::string& worldType,
                       const std::string& newDisplayName) -> std::string {
                try {
                    if (worldType.rfind("user_", 0) != 0)
                        return "";
                    const std::filesystem::path dir = root_dir / "worlds" / "atlas" / "presets";
                    const std::filesystem::path src = dir / (worldType + ".json");
                    const std::string newType = "user_" + UserPresetSlug(newDisplayName);
                    const std::filesystem::path dst = dir / (newType + ".json");
                    if (!Luminumbra::Client::RenameUserPreset(src, dst, newDisplayName)) {
                        LUMINUMBRA_CORE_ERROR("Could not rename user preset {}", worldType);
                        return "";
                    }
                    LUMINUMBRA_CORE_INFO("Renamed user preset {} -> {}", worldType, newType);
                    return newType;
                } catch (const std::exception& e) {
                    LUMINUMBRA_CORE_ERROR("Rename preset failed: {}", e.what());
                    return "";
                }
            });
        // Wire the RML Settings screen (settings.rml) to the SystemConfig user settings.
        // Live-apply mirrors the  ImGui panel; Save persists the per-user overlay.
        Luminumbra::Client::SettingsBridge sb;
        sb.TexturePoolText = [&](bool overlay) {
            if (overlay && !resolved_graphics.values.texture_overlay)
                return std::string{};
            return renderPipeline.texture_pool_meter().text();
        };
        sb.GetGraphics = [&] {
            auto display = graphics_state.Display();
            display.effective.frame_pacing = {.vsync = g_systemConfig.user().vsync,
                                              .frame_cap = g_systemConfig.user().frame_cap};
            // The renderer turns froxels off when their compute programs cannot run.
            if (renderPipeline.volumetric_quality() < display.effective.values.volumetric_quality) {
                display.effective.values.volumetric_quality = renderPipeline.volumetric_quality();
                display.rows["volumetric_quality"].reason = "Unavailable on this graphics driver.";
            }
            if (display.effective.values.live_menu_preview && g_app.menu.live_background_skipped)
                display.rows["live_menu_preview"].reason = "Shows the next time the game starts.";
            if (const auto message = Luminumbra::Client::FarWorldSettingMessage(
                    renderPipeline.far_world_reporting_state().selection);
                !message.empty())
                display.rows["far_terrain_radius_m"].reason = message;
            if (lighting_from_command_line)
                display.rows["lighting"] = {.locked = true, .reason = "Set by the command line."};
            else if (const auto message = Luminumbra::Client::LightingSettingMessage(
                         renderPipeline.resolve_lighting().report.tier);
                     !message.empty())
                display.rows["lighting"].reason = message;
            if (look_from_command_line)
                display.rows["look"] = {.locked = true, .reason = "Set by the command line."};
            const auto& recovery = g_systemConfig.settings_load_report().recovery_reason;
            if (!recovery.empty())
                display.status += " | Settings recovery: " + recovery + "; original file preserved";
            if (g_app.hardwareInfo) {
                display.hardware =
                    Luminumbra::Client::GraphicsHardwareSummary(g_app.hardwareInfo->inputs) +
                    " | Recommended: " +
                    std::string(luminumbra::core::GraphicsPresetDisplayName(
                        g_app.hardwareInfo->recommendation.preset));
            }
            return display;
        };
        sb.EditGraphics = [&](const Luminumbra::Client::GraphicsEdit& edit) {
            if (edit.kind == Luminumbra::Client::GraphicsEditKind::DetectApply) {
                g_app.hardwareInfo = Luminumbra::Client::DetectHardwareInfo(window);
                graphics_state.Stage(edit, g_app.hardwareInfo->inputs);
            } else {
                graphics_state.Stage(edit);
            }
        };
        sb.SaveGraphics = [&] {
            graphics_state.ScheduleSave(glfwGetTime());
        };
        sb.GraphicsCheckpoint = [&, saved = graphics_state.Settings()](bool restore) mutable {
            if (restore)
                graphics_state.Restore(saved);
            else
                saved = graphics_state.Pending().value_or(graphics_state.Settings());
        };
        sb.ControlsCheckpoint = [&, saved = g_systemConfig.user().keybinds](bool restore) mutable {
            if (restore) {
                g_systemConfig.user().keybinds = saved;
                if (g_localPlayer)
                    g_localPlayer->Host().ApplyKeyBindings(g_systemConfig);
                developerConsole.Bindings().Validate();
            } else
                saved = g_systemConfig.user().keybinds;
        };
        sb.ResetControls = [&] {
            auto& keys = g_systemConfig.user().keybinds;
            for (const auto& id : g_uiManager->Screens().Find("settings.rml")->elements)
                if (id.starts_with("kb_"))
                    keys.erase(id.substr(3));
            if (g_localPlayer)
                g_localPlayer->Host().ApplyKeyBindings(g_systemConfig);
            developerConsole.Bindings().Validate();
        };
        sb.GetThemeId = [&] {
            return g_systemConfig.user().theme_id;
        };
        sb.SetThemeId = [&](const std::string& id) {
            g_systemConfig.user().theme_id = id;
        };
        sb.GetReducedMotion = [&] {
            return g_systemConfig.user().reduced_motion;
        };
        sb.SetReducedMotion = [&](bool value) {
            g_systemConfig.user().reduced_motion = value;
        };
        sb.GetTextScale = [&] {
            return inputSettings.text_scale;
        };
        sb.SetTextScale = [&](float value) {
            g_systemConfig.user().text_scale = value;
            RefreshInputSettings(window);
            g_systemConfig.user().text_scale = inputSettings.text_scale;
        };
        sb.GetContrast = [&] {
            return g_systemConfig.user().high_contrast;
        };
        sb.SetContrast = [&](bool value) {
            g_systemConfig.user().high_contrast = value;
        };
        sb.GetResolution = [&] {
            return g_systemConfig.user().resolution;
        };
        sb.SetResolution = [&](const std::string& v) {
            g_systemConfig.user().resolution = v;
        };
        sb.GetWindowMode = [&] {
            return g_systemConfig.user().window_mode;
        };
        sb.SetWindowMode = [&](const std::string& v) {
            g_systemConfig.user().window_mode = v;
        };
        sb.GetPerfHud = [&] {
            return developerConsole.Widgets().Visible("perf.hud");
        };
        sb.SetPerfHud = [&](bool value) {
            developerConsole.Widgets().SetVisible("perf.hud", value);
        };
        sb.OpenDeveloperConsole = [&] {
            if (DeveloperUiAllowed(g_app)) {
                developerConsole.SetOpen(true);
                RefreshInputOwnership(window);
            }
        };
        sb.GetDeveloperHelp = [&] {
            return developerConsole.HelpText();
        };
        sb.GetVSync = [&] {
            return g_systemConfig.user().vsync;
        };
        sb.SetVSync = [&](bool v) {
            g_systemConfig.user().vsync = v;
        };
        sb.FramePacingOverridden = [&] {
            return pacing_overrides.benchmark_active || pacing_overrides.scenario_active ||
                   pacing_overrides.profiling_active;
        };
        sb.GetFrameCap = [&] {
            return g_systemConfig.user().frame_cap;
        };
        sb.SetFrameCap = [&](int cap) {
            if (luminumbra::core::IsValidFrameCap(cap))
                g_systemConfig.user().frame_cap = cap;
        };
        sb.GetFov = [&] {
            return g_systemConfig.user().fov;
        };
        sb.SetFov = [&](float v) {
            g_systemConfig.user().fov = v;
            if (g_camera)
                g_camera->Zoom = v;
        };
        sb.GetMouseSensitivity = [&] {
            return inputSettings.sensitivity;
        };
        sb.SetMouseSensitivity = [&](float v) {
            g_systemConfig.user().mouse_sensitivity = v;
            RefreshInputSettings(window);
            g_systemConfig.user().mouse_sensitivity = inputSettings.sensitivity;
        };
        sb.GetUiScale = [&] {
            return inputSettings.ui_scale;
        };
        sb.SetUiScale = [&](float v) {
            g_systemConfig.user().ui_scale = v;
            RefreshInputSettings(window);
            g_systemConfig.user().ui_scale = inputSettings.ui_scale;
        };
        sb.hud = &g_systemConfig.user().hud;
        // The performance overlay keeps its one existing on/off switch.
        g_uiManager->Documents().Hud().BindVisibility("perf.hud", sb.GetPerfHud, sb.SetPerfHud);
        sb.GetAudioMaster = [&] {
            return g_systemConfig.user().audio_master;
        };
        sb.SetAudioMaster = [&](float v) {
            g_systemConfig.user().audio_master = v;
            if (audioManager)
                audioManager->SetMasterVolume(v);
        };
        sb.GetAudioSfx = [&] {
            return g_systemConfig.user().audio_sfx;
        };
        sb.SetAudioSfx = [&](float v) {
            g_systemConfig.user().audio_sfx = v;
            if (audioManager)
                audioManager->SetSfxVolume(v); // applied live to the sfx bus
        };
        sb.GetAudioMusic = [&] {
            return g_systemConfig.user().audio_music;
        };
        sb.SetAudioMusic = [&](float v) {
            g_systemConfig.user().audio_music = v;
            if (audioManager)
                audioManager->SetMusicVolume(v); // applied live to the music bus
        };
        sb.fields["setting_audio_output"] = {
            .read = [&](const std::string&) -> Luminumbra::Client::UI::Value {
                return g_systemConfig.user().audio_listening;
            },
            .write =
                [&](const std::string&, const Luminumbra::Client::UI::Value& next) {
                    const auto& listening = std::get<std::string>(next);
                    g_systemConfig.user().audio_listening = listening;
                    if (audioManager)
                        audioManager->SetListening(listening);
                },
            .unavailable = [&](const std::string&) -> std::string {
                return audioManager && !audioManager->HasHeadphoneMode()
                           ? "Headphone sound is not available"
                           : "";
            }};
        sb.fields["setting_audio_preset"] = {
            .read = [&](const std::string&) -> Luminumbra::Client::UI::Value {
                return g_systemConfig.user().audio_preset;
            },
            .write =
                [&](const std::string&, const Luminumbra::Client::UI::Value& next) {
                    const auto& preset = std::get<std::string>(next);
                    g_systemConfig.user().audio_preset = preset;
                    if (audioManager)
                        audioManager->SetSoundPreset(preset);
                },
            .unavailable = {}};
        // Controls: resolve the current binding label, and begin capturing the next key press
        // as a rebind (the existing key_callback applies it into user.keybinds[action]).
        sb.GetKeybind = [&](const std::string& action) -> std::string {
            for (const auto& def : Luminumbra::Client::kInputActionDefs) {
                if (action == def.name)
                    return KeyDisplayLabel(g_systemConfig.keybind(def.name, def.default_key));
            }
            return "";
        };
        sb.GetKeybindStatus = [&]() -> std::string {
            if (!g_app.hud.rebindStatus.empty())
                return g_app.hud.rebindStatus;
            return Luminumbra::Client::DescribeBindingConflicts(
                [&](const auto& def) { return g_systemConfig.keybind(def.name, def.default_key); });
        };
        sb.BeginRebind = [&](const std::string& action) {
            g_app.hud.rebindStatus.clear();
            for (std::size_t i = 0; i < Luminumbra::Client::kInputActionDefs.size(); ++i) {
                if (action == Luminumbra::Client::kInputActionDefs[i].name) {
                    g_app.hud.rebindCaptureAction = static_cast<int>(i);
                    return;
                }
            }
        };
        sb.Save = [&] {
            return developerConsole.SavePreferences();
        };
        Luminumbra::Client::App::WirePlayerChoices(
            sb,
            {.app = g_app,
             .config = g_systemConfig,
             .pad = gamepadInput,
             .apply =
                 [&] {
                     if (g_localPlayer)
                         g_localPlayer->Host().ApplyKeyBindings(g_systemConfig);
                     RefreshInputSettings(window);
                 },
             .set_color_vision = [&](const std::string& id) { g_uiManager->SetColorVision(id); },
             .set_language =
                 [&](const std::string& tag) {
                     g_uiManager->SetLanguage(tag);
                 }});
        g_uiManager->SetColorVision(g_systemConfig.user().color_vision);
        g_uiManager->SetLanguage(g_systemConfig.user().language);
        g_uiManager->SetSettingsBridge(std::move(sb));
        g_app.hud.game->containerScreen.Bind(*g_uiManager);
        // Pause document actions and keyboard/controller Back share the same transition.
        g_uiManager->Actions().Register(
            Luminumbra::Client::GameUi::kPause, [&](const std::string& act) {
                if (act == "resume") {
                    SetGamePaused(window, false);
                } else if (act == "quit" && gameSession.visiting()) {
                    // The host keeps the world. update_visit shows the menu.
                    together->Leave();
                    SetGamePaused(window, false);
                } else if (act == "quit") {
                    if (!session_persistence_allowed())
                        return;
                    if (g_camera)
                        gameSession->SetSpawnPoint(g_localPlayer
                                                       ? g_localPlayer->Host().SavedSpawnAnchor()
                                                       : g_camera->Position);
                    // Complete accepted cache writes without dismantling the live world.
                    renderPipeline.wait_for_accepted_far_tile_writes();
                    if (!gameSession->SaveWorld()) {
                        if (g_uiManager)
                            g_uiManager->ShowMessage(
                                "Could not save this world. Check available disk "
                                "space and permissions before leaving.");
                        return;
                    }
                    prepare_world_entry();
                    release_player_controller();
                    SetGamePaused(window, false);
                    SetGameState(window, gameStateManager, GameState::MAIN_MENU);
                    if (g_uiManager)
                        g_uiManager->RequestLoadDocument("main_menu.rml");
                }
            });
    }

    const bool worldgenGraphAtBoot = HasCommandLineFlag(argc, argv, "--worldgen-graph");
    double observedFrameSeconds = 0.0;
    // Explicit registrations and current-service callbacks; no player/world pointers retained.
    namespace Developer = Luminumbra::Client::Debug;
    auto& inspectors = developerConsole.Inspectors();
    const Developer::GpuInspector gpuInspector(inspectors);
    std::optional<Developer::BundleMode> pendingBundle;
    std::optional<Developer::GpuInspection> gpuInspection;
    std::optional<luminumbra::core::InspectorPanelSnapshot> hudInspection;
    const auto perfHudInspector = Developer::RegisterPerfHudInspector(inspectors);
    std::uint64_t inspectorFrame = 0;
    std::vector<std::string> developerShaderReloads;
    Developer::DeveloperHost developerHost;
    const auto overlayPath = luminumbra::core::SystemConfig::DefaultUserOverlayPath();
    if (Luminumbra::Filesystem::IsAbsolutePath(overlayPath)) {
        developerHost.queue_bundle = [&](Developer::BundleMode mode) {
            if (pendingBundle)
                return Developer::CommandResult{false, "Capture already queued"};
            pendingBundle = mode;
            return Developer::CommandResult{true, "Local capture queued for next frame"};
        };
        const auto historyPath = overlayPath.parent_path() / "console-history.txt";
        developerHost.load_history = [historyPath](std::string& bytes) {
            const Luminumbra::Persistence::SavedInputFile file(historyPath);
            return file.missing() || file.read(bytes, Developer::DeveloperHistory::kFileLimit);
        };
        developerHost.save_history = [historyPath](const std::string& bytes) {
            return Luminumbra::Persistence::WorldSaveService::write_file_durably(historyPath,
                                                                                 bytes);
        };
    }
    developerHost.renderer_available = [&] {
        const bool available = gameStateManager.GetCurrentState() == GameState::IN_GAME &&
                               g_app.capture.timelapse_frames == 0;
        return Developer::Availability{available,
                                       available ? "" : "Renderer tools require ordinary play"};
    };
    developerHost.shader_names = [&] {
        std::vector<std::string> names{"all"};
        renderPipeline.enumerate_shaders(
            [&](const char* name, Luminumbra::Rendering::Shader* shader) {
                if (shader)
                    names.emplace_back(name);
            });
        return names;
    };
    developerHost.execute = [&](const std::string& name, const Developer::CommandArguments& args) {
        if (name == "shader reload") {
            if (developerShaderReloads.size() >= 128)
                return Developer::CommandResult{false, "Shader request queue full"};
            developerShaderReloads.push_back(args.empty() ? "all" : std::get<std::string>(args[0]));
        } else if (name == "shader watch")
            g_app.overlay.shader_auto_reload = std::get<bool>(args[0]);
        else if (name == "render debug") {
            const std::vector<std::string> modes{
                "off", "albedo", "normal", "depth", "material", "position"};
            g_app.overlay.debug_view_mode = static_cast<int>(
                std::find(modes.begin(), modes.end(), std::get<std::string>(args[0])) -
                modes.begin());
            Luminumbra::Rendering::DebugViewPass::controls().view =
                Luminumbra::Rendering::DebugViewPass::None;
        } else if (name == "render debug-cycle")
            Luminumbra::Rendering::DebugViewPass::cycle_mode(g_app.overlay.debug_view_mode);
        else if (name == "player noclip") {
            if (gameStateManager.GetCurrentState() != GameState::IN_GAME || !g_localPlayer)
                return Developer::CommandResult{false, "Requires a current player"};
            if (gameSession.visiting())
                return Developer::CommandResult{false, "The host moves the players"};
            if (!g_localPlayer->Host().ToggleNoclip())
                return Developer::CommandResult{
                    false, "There is no room to stand here. Move to open space and try again."};
        } else if (name == "player hearth") {
            const auto* world = gameSession ? gameSession->GetWorldSystem() : nullptr;
            if (gameStateManager.GetCurrentState() != GameState::IN_GAME || !g_localPlayer ||
                !world || !g_camera)
                return Developer::CommandResult{false, "Requires a current player"};
            const float sky_open = args.empty() ? 1.0f : std::get<float>(args[0]);
            return PlaceHearthAhead(
                *gameSession, *world, g_localPlayer->Host().GetPosition(), *g_camera, sky_open);
        } else if (name == "render wireframe")
            g_app.overlay.wireframe_mode = std::get<bool>(args[0]);
        else if (name == "render wireframe-toggle")
            g_app.overlay.wireframe_mode = !g_app.overlay.wireframe_mode;
        else if (name == "render lod-crossfade-all") {
            g_systemConfig.user().lod_crossfade_all = std::get<bool>(args[0]);
            renderPipeline.set_lod_crossfade_all(g_systemConfig.user().lod_crossfade_all);
        } else if (name == "time scale")
            g_app.capture.timeScale = std::get<float>(args[0]);
        else if (name == "time slower")
            g_app.capture.timeScale =
                g_app.capture.timeScale <= 0.125f ? 0.0f : g_app.capture.timeScale * 0.5f;
        else if (name == "time faster")
            g_app.capture.timeScale = g_app.capture.timeScale < 0.125f
                                          ? 0.125f
                                          : std::min(g_app.capture.timeScale * 2.0f, 16.0f);
        else if (name == "time reset")
            g_app.capture.timeScale = 1.0f;
        else
            return Developer::CommandResult{false, "Client operation unavailable"};
        return Developer::CommandResult{};
    };
    developerHost.save = [&] {
        // Explicit saves flush graphics before capturing developer preferences and writing once.
        if (!apply_pending_graphics())
            return false;
        auto& preferences = g_systemConfig.user().developer;
        for (const auto& def : developerConsole.Widgets().List()) {
            if (def.presentation == Developer::Presentation::ActionOnly)
                continue;
            preferences.widgets[def.persistence_key] = developerConsole.Widgets().Visible(def.id);
            if (const auto layout = developerConsole.Widgets().Layout(def.id))
                preferences.layouts[def.persistence_key] = *layout;
        }
        if (const auto layout = developerConsole.Layout())
            preferences.layouts["console.toggle"] = *layout;
        for (const auto& def : developerConsole.Bindings().List()) {
            const auto chord = developerConsole.Bindings().Get(def.id);
            preferences.bindings[def.id] = {chord ? chord->key : -1, chord ? chord->mods : 0};
        }
        if (g_uiManager)
            g_uiManager->RefreshDeveloperSettings();
        return save_graphics();
    };
    developerHost.gameplay_help = [&] {
        std::string help = "Gameplay and lifecycle presentation bindings:\n";
        for (const auto& def : Luminumbra::Client::kInputActionDefs)
            help += std::string(def.name) + " = " +
                    Developer::FormatKeyChord(
                        Developer::KeyChord{g_systemConfig.keybind(def.name, def.default_key), 0}) +
                    "\n";
        return help + "Loading presentation follows world loading; Escape pauses; F11 fullscreen; "
                      "Alt+Enter window mode.\n";
    };
    developerHost.session_commands = [&]() -> const Luminumbra::Commands::Registry* {
        return gameSession ? &gameSession->GetSimulationCommands() : nullptr;
    };
    developerHost.submit_session = [&](const std::string& line) -> Luminumbra::Commands::Result {
        namespace Commands = Luminumbra::Commands;
        if (!gameSession)
            return {Commands::Status::Unavailable, "Requires a loaded world"};
        // A lockstep client mirrors the server. A local change would fork its world.
        if (scenario_config.networked_session_smoke() || gameSession.visiting()) {
            std::vector<std::string> tokens;
            const auto parsed = Commands::Registry::Tokenize(line, tokens);
            if (parsed.status != Commands::Status::Ok || tokens.empty())
                return parsed;
            if (gameSession->GetSimulationCommands().Help(tokens.front(), false).empty())
                return {Commands::Status::UnknownCommand, "Unknown command: " + tokens.front()};
            return {Commands::Status::Denied, "The server owns simulation commands"};
        }
        return gameSession->SubmitCommand(
            line, {Commands::EntryPoint::Console, Commands::Authority::Authoritative});
    };
    DeveloperWidgetServices widgetServices;
    const auto worldAvailable = [&] {
        const bool available =
            gameStateManager.GetCurrentState() == GameState::IN_GAME && gameSession;
        return Developer::Availability{available, available ? "" : "Requires a loaded world"};
    };
    const auto playerAvailable = [&] {
        const bool available =
            gameStateManager.GetCurrentState() == GameState::IN_GAME && g_localPlayer;
        return Developer::Availability{available, available ? "" : "Requires a current player"};
    };
    AuthoringTools authoring(root_dir, g_systemConfig);
    AuthoringPreview authoringPreview;
    // Place spawns the game item whose render reference names the pinned part, through the
    // ground object path, with the same rules as any other ground spawn.
    KitGroundDraws kitGround;
    Luminumbra::Client::App::HandsPresentation hands;
    JoinedDraws worldDraws;
    std::uint64_t placedGroundId = 0;
    const auto placeKitItem = luminumbra::game::PlaceKitItems(
        [&] { return luminumbra::game::KitItemJoin::Load(root_dir); },
        [&](const luminumbra::game::ItemDefinition& item, const glm::dvec3& at) {
            if (!gameSession || gameSession.visiting())
                return false;
            placedGroundId = gameSession->SpawnGroundObject(
                item.type, Luminumbra::Vec3(glm::vec3(at)), item.despawn_after, item.payload);
            return placedGroundId != 0;
        },
        [](const std::string& reason) {
            LUMINUMBRA_CORE_WARN("Kit browser placement refused: {}", reason);
        });
    KitBrowserPanel kitBrowser(root_dir, [&](const KitPlacement& request) {
        if (!placeKitItem({request.bundle, request.part, request.pin, request.position}))
            return false;
        kitGround.Track(placedGroundId, request);
        return true;
    });
    // After a load nothing was placed here, so the item type names the part.
    std::optional<luminumbra::game::KitItemJoin> itemParts;
    HeldDraws heldDraws([&](std::uint32_t type) -> std::optional<KitPlacement> {
        const auto part = itemParts ? itemParts->PartOf(type) : std::nullopt;
        auto model = part ? kitBrowser.Part(part->bundle, part->part, part->pin) : std::nullopt;
        return Luminumbra::Client::App::ItemModel(
            std::move(model), gameSession ? gameSession->Items() : nullptr, type);
    });
    const auto readItemModels = [&] {
        itemParts.reset();
        itemParts = luminumbra::game::KitItemJoin::Load(root_dir);
        return itemParts->TypesWithParts();
    };
    const auto showHeld = [&] {
        const auto own =
            g_localPlayer->Walking() ? std::optional(g_localPlayer->State().key) : std::nullopt;
        heldDraws.Update(hands.Held(*gameSession, own, *g_camera, g_app.hud.game->ownBody.Hand()),
                         kitGround);
        heldDraws.Lay(gameSession->GetGroundObjects(),
                      g_camera->Position,
                      kitGround,
                      gameSession->WaitingDrops());
    };
    widgetServices["assets.kits"] = kitBrowser.Widget(worldAvailable);
    widgetServices["assets.models"] = {{}, [&](Developer::DeveloperFrameAdapter&) {
                                           authoring.Models();
                                       }};
    widgetServices["assets.animations"] = {{}, [&](Developer::DeveloperFrameAdapter&) {
                                               authoring.Animations();
                                           }};
    widgetServices["assets.materials"] = {{}, [&](Developer::DeveloperFrameAdapter&) {
                                              authoring.Materials();
                                          }};
    widgetServices["render.environment"] = authoring.Environment(worldAvailable);
    widgetServices["system.config"] = authoring.Systems();
    const auto observeHud = [&](bool rendered) {
        Developer::PerfHudSample sample;
        sample.frame_seconds = observedFrameSeconds;
        sample.observed_frame = inspectorFrame;
        if (g_uiManager)
            sample.ui_submit_ms = g_uiManager->GetLastUiFrameMs();
        if (rendered)
            sample.terrain_draws = renderPipeline.get_last_render_pass_stats().terrain_draws;
        if (perfHudInspector &&
            Developer::PublishPerfHudInspector(inspectors, *perfHudInspector, sample))
            hudInspection = inspectors.Read(*perfHudInspector, inspectorFrame);
    };
    widgetServices["perf.hud"] = {{}, [&](Developer::DeveloperFrameAdapter&) {
                                      Developer::DrawPerfHudContents(hudInspection);
                                  }};
    widgetServices["perf.gpu"] = {worldAvailable, [&](Developer::DeveloperFrameAdapter&) {
                                      if (gpuInspection)
                                          DrawGpuProfilerContents(
                                              renderPipeline, g_uiManager.get(), *gpuInspection);
                                      else
                                          ImGui::TextUnformatted("GPU frame unavailable");
                                  }};
    widgetServices["render.shaders"] = {worldAvailable, [&](Developer::DeveloperFrameAdapter&) {
                                            DrawShaderContents(
                                                g_app, renderPipeline, developerConsole);
                                        }};
    widgetServices["render.debug_views"] = {
        worldAvailable, [&](Developer::DeveloperFrameAdapter&) {
            Developer::DrawDebugViewContents(developerConsole, g_app.overlay.debug_view_mode);
        }};
    widgetServices["render.wireframe"] = {worldAvailable, [&](Developer::DeveloperFrameAdapter&) {
                                              Developer::DrawWireframeContents(
                                                  developerConsole, g_app.overlay.wireframe_mode);
                                          }};
    widgetServices["world.generation"] = {
        {}, [&](Developer::DeveloperFrameAdapter&) {
            if (!worldGenViewer) {
                worldGenViewer = std::make_unique<Luminumbra::Client::WorldGenViewer>(root_dir);
                worldGenViewer->SetGraphEnabled(worldgenGraphAtBoot);
            }
            // Menu backdrop and automated/networked scenarios must never be live application
            // targets.
            auto* liveWorld =
                worldAvailable().available && !scenario_config.active() && DeveloperUiAllowed(g_app)
                    ? gameSession->GetWorldSystem()
                    : nullptr;
            worldGenViewer->DrawContents(
                liveWorld,
                renderPipeline,
                developerConsole.Widgets().ParameterFilter("world.generation"));
        }};
    widgetServices.at("world.generation").current_fields = [&] {
        return worldGenViewer ? &worldGenViewer->Fields() : nullptr;
    };
    widgetServices["client.settings"] = {playerAvailable,
                                         [&](Developer::DeveloperFrameAdapter&) {
                                             DrawSettingsContents(g_app,
                                                                  window,
                                                                  g_camera.get(),
                                                                  audioManager.get(),
                                                                  g_systemConfig,
                                                                  g_windowState,
                                                                  developerConsole);
                                         },
                                         [&](bool visible) {
                                             if (!visible)
                                                 g_app.hud.rebindCaptureAction = -1;
                                         }};
    if (g_uiManager) {
        auto& service = widgetServices.at("client.settings");
        service.access = g_uiManager->SettingsAccess();
        for (const auto& field : g_uiManager->Screens().Find("settings.rml")->parameters) {
            if (field.page != "graphics" && (field.page != "display" || field.id == "setting_fov"))
                service.parameters.push_back(field);
        }
    }
    widgetServices["runtime.time"] = {{}, [&](Developer::DeveloperFrameAdapter&) {
                                          Developer::DrawTimeControlContents(
                                              developerConsole, g_app.capture.timeScale);
                                      }};
    widgetServices["runtime.time_indicator"] = {
        [&] {
            return Developer::Availability{g_app.capture.timeScale != 1.0f,
                                           "Time scale is real-time"};
        },
        [&](Developer::DeveloperFrameAdapter&) {
            Developer::DrawTimeIndicatorContents(
                g_app.capture.timeScale,
                Developer::FormatKeyChord(developerConsole.Bindings().Get("time.reset")));
        }};
    BodyTuning bodyTuning;
    widgetServices["player.state"] =
        bodyTuning.Widget(playerAvailable, [&](Developer::DeveloperFrameAdapter&) {
            g_localPlayer->Host().DrawDebugContents();
        });
    widgetServices["farm.debug"] = {worldAvailable, [&](Developer::DeveloperFrameAdapter&) {
                                        DrawFarmDiagnosticsContents(g_app);
                                    }};
    std::size_t region_page = 0;
    const auto draw_region_panel = [&] {
        const auto& session = *gameSession;
        if (!session.ActiveRegionsEnabled()) {
            ImGui::TextDisabled("Active regions disabled");
            return;
        }
        if (const auto& fault = session.GetRegionSchedulerFault(); fault)
            ImGui::TextWrapped("Scheduler stopped at tick %llu. %s",
                               static_cast<unsigned long long>(fault->tick),
                               fault->message.c_str());
        DrawRegionPanelContents(
            Luminumbra::simulation::ObserveRegions(session.GetActiveRegionLedger(),
                                                   session.GetRegionSchedule(),
                                                   session.GetFieldPages(),
                                                   region_page),
            region_page);
    };
    widgetServices["world.regions"] = {worldAvailable, [&](Developer::DeveloperFrameAdapter&) {
                                           draw_region_panel();
                                       }};
    widgetServices["world.creature_labels"] = {
        worldAvailable, [&](Developer::DeveloperFrameAdapter&) {
            DrawCreatureNameplates(g_app, window, g_camera.get(), gameSession.get());
        }};
    widgetServices["ui.data_stream"] = {
        {}, [](Developer::DeveloperFrameAdapter&) {
            Luminumbra::Client::UI::UIDataStreamManager::GetInstance().DrawDebugContents();
        }};
    widgetServices["ui.debugger"] = {
        [&] {
            const bool available = g_uiManager && g_uiManager->GetContext();
            return Developer::Availability{available, available ? "" : "RmlUi context unavailable"};
        },
        [&](Developer::DeveloperFrameAdapter&) { g_uiManager->DrawDeveloperDebuggerContents(); },
        [&](bool visible) {
            if (g_uiManager)
                g_uiManager->SetDeveloperDebuggerVisible(visible && DeveloperUiAllowed(g_app));
        }};
    developerConsole.Initialize(std::move(developerHost), RegisterDeveloperWidgets(widgetServices));
    // Overlapping scope reservations include currently resolved gameplay controls.
    auto& developerBindings = developerConsole.Bindings();
    for (const int key : {GLFW_KEY_ESCAPE,
                          GLFW_KEY_TAB,
                          GLFW_KEY_ENTER,
                          GLFW_KEY_BACKSPACE,
                          GLFW_KEY_DELETE,
                          GLFW_KEY_RIGHT,
                          GLFW_KEY_LEFT,
                          GLFW_KEY_DOWN,
                          GLFW_KEY_UP,
                          GLFW_KEY_HOME,
                          GLFW_KEY_END,
                          GLFW_KEY_PAGE_UP,
                          GLFW_KEY_PAGE_DOWN,
                          GLFW_KEY_F11})
        developerBindings.Reserve({key, 0},
                                  Developer::Global | Developer::Gameplay | Developer::FreeCamera,
                                  "window/navigation");
    developerBindings.Reserve({GLFW_KEY_ENTER, GLFW_MOD_ALT},
                              Developer::Global | Developer::Gameplay | Developer::FreeCamera,
                              "window mode");
    developerBindings.external_conflict = [&](Developer::KeyChord chord, unsigned scopes) {
        const std::vector<int> navigation{GLFW_KEY_ESCAPE,
                                          GLFW_KEY_TAB,
                                          GLFW_KEY_ENTER,
                                          GLFW_KEY_BACKSPACE,
                                          GLFW_KEY_DELETE,
                                          GLFW_KEY_RIGHT,
                                          GLFW_KEY_LEFT,
                                          GLFW_KEY_DOWN,
                                          GLFW_KEY_UP,
                                          GLFW_KEY_HOME,
                                          GLFW_KEY_END,
                                          GLFW_KEY_PAGE_UP,
                                          GLFW_KEY_PAGE_DOWN,
                                          GLFW_KEY_F11};
        if (std::find(navigation.begin(), navigation.end(), chord.key) != navigation.end())
            return std::string("Reserved window/navigation key");
        for (const auto& def : Luminumbra::Client::kInputActionDefs) {
            const bool free_camera_only = def.action == Luminumbra::Client::InputAction::Screenshot;
            const unsigned active = free_camera_only ? Developer::FreeCamera
                                                     : Developer::Gameplay | Developer::FreeCamera;
            if ((active & scopes) && chord.key == g_systemConfig.keybind(def.name, def.default_key))
                return std::string("Conflicts with gameplay: ") + def.name;
        }
        return std::string{};
    };
    developerBindings.conflict_reported = [](const std::string& message) {
        // The attached dispatcher delivers this warning to the console as well.
        LUMINUMBRA_CORE_WARN("{}", message);
    };
    // Resolve saved recognized records independently, leaving bounded unknown records in
    // SystemConfig.
    auto visibilityChanged = std::move(developerConsole.Widgets().changed);
    auto bindingChanged = std::move(developerBindings.changed);
    developerConsole.Widgets().changed = {};
    developerBindings.changed = {};
    const auto& preferences = g_systemConfig.user().developer;
    for (const auto& def : developerConsole.Widgets().List()) {
        if (def.presentation == Developer::Presentation::ActionOnly)
            continue;
        const auto layout = preferences.layouts.find(def.persistence_key);
        const bool has_layout = layout != preferences.layouts.end() &&
                                def.presentation == Developer::Presentation::ConsolePanel;
        developerConsole.Widgets().SetVisible(
            def.id,
            has_layout ? layout->second.open
                       : preferences.WidgetVisible(def.persistence_key, def.default_visible));
        if (has_layout)
            developerConsole.Widgets().SetLayout(def.id, layout->second);
    }
    if (const auto layout = preferences.layouts.find("console.toggle");
        layout != preferences.layouts.end())
        developerConsole.RestoreLayout(layout->second);
    developerBindings.ApplySaved(preferences.bindings);
    developerConsole.Widgets().changed = std::move(visibilityChanged);
    developerBindings.changed = std::move(bindingChanged);

    SetGameState(window, gameStateManager, GameState::MAIN_MENU);
    audioManager->PlayMusic("music_main_menu");
    // Ordinary menu startup also needs a backend observation, without a scenario/world.
    runtime_state_recorder.capture("audio_startup", &jobSystem, gameSession.get(), nullptr, 0, {});
    if (g_uiManager) {
        // --ui-screenshot: open the requested screen directly in menu state instead of the menu.
        const std::string boot_doc = g_app.capture.ui_screenshot_screen.empty()
                                         ? std::string("main_menu.rml")
                                         : (g_app.capture.ui_screenshot_screen + ".rml");
        g_uiManager->RequestLoadDocument(boot_doc);
    }

    // The endurance and water gates assert visible water; the default
    // preset (height_offset 20, sea level 0) generates none near spawn,
    // so every water-asserting scenario runs in the archipelago world.
    // lod_ground_smoke keeps the default world its thresholds were tuned on.
    // player_view_smoke takes its preset from --world-preset
    // (default mountains, the worst case for surface-span coverage) and runs
    // once per preset from the PlayerView validator mode.
    const std::string scenario_world_type =
        (scenario_config.player_view_smoke() || scenario_config.farlod_horizon_smoke())
            ? (scenario_config.world_preset.empty() ? std::string("mountains")
                                                    : scenario_config.world_preset)
            : ((scenario_config.water_visual_smoke() || scenario_config.material_visual_smoke() ||
                scenario_config.auto_world_smoke() ||
                scenario_config.persistence_roundtrip_smoke() ||
                scenario_config.storm_reload_smoke() || scenario_config.creature_slice_smoke() ||
                //  cinematic: the wildlife scene needs a real waterline for the
                // animal to wander to, so it joins the archipelago water group.
                (scenario_config.skinned_mesh_visual_smoke() && scenario_config.wildlife) ||
                //  archipelago shows water + shore + foliage +
                // open sky from one anchor (an explicit --world-preset still wins).
                scenario_config.world_visual_sweep())
                   ? (scenario_config.world_preset.empty() ? std::string("archipelago")
                                                           : scenario_config.world_preset)
                   // General auto-create (e.g. --survey / --frame-scan): honour an explicit
                   // --world-preset so the tools can tour ANY preset (mountains, archipelago,...),
                   // else the historical "default" world.
                   : (scenario_config.world_preset.empty() ? std::string("default")
                                                           : scenario_config.world_preset));
    const std::string requested_world_id = GetCommandLineOption(argc, argv, "--load-world", "");
    if (!requested_world_id.empty()) {
        start_world_load(requested_world_id);
    } else if (scenario_config.auto_create_world ||
               HasCommandLineFlag(argc, argv, "--auto-create-world") ||
               runtime_boot_recorder.enabled()) {
        start_world_creation("Automated Test World", scene_world_seed, scenario_world_type, {});
    }

    if (DeveloperUiAllowed(g_app) && worldgenGraphAtBoot)
        developerConsole.Widgets().SetVisible("world.generation", true);

    //  the create-world LIVE WORLD-PREVIEW DIORAMA controller.
    // Owns a bounded candidate world + an offscreen FBO + an orbit camera; the
    // menu render branch feeds it the current form's candidate params/weather/tod,
    // renders it to the FBO via the real pipeline, and blits it into the
    // #preview_pane screen rect under the transparent create panel. Built lazily
    // on first create-world activation so a headless/automated run pays nothing.
    worldgenPreview = std::make_unique<Luminumbra::Client::WorldgenPreview>();

    if (runtime_boot_recorder.enabled() &&
        gameStateManager.GetCurrentState() == GameState::IN_GAME) {
        LUMINUMBRA_CORE_INFO(
            "Runtime boot metrics mode: capturing fixed frames through streaming scheduler.");
        if (gameSession->GetWorldSystem() && gameSession->GetPhysicsSystem()) {
            if (!gameSession->GetWorldSystem()->EnsureSurfaceReadyNear(
                    gameSession->GetMetadata().spawnPoint, gameSession->GetPhysicsSystem(), 4, 2)) {
                LUMINUMBRA_CORE_ERROR("Runtime capture refused: surface preparation failed");
                prepare_world_entry();
                startup.teardown_client();
                return 2;
            }
        }

        constexpr float capture_delta_time = 1.0f / 60.0f;
        const Luminumbra::Vec3 capture_position = gameSession->GetMetadata().spawnPoint;
        const int max_capture_attempts = runtime_boot_frames * 6;
        for (int attempt = 0; attempt < max_capture_attempts && !runtime_boot_recorder.complete();
             ++attempt) {
            LUMIN_PROFILE_FRAME_N("Client capture");
            LUMIN_PROFILE_ZONE_N("Client capture frame");
            if (gameSession->GetWorldSystem()) {
                gameSession->GetWorldSystem()->update(
                    gameSession->GetRegistry(), capture_position, nullptr);
            }
            if (gameSession->GetWorldSystem() && g_camera) {
                if (gameSession->GetWorldSystem()->renderable_chunks_view().empty()) {
                    continue;
                }
                if (runtime_boot_recorder.complete()) {
                    break;
                }
                window_host.begin_frame();
                window_host.clear();
                const auto runtime_budget_begin = begin_budget_frame();
                renderPipeline.begin_gpu_pass_timing_presentation();
                renderPipeline.render_frame(gameSession.scene(),
                                            *gameSession->GetWorldSystem(),
                                            *g_camera,
                                            capture_delta_time,
                                            g_app.overlay.wireframe_mode);
                finish_budget_frame(runtime_budget_begin);
                runtime_boot_recorder.record_frame(capture_delta_time, renderPipeline);
                renderPipeline.end_gpu_pass_timing_presentation();
                (void)window_host.present();
            }
        }

        const bool wrote_metrics = runtime_boot_recorder.write_artifacts();
        LUMINUMBRA_CORE_INFO("Runtime boot metrics {}: {} frames -> {}",
                             wrote_metrics ? "written" : "failed",
                             runtime_boot_frames,
                             runtime_boot_output.string());
        prepare_world_entry();
        g_app.audio.Reset(audioManager.get());
        envAudio->ResetAtmosphere();
        if (auto* world_system = gameSession->GetWorldSystem()) {
            world_system->clear_world(nullptr);
        }
        glfwSetWindowShouldClose(window, true);
    }

    // stand up the live scenic menu backdrop world. Synchronous so the first menu frame
    // already shows terrain. Skipped for automated runs that drive their own world (scenario,
    // auto-create, boot-metrics, timelapse, render-benchmark) and via --no-menu-backdrop.
    {
        const bool drives_own_world = !requested_world_id.empty() || scenario_config.active() ||
                                      HasCommandLineFlag(argc, argv, "--auto-create-world") ||
                                      runtime_boot_recorder.enabled() ||
                                      g_app.capture.timelapse_frames > 0 ||
                                      !g_app.capture.render_benchmark_path.empty();
        const bool offer_backdrop = !drives_own_world &&
                                    !HasCommandLineFlag(argc, argv, "--no-menu-backdrop") &&
                                    gameStateManager.GetCurrentState() == GameState::MAIN_MENU;
        const bool want_backdrop = offer_backdrop && g_app.menu.live_background;
        g_app.menu.live_background_skipped = offer_backdrop && !want_backdrop;
        if (want_backdrop) {
            // Use a deterministic golden-hour mountain vista behind the menu:
            // fixed seed, camera, dusk time-of-day, and cloud cover.
            entry_world_revision = gameSession->WorldRevision();
            wait_for_world_entry_readers();
            const bool created =
                gameSession->CreateTransientWorld("Menu Vista", "424242", "mountains");
            finish_world_replacement();
            if (created && gameSession->LoadWorldState()) {
                using Luminumbra::Client::App::MenuBackdropSlice;
                const glm::vec3 backdrop_vantage(MenuBackdropSlice::kCenterX,
                                                 MenuBackdropSlice::kCenterY,
                                                 MenuBackdropSlice::kCenterZ);
                // Prepare the fixed vantage before publishing the backdrop as ready.
                if (auto* ws = gameSession->GetWorldSystem();
                    ws && gameSession->GetPhysicsSystem() &&
                    ws->EnsureSurfaceReadyNear(backdrop_vantage,
                                               gameSession->GetPhysicsSystem(),
                                               MenuBackdropSlice::kSurfaceRings,
                                               MenuBackdropSlice::kCollisionRings)) {
                    g_camera =
                        std::make_unique<Luminumbra::Rendering::Camera>(backdrop_vantage,
                                                                        glm::vec3(0.0f, 1.0f, 0.0f),
                                                                        /*yaw*/ 95.0f,
                                                                        /*pitch*/ -2.0f);
                    g_camera->Zoom = 62.0f; // scenic FOV (matches dusk.json)
                    // Soft cloud cover for the warm dusk sky.
                    Luminumbra::Rendering::CloudRenderState cs;
                    cs.enabled = true;
                    cs.coverage_amount = 0.6f;
                    cs.plane_height = 900.0f;
                    renderPipeline.set_cloud_state(cs);
                    g_app.loading.world_render_data_initialized = true;
                    g_app.menu.menu_backdrop_active = true;
                    LUMINUMBRA_CORE_INFO("Menu backdrop world ready (golden-hour mountain vista).");
                } else {
                    refuse_world_entry("Menu surface preparation failed.", false);
                }
            }
        }
    }

    entry_world_revision = gameSession->WorldRevision();
    float lastFrame = 0.0f;
    double previousObservedFrame = glfwGetTime();
    // Scenario driving/capture seam (core/ScenarioRunner.h): the runner is
    // created ONLY for `--scenario` runs (scenario_config.active()); a null
    // runner leaves the frame loop on exactly the non-scenario branches it
    // always took. The context is a narrow view of the frame-loop state the
    // moved scenario blocks already read/wrote.
    ScenarioFrameContext scenario_frame_context{window,
                                                window_host,
                                                root_dir,
                                                root_path_str,
                                                scenario_config,
                                                runtime_state_recorder,
                                                lod_ground_frame_recorder,
                                                jobSystem,
                                                gameSession,
                                                renderPipeline,
                                                g_camera,
                                                g_app,
                                                scenario_world_type,
                                                scenario_failed,
                                                scenario_failure_reason,
                                                scenario_ready,
                                                scenario_frame_count,
                                                scenario_play_started_at,
                                                last_readiness_report,
                                                exit_code};
    const std::unique_ptr<ScenarioRunner> scenario_runner =
        scenario_runner_factory && scenario_config.active()
            ? scenario_runner_factory(scenario_frame_context)
            : nullptr;
    //  honest CPU-vs-GPU attribution for --render-benchmark.
    // wall = max(CPU_submit, GPU_work) + present. NVML is loaded lazily on the
    // first measured frame (optional / guarded).
    Luminumbra::Client::NvmlSampler g_rb_nvml;
    bool g_rb_nvml_tried = false;
    bool g_rb_nvml_ok = false;
    std::chrono::steady_clock::time_point g_rb_frame_start{};
    std::chrono::steady_clock::time_point g_rb_before_swap{};
    Luminumbra::Vec3 g_rb_last_streaming_position{};
    bool g_rb_has_streaming_position = false;
    const glm::vec3 kRenderBenchmarkCameraPosition(Luminumbra::BenchmarkPose::kPosX,
                                                   Luminumbra::BenchmarkPose::kPosY,
                                                   Luminumbra::BenchmarkPose::kPosZ);
    // Ten appended GPU intervals; the final two are included in Skybox.
    std::array<double, Measurement::kPassCount - Measurement::kLegacyPassCount> gpu_stage_totals{};
    std::array<bool, Measurement::kLegacyPassCount> missing_gpu_samples{};
    std::optional<int> last_nvml_sample;
    std::unique_ptr<Measurement::SampleRing> measured_samples;
    std::unique_ptr<Luminumbra::Rendering::BenchmarkGpuQueries> benchmark_queries;
    std::uint64_t traversal_ticks = 0;
    int traversal_target_tick = 0;
    bool benchmark_world_checked = false;
    nlohmann::json benchmark_world_identity;
    std::chrono::steady_clock::time_point traversal_start{};
    double traversal_measured_duration = 0.0;
    // Each buffer is allocated before warmup: at most 18000 frames/camera poses,
    // 64 actions and 65536 transitions across the entire capture.
    const auto observation_capacity =
        benchmark_v3 ? static_cast<std::size_t>(g_app.capture.render_benchmark_frames) : 0;
    Measurement::ObservationRecords<Measurement::CameraObservation, Measurement::kMaxFrames>
        traversal_camera_records(observation_capacity);
    Measurement::TraversalResourceRecords traversal_resources(
        traversal && !benchmark_v4 ? observation_capacity : 0);
    std::size_t workload_action_index = 0;
    std::optional<std::uint64_t> last_edit_frame;
    nlohmann::json workload_checkpoint;
    Measurement::ObservationRecords<Measurement::ActionObservation, 64> workload_action_records(
        benchmark_v4 ? 64 : 0);
    Measurement::ObservationRecords<Measurement::WorkloadObservation, Measurement::kMaxFrames>
        workload_frame_records(benchmark_v4 ? observation_capacity : 0);
    Measurement::TransitionRecords workload_transition_records(
        benchmark_v4 ? Measurement::kMaxCaptureTransitions : 0);
    nlohmann::json workload_windows = nlohmann::json::object();
    Measurement::ReloadInterval reload_interval;
    std::uint64_t reload_settling_passes = 0;
    bool reload_settling_pending = false;
    // Warmup and measurement are each bounded by kMaxFrames.
    std::vector<double> workload_warmup_wall;
    if (benchmark_v4)
        workload_warmup_wall.reserve(
            static_cast<std::size_t>(g_app.capture.render_benchmark_warmup));
    std::unordered_map<std::string, Luminumbra::Rendering::FoliagePass::CountReadback>
        foliage_windows;
    const auto observe_workload_window = [&](const char* name) {
        auto& snapshot = foliage_windows[name];
        if (const auto* foliage = renderPipeline.foliage())
            foliage->observe_counts(snapshot);
    };
    const auto resolve_workload_windows = [&]() {
        for (auto& [name, snapshot] : foliage_windows) {
            const auto counts = snapshot.consume();
            if (!counts) {
                LUMINUMBRA_CORE_ERROR("Benchmark foliage count unavailable for {}", name);
                return false;
            }
            workload_windows[name]["foliage"] = {{"instances", counts->instances},
                                                 {"candidates", counts->candidates},
                                                 {"candidate_slots", counts->candidate_slots},
                                                 {"backend", counts->gpu ? "gpu" : "cpu"},
                                                 {"observation", "window_end"}};
        }
        return true;
    };
    auto active_overrides =
        benchmark_v3 ? Measurement::render_overrides(argc, argv) : nlohmann::json::object();
    bool observed_wireframe = false;
    std::optional<int> observed_debug_view;
    std::optional<float> observed_time_scale;
    if (!g_app.capture.render_benchmark_path.empty()) {
        measured_samples =
            std::make_unique<Measurement::SampleRing>(g_app.capture.render_benchmark_frames);
    }
    if (benchmark_v3) {
        benchmark_queries =
            std::make_unique<Luminumbra::Rendering::BenchmarkGpuQueries>(*measured_samples);
        benchmark_queries->initialize();
        renderPipeline.set_benchmark_gpu_queries(benchmark_queries.get());
    }
    using Luminumbra::Client::WorldEntryResult;
    using Luminumbra::Client::WorldEntryStage;
    using Luminumbra::Client::WorldEntryState;
    const auto presentation_radius = [&]() {
        const bool capture_horizon = benchmark_v4 || runtime_boot_recorder.enabled() ||
                                     (scenario_config.active() && scenario_config.auto_enter_world);
        const int horizon_radius = capture_horizon ? scenario_config.horizon_radius : 12;
        return benchmark_v4 && scenario_config.benchmark_stream_radius > 0
                   ? std::min(horizon_radius, scenario_config.benchmark_stream_radius)
                   : horizon_radius;
    };
    const auto log_presentation_timeout = [](const auto& gate) {
        LUMINUMBRA_CORE_WARN("World presentation timeout: missing={} waited={:.1f}s frames={}",
                             gate.missing_parts(),
                             gate.waited_seconds(),
                             gate.frames());
    };
    auto restore_worldgen_preview = [&]() {
        const auto currentState = gameStateManager.GetCurrentState();
        // The create-world view shares the foliage pass. Restore the resolved
        // gameplay configuration on every exit, including cancellation to the
        // menu, even when the saved settings have not changed.
        if (worldgenPreview->active() && (currentState != GameState::MAIN_MENU || !g_uiManager ||
                                          !g_uiManager->GetWorldCreationPreviewState().active)) {
            if (renderPipeline.apply_graphics(resolved_graphics))
                worldgenPreview->set_active(false);
            else
                LUMINUMBRA_CORE_ERROR("Could not restore graphics after world preview");
        }
    };
    namespace Attribution = Luminumbra::Client::Attribution;
    struct EntryPresentationWork {
        double total = 0;
        double water = 0;
        double scatter = 0;
        double foliage = 0;
        double render = 0;
        double observe = 0;
        double phases = 0;
        double nested_foliage = 0;
    } entry_presentation_work;
    // Share one time and count allowance across seed borders, water meshes and
    // uncached scatter columns. These CPU steps consume no GPU bytes.
    struct EntryPreparationBudget {
        using Clock = std::chrono::steady_clock;
        explicit EntryPreparationBudget(Luminumbra::Rendering::UploadLimits limits)
            : budget(limits) {}

        Luminumbra::Rendering::UploadBudget budget;
        Clock::time_point start = Clock::now();
        bool yielded = false;

        bool operator()() {
            const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start);
            if (!budget.admits(0, elapsed.count())) {
                yielded = true;
                return false;
            }
            budget.charge(0, true);
            return true;
        }
    };
    const auto world_presentation_step = [&] {
        const auto land = renderPipeline.far_land_preparation();
        return Luminumbra::Client::DescribeWorldPresentation(
            land.active, land.planned, land.wanted);
    };
    auto wait_for_world_presentation = [&]() {
        std::size_t entry_horizon_wanted = 0, entry_horizon_missing = 0;
        std::size_t entry_horizon_stale = 0, entry_horizon_pending = 0;
        std::size_t entry_horizon_failures = 0;
        Attribution::StageTimer total_timer(entry_presentation_work.total, true);
        const double phases_before = Attribution::phase_total_ms();
        const double foliage_before = Attribution::foliage_total_ms();
        restore_worldgen_preview();
        if (!entry_presentation_started) {
            entry_presentation_started = true;
            entry_presentation_started_at = std::chrono::steady_clock::now();
            g_camera = std::make_unique<Luminumbra::Rendering::Camera>(
                gameSession->GetMetadata().spawnPoint);
            g_camera->MouseSensitivity = inputSettings.sensitivity;
            g_camera->Zoom = g_systemConfig.user().fov; // user.video.fov
            if (g_app.loading.world_render_data_initialized) {
                renderPipeline.clear_all_chunk_data();
                if (auto* foliage = renderPipeline.foliage())
                    foliage->set_landmark_volumes({});
            }
            g_app.loading.world_render_data_initialized = true;
        }
        auto* world = gameSession->GetWorldSystem();
        Luminumbra::Client::WorldPresentationReadiness readiness;
        if (world && g_camera) {
            EntryPreparationBudget work(Luminumbra::Rendering::kLoadingUploadLimits);
            const auto yield_before_render = [&] {
                const auto elapsed =
                    std::chrono::steady_clock::now() - entry_presentation_started_at;
                return work.yielded && elapsed < Luminumbra::Client::kWorldPresentationWallDeadline;
            };
            if (!entry_water_prepared) {
                Attribution::StageTimer water_timer(entry_presentation_work.water, true);
                // Anchor on the spawn point, like the surface admission that loaded the
                // band. This call never streams, so a camera elsewhere would miss chunks.
                if (!entry_steps)
                    entry_steps = world->PresentInitialWaterNear(
                        gameSession->GetMetadata().spawnPoint, presentation_radius());
                const auto prepared = advance_entry_steps();
                entry_water_prepared = prepared.value_or(false);
                // The first draw is long too and gets a frame of its own.
                if (!prepared || entry_water_prepared)
                    return true;
            }
            double scatter_ms = 0.0, foliage_ms = 0.0;
            UpdateFoliageScatter(g_app,
                                 root_dir,
                                 scenario_config,
                                 g_camera.get(),
                                 gameSession.get(),
                                 renderPipeline,
                                 false,
                                 scatter_ms,
                                 foliage_ms,
                                 std::ref(work));
            entry_presentation_work.scatter += scatter_ms;
            entry_presentation_work.foliage += foliage_ms;
            if (yield_before_render())
                return true;
            auto* legacy = renderPipeline.legacy_far_compatibility();
            const bool diagnostics_enabled = legacy && legacy->coverage_diagnostics().enabled;
            if (legacy) {
                legacy->set_coverage_diagnostics_enabled(true);
            }
            {
                Attribution::StageTimer render_timer(entry_presentation_work.render, true);
                const auto entry_budget_begin = begin_budget_frame();
                renderPipeline.render_frame(gameSession.scene(),
                                            *world,
                                            *g_camera,
                                            0.0f,
                                            g_app.overlay.wireframe_mode,
                                            Luminumbra::Rendering::UploadPresentation::Loading);
                finish_budget_frame(entry_budget_begin);
            }
            Attribution::StageTimer observe_timer(entry_presentation_work.observe, true);
            readiness = ObserveWorldPresentation(*world,
                                                 renderPipeline,
                                                 g_camera->Position,
                                                 presentation_radius(),
                                                 entry_water_prepared);
            if (work.yielded)
                readiness.foliage = false;
            if (legacy) {
                const auto& coverage = legacy->coverage_diagnostics();
                const auto& far_stats = legacy->stats();
                entry_horizon_wanted = coverage.wanted;
                entry_horizon_missing = coverage.missing;
                entry_horizon_stale = coverage.stale;
                entry_horizon_pending = coverage.pending;
                entry_horizon_failures = far_stats.builds_failed_total;
                legacy->set_coverage_diagnostics_enabled(diagnostics_enabled);
            }
        }
        const bool was_waiting = entry_presentation_gate.waiting();
        entry_presentation_gate.observe(
            readiness, std::chrono::steady_clock::now() - entry_presentation_started_at);
        if (was_waiting && entry_presentation_gate.timed_out()) {
            log_presentation_timeout(entry_presentation_gate);
            late_world_notice.begin(
                entry_presentation_gate,
                !scenario_config.no_ui && !scenario_config.active() && !benchmark_v4 &&
                    g_app.capture.render_benchmark_path.empty() &&
                    g_app.capture.timelapse_frames == 0 && !runtime_boot_recorder.enabled());
            if (world) {
                const auto& streaming = world->get_streaming_telemetry_stats();
                LUMINUMBRA_CORE_WARN(
                    "Entry readiness: stream_observations={} queue={} generation_batches={} "
                    "meshing_batches={} pending_lod={} promotion={} | "
                    "legacy_wanted={} missing={} stale={} pending={} failures={}",
                    streaming.frames_observed,
                    streaming.last_queue_depth,
                    streaming.generation_batches,
                    streaming.meshing_batches,
                    streaming.pending_lod_chunks,
                    streaming.promotion_pending,
                    entry_horizon_wanted,
                    entry_horizon_missing,
                    entry_horizon_stale,
                    entry_horizon_pending,
                    entry_horizon_failures);
            }
        }
        total_timer.stop();
        entry_presentation_work.phases += Attribution::phase_total_ms() - phases_before;
        entry_presentation_work.nested_foliage += Attribution::foliage_total_ms() - foliage_before;
        return entry_presentation_gate.waiting();
    };
    const auto bind_local_player = [&] {
        auto& host = g_localPlayer->Host();
        inputCallbackBindings.localBody = &host;
        host.OnFocus(inputCallbackBindings.window_focused);
        host.ApplyKeyBindings(g_systemConfig); // user.controls.* (rebindable)
    };
    // The body that the player's own race draws for itself, in its own world and in a visited one.
    const auto present_own_body = [&](float seconds) {
        if (!g_localPlayer)
            return;
        const auto* physics = gameSession->GetPhysicsSystem();
        g_app.hud.game->ownBody.Present(
            gameSession.scene(),
            renderPipeline,
            g_app.hud.game->characters,
            g_app.hud.game->playerRace.id(),
            *g_localPlayer,
            seconds,
            physics && Luminumbra::Client::OwnBody::WallAhead(
                           *physics,
                           g_localPlayer->State(),
                           luminumbra::game::WallProbeOf(g_app.hud.game->playerRace.Body(),
                                                         g_localPlayer->State().posture)),
            g_app.hud.game->bodyShot.Role());
    };
    // A return to the host can bring another body, so this also replaces a player view.
    const auto follow_visiting_player = [&] {
        if (g_localPlayer) {
            if (g_localPlayer->Follow())
                return;
            release_player_controller();
        }
        std::string error; // No body yet: the next frame asks again.
        // The host decides the race of a guest, whatever it asked for.
        if (together->world() && together->body()->Body())
            g_app.hud.game->playerRace.Grant(
                together->Character(together->body()->Body()->ledger.state().key.id));
        g_localPlayer = LocalBodySession::CreateRemote(
            *gameSession, *g_camera, *together->body(), error, g_app.hud.game->playerRace.Body());
        if (g_localPlayer)
            bind_local_player();
    };
    auto activate_loaded_world = [&]() {
        LUMINUMBRA_CORE_INFO("World generation phase complete. Entering world.");

        audioManager->StopMusic();
        audioManager->PlayOneShot2D("ui_world_loaded",
                                    Luminumbra::Client::BusId::Ui); // Play a sound on completion
        // Day/night and weather beds follow the listener in EnvironmentalAudioSystem.
        {
            const auto& sp = gameSession->GetMetadata().spawnPoint;
            const glm::vec3 ambPos(sp.x, sp.y, sp.z);
            audioManager->PlayAmbientLoop("ambient_forest", ambPos, 1.0e6f);
        }
        // Under the ambient bed, a soft in-game music bed picked by the time of day
        // (day = exploration, night = dusk). The dawn/dusk detector swaps it at the
        // horizon crossings. PlayMusic is a no-op if that track is already playing.
        audioManager->PlayMusic(-renderPipeline.sun_direction().y > 0.0f ? "music_exploration"
                                                                         : "music_dusk");
        // first-feed SNAP — a midnight load starts on the night bed
        // instead of crossfading from the day default.
        envAudio->SetSunElevation(-renderPipeline.sun_direction().y);
        if (g_loading_visualizer) {
            g_loading_visualizer->EndVisualization();
        }
        // A visit has no save, so every place there is new to the visitor.
        g_app.placeNotice.enter(gameSession.visiting() ? Luminumbra::world::DiscoveredPlaces{}
                                                       : gameSession->GetDiscoveredPlaces());
        if (gameSession.visiting()) {
            follow_visiting_player();
        } else {
            std::string playerError;
            g_localPlayer = LocalBodySession::Create(
                *gameSession,
                *g_camera,
                gameSession->ActiveRegionsEnabled() &&
                        gameSession->GetActiveRegionLedger().tick() > 0
                    ? gameSession->GetActiveRegionLedger().local_anchor()
                    : std::nullopt,
                scenario_config.active() || benchmark_v4 ? LocalBodySession::Mode::Parked
                                                         : LocalBodySession::Mode::Live,
                playerError,
                g_app.hud.game->playerRace.Body());
            if (g_localPlayer) {
                bind_local_player();
            } else {
                LUMINUMBRA_CORE_ERROR("The player could not enter the world: {}", playerError);
                glfwSetWindowShouldClose(window, GLFW_TRUE);
            }
        }
        // (camera created + chunk data cleared + upload backlog drained above, before
        // entry)
        SetGameState(window, gameStateManager, GameState::IN_GAME);
        // show the diegetic HUD during normal play. Skipped in headless
        // scenario capture so the visual gates stay overlay-free.
        if ((!scenario_config.active() || benchmark_v4) && g_uiManager) {
            g_uiManager->RequestLoadDocument("hud.rml");
        }
        if (scenario_config.active() || benchmark_v4 || runtime_boot_recorder.enabled()) {
            last_readiness_report = EvaluateReadiness(scenario_config, gameSession.get());
            if (!entry_presentation_gate.permits_entry(true, last_readiness_report.ready)) {
                scenario_ready = false;
                scenario_failed = true;
                scenario_failure_reason = "world_readiness_failed";
                runtime_state_recorder.capture("world_readiness_failed",
                                               &jobSystem,
                                               gameSession.get(),
                                               &renderPipeline,
                                               scenario_frame_count,
                                               last_readiness_report);
            } else {
                scenario_ready = true;
                scenario_play_started_at = std::chrono::steady_clock::now();
                runtime_state_recorder.capture("world_entered",
                                               &jobSystem,
                                               gameSession.get(),
                                               &renderPipeline,
                                               scenario_frame_count,
                                               last_readiness_report);
            }
        }
        lastFrame = static_cast<float>(glfwGetTime());
    };
    auto dispatch_entry_chunks = [&]() {
        // Bound each loading-frame batch to 512 chunk requests.
        const int JOBS_PER_FRAME = 512;
        if (runtime_boot_recorder.enabled()) {
            g_app.loading.generation_dispatch_index =
                static_cast<int>(g_app.loading.initial_chunks_to_load.size());
        }

        if (static_cast<size_t>(g_app.loading.generation_dispatch_index) <
            g_app.loading.initial_chunks_to_load.size()) {
            std::vector<Luminumbra::IVec3> batch_to_generate;
            const int batch_start_index = g_app.loading.generation_dispatch_index;
            while (static_cast<size_t>(batch_start_index +
                                       static_cast<int>(batch_to_generate.size())) <
                       g_app.loading.initial_chunks_to_load.size() &&
                   static_cast<int>(batch_to_generate.size()) < JOBS_PER_FRAME) {
                batch_to_generate.push_back(
                    g_app.loading.initial_chunks_to_load[static_cast<std::size_t>(
                        batch_start_index + static_cast<int>(batch_to_generate.size()))]);
            }
            if (!batch_to_generate.empty()) {
                gameSession->GetWorldSystem()->dispatch_generation_jobs(batch_to_generate);
                if (g_loading_visualizer && !world_entry.active()) {
                    for (const auto& coords : batch_to_generate) {
                        g_loading_visualizer->UpdateChunkState(
                            coords, Luminumbra::Client::ChunkLoadVisualState::DISPATCHED);
                    }
                }
                // An empty handle means every requested chunk already carries saved
                // authority. The batch is complete and must still advance the loader.
                g_app.loading.generation_dispatch_index +=
                    static_cast<int>(batch_to_generate.size());
            }
        }

        return static_cast<std::size_t>(g_app.loading.generation_dispatch_index) >=
                       g_app.loading.initial_chunks_to_load.size()
                   ? WorldEntryResult::Complete
                   : WorldEntryResult::Pending;
    };
    auto prepare_entry_horizon = [&]() {
        if (entry_horizon_prepared)
            return WorldEntryResult::Complete;
        const bool capture_horizon = benchmark_v4 || runtime_boot_recorder.enabled() ||
                                     (scenario_config.active() && scenario_config.auto_enter_world);
        const auto result = entry_preparation.advance(
            [surface = capture_horizon ? scenario_config.horizon_radius : 12,
             collision = capture_horizon ? scenario_config.collision_radius : 4,
             stop = entry_stop.get_token()](Luminumbra::world::GameSession& session) {
                LUMIN_PROFILE_ZONE_N("Prepare initial simulation");
                const auto start = std::chrono::steady_clock::now();
                const bool ready = session.PrepareInitialSimulation(surface, collision, stop);
                LUMINUMBRA_CORE_INFO("World entry stage: Prepare spawn horizon worker_ms={:.3f}",
                                     std::chrono::duration<double, std::milli>(
                                         std::chrono::steady_clock::now() - start)
                                         .count());
                return ready;
            });
        entry_horizon_prepared = result == WorldEntryResult::Complete;
        return result;
    };
    auto drain_entry = [&]() {
        const auto drain_started = std::chrono::steady_clock::now();
        entry_save_allowed = false;
        // The worker owns references into the pass and world until completion.
        // Keep the existing reader drains before clearing/replacing either owner.
        entry_stop.request_stop();
        if (entry_preparation.busy() && entry_preparation.poll() == WorldEntryResult::Pending)
            return WorldEntryResult::Pending;
        jobSystem.wait(entry_cpu_job);
        entry_cpu_job = {};
        entry_prepared_world.reset();
        entry_steps.reset();
        if (gameSession->WorldRevision() != entry_world_revision) {
            prepare_world_entry();
            renderPipeline.cancel_waterfall_adoption();
            if (auto* world = gameSession->GetWorldSystem())
                world->clear_world(gameSession->GetPhysicsSystem());
            g_app.menu.menu_backdrop_active = false;
            release_player_controller();
        }
        const auto rollback_error = entry_artifacts.rollback();
        if (!rollback_error.empty()) {
            LUMINUMBRA_CORE_ERROR("{}", rollback_error);
            if (!world_entry_error.empty())
                world_entry_error += "\n";
            world_entry_error += rollback_error;
        }
        // Preflight refusal and cancellation before adoption preserve the old
        // session's save eligibility. Fatal reader refusals also change revision.
        entry_save_allowed =
            entry_previous_save_allowed && gameSession->WorldRevision() == entry_world_revision;
        entry_geometry.reset();
        entry_load_snapshot.reset();
        entry_worker_started = false;
        entry_adoption_started = false;
        entry_worker_error.clear();
        entry_preset.clear();
        if (g_loading_visualizer)
            g_loading_visualizer->EndVisualization();
        const auto drained = std::chrono::steady_clock::now();
        if (entry_stage_started != std::chrono::steady_clock::time_point{}) {
            LUMINUMBRA_CORE_INFO(
                "World entry stage: {} ms={:.3f} interrupted=true",
                Luminumbra::Client::WorldEntryStageName(world_entry.stage()),
                std::chrono::duration<double, std::milli>(drained - entry_stage_started).count());
            entry_stage_started = {};
        }
        LUMINUMBRA_CORE_INFO(
            "World entry stage: Entry cleanup ms={:.3f}",
            std::chrono::duration<double, std::milli>(drained - drain_started).count());
        return WorldEntryResult::Complete;
    };
    auto return_entry_to_menu = [&]() {
        release_player_controller();
        SetGameState(window, gameStateManager, GameState::MAIN_MENU);
        if (g_uiManager)
            g_uiManager->RequestLoadDocument("main_menu.rml");
    };
    auto run_entry_stage = [&](WorldEntryStage stage, const EntryRequest& request) {
        switch (stage) {
            case WorldEntryStage::Validate: {
                if (!entry_validation_started) {
                    if (!request.create) {
                        try {
                            Measurement::require_workload_world_load(
                                benchmark_v4, request.id, benchmark_created_world_id);
                        } catch (const std::exception& error) {
                            refuse_world_entry(error.what(), false);
                            return WorldEntryResult::Failed;
                        }
                    }
                    entry_validation_started = true;
                    // The state machine retains this owned request through the
                    // worker and cancellation drain; no form or DOM references.
                    // Snapshot inputs are copied before dispatch; the worker never
                    // reads session authority or a mutable saved-digest string.
                    entry_cpu_job = jobSystem.dispatch_batch(
                        {[&,
                          entry_request = &request,
                          save_directory = gameSession->GetWorldSaveDir(),
                          saved_digest = benchmark_saved_world_digest,
                          options = gameSession->CaptureWorldPreparationOptions(),
                          stop = entry_stop.get_token()]() mutable {
                            const auto started = std::chrono::steady_clock::now();
                            try {
                                entry_preset = entry_request->create
                                                   ? build_world_preset(entry_request->name,
                                                                        entry_request->world_type,
                                                                        entry_request->params)
                                                   : std::string{};
                                entry_worker_error = game_asset_startup_error.empty()
                                                         ? VerifyGameAssets(root_dir)
                                                         : game_asset_startup_error;
                                if (entry_worker_error.empty() && benchmark_v4 &&
                                    !entry_request->create)
                                    entry_load_snapshot =
                                        std::make_unique<Measurement::VerifiedSaveSnapshot>(
                                            save_directory, saved_digest, entry_request->id, stop);
                                if (entry_worker_error.empty() && !stop.stop_requested()) {
                                    if (entry_request->create) {
                                        options.hunters_attack = entry_request->hunters_attack;
                                        entry_prepared_world =
                                            Luminumbra::world::GameSession::PrepareWorldCreation(
                                                options,
                                                entry_request->name,
                                                entry_request->seed,
                                                entry_request->world_type,
                                                entry_preset.empty() &&
                                                        !scenario_config.preset_json_override
                                                    ? nullptr
                                                    : &entry_preset,
                                                Luminumbra::world::TerrainPresetUse::NewWorld,
                                                {},
                                                stop);
                                    } else {
                                        if (entry_load_snapshot)
                                            options.save_root = entry_load_snapshot->root();
                                        entry_prepared_world =
                                            Luminumbra::world::GameSession::PrepareWorldLoad(
                                                options, entry_request->id, stop);
                                    }
                                    entry_worker_error =
                                        Luminumbra::world::GameSession::WorldPreparationError(
                                            *entry_prepared_world);
                                }
                            } catch (const std::exception& error) {
                                entry_worker_error = error.what();
                            } catch (...) {
                                entry_worker_error = "Could not validate world content.";
                            }
                            entry_validation_complete = true;
                            LUMINUMBRA_CORE_INFO(
                                "World entry stage: Validate content worker_ms={:.3f}",
                                std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - started)
                                    .count());
                        }});
                    return WorldEntryResult::Pending;
                }
                if (entry_cpu_job.counter &&
                    entry_cpu_job.counter->load(std::memory_order_acquire) != 0)
                    return WorldEntryResult::Pending;
                jobSystem.wait(entry_cpu_job);
                entry_cpu_job = {};
                const auto error = !entry_validation_complete
                                       ? std::string("Could not schedule world validation.")
                                       : (entry_worker_error.empty() ? game_content_error(true)
                                                                     : entry_worker_error);
                if (!error.empty()) {
                    refuse_world_entry(error, false);
                    return WorldEntryResult::Failed;
                }
                break;
            }
            case WorldEntryStage::DrainReaders:
                wait_for_world_entry_readers();
                break;
            case WorldEntryStage::OpenWorld: {
                const bool opened = gameSession->AdoptPreparedWorld(
                    entry_prepared_world, request.create ? &entry_artifacts : nullptr);
                entry_prepared_world.reset();
                finish_world_replacement();
                if (!opened) {
                    refuse_world_entry(
                        request.create
                            ? "Could not create this world. Check the save location and preset."
                            : "Could not load this world.");
                    return WorldEntryResult::Failed;
                }
                if (!request.create)
                    benchmark_loaded_snapshot = std::move(entry_load_snapshot);
                break;
            }
            case WorldEntryStage::RestoreState: {
                if (!request.create)
                    break; // Loaded worlds already adopted their prepared state.
                if (!entry_restore_started) {
                    entry_restore_started = true;
                    const auto save_directory = scenario_config.restores_session_directory()
                                                    ? scenario_config.persistence_session_dir
                                                    : gameSession->GetWorldSaveDir();
                    entry_cpu_job = jobSystem.dispatch_batch(
                        {[&,
                          options = gameSession->CaptureWorldPreparationOptions(),
                          save_directory,
                          stop = entry_stop.get_token()] {
                            const auto started = std::chrono::steady_clock::now();
                            try {
                                entry_prepared_world =
                                    Luminumbra::world::GameSession::PrepareWorldState(
                                        options, save_directory, stop);
                            } catch (const std::exception& error) {
                                entry_worker_error = error.what();
                            } catch (...) {
                                entry_worker_error = "Could not restore saved world state.";
                            }
                            LUMINUMBRA_CORE_INFO(
                                "World entry stage: Restore state worker_ms={:.3f}",
                                std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - started)
                                    .count());
                        }});
                    return WorldEntryResult::Pending;
                }
                if (entry_cpu_job.counter &&
                    entry_cpu_job.counter->load(std::memory_order_acquire) != 0)
                    return WorldEntryResult::Pending;
                jobSystem.wait(entry_cpu_job);
                entry_cpu_job = {};
                if (!entry_worker_error.empty()) {
                    refuse_world_entry(entry_worker_error, false);
                    return WorldEntryResult::Failed;
                }
                const bool restored = gameSession->AdoptPreparedWorld(entry_prepared_world);
                entry_prepared_world.reset();
                if (!restored) {
                    refuse_world_entry("Could not restore saved world state.");
                    return WorldEntryResult::Failed;
                }
                break;
            }
            case WorldEntryStage::PrepareWaterfalls:
                if (!entry_worker_started) {
                    entry_worker_started = true;
                    entry_cpu_job = jobSystem.dispatch_batch({[&] {
                        const auto started = std::chrono::steady_clock::now();
                        try {
                            entry_geometry = renderPipeline.build_waterfall_geometry(
                                *gameSession->GetWorldSystem());
                        } catch (const std::exception& error) {
                            entry_worker_error = error.what();
                        } catch (...) {
                            entry_worker_error = "Could not prepare waterfall geometry.";
                        }
                        LUMINUMBRA_CORE_INFO(
                            "World entry stage: Prepare waterfall geometry worker_ms={:.3f}",
                            std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - started)
                                .count());
                    }});
                    return WorldEntryResult::Pending;
                }
                if (entry_cpu_job.counter &&
                    entry_cpu_job.counter->load(std::memory_order_acquire) != 0)
                    return WorldEntryResult::Pending;
                jobSystem.wait(entry_cpu_job);
                entry_cpu_job = {};
                if (!entry_worker_error.empty() || !entry_geometry) {
                    refuse_world_entry(entry_worker_error.empty()
                                           ? "Could not prepare waterfall geometry."
                                           : entry_worker_error,
                                       false);
                    return WorldEntryResult::Failed;
                }
                break;
            case WorldEntryStage::AdoptWaterfalls:
                if (!entry_adoption_started) {
                    if (!entry_geometry.has_value()) {
                        refuse_world_entry("Prepared waterfall geometry is unavailable.", false);
                        return WorldEntryResult::Failed;
                    }
                    renderPipeline.begin_waterfall_adoption(std::move(entry_geometry.value()));
                    entry_geometry.reset();
                    entry_adoption_started = true;
                }
                if (!renderPipeline.adopt_waterfalls())
                    return WorldEntryResult::Pending;
                break;
            case WorldEntryStage::PrepareChunks:
                finish_world_entry(true);
                break;
            case WorldEntryStage::GenerateChunks:
                return dispatch_entry_chunks();
            case WorldEntryStage::PrepareHorizon: {
                const auto horizon = prepare_entry_horizon();
                if (horizon == WorldEntryResult::Pending)
                    return horizon;
                if (horizon == WorldEntryResult::Failed) {
                    refuse_world_entry(entry_preparation.failure_message(), false);
                    return WorldEntryResult::Failed;
                }
                // Stages run on the owner thread with the GL context current, like
                // AdoptWaterfalls above. Build lazily created programs now instead of
                // mid-frame on the first frame in the world.
                renderPipeline.prewarm_lazy_programs();
                break;
            }
            case WorldEntryStage::Activate:
                if (wait_for_world_presentation()) {
                    return WorldEntryResult::Pending;
                }
                activate_loaded_world();
                // A created world starts gentle and without wildfire. A rule applies from its first
                // tick and is saved with the world.
                for (const auto& [chosen, command, name] :
                     {std::tuple{request.wildfire, "danger.wildfire 1", "Wildfire"},
                      std::tuple{request.survival, "needs.survival 1", "Survival"},
                      std::tuple{!request.players_hurt, "health.players_hurt 0", "Peace"}}) {
                    if (!request.create || !chosen)
                        continue;
                    const auto rule = gameSession->SubmitCommand(
                        command,
                        {Luminumbra::Commands::EntryPoint::Console,
                         Luminumbra::Commands::Authority::Authoritative});
                    if (rule.status != Luminumbra::Commands::Status::Queued &&
                        rule.status != Luminumbra::Commands::Status::Ok) {
                        LUMINUMBRA_CORE_ERROR("{} stays off: {}", name, rule.message);
                        if (g_uiManager)
                            g_uiManager->ShowMessage(std::string(name) +
                                                     " could not be turned on.");
                    }
                }
                if (benchmark_v4 && request.create)
                    benchmark_created_world_id = gameSession->GetMetadata().worldId;
                entry_artifacts.release();
                entry_preset.clear();
                entry_save_allowed = true;
                break;
            case WorldEntryStage::Count:
                break;
        }
        return WorldEntryResult::Complete;
    };
    renderPipeline.set_gpu_stage_attribution(frame_attribution_enabled ||
                                             !g_app.capture.render_benchmark_path.empty());
    Attribution::FrameRecorder frame_recorder(frame_csv_enabled, "logs");
    if (frame_csv_enabled && !frame_recorder.active())
        LUMINUMBRA_CORE_ERROR("Cannot open logs/frame-attribution.csv");
    std::uint64_t attribution_frame = 0;
    LUMIN_PROFILE_THREAD("Client main");
    std::uint64_t upload_warmup_wait_frames = 0;
    std::uint64_t upload_capture_wait_frames = 0;
    using Luminumbra::Rendering::UploadSettlingWait;
    UploadSettlingWait scene_upload_wait, survey_upload_wait, scan_upload_wait;
    UploadSettlingWait warmup_upload_wait, capture_upload_wait;
    Measurement::BenchmarkUploadWaitBudget warmup_upload_budget, capture_upload_budget;
    bool upload_warmup_complete = false;
    bool frame_scan_complete = false;
    bool survey_complete = false;
    bool scene_capture_complete = false;
    const auto write_capture_failure_report = [&](const std::filesystem::path& report,
                                                  const auto& write_report,
                                                  bool destination_reserved = false) {
        if (!renderPipeline.capture_diagnostics_enabled() || destination_reserved) {
            return write_report();
        }
        std::filesystem::path diagnostic_failure_image;
        std::vector<std::filesystem::path> diagnostic_failure_sidecars;
        if (g_app.capture.frame_scan_active &&
            report == std::filesystem::path(g_app.capture.frame_scan_path)) {
            diagnostic_failure_image = report;
            diagnostic_failure_image.replace_extension(".ppm");
            diagnostic_failure_sidecars = Luminumbra::Rendering::FrameScanCaptureSidecars(report);
        } else if (!g_app.capture.render_benchmark_screenshot.empty() &&
                   report == Luminumbra::Rendering::BenchmarkScreenshotFailureReport(
                                 g_app.capture.render_benchmark_screenshot)) {
            diagnostic_failure_image =
                std::filesystem::path(g_app.capture.render_benchmark_screenshot);
            diagnostic_failure_sidecars = {report};
        } else {
            return write_report();
        }
        const Luminumbra::Rendering::RenderPipeline::CaptureDestinationReservation reservation(
            renderPipeline, diagnostic_failure_image, diagnostic_failure_sidecars);
        return reservation.acquired() && write_report();
    };
    const auto capture_failure = [&](const std::filesystem::path& report,
                                     const char* reason,
                                     bool destination_reserved = false) {
        exit_code = 2;
        const nlohmann::json failure{
            {"status", "failed"}, {"capture_complete", false}, {"reason", reason}};
        if (!write_capture_failure_report(
                report,
                [&] {
                    if (!Luminumbra::Rendering::WriteCaptureText(report, failure.dump(2) + "\n")) {
                        return false;
                    }
                    return true;
                },
                destination_reserved))
            LUMINUMBRA_CORE_ERROR(
                "Capture failed ({}); cannot retain report: {}", reason, report.string());
        glfwSetWindowShouldClose(window, GLFW_TRUE);
    };
    const auto wait_for_uploads = [&](UploadSettlingWait& wait,
                                      const char* phase,
                                      const std::filesystem::path& report,
                                      Measurement::BenchmarkUploadWaitBudget* frame_budget =
                                          nullptr) {
        const auto& work = renderPipeline.get_last_mesh_upload_stats();
        const auto pending = work.terrain_uploads_deferred + work.water_uploads_deferred +
                             work.asset_uploads_deferred;
        // The upload queues can drain while an admitted Ladder target still
        // has CPU builds in flight. Keep pumping within the same warmup cap.
        const bool waiting =
            wait.waiting(pending,
                         work.terrain_budget.adopted + work.water_budget.adopted +
                             work.asset_budget.adopted) ||
            (frame_budget == &warmup_upload_budget &&
             Measurement::LadderBuildsPending(renderPipeline.far_world_diagnostic()));
        if (frame_budget && (!frame_budget->observe(!waiting) || wait.failed())) {
            LUMINUMBRA_CORE_ERROR("Benchmark upload wait refused during {}", phase);
            exit_code = 2;
            glfwSetWindowShouldClose(window, GLFW_TRUE);
            return false;
        }
        if (wait.failed()) {
            const nlohmann::json failure{{"status", "failed"},
                                         {"capture_complete", false},
                                         {"reason", "render_uploads_did_not_settle"},
                                         {"phase", phase},
                                         {"settling_frames", wait.frames()},
                                         {"uploads_pending", pending}};
            if (!report.empty()) {
                if (!write_capture_failure_report(report, [&] {
                        return Luminumbra::Rendering::WriteCaptureText(report,
                                                                       failure.dump(2) + "\n");
                    }))
                    LUMINUMBRA_CORE_ERROR("Cannot retain upload failure report: {}",
                                          report.string());
            }
            LUMINUMBRA_CORE_ERROR("Capture failed during {}: render uploads did not settle", phase);
            exit_code = 2;
            glfwSetWindowShouldClose(window, GLFW_TRUE);
            return false;
        }
        return !waiting;
    };
    Luminumbra::Client::FrameLimiter frame_limiter;
    Luminumbra::Client::SteadyFrameTiming frame_timing;
    if (benchmark_v4 && graphics_state.SavePending()) {
        try {
            if (!save_graphics())
                throw std::runtime_error("cannot persist benchmark graphics settings");
            benchmark_content =
                Measurement::content_after_settings_save(benchmark_content, capture_content());
        } catch (const std::exception& error) {
            LUMINUMBRA_CORE_ERROR("Benchmark settings refused: {}", error.what());
            exit_code = 2;
            glfwSetWindowShouldClose(window, true);
        }
    }
    // Lets go of the visited world. SessionVisit calls it too, just before it replaces one.
    luminumbra::foliage::FarmingController own_farming; // while visiting
    const auto release_visited_world = [&] {
        if (!gameSession.visiting())
            return;
        g_app.hud.game->farming = own_farming;
        prepare_world_entry();
        renderPipeline.cancel_waterfall_adoption();
        release_player_controller();
        g_app.hud.game->playerRace.Grant({});
        together->DropBody();
        together->others.Forget();
        g_app.propDraws.Clear();
        prop_sounds.Attach(nullptr);
        trace_events = {};
        renderPipeline.UpdateGroundTraces(trace_events.mirror);
        g_app.hud.game->visitedAnts.Leave();
        g_app.foragers = {};
        renderPipeline.UpdateScentDecals(g_app.foragers.scentMirror);
        renderPipeline.SetDecalInstances({});
        gameSession.EndVisit();
        if (together->screen == Luminumbra::Client::VisitScreen::World) {
            together->screen = Luminumbra::Client::VisitScreen::Waiting;
            SetGamePaused(window, false);
            SetGameState(window, gameStateManager, GameState::WORLD_LOADING);
        }
    };
    const auto enter_visited_world = [&] {
        prepare_world_entry();
        renderPipeline.cancel_waterfall_adoption();
        release_player_controller();
        // The player's own world was saved when they left it. It is loaded again from there.
        entry_save_allowed = false;
        if (auto* world = gameSession->GetWorldSystem())
            world->clear_world(gameSession->GetPhysicsSystem());
        own_farming = std::exchange(g_app.hud.game->farming, {});
        together->TakeBody();
        g_app.foragers = {};
        gameSession.Visit(*together->world());
        // Every tick, because several can arrive in one frame and none may be missed.
        gameSession->SetBodyTickHooks(
            {.before = {}, .after = [&, visited = together->world()](std::uint64_t) {
                 const auto* own = together->body()->Body();
                 if (gameSession.visiting() && own)
                     Luminumbra::Client::HearOtherPlayers(
                         visited->BodyRoster(), own->ledger.state().key, g_app.audio.remoteBodies);
             }});
        finish_world_entry(true);
        entry_water_prepared = true; // The host's water arrived with the world.
        SetGameState(window, gameStateManager, GameState::WORLD_LOADING);
        renderPipeline.prewarm_lazy_programs();
    };
    const auto update_visit = [&] {
        using Luminumbra::Client::VisitScreen;
        if (!together)
            return;
        const auto next = together->Poll(
            gameStateManager.GetCurrentState() == GameState::MAIN_MENU && !world_entry.active());
        if (next == VisitScreen::World && !gameSession.visiting()) {
            together->screen = next;
            enter_visited_world();
        } else if (next == VisitScreen::None && together->screen != next) {
            together->screen = next;
            release_visited_world();
            SetGamePaused(window, false);
            SetGameState(window, gameStateManager, GameState::MAIN_MENU);
            // The page says why the visit ended, or that the world is still being saved.
            g_uiManager->RequestLoadDocument(Luminumbra::Client::VisitClient::Page());
        }
        together->Finish();
        if (const auto message = together->LinkMessage(std::chrono::steady_clock::now());
            !message.empty())
            g_uiManager->ShowMessage(message);
    };
    const auto draw_visit_loading = [&] {
        if (gameSession.visiting()) {
            const auto step = world_presentation_step();
            Luminumbra::Client::DrawLoadingOverlay(step.text,
                                                   0.95f + 0.05f * step.fraction,
                                                   static_cast<int>(step.done),
                                                   step.total,
                                                   step.unit);
        } else {
            Luminumbra::Client::DrawLoadingOverlay(
                together->Activity(), together->progress().value_or(0.0f), 0, 1, "Hosted world");
        }
        visit_loading_visible = true;
        bool leave = std::exchange(visit_cancel_pressed, false);
        if (g_app.overlay.imgui_enabled) {
            ImGui::SetNextWindowPos(ImVec2(20.0f, 20.0f));
            ImGui::Begin("Hosted world controls",
                         nullptr,
                         ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
            leave = ImGui::Button("Return to menu (Esc)") || leave;
            ImGui::End();
        }
        // The player's place stays, so that they can come back.
        if (leave)
            together->Cancel();
    };
    // One loading frame of a visit. Enters the world once its presentation is ready.
    const auto load_visit = [&] {
        const bool waiting = !gameSession.visiting() || wait_for_world_presentation();
        if (gameSession.visiting()) {
            // The preload draw is never presented as an in-game frame.
            window_host.clear();
            // A returning player is not at the spawn point.
            if (const auto* body = together->body()->Body())
                g_camera->Position = glm::vec3(body->ledger.state().position_mm[0],
                                               body->ledger.state().position_mm[1],
                                               body->ledger.state().position_mm[2]) /
                                         1000.0f +
                                     glm::vec3(0.0f, 1.6f, 0.0f);
        }
        if (waiting)
            draw_visit_loading();
        else
            activate_loaded_world();
    };
    if (g_uiManager && !scenario_config.active() && !benchmark_v4 && !g_app.capture.automated() &&
        Luminumbra::Client::VisitClient::SwitchedOn()) {
        Luminumbra::Client::VisitClientConfig config;
        config.root_path = root_path_str;
        config.packages_path = path_options.packages.string();
        config.own_directory = gameSession->GetSaveRootPath();
        config.directory = config.own_directory / "multiplayer";
        config.before_release = release_visited_world;
        config.character = g_app.hud.game->playerRace.id();
        together = std::make_unique<Luminumbra::Client::VisitClient>(
            std::move(config),
            serverBrowser,
            *g_uiManager,
            Luminumbra::Client::ClientDiscoveryIdentity(
                gameSession->SystemConfigIdentity(Luminumbra::world::WorldCalendar{})));
    }
    // Automated runs never contact a store platform.
    Luminumbra::Client::Platform::PlatformSession platformSession(
        scenario_config.active() || g_app.capture.automated()
            ? std::make_unique<Luminumbra::Client::Platform::NullPlatformServices>()
            : Luminumbra::Client::Platform::CreatePlatformServices());
    while (!glfwWindowShouldClose(window)) {
        // Cover event polling, scenario driving and nested sweep renders. Scope
        // exit restores live input on completion, early exit and exceptions.
        const UiInputRouter::GameplayInputHold sweep_input_hold(
            uiInputRouter, scenario_config.world_visual_sweep() || scenario_config.temporal_audit);
        LUMIN_PROFILE_FRAME_N("Client");
        // Release weather before any frame writer, including menu previews.
        authoringPreview.Restore(renderPipeline);
        if (!startup.accepts(boot.generation))
            break;
        if (!Rhi::current_device().loss().empty()) {
            // Leaves as usual, so the world is saved. A measured run must not go on with
            // another renderer than the one it was started for.
            exit_code = 1;
            if (!hidden_window && !scenario_config.active() && !g_app.capture.automated() &&
                !runtime_boot_recorder.enabled())
                backend_restart.request();
            break;
        }
        if (benchmark_v4 && Luminumbra::Filesystem::capture_content_paths().refused()) {
            LUMINUMBRA_CORE_ERROR("Benchmark content reference escapes inventoried trees");
            exit_code = 2;
            break;
        }
        if (benchmark_v4 && scenario_failed) {
            exit_code = 2;
            break;
        }
        MainLoopHeartbeat().fetch_add(1, std::memory_order_relaxed);
        apply_pending_graphics();
        if (graphics_state.SavePending() && graphics_state.SaveDue(glfwGetTime()))
            save_graphics();
        const auto pacing = luminumbra::core::ResolveFramePacing(
            g_systemConfig.user().vsync, g_systemConfig.user().frame_cap, pacing_overrides);
        // Excluded from work buckets: wait before all frame/CPU/telemetry timers.
        // Delta time below still includes pacing so simulation follows real time.
        frame_limiter.pace(pacing.frame_cap, frame_timing);
        LUMIN_PROFILE_ZONE_N("Client frame");
        const auto _frameStart = std::chrono::steady_clock::now();
        renderPipeline.begin_gpu_pass_timing_presentation();
        entry_presentation_work = {};
        const Attribution::FoliageFrameScope foliage_scope(frame_attribution_enabled);
        const Luminumbra::WaterAttribution::FrameScope water_scope(frame_attribution_enabled);
        Attribution::PhaseFrameScope phase_scope(frame_attribution_enabled);
        if (inspectorFrame != std::numeric_limits<std::uint64_t>::max()) {
            ++inspectorFrame;
        }
        gpuInspection.reset();
        hudInspection.reset();
        bool inspectedRender = false;
        const double observedFrame = glfwGetTime();
        observedFrameSeconds = observedFrame - previousObservedFrame;
        previousObservedFrame = observedFrame;
        float currentFrame = (float)observedFrame;
        float deltaTime = currentFrame - lastFrame;
        lastFrame = currentFrame;
        deltaTime = benchmark_v4 ? 1.0f / 30.0f : std::min(deltaTime, 1.0f / 20.0f);
        //  CPU-submit clock starts at frame top when benchmarking.
        const bool g_rb_active = !g_app.capture.render_benchmark_path.empty();
        if (g_rb_active)
            g_rb_frame_start = std::chrono::steady_clock::now();
        const bool measuring_v3 =
            benchmark_v3 &&
            (gameStateManager.GetCurrentState() == GameState::IN_GAME ||
             (benchmark_v4 && benchmark_world_checked)) &&
            gameSession && upload_warmup_complete &&
            g_app.benchmark.warmupFrames >= g_app.capture.render_benchmark_warmup &&
            g_app.benchmark.measuredFrames < g_app.capture.render_benchmark_frames;
        Measurement::TraversalResources measured_resources;
        const auto measured_frame_id = static_cast<std::uint64_t>(
            g_app.capture.render_benchmark_warmup + g_app.benchmark.measuredFrames);
        budget_timing_frame.reset();
        far_render = {};
        tick_preparation = {};
        if (!benchmark_v3 && g_rb_active && upload_warmup_complete &&
            g_app.benchmark.measuredFrames < g_app.capture.render_benchmark_frames)
            budget_timing_frame = measured_frame_id;
        if (benchmark_v3 && !benchmark_world_checked && gameSession &&
            gameStateManager.GetCurrentState() == GameState::IN_GAME) {
            try {
                const auto saved = Luminumbra::Persistence::InspectSavedWorld(
                    gameSession->GetSaveRootPath(),
                    root_path_str,
                    gameSession->GetMetadata().worldId,
                    {},
                    Luminumbra::Persistence::SavedWorldValidation::Catalog);
                if (!saved.error.empty())
                    throw std::runtime_error(saved.error);
                if (saved.pending_recovery)
                    throw std::runtime_error("World unavailable: snapshot recovery is pending.");
                const auto preset = nlohmann::json::parse(saved.preset_json);
                const auto* world = gameSession->GetWorldSystem();
                benchmark_world_identity = {
                    {"seed", static_cast<std::uint32_t>(world->get_seed())},
                    {"preset", gameSession->GetMetadata().worldType},
                    {"preset_revision", preset.at("schema_rev")},
                    {"preset_identity", Luminumbra::Persistence::StableChecksum(preset.dump())},
                    {"content_identity",
                     std::to_string(Luminumbra::World::ComputeTerrainParamsHash(
                         world->get_params(), world->get_seed()))}};
                if (traversal &&
                    (benchmark_world_identity["seed"] != traversal->seed ||
                     benchmark_world_identity["preset"] != traversal->preset ||
                     benchmark_world_identity["preset_revision"] != traversal->presetRevision ||
                     benchmark_world_identity["preset_identity"] != traversal->presetIdentity ||
                     benchmark_world_identity["content_identity"] != traversal->contentIdentity))
                    throw std::runtime_error(
                        "traversal world seed, preset or content identity mismatch");
                benchmark_world_checked = true;
                if (benchmark_v4) {
                    if (traversal->kind == "region_crossing" &&
                        !gameSession->ActiveRegionsEnabled())
                        throw std::runtime_error("region crossing requires active regions");
                    if (traversal->kind == "menu_entry" && !g_uiManager)
                        throw std::runtime_error("menu entry requires the gameplay UI");
                }
            } catch (const std::exception& error) {
                LUMINUMBRA_CORE_ERROR("Benchmark world refused: {}", error.what());
                exit_code = 2;
                break;
            }
        }
        const auto frame_presentation = Luminumbra::Client::select_frame_presentation(
            benchmark_v4,
            benchmark_world_checked,
            static_cast<std::uint32_t>(g_app.benchmark.warmupFrames),
            static_cast<std::uint32_t>(g_app.benchmark.measuredFrames),
            static_cast<std::uint32_t>(g_app.capture.render_benchmark_warmup),
            traversal ? static_cast<std::uint32_t>(traversal->expectedTicks) : 0u,
            traversal ? static_cast<std::uint32_t>(traversal->tickRate) : 30u);
        if (frame_presentation.tick)
            Luminumbra::Client::presentation_clock().set_capture_tick(
                *frame_presentation.tick, static_cast<std::uint32_t>(traversal->tickRate));
        if (measuring_v3) {
            budget_timing_frame = measured_frame_id;
            measured_samples->append(measured_frame_id);
            benchmark_queries->begin_frame(measured_frame_id);
        }
        if (traversal && gameSession && (!benchmark_v4 || benchmark_world_checked)) {
            if (measuring_v3) {
                const auto now = std::chrono::steady_clock::now();
                if (traversal_start.time_since_epoch().count() == 0)
                    traversal_start = now;
                // One fixed simulation tick per measured frame. Wall time is observation only.
                traversal_target_tick = static_cast<int>(traversal_ticks) + 1;
            }
            if (benchmark_v4) {
                const bool succeeded = Measurement::dispatch_actions(
                    traversal->actions,
                    workload_action_index,
                    traversal_target_tick,
                    [&](const Measurement::Traversal::Action& action, bool fill) {
                        const Luminumbra::Vec3 position(static_cast<float>(action.position[0]),
                                                        static_cast<float>(action.position[1]),
                                                        static_cast<float>(action.position[2]));
                        auto* world = gameSession->GetWorldSystem();
                        try {
                            if (!world->PrepareTerrainVoxelEdit(position,
                                                                static_cast<float>(action.radius)))
                                return Measurement::ActionResult{false, 0};
                            const int modified =
                                world->EditTerrainVoxel(position,
                                                        static_cast<float>(action.radius),
                                                        fill,
                                                        gameSession->GetPhysicsSystem());
                            if (modified > 0)
                                gameSession->NotifyGroundObjectEdit(position);
                            // Tick-zero tunnel preparation may encounter already-carved air.
                            return Measurement::ActionResult{modified > 0 || action.tick == 0,
                                                             modified};
                        } catch (const std::exception& error) {
                            LUMINUMBRA_CORE_ERROR("Benchmark terrain refused: {}", error.what());
                            return Measurement::ActionResult{false, 0};
                        }
                    },
                    [&](bool main_menu) {
                        if (!session_persistence_allowed())
                            return Measurement::ActionResult{false, 0};
                        renderPipeline.wait_for_accepted_far_tile_writes();
                        const bool saved = gameSession->SaveWorld();
                        if (saved) {
                            benchmark_loaded_snapshot.reset();
                            try {
                                benchmark_saved_world_digest =
                                    Measurement::saved_world_digest(gameSession->GetWorldSaveDir());
                            } catch (const std::exception& error) {
                                LUMINUMBRA_CORE_ERROR("Benchmark save refused: {}", error.what());
                                return Measurement::ActionResult{false, 0};
                            }
                        }
                        if (saved && main_menu) {
                            prepare_world_entry();
                            release_player_controller();
                            SetGamePaused(window, false);
                            SetGameState(window, gameStateManager, GameState::MAIN_MENU);
                            g_uiManager->RequestLoadDocument("main_menu.rml");
                        }
                        return Measurement::ActionResult{saved, 0};
                    },
                    [&](bool reload) {
                        if (reload)
                            reload_interval.request(measured_frame_id,
                                                    std::chrono::steady_clock::now());
                        const std::string id = gameSession->GetMetadata().worldId;
                        start_world_load(id);
                        // Workload actions complete inside their measured frame. Loading now
                        // includes presentation, so finish that gate before the reload-residency
                        // loop (which requires IN_GAME) or the next simulation tick can run.
                        for (unsigned pass = 0;
                             pass < Luminumbra::Client::kWorldPresentationFrameDeadline &&
                             gameStateManager.GetCurrentState() == GameState::WORLD_LOADING &&
                             !glfwWindowShouldClose(window);
                             ++pass) {
                            const bool waiting = wait_for_world_presentation();
                            benchmark_queries->checkpoint_passes();
                            glfwPollEvents();
                            MainLoopHeartbeat().fetch_add(1, std::memory_order_relaxed);
                            if (glfwWindowShouldClose(window)) {
                                break;
                            }
                            if (!waiting) {
                                activate_loaded_world();
                                break;
                            }
                        }
                        if (gameStateManager.GetCurrentState() != GameState::IN_GAME ||
                            !scenario_ready) {
                            scenario_failed = true;
                            scenario_failure_reason = "world_readiness_failed";
                        }
                        if (g_uiManager)
                            g_uiManager->RequestLoadDocument("hud.rml");
                        reload_settling_pending = reload && !scenario_failed;
                        return Measurement::ActionResult{!scenario_failed, 0};
                    },
                    [&](bool open) {
                        SetGamePaused(window, open);
                        return Measurement::ActionResult{};
                    },
                    [&](bool open) {
                        g_uiManager->RequestLoadDocument(open ? "settings.rml" : "pause.rml");
                        return Measurement::ActionResult{};
                    },
                    [&](const Measurement::Traversal::Action& action,
                        const Measurement::ActionResult& result) {
                        if (measuring_v3 && result.succeeded && result.modified_chunks > 0)
                            last_edit_frame = measured_frame_id;
                        workload_action_records.append(
                            {action.tick, action.name, result.succeeded, result.modified_chunks});
                        if (!result.succeeded)
                            LUMINUMBRA_CORE_ERROR("Benchmark action failed: {}", action.name);
                    });
                if (!succeeded) {
                    exit_code = 2;
                    glfwSetWindowShouldClose(window, true);
                    break;
                }
                if (measuring_v3 && traversal->commit_and_bake == traversal_target_tick) {
                    try {
                        if (!session_persistence_allowed() || !last_edit_frame)
                            throw std::runtime_error("missing measured edit or save permission");
                        renderPipeline.wait_for_accepted_far_tile_writes();
                        const auto selection = renderPipeline.far_world_reporting_state().selection;
                        const auto policy =
                            renderPipeline.far_world_renderer().CavePolicy(selection);
                        workload_checkpoint =
                            Measurement::qualification_checkpoint(*gameSession,
                                                                  *traversal,
                                                                  *last_edit_frame,
                                                                  measured_frame_id,
                                                                  policy.requested.value());
                    } catch (const std::exception& error) {
                        LUMINUMBRA_CORE_ERROR("Benchmark checkpoint failed: {}", error.what());
                        exit_code = 2;
                        glfwSetWindowShouldClose(window, true);
                        break;
                    }
                }
            }
            const auto pose = traversal->sample(traversal_target_tick);
            if (benchmark_v4 && g_camera) {
                g_camera->Position =
                    glm::vec3(pose.position[0], pose.position[1], pose.position[2]);
                g_camera->Yaw = static_cast<float>(pose.yaw);
                g_camera->Pitch = static_cast<float>(pose.pitch);
                g_camera->updateCameraVectors();
            }
            g_app.capture.fixed_cam = true;
            g_app.capture.fixed_cam_pos =
                glm::vec3(pose.position[0], pose.position[1], pose.position[2]);
            g_app.capture.fixed_cam_yaw = static_cast<float>(pose.yaw);
            g_app.capture.fixed_cam_pitch = static_cast<float>(pose.pitch);
            if (benchmark_v4 && workload_windows.empty()) {
                workload_windows["startup"] = {
                    {"elapsed_ms",
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                               benchmark_process_start)
                         .count()}};
                observe_workload_window("startup");
                g_rb_frame_start = std::chrono::steady_clock::now();
                g_app.benchmark.previousFrameEnd = g_rb_frame_start;
            }
        }
        // runtime telemetry ( implementation note): always-on frame wall to localize
        // slideshow-on-move frames.
        double rb_menu_ms = 0.0;
        double rb_sim_ms = 0.0;     // this frame's sim-tick CPU cost
        double rb_stream_ms = 0.0;  // this frame's streaming CPU cost
        double rb_foliage_ms = 0.0; // this frame's foliage rebuild_instances cost
        double rb_ui_ms = 0.0;      // this frame's UI (RmlUi + ImGui) render cost
        double rb_render_call_ms =
            0.0; // Full render_frame wall time, including unmeasured pass CPU submission.
        double rb_render_bucket_ms = 0.0; // Excludes any nested foliage rebuilds.
        double rb_poll_ms = 0.0;          // glfwPollEvents wall time for input and window messages.
        double rb_scatter_ms = 0.0;       // Per-frame foliage chunk-scatter build (terrain/biome
                                          //  sample per renderable chunk)
        double rb_rebake_ms =
            0.0; // runtime telemetry: per-frame RebakeAllPlants (procgen plant composite re-bake)
        // Declared at loop scope (not inside the case) so the case labels below
        // don't "jump over" an initialized local (ill-formed in a switch).
        std::chrono::steady_clock::time_point _rb_sim_t0{}, _rb_stream_t0{};
        // Same jump-over-init rule: how the scenario runner drove (or fell
        // through) the IN_GAME case this frame.
        ScenarioRunner::InGameDrive scenario_drive = ScenarioRunner::InGameDrive::kFallThrough;

        if (scenario_failed) {
            exit_code = 2;
            glfwSetWindowShouldClose(window, true);
        }

        ProcessMemoryStats watermark_memory;
        uint64_t watermark_measured_bytes = 0;
        if (MemoryWatermarkExceeded(
                scenario_config, &watermark_memory, &watermark_measured_bytes)) {
            scenario_failed = true;
            scenario_failure_reason = "memory_watermark_exceeded";
            exit_code = 3;
            if (!runtime_state_recorder.write_memory_watermark(
                    "main_loop", watermark_memory, watermark_measured_bytes)) {
                LUMINUMBRA_CORE_ERROR("Memory watermark record was not written completely; the "
                                      "exceeded-watermark evidence for this run is unreliable");
            }
            runtime_state_recorder.capture("memory_watermark_exceeded",
                                           &jobSystem,
                                           gameSession.get(),
                                           &renderPipeline,
                                           scenario_frame_count,
                                           last_readiness_report);
            glfwSetWindowShouldClose(window, true);
        }

        // Scenario loop-top watchdog (world-readiness timeout -> exit 4);
        // a no-op without a runner, exactly like the moved block was
        // without an active scenario.
        if (scenario_runner) {
            scenario_runner->onLoopTop();
        }

        serverBrowser.Poll(Luminumbra::Net::DiscoveryNowMs());
        if (!entry_preparation.busy())
            update_visit();

        const auto _rb_poll_t0 = std::chrono::steady_clock::now(); // always-on (runtime telemetry)
        const double poll_phases_before = Attribution::phase_total_ms();
        const double poll_foliage_before = foliage_scope.snapshot().rebuild_ms;
        {
            LUMIN_PROFILE_ZONE_N("Input poll");
            RefreshInputOwnership(window);
            glfwPollEvents();
            RefreshInputOwnership(window);
        }
        visit_loading_visible = false; // until this frame draws it again
        rb_poll_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                               _rb_poll_t0)
                         .count();
        rb_poll_ms -= Attribution::phase_total_ms() - poll_phases_before +
                      foliage_scope.snapshot().rebuild_ms - poll_foliage_before;

        // --bake-tree-impostor: GL is ready at the loop top and the bake needs no world, so run the
        // octahedral atlas bake ONCE here (independent of game state), write the atlas + coverage
        // JSON, then exit. Placed at the loop top so it can't be skipped by a state-gated render
        // branch.
        if (!g_app.capture.bake_impostor_path.empty() && !g_app.capture.bake_impostor_done) {
            g_app.capture.bake_impostor_done = true;
            const auto bakeGrid =
                Luminumbra::Rendering::TreeAtlasFor(renderPipeline.texture_pool_meter().config)
                    .grid;
            const Luminumbra::Rendering::ImpostorBakeResult br =
                Luminumbra::Rendering::BakeTreeImpostorAtlas(
                    g_app.capture.bake_impostor_path, root_dir.string(), renderPipeline, bakeGrid);
            if (br.ok) {
                LUMINUMBRA_CORE_INFO(
                    "Impostor atlas baked -> {} ({}x{} px): mean coverage {:.3f}, min tile {:.3f}",
                    g_app.capture.bake_impostor_path,
                    br.atlas_size,
                    br.atlas_size,
                    br.mean_coverage,
                    br.min_coverage);
            } else {
                LUMINUMBRA_CORE_ERROR("Impostor bake failed: {}", br.error);
                scenario_failed = true;
                scenario_failure_reason = "Impostor bake failed: " + br.error;
                exit_code = 2;
            }
            glfwSetWindowShouldClose(window, GLFW_TRUE);
            continue;
        }

        // The framebuffer extent may be unchanged across a mode switch.
        if (g_windowState.mode_changed) {
            renderPipeline.on_window_mode_change();
            g_windowState.mode_changed = false;
        }

        // Debounced framebuffer resize: coalesce a burst
        // of drag events into one RenderPipeline::on_resize once the size has
        // settled. RmlUi (Update/Render) and ImGui (GLFW backend NewFrame)
        // re-query the framebuffer size every frame, so their viewports track
        // the new size automatically once the GL targets are reallocated here.
        if (g_windowState.resize_pending && !g_windowState.capture_pinned) {
            const double now = glfwGetTime();
            if (now - g_windowState.pending_since_seconds >= kResizeDebounceSeconds) {
                renderPipeline.on_resize(static_cast<unsigned int>(g_windowState.pending_width),
                                         static_cast<unsigned int>(g_windowState.pending_height));
                framebufferWidth = g_windowState.pending_width;
                framebufferHeight = g_windowState.pending_height;
                g_windowState.resize_pending = false;
            }
        }

        bool entry_activated_this_frame = false;
        if (world_entry.state() == WorldEntryState::Requested) {
            entry_previous_save_allowed = entry_save_allowed;
            entry_save_allowed = false;
            entry_world_revision = gameSession->WorldRevision();
            // A prior rollback failure was reported and its leftovers retained
            // on disk. They must never become artifacts of a subsequent load.
            entry_artifacts.release();
            entry_cancel_visible = false;
            world_entry_error.clear();
            entry_worker_error.clear();
            entry_stop = std::stop_source{};
            entry_prepared_world.reset();
            entry_validation_started = false;
            entry_validation_complete = false;
            entry_restore_started = false;
            entry_worker_started = false;
            entry_adoption_started = false;
            entry_stage_started = {};
            entry_stage_main_ms = 0.0;
            SetGameState(window, gameStateManager, GameState::WORLD_LOADING);
            if (g_uiManager && g_uiManager->GetContext()) {
                auto* context = g_uiManager->GetContext();
                for (int i = 0; i < context->GetNumDocuments(); ++i)
                    if (auto* document = context->GetDocument(i))
                        document->Hide();
                if (auto* focused = context->GetFocusElement())
                    focused->Blur();
            }
        }
        restore_worldgen_preview();

        if (world_entry.active()) {
            world_entry.advance(
                [&](WorldEntryStage stage, const EntryRequest& request) {
                    const auto started = std::chrono::steady_clock::now();
                    if (entry_stage_started == std::chrono::steady_clock::time_point{})
                        entry_stage_started = started;
                    WorldEntryResult result = WorldEntryResult::Failed;
                    try {
                        result = run_entry_stage(stage, request);
                    } catch (const std::exception& error) {
                        refuse_world_entry(error.what(), false);
                    }
                    const auto ended = std::chrono::steady_clock::now();
                    entry_stage_main_ms +=
                        std::chrono::duration<double, std::milli>(ended - started).count();
                    if (result != WorldEntryResult::Pending) {
                        LUMINUMBRA_CORE_INFO(
                            "World entry stage: {} ms={:.3f} main_ms={:.3f}",
                            Luminumbra::Client::WorldEntryStageName(stage),
                            std::chrono::duration<double, std::milli>(ended - entry_stage_started)
                                .count(),
                            entry_stage_main_ms);
                        entry_stage_started = {};
                        entry_stage_main_ms = 0.0;
                    }
                    return result;
                },
                drain_entry);
            entry_activated_this_frame = world_entry.state() == WorldEntryState::Ready;
            if (world_entry.state() == WorldEntryState::Failed) {
                drain_entry();
                return_entry_to_menu();
            } else if (world_entry.state() == WorldEntryState::Cancelled) {
                LUMINUMBRA_CORE_INFO("World entry cancelled.");
                return_entry_to_menu();
            }
        }

        audioManager->Update();

        const auto padGate = Luminumbra::Client::Input::MakeGamepadGate(uiInputRouter);
        Luminumbra::Client::Input::GamepadFrame gamepadFrame;
        if (!scenario_config.active()) {
            gamepadFrame = gamepadInput.Poll(padGate);
            DispatchUiNavigation(window, gamepadInput);
        }
        if (g_uiManager) {
            const bool playing = gameStateManager.GetCurrentState() == GameState::IN_GAME;
            const auto now = std::chrono::steady_clock::now();
            auto* const world = playing && gameSession ? gameSession->GetWorldSystem() : nullptr;
            if (late_world_notice.pending() && world && g_camera &&
                now - late_world_checked_at >= std::chrono::milliseconds(500)) {
                late_world_checked_at = now;
                auto* legacy = renderPipeline.legacy_far_compatibility();
                if (legacy && !late_world_diagnostics) {
                    // The horizon reports through these; the first check only turns them on.
                    late_world_diagnostics = legacy->coverage_diagnostics().enabled;
                    legacy->set_coverage_diagnostics_enabled(true);
                }
                if (!entry_water_prepared) {
                    EntryPreparationBudget work(Luminumbra::Rendering::kWaterUploadLimits);
                    entry_water_prepared = world->PrepareInitialWaterPresentationNear(
                        gameSession->GetMetadata().spawnPoint,
                        presentation_radius(),
                        false,
                        std::ref(work));
                }
                late_world_notice.observe(ObserveWorldPresentation(*world,
                                                                   renderPipeline,
                                                                   g_camera->Position,
                                                                   presentation_radius(),
                                                                   entry_water_prepared));
                if (!late_world_notice.pending() && legacy && late_world_diagnostics)
                    legacy->set_coverage_diagnostics_enabled(*late_world_diagnostics);
            }
            g_uiManager->SetStandingMessage(playing ? late_world_notice.text() : "");
            g_uiManager->Update();
            RefreshInputOwnership(window);
            if (runtime_state_recorder.audio_controls_changed()) {
                runtime_state_recorder.capture("audio_controls_observed",
                                               &jobSystem,
                                               gameSession.get(),
                                               nullptr,
                                               scenario_frame_count,
                                               last_readiness_report);
            }
            if ((world_entry.state() == WorldEntryState::Failed ||
                 world_entry.state() == WorldEntryState::Cancelled) &&
                !world_entry_error.empty()) {
                g_uiManager->ShowMessage(world_entry_error);
                world_entry_error.clear();
            }
        }
        uiHotReload.Update(); // No-op unless --ui-hot-reload enabled it; throttled to 1 second.

        // Match the original loading case: activation resets lastFrame and
        // simulation starts on the following frame, never with a loading delta.
        GameState currentState = entry_activated_this_frame ? GameState::WORLD_LOADING
                                                            : gameStateManager.GetCurrentState();
        platformSession.update(currentState);

        try {
            if (currentState != GameState::IN_GAME && g_app.audio.caves.drawn) {
                g_app.audio.caves.Silence(*audioManager);
                g_app.audio.hum.update(*audioManager, {}, false);
                g_app.audio.caves.drawn = false;
            }
            if (gameSession)
                heldDraws.Preload(readItemModels); // once, while the world loads
            if (currentState == GameState::IN_GAME && gameSession && g_localPlayer) {
                for (auto& sound :
                     hands.Update(*gameSession, g_localPlayer->Profile(), kitGround, deltaTime))
                    g_app.audio.world.handed.push_back(std::move(sound));
                showHeld();
            } else if (!entry_preparation.session_present()) {
                hands.Forget();
                heldDraws.Clear();
            }
            kitBrowser.BeginFrame(
                renderPipeline,
                currentState == GameState::IN_GAME && DeveloperUiAllowed(g_app) &&
                    developerConsole.Widgets().Visible("assets.kits"),
                currentState == GameState::IN_GAME && g_app.capture.scene_active,
                kitGround.Snapshot(currentState == GameState::IN_GAME && gameSession
                                       ? &gameSession->GetGroundObjects()
                                       : nullptr));
        } catch (const std::exception& error) {
            LUMINUMBRA_CORE_ERROR("Kit preview refused: {}", error.what());
            exit_code = 2;
            break;
        }
        if (currentState == GameState::MAIN_MENU)
            renderPipeline.set_authored_static_draws({});

        for (auto& landing : kitGround.TakeLandings()) {
            // A part that names no material has no impact sound to pick.
            if (!landing.material.empty())
                g_app.audio.world.handed.push_back(
                    {.event = {},
                     .material = std::move(landing.material),
                     .contact = Luminumbra::Client::Audio::SurfaceContact::Impact,
                     .state = {.position = glm::vec3(landing.position)}});
        }

        if (currentState == GameState::IN_GAME)
            g_app.audio.world.fires =
                Luminumbra::Client::App::HearthFires(gameSession->PlacedHearths());
        // The loose props of the world on screen, which can be somebody else's.
        auto* const shown_props = gameSession ? gameSession->Props() : nullptr;
        const bool props_heard = currentState == GameState::IN_GAME && shown_props;
        if (props_heard)
            prop_sounds.Attach(
                shown_props,
                audioManager ? audioManager->PhysicalMaterials() : nullptr,
                [&](const glm::dvec3& at) -> std::string_view {
                    const auto* const ground = gameSession->GetWorldSystem();
                    if (!ground)
                        return {};
                    const float x = static_cast<float>(at.x), z = static_cast<float>(at.z);
                    return Luminumbra::Client::Audio::GroundMaterialId(
                        ground->SurfaceVertexMaterial(x, z, ground->GetTerrainHeightAt(x, z)));
                });
        if (auto* const chests = currentState == GameState::IN_GAME && gameSession
                                     ? gameSession->PlacedContainers()
                                     : nullptr)
            std::ranges::move(Luminumbra::Client::App::ContainerSounds(
                                  chests->DrainEvents(), *chests, gameSession->Items()),
                              std::back_inserter(g_app.audio.world.handed));
        prop_sounds.Play(
            props_heard && !g_app.hud.paused, g_app.audio.world.handed, g_app.audio.props);

        // Frame audio — 3D listener, player footsteps, and the living-world
        // rain/creature-call region (app/FrameAudio.cpp).
        UpdateFrameAudio(g_app,
                         g_app.audio,
                         currentState,
                         deltaTime,
                         audioManager.get(),
                         envAudio.get(),
                         g_camera.get(),
                         g_systemConfig,
                         gameSession.get(),
                         gameSession ? &gameSession.scene() : nullptr,
                         renderPipeline,
                         scenario_config,
                         g_localPlayer ? g_localPlayer->TakeSounds()
                                       : Luminumbra::Client::BodySoundUpdate{},
                         g_localPlayer ? &g_localPlayer->State() : nullptr);
        if (currentState == GameState::IN_GAME && gameSession) {
            g_app.hud.game->hearthLooks.Update(gameSession->PlacedHearths(),
                                               gameSession->GetSimulationTickCount(),
                                               g_camera->Position,
                                               g_systemConfig.user().reduced_motion);
            g_app.hud.game->wildfireLooks.Update(std::as_const(*gameSession).GetRegistry(),
                                                 gameSession->GetSimulationTickCount(),
                                                 g_camera->Position,
                                                 gameSession->GetWeatherSystem(),
                                                 g_systemConfig.user().reduced_motion);
            g_app.components.Present(gameSession->RegisteredComponents(),
                                     std::as_const(*gameSession).GetRegistry(),
                                     renderPipeline.light_submissions(),
                                     audioManager.get(),
                                     !g_app.hud.paused && scenario_config.audio_playback_enabled());
        } else
            g_app.components.Silence(audioManager.get());

        // The frame that leaves the world stops refreshing the ants, so stop drawing them.
        if (currentState != GameState::IN_GAME)
            renderPipeline.small_fauna()->set_enabled(false);

        // One-time world-entry flourishes: the background doline/cave scan,
        // --debug-goto framing, and the lumin-crystal consume
        // (app/CaveFlourishes.cpp).
        if (currentState == GameState::IN_GAME && !g_app.hud.paused && !scenario_config.active() &&
            gameSession) {
            UpdateCaveFlourishes(
                g_app, jobSystem, *gameSession, gameSession.scene(), g_camera.get());
        }

        // mirror each forager's authoritative grid cell -> a world transform so the
        // colony has live positions, and a 10 s delivery-count heartbeat proving the double-bridge
        // actually forages in the live world (deliveries accrue => ants are completing trips).
        if (currentState == GameState::IN_GAME && !g_app.hud.paused && !scenario_config.active() &&
            gameSession) {
            // Nothing may write to a visited world, and its ants are the client's own.
            const auto& visited_ants = g_app.hud.game->visitedAnts;
            if (!gameSession.visiting()) {
                auto& freg = gameSession->GetRegistry();
                auto* fws = gameSession->GetWorldSystem();
                auto fgview = freg.view<Luminumbra::Components::ForagerComponent,
                                        const Luminumbra::Components::TransformComponent>();
                std::uint32_t totalDeliveries = 0;
                int antCount = 0;
                const int fgCells = gameSession->ScentFieldCells();
                // Perf: foragers live on discrete integer scent-grid cells, and terrain
                // height at a cell is a fixed (deterministic) function of the world. Cache height
                // by cell so the expensive GetTerrainHeightAt (full domain-warp Perlin) runs once
                // per cell, not once per ant per frame. Cleared if it grows (a new world re-keys
                // the cells).
                if (g_app.foragers.cellHeight.size() > 8192)
                    g_app.foragers.cellHeight.clear();
                for (auto e : fgview) {
                    const auto& fg = fgview.get<Luminumbra::Components::ForagerComponent>(e);
                    const auto& tf =
                        fgview.get<const Luminumbra::Components::TransformComponent>(e);
                    totalDeliveries += fg.deliveries;
                    ++antCount;
                    // Belt-and-suspenders with the ForagingSystem clamp: never map an off-grid cell
                    // to world space (a far-OOB GetTerrainHeightAt is a crash/garbage). Skip if
                    // somehow OOB.
                    if (fg.cell_x < 0 || fg.cell_x >= fgCells || fg.cell_z < 0 ||
                        fg.cell_z >= fgCells)
                        continue;
                    const float wx = gameSession->ScentCellToWorldX(fg.cell_x);
                    const float wz = gameSession->ScentCellToWorldZ(fg.cell_z);
                    Luminumbra::Vec3 ant_position{wx, tf.position.y, wz};
                    if (fws) {
                        const std::uint32_t cellKey =
                            (static_cast<std::uint32_t>(fg.cell_x) << 16) |
                            static_cast<std::uint32_t>(fg.cell_z & 0xFFFF);
                        auto it = g_app.foragers.cellHeight.find(cellKey);
                        if (it == g_app.foragers.cellHeight.end())
                            it = g_app.foragers.cellHeight
                                     .emplace(cellKey, fws->GetTerrainHeightAt(wx, wz))
                                     .first;
                        ant_position.y = it->second + 0.15f;
                    }
                    if (tf.position != ant_position) {
                        freg.patch<Luminumbra::Components::TransformComponent>(
                            e, [&](auto& transform) { transform.position = ant_position; });
                    }
                }
                if (antCount > 0) {
                    g_app.foragers.forageLog += static_cast<float>(deltaTime);
                    if (g_app.foragers.forageLog >= 10.0f) {
                        g_app.foragers.forageLog = 0.0f;
                        if (totalDeliveries != g_app.foragers.lastDeliveries) {
                            LUMINUMBRA_CORE_INFO(
                                "Forager colony: {} total deliveries (double-bridge foraging live)",
                                totalDeliveries);
                            g_app.foragers.lastDeliveries = totalDeliveries;
                        }
                    }
                }
            }

            // one-way sim->render snapshot of the deposited scent trails
            // (ch 2 = food, ch 3 = home) for the pheromone GROUND DECAL. A const Sample
            // read of the just-completed tick on this same (single) thread -> race-free;
            // the sim never reads the mirror back, so it is determinism-neutral. Gated by
            // LUMIN_SCENT_DECAL so the default render stays byte-identical until opted in.
            if (!g_app.foragers.scentDecalInitialized) {
                g_app.foragers.scentDecal = Luminumbra::Rendering::ScentDecalEnabled(
                    Luminumbra::Core::ReadEnvironment("LUMIN_SCENT_DECAL"));
                g_app.foragers.scentDecalInitialized = true;
            }
            if (g_app.foragers.scentDecal) {
                const auto* field =
                    visited_ants.settled() ? &visited_ants.field() : gameSession->GetScentField();
                if (field) {
                    const float strongest = Luminumbra::Client::ShowScentTrails(
                        g_app.foragers.scentMirror,
                        *field,
                        visited_ants.settled() ? visited_ants.ground()
                                               : Luminumbra::Client::AntGroundOf(*gameSession));
                    // Calibration diagnostic: the decal shader's u_scentScale wants ~1/peak.
                    if ((g_app.foragers.scentLog++ % 15) == 0)
                        LUMINUMBRA_CORE_INFO("Scent decal: peak trail value = {:.4f}", strongest);
                } else {
                    g_app.foragers.scentMirror.valid = false;
                }
                renderPipeline.UpdateScentDecals(
                    g_app.foragers.scentMirror); // upload before render_frame
            }
        }

        if (g_app.overlay.imgui_enabled) {
            Luminumbra::Rendering::Rhi::ImGuiBackend::new_frame();
            auto& flags = ImGui::GetIO().ConfigFlags;
            if (uiInputRouter.NavigationOwner() == InputOwner::Developer)
                flags |= ImGuiConfigFlags_NavEnableKeyboard;
            else
                flags &= ~ImGuiConfigFlags_NavEnableKeyboard;
            ImGui_ImplGlfw_NewFrame();
            if (frame_presentation.imgui_delta)
                ImGui::GetIO().DeltaTime = *frame_presentation.imgui_delta;
            ImGui::GetStyle().FontScaleMain = inputSettings.FontScale();
            ImGui::NewFrame();
            RefreshInputOwnership(window);
        }

        const bool timelapse_waiting =
            g_app.capture.timelapse_frames > 0 && !timelapse_presentation_ready;
        // Regional animals appear in simulated ticks, so the world runs until one can be framed.
        const bool seeking_wildlife = timelapse_waiting && currentState == GameState::IN_GAME &&
                                      PhotographsWildlife(g_app, gameSession.get()) &&
                                      !timelapse_mode_prepared &&
                                      !timelapse_presentation_gate.waiting();
        const bool timelapse_held = timelapse_waiting && !seeking_wildlife;
        const bool fixed_view_capture = benchmark_v3 && !traversal &&
                                        g_app.capture.profile_fly_seconds <= 0.0 &&
                                        g_app.capture.timelapse_frames <= 0;
        const bool simulate_frame = !timelapse_held && !scenario_config.temporal_audit &&
                                    Measurement::frame_simulation_enabled(benchmark_v4,
                                                                          traversal.has_value(),
                                                                          fixed_view_capture,
                                                                          measuring_v3,
                                                                          g_app.hud.paused,
                                                                          g_app.capture.timeScale);
        // Preserve the historical frame-driven behavior outside benchmark capture.
        const bool advance_frame_simulation =
            !timelapse_held && !scenario_config.temporal_audit && (!g_rb_active || simulate_frame);
        switch (currentState) {
            case GameState::WORLD_LOADING: {
                window_host.begin_frame();
                window_host.clear({0.01f, 0.02f, 0.05f, 1.0f});
                if (entry_activated_this_frame)
                    break;
                if (together && together->screen != Luminumbra::Client::VisitScreen::None) {
                    load_visit();
                } else if (world_entry.active()) {
                    constexpr auto stages =
                        static_cast<std::size_t>(Luminumbra::Client::WorldEntryStage::Count);
                    if (world_entry.stage() == Luminumbra::Client::WorldEntryStage::Activate) {
                        const auto step = world_presentation_step();
                        Luminumbra::Client::DrawLoadingOverlay(
                            step.text,
                            world_entry.progress() + step.fraction / static_cast<float>(stages),
                            static_cast<int>(step.done),
                            step.total,
                            step.unit);
                    } else {
                        Luminumbra::Client::DrawLoadingOverlay(
                            Luminumbra::Client::WorldEntryStageName(world_entry.stage()),
                            world_entry.progress(),
                            static_cast<int>(world_entry.stage()),
                            stages,
                            "Stages complete");
                    }
                    if (g_app.overlay.imgui_enabled) {
                        ImGui::SetNextWindowPos(ImVec2(20.0f, 20.0f));
                        ImGui::Begin("World entry controls",
                                     nullptr,
                                     ImGuiWindowFlags_AlwaysAutoResize |
                                         ImGuiWindowFlags_NoSavedSettings);
                        if (ImGui::Button("Return to menu (Esc)"))
                            world_entry.cancel_input(true);
                        const auto button_min = ImGui::GetItemRectMin();
                        const auto button_max = ImGui::GetItemRectMax();
                        entry_cancel_bounds =
                            ImVec4(button_min.x, button_min.y, button_max.x, button_max.y);
                        entry_cancel_visible = ImGui::IsItemVisible();
                        ImGui::End();
                    }
                } else {
                    // Automated boot callers retain their existing loading path.
                    const auto dispatched = dispatch_entry_chunks();
                    const float progress =
                        g_app.loading.initial_chunks_to_load.empty()
                            ? 1.0f
                            : static_cast<float>(g_app.loading.generation_dispatch_index) /
                                  static_cast<float>(g_app.loading.initial_chunks_to_load.size());
                    if (g_loading_visualizer)
                        g_loading_visualizer->UpdateAndRender(
                            deltaTime,
                            "CONSTRUCTING WORLD GEOMETRY...",
                            progress,
                            g_app.loading.generation_dispatch_index,
                            g_app.loading.initial_chunks_to_load.size());
                    if (dispatched == Luminumbra::Client::WorldEntryResult::Complete) {
                        const auto horizon = prepare_entry_horizon();
                        if (horizon == WorldEntryResult::Pending)
                            break;
                        if (horizon == WorldEntryResult::Failed) {
                            entry_save_allowed = false;
                            if (g_loading_visualizer)
                                g_loading_visualizer->EndVisualization();
                            SetGameState(window, gameStateManager, GameState::MAIN_MENU);
                            if (g_uiManager)
                                g_uiManager->RequestLoadDocument("main_menu.rml");
                            refuse_world_entry(entry_preparation.failure_message(), false);
                            break;
                        }
                        const bool waiting = wait_for_world_presentation();
                        // The preload draw is never presented as an in-game frame.
                        window_host.clear();
                        if (waiting) {
                            const auto step = world_presentation_step();
                            Luminumbra::Client::DrawLoadingOverlay(step.text,
                                                                   0.95f + 0.05f * step.fraction,
                                                                   static_cast<int>(step.done),
                                                                   step.total,
                                                                   step.unit);
                        } else {
                            activate_loaded_world();
                        }
                    }
                }
                break;
            }

            case GameState::IN_GAME:
                if (gameSession.visiting()) {
                    // The visit steps this world. Only send input and look at the result.
                    if (g_localPlayer) {
                        if (padGate.revision != uiInputRouter.Revision() ||
                            !uiInputRouter.GameplayAllowed())
                            gamepadFrame = {};
                        if (gamepadFrame.pressed.test(static_cast<std::size_t>(
                                Luminumbra::Client::InputAction::ToggleFreeCamera))) {
                            SetFreeCamera(window, true);
                            gamepadFrame = {};
                        }
                        g_app.hud.freeCamera.ShowPlayer(*g_camera);
                        g_localPlayer->Host().ApplyGamepadFrame(gamepadFrame, deltaTime);
                    }
                    follow_visiting_player();
                    if (g_localPlayer)
                        g_localPlayer->Present(deltaTime);
                    present_own_body(deltaTime);
                    const auto* own = together->body()->Body();
                    g_app.hud.game->visitors.Use(&g_app.hud.game->characters,
                                                 g_app.hud.game->playerRace.id());
                    // Each player is drawn as the race that the host gave it.
                    for (const auto& entry : gameSession->BodyRoster().entries())
                        if (const auto race = together->Character(entry.ledger.state().key.id);
                            !race.empty())
                            g_app.hud.game->visitors.SetRace(entry.ledger.state().key, race);
                    together->others.UseFigures(&g_app.hud.game->visitors);
                    // Each model asks for the wall pull with the probe of its own race and stance.
                    together->others.UseWallProbe([physics = gameSession->GetPhysicsSystem(),
                                                   visitors = &g_app.hud.game->visitors,
                                                   table = &g_app.hud.game->playerRace.Table()](
                                                      const luminumbra::body::BodyKey& key,
                                                      const glm::vec3& feet,
                                                      const glm::quat& turn,
                                                      std::size_t posture) {
                        return physics && Luminumbra::Client::OwnBody::WallAheadOf(
                                              *physics,
                                              feet,
                                              turn * glm::vec3(0.0f, 0.0f, 1.0f),
                                              luminumbra::game::WallProbeOf(
                                                  table->Find(visitors->RaceOf(key)), posture));
                    });
                    together->others.Update(
                        gameSession.scene(),
                        gameSession->BodyRoster(),
                        own ? std::optional(own->ledger.state().key) : std::nullopt,
                        deltaTime,
                        static_cast<float>(gameSession->GetSimulationClock().fixed_dt()),
                        g_localPlayer ? &g_localPlayer->Profile() : nullptr);
                    HearVisitDeeds(*together,
                                   *gameSession,
                                   audioManager.get(),
                                   g_app.audio.world.gaps,
                                   g_app.audio.world.handed);
                    if (g_app.worldDressing.visitedWildlife) {
                        UpdateVisitedWildlife(g_app.worldDressing.visited,
                                              gameSession.scene(),
                                              gameSession->GetRegistry(),
                                              gameSession->GetSpeciesTable(),
                                              g_app.worldDressing.wildlife,
                                              deltaTime,
                                              g_camera->Position,
                                              &g_app.worldDressing.wildlifeContacts);
                    }
                    break;
                }
                // Prepare before the local character driver as well as the rigid-body
                // step below. Render camera/streaming inputs never enter this horizon.
                if (!scenario_config.temporal_audit && advance_frame_simulation &&
                    !scenario_config.networked_session_smoke()) {
                    if (gameSession->SimulationHostIntegrationEnabled() && g_localPlayer) {
                        gameSession->SetLocalPlayerSimulationPosition(
                            g_localPlayer->Host().GetPosition(), g_localPlayer->Walking());
                    }
                    if (gameSession->GetPhysicsSystem()) {
                        if (!gameSession->PrepareSimulationCollisions(
                                std::numeric_limits<std::uint64_t>::max())) {
                            Luminumbra::Client::PollSessionFault(
                                *gameSession, [&] { glfwSetWindowShouldClose(window, GLFW_TRUE); });
                            Luminumbra::Client::SaveSessionWhenDue(gameSession.get(),
                                                                   session_persistence_allowed());
                            break; // Leave this frame's simulation unconsumed on refusal.
                        }
                    }
                }
                // Scenario driving (the persistence phase + the per-scenario
                // camera/scene drivers) runs behind the ScenarioRunner seam.
                // kBreakCase preserves the persistence phase's original
                // `break;` out of this case; kHandled skips the non-scenario
                // branches below exactly like the original else-if chain did.
                scenario_drive = scenario_runner && !timelapse_waiting
                                     ? scenario_runner->onGameStateInGame(deltaTime)
                                     : ScenarioRunner::InGameDrive::kFallThrough;
                if (scenario_drive == ScenarioRunner::InGameDrive::kBreakCase) {
                    break;
                }
                if (scenario_config.temporal_audit) {
                    // All remaining presentation consumers use the protocol delta.
                    deltaTime = static_cast<float>(scenario_config.temporal_presentation_delta);
                }
                if (scenario_drive == ScenarioRunner::InGameDrive::kFallThrough &&
                    g_app.capture.profile_fly_seconds > 0.0 && g_localPlayer && g_camera &&
                    advance_frame_simulation) {
                    // runtime telemetry (--profile-fly): drive the player FORWARD at a constant
                    // noclip speed in normal-play mode so the SLOWFRAME logger captures a
                    // representative MOVING cost without the time-based scenario camera's
                    // teleport-under-load feedback. deltaTime is clamped (<=50ms) so per-frame
                    // movement stays bounded even on a slow frame → no teleport/active-set
                    // explosion. A slow yaw drift sweeps varied terrain (rivers/biomes). Self-exits
                    // after g_app.capture.profile_fly_seconds. UpdateNoclip directly advances
                    // position (bypasses physics); streaming anchor = GetPosition follows.
                    if (!g_app.profileFly.initialized) {
                        g_app.profileFly.start = glfwGetTime();
                        g_app.profileFly.initialized = true;
                        g_app.profileFly.path.start(g_app.capture.profile_fly_seconds);
                        LUMINUMBRA_CORE_INFO("PROFILEFLY start seconds={:.3f}",
                                             g_app.capture.profile_fly_seconds);
                    }
                    const double elapsed = glfwGetTime() - g_app.profileFly.start;
                    g_app.profileFly.elapsed = elapsed;
                    g_camera->Yaw =
                        static_cast<float>(std::fmod(elapsed * 6.0, 360.0)); // ~1 rev / 60s
                    g_camera->Pitch = 0.0f;
                    g_camera->updateCameraVectors();
                    glm::vec3 fwd(g_camera->Front.x, 0.0f, g_camera->Front.z);
                    if (glm::length(fwd) > 1e-4f)
                        fwd = glm::normalize(fwd);
                    g_localPlayer->Host().ProfileFly(deltaTime, fwd);
                    if (elapsed > g_app.capture.profile_fly_seconds) {
                        g_app.profileFly.completed = true;
                        glfwSetWindowShouldClose(window, true);
                    }
                } else if (scenario_drive == ScenarioRunner::InGameDrive::kFallThrough &&
                           g_localPlayer && !benchmark_v4 && advance_frame_simulation) {
                    auto& host = g_localPlayer->Host();
                    // A callback or a newly focused widget may have changed
                    // ownership since the poll. Never apply that stale sample.
                    if (padGate.revision != uiInputRouter.Revision() ||
                        !uiInputRouter.GameplayAllowed())
                        gamepadFrame = {};
                    if (gamepadFrame.connected_event)
                        LUMINUMBRA_CORE_INFO("Gamepad connected ({} backend)",
                                             gamepadInput.BackendName());
                    if (gamepadFrame.disconnected_event)
                        LUMINUMBRA_CORE_INFO("Gamepad disconnected");
                    if (gamepadFrame.pressed.test(static_cast<std::size_t>(
                            Luminumbra::Client::InputAction::ToggleFreeCamera))) {
                        SetFreeCamera(window, true);
                        gamepadFrame = {};
                    }
                    if (g_camera)
                        g_app.hud.freeCamera.ShowPlayer(*g_camera);
                    if (g_app.hud.game->bodyShot.enabled() && g_camera)
                        g_app.hud.game->bodyShot.Drive(
                            *g_localPlayer,
                            *gameSession,
                            *g_camera,
                            g_app.hud.game->playerRace.Body().speeds_mm_s,
                            deltaTime);
                    else
                        host.ApplyGamepadFrame(gamepadFrame, deltaTime);
                    host.UpdateNoclip(deltaTime); // live input uses current ownership
                }
                if (g_app.capture.timelapse_moon && g_camera && gameSession) {
                    // Stream above the spawn canopy. Aim after the simulation tick and clock pin.
                    const auto sp = gameSession->GetMetadata().spawnPoint;
                    g_camera->Position = glm::vec3(sp.x, sp.y + 30.0f, sp.z);
                } else if (g_app.hud.game->wildlifeCapture.shot && g_camera) {
                    // Aimed after the simulation tick (WildlifeCapture::Frame). Stream around it
                    // here.
                    g_camera->Position = g_app.hud.game->wildlifeCapture.shot->camera;
                } else if (g_app.capture.timelapse_frames > 0 && g_camera && gameSession &&
                           !g_app.hud.game->bodyShot.enabled()) {
                    // FIXED timelapse camera: elevated, looking down at the grove around spawn.
                    // NOT tied to the (settling) player physics, so it can never fall through the
                    // world -- and it frames the plants instead of whatever the avatar sees.
                    const auto sp = gameSession->GetMetadata().spawnPoint;
                    // Growth captures frame a tighter view of the hero cluster in front; otherwise
                    // an elevated look over the grove.
                    const bool showcase = g_app.capture.timelapse_grow ||
                                          g_app.capture.timelapse_season ||
                                          g_app.capture.timelapse_simgrow;
                    // Ecology demo: a HIGH, wide, near-top-down look over the whole field so
                    // the herd scattering away from the predator (and the predator weaving
                    // toward the nearest prey) reads as clear motion across the ground, and
                    // nobody runs out of frame as they spread.
                    const auto plantView =
                        Luminumbra::TimelapseVista::PlantFraming({sp.x, sp.y, sp.z});
                    const glm::vec3 camPos =
                        g_app.capture.timelapse_vista
                            ? Luminumbra::TimelapseVista::VistaFraming(glm::vec3(sp.x, sp.y, sp.z))
                                  .position
                        : g_app.capture.timelapse_rain
                            ? glm::vec3(sp.x + 2.0f,
                                        sp.y + 16.0f,
                                        sp.z + 26.0f) // elevated overlook for rain pooling
                        : g_app.capture.timelapse_dig
                            ? glm::vec3(sp.x + 10.0f,
                                        sp.y + 6.0f,
                                        sp.z + 10.0f) // close, low 3/4 look at the crater
                        : g_app.capture.timelapse_fire
                            ? glm::vec3(
                                  sp.x, sp.y + 34.0f, sp.z + 36.0f) // high look over the burn patch
                        : g_app.capture.timelapse_creatures
                            ? glm::vec3(sp.x, sp.y + 30.0f, sp.z + 30.0f)
                        : showcase
                            ? plantView.position
                            : Luminumbra::TimelapseVista::GroveFraming(glm::vec3(sp.x, sp.y, sp.z))
                                  .position;
                    const glm::vec3 target =
                        g_app.capture.timelapse_vista
                            ? Luminumbra::TimelapseVista::VistaFraming(glm::vec3(sp.x, sp.y, sp.z))
                                  .target
                        : g_app.capture.timelapse_rain
                            ? glm::vec3(sp.x,
                                        sp.y - 2.0f,
                                        sp.z) // look down over the filling valley
                        : g_app.capture.timelapse_dig
                            ? glm::vec3(sp.x, sp.y - 3.0f, sp.z) // the deepening crater at spawn
                        : g_app.capture.timelapse_fire      ? glm::vec3(sp.x, sp.y, sp.z)
                        : g_app.capture.timelapse_creatures ? glm::vec3(sp.x, sp.y, sp.z - 8.0f)
                        : showcase
                            ? plantView.target
                            : Luminumbra::TimelapseVista::GroveFraming(glm::vec3(sp.x, sp.y, sp.z))
                                  .target;
                    const glm::vec3 d = glm::normalize(target - camPos);
                    g_camera->Position = camPos;
                    g_camera->Yaw = glm::degrees(std::atan2(d.z, d.x));
                    if (g_app.capture.timelapse_vista) {
                        g_camera->Yaw += Luminumbra::TimelapseVista::PanYawOffset(
                            g_app.capture.timelapse_pan, g_app.capture.timelapse_captured);
                    }
                    g_camera->Pitch = glm::degrees(std::asin(std::clamp(d.y, -1.0f, 1.0f)));
                    g_camera->updateCameraVectors();
                }
                //  money shot: once the world has settled (water filled), anchor the camera on
                // the deepest real water cell and frame it from a low side vantage looking toward
                // the bank we'll breach. Computed once; the carve happens in the capture/advance
                // block.
                if (g_app.capture.timelapse_drain && g_camera && gameSession &&
                    gameSession->GetWorldSystem() &&
                    (timelapse_mode_prepared || !timelapse_presentation_gate.waiting())) {
                    auto* ws = gameSession->GetWorldSystem();
                    if (!g_app.capture.drain_state.init) {
                        // Anchor on a real SHORELINE — deep water beside a tall DRY bank — so
                        // cutting the bank floods the dry side (verified by the rising
                        // inland-volume probe below).
                        Luminumbra::Vec3 wp;
                        float tlx = 0.0f, tlz = 1.0f, wsurf = 0.0f, bank = 0.0f;
                        if (ws->debug_find_shoreline(wp, tlx, tlz, wsurf, bank)) {
                            g_app.capture.drain_state.P = wp;
                            g_app.capture.drain_state.dhx = tlx;
                            g_app.capture.drain_state.dhz = tlz;
                            g_app.capture.drain_state.surf = wsurf;
                            g_app.capture.drain_state.init = true;
                            LUMINUMBRA_CORE_INFO(
                                "Timelapse-drain: shoreline at ({:.1f},{:.1f},{:.1f}), surf {:.1f} "
                                "m, dry bank {:.1f} m, toward-land ({:.2f},{:.2f})",
                                wp.x,
                                wp.y,
                                wp.z,
                                wsurf,
                                bank,
                                tlx,
                                tlz);
                        }
                    }
                    // Sky cameras keep their framing while the drain setup still runs.
                    if (g_app.capture.drain_state.init &&
                        Luminumbra::TimelapseVista::ScenarioMayFrameCamera(
                            g_app.capture.timelapse_vista || g_app.capture.timelapse_moon)) {
                        const glm::vec3 P(g_app.capture.drain_state.P.x,
                                          g_app.capture.drain_state.P.y,
                                          g_app.capture.drain_state.P.z);
                        const glm::vec3 dh = glm::normalize(glm::vec3(
                            g_app.capture.drain_state.dhx, 0.0f, g_app.capture.drain_state.dhz));
                        const glm::vec3 side(-dh.z, 0.0f, dh.x);
                        // Frame the BASIN itself (3 m onto the bank), close + low, looking slightly
                        // down so the advancing waterline against the green slope is the clear
                        // subject.
                        const glm::vec3 basin = P + dh * 3.0f;
                        const glm::vec3 camPosD =
                            P - dh * 4.0f + side * 6.0f + glm::vec3(0.0f, 4.5f, 0.0f);
                        const glm::vec3 targetD = basin - glm::vec3(0.0f, 1.5f, 0.0f);
                        const glm::vec3 dd = glm::normalize(targetD - camPosD);
                        g_camera->Position = camPosD;
                        g_camera->Yaw = glm::degrees(std::atan2(dd.z, dd.x));
                        g_camera->Pitch = glm::degrees(std::asin(std::clamp(dd.y, -1.0f, 1.0f)));
                        g_camera->updateCameraVectors();
                    }
                }
                //  RAIN demo: once settled, turn on finite hydrology + rain, find the natural
                //  valley
                // floor (where rainfall collects), deepen it into a clear closed basin, and frame
                // it.
                if (g_app.capture.timelapse_rain && g_camera && gameSession &&
                    gameSession->GetWorldSystem() &&
                    (timelapse_mode_prepared || !timelapse_presentation_gate.waiting())) {
                    auto* ws = gameSession->GetWorldSystem();
                    if (!g_app.capture.drain_state.init) {
                        ws->SetWaterHydrology(
                            /*finite=*/true, g_app.capture.timelapse_rain_mm, /*evap=*/0);
                        Luminumbra::Vec3 vp;
                        float bed = 0.0f;
                        if (ws->debug_lowest_land_pos(vp, bed)) {
                            g_app.capture.drain_state.P = vp;
                            g_app.capture.drain_state.init = true;
                            // Deep bowl (5 m): water collects BELOW the grass line so it reads as a
                            // clear pool rather than a thin sheet hidden under grass cards; hard
                            // rain fills it high.
                            ws->EditTerrainVoxel(
                                vp, 5.0f, /*fill=*/false, gameSession->GetPhysicsSystem());
                            LUMINUMBRA_CORE_INFO("Timelapse-rain: valley basin at "
                                                 "({:.1f},{:.1f},{:.1f}), bed {:.1f} m",
                                                 vp.x,
                                                 vp.y,
                                                 vp.z,
                                                 bed);
                        }
                    }
                    // Sky cameras keep their framing while rain and the basin edit still run.
                    if (g_app.capture.drain_state.init &&
                        Luminumbra::TimelapseVista::ScenarioMayFrameCamera(
                            g_app.capture.timelapse_vista || g_app.capture.timelapse_moon)) {
                        const glm::vec3 P(g_app.capture.drain_state.P.x,
                                          g_app.capture.drain_state.P.y,
                                          g_app.capture.drain_state.P.z);
                        const glm::vec3 camPosR = P + glm::vec3(11.0f, 9.0f, 11.0f);
                        const glm::vec3 dd =
                            glm::normalize((P - glm::vec3(0.0f, 1.0f, 0.0f)) - camPosR);
                        g_camera->Position = camPosR;
                        g_camera->Yaw = glm::degrees(std::atan2(dd.z, dd.x));
                        g_camera->Pitch = glm::degrees(std::asin(std::clamp(dd.y, -1.0f, 1.0f)));
                        g_camera->updateCameraVectors();
                    }
                }
                if (g_app.capture.timelapse_frames > 0 && !timelapse_mode_prepared &&
                    !seeking_wildlife && !timelapse_presentation_gate.waiting()) {
                    const bool mode_ready =
                        (!g_app.capture.timelapse_drain && !g_app.capture.timelapse_rain) ||
                        g_app.capture.drain_state.init;
                    if (mode_ready) {
                        timelapse_mode_prepared = true;
                        timelapse_presentation_gate.restart_for_view();
                    } else {
                        capture_failure(g_app.capture.timelapse_dir / "timelapse.json",
                                        "timelapse_mode_preparation_failed");
                    }
                }
                if (scenario_config.temporal_audit) {
                    // The runner owns physics and simulation ticks. Streaming and
                    // uploads may progress during held renders, with water frozen.
                    if (auto* world = gameSession->GetWorldSystem(); world && g_camera) {
                        world->update(gameSession->GetRegistry(),
                                      g_camera->Position,
                                      gameSession->GetPhysicsSystem(),
                                      /*advance_simulation=*/false);
                        world->sync_water_authority();
                    }
                    Luminumbra::Client::PollSessionFault(
                        *gameSession, [&] { glfwSetWindowShouldClose(window, GLFW_TRUE); });
                } else {
                    if (advance_frame_simulation) {
                        if (!gameSession->SimulationHostIntegrationEnabled()) {
                            if (auto* physics = gameSession->GetPhysicsSystem()) {
                                physics->update(deltaTime * g_app.capture.timeScale);
                            }
                        }
                    }
                    // fixed 30 Hz simulation tick (SimulationClock +
                    // OrderedEventBus drain) hosted by GameSession. Render,
                    // physics, and scenario paths above remain variable-dt.
                    // the networked-session scenario steps its client world
                    // through the lockstep driver's apply_and_step hook (in lockstep
                    // with the host), so the default per-frame tick + camera-anchored
                    // streaming are SKIPPED here -- ticking twice would desync from the
                    // host, and camera-anchored streaming would diverge the hashed world.
                    _rb_sim_t0 = std::chrono::steady_clock::now(); //
                    if (!scenario_config.networked_session_smoke()) {
                        if (advance_frame_simulation) {
                            if (benchmark_v4 && g_camera &&
                                !gameSession->SimulationHostIntegrationEnabled())
                                gameSession->SetLocalPlayerSimulationPosition(g_camera->Position,
                                                                              true);
                            else if (g_localPlayer)
                                gameSession->SetLocalPlayerSimulationPosition(
                                    g_localPlayer->Host().GetPosition(), g_localPlayer->Walking());
                            // A flying player wakes no region, but the picture needs its animals.
                            if (PhotographsWildlife(g_app, gameSession.get()))
                                gameSession->SetLocalPlayerSimulationPosition(
                                    gameSession->GetMetadata().spawnPoint, true);
                        }
                        if (simulate_frame) {
                            if (benchmark_v4) {
                                gameSession->TickSimulation(1.0 / traversal->tickRate);
                            } else if (traversal) {
                                while (!gameSession->GetRegionSchedulerFault() &&
                                       traversal_ticks <
                                           static_cast<std::uint64_t>(traversal_target_tick)) {
                                    const auto advanced =
                                        gameSession->TickSimulation(1.0 / traversal->tickRate);
                                    if (advanced == 0) {
                                        break; // A refused collider barrier retries next frame.
                                    }
                                    traversal_ticks += advanced;
                                }
                            } else if (g_app.capture.timeScale == 1.0f) {
                                gameSession->TickSimulation(static_cast<double>(
                                    deltaTime)); // byte-identical default (gates run here)
                            } else if (g_app.capture.timeScale > 0.0f) {
                                // host_timescale: run the sim faster/slower. Chunk into <=4-tick
                                // steps so a high scale isn't dropped by the catch-up clamp, capped
                                // per frame to keep spiral protection. Determinism holds (fixed dt
                                // per tick).
                                double simDt = static_cast<double>(deltaTime) *
                                               static_cast<double>(g_app.capture.timeScale);
                                const double kFourTicks = (1.0 / 30.0) * 4.0;
                                const int budget = static_cast<int>(
                                    std::ceil(4.0 * static_cast<double>(g_app.capture.timeScale)));
                                int ran = 0;
                                while (simDt > 1e-9 && ran < budget) {
                                    const double step = std::min(simDt, kFourTicks);
                                    const std::uint32_t t = gameSession->TickSimulation(step);
                                    simDt -= step;
                                    if (t == 0u)
                                        break; // accumulator < 1 tick this frame
                                    ran += static_cast<int>(t);
                                }
                            }
                        } // Paused captures still render and stream without simulation steps.
                        // The view follows the body committed above. Timelapse cameras are fixed.
                        if (g_localPlayer && !benchmark_v4 && advance_frame_simulation &&
                            scenario_drive == ScenarioRunner::InGameDrive::kFallThrough &&
                            !g_app.capture.timelapse_moon &&
                            (g_app.capture.timelapse_frames <= 0 ||
                             g_app.hud.game->bodyShot.enabled())) {
                            g_localPlayer->Present(deltaTime);
                            if (g_camera)
                                g_app.hud.game->bodyShot.Frame(
                                    *g_localPlayer, *g_camera, g_app.hud.game->playerRace.Body());
                        }
                        present_own_body(deltaTime);
                        developerConsole.ReportSessionResults(gameSession->TakeCommandResults());
                        Luminumbra::Client::PollSessionFault(
                            *gameSession, [&] { glfwSetWindowShouldClose(window, GLFW_TRUE); });
                        Luminumbra::Client::SaveSessionWhenDue(gameSession.get(),
                                                               session_persistence_allowed());
                        rb_sim_ms = std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - _rb_sim_t0)
                                        .count();                         //
                        _rb_stream_t0 = std::chrono::steady_clock::now(); //
                        if (gameSession->GetWorldSystem() && (g_localPlayer || g_camera)) {
                            // Anchor world streaming on the CAMERA (not the spawn-bound player)
                            // whenever a fixed, benchmark or scenario camera drives the view.
                            // Otherwise, a --cam-pos far from spawn streams around the player and
                            // the camera sees an unloaded, unlit void (the "far-camera renders
                            // black" bug). g_app.capture.fixed_cam covers the capture/showcase
                            // path; the scenario smokes keep their existing behaviour.
                            const bool cam_anchored =
                                (g_app.capture.fixed_cam || g_app.hud.game->wildlifeCapture.shot ||
                                 ((scenario_config.lod_ground_smoke() ||
                                   scenario_config.water_visual_smoke() ||
                                   scenario_config.material_visual_smoke() ||
                                   scenario_config.skybox_visual_smoke() ||
                                   scenario_config.weather_visual_smoke() ||
                                   scenario_config.cloud_shadow_smoke() ||
                                   scenario_config.precipitation_smoke() ||
                                   scenario_config.timeofday_sweep_smoke() ||
                                   scenario_config.lod_boundary_oscillation_smoke() ||
                                   scenario_config.lod_seam_arrival_smoke() ||
                                   scenario_config.player_view_smoke() ||
                                   scenario_config.world_visual_sweep() ||
                                   scenario_config.farlod_horizon_smoke() ||
                                   scenario_config.skinned_mesh_visual_smoke() ||
                                   scenario_config.creature_slice_smoke()) &&
                                  scenario_ready)) &&
                                g_camera;
                            // The body view may have moved g_camera back to
                            // the player this frame; the capture pose is reapplied later
                            // for rendering. Stream that same position now as well.
                            Luminumbra::BenchmarkPose::StreamingInputs streaming_in{};
                            streaming_in.fixed_cam = g_app.capture.fixed_cam;
                            streaming_in.fixed_cam_pos = g_app.capture.fixed_cam_pos;
                            streaming_in.benchmark_active = g_rb_active;
                            streaming_in.has_camera = g_camera != nullptr;
                            streaming_in.camera_pos =
                                g_camera ? g_camera->Position : glm::vec3(0.0f);
                            streaming_in.cam_anchored = cam_anchored;
                            streaming_in.has_player = g_localPlayer != nullptr;
                            streaming_in.player_pos = g_localPlayer
                                                          ? g_localPlayer->Host().GetPosition()
                                                          : glm::vec3(0.0f);
                            const Luminumbra::Vec3 streaming_position =
                                Luminumbra::BenchmarkPose::SelectStreamingPosition(streaming_in);
                            if (g_rb_active) {
                                g_rb_last_streaming_position = streaming_position;
                                g_rb_has_streaming_position = true;
                            }
                            gameSession->GetWorldSystem()->update(gameSession->GetRegistry(),
                                                                  streaming_position,
                                                                  gameSession->GetPhysicsSystem(),
                                                                  advance_frame_simulation);
                            // Water ran inside update(): publish its ownership now, so the next
                            // tick's scheduler and any save or hash read see a settled frame.
                            gameSession->GetWorldSystem()->sync_water_authority();
                        }
                        rb_stream_ms = std::chrono::duration<double, std::milli>(
                                           std::chrono::steady_clock::now() - _rb_stream_t0)
                                           .count(); //
                    } // end !networked_session_smoke default-tick guard
                }
                break;
            case GameState::MAIN_MENU:
                break;
            case GameState::EXITING:
                glfwSetWindowShouldClose(window, true);
                break;
            default:
                break;
        }

        const auto settle_workload_reload = [&]() {
            // Restream at the reload pose before advancing the script. All
            // work remains inside this request frame's CPU/wall/GPU interval.
            const auto pose = traversal->sample(traversal_target_tick);
            g_camera->Position = glm::vec3(pose.position[0], pose.position[1], pose.position[2]);
            g_camera->Yaw = static_cast<float>(pose.yaw);
            g_camera->Pitch = static_cast<float>(pose.pitch);
            g_camera->updateCameraVectors();
            auto* world = gameSession->GetWorldSystem();
            const Measurement::ReloadWaterPause water_pause(*world);
            Measurement::ReloadSettlingWatchdog watchdog;
            for (;;) {
                if (glfwWindowShouldClose(window) ||
                    Luminumbra::Filesystem::capture_content_paths().refused() ||
                    gameSession->GetRegionSchedulerFault() ||
                    reload_settling_passes == std::numeric_limits<std::uint64_t>::max())
                    return false;
                ++reload_settling_passes;
                world->update(gameSession->GetRegistry(),
                              g_camera->Position,
                              gameSession->GetPhysicsSystem(),
                              /*advance_simulation=*/false);
                double scatter_ms = 0, foliage_ms = 0;
                UpdateFoliageScatter(g_app,
                                     root_dir,
                                     scenario_config,
                                     g_camera.get(),
                                     gameSession.get(),
                                     renderPipeline,
                                     g_app.hud.freeCamera.active(),
                                     scatter_ms,
                                     foliage_ms);
                const auto reload_budget_begin = begin_budget_frame();
                renderPipeline.render_frame(
                    gameSession.scene(), *world, *g_camera, 0.0f, g_app.overlay.wireframe_mode);
                finish_budget_frame(reload_budget_begin);
                benchmark_queries->checkpoint_passes();
                glfwPollEvents();
                MainLoopHeartbeat().fetch_add(1, std::memory_order_relaxed);
                const auto& streaming = world->get_streaming_telemetry_stats();
                const auto& budget = world->get_last_streaming_budget_stats();
                const auto& uploads = renderPipeline.get_last_mesh_upload_stats();
                const auto* foliage = renderPipeline.foliage();
                const bool settled =
                    gameStateManager.GetCurrentState() == GameState::IN_GAME && scenario_ready &&
                    !scenario_failed &&
                    Measurement::reload_residency_observed(reload_settling_passes,
                                                           budget.update_interval_frames) &&
                    streaming.quiescent() && uploads.terrain_upload_candidates == 0 &&
                    uploads.water_upload_candidates == 0 && (!foliage || !foliage->build_pending());
                if (!watchdog.waiting(settled,
                                      {budget.active_chunks_after,
                                       budget.ready_chunks,
                                       streaming.cumulative_scheduled_meshing,
                                       foliage ? foliage->build_generation() : 0})) {
                    if (watchdog.failed()) {
                        LUMINUMBRA_CORE_ERROR(
                            "Reload streaming exceeded its settling budget or made no progress");
                        return false;
                    }
                    break;
                }
            }
            return true;
        };
        if (reload_settling_pending) {
            reload_settling_pending = false;
            if (!settle_workload_reload()) {
                scenario_failed = true;
                exit_code = 2;
                glfwSetWindowShouldClose(window, true);
                break;
            }
        }

        if (currentState != GameState::WORLD_LOADING) {
            window_host.clear();
            if (currentState == GameState::IN_GAME) {
                // World dressing: the first IN_GAME frame of a world places the
                // ambient wildlife and starts the tree, rock and bush streamer.
                // Everything here is client decoration and is never hashed.
                {
                    auto* ws = gameSession->GetWorldSystem();
                    const bool scatter_starts = !g_app.worldDressing.dispatched && ws;
                    if (scatter_starts) {
                        g_app.worldDressing.dispatched = true;
                        const Luminumbra::Vec3 anchor = gameSession->GetMetadata().spawnPoint;
                        // Each generated tree is its own scatter part (WorldScatterContent.cpp).
                        const glm::vec3 sunToward = -glm::normalize(renderPipeline.sun_direction());
                        BuildProcgenRockPalette(g_procgen, renderPipeline);
                        BuildProcgenBushPalette(g_procgen, renderPipeline);
                        // LIVING WORLD: ambient WILDLIFE for interactive play. The world
                        // had no creatures in normal play (only timelapse markers /
                        // scenario rigs). Render+client-sim only; the gated headless
                        // world_hash is the server's and is unaffected. Skipped in
                        // capture/scenario modes (they own their own creature handling).
                        const bool legacy_interactive_play =
                            Luminumbra::Client::WantsAmbientWildlife(
                                {.scenario = scenario_config.active(),
                                 .timelapse_creatures = g_app.capture.timelapse_creatures,
                                 .regional_wildlife = UsesRegionalWildlife(*gameSession),
                                 .timelapse_frames = g_app.capture.timelapse_frames,
                                 .timelapse_living = g_app.capture.timelapse_living});
                        const bool normal_play =
                            g_app.capture.feature_policy
                                .Apply(CaptureGameplayFeatures{.ambient_animals =
                                                                   legacy_interactive_play},
                                       scenario_config.no_ui)
                                .ambient_animals;
                        const bool interactive_play = normal_play && !gameSession.visiting();
                        auto pending = std::make_shared<WorldDressingPending>();
                        pending->world = ws;
                        pending->sun_toward = sunToward;
                        pending->synchronous = CompleteWorldDressing(g_app, scenario_config);
                        pending->wildlife =
                            interactive_play && g_app.hud.game->creatureSpecies.size() > 0;
                        // A visited world has its own animals. They are only drawn.
                        g_app.worldDressing.visitedWildlife =
                            normal_play && gameSession.visiting() &&
                            g_app.hud.game->creatureSpecies.size() > 0;
                        g_app.worldDressing.ambientWildlife = pending->wildlife;
                        // One-time model load (file IO — never the slow part). Failure costs
                        // the drawing, never the animals themselves.
                        if ((pending->wildlife || g_app.worldDressing.visitedWildlife) &&
                            g_app.worldDressing.wildlife.empty()) {
                            // Living animals point into the library: load it only once.
                            auto& library = g_app.worldDressing.wildlife;
                            std::vector<std::string> errors;
                            const bool loaded = Luminumbra::Client::LoadWildlife(
                                root_dir, g_app.hud.game->creatureSpecies, library, errors);
                            for (const auto& error : errors)
                                LUMINUMBRA_CORE_ERROR("Animal models: {}", error);
                            if (!loaded)
                                LUMINUMBRA_CORE_ERROR("Animals will not be drawn");
                        }
                        Luminumbra::Client::WorldDressingParams dparams;
                        dparams.anchor_x = anchor.x;
                        dparams.anchor_z = anchor.z;
                        g_app.worldDressing.regionalWildlife =
                            pending->wildlife && UsesRegionalWildlife(*gameSession);
                        dparams.compute_wildlife =
                            pending->wildlife && !g_app.worldDressing.regionalWildlife;
                        {
                            // Full control: ambient spawn count/speeds from systems.json
                            // render.creature_spawn (client-only; compiled defaults when
                            // OFF). Only the herd COUNT feeds the placement computation;
                            // the speeds/hunger are consume-side component values.
                            using SK = luminumbra::core::SysKey;
                            using SP = luminumbra::core::SysParam;
                            const bool spawnCfg = g_systemConfig.enabled(SK::RenderCreatureSpawn);
                            dparams.herd_count =
                                spawnCfg ? std::max(0,
                                                    static_cast<int>(g_systemConfig.param(
                                                        SP::SpawnHerdCount, 12.0f)))
                                         : 12;
                            pending->pred_speed =
                                spawnCfg ? g_systemConfig.param(SP::SpawnPredatorSpeed, 4.0f)
                                         : 4.0f;
                            pending->prey_speed =
                                spawnCfg ? g_systemConfig.param(SP::SpawnPreySpeed, 2.6f) : 2.6f;
                            pending->init_hunger =
                                spawnCfg ? g_systemConfig.param(SP::SpawnInitialHunger, 0.2f)
                                         : 0.2f;
                        }
                        // The EXACT queries the inline loops made — pure, thread-safe
                        // worldgen reads (the meshing workers run the same sampling
                        // concurrently), bound to the CURRENT world system. The drain
                        // contract (DrainWorldDressing before every world transition)
                        // keeps the raw ws captures from dangling.
                        Luminumbra::Client::WorldDressingCallbacks dcbs;
                        dcbs.terrain_height = [ws](float x, float z) {
                            return ws->GetTerrainHeightAt(x, z);
                        };
                        dcbs.water_level = [ws](float x, float z) {
                            return ws->WaterLevelAt(x, z);
                        };
                        dcbs.biome_name = [ws](float x, float z) -> std::string {
                            return ws->biome_table().name_for(ws->BiomeIdAt(x, z));
                        };
                        dcbs.species_for_biome = [&g_app](const std::string& biome,
                                                          std::size_t pick) -> int {
                            // Biome-appropriate species: pick among the species that
                            // inhabit the local biome (generalists included); fall back
                            // to the full roster if the biome lists none.
                            const luminumbra::ai::CreatureSpecies* sp_sel =
                                g_app.hud.game->creatureSpecies.SelectForBiome(biome, pick);
                            if (!sp_sel)
                                return static_cast<int>(pick %
                                                        g_app.hud.game->creatureSpecies.size());
                            return static_cast<int>(sp_sel -
                                                    g_app.hud.game->creatureSpecies.all().data());
                        };
                        if (pending->synchronous) {
                            pending->result =
                                Luminumbra::Client::ComputeWorldDressing(dparams, dcbs);
                        } else {
                            std::vector<Luminumbra::Job> djobs;
                            djobs.emplace_back([pending, dparams, dcbs]() {
                                pending->result =
                                    Luminumbra::Client::ComputeWorldDressing(dparams, dcbs);
                            });
                            s_worldDressingHandle = jobSystem.dispatch_batch(djobs);
                            LUMINUMBRA_CORE_INFO(
                                ": ambient wildlife placement{} dispatched to a background job",
                                dparams.compute_wildlife ? "" : " (none)");
                        }
                        s_worldDressing = std::move(pending);
                    }
                    if (ws && (scatter_starts ||
                               ws->water_seed_terrain_generation() != world_scatter_generation)) {
                        world_scatter_generation = ws->water_seed_terrain_generation();
                        auto scatter =
                            Luminumbra::Client::MakeWorldScatter(*ws,
                                                                 renderPipeline,
                                                                 g_procgen.rockTops,
                                                                 g_procgen.bushTops,
                                                                 root_dir / "data/common",
                                                                 g_app.kits.CollisionShapes());
                        scatter_content = scatter;
                        if (world_scatter)
                            world_scatter->replace(std::move(scatter));
                        else
                            world_scatter =
                                std::make_unique<Luminumbra::Client::WorldScatterStreamer>(
                                    jobSystem,
                                    gameSession.scene(),
                                    std::move(scatter),
                                    // An installed kit takes over a share of the rocks.
                                    Luminumbra::Client::ScatterRockStandIns{
                                        .place =
                                            [&kits = g_app.kits](const glm::vec3& surface) {
                                                return kits.PlaceRock(surface);
                                            },
                                        .remove =
                                            [&kits = g_app.kits](const glm::vec3& surface) {
                                                kits.RemoveRock(surface);
                                            }});
                    }
                    if (world_scatter) {
                        const auto focus =
                            g_camera ? g_camera->Position : gameSession->GetMetadata().spawnPoint;
                        // A benchmark starts full and then measures streaming as in play.
                        world_scatter->update(
                            {focus.x, focus.z},
                            CompleteWorldDressing(g_app, scenario_config) &&
                                (g_app.capture.render_benchmark_path.empty() || scatter_starts));
                    }
                    if (ws && g_localPlayer && g_uiManager && !scenario_config.active() &&
                        !benchmark_v4) {
                        if (const auto found = g_app.placeNotice.update(
                                *ws, g_localPlayer->Host().GetPosition(), deltaTime)) {
                            g_uiManager->ShowMessage(*found);
                            audioManager->PlayOneShot2D(PlaceNotice::kSound,
                                                        Luminumbra::Client::BusId::Events);
                        }
                    }
                    ConsumeWorldDressing(g_app,
                                         ws,
                                         gameSession.get(),
                                         renderPipeline,
                                         root_dir,
                                         g_procgen,
                                         g_systemConfig,
                                         s_worldDressing,
                                         s_worldDressingHandle);
                }
                // world_visual_sweep: the synchronous capture matrix runs at
                // this exact point, before the per-frame render below.
                if (scenario_runner && !timelapse_waiting) {
                    scenario_runner->onPreRenderWorldSweep();
                    renderPipeline.begin_gpu_pass_timing_presentation();
                }
                window_host.begin_frame();
                if (gameSession->GetWorldSystem() && g_camera) {
                    // The player and the streaming anchor are settled. From here on the
                    // detached view is what gets drawn.
                    UpdateFreeCamera(window, deltaTime);
                    // Release any previous clock hold before sampling live defaults.
                    renderPipeline.set_time_of_day_hold(false);
                    // Live play runs on the
                    // authoritative sim tick — season AND time-of-day become pure
                    // functions of it (no more frozen season-neutral tick 0; no more
                    // wall-clock day drift). Written FIRST each frame as the default:
                    // every scenario/scene/sweep pin below runs AFTER this and
                    // overwrites it, so all capture paths keep their exact pins.
                    {
                        const std::uint64_t sim_tick = gameSession->GetSimulationTickCount();
                        if (gameSession->ActiveRegionsEnabled() || scenario_config.temporal_audit) {
                            renderPipeline.set_world_clock(gameSession->GetWorldClock());
                        } else {
                            renderPipeline.set_render_calendar(gameSession->GetRenderCalendar());
                            renderPipeline.set_season_tick(sim_tick);
                            renderPipeline.set_time_of_day_tick(sim_tick);
                        }
                        const auto biome = gameSession->GetWorldSystem()->BiomeAtmosphereAt(
                            g_camera->Position.x, g_camera->Position.z);
                        renderPipeline.set_biome_atmosphere(biome);
                        {
                            const auto& world = *gameSession->GetWorldSystem();
                            const auto& at = g_camera->Position;
                            const auto border = world.BiomeBlendAt(at.x, at.z);
                            const auto& names = world.biome_table();
                            renderPipeline.set_look(look_follower.update(
                                {.biome = names.name_for(border.primary),
                                 .neighbor = names.name_for(border.neighbor),
                                 .neighbor_weight = border.neighbor_weight,
                                 .scene = world.IsUnderwater(at) ? "underwater"
                                          : at.y < world.GetTerrainHeightAt(at.x, at.z)
                                              ? "underground"
                                              : "",
                                 .x = at.x,
                                 .z = at.z},
                                deltaTime));
                        }
                        if (const auto* weather =
                                g_systemConfig.enabled(
                                    luminumbra::core::SysKey::RenderLiveWeather) ||
                                        pin_clear_weather
                                    ? nullptr
                                    : gameSession->GetWeatherSystem()) {
                            // Undrawn lightning still thunders, from the same strikes.
                            const auto sample = Luminumbra::Rendering::WeatherBridge::LocalSample(
                                weather->SampleAt(g_camera->Position), biome);
                            const auto* world = gameSession->GetWorldSystem();
                            g_app.weather.consumedStrikes.AdvanceTo(sim_tick);
                            Luminumbra::Client::App::ConsumeStrikeSchedule(
                                weather->StrikeSchedule(),
                                g_app.weather.consumedStrikes,
                                {.category = sample.category,
                                 .precip_intensity = sample.precip_intensity,
                                 .storm_intensity = sample.storm_intensity},
                                g_camera->Position,
                                [world](float x, float z) {
                                    return world ? world->GetTerrainHeightAt(x, z) : 0.0f;
                                },
                                observedFrame,
                                g_app.audio.pendingThunder);
                            if (audioManager && !g_app.hud.paused && !scenario_config.active())
                                g_app.audio.DispatchThunder(*audioManager, glfwGetTime());
                        }
                        // Sample live simulation weather at the camera and drive
                        // the atmosphere, world-space precipitation and cloud layer
                        // through the pure WeatherRenderBridge mapping. The
                        // render.live_weather switch is enabled in the shipped config.
                        // Scenario/scene weather pins below override by frame order.
                        if (g_systemConfig.enabled(luminumbra::core::SysKey::RenderLiveWeather)) {
                            if (const auto* live_weather =
                                    pin_clear_weather ? nullptr : gameSession->GetWeatherSystem()) {
                                const Luminumbra::Vec3 cam_pos(g_camera->Position.x,
                                                               g_camera->Position.y,
                                                               g_camera->Position.z);
                                const auto wsample =
                                    Luminumbra::Rendering::WeatherBridge::LocalSample(
                                        live_weather->SampleAt(cam_pos), biome);
                                const auto weather_state =
                                    Luminumbra::Rendering::WeatherBridge::BuildWeatherRenderState(
                                        wsample, &live_weather->SurfaceState(), biome);
                                renderPipeline.set_weather_state(weather_state);
                                if (auto* particles = renderPipeline.particles()) {
                                    particles->set_precipitation(root_dir / "data/common/particles",
                                                                 g_camera->Position,
                                                                 weather_state.rain_intensity,
                                                                 weather_state.snow_intensity);
                                    particles->set_wind(weather_state.wind_direction *
                                                        weather_state.wind_strength * 8.0f);
                                }
                                renderPipeline.set_cloud_state(
                                    Luminumbra::Rendering::WeatherBridge::BuildCloudRenderState(
                                        wsample, sim_tick, glm::vec3(0, -1, 0), biome));
                                // Consume the simulation StrikeSchedule in live play. Camera
                                // weather and distance gate bolts, flashes and thunder. Visible
                                // strikes use the camera view-projection and distance attenuation.
                                // Same flag as the weather bridge; never writes to the schedule.
                                g_app.weather.consumedStrikes.AdvanceTo(sim_tick);
                                const Luminumbra::Rendering::LiveStrikeCameraWeather camera_weather{
                                    .category = wsample.category,
                                    .precip_intensity = wsample.precip_intensity,
                                    .storm_intensity = wsample.storm_intensity};
                                auto* lws = gameSession->GetWorldSystem();
                                const auto terrain = [lws](float x, float z) {
                                    return lws ? lws->GetTerrainHeightAt(x, z) : 0.0f;
                                };
                                const auto [consumed, pulses, ground_flashes] =
                                    Luminumbra::Client::App::ConsumeStrikeSchedule(
                                        live_weather->StrikeSchedule(),
                                        g_app.weather.consumedStrikes,
                                        camera_weather,
                                        g_camera->Position,
                                        terrain,
                                        observedFrame,
                                        g_app.audio.pendingThunder);
                                if (!g_app.hud.paused && !scenario_config.active() &&
                                    !g_app.audio.pendingThunder.empty()) {
                                    g_app.audio.DispatchThunder(*audioManager, glfwGetTime());
                                }
                                std::vector<Luminumbra::Rendering::ProjectedLiveStrike>
                                    frame_strikes;
                                glm::vec2 ground_ndc{0.0f};
                                float ground_flash = 0.0f;
                                float ground_inverse_depth = 0.0f;
                                constexpr float bolt_width = 0.010f;
                                constexpr float bolt_glow = 0.034f;
                                glm::vec2 view_margin{0.0f};
                                if (!consumed.empty()) {
                                    int fbw = 0, fbh = 0;
                                    glfwGetFramebufferSize(window, &fbw, &fbh);
                                    const float aspect =
                                        (fbw > 0 && fbh > 0)
                                            ? static_cast<float>(fbw) / static_cast<float>(fbh)
                                            : 1.0f;
                                    view_margin = Luminumbra::Rendering::LiveBoltViewMargin(
                                        bolt_width, bolt_glow, aspect);
                                    const glm::mat4 vp =
                                        glm::perspective(
                                            glm::radians(g_camera->Zoom), aspect, 0.1f, 10000.0f) *
                                        g_camera->GetViewMatrix();
                                    const auto project = [](const glm::vec4& clip) -> glm::vec2 {
                                        if (!std::isfinite(clip.w) || !(clip.w > 0.0f)) {
                                            return Luminumbra::Rendering::kLiveBoltPenUp;
                                        }
                                        const glm::vec2 ndc(clip.x / clip.w, clip.y / clip.w);
                                        if (!std::isfinite(ndc.x) || !std::isfinite(ndc.y)) {
                                            return Luminumbra::Rendering::kLiveBoltPenUp;
                                        }
                                        return ndc;
                                    };
                                    const auto project_strike = [&](std::size_t index) {
                                        const auto bolt = Luminumbra::Rendering::BuildLightningBolt(
                                            consumed[index]);
                                        return Luminumbra::Rendering::ProjectLightningBolt(
                                            bolt, vp, pulses[index]);
                                    };
                                    // Each candidate has 33 channel points and at most three
                                    // 4-point branches. Test visibility before the 48-strike cap;
                                    // only those retained candidates are projected a second time.
                                    const auto selected =
                                        Luminumbra::Rendering::SelectLiveStrikeGeometry(
                                            pulses,
                                            static_cast<std::size_t>(
                                                Luminumbra::Rendering::kMaxBoltSegmentPoints) /
                                                2,
                                            [&](std::size_t index) {
                                                return Luminumbra::Rendering::
                                                    LiveStrikeMayBeVisible(project_strike(index),
                                                                           view_margin);
                                            });
                                    const auto flash_selected =
                                        Luminumbra::Rendering::SelectLiveStrikeFlashCandidates(
                                            pulses);
                                    // At most 48 geometry candidates plus eight flash candidates.
                                    // Merge by original input index so ties have the same stable
                                    // key.
                                    auto frame_indices = selected;
                                    for (const std::size_t index : flash_selected) {
                                        if (!std::binary_search(
                                                selected.begin(), selected.end(), index)) {
                                            frame_indices.push_back(index);
                                        }
                                    }
                                    std::sort(frame_indices.begin(), frame_indices.end());
                                    frame_strikes.reserve(frame_indices.size());
                                    for (const std::size_t index : frame_indices) {
                                        if (std::binary_search(
                                                selected.begin(), selected.end(), index)) {
                                            frame_strikes.push_back(project_strike(index));
                                        } else {
                                            const auto& flash = consumed[index].event;
                                            auto& flash_only = frame_strikes.emplace_back();
                                            flash_only.source = consumed[index];
                                            flash_only.pulse = pulses[index];
                                            flash_only.strike_ndc =
                                                project(vp * glm::vec4(flash.world_x,
                                                                       consumed[index].ground_y,
                                                                       flash.world_z,
                                                                       1.0f));
                                        }
                                    }
                                    // Only the at most 56 frame candidates can light the ground.
                                    for (const std::size_t index : frame_indices) {
                                        if (ground_flashes[index] <= ground_flash) {
                                            continue;
                                        }
                                        const auto& strike = consumed[index].event;
                                        const glm::vec4 clip =
                                            vp * glm::vec4(strike.world_x,
                                                           consumed[index].ground_y,
                                                           strike.world_z,
                                                           1.0f);
                                        const auto ndc = project(clip);
                                        if (!Luminumbra::Rendering::IsLiveBoltPenUp(ndc) &&
                                            std::abs(ndc.x) <= 1.0f && std::abs(ndc.y) <= 1.0f) {
                                            const float inverse_depth = 1.0f / clip.w;
                                            if (!std::isfinite(inverse_depth) ||
                                                !(inverse_depth > 0.0f)) {
                                                continue;
                                            }
                                            ground_ndc = ndc;
                                            ground_flash = ground_flashes[index];
                                            ground_inverse_depth = inverse_depth;
                                        }
                                    }
                                }
                                if (!frame_strikes.empty()) {
                                    auto composed = Luminumbra::Rendering::ComposeLiveStrikes(
                                        frame_strikes,
                                        static_cast<std::size_t>(
                                            Luminumbra::Rendering::kMaxBoltSegmentPoints),
                                        view_margin);
                                    g_app.weather.liveBolt = {};
                                    g_app.weather.liveBolt.active = true;
                                    g_app.weather.liveBolt.bolt_points_ndc =
                                        std::move(composed.points);
                                    g_app.weather.liveBolt.pulse_intensity = composed.pulse;
                                    g_app.weather.liveBolt.flashes = composed.flashes;
                                    g_app.weather.liveBolt.ground_ndc = ground_ndc;
                                    g_app.weather.liveBolt.ground_flash = ground_flash;
                                    g_app.weather.liveBolt.ground_inverse_depth =
                                        ground_inverse_depth;
                                    g_app.weather.liveBolt.bolt_width_ndc = bolt_width;
                                    g_app.weather.liveBolt.bolt_glow_ndc = bolt_glow;
                                    g_app.weather.boltFramesLeft = 3; // a few frames of flash
                                }
                                if (g_app.weather.boltFramesLeft > 0) {
                                    renderPipeline.set_lightning_state(g_app.weather.liveBolt);
                                    if ((!scenario_config.temporal_audit || deltaTime > 0.0f) &&
                                        --g_app.weather.boltFramesLeft == 0) {
                                        g_app.weather.liveBolt = {};
                                        renderPipeline.set_lightning_state(
                                            g_app.weather.liveBolt); // clear
                                    }
                                }
                            }
                        }
                        // Render-only snow ground cover accumulates from
                        // live Snow-category precipitation, melt by sun elevation
                        // (SnowCoverModel.h). The switch is enabled in the shipped config.
                        if (g_systemConfig.enabled(luminumbra::core::SysKey::RenderSnowCover)) {
                            if (const auto* snow_weather =
                                    pin_clear_weather ? nullptr : gameSession->GetWeatherSystem()) {
                                // Snow on the ground follows ground weather. Sampling
                                // the flying camera's colder altitude whitened warm
                                // terrain simply because the player climbed above it.
                                Luminumbra::Vec3 ground_sample = g_camera->Position;
                                if (const auto* world = gameSession->GetWorldSystem())
                                    ground_sample.y =
                                        world->GetTerrainHeightAt(ground_sample.x, ground_sample.z);
                                const auto ssample =
                                    Luminumbra::Rendering::WeatherBridge::LocalSample(
                                        snow_weather->SampleAt(ground_sample), biome);
                                const float snowing =
                                    (ssample.category == Luminumbra::Systems::WeatherCategory::Snow)
                                        ? ssample.precip_intensity
                                        : 0.0f;
                                const float sun_up =
                                    std::max(-renderPipeline.sun_direction().y, 0.0f);
                                Luminumbra::Rendering::SnowCover::Advance(
                                    g_app.weather.snow,
                                    snowing,
                                    sun_up,
                                    static_cast<float>(deltaTime));
                                renderPipeline.set_snow_cover(g_app.weather.snow.cover01);
                            }
                        }
                        // Upload the simulation's
                        // deterministic aether grid to the render emissive tap (one-way;
                        // the existing AetherEmissiveTap GPU test proves the ON path),
                        // through the shipped render.aether_tap switch.
                        if (g_systemConfig.enabled(luminumbra::core::SysKey::RenderAetherTap)) {
                            if (const auto* aether = gameSession->GetAetherFieldSystem()) {
                                const auto& agrid = aether->grid();
                                renderPipeline.update_aether_field(
                                    agrid.cells(),
                                    static_cast<float>(agrid.origin_cell_x()) * agrid.cell_size_m(),
                                    static_cast<float>(agrid.origin_cell_z()) * agrid.cell_size_m(),
                                    agrid.extent_cells(),
                                    agrid.cell_size_m());
                            }
                        }
                    }
                    // Environment writer order: live clock/weather, authoring preview,
                    // scenario pins, benchmark/scene pins, foliage QA, frame-scan pin,
                    // render. World sweeps render their own pins before this path;
                    // timelapse advances its next-frame pin after capture.
                    const bool environment_pinned =
                        scenario_config.active() || g_rb_active ||
                        g_app.capture.timelapse_frames != 0 || g_app.capture.scene_active ||
                        g_app.capture.frame_scan_active || g_app.capture.render_parity_active ||
                        g_app.capture.survey_active || !g_app.capture.bake_impostor_path.empty() ||
                        !g_app.capture.ui_screenshot_screen.empty() || g_app.capture.ui_thumbs != 0;
                    if (!environment_pinned && !g_app.hud.freeCamera.active() &&
                        DeveloperUiAllowed(g_app) &&
                        developerConsole.Widgets().Visible("render.environment"))
                        authoringPreview.Apply(renderPipeline, authoring.Preview());
                    // Time-lapse day drift: the live clock above rewrites time of day every
                    // frame, so re-apply the capture's drifting value here (frame order,
                    // like the scene pins). It runs before the scenario pins so a scenario's
                    // fixed time of day still wins.
                    if (Luminumbra::TimelapseVista::PinsTimeOfDay(
                            g_app.capture.timelapse_frames,
                            g_app.capture.timelapse_daystep,
                            g_app.capture.timelapse_moon,
                            g_app.capture.timelapse_tod_explicit)) {
                        renderPipeline.set_time_of_day(g_app.capture.timelapse_tod);
                    }
                    if (g_app.capture.timelapse_moon) {
                        namespace R = Luminumbra::Rendering;
                        // Evaluate this frame's clock, not the previous render's declination.
                        const auto tick = renderPipeline.get_season_tick();
                        const auto season =
                            gameSession->ActiveRegionsEnabled() || scenario_config.temporal_audit
                                ? R::ComputeSeason(gameSession->GetWorldClock())
                                : R::ComputeSeason(tick, R::RenderPipeline::kTicksPerSeasonCycle);
                        renderPipeline.set_moon_illumination(1.0f);
                        const auto sky =
                            R::EvaluateCelestialBodies(renderPipeline.get_time_of_day(),
                                                       season.sunDeclination,
                                                       tick,
                                                       1.0f,
                                                       renderPipeline.get_lunar_period_ticks());
                        const auto aim = Luminumbra::TimelapseVista::MoonAim(
                            sky.moon.travel_direction, g_camera->Zoom);
                        g_camera->Yaw = aim.yaw;
                        g_camera->Pitch = aim.pitch;
                        g_camera->updateCameraVectors();
                    }
                    // Scenario capture render pins (fixed time-of-day for the
                    // visual smokes; the season sweep's pin schedule) run at
                    // this exact point so they override the live-tick
                    // defaults above by frame order.
                    if (scenario_runner) {
                        scenario_runner->onPreRenderCapturePins();
                    }
                    //  re-bake the creature markers from the live (just-ticked) positions
                    // so the ecology timelapse shows them actually moving each frame.
                    // Animals of normal play; empty in scenarios, which own their creatures.
                    const bool ambient_wildlife = g_app.worldDressing.ambientWildlife;
                    if (g_app.capture.timelapse_creatures || ambient_wildlife) {
                        // Newborn offspring start bodyless; give them avatar bodies so they
                        // collide with the terrain (no more walking through mountains).
                        Luminumbra::Client::AttachMissingCreatureBodies(
                            gameSession->GetPhysicsSystem(),
                            gameSession->GetRegistry(),
                            runtime.creatureBodyAttachmentCursor);
                    }
                    if (ambient_wildlife) {
                        auto& wreg = gameSession->GetRegistry();
                        const double wdt = g_app.hud.paused ? 0.0 : deltaTime;
                        Luminumbra::Client::DressNewbornWildlife(
                            wreg, g_app.hud.game->creatureSpecies, g_app.worldDressing.wildlife);
                        if (const auto* table = gameSession->GetSpeciesTable();
                            table && g_app.worldDressing.regionalWildlife) {
                            Luminumbra::Client::DressRegionalWildlife(
                                wreg,
                                *table,
                                g_app.worldDressing.wildlife,
                                g_app.worldDressing.wildlifeCursor);
                        }
                        Luminumbra::Client::UpdateWildlifePresentation(
                            wreg,
                            static_cast<float>(wdt),
                            g_camera->Position,
                            &g_app.worldDressing.wildlifeContacts);
                        g_app.foragers.antTime += wdt;
                        Luminumbra::Client::UpdateAntMarkers(
                            renderPipeline.small_fauna(),
                            *gameSession,
                            wreg,
                            Luminumbra::Client::AntGroundOf(*gameSession),
                            g_app.foragers.cellHeight,
                            g_app.foragers.antTime,
                            g_camera->Position);
                    }
                    if (gameSession.visiting() && g_app.worldDressing.visitedWildlife) {
                        auto& ants = g_app.hud.game->visitedAnts;
                        ants.Follow(gameSession->GetSimulationTickCount(),
                                    gameSession->GetMetadata().spawnPoint,
                                    g_camera->Position,
                                    ConfiguredAntColony(g_systemConfig),
                                    luminumbra::ai::ResolveForagingTuning(g_systemConfig));
                        g_app.foragers.antTime += g_app.hud.paused ? 0.0 : deltaTime;
                        Luminumbra::Client::UpdateAntMarkers(renderPipeline.small_fauna(),
                                                             *gameSession,
                                                             ants.registry(),
                                                             ants.ground(),
                                                             g_app.foragers.cellHeight,
                                                             g_app.foragers.antTime,
                                                             g_camera->Position);
                    }
                    if (g_camera &&
                        (seeking_wildlife ||
                         (timelapse_mode_prepared && !g_app.hud.game->wildlifeCapture.lost &&
                          PhotographsWildlife(g_app, gameSession.get())))) {
                        const auto tick = gameSession->GetSimulationTickCount();
                        if (seeking_wildlife && g_app.hud.game->wildlifeCapture.seek_frames++ == 0)
                            g_app.hud.game->wildlifeCapture.seek_tick = tick;
                        const auto ticks = tick - g_app.hud.game->wildlifeCapture.seek_tick;
                        // Let the nearer animals wake up before one is chosen.
                        const bool settled = !seeking_wildlife || ticks >= kWildlifeSettleTicks;
                        if (settled && g_app.hud.game->wildlifeCapture.Frame(
                                           *gameSession,
                                           gameSession->GetRegistry(),
                                           scatter_content.get(),
                                           *g_camera,
                                           static_cast<float>(renderPipeline.screen_width()) /
                                               static_cast<float>(
                                                   std::max(1u, renderPipeline.screen_height())))) {
                            if (seeking_wildlife) {
                                timelapse_mode_prepared = true;
                                timelapse_presentation_gate.restart_for_view();
                            }
                        } else if (!seeking_wildlife || ticks >= kWildlifeSeekTicks ||
                                   g_app.hud.game->wildlifeCapture.seek_frames >=
                                       kWildlifeSeekFrames) {
                            const auto& wanted = g_app.hud.game->wildlifeCapture.species;
                            const auto* table = gameSession->GetSpeciesTable();
                            if (!wanted.empty() && !(table && table->FindByName(wanted)))
                                LUMINUMBRA_CORE_ERROR("Timelapse-creatures: unknown species '{}'",
                                                      wanted);
                            LUMINUMBRA_CORE_ERROR(
                                "Timelapse-creatures: no living {} can be seen near the spawn "
                                "point ({} animals drawn); no picture is saved",
                                wanted.empty() ? "animal" : wanted,
                                Luminumbra::Client::DrawnWildlife(gameSession->GetRegistry())
                                    .size());
                            g_app.hud.game->wildlifeCapture.lost = true;
                            capture_failure(g_app.capture.timelapse_dir / "timelapse.json",
                                            "timelapse_no_living_animal_in_view");
                        }
                    }
                    if (g_app.capture.timelapse_creatures && !UsesRegionalWildlife(*gameSession)) {
                        BakeCreatureMarkers(renderPipeline.plant_procgen(),
                                            gameSession->GetRegistry(),
                                            gameSession.get());
                    }
                    if (g_app.capture.timelapse_fire) {
                        BakeCombustibleMarkers(renderPipeline.plant_procgen(),
                                               gameSession->GetRegistry(),
                                               gameSession->GetWorldSystem());
                    }
                    // Apply the default benchmark pose after simulation, using the same
                    // position as streaming. Explicit camera and scene settings take priority.
                    if (g_rb_active) {
                        if (!g_app.capture.fixed_cam) {
                            g_camera->Position = kRenderBenchmarkCameraPosition;
                            g_camera->Yaw = Luminumbra::BenchmarkPose::kYaw;
                            g_camera->Pitch = Luminumbra::BenchmarkPose::kPitch;
                            g_camera->updateCameraVectors();
                        }
                        renderPipeline.set_time_of_day(Luminumbra::BenchmarkPose::kTimeOfDay);
                    }
                    auto& hearth_capture = g_app.hud.game->hearthCapture;
                    if (hearth_capture.enabled() && !g_app.capture.fixed_cam) {
                        const auto sp = gameSession->GetMetadata().spawnPoint;
                        const auto pose = hearth_capture.DefaultPose({sp.x, sp.y, sp.z});
                        g_app.capture.fixed_cam = true;
                        g_app.capture.fixed_cam_pos = pose.position;
                        g_app.capture.fixed_cam_yaw = pose.yaw;
                        g_app.capture.fixed_cam_pitch = pose.pitch;
                    }
                    if (g_app.capture.fixed_cam && g_camera) {
                        g_camera->Position = g_app.capture.fixed_cam_pos;
                        g_camera->Yaw = g_app.capture.fixed_cam_yaw;
                        g_camera->Pitch = g_app.capture.fixed_cam_pitch;
                        g_camera->updateCameraVectors();
                    }
                    // Lit once the view is ready, so loading burns no wood.
                    if (g_app.capture.timelapse_settle > 0 && g_camera)
                        hearth_capture.Update(*gameSession, g_camera->Position, g_camera->Front);
                    if (g_app.capture.scene_active) {
                        if (g_app.capture.scene_fov > 0.0f && g_camera)
                            g_camera->Zoom = g_app.capture.scene_fov;
                        renderPipeline.set_time_of_day(g_app.capture.timelapse_tod);
                        if (g_app.capture.scene_moon >= 0.0f)
                            renderPipeline.set_moon_illumination(
                                g_app.capture.scene_moon); // rendering
                        if (g_app.capture.feature_policy.UseLegacyAtmospherePins()) {
                            using WT = Luminumbra::Rendering::WeatherType;
                            const WT wt = (g_app.capture.scene_weather == 1)   ? WT::Rain
                                          : (g_app.capture.scene_weather == 2) ? WT::Snow
                                          : (g_app.capture.scene_weather == 3) ? WT::Fog
                                          : (g_app.capture.scene_weather == 4) ? WT::Storm
                                                                               : WT::None;
                            renderPipeline.set_weather(wt, g_app.capture.scene_weather_intensity);
                            if (auto* particles = renderPipeline.particles()) {
                                const float intensity = g_app.capture.scene_weather_intensity;
                                particles->set_precipitation(
                                    root_dir / "data/common/particles",
                                    g_camera->Position,
                                    (wt == WT::Rain || wt == WT::Storm) ? intensity : 0.0f,
                                    wt == WT::Snow ? intensity : 0.0f);
                            }
                            if (g_app.capture.scene_clouds) {
                                Luminumbra::Rendering::CloudRenderState cs;
                                cs.enabled = true;
                                cs.shadow_enabled = g_app.capture.scene_cloud_shadow;
                                cs.coverage_amount = g_app.capture.scene_cloud_coverage;
                                cs.biome_variation = g_app.capture.scene_cloud_biome;
                                cs.plane_height = g_app.capture.scene_cloud_plane;
                                cs.shadow_strength = g_app.capture.scene_cloud_shadow_strength;
                                renderPipeline.set_cloud_state(cs);
                            }
                        }
                    }
                    if (pin_clear_weather) {
                        // Render-side pin after every atmosphere override. No simulation writes.
                        Luminumbra::Rendering::WeatherRenderState clear_weather;
                        clear_weather.driven = true;
                        renderPipeline.set_weather_state(clear_weather);
                        Luminumbra::Rendering::CloudRenderState clear_clouds;
                        clear_clouds.coverage_amount = 0.0f;
                        renderPipeline.set_cloud_state(clear_clouds);
                        renderPipeline.set_lightning_state({});
                        renderPipeline.set_snow_cover(0.0f);
                        if (auto* particles = renderPipeline.particles()) {
                            particles->set_precipitation(
                                root_dir / "data/common/particles", g_camera->Position, 0.0f, 0.0f);
                            particles->set_wind(glm::vec3(0.0f));
                        }
                    }
                    // After the clear-weather pin, so snow can be seen under an open sky.
                    if (g_app.capture.timelapse_frames > 0 && g_app.capture.timelapse_snow)
                        renderPipeline.set_snow_cover(*g_app.capture.timelapse_snow);
                    float effect_step = deltaTime;
                    if (const auto& falling = g_app.capture.timelapse_falling; !falling.empty()) {
                        Luminumbra::Rendering::WeatherRenderState weather;
                        weather.driven = true;
                        weather.rain_intensity = falling == "rain" ? 1.0f : 0.0f;
                        weather.snow_intensity = falling == "snow" ? 1.0f : 0.0f;
                        weather.wetness = weather.rain_intensity;
                        renderPipeline.set_weather_state(weather);
                        renderPipeline.set_lightning_state({});
                        if (auto* particles = renderPipeline.particles()) {
                            particles->set_precipitation(root_dir / "data/common/particles",
                                                         g_camera->Position,
                                                         weather.rain_intensity,
                                                         weather.snow_intensity);
                            particles->set_wind(glm::vec3(0.0f));
                        }
                        // The number of frames before the world is ready differs between runs.
                        const bool settled_one =
                            g_app.capture.timelapse_fallen != g_app.capture.timelapse_settle;
                        effect_step = settled_one ? 1.0f / 20.0f : 0.0f;
                        g_app.capture.timelapse_fallen = g_app.capture.timelapse_settle;
                    }
                    // Snapshot completed simulation events once, before scatter and decals.
                    if (traces_enabled) {
                        const auto tick = gameSession->GetSimulationTickCount();
                        const bool use_simulated_traces = gameSession->SimulatedTracesEnabled() ||
                                                          !gameSession->GetTraceField().empty();
                        trace_events.bind_simulated(
                            use_simulated_traces ? &gameSession->GetTraceField() : nullptr);
                        // The simulation records the tracks of a shared field in its own ticks.
                        std::optional<Luminumbra::Vec3> feet;
                        if (g_localPlayer && g_localPlayer->Walking() && g_localPlayer->Grounded())
                            feet = g_localPlayer->Host().GetPosition();
                        trace_events.observe<Luminumbra::Components::CreatureComponent>(
                            gameSession->GetRegistry(), tick, feet);
                        trace_events.mirror.publish(tick);
                        renderPipeline.UpdateGroundTraces(trace_events.mirror);
                        if (const auto* decals = renderPipeline.decal_manifest();
                            decals && use_simulated_traces)
                            if (auto stamps =
                                    trace_events.stamps.Update(*decals,
                                                               gameSession->GetTraceField(),
                                                               g_camera->Position,
                                                               tick))
                                renderPipeline.SetDecalInstances(std::move(*stamps));
                    }
                    // Apply functional foliage QA after all camera/time overrides.
                    // Normal play, other scenarios and --play-paths retain the common path.
                    if (!scenario_runner || timelapse_waiting ||
                        !scenario_runner->onPreRenderFoliage()) {
                        UpdateFoliageScatter(g_app,
                                             root_dir,
                                             scenario_config,
                                             g_camera.get(),
                                             gameSession.get(),
                                             renderPipeline,
                                             g_app.hud.freeCamera.active(),
                                             rb_scatter_ms,
                                             rb_foliage_ms);
                    }
                    g_app.hud.game->hearthLooks.OfferEffects(g_app.effectAnchors);
                    g_app.hud.game->wildfireLooks.OfferEffects(g_app.effectAnchors);
                    // Ambient atmosphere particles: a soft drift of pollen/dust motes
                    // around the player. Spawned once; its origin follows the camera
                    // each frame so the motes are always present as you explore.
                    {
                        if (auto* particles = renderPipeline.particles()) {
                            particles->update_ambient_motes(root_dir, g_camera->Position);
                        }
                        UpdateEffectFrame(g_app,
                                          root_dir,
                                          gameSession->GetWorldSystem(),
                                          gameSession->GetSimulationTickCount(),
                                          g_camera->Position,
                                          renderPipeline);
                    }
                    // Upload the latest scatter and admitted live plants together.
                    // Unchanged batches keep their current GPU buffers.
                    {
                        const auto _fb0 =
                            std::chrono::steady_clock::now(); // runtime telemetry: per-frame
                                                              // foliage rebake
                        if (auto* ppp = renderPipeline.plant_procgen())
                            RebakeAllPlants(g_procgen,
                                            ppp,
                                            gameSession->GetRegistry(),
                                            g_procgen.sunDir,
                                            g_procgen.season,
                                            g_camera ? &g_camera->Position : nullptr,
                                            g_camera ? renderPipeline.lod_view(*g_camera)
                                                     : Luminumbra::Rendering::LodView{});
                        rb_rebake_ms = std::chrono::duration<double, std::milli>(
                                           std::chrono::steady_clock::now() - _fb0)
                                           .count();
                    }
                    if (g_app.capture.frame_scan_active && g_camera) {
                        // Apply scan pins after live clock updates and before rendering,
                        // including zero-settle captures and upload-wait retries.
                        g_camera->Position = glm::vec3(8.0f, 24.0f, 8.0f);
                        g_camera->Yaw = 35.0f;
                        g_camera->Pitch = -14.0f;
                        g_camera->updateCameraVectors();
                        renderPipeline.set_time_of_day(0.04f);
                    }
                    const double render_phases_before = Attribution::phase_total_ms();
                    const double render_foliage_before = foliage_scope.snapshot().rebuild_ms;
                    const auto _rb_rcall_t0 =
                        std::chrono::steady_clock::now(); // always-on (runtime telemetry)
                    renderPipeline.set_debug_view(
                        g_app.overlay
                            .debug_view_mode); // render-only; 0 = byte-identical default ( /
                                               // --debug-view)
                    if (!terrain_coverage_dir.empty())
                        renderPipeline.set_terrain_coverage_diagnostics_enabled(
                            g_rb_active, terrain_coverage_bypass_camera_region_guard);
                    // Upload waits may omit intermediate images after required
                    // settling frames. Every measured traversal frame draws.
                    // Residency retries preserve the selected sun and cloud phase.
                    const bool settling_benchmark_uploads =
                        g_rb_active &&
                        ((!upload_warmup_complete && g_app.benchmark.warmupFrames + 1 >=
                                                         g_app.capture.render_benchmark_warmup) ||
                         g_app.benchmark.measuredFrames >= g_app.capture.render_benchmark_frames);
                    const bool settling_capture_uploads =
                        (g_app.capture.scene_active &&
                         g_app.capture.render_benchmark_path.empty() &&
                         g_app.sceneCapture.settleFrames >= 55) ||
                        (g_app.capture.survey_active && g_app.capture.survey_settle >= 45) ||
                        (g_app.capture.frame_scan_active &&
                         g_app.capture.frame_scan_settle >= g_app.capture.frame_scan_settle_target);
                    auto* timelapse_legacy =
                        timelapse_waiting ? renderPipeline.legacy_far_compatibility() : nullptr;
                    const bool timelapse_diagnostics_enabled =
                        timelapse_legacy && timelapse_legacy->coverage_diagnostics().enabled;
                    if (timelapse_legacy) {
                        timelapse_legacy->set_coverage_diagnostics_enabled(true);
                    }
                    const auto prepare_timelapse_water = [&] {
                        auto& capture_world = *gameSession->GetWorldSystem();
                        const auto spawn = gameSession->GetMetadata().spawnPoint;
                        const auto spawn_chunk = capture_world.world_to_chunk_coords(spawn);
                        const auto camera_chunk =
                            capture_world.world_to_chunk_coords(g_camera->Position);
                        const int radius = presentation_radius();
                        // Preparation never streams. Admission loaded the spawn band once; a
                        // camera far from it lets streaming evict that band for good.
                        const auto prepare_band = [&](const Luminumbra::Vec3& center) {
                            return capture_world.PrepareInitialWaterPresentationNear(
                                center,
                                radius,
                                Luminumbra::Client::InitializeTimelapseWater(
                                    scenario_config.networked_session_smoke(),
                                    gameSession->ActiveRegionsEnabled()));
                        };
                        return timelapse_water.prepare(
                            Luminumbra::Client::CameraInSpawnBand(camera_chunk.x,
                                                                  camera_chunk.z,
                                                                  spawn_chunk.x,
                                                                  spawn_chunk.z,
                                                                  radius),
                            [&] { return prepare_band(spawn); },
                            [&] { return prepare_band(g_camera->Position); });
                    };
                    const bool water_prepared = timelapse_waiting && prepare_timelapse_water();
                    if (timelapse_waiting) {
                        gameSession->GetWorldSystem()->sync_water_authority();
                    }
                    std::optional<Measurement::TraversalResourceScope> resource_scope;
                    if (measuring_v3 && traversal && !benchmark_v4)
                        resource_scope.emplace(measured_resources);
                    using SkyLut = Luminumbra::Rendering::SkyAtmosphereLut;
                    // The QA link selects a scenario runner; shipping links none.
                    const bool sky_test_harness = scenario_runner_factory != nullptr;
                    // This is the sole interactive opt-in. Use the benchmark
                    // request, independent of schema and warmup/measurement state.
                    const auto sky_publication = SkyLut::select_publication(
                        {.interactive = currentState == GameState::IN_GAME &&
                                        Luminumbra::Rendering::PerformanceLevers().Enabled(
                                            Luminumbra::Rendering::PerfLever::SkyLutAsyncReadback),
                         .replay = Luminumbra::Rendering::DebugViewPass::controls().frozen ||
                                   Luminumbra::Rendering::DebugViewPass::replay_mode(
                                       Luminumbra::Rendering::DebugViewPass::geometry_view()),
                         .capture =
                             environment_pinned || capture_pinned || scenario_config.active() ||
                             g_app.capture.scene_active || !g_app.capture.frame_scan_path.empty() ||
                             !g_app.capture.survey_dir.empty() ||
                             !g_app.capture.ui_screens.empty() || g_app.capture.ui_preview_live ||
                             g_app.capture.ui_fixtures || g_app.capture.fixed_cam ||
                             g_app.capture.play_paths || g_app.capture.profile_fly_seconds != 0.0 ||
                             !g_app.capture.debug_goto.empty() ||
                             !g_app.capture.render_benchmark_screenshot.empty() ||
                             path_options.diagnostics.enabled || g_app.hud.freeCamera.active(),
                         .benchmark = !g_app.capture.render_benchmark_path.empty(),
                         .headless = hidden_window || g_windowState.mode == WindowMode::Headless,
                         .test_harness = sky_test_harness});
                    auto& caves = g_app.audio.caves;
                    const auto& worldSystem = *gameSession->GetWorldSystem();
                    g_app.audio.caveLive.Tick(jobSystem,
                                              worldSystem,
                                              g_camera->Position,
                                              caves,
                                              g_app.kits.Content().caves);
                    const bool updateCaveAudio = caves.fitted || caves.drawn;
                    try {
                        if (const auto* world = gameSession->GetWorldSystem())
                            g_app.kits.UpdateStructures(*world, g_camera->Position);
                        // Simulation may settle or remove a member after BeginFrame.
                        CaveDraws cave;
                        if (updateCaveAudio)
                            cave = caves.Frame(gameSession->GetWorldSystem(),
                                               *audioManager,
                                               g_camera->Position,
                                               observedFrame);
                        // Hearths share the cave's place in the frame, not its audio.
                        const bool caveInFrame = cave != nullptr;
                        g_app.hud.game->hearthDraws.Frame(gameSession->PlacedHearths(),
                                                          g_camera->Position);
                        cave = g_app.hud.game->hearthDraws.AddTo(std::move(cave));
                        g_app.hud.game->containerDraws.Frame(gameSession->PlacedContainers(),
                                                             g_camera->Position);
                        cave = g_app.hud.game->containerDraws.AddTo(std::move(cave));
                        // The ticks and the camera moved since the frame began.
                        if (g_localPlayer)
                            showHeld();
                        if (shown_props) {
                            g_app.propDraws.Frame(*shown_props,
                                                  g_app.kits.Content().props,
                                                  g_camera->Position,
                                                  gameSession->GetSimulationTickCount(),
                                                  deltaTime);
                            cave = g_app.propDraws.AddTo(std::move(cave));
                        }
                        const bool shown = kitBrowser.Submit(
                            renderPipeline,
                            *g_camera,
                            kitGround.Snapshot(&gameSession->GetGroundObjects()),
                            worldDraws.Join(g_app.kits.Draws(renderPipeline.lod_view(*g_camera),
                                                             g_camera->Position),
                                            cave),
                            &heldDraws);
                        caves.drawn = shown && caveInFrame;
                    } catch (const std::exception& error) {
                        LUMINUMBRA_CORE_ERROR("Kit preview failed: {}", error.what());
                        exit_code = 2;
                        break;
                    }
                    const auto scene_budget_begin = begin_budget_frame();
                    renderPipeline.set_diagnostic_capture_armed(
                        !g_rb_active ||
                        g_app.benchmark.measuredFrames == g_app.capture.render_benchmark_frames);
                    Developer::LocalCapture bundle;
                    bool recording = false;
                    if (pendingBundle) {
                        const auto stamp =
                            std::chrono::system_clock::now().time_since_epoch().count();
                        const auto directory = overlayPath.parent_path() / "captures" /
                                               ("frame-" + std::to_string(stamp));
                        recording = bundle.Begin(directory, *pendingBundle);
                        pendingBundle.reset();
                        if (!recording)
                            developerConsole.Log()->Push(Developer::LogSeverity::Error,
                                                         "Capture directory unavailable");
                    }
                    renderPipeline.render_frame(
                        gameSession.scene(),
                        *gameSession->GetWorldSystem(),
                        *g_camera,
                        settling_benchmark_uploads || settling_capture_uploads ? 0.0f : effect_step,
                        g_app.overlay.wireframe_mode,
                        settling_benchmark_uploads || settling_capture_uploads
                            ? Luminumbra::Rendering::UploadPresentation::Settled
                            : Luminumbra::Rendering::UploadPresentation::Streaming,
                        Luminumbra::Rendering::RenderPipeline::DiagnosticCapturePolicy::Complete,
                        sky_publication);
                    resource_scope.reset();
                    finish_budget_frame(scene_budget_begin);
                    const auto* preparedCamera = renderPipeline.capture_camera();
                    inspectedRender = preparedCamera != nullptr;
                    if (recording ||
                        (inspectedRender && developerConsole.Widgets().Visible("perf.gpu"))) {
                        const auto& timing = renderPipeline.get_last_render_pass_stats().gpu_timing;
                        gpuInspection = gpuInspector.Observe(timing, timing.observed);
                    }
                    if (recording) {
                        observeHud(inspectedRender);
                        Developer::CaptureObservation observation;
                        observation.version = luminumbra::core::GetEngineVersionString();
                        observation.revision = luminumbra::core::GetEngineGitSha();
                        observation.vendor = gl_renderer.vendor;
                        observation.renderer = gl_renderer.renderer;
                        observation.software = gl_renderer.software;
                        observation.render_scale = renderPipeline.render_scale();
                        observation.wireframe = g_app.overlay.wireframe_mode;
                        observation.hud = hudInspection;
                        observation.gpu = *gpuInspection;
                        auto& camera = observation.camera;
                        camera.width = static_cast<int>(renderPipeline.screen_width());
                        camera.height = static_cast<int>(renderPipeline.screen_height());
                        if (!preparedCamera || !Luminumbra::Rendering::SetCaptureManifestCamera(
                                                   camera, *preparedCamera))
                            camera.width = 0;
                        const auto result = bundle.Finish(observation, developerConsole);
                        developerConsole.Log()->Push(result.success ? Developer::LogSeverity::Info
                                                                    : Developer::LogSeverity::Error,
                                                     result.message);
                    }
                    if (updateCaveAudio) {
                        // No draws after submit: retired, or refused by the renderer.
                        // Keeping a refused fit would restart its beds every frame.
                        if (!g_app.audio.caves.drawn)
                            g_app.audio.caves.Retire(*audioManager);
                        // The ordinary listener update precedes simulation edits. Reconcile
                        // the selected hum with the newly submitted sites before the next tick.
                        g_app.audio.hum.update(*audioManager,
                                               renderPipeline.prepared_landmarks(),
                                               g_app.audio.traversalCue > 0);
                    }
                    if (scenario_config.temporal_audit) {
                        // Fixed-site observation visits at most 25x25 columns;
                        // never scan the resident world store per temporal step.
                        scenario_config.temporal_presentation_ready =
                            ObserveWorldPresentation(*gameSession->GetWorldSystem(),
                                                     renderPipeline,
                                                     g_camera->Position,
                                                     presentation_radius(),
                                                     entry_water_prepared)
                                .ready();
                    }
                    if (timelapse_waiting) {
                        if (timelapse_presentation_started_at ==
                            std::chrono::steady_clock::time_point{}) {
                            timelapse_presentation_started_at = std::chrono::steady_clock::now();
                        }
                        const auto readiness =
                            ObserveWorldPresentation(*gameSession->GetWorldSystem(),
                                                     renderPipeline,
                                                     g_camera->Position,
                                                     presentation_radius(),
                                                     water_prepared);
                        timelapse_presentation_gate.observe(readiness,
                                                            std::chrono::steady_clock::now() -
                                                                timelapse_presentation_started_at);
                        if (timelapse_presentation_gate.timed_out()) {
                            log_presentation_timeout(timelapse_presentation_gate);
                            capture_failure(g_app.capture.timelapse_dir / "timelapse.json",
                                            "timelapse_presentation_timeout");
                        }
                        timelapse_presentation_ready =
                            timelapse_mode_prepared &&
                            timelapse_presentation_gate.permits_entry(true, !scenario_failed);
                    }
                    if (timelapse_legacy) {
                        timelapse_legacy->set_coverage_diagnostics_enabled(
                            timelapse_diagnostics_enabled);
                    }
                    rb_render_call_ms = std::chrono::duration<double, std::milli>(
                                            std::chrono::steady_clock::now() - _rb_rcall_t0)
                                            .count();
                    rb_render_bucket_ms =
                        Attribution::exclusive_parent_ms(rb_render_call_ms,
                                                         render_foliage_before,
                                                         foliage_scope.snapshot().rebuild_ms);
                    rb_render_bucket_ms -= Attribution::phase_total_ms() - render_phases_before;

                    // --scene-config: self-contained capture. Settle a few frames (world
                    // stream + atmosphere), then read the clean back buffer (BEFORE any UI
                    // overlay this frame) and write the screenshot, then close. When a
                    // benchmark is requested, its warmup, output and exit own the capture.
                    if (g_app.capture.scene_active && g_app.capture.render_benchmark_path.empty()) {
                        if (g_app.sceneCapture.settleFrames < 55) {
                            ++g_app.sceneCapture.settleFrames;
                        } else if (wait_for_uploads(scene_upload_wait,
                                                    "scene_capture",
                                                    g_app.capture.scene_shot.string() + ".json")) {
                            int vw = 0, vh = 0;
                            glfwGetFramebufferSize(window, &vw, &vh);
                            std::size_t pixel_bytes = 0;
                            if (Luminumbra::Rendering::CapturePixelBytes(vw, vh, 3, pixel_bytes)) {
                                scene_capture_complete = Luminumbra::Rendering::WithCaptureManifest(
                                    g_app.capture.scene_shot,
                                    Luminumbra::Rendering::ObserveCaptureManifest(
                                        *gameSession,
                                        renderPipeline,
                                        vw,
                                        vh,
                                        resolved_graphics,
                                        g_app.overlay.wireframe_mode,
                                        false),
                                    [&] {
                                        std::vector<unsigned char> px;
                                        return Rhi::read_backbuffer_rgb8(window_host, vw, vh, px) &&
                                               WritePixelBufferPpm(
                                                   g_app.capture.scene_shot, vw, vh, px);
                                    });
                                if (scene_capture_complete)
                                    LUMINUMBRA_CORE_INFO("Scene capture written -> {} ({}x{})",
                                                         g_app.capture.scene_shot.string(),
                                                         vw,
                                                         vh);
                            }
                            if (!scene_capture_complete)
                                capture_failure(g_app.capture.scene_shot.string() + ".json",
                                                "scene_capture_incomplete");
                            glfwSetWindowShouldClose(window, GLFW_TRUE);
                        }
                    }

                    // survey: autonomous POI tour. Let the spawn world settle a few frames,
                    // then discover + capture a waterfall / cliff / grass field / lake
                    // (teleport + stream
                    // + settle + screenshot + frame-scan per POI), then exit..
                    if (g_app.capture.survey_active && currentState == GameState::IN_GAME &&
                        gameSession && gameSession->GetWorldSystem() && g_camera) {
                        if (g_app.capture.survey_settle < 45) {
                            ++g_app.capture.survey_settle;
                        } else if (wait_for_uploads(
                                       survey_upload_wait,
                                       "survey",
                                       std::filesystem::path(g_app.capture.survey_dir) /
                                           "survey.json")) {
                            if (!Luminumbra::Rendering::RunSceneSurvey(
                                    window,
                                    *gameSession,
                                    renderPipeline,
                                    *g_camera,
                                    std::filesystem::path(g_app.capture.survey_dir),
                                    root_dir / "data/common/materials.json",
                                    resolved_graphics,
                                    g_app.overlay.wireframe_mode,
                                    capture_verdict.get())) {
                                exit_code = 2;
                                const nlohmann::json failure{
                                    {"status", "failed"},
                                    {"capture_complete", false},
                                    {"reason", "survey_capture_incomplete"}};
                                if (!Luminumbra::Rendering::WriteCaptureText(
                                        std::filesystem::path(g_app.capture.survey_dir) /
                                            "survey.json",
                                        failure.dump(2) + "\n"))
                                    LUMINUMBRA_CORE_ERROR("Cannot retain survey failure report");
                            } else {
                                survey_complete = true;
                            }
                            glfwSetWindowShouldClose(window, GLFW_TRUE);
                        }
                    }

                    // framescan: deterministic what's-in-frame scan. Pin the SAME forest-dense
                    // pose + near-noon time-of-day the render benchmark uses (reproducible +
                    // real coverage), settle, then read the settled frame's G-buffer
                    // material-id attachment + clean back buffer (BEFORE any UI overlay) and
                    // write the per-material coverage/luminance + water + foliage report.: the
                    // scan issues no draws and never feeds world_hash, so a second run on the
                    // same world is byte-identical. Pinned every frame so settle can't drift
                    // the pose. Watchdog (runs EVERY frame while scanning, regardless of game
                    // state): if the world never reaches IN_GAME + settles within the deadline,
                    // abort cleanly so a headless capture can never hang the whole run (e.g. a
                    // wedged loading screen).
                    if (g_app.capture.frame_scan_active &&
                        ++g_app.capture.frame_scan_watchdog > kFrameScanWatchdogFrames) {
                        LUMINUMBRA_CORE_ERROR("Frame-scan watchdog: did not settle within {} "
                                              "frames (state={}). Aborting "
                                              "without a report.",
                                              kFrameScanWatchdogFrames,
                                              static_cast<int>(currentState));
                        capture_failure(g_app.capture.frame_scan_path, "frame_scan_watchdog");
                    }
                    if (g_app.capture.frame_scan_active && currentState == GameState::IN_GAME &&
                        gameSession && !glfwWindowShouldClose(window)) {
                        int vw = 0, vh = 0;
                        Luminumbra::Rendering::CaptureManifestInput frame_scan_manifest;
                        if (g_app.capture.frame_scan_settle >=
                            g_app.capture.frame_scan_settle_target) {
                            // Observe the rendered frame after its scan pins were applied,
                            // including when no settling frames were requested.
                            glfwGetFramebufferSize(window, &vw, &vh);
                            frame_scan_manifest = Luminumbra::Rendering::ObserveCaptureManifest(
                                *gameSession,
                                renderPipeline,
                                vw,
                                vh,
                                resolved_graphics,
                                g_app.overlay.wireframe_mode,
                                false);
                        }
                        if (g_app.capture.frame_scan_settle <
                            g_app.capture.frame_scan_settle_target) {
                            ++g_app.capture.frame_scan_settle;
                        } else if (wait_for_uploads(scan_upload_wait,
                                                    "frame_scan",
                                                    g_app.capture.frame_scan_path)) {
                            Luminumbra::Rendering::RenderPipeline::CaptureCleanup
                                diagnostic_cleanup(renderPipeline);
                            auto diagnostic_image =
                                std::filesystem::path(g_app.capture.frame_scan_path);
                            diagnostic_image.replace_extension(".ppm");
                            // The scan report and health verdict are written by this
                            // capture too, so they are admitted and reserved with the image.
                            const auto frame_scan_sidecars =
                                Luminumbra::Rendering::FrameScanCaptureSidecars(
                                    std::filesystem::path(g_app.capture.frame_scan_path));
                            const Luminumbra::Rendering::RenderPipeline::
                                CaptureDestinationReservation destination_reservation(
                                    renderPipeline, diagnostic_image, frame_scan_sidecars);
                            const bool destination_available = destination_reservation.acquired();
                            bool capture_finished =
                                destination_available &&
                                renderPipeline.diagnostic_capture_ready() &&
                                Luminumbra::Rendering::WithCaptureManifest(
                                    std::filesystem::path(g_app.capture.frame_scan_path),
                                    frame_scan_manifest,
                                    [&] {
                                        bool capture_ok = true;
                                        if (g_app.capture.render_parity_active) {
                                            bool parity_ok = false;
                                            if (g_app.capture.render_parity_pass == "ssao" &&
                                                g_camera)
                                                parity_ok = renderPipeline.capture_ssao_parity(
                                                    g_app.capture.render_parity_dir, *g_camera);
                                            else if (g_app.capture.render_parity_pass ==
                                                         "upscale_seam" &&
                                                     g_camera)
                                                parity_ok =
                                                    renderPipeline.capture_upscale_seam_parity(
                                                        *g_camera, g_app.capture.render_parity_dir);
                                            else if (g_app.capture.render_parity_pass == "frame" &&
                                                     g_camera)
                                                // whole-frame A/B — dispatch the settled
                                                // prepared frame twice, in-process FLIP must be
                                                // 0.0.
                                                parity_ok = renderPipeline.capture_frame_parity(
                                                    *g_camera, g_app.capture.render_parity_dir);
                                            else
                                                parity_ok = false;
                                            if (parity_ok)
                                                LUMINUMBRA_CORE_INFO(
                                                    "{} parity captured -> {}",
                                                    g_app.capture.render_parity_pass,
                                                    g_app.capture.render_parity_dir.string());
                                            else {
                                                LUMINUMBRA_CORE_ERROR(
                                                    "{} parity capture FAILED",
                                                    g_app.capture.render_parity_pass);
                                                capture_ok = false;
                                            }
                                        }
                                        const Luminumbra::Rendering::FrameScanReport rep =
                                            Luminumbra::Rendering::ScanFrame(
                                                renderPipeline,
                                                vw,
                                                vh,
                                                root_dir / "data/common/materials.json");
                                        if (rep.ok) {
                                            LUMINUMBRA_CORE_INFO(
                                                "Frame-scan measured -> {} ({}x{}): {} materials, "
                                                "water "
                                                "{:.1f}%, foliage {} inst (capacity {}), mean luma "
                                                "{:.3f}",
                                                g_app.capture.frame_scan_path,
                                                rep.width,
                                                rep.height,
                                                rep.materials.size(),
                                                rep.water_coverage * 100.0,
                                                rep.foliage_instance_count_known
                                                    ? std::to_string(rep.foliage_instances)
                                                    : "unknown",
                                                rep.foliage_instance_capacity,
                                                rep.mean_frame_luminance);
                                            // Also dump the scanned back buffer as a PPM next to
                                            // the JSON, so the scan is a full diagnostic (numbers +
                                            // the exact image they describe).
                                            std::size_t pixel_bytes = 0;
                                            if (Luminumbra::Rendering::CapturePixelBytes(
                                                    vw, vh, 3, pixel_bytes)) {
                                                std::vector<unsigned char> px;
                                                if (!Rhi::read_backbuffer_rgb8(
                                                        window_host, vw, vh, px))
                                                    return false;
                                                std::filesystem::path img(
                                                    g_app.capture.frame_scan_path);
                                                img.replace_extension(".ppm");
                                                const bool image_written =
                                                    WritePixelBufferPpm(img, vw, vh, px);
                                                capture_ok = image_written && capture_ok;
                                                if (image_written)
                                                    LUMINUMBRA_CORE_INFO("Frame-scan image -> {}",
                                                                         img.string());

                                                // Frame-HEALTH verdict on the SAME settled frame
                                                // (reuses px; render-only, no sim). Auto-flags
                                                // black/unlit/blown/NaN so a broken frame is caught
                                                // WITHOUT a human eyeballing the PPM — the 'detect
                                                // what's wrong' capability.
                                                std::vector<float> pos_rgb16f;
                                                std::vector<unsigned char> albedo_rgb8;
                                                const Rhi::Extent extent{
                                                    renderPipeline.internal_width(),
                                                    renderPipeline.internal_height()};
                                                if (extent.width ==
                                                        static_cast<std::uint32_t>(vw) &&
                                                    extent.height ==
                                                        static_cast<std::uint32_t>(vh) &&
                                                    !Rhi::read_capture_surface(
                                                        renderPipeline.gbuffer(),
                                                        extent,
                                                        pos_rgb16f,
                                                        albedo_rgb8))
                                                    return false;
                                                const auto health =
                                                    Luminumbra::Rendering::AnalyzeFrameHealth(
                                                        vw, vh, px, pos_rgb16f, albedo_rgb8);
                                                Luminumbra::Rendering::CaptureVerdictFrame
                                                    scan_metrics;
                                                scan_metrics.defects = health.defects;
                                                scan_metrics.set_rendered_weather(
                                                    renderPipeline.get_weather_state(),
                                                    renderPipeline.get_weather_type(),
                                                    renderPipeline.get_weather_intensity(),
                                                    renderPipeline
                                                        .live_precipitation_particle_count());
                                                if (health.defects.likely_edge_black_wedge() ||
                                                    scan_metrics.likely_bright_specks()) {
                                                    LUMINUMBRA_CORE_WARN(
                                                        "Frame-health defects: edge pixels {}, "
                                                        "bright specks {} ({:.2f}/MP)",
                                                        health.defects.edge_black.pixels,
                                                        health.defects.bright_speck_count,
                                                        health.defects.bright_speck_per_megapixel);
                                                }
                                                {
                                                    const auto hp =
                                                        Luminumbra::Rendering::FrameScanHealthPath(
                                                            g_app.capture.frame_scan_path);
                                                    std::ofstream hf(
                                                        hp, std::ios::binary | std::ios::trunc);
                                                    const std::string j =
                                                        Luminumbra::Rendering::FrameHealthToJson(
                                                            health,
                                                            scan_metrics.bright_specks_evaluated());
                                                    hf.write(
                                                        j.data(),
                                                        static_cast<std::streamsize>(j.size()));
                                                    const bool health_written =
                                                        Luminumbra::Rendering::CloseCaptureFile(hf);
                                                    capture_ok = health_written && capture_ok;
                                                }
                                                if (health.verdict.anomalous) {
                                                    LUMINUMBRA_CORE_ERROR(
                                                        "Frame-health ANOMALY: {} (mean "
                                                        "luma {:.4f}, coverage "
                                                        "{:.1f}%, black {:.1f}%)",
                                                        health.verdict.reason,
                                                        health.mean_luminance,
                                                        health.gbuffer_coverage * 100.0,
                                                        health.black_fraction * 100.0);
                                                } else {
                                                    LUMINUMBRA_CORE_INFO(
                                                        "Frame-health OK (mean luma "
                                                        "{:.4f}, coverage {:.1f}%)",
                                                        health.mean_luminance,
                                                        health.gbuffer_coverage * 100.0);
                                                }
                                                capture_ok = !Rhi::capture_error() && capture_ok;
                                            } else {
                                                capture_ok = false;
                                            }
                                        } else {
                                            capture_ok = false;
                                            LUMINUMBRA_CORE_ERROR("Frame-scan failed -> {}",
                                                                  g_app.capture.frame_scan_path);
                                        }
                                        // Publish the scan only after every required sibling
                                        // artifact.
                                        if (capture_ok)
                                            capture_ok =
                                                Luminumbra::Rendering::WriteFrameScanReport(
                                                    rep,
                                                    std::filesystem::path(
                                                        g_app.capture.frame_scan_path));
                                        return capture_ok;
                                    });
                            if (capture_finished && renderPipeline.capture_diagnostics_enabled()) {
                                auto image = std::filesystem::path(g_app.capture.frame_scan_path);
                                image.replace_extension(".ppm");
                                capture_finished = renderPipeline.capture_diagnostics(image);
                            }
                            frame_scan_complete = capture_finished;
                            renderPipeline.end_diagnostic_capture();
                            if (destination_available && !capture_finished &&
                                renderPipeline.capture_diagnostics_enabled()) {
                                capture_failure(g_app.capture.frame_scan_path,
                                                "frame_capture_incomplete",
                                                true);
                            } else if (!destination_available) {
                                exit_code = 2;
                                LUMINUMBRA_CORE_ERROR(
                                    "Frame-scan destination occupied or inaccessible: {}",
                                    diagnostic_image.string());
                            } else if (!capture_finished)
                                capture_failure(g_app.capture.frame_scan_path,
                                                "frame_capture_incomplete");
                            glfwSetWindowShouldClose(window, GLFW_TRUE);
                        }
                    }

                    // The verbs change the world. In a visited one they ask the host to.
                    HandlePlayerVerbs(g_app,
                                      window,
                                      currentState,
                                      scenario_config,
                                      root_dir,
                                      g_localPlayer ? &g_localPlayer->Host() : nullptr,
                                      g_localPlayer ? g_localPlayer->RayOrigin() : kNoRayOrigin,
                                      g_camera.get(),
                                      audioManager.get(),
                                      gameSession.get(),
                                      g_procgen,
                                      uiInputRouter,
                                      observedFrame,
                                      gameSession.visiting() ? together.get() : nullptr,
                                      g_uiManager.get());
                    if (g_localPlayer && gameSession && currentState == GameState::IN_GAME &&
                        !scenario_config.active()) {
                        TellDeathCost(
                            g_app.hud.game->deathCost,
                            g_systemConfig.user().death_cost,
                            *gameSession,
                            gameSession.visiting() ? together.get() : nullptr,
                            g_localPlayer->RayOrigin().value_or(glm::vec3(g_camera->Position)));
                        TellWatching(
                            g_app.hud.game->watching,
                            g_app.hud.freeCamera.active(),
                            *gameSession,
                            gameSession.visiting() ? together.get() : nullptr,
                            g_localPlayer->RayOrigin().value_or(glm::vec3(g_camera->Position)));
                    }
                    // Free camera screenshot + farming HUD (app/DebugOverlays.cpp).
                    // Render-side, read-only observer.
                    if (g_localPlayer)
                        UpdateGameplayHud(g_app,
                                          currentState,
                                          window,
                                          root_path_str,
                                          g_camera.get(),
                                          g_uiManager.get(),
                                          audioManager.get(),
                                          gameSession.get(),
                                          scenario_config);

                    // Per-scenario capture/pixel-analysis of the just-rendered
                    // back buffer, plus the periodic runtime-state write and
                    // the timed-run completion check. The runner exists iff
                    // scenario_config.active(), preserving the original guard
                    // at this exact position (currentState is IN_GAME here).
                    if (scenario_runner && !timelapse_waiting) {
                        scenario_runner->onPostRenderCapture(deltaTime);
                    }
                    if (runtime_boot_recorder.enabled()) {
                        runtime_boot_recorder.record_frame(deltaTime, renderPipeline);
                        if (runtime_boot_recorder.complete()) {
                            const bool wrote_metrics = runtime_boot_recorder.write_artifacts();
                            LUMINUMBRA_CORE_INFO("Runtime boot metrics {}: {} frames -> {}",
                                                 wrote_metrics ? "written" : "failed",
                                                 runtime_boot_frames,
                                                 runtime_boot_output.string());
                            glfwSetWindowShouldClose(window, true);
                        }
                    }
                }
            } else {
                window_host.begin_frame();
                // Menu-branch rendering: thumbs capture, menu backdrop,
                // create-world preview diorama, UI pass, and the
                // --ui-screenshot batch (app/MenuScreens.cpp).
                const double menu_phases_before = Attribution::phase_total_ms();
                const double menu_foliage_before = foliage_scope.snapshot().rebuild_ms;
                Attribution::StageTimer menu_timer(rb_menu_ms, frame_attribution_enabled);
                RenderMenuScreens(g_app,
                                  window,
                                  deltaTime,
                                  root_path_str,
                                  g_camera.get(),
                                  gameSession.get(),
                                  renderPipeline,
                                  g_uiManager.get(),
                                  worldgenPreview.get(),
                                  menuPreviewState,
                                  uiInputRouter);
                menu_timer.stop();
                rb_menu_ms = Attribution::exclusive_parent_ms(
                    rb_menu_ms, menu_foliage_before, foliage_scope.snapshot().rebuild_ms);
                rb_menu_ms -= Attribution::phase_total_ms() - menu_phases_before;
            }
        }

        if (currentState == GameState::IN_GAME) {
            menuPreviewState.schedule = {};
            menuPreviewState.last_menu_frame = {};
            // Ecology capture retains its explicit label override independently of preferences.
            // A picture of real animals carries no labels.
            if (g_app.capture.timelapse_creatures && !UsesRegionalWildlife(*gameSession))
                DrawCreatureNameplates(g_app, window, g_camera.get(), gameSession.get());
            // --debug-glass-pane one-time capture subject (app/DebugOverlays.cpp).
            if (!gameSession.visiting())
                SpawnDebugGlassPanes(g_app, currentState, gameSession.get(), renderPipeline);
            // push the metering opt-in (idempotent per frame).
            renderPipeline.set_auto_exposure_metered(g_app.overlay.auto_exposure_metered);
            //  rendering: push the volumetrics tier.
            renderPipeline.set_volumetric_quality(g_app.overlay.volumetric_quality);
            // Live shader authoring: reload requests, the opt-in mtime watcher,
            // and the dev shader panel (app/DebugOverlays.cpp).
            if (currentState == GameState::IN_GAME && g_app.capture.timelapse_frames == 0) {
                for (const auto& requested : developerShaderReloads) {
                    if (requested == "all")
                        g_app.overlay.request_shader_reload = true;
                    else
                        renderPipeline.enumerate_shaders(
                            [&](const char* name, Luminumbra::Rendering::Shader* shader) {
                                if (shader && requested == name)
                                    renderPipeline.reload_shader(name, shader);
                            });
                }
                developerShaderReloads.clear();
            }
            UpdateShaderTools(g_app, currentState, renderPipeline);
        }

        //  render the RmlUi overlay in-game too (HUD / pause), over the scene and
        // under the ImGui debug layer. Menus still render via the else-branch above; this path
        // shows whatever in-game document is loaded (hud.rml on entry).
        if (pendingBundle) {
            pendingBundle.reset();
            developerConsole.Log()->Push(Developer::LogSeverity::Error,
                                         "Capture frame unavailable");
        }
        const double ui_phases_before = Attribution::phase_total_ms();
        const auto _rb_ui_t0 = std::chrono::steady_clock::now(); //
        {
            Luminumbra::Rendering::PassGl::ScopedDebugGroup ui_group("UI");
            LUMIN_PROFILE_ZONE_N("UI render");
            // The free camera hides the HUD by not drawing it. The document stays loaded.
            const bool hud_hidden = g_app.hud.freeCamera.active() && !g_app.hud.paused &&
                                    !(g_uiManager && g_uiManager->DeveloperDebuggerVisible());
            if (currentState == GameState::IN_GAME && g_uiManager && !hud_hidden) {
                g_uiManager->Render();
            }

            if (g_app.overlay.imgui_enabled) {
                if (DeveloperUiAllowed(g_app)) {
                    if (developerConsole.Widgets().Visible("perf.hud"))
                        observeHud(inspectedRender);
                    Developer::DeveloperFrameAdapter developerFrame;
                    developerFrame.draw = [&](const Developer::WidgetDef& def,
                                              const Developer::DrawFn& contents) {
                        const auto place =
                            g_uiManager ? g_uiManager->HudOverlay(def.id, ImGui::GetFontSize())
                                        : std::nullopt;
                        if (place && !place->visible)
                            return;
                        Developer::OverlayPlacement overlay;
                        if (place)
                            overlay = {place->x,
                                       place->y,
                                       place->display_scale * place->scale,
                                       place->opacity};
                        Developer::DrawDeveloperWidget(developerConsole.Widgets(),
                                                       developerFrame,
                                                       def,
                                                       contents,
                                                       place ? &overlay : nullptr);
                        if (place)
                            g_uiManager->MeasureHudOverlay(
                                def.id, *place, overlay.width, overlay.height);
                    };
                    developerConsole.Draw(developerFrame);
                } else if (capture_region_panel && currentState == GameState::IN_GAME &&
                           gameSession) {
                    DrawRegionPanelCapture(draw_region_panel);
                }
                RefreshInputOwnership(window);
                ImGui::Render();
                Luminumbra::Rendering::Rhi::ImGuiBackend::render(ImGui::GetDrawData());
            }
        }
        if (g_rb_active || frame_attribution_enabled)
            rb_ui_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                 _rb_ui_t0)
                           .count(); //
        rb_ui_ms -= Attribution::phase_total_ms() - ui_phases_before;

        // Capture an additional, unmeasured frame before presentation. Hidden-window
        // front buffers are not a portable readback source (Mesa can return black).
        // Using the frame after the measured interval keeps readback out of its timings.
        if (g_rb_active && currentState == GameState::IN_GAME &&
            g_app.benchmark.measuredFrames == g_app.capture.render_benchmark_frames &&
            renderPipeline.render_uploads_settled() &&
            !g_app.capture.render_benchmark_screenshot.empty()) {
            Luminumbra::Rendering::RenderPipeline::CaptureCleanup diagnostic_cleanup(
                renderPipeline);
            int width = 0, height = 0;
            glfwGetFramebufferSize(window, &width, &height);
            bool screenshot_complete = false;
            const auto screenshot =
                std::filesystem::path(g_app.capture.render_benchmark_screenshot);
            // The failure report written beside the screenshot is part of this capture.
            const std::vector<std::filesystem::path> screenshot_sidecars{
                Luminumbra::Rendering::BenchmarkScreenshotFailureReport(screenshot)};
            const Luminumbra::Rendering::RenderPipeline::CaptureDestinationReservation
                destination_reservation(renderPipeline, screenshot, screenshot_sidecars);
            const bool destination_available = destination_reservation.acquired();
            std::size_t pixel_bytes = 0;
            if (destination_available &&
                Luminumbra::Rendering::CapturePixelBytes(width, height, 3, pixel_bytes)) {
                std::vector<unsigned char> pixels;
                if (Rhi::read_backbuffer_rgb8(window_host, width, height, pixels)) {
                    const auto write_screenshot = [&] {
                        return WritePixelBufferPpm(screenshot, width, height, pixels);
                    };
                    if (!renderPipeline.capture_diagnostics_enabled()) {
                        screenshot_complete = write_screenshot();
                    } else {
                        screenshot_complete = renderPipeline.diagnostic_capture_ready() &&
                                              Luminumbra::Rendering::WithCaptureManifest(
                                                  screenshot,
                                                  Luminumbra::Rendering::ObserveCaptureManifest(
                                                      *gameSession,
                                                      renderPipeline,
                                                      width,
                                                      height,
                                                      resolved_graphics,
                                                      g_app.overlay.wireframe_mode,
                                                      true),
                                                  write_screenshot);
                    }
                    if (screenshot_complete && renderPipeline.capture_diagnostics_enabled()) {
                        screenshot_complete = renderPipeline.capture_diagnostics(screenshot);
                    }
                }
                if (screenshot_complete)
                    LUMINUMBRA_CORE_INFO(
                        "Render benchmark screenshot -> {} ({}x{}, unmeasured frame)",
                        g_app.capture.render_benchmark_screenshot,
                        width,
                        height);
            }
            renderPipeline.end_diagnostic_capture();
            if (!destination_available) {
                exit_code = 2;
                LUMINUMBRA_CORE_ERROR("Benchmark capture destination occupied or inaccessible: {}",
                                      screenshot.string());
            } else if (!screenshot_complete)
                capture_failure(Luminumbra::Rendering::BenchmarkScreenshotFailureReport(
                                    g_app.capture.render_benchmark_screenshot),
                                "benchmark_screenshot_incomplete",
                                true);
        }

        if (g_rb_active && currentState == GameState::IN_GAME &&
            g_app.benchmark.measuredFrames == g_app.capture.render_benchmark_frames &&
            renderPipeline.render_uploads_settled() && !terrain_coverage_dir.empty()) {
            terrain_coverage_capture_ok =
                renderPipeline.capture_terrain_coverage(terrain_coverage_dir);
            if (!terrain_coverage_capture_ok) {
                LUMINUMBRA_CORE_ERROR("Terrain coverage capture failed: {}", terrain_coverage_dir);
                exit_code = 2;
            }
        }

        if (g_app.capture.timelapse_frames > 0 && !g_app.hud.game->wildlifeCapture.lost) {
            if (!CaptureTimelapseFrame(g_app,
                                       window_host,
                                       window,
                                       currentState,
                                       timelapse_presentation_ready,
                                       gameSession.get(),
                                       renderPipeline,
                                       resolved_graphics,
                                       g_procgen))
                capture_failure(g_app.capture.timelapse_dir / "timelapse.json",
                                "timelapse_capture_incomplete");
        }
        //  CPU-submit ends here (all GL work for the frame is
        // queued); present begins. With vsync off the swap drains the driver
        // queue, so its duration is the GPU/present wait.
        if (measuring_v3)
            benchmark_queries->end_frame();
        // Resolve again after UI changes; settings callbacks only change the model.
        const int swap_interval =
            luminumbra::core::ResolveFramePacing(
                g_systemConfig.user().vsync, g_systemConfig.user().frame_cap, pacing_overrides)
                    .vsync
                ? 1
                : 0;
        window_host.set_swap_interval(swap_interval);
        // Boot and nested swaps have no corresponding frame-attribution.csv row.
        if (Luminumbra::Rendering::PassGl::group_timing().owner && frame_recorder.active())
            Luminumbra::Rendering::PassGl::group_timing().attribution_frame = attribution_frame + 1;
        renderPipeline.end_gpu_pass_timing_presentation();
        if (g_rb_active)
            g_rb_before_swap = std::chrono::steady_clock::now();
        const auto _beforeSwap = std::chrono::steady_clock::now();
        const bool presented = window_host.present();
        if (presented && currentState == GameState::WORLD_LOADING)
            world_entry.loading_painted();
        const auto benchmark_present_end = benchmark_v3 ? std::chrono::steady_clock::now()
                                                        : std::chrono::steady_clock::time_point{};
        const bool far_frame_drawn =
            (currentState == GameState::IN_GAME || currentState == GameState::WORLD_LOADING) &&
            HasCurrentFarFrame(renderPipeline);
        if (far_frame_drawn)
            report_far_transition();
        // runtime telemetry ( implementation note): localize slideshow-on-move frames. Logs the
        // phase split for any frame slower than ~30 fps. sim = TickSimulation
        // (physics+ecology), stream = SHIELD_WorldSystem::update, render = render_frame CPU,
        // present = swap wait.
        {
            const auto _now = std::chrono::steady_clock::now();
            const double _wallMs =
                std::chrono::duration<double, std::milli>(_now - _frameStart).count();
            const double _presentMs =
                std::chrono::duration<double, std::milli>(_now - _beforeSwap).count();
            // Entry callers run before the ordinary render bucket is populated,
            // including benchmark reloads. Keep nested phases/rebuilds exclusive.
            const double entry_stream_ms =
                entry_presentation_work.water + entry_presentation_work.observe;
            rb_stream_ms += entry_stream_ms;
            rb_render_call_ms += entry_presentation_work.total - entry_stream_ms;
            rb_render_bucket_ms +=
                entry_presentation_work.total - entry_stream_ms - entry_presentation_work.scatter -
                entry_presentation_work.nested_foliage - entry_presentation_work.phases;
            rb_scatter_ms += entry_presentation_work.scatter;
            rb_foliage_ms += entry_presentation_work.foliage;
            const auto& foliage_frame = foliage_scope.snapshot();
            const auto& foliage_attribution = foliage_frame.rebuild;
            const Attribution::FrameBuckets buckets{.sim = rb_sim_ms,
                                                    .stream = rb_stream_ms,
                                                    .render = rb_render_bucket_ms,
                                                    .present = _presentMs,
                                                    .foliage = foliage_frame.rebuild_ms,
                                                    .scatter = rb_scatter_ms,
                                                    .rebake = rb_rebake_ms,
                                                    .poll = rb_poll_ms,
                                                    .menu = rb_menu_ms,
                                                    .ui = rb_ui_ms};
            ++attribution_frame;
            if (frame_recorder.active()) {
                if (!frame_recorder.record(attribution_frame,
                                           _wallMs,
                                           buckets,
                                           foliage_attribution,
                                           foliage_frame.capacity,
                                           foliage_frame.count_known,
                                           foliage_frame.generated_count,
                                           foliage_frame.count_generation,
                                           phase_scope.snapshot(),
                                           foliage_frame.uploads,
                                           water_scope.snapshot()))
                    LUMINUMBRA_CORE_ERROR("Frame attribution CSV write failed");
            }
            // The profile-fly window logs every slow frame, so loading cannot
            // exhaust the general cap before the measured interval.
            const bool profile_fly_frame = g_app.profileFly.initialized;
            // Taken every frame, so a slow frame reports its own steps only.
            const auto cpu_steps = renderPipeline.take_frame_cpu_steps();
            if (profile_fly_frame)
                ++g_app.profileFly.frames;
            if (profile_fly_frame && g_camera)
                g_app.profileFly.path.record(g_app.profileFly.elapsed,
                                             g_camera->Position.x,
                                             g_camera->Position.y,
                                             g_camera->Position.z);
            if (_wallMs > 12.0 && (profile_fly_frame || g_app.telemetry.slowFrameCount++ < 400)) {
                const auto slow_far = renderPipeline.far_world_reporting_state();
                const double _other =
                    frame_attribution_enabled
                        ? buckets.other(_wallMs, phase_scope.snapshot())
                        : _wallMs - rb_sim_ms - rb_stream_ms - rb_render_call_ms - _presentMs;
                const auto& slow_uploads = renderPipeline.get_last_mesh_upload_stats();
                LUMINUMBRA_CORE_WARN(
                    "SLOWFRAME {:.1f}ms ({:.0f}fps): sim={:.1f} stream={:.1f} "
                    "render={:.1f} present={:.1f} other={:.1f} | "
                    "foliage_inst={:.1f} scatter={:.1f} rebake={:.1f} poll={:.1f} "
                    "foliage={:.1f} menu={:.1f} ui={:.1f} | "
                    "terrain_pending={} terrain_adopted={} terrain_failures={} "
                    "terrain_ms={:.1f} water_pending={} water_adopted={} "
                    "water_failures={} water_ms={:.1f} | "
                    "far_requested={} far_effective={} far_refusal={} "
                    "far_suppressed={} far_submission_refusal={} far_settled={}",
                    _wallMs,
                    1000.0 / _wallMs,
                    rb_sim_ms,
                    rb_stream_ms,
                    rb_render_bucket_ms,
                    _presentMs,
                    _other,
                    rb_foliage_ms,
                    rb_scatter_ms,
                    rb_rebake_ms,
                    rb_poll_ms,
                    foliage_frame.rebuild_ms,
                    rb_menu_ms,
                    rb_ui_ms,
                    slow_uploads.terrain_uploads_deferred,
                    slow_uploads.terrain_budget.adopted,
                    slow_uploads.terrain_upload_failures,
                    slow_uploads.terrain_budget.elapsed_ms,
                    slow_uploads.water_uploads_deferred,
                    slow_uploads.water_budget.adopted,
                    slow_uploads.water_upload_failures,
                    slow_uploads.water_budget.elapsed_ms,
                    Luminumbra::Rendering::FarWorldModeName(slow_far.selection.requested),
                    far_frame_drawn
                        ? Luminumbra::Rendering::FarWorldModeName(slow_far.selection.effective)
                        : "pending",
                    far_frame_drawn
                        ? Luminumbra::Rendering::FarWorldRefusalName(slow_far.selection.refusal)
                        : "None",
                    Luminumbra::Rendering::FarWorldReportSuppressed(slow_far),
                    Luminumbra::Rendering::FarWorldSubmissionRefusalName(
                        slow_far.submission_refusal),
                    slow_far.coverage_settled);
                LUMINUMBRA_CORE_WARN("  render-split: {}", cpu_steps.describe(rb_render_call_ms));
                // The session line below only exists once far land is published.
                if (const auto far_land = renderPipeline.far_land_preparation(); far_land.active)
                    LUMINUMBRA_CORE_WARN("  far-prepare: tiles={}/{} capture_work={} "
                                         "wait_ms={:.3f} pump_ms={:.3f}",
                                         far_land.planned,
                                         far_land.wanted,
                                         far_land.capture_work,
                                         far_land.wait_ms,
                                         far_land.pump_ms);
                const auto& slow_authority = renderPipeline.far_world_diagnostic();
                if (slow_authority.authority_kind ==
                    Luminumbra::Rendering::FarWorldAuthorityKind::Session) {
                    LUMINUMBRA_CORE_WARN(
                        "  far-session: generation={}/{} serial={}/{} ready={} manifest={} "
                        "source_error={} capture_error={} admission_status={}",
                        slow_authority.serving_committed_generation,
                        slow_authority.bake_generation,
                        slow_authority.serving_serial,
                        slow_authority.target_serial,
                        slow_authority.latest_target_ready,
                        slow_authority.manifest_fingerprint,
                        static_cast<int>(slow_authority.source_failure.source),
                        static_cast<int>(slow_authority.source_failure.capture),
                        static_cast<int>(renderPipeline.far_world_renderer().AdmissionStatus()));
                    if (slow_authority.refresh_work) {
                        const auto& work = *slow_authority.refresh_work;
                        LUMINUMBRA_CORE_WARN(
                            "  far-refresh: read_bytes={} copied_bytes={} decode_work={} "
                            "source_ms={:.3f} capture_work={} admission_work={} "
                            "admission_records={} height_observations={} cpu_far_session_ms={:.3f}",
                            work.source_read_bytes,
                            work.source_copied_bytes,
                            work.source_decode_work,
                            work.source_ms,
                            work.capture_work,
                            work.admission_work,
                            work.admission_records,
                            work.admission_height_observations,
                            renderPipeline.get_last_render_pass_stats().cpu_far_session_ms);
                    } else {
                        LUMINUMBRA_CORE_WARN("  far-refresh: work unavailable");
                    }
                }
                if (entry_presentation_work.total > 0) {
                    LUMINUMBRA_CORE_WARN("  entry-split: total={:.3f} water={:.3f} scatter={:.3f} "
                                         "foliage={:.3f} render={:.3f} observe={:.3f}",
                                         entry_presentation_work.total,
                                         entry_presentation_work.water,
                                         entry_presentation_work.scatter,
                                         entry_presentation_work.foliage,
                                         entry_presentation_work.render,
                                         entry_presentation_work.observe);
                }
                if (frame_attribution_enabled) {
                    const auto& phases = phase_scope.snapshot();
                    for (std::size_t index = 0; index < Attribution::kPhaseCount; ++index)
                        LUMINUMBRA_CORE_WARN(
                            "  phase {}={:.3f}ms",
                            Attribution::phase_name(static_cast<Attribution::Phase>(index)),
                            phases.milliseconds()[index]);
                    const auto& water = water_scope.snapshot();
                    LUMINUMBRA_CORE_WARN(
                        "  water-split: selection={:.3f} seed_inputs={:.3f} "
                        "initialization={:.3f} sim={:.3f} seam={:.3f} bookkeeping={:.3f} "
                        "precomputed={} fallback={} stale={}",
                        water.selection_ms,
                        water.seed_inputs_ms,
                        water.initialization_ms,
                        water.sim_ms,
                        water.seam_ms,
                        water.bookkeeping_ms,
                        water.precomputed_columns,
                        water.fallback_columns,
                        water.stale_columns);
                }
                if (frame_attribution_enabled)
                    LUMINUMBRA_CORE_WARN(
                        "  foliage-split: signature={:.3f} sort={:.3f} surface={:.3f} "
                        "repack={:.3f} hash={:.3f} upload={:.3f} palette_scratch={:.3f} "
                        "dispatch={:.3f} cpu_fallback={:.3f} rebuild_calls={} reason_mask={} "
                        "admitted={} "
                        "misses={} deferred={} copied_bytes={} hashed_bytes={} uploaded_bytes={} "
                        "scratch_bytes={} backlog={} path={} fallback={} dirty_columns={} "
                        "worker_dispatched={} worker_completed={} worker_stale_rejected={} "
                        "worker_queue_age_frames={} other={:.3f} total={:.3f}",
                        foliage_attribution.signature_ms,
                        foliage_attribution.sort_ms,
                        foliage_attribution.surface_ms,
                        foliage_attribution.repack_ms,
                        foliage_attribution.hash_ms,
                        foliage_attribution.upload_ms,
                        foliage_attribution.palette_scratch_ms,
                        foliage_attribution.dispatch_ms,
                        foliage_attribution.cpu_fallback_ms,
                        foliage_attribution.rebuild_calls,
                        foliage_attribution.reasons,
                        foliage_attribution.admitted_columns,
                        foliage_attribution.surface_misses,
                        foliage_attribution.deferred_columns,
                        foliage_attribution.copied_bytes,
                        foliage_attribution.hashed_bytes,
                        foliage_attribution.uploaded_bytes,
                        foliage_attribution.scratch_bytes,
                        foliage_attribution.backlog,
                        Attribution::path_name(foliage_attribution.path),
                        Attribution::fallback_name(foliage_attribution.fallback),
                        foliage_attribution.dirty_columns,
                        foliage_attribution.worker_dispatched,
                        foliage_attribution.worker_completed,
                        foliage_attribution.worker_stale_rejected,
                        foliage_attribution.worker_queue_age_frames,
                        foliage_attribution.other(foliage_frame.rebuild_ms),
                        foliage_frame.rebuild_ms);
                if (gameSession && gameSession->GetWorldSystem()) {
                    const auto& st = gameSession->GetWorldSystem()->dbg_stream_timings();
                    LUMINUMBRA_CORE_WARN(
                        "  stream-split: process_completed={:.1f} telemetry={:.1f} "
                        "activation={:.1f} water={:.1f} meshing_pass={:.1f} collision={:.1f}",
                        st.process_completed,
                        st.telemetry,
                        st.activation,
                        st.water,
                        st.meshing_pass,
                        st.collision);
                }
                if (profile_fly_frame) {
                    ++g_app.profileFly.slow_frames;
                    LUMINUMBRA_CORE_WARN("  profile-fly: t={:.3f} frame={}",
                                         g_app.profileFly.elapsed,
                                         g_app.profileFly.frames);
                }
            }
        }

        // HONEST measurement substrate. wall = max(CPU_submit,
        // GPU_work) + present. The old benchmark summed per-pass GPU timers ONLY
        // and was blind to the CPU-submit win this path provides; it also ran at idle
        // clock, so it now reports NVML power+clock to prove the GPU is at boost.
        if (g_rb_active &&
            (currentState == GameState::IN_GAME || (benchmark_v4 && benchmark_world_checked)) &&
            gameSession) {
            const auto rb_now =
                benchmark_v3 ? benchmark_present_end : std::chrono::steady_clock::now();
            const double cpu_submit_ms =
                std::chrono::duration<double, std::milli>(g_rb_before_swap - g_rb_frame_start)
                    .count();
            const double present_ms =
                std::chrono::duration<double, std::milli>(rb_now - g_rb_before_swap).count();
            auto& rb_prev_end = g_app.benchmark.previousFrameEnd;
            double wall_ms = 0.0;
            if (rb_prev_end.time_since_epoch().count() != 0)
                wall_ms = std::chrono::duration<double, std::milli>(rb_now - rb_prev_end).count();
            if (measuring_v3) {
                auto& sample = measured_samples->at(measured_frame_id);
                if (rb_prev_end.time_since_epoch().count() != 0)
                    sample.wall = wall_ms;
                sample.cpu = cpu_submit_ms;
                sample.present = present_ms;
                if (traversal && !benchmark_v4) {
                    if (traversal_target_tick % traversal->tickRate == 0)
                        measured_resources.heap_bytes = Measurement::allocated_heap_bytes();
                    traversal_resources.append(measured_resources);
                }
                if (traversal && g_camera) {
                    traversal_camera_records.append(
                        {traversal_target_tick,
                         {g_camera->Position.x, g_camera->Position.y, g_camera->Position.z},
                         g_camera->Yaw,
                         g_camera->Pitch});
                }
                if (g_app.overlay.wireframe_mode)
                    observed_wireframe = true;
                if (g_app.overlay.debug_view_mode != 0)
                    observed_debug_view = g_app.overlay.debug_view_mode;
                if (g_app.capture.timeScale != 1.0f)
                    observed_time_scale = g_app.capture.timeScale;
            }
            if (benchmark_v4 && measuring_v3) {
                traversal_ticks = static_cast<std::uint64_t>(traversal_target_tick);
                const auto selection = renderPipeline.far_world_reporting_state().selection;
                const auto cave = renderPipeline.far_world_renderer().CavePolicy(selection);
                const auto* world = gameSession->GetWorldSystem();
                const auto& uploads = renderPipeline.get_last_mesh_upload_stats();
                const auto* foliage = renderPipeline.foliage();
                const bool in_game = currentState == GameState::IN_GAME;
                const auto& streaming = world->get_streaming_telemetry_stats();
                const bool region_scheduler_fault =
                    gameSession->GetRegionSchedulerFault().has_value();
                const bool settled = in_game && !region_scheduler_fault && streaming.quiescent() &&
                                     uploads.terrain_upload_candidates == 0 &&
                                     uploads.water_upload_candidates == 0 &&
                                     (!foliage || !foliage->build_pending()) && scenario_ready &&
                                     !scenario_failed;
                const auto region =
                    Luminumbra::world::ActiveRegionLedger::region_at(g_camera->Position);
                bool camera_in_air = false;
                if (traversal->kind == "cave" && in_game) {
                    const auto coords = world->world_to_chunk_coords(g_camera->Position);
                    const auto chunk = world->find_streamed_chunk(coords);
                    constexpr std::size_t size_x = Luminumbra::CHUNK_SIZE_X + 1;
                    constexpr std::size_t size_y = Luminumbra::CHUNK_SIZE_Y + 1;
                    constexpr std::size_t size_z = Luminumbra::CHUNK_SIZE_Z + 1;
                    // Read one nearest lattice sample only after checking the exact fixed bound.
                    if (chunk && chunk->get_state() == Luminumbra::ChunkState::Ready &&
                        chunk->sdf_data.size() == size_x * size_y * size_z) {
                        const auto local =
                            g_camera->Position -
                            glm::vec3(coords * Luminumbra::IVec3(Luminumbra::CHUNK_SIZE_X,
                                                                 Luminumbra::CHUNK_SIZE_Y,
                                                                 Luminumbra::CHUNK_SIZE_Z));
                        const auto x = static_cast<std::size_t>(
                            std::clamp(std::lround(local.x), 0L, static_cast<long>(size_x - 1)));
                        const auto y = static_cast<std::size_t>(
                            std::clamp(std::lround(local.y), 0L, static_cast<long>(size_y - 1)));
                        const auto z = static_cast<std::size_t>(
                            std::clamp(std::lround(local.z), 0L, static_cast<long>(size_z - 1)));
                        camera_in_air = chunk->sdf_data[x + y * size_x + z * size_x * size_y] > 0;
                    }
                }
                const auto transitions_begin = workload_transition_records.size();
                if (in_game && !g_app.hud.paused) {
                    const auto& transitions = gameSession->GetRegionSchedule().transitions;
                    if (transitions.size() > workload_transition_records.remaining()) {
                        LUMINUMBRA_CORE_ERROR("Benchmark region observations exceed bounds");
                        exit_code = 2;
                        break;
                    }
                    for (const auto& transition : transitions)
                        workload_transition_records.append({{transition.key.x, transition.key.z},
                                                            static_cast<int>(transition.from),
                                                            static_cast<int>(transition.to)});
                }
                const auto menu = Measurement::observe_menu(
                    in_game, g_app.hud.paused, [&](const char* identifier) {
                        if (traversal->kind != "menu_entry" || !g_uiManager ||
                            !g_uiManager->GetContext())
                            return false;
                        const auto* document = g_uiManager->GetContext()->GetDocument(identifier);
                        return document && document->IsVisible();
                    });
                workload_frame_records.append(
                    {.tick = traversal_target_tick,
                     .presentation_seconds =
                         *Luminumbra::Client::presentation_clock().capture_seconds(),
                     .frame = measured_frame_id,
                     .state = menu.state,
                     .ui_document = menu.document,
                     .paused = menu.paused,
                     .region = {region.x, region.z},
                     .transitions_begin = transitions_begin,
                     .transitions_end = workload_transition_records.size(),
                     .far_requested = Luminumbra::Rendering::FarWorldModeName(selection.requested),
                     .far_effective = Luminumbra::Rendering::FarWorldModeName(selection.effective),
                     .far_refusal = Luminumbra::Rendering::FarWorldRefusalName(selection.refusal),
                     .cave_requested = cave.requested
                                           ? std::optional<int>(static_cast<int>(*cave.requested))
                                           : std::nullopt,
                     .cave_effective = cave.effective
                                           ? std::optional<int>(static_cast<int>(*cave.effective))
                                           : std::nullopt,
                     .underground = in_game && g_camera->Position.y <
                                                   world->GetTerrainHeightAt(g_camera->Position.x,
                                                                             g_camera->Position.z),
                     .camera_in_air = camera_in_air,
                     .foliage_build_generation = foliage ? foliage->build_generation() : 0,
                     .terrain_uploads = uploads.terrain_uploads,
                     .stream_queue_depth = streaming.last_queue_depth,
                     .stream_generation_batches = streaming.generation_batches,
                     .stream_meshing_batches = streaming.meshing_batches,
                     .stream_pending_lod_chunks = streaming.pending_lod_chunks,
                     .stream_promotion_pending = streaming.promotion_pending,
                     .region_scheduler_fault = region_scheduler_fault,
                     .terrain_upload_candidates = uploads.terrain_upload_candidates,
                     .water_upload_candidates = uploads.water_upload_candidates,
                     .foliage_pending = foliage && foliage->build_pending(),
                     .world_ready = scenario_ready && !scenario_failed,
                     .settled = settled});
                reload_interval.observe(measured_frame_id, settled, rb_now);
            }
            rb_prev_end = rb_now;

            if (!g_rb_nvml_tried) {
                g_rb_nvml_tried = true;
                g_rb_nvml_ok = g_rb_nvml.init(gl_renderer.vendor, gl_renderer.renderer);
            }
            double gpu_power_w = std::numeric_limits<double>::quiet_NaN();
            double gpu_clock_mhz = std::numeric_limits<double>::quiet_NaN();
            const bool nv = g_rb_nvml_ok && g_rb_nvml.sample(gpu_power_w, gpu_clock_mhz) &&
                            std::isfinite(gpu_power_w) && std::isfinite(gpu_clock_mhz);

            // At most the requested warmup and measured frames plus one final
            // capture observation (8192 total); retries never grow this array.
            const bool record_warmup =
                g_app.benchmark.warmupFrames < g_app.capture.render_benchmark_warmup &&
                (g_app.benchmark.warmupFrames + 1 < g_app.capture.render_benchmark_warmup ||
                 (renderPipeline.render_uploads_settled() &&
                  !Measurement::LadderBuildsPending(renderPipeline.far_world_diagnostic())));
            const bool record_measured =
                upload_warmup_complete &&
                g_app.benchmark.measuredFrames < g_app.capture.render_benchmark_frames;
            const bool record_capture =
                upload_warmup_complete &&
                g_app.benchmark.measuredFrames == g_app.capture.render_benchmark_frames &&
                renderPipeline.render_uploads_settled();
            if (!terrain_coverage_dir.empty() &&
                (record_warmup || record_measured || record_capture) &&
                terrain_coverage_frames.size() <
                    static_cast<std::size_t>(g_app.capture.render_benchmark_warmup) +
                        static_cast<std::size_t>(g_app.capture.render_benchmark_frames) + 1) {
                auto coverage = renderPipeline.terrain_coverage_diagnostics();
                coverage["benchmark_phase"] =
                    g_app.benchmark.warmupFrames < g_app.capture.render_benchmark_warmup ? "warmup"
                    : g_app.benchmark.measuredFrames < g_app.capture.render_benchmark_frames
                        ? "measured"
                        : "capture";
                terrain_coverage_frames.push_back(std::move(coverage));
            }
            const auto& s = renderPipeline.get_last_render_pass_stats();
            auto& rb_warm = g_app.benchmark.warmupFrames;
            auto& rb_count = g_app.benchmark.measuredFrames;
            auto& rb_nv_count = g_app.benchmark.nvmlSampleCount;
            auto& rb_shadow = g_app.benchmark.shadow;
            auto& rb_gbuffer = g_app.benchmark.gbuffer;
            auto& rb_ssao = g_app.benchmark.ssao;
            auto& rb_ssao_blur = g_app.benchmark.ssaoBlur;
            auto& rb_lighting = g_app.benchmark.lighting;
            auto& rb_water = g_app.benchmark.water;
            auto& rb_skybox = g_app.benchmark.skybox;
            auto& rb_particle = g_app.benchmark.particle;
            auto& rb_foliage = g_app.benchmark.foliage;
            auto& rb_aerial = g_app.benchmark.aerial;
            auto& rb_final = g_app.benchmark.finalBlit;
            auto& rb_total = g_app.benchmark.total;
            auto& rb_cpu = g_app.benchmark.cpu;
            auto& rb_present = g_app.benchmark.present;
            auto& rb_wall = g_app.benchmark.wall;
            auto& rb_power = g_app.benchmark.power;
            auto& rb_clock = g_app.benchmark.clock;
            auto& rb_cpu_prep = g_app.benchmark.cpuPrepare;
            auto& rb_cpu_shadow = g_app.benchmark.cpuShadow;
            auto& rb_cpu_gbuf = g_app.benchmark.cpuGbuffer;
            auto& rb_cpu_post = g_app.benchmark.cpuPost;
            auto& rb_cpu_prop = g_app.benchmark.cpuStaticProp;
            auto& rb_sim = g_app.benchmark.sim;
            auto& rb_stream = g_app.benchmark.stream;
            auto& rb_foliage_rebuild = g_app.benchmark.foliageRebuild;
            auto& rb_ui = g_app.benchmark.ui;
            auto& rb_render_call = g_app.benchmark.renderCall;
            auto& rb_poll = g_app.benchmark.poll;
            auto& rb_scatter = g_app.benchmark.scatter; // unattributed-CPU localization
            auto& rb_nv_ever = g_app.benchmark.nvmlEver;

            if (rb_warm >= g_app.capture.render_benchmark_warmup &&
                rb_count >= g_app.capture.render_benchmark_frames &&
                !renderPipeline.render_uploads_settled())
                ++upload_capture_wait_frames;

            if (!upload_warmup_complete) {
                // Warmup is a minimum. Hold its final frame until presentation
                // has caught up; traversal measurement still includes streaming.
                if (rb_warm + 1 < g_app.capture.render_benchmark_warmup ||
                    wait_for_uploads(warmup_upload_wait,
                                     "benchmark_warmup",
                                     g_app.capture.render_benchmark_path,
                                     &warmup_upload_budget)) {
                    if (rb_warm < g_app.capture.render_benchmark_warmup)
                        ++rb_warm;
                    if (benchmark_v4) {
                        workload_warmup_wall.push_back(wall_ms > 0 ? wall_ms
                                                                   : cpu_submit_ms + present_ms);
                        if (rb_warm == g_app.capture.render_benchmark_warmup) {
                            observe_workload_window("warmup");
                            rb_prev_end = std::chrono::steady_clock::now();
                        }
                    }
                    upload_warmup_complete = rb_warm >= g_app.capture.render_benchmark_warmup;
                } else
                    ++upload_warmup_wait_frames;
            } else if (rb_count < g_app.capture.render_benchmark_frames) {
                const auto frame_id =
                    static_cast<std::uint64_t>(rb_warm) + static_cast<std::uint64_t>(rb_count);
                auto& frame_sample = benchmark_v3 ? measured_samples->at(frame_id)
                                                  : measured_samples->append(frame_id);
                const auto far_state = renderPipeline.far_world_reporting_state();
                frame_sample.far_render = far_render;
                frame_sample.instances = s.instances;
                frame_sample.prop_submit_ms = s.cpu_static_prop_ms;
                auto& far_sample = frame_sample.far_world;
                far_sample.requested_mode =
                    Luminumbra::Rendering::FarWorldModeName(far_state.selection.requested);
                far_sample.effective_mode =
                    Luminumbra::Rendering::FarWorldModeName(far_state.selection.effective);
                far_sample.refusal =
                    Luminumbra::Rendering::FarWorldRefusalName(far_state.selection.refusal);
                far_sample.submission_refusal =
                    Luminumbra::Rendering::FarWorldSubmissionRefusalName(
                        far_state.submission_refusal);
                far_sample.suppressed = Luminumbra::Rendering::FarWorldReportSuppressed(far_state);
                far_sample.coverage_settled = far_state.coverage_settled;
#ifdef LUMINUMBRA_ENABLE_GNS
                far_sample.gns_compiled = true;
#endif
                far_sample.active_regions = gameSession->ActiveRegionsEnabled();
                if (const auto* world = gameSession->GetWorldSystem()) {
                    far_sample.water_cells_per_side = world->debug_water_sim_resolution();
                    const auto& streaming = world->get_last_streaming_budget_stats();
                    far_sample.generation_pending = streaming.deferred_generation;
                    far_sample.meshing_pending = streaming.deferred_meshing;
                    far_sample.generation_outstanding = streaming.generation_job_active;
                    far_sample.meshing_outstanding = streaming.meshing_job_active;
                }
                far_sample.terrain_uploads_pending =
                    renderPipeline.get_last_mesh_upload_stats().terrain_uploads_deferred;
                if (const auto* foliage = renderPipeline.foliage())
                    far_sample.grass_density_scale = foliage->density_scale();
                Measurement::capture_far_world_authority(
                    far_sample,
                    renderPipeline.far_world_diagnostic(),
                    renderPipeline.far_world_renderer().AdmissionStatus() ==
                        Luminumbra::Rendering::FarHandoffAdmissionStatus::Pending);
                // Legacy stats retain the last value on a missed poll. Do not present
                // a rolling value as a completed average for the measured window.
                for (std::size_t pass = 0; pass < missing_gpu_samples.size(); ++pass)
                    if (!s.gpu_timing.milliseconds[pass] && !s.gpu_timing.skipped[pass])
                        missing_gpu_samples[pass] = true;
                rb_shadow += s.shadow_gpu_ms;
                rb_gbuffer += s.gbuffer_gpu_ms;
                rb_ssao += s.ssao_gpu_ms;
                rb_ssao_blur += s.ssao_blur_gpu_ms;
                rb_lighting += s.lighting_gpu_ms;
                rb_water += s.water_gpu_ms;
                rb_skybox += s.skybox_gpu_ms;
                rb_particle += s.particle_gpu_ms;
                rb_foliage += s.foliage_gpu_ms;
                rb_aerial += s.aerial_gpu_ms;
                rb_final += s.final_blit_gpu_ms;
                const std::array stage_times = {
                    s.depth_blit_to_lighting_gpu_ms,
                    s.opaque_snapshot_gpu_ms,
                    s.froxel_inject_gpu_ms,
                    s.froxel_integrate_gpu_ms,
                    s.taau_resolve_gpu_ms,
                    s.foliage_count_gpu_ms,
                    s.foliage_prefix_gpu_ms,
                    s.foliage_emit_gpu_ms,
                    s.cloud_dome_gpu_ms,
                    s.cloud_composite_gpu_ms,
                };
                for (std::size_t stage = 0; stage < stage_times.size(); ++stage) {
                    gpu_stage_totals[stage] += stage_times[stage];
                    if (Measurement::kLegacyPassCount + stage < Measurement::kSummedPassCount) {
                        rb_total += stage_times[stage];
                    }
                }
                rb_total += s.shadow_gpu_ms + s.gbuffer_gpu_ms + s.ssao_gpu_ms +
                            s.ssao_blur_gpu_ms + s.lighting_gpu_ms + s.water_gpu_ms +
                            s.skybox_gpu_ms + s.particle_gpu_ms + s.foliage_gpu_ms +
                            s.aerial_gpu_ms + s.final_blit_gpu_ms;
                rb_cpu += cpu_submit_ms;
                rb_present += present_ms;
                rb_wall += wall_ms;
                rb_cpu_prep += s.cpu_prepare_ms;
                g_app.benchmark.drawPreparation.add(tick_preparation);
                rb_cpu_shadow += s.cpu_shadow_ms;
                rb_cpu_gbuf += s.cpu_gbuffer_ms;
                rb_cpu_post += s.cpu_post_ms;
                rb_cpu_prop += s.cpu_static_prop_ms;
                rb_sim += rb_sim_ms;
                rb_stream += rb_stream_ms;
                rb_foliage_rebuild += rb_foliage_ms;
                rb_ui += rb_ui_ms;
                rb_render_call += rb_render_call_ms;
                rb_poll += rb_poll_ms;
                rb_scatter += rb_scatter_ms;
                if (nv) {
                    rb_power += gpu_power_w;
                    rb_clock += gpu_clock_mhz;
                    last_nvml_sample = rb_count;
                    ++rb_nv_count;
                    rb_nv_ever = true;
                }
                ++rb_count;
                if (traversal && measuring_v3) {
                    traversal_measured_duration =
                        std::chrono::duration<double>(rb_now - traversal_start).count();
                    if (traversal_ticks == static_cast<std::uint64_t>(traversal->expectedTicks)) {
                        g_app.capture.render_benchmark_frames = rb_count;
                        if (benchmark_v4)
                            observe_workload_window("measured");
                    } else if (rb_count == static_cast<int>(Measurement::kMaxFrames)) {
                        LUMINUMBRA_CORE_ERROR("Traversal exhausted its 18000-frame measurement "
                                              "ring before completion");
                        exit_code = 1;
                    }
                }

            } else if (wait_for_uploads(capture_upload_wait,
                                        "benchmark_capture",
                                        g_app.capture.render_benchmark_path,
                                        &capture_upload_budget)) {
                runtime_state_recorder.capture("render_benchmark_complete",
                                               &jobSystem,
                                               gameSession.get(),
                                               &renderPipeline,
                                               renderPipeline.far_world_render_frame(),
                                               last_readiness_report);
                const double n = static_cast<double>(std::max(1, rb_count));
                const double np = static_cast<double>(std::max(1, rb_nv_count));
                const double gpu_sum = rb_total / n;
                const double wall = rb_wall / n;
                const double cpu = rb_cpu / n;
                nlohmann::json j;
                j["schema"] = "luminumbra.render_benchmark.v2";
                j["gl_renderer"] = gl_renderer.report();
                if (!terrain_coverage_dir.empty()) {
                    j["terrain_coverage"] = {
                        {"capture_directory", terrain_coverage_dir},
                        {"capture_complete", terrain_coverage_capture_ok},
                        {"performance_qualification", "diagnostic_instrumentation_enabled"},
                        {"frame_observations", std::move(terrain_coverage_frames)}};
                    terrain_coverage_frames = nlohmann::json::array();
                }
                j["frames"] = rb_count;
                const auto& preparation = g_app.benchmark.drawPreparation;
                j["draw_preparation"] = {{"snapshots_reused", preparation.snapshots_reused},
                                         {"snapshots_rebuilt", preparation.snapshots_rebuilt},
                                         {"water_lists_reused", preparation.water_lists_reused},
                                         {"water_lists_rebuilt", preparation.water_lists_rebuilt},
                                         {"water_scans_skipped", preparation.water_scans_skipped}};
                j["warmup_frames"] = g_app.capture.render_benchmark_warmup;
                j["upload_settling_frames"] = {{"warmup", upload_warmup_wait_frames},
                                               {"capture", upload_capture_wait_frames}};
                j["width"] = renderPipeline.screen_width();
                j["height"] = renderPipeline.screen_height();
                j["render_scale"] = renderPipeline.render_scale();
                j["internal_width"] = renderPipeline.internal_width();
                j["internal_height"] = renderPipeline.internal_height();
                j["pose"] = g_app.capture.fixed_cam ? "fixed_camera" : "forest_dense";
                // Read the linked programs only while emitting the artifact, outside the
                // measured interval. This is report-time shader state, not proof that every
                // program drew; absent programs and inactive uniforms remain explicit.
                j["render_uniforms"]["observation"] = "report_time_shader_state";
                j["render_uniforms"]["matrix_layout"] = "column_major";
                renderPipeline.enumerate_shaders(
                    [&](const char* name, Luminumbra::Rendering::Shader* shader) {
                        const bool geometry = std::strcmp(name, "geometry") == 0 ||
                                              std::strcmp(name, "instanced_static_mesh") == 0;
                        const bool lighting = std::strcmp(name, "lighting") == 0;
                        if (!geometry && !lighting)
                            return;
                        auto& entry = j["render_uniforms"][name];
                        entry["available"] = shader && shader->IsValid();
                        if (!shader || !shader->IsValid())
                            return;
                        const auto read_uniform = [&](const char* uniform, std::size_t count) {
                            std::vector<float> value(count);
                            if (Rhi::inspect_constant(shader->handle(), uniform, value))
                                entry[uniform] = std::move(value);
                            else
                                entry[uniform] = nullptr;
                        };
                        if (geometry) {
                            read_uniform("view", 16);
                            read_uniform("projection", 16);
                        } else {
                            read_uniform("u_viewPos", 3);
                            read_uniform("u_inverseView", 16);
                            read_uniform("u_sun.direction", 3);
                        }
                    });
                j["capture_context"]["time_of_day_at_report"] = renderPipeline.get_time_of_day();
                j["capture_context"]["world_id"] =
                    gameSession ? nlohmann::json(gameSession->GetMetadata().worldId)
                                : nlohmann::json(nullptr);
                if (g_rb_has_streaming_position) {
                    j["capture_context"]["last_world_streaming_position"] = {
                        g_rb_last_streaming_position.x,
                        g_rb_last_streaming_position.y,
                        g_rb_last_streaming_position.z};
                } else {
                    j["capture_context"]["last_world_streaming_position"] = nullptr;
                }
                j["capture_context"]["controller_present"] = g_localPlayer != nullptr;
                if (g_localPlayer) {
                    const auto position = g_localPlayer->Host().GetPosition();
                    j["capture_context"]["controller_position"] = {
                        position.x, position.y, position.z};
                }
                const auto resources = renderPipeline.get_runtime_render_stats();
                j["resources"] = {
                    {"estimated_vram_bytes", resources.estimated_vram_bytes},
                    {"static_model_texture_bytes", resources.static_model_texture_bytes},
                    {"tree_impostor_texture_bytes", resources.tree_impostor_texture_bytes}};
                const auto& uploads = renderPipeline.get_last_mesh_upload_stats();
                j["streaming"]["terrain_uploads_pending"] = uploads.terrain_uploads_deferred;
                j["streaming"]["water_uploads_pending"] = uploads.water_uploads_deferred;
                j["streaming"]["render_uploads_settled"] = renderPipeline.render_uploads_settled();
                const auto upload_observation = [](const auto& work, const auto& limits) {
                    return nlohmann::json{{"attempts", work.attempts},
                                          {"adopted", work.adopted},
                                          {"bytes", work.bytes},
                                          {"byte_overshoot", work.byte_overshoot},
                                          {"elapsed_ms", work.elapsed_ms},
                                          {"overshoot_ms", work.overshoot_ms},
                                          {"byte_limit", limits.bytes},
                                          {"count_limit", limits.count},
                                          {"progress_floor", limits.progress},
                                          {"time_limit_ms", limits.milliseconds}};
                };
                j["streaming"]["terrain_upload_budget"] = upload_observation(
                    uploads.terrain_budget, Luminumbra::Rendering::kTerrainUploadLimits);
                j["streaming"]["water_upload_budget"] = upload_observation(
                    uploads.water_budget, Luminumbra::Rendering::kWaterUploadLimits);
                if (g_camera && gameSession && gameSession->GetWorldSystem()) {
                    const auto* world = gameSession->GetWorldSystem();
                    const auto coords = world->world_to_chunk_coords(g_camera->Position);
                    const auto chunk = world->find_streamed_chunk(coords);
                    j["camera"] = {
                        {"position",
                         {g_camera->Position.x, g_camera->Position.y, g_camera->Position.z}},
                        {"chunk", {coords.x, coords.y, coords.z}},
                        {"density", world->get_density_at(g_camera->Position)},
                        {"underwater", world->IsUnderwater(g_camera->Position)}};
                    j["camera_chunk"] = {{"resident", chunk != nullptr},
                                         {"sdf_samples", chunk ? chunk->sdf_data.size() : 0},
                                         {"mesh_indices", chunk ? chunk->mesh_indices.size() : 0},
                                         {"lod", chunk ? chunk->current_lod.load() : -1}};
                    const auto& streaming = world->get_last_streaming_budget_stats();
                    j["streaming"].update({{"generation_pending", streaming.deferred_generation},
                                           {"meshing_pending", streaming.deferred_meshing},
                                           {"terrain_visible_chunks", s.terrain_visible_chunks}});
                    j["streaming"]["terrain_draws"] = s.terrain_draws;
                    j["camera"]["yaw"] = g_camera->Yaw;
                    j["camera"]["pitch"] = g_camera->Pitch;
                    j["camera"]["fov"] = g_camera->Zoom;
                    int resident = 0, meshed = 0;
                    for (int dz = -2; dz <= 2; ++dz) {
                        for (int dy = -2; dy <= 2; ++dy) {
                            for (int dx = -2; dx <= 2; ++dx) {
                                const auto neighbour = world->find_streamed_chunk(
                                    coords + Luminumbra::IVec3(dx, dy, dz));
                                resident += neighbour != nullptr;
                                meshed += neighbour && !neighbour->mesh_indices.empty();
                            }
                        }
                    }
                    j["camera_neighbourhood"] = {{"resident", resident}, {"meshed", meshed}};
                    // Bounded readback only when emitting the requested benchmark artifact.
                    // These samples distinguish missing geometry from a later shading defect.
                    const Rhi::Extent extent{renderPipeline.internal_width(),
                                             renderPipeline.internal_height()};
                    auto probes = nlohmann::json::array();
                    for (unsigned py = 1; py <= 3; ++py) {
                        for (unsigned px = 1; px <= 3; ++px) {
                            const auto probe = Rhi::read_gbuffer_probe(renderPipeline.gbuffer(),
                                                                       extent,
                                                                       extent.width * px / 4,
                                                                       extent.height * py / 4);
                            if (!probe) {
                                probes.push_back(nullptr);
                                continue;
                            }
                            const auto uv = std::array{static_cast<float>(px) / 4.0f,
                                                       static_cast<float>(py) / 4.0f};
                            probes.push_back({{"uv", uv},
                                              {"depth", probe->depth},
                                              {"view_position", probe->position},
                                              {"material", std::lround(probe->normal[3] * 255.0f)},
                                              {"albedo", probe->albedo}});
                        }
                    }
                    j["gbuffer_probes"] = std::move(probes);
                }
                j["cloud_quality"] = renderPipeline.get_cloud_quality();
                j["ssao_quality"] = renderPipeline.get_ssao_quality();
                j["gpu_timers_supported"] = s.gpu_timers_supported;
                j["nvml_supported"] = rb_nv_ever;
                j["nvml"] = {{"source", "NVML paired board power and graphics clock"},
                             {"adapter_correlation",
                              g_rb_nvml_ok ? "single_board_name_match" : "unavailable"},
                             {"availability", rb_nv_ever ? "available" : "unavailable"},
                             {"sample_count", rb_nv_count},
                             {"age_frames",
                              last_nvml_sample ? nlohmann::json(rb_count - 1 - *last_nvml_sample)
                                               : nlohmann::json(nullptr)}};
                // Per-pass GPU timer averages (kept for back-compat with the
                // RenderBudget per-pass budgets).
                j["avg_ms"] = {{"shadow", rb_shadow / n},
                               {"gbuffer", rb_gbuffer / n},
                               {"ssao", rb_ssao / n},
                               {"ssao_blur", rb_ssao_blur / n},
                               {"ssao_total", (rb_ssao + rb_ssao_blur) / n},
                               {"lighting", rb_lighting / n},
                               {"water", rb_water / n},
                               {"skybox", rb_skybox / n},
                               {"particle", rb_particle / n},
                               {"foliage", rb_foliage / n},
                               {"aerial", rb_aerial / n},
                               {"final_blit", rb_final / n},
                               {"total", gpu_sum}};
                for (std::size_t stage = 0; stage < gpu_stage_totals.size(); ++stage) {
                    j["avg_ms"][Measurement::kPassNames[Measurement::kLegacyPassCount + stage]] =
                        gpu_stage_totals[stage] / n;
                }
                // The honest frame attribution (the numbers that actually decide
                // whether we are CPU-bound or GPU-bound).
                j["avg"] = {{"cpu_submit_ms", cpu},
                            {"present_ms", rb_present / n},
                            {"frame_wall_ms", wall},
                            {"gpu_pass_sum_ms", gpu_sum},
                            {"gpu_power_w",
                             rb_nv_ever ? nlohmann::json(rb_power / np) : nlohmann::json(nullptr)},
                            {"gpu_clock_mhz",
                             rb_nv_ever ? nlohmann::json(rb_clock / np) : nlohmann::json(nullptr)},
                            // CPU submit broken down by phase (localizes the bound).
                            {"cpu_prepare_ms", rb_cpu_prep / n},
                            {"cpu_shadow_ms", rb_cpu_shadow / n},
                            {"cpu_gbuffer_ms", rb_cpu_gbuf / n},
                            {"cpu_static_prop_ms", rb_cpu_prop / n},
                            {"cpu_post_ms", rb_cpu_post / n},
                            {"sim_tick_ms", rb_sim / n},
                            {"streaming_ms", rb_stream / n},
                            {"foliage_rebuild_ms", rb_foliage_rebuild / n},
                            {"ui_render_ms", rb_ui / n},
                            {"render_frame_wall_ms", rb_render_call / n},
                            {"poll_ms", rb_poll / n},
                            {"scatter_build_ms", rb_scatter / n}};
                // Heuristic bound attribution for the log line: CPU-bound if the
                // CPU submit dominates the GPU pass-timer sum.
                if (!s.gpu_timers_supported || gpu_sum <= 0) {
                    for (auto& value : j["avg_ms"])
                        value = nullptr;
                    j["avg"]["gpu_pass_sum_ms"] = nullptr;
                } else {
                    for (std::size_t pass = 0; pass < missing_gpu_samples.size(); ++pass) {
                        if (!missing_gpu_samples[pass])
                            continue;
                        const std::string_view name = Measurement::kPassNames[pass];
                        j["avg_ms"][Measurement::kPassNames[pass]] = nullptr;
                        if (name == "ssao" || name == "ssao_blur")
                            j["avg_ms"]["ssao_total"] = nullptr;
                        j["avg_ms"]["total"] = nullptr;
                        j["avg"]["gpu_pass_sum_ms"] = nullptr;
                    }
                }
                Measurement::add_far_world_reporting(j, *measured_samples);
                auto binding_report = renderPipeline.far_ladder_binding_report();
                if (far_ladder_diagnostics && !binding_report.enabled) {
                    binding_report.error = "systems.json render.far_world_ladder.enabled is false.";
                }
                Measurement::add_far_ladder_binding(j, binding_report, far_ladder_diagnostics);
                Measurement::add_far_budget_reporting(
                    j, *budget_measurement, budget_storage_complete);
                if (const auto* world = gameSession->GetWorldSystem())
                    j["world_content_identity"] =
                        std::to_string(Luminumbra::World::ComputeTerrainParamsHash(
                            world->get_params(), world->get_seed()));
                if (benchmark_v3) {
                    benchmark_queries->drain();
                    j["schema"] = "luminumbra.render_benchmark.v3";
                    j["settings"]["effective_render"] = {
                        {"window_mode", WindowModeName(g_windowState.mode)},
                        {"window_visible",
                         !hidden_window && glfwGetWindowAttrib(window, GLFW_VISIBLE) == GLFW_TRUE}};
                    j["settings"]["graphics_preset"] =
                        luminumbra::core::GraphicsPresetName(resolved_graphics.base_preset);
                    j["settings"]["graphics_preset_status"] = "named";
                    j["settings"]["effective_render"]["graphics"] =
                        Measurement::graphics_configuration(graphics_state.Settings(),
                                                            resolved_graphics);
                    Measurement::add_distributions(j, *measured_samples);
                    for (std::size_t i = 0; i < traversal_resources.size(); ++i)
                        traversal_resources.at(i).publish(j.at("frame_samples").at(i));
                    j["adapter"] = {{"vendor", gl_renderer.vendor},
                                    {"renderer", gl_renderer.renderer},
                                    {"version", gl_renderer.version}};
                    j["profile"] = {{"name", perf_profile.empty() ? "legacy" : perf_profile},
                                    {"render_scale", renderPipeline.render_scale()},
                                    {"width", renderPipeline.screen_width()},
                                    {"height", renderPipeline.screen_height()}};
                    if (observed_wireframe)
                        active_overrides["runtime:wireframe"] = "true";
                    if (observed_debug_view)
                        active_overrides["runtime:debug_view"] =
                            std::to_string(*observed_debug_view);
                    if (observed_time_scale)
                        active_overrides["runtime:time_scale"] =
                            std::to_string(*observed_time_scale);
                    j["debug_overrides"] = {{"active", active_overrides},
                                            {"declared", declared_overrides}};
                    j["excluded_windows"] = nlohmann::json::array(
                        {{{"first_frame", 0},
                          {"last_frame", g_app.capture.render_benchmark_warmup - 1},
                          {"reason", "warmup"}},
                         {{"first_frame", g_app.capture.render_benchmark_warmup + rb_count},
                          {"last_frame", g_app.capture.render_benchmark_warmup + rb_count},
                          {"reason", "report and optional screenshot"}}});
                    j["workload"] = benchmark_world_identity;
                    j["workload"]["kind"] = traversal ? traversal->kind : "fixed_view";
                    j["workload"]["expected_frames"] = g_app.capture.render_benchmark_frames;
                    if (traversal) {
                        j["workload"]["script"] = traversal_text;
                        j["workload"]["script_path"] = traversal_path;
                        j["workload"]["duration_seconds"] = traversal->duration;
                        j["workload"]["tick_rate"] = traversal->tickRate;
                        j["workload"]["speed_mps"] = traversal->speed;
                        j["workload"]["expected_ticks"] = traversal->expectedTicks;
                        j["workload"]["actual_ticks"] = traversal_ticks;
                        j["workload"]["measured_duration_seconds"] = traversal_measured_duration;
                        j["workload"]["cold_cache"] = true;
                        auto& camera_samples = j["workload"]["camera_samples"] =
                            nlohmann::json::array();
                        for (std::size_t index = 0; index < traversal_camera_records.size();
                             ++index) {
                            const auto& record = traversal_camera_records.at(index);
                            camera_samples.push_back({{"tick", record.tick},
                                                      {"position", record.position},
                                                      {"yaw", record.yaw},
                                                      {"pitch", record.pitch}});
                        }
                    }
                }
                if (benchmark_v4) {
                    j["schema"] = "luminumbra.render_benchmark.v4";
                    try {
                        if (Luminumbra::Filesystem::capture_content_paths().refused())
                            throw std::runtime_error("content reference escapes inventoried trees");
                        if (capture_content() != benchmark_content)
                            throw std::runtime_error("workload content changed during capture");
                    } catch (const std::exception& error) {
                        LUMINUMBRA_CORE_ERROR("Benchmark content refused: {}", error.what());
                        exit_code = 2;
                        break;
                    }
                    j["settings"]["simulation_identity"] = gameSession->SystemConfigIdentity();
                    j["settings"]["content_files"] = benchmark_content;
                    const auto& region_config = gameSession->GetActiveRegionLedger().config();
#ifdef LUMINUMBRA_ENABLE_GNS
                    j["settings"]["gns_enabled"] = true;
#else
                    j["settings"]["gns_enabled"] = false;
#endif
                    j["settings"]["active_regions"] = {
                        {"enabled", gameSession->ActiveRegionsEnabled()},
                        {"work_limit", region_config.work_limit},
                        {"hold_ticks", region_config.hold_ticks},
                        {"reduced_shift", region_config.reduced_shift}};
                    auto workload_observations = nlohmann::json::array();
                    for (std::size_t index = 0; index < workload_frame_records.size(); ++index)
                        workload_observations.push_back(Measurement::workload_observation_json(
                            workload_frame_records.at(index), workload_transition_records));
                    const auto& last_observation = workload_observations.back();
                    j["settings"]["far_mode"] = {
                        {"requested", last_observation["far_requested"]},
                        {"effective", last_observation["far_effective"]},
                        {"refusal", last_observation["far_refusal"]},
                        {"cave_requested", last_observation["cave_requested"]},
                        {"cave_effective", last_observation["cave_effective"]}};
                    j["settings"]["effective_render"].update(
                        {{"render_scale", renderPipeline.render_scale()},
                         {"vsync", false},
                         {"taau", renderPipeline.taau_enabled()},
                         {"ssao_quality", renderPipeline.get_ssao_quality()},
                         {"cloud_quality", renderPipeline.get_cloud_quality()},
                         {"fov", g_camera->Zoom},
                         {"ui_scale", inputSettings.ui_scale},
                         {"volumetric_quality", renderPipeline.volumetric_quality()},
                         {"width", renderPipeline.screen_width()},
                         {"height", renderPipeline.screen_height()},
                         {"systems", Measurement::render_systems(g_systemConfig)}});
                    j["settings"]["render_overrides"] = active_overrides;
                    j["render_identity"] = Measurement::render_identity(j["settings"]);
                    const auto warm_stats = Measurement::summarize(workload_warmup_wall);
                    auto& warm = workload_windows["warmup"];
                    warm["frame_wall_samples_ms"] = workload_warmup_wall;
                    warm["distribution"] = {{"unit", "ms"},
                                            {"sample_count", workload_warmup_wall.size()},
                                            {"unavailable_count", 0}};
                    const std::array<const char*, 5> names = {"p50", "p95", "p99", "max", "mad"};
                    for (std::size_t index = 0; index < names.size(); ++index)
                        warm["distribution"][names[index]] = warm_stats[index];
                    workload_windows["measured"]["distribution"] =
                        j["distribution"]["frame_wall_ms"];
                    if (!resolve_workload_windows()) {
                        exit_code = 2;
                        break;
                    }
                    j["windows"] = workload_windows;
                    auto& actions = j["workload"]["actions"] = nlohmann::json::array();
                    for (std::size_t index = 0; index < workload_action_records.size(); ++index) {
                        const auto& record = workload_action_records.at(index);
                        actions.push_back({{"tick", record.tick},
                                           {"name", record.name},
                                           {"succeeded", record.succeeded},
                                           {"modified_chunks", record.modified_chunks}});
                    }
                    j["workload"]["observations"] = workload_observations;
                    if (traversal->commit_and_bake)
                        j["workload"]["checkpoint"] = workload_checkpoint;
                    auto& reload = j["workload"]["reload"] = nullptr;
                    if (const auto& result = reload_interval.result())
                        reload = {{"request_frame", result->request_frame},
                                  {"first_settled_frame", result->first_settled_frame},
                                  {"elapsed_ms", result->elapsed_ms},
                                  {"settling_passes", reload_settling_passes}};
                }
                const auto& passSum = j.at("avg").at("gpu_pass_sum_ms");
                j["bound"] = !passSum.is_number()                ? "unavailable"
                             : cpu > passSum.get<double>() * 1.1 ? "cpu"
                                                                 : "gpu_or_present";
                const auto metricText = [&](const char* key) {
                    const auto& metric = j.at("avg").at(key);
                    return metric.is_number() ? metric.dump() : std::string("unavailable");
                };
                std::error_code _rb_ec;
                const std::filesystem::path rb_path(g_app.capture.render_benchmark_path);
                if (!Measurement::write_render_benchmark(rb_path, j, benchmark_v3)) {
                    LUMINUMBRA_CORE_ERROR("Could not write complete render benchmark artifact {}",
                                          rb_path.string());
                    exit_code = 1;
                }
                LUMINUMBRA_CORE_INFO("Render benchmark: {} frames -> {} | wall {:.3f} ms ({:.0f} "
                                     "fps) | cpu_submit {:.3f} ms | "
                                     "present {:.3f} ms | gpu_pass_sum {} ms | power {} W "
                                     "| clock {} MHz | bound={}",
                                     rb_count,
                                     g_app.capture.render_benchmark_path,
                                     wall,
                                     wall > 0.0 ? 1000.0 / wall : 0.0,
                                     cpu,
                                     rb_present / n,
                                     metricText("gpu_pass_sum_ms"),
                                     metricText("gpu_power_w"),
                                     metricText("gpu_clock_mhz"),
                                     j["bound"].get<std::string>());
                LUMINUMBRA_CORE_INFO(
                    "  CPU submit breakdown: far_session {:.3f} | prepare {:.3f} | "
                    "shadow {:.3f} | gbuffer {:.3f} "
                    "(static_prop {:.3f}) | post {:.3f} ms",
                    j["avg"]["cpu_far_session_ms"].get<double>(),
                    rb_cpu_prep / n,
                    rb_cpu_shadow / n,
                    rb_cpu_gbuf / n,
                    rb_cpu_prop / n,
                    rb_cpu_post / n);
                {
                    // The phase clocks start after session preparation. Static
                    // props and far submission are already inside G-buffer.
                    const double _rcall = rb_render_call / n, _poll = rb_poll / n,
                                 _scatter = rb_scatter / n;
                    const double _known = _rcall + _poll + _scatter + rb_sim / n + rb_stream / n +
                                          rb_foliage_rebuild / n + rb_ui / n;
                    LUMINUMBRA_CORE_INFO(
                        "  NON-render frame CPU: sim {:.3f} | streaming {:.3f} | scatter_build "
                        "{:.3f} | "
                        "foliage_rebuild {:.3f} | ui_render {:.3f} | poll {:.3f} ms",
                        rb_sim / n,
                        rb_stream / n,
                        _scatter,
                        rb_foliage_rebuild / n,
                        rb_ui / n,
                        _poll);
                    LUMINUMBRA_CORE_INFO(
                        "  render_frame FULL wall {:.3f} ms | far session {:.3f} "
                        "(stream wait {:.3f}, pump {:.3f}) | prepare through post {:.3f} "
                        "(far submit {:.3f}) | outside render residual {:.3f} ms",
                        _rcall,
                        j["avg"]["cpu_far_session_ms"].get<double>(),
                        j["avg"]["cpu_far_wait_ms"].get<double>(),
                        j["avg"]["cpu_far_pump_ms"].get<double>(),
                        (rb_cpu_prep + rb_cpu_shadow + rb_cpu_gbuf + rb_cpu_post) / n,
                        j["avg"]["cpu_far_submit_ms"].get<double>(),
                        std::max(0.0, cpu - _known));
                }
                glfwSetWindowShouldClose(window, GLFW_TRUE);
                rb_count = g_app.capture.render_benchmark_frames + 1; // latch: stop re-dumping
            }
        }
    }
    // Shutdown diagnostics and the save path both need the session back.
    if (entry_preparation.busy()) {
        entry_save_allowed = false;
        entry_stop.request_stop();
        entry_preparation.finish();
    }
    if (g_app.capture.frame_scan_active && !frame_scan_complete && exit_code == 0)
        capture_failure(g_app.capture.frame_scan_path, "frame_capture_incomplete");
    if (g_app.capture.survey_active && !survey_complete && exit_code == 0)
        capture_failure(std::filesystem::path(g_app.capture.survey_dir) / "survey.json",
                        "survey_capture_incomplete");
    if (g_app.capture.scene_active && g_app.capture.render_benchmark_path.empty() &&
        !scene_capture_complete && exit_code == 0)
        capture_failure(g_app.capture.scene_shot.string() + ".json", "scene_capture_incomplete");
    if (g_app.capture.timelapse_frames > 0 &&
        g_app.capture.timelapse_captured < g_app.capture.timelapse_frames && exit_code == 0)
        capture_failure(g_app.capture.timelapse_dir / "timelapse.json",
                        "timelapse_capture_incomplete");
    if (g_app.hud.game->hearthCapture.enabled() && !g_app.hud.game->hearthCapture.placed() &&
        exit_code == 0)
        capture_failure(g_app.capture.timelapse_dir / "timelapse.json",
                        "timelapse_hearth_not_placed");
    if (menuPreviewState.capture_failed && exit_code == 0)
        exit_code = 1;
    // Completion record for validate-moving-hitch.ps1: slow_frames counts the
    // profile-fly lines above, so a parser can prove it saw the whole window.
    if (g_app.profileFly.initialized) {
        LUMINUMBRA_CORE_INFO("PROFILEFLY end frames={} slow_frames={} elapsed={:.3f} completed={}",
                             g_app.profileFly.frames,
                             g_app.profileFly.slow_frames,
                             g_app.profileFly.elapsed,
                             g_app.profileFly.completed ? 1 : 0);
        if (gameSession && gameSession->GetWorldSystem()) {
            const auto* world = gameSession->GetWorldSystem();
            const auto hills = g_app.profileFly.path.underground(
                [&](float x, float z) { return world->GetTerrainHeightAt(x, z); });
            LUMINUMBRA_CORE_INFO("PROFILEFLY ground samples={} underground_spans={}",
                                 g_app.profileFly.path.samples(),
                                 hills.size());
            for (const auto& hill : hills)
                LUMINUMBRA_CORE_INFO("PROFILEFLY underground from={:.2f} to={:.2f} deepest={:.2f}",
                                     hill.begin,
                                     hill.end,
                                     hill.deepest);
        } else {
            LUMINUMBRA_CORE_INFO("PROFILEFLY ground unknown");
        }
    }
    if (!frame_recorder.finish()) {
        LUMINUMBRA_CORE_ERROR("Frame attribution CSV finalization failed");
        if (exit_code == 0)
            exit_code = 1;
    }
    if (!renderPipeline.finish_gpu_pass_timing()) {
        LUMINUMBRA_CORE_ERROR("GPU pass timing CSV finalization failed");
        if (exit_code == 0)
            exit_code = 1;
    }
    // Flush a final queued edit and debounce before releasing the renderer/context.
    apply_pending_graphics();
    if (graphics_state.SavePending())
        save_graphics();
    std::vector<std::string> shutdown_milestones;
    const bool incremental_shutdown_record = scenario_config.hang_watchdog_seconds > 0;
    auto mark_shutdown = [&](const std::string& milestone) {
        shutdown_milestones.push_back(milestone);
        MainLoopHeartbeat().fetch_add(1, std::memory_order_relaxed);
        // With the hang watchdog armed, shutdown.json is rewritten after every stage
        // (complete=false) so a teardown hang localizes to the last stage reached; the
        // final write_shutdown marks it complete. Off by default: the record is then
        // written once at the end exactly as before.
        if (incremental_shutdown_record &&
            !runtime_state_recorder.write_shutdown_progress(shutdown_milestones)) {
            LUMINUMBRA_CORE_ERROR("Shutdown progress record after '{}' was not written completely",
                                  milestone);
            if (exit_code == 0)
                exit_code = 1;
        }
    };
    if (incremental_shutdown_record) {
        // Publish a fresh, empty, incomplete record before any teardown stage so a hang
        // in the first stage cannot leave a previous run's completed record in place.
        if (!runtime_state_recorder.write_shutdown_progress(shutdown_milestones)) {
            LUMINUMBRA_CORE_ERROR("Initial shutdown progress record was not written completely");
            if (exit_code == 0)
                exit_code = 1;
        }
    }

    auto trace_shutdown = [&](const std::string& milestone) {
        LUMINUMBRA_CORE_INFO("Shutdown stage: {}", milestone);
        mark_shutdown(milestone);
    };

    startup.stop_submissions();
    window_host.make_current();
    trace_shutdown("query_cleanup_started");
    foliage_windows.clear();
    if (benchmark_queries) {
        renderPipeline.set_benchmark_gpu_queries(nullptr);
        benchmark_queries->shutdown();
    }
    trace_shutdown("query_cleanup_finished");
    g_rb_nvml.shutdown(); //  release NVML if it was loaded

    // Scenario shutdown artifacts (the incomplete-timed-run failure path,
    // streaming telemetry, the recorder analyses) — every block in the hook
    // was already a no-op without an active scenario.
    if (scenario_runner) {
        scenario_runner->onShutdown();
    }

    // Entry preparation can still own the waterfall pass and world. Its drain
    // joins that worker before any renderer cleanup, including its own rollback.
    if (world_entry.active()) {
        world_entry.cancel();
        world_entry.advance(run_entry_stage, drain_entry);
    }

    trace_shutdown("world_readers_drain_started");
    // Same drain order as prepare_world_entry, with the far-LOD wait visible.
    entry_steps.reset();
    renderPipeline.prepare_world_swap();
    trace_shutdown("far_lod_drained");
    DrainBackgroundWorldScan(jobSystem);
    DrainWorldDressing(jobSystem, s_worldDressing, s_worldDressingHandle);
    world_scatter.reset();
    trace_shutdown("world_readers_drained");

    // The program is over, but the player keeps their place in somebody else's world. A world
    // that they host is saved here.
    if (together) {
        together->screen = Luminumbra::Client::VisitScreen::None;
        release_visited_world();
        together->Shutdown();
        together.reset();
    }

    // persist unsaved voxel edits on the world-exit/shutdown path,
    // before the streamed chunks are torn down. No-op when no world session
    // is active or when no chunk carries unsaved edits.
    // The main loop and its quit callback have returned; keep saving on this thread.
    trace_shutdown("world_save_started");
    if (entry_save_allowed)
        Luminumbra::Client::SaveSessionOnExit(
            gameSession.get(),
            session_persistence_allowed(),
            [&] {
                if (!g_app.menu.menu_backdrop_active && g_camera)
                    gameSession->SetSpawnPoint(g_localPlayer
                                                   ? g_localPlayer->Host().SavedSpawnAnchor()
                                                   : g_camera->Position);
            },
            [&] { mark_shutdown("world_state_saved"); });

    // Finished means the save stage returned; only world_state_saved reports success.
    trace_shutdown("world_save_finished");

    // Drain the  far-field heightfield build before the world is cleared —
    // its worker job reads the world by pointer (else a teardown-time use-after-free).
    renderPipeline.prepare_world_swap();
    if (auto* world_system = gameSession->GetWorldSystem()) {
        world_system->clear_world(gameSession->GetPhysicsSystem());
        mark_shutdown("world_cleared");
    }
    release_player_controller();
    mark_shutdown("player_controller_reset");
    g_camera.reset();
    mark_shutdown("camera_reset");
    startup.teardown_client(mark_shutdown, [&] {
        // the  background scan holds a raw world pointer — drain
        // it before the session (and its world) is destroyed.
        DrainBackgroundWorldScan(jobSystem);
        // the wildlife placement job likewise queries the world
        // through its callbacks — drain it too.
        DrainWorldDressing(jobSystem, s_worldDressing, s_worldDressingHandle);
        world_scatter.reset();
        scatter_content.reset();
        gameSession.reset();
        mark_shutdown("game_session_reset");
        jobSystem.shutdown();
        mark_shutdown("job_system_shutdown");
        const auto shutdown_job_stats = jobSystem.get_runtime_stats();
        if (!runtime_state_recorder.write_shutdown(shutdown_milestones, shutdown_job_stats)) {
            LUMINUMBRA_CORE_ERROR("Final shutdown record was not written completely; this run's "
                                  "shutdown is not recorded as complete");
            // Normal play writes under the runtime root, which a packaged install may keep
            // read-only, so the failure is only logged there. With the hang watchdog's
            // evidence record armed, a missing or truncated final record must not pass as a
            // clean shutdown: reuse the generic failure code when nothing worse is set.
            if (incremental_shutdown_record && exit_code == 0)
                exit_code = 1;
        }
        if (hang_watchdog) {
            CancelPendingHangReport();
            hang_watchdog->stop();
        }
    });
    if (benchmark_v4 && Luminumbra::Filesystem::capture_content_paths().refused())
        exit_code = 2;
    if (capture_verdict) {
        if (exit_code != 0 || (g_app.capture.survey_active && !survey_complete) ||
            (!g_app.capture.survey_active &&
             g_app.capture.timelapse_captured != g_app.capture.timelapse_frames)) {
            capture_verdict->mark_unmeasured("capture run incomplete");
        }
        const auto result = capture_verdict->evaluate();
        LUMINUMBRA_CORE_INFO("Capture verdict: {}", result.json);
        exit_code = result.exit_code();
        if (!Luminumbra::Rendering::CaptureVerdict::WriteJson(verdict_out, result.json)) {
            LUMINUMBRA_CORE_ERROR("Cannot write capture verdict to {}",
                                  Luminumbra::Filesystem::GenericUtf8PathString(verdict_out));
            exit_code = 2;
        }
    }
    // Completion marker for tools/perf/check_shader_cache_evidence.py. It follows the
    // teardown summary and is written only when the whole run succeeded.
    if (exit_code == 0)
        LUMINUMBRA_CORE_INFO("[shader-cache] run complete exit_code=0");
    return exit_code;
}
