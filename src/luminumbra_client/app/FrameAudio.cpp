#include "app/FrameAudio.h"
#include "app/WildlifeContacts.h"

#include "audio/AudioPropagationSystem.h"   // ComputeWaterfallRoar (static)
#include "audio/EnvironmentalAudioSystem.h" // day/night beds + biome/weather reverb
#include "audio/IAudioManager.h"
#include "audio/WorldSounds.h"
#include "core/Log.h"
#include "luminumbra_common/body/BodySoundEvents.h"
#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/ForagingComponents.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "player/BodySounds.h"
#include "rendering/Camera.h"
#include "rendering/Canopy.h"
#include "rendering/LiquidBody.h"
#include "rendering/RenderPipeline.h"
#include "rendering/WeatherRenderBridge.h"
#include "rendering/passes/FoliagePass.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

namespace Luminumbra::Client::App {

namespace {

// 3D listener follow + environmental-audio feed (verbatim region 1).
void UpdateListenerEnvironment(GameState currentState,
                               float deltaTime,
                               Luminumbra::Client::IAudioManager* audioManager,
                               Luminumbra::Client::EnvironmentalAudioSystem* envAudio,
                               Luminumbra::Rendering::Camera* camera,
                               Luminumbra::world::GameSession* gameSession,
                               Luminumbra::Rendering::RenderPipeline& renderPipeline) {
    // 3D audio LISTENER follows the player so footsteps / ambient bed / creature sounds
    // spatialize correctly (without this the listener sits at the origin and positional audio
    // is near-silent).
    if (currentState == GameState::IN_GAME && audioManager && camera) {
        audioManager->SetListenerTransform(camera->Position, camera->Front, camera->Up);
        // point the audio-occlusion raycaster at the LIVE physics world so
        // geometry between a sound and the listener muffles it (real raycasts, not the
        // distance-only fallback). Re-set each frame -> correct across world (re)load/unload;
        // nullptr when there is no physics -> occlusion falls back to distance-only.
        auto* physics = gameSession ? gameSession->GetPhysicsSystem() : nullptr;
        if (auto* mam = dynamic_cast<Luminumbra::Client::MiniaudioManager*>(audioManager)) {
            mam->SetPhysicsSystem(physics);
            mam->SetAcousticWorld(
                gameSession ? gameSession->WatchWorldSystem()
                            : std::weak_ptr<const Luminumbra::Systems::SHIELD_WorldSystem>{});
        }
        // feed the sun elevation (sin; the sun vector points AWAY from
        // the sun — same convention as the dawn/dusk cues below) + tick the
        // day/night bed crossfade (internally throttled to 10 Hz) and the
        // amortised acoustic environment estimator.
        if (envAudio) {
            envAudio->SetPhysicsSystem(physics);
            envAudio->SetSunElevation(-renderPipeline.sun_direction().y);
            envAudio->Update(camera->Position, static_cast<float>(deltaTime));
        }
    } else if (audioManager) {
        // Outside IN_GAME nothing rebinds the physics world, and GameSession may destroy it
        // (load/reset). Never leave the cluster holding a dangling PhysicsSystem*.
        audioManager->DetachPhysicsSystem();
        if (envAudio) {
            envAudio->SetPhysicsSystem(nullptr);
            if (envAudio->CurrentAtmosphere().applied) {
                envAudio->ResetAtmosphere();
            }
        }
    }
}

// One request to the sound engine. False when it has no sound for it.
bool Send(FrameAudioState& audio, IAudioManager& manager, const Audio::WorldSound& sound) {
    return Audio::SendWorldSound(
        manager.Sounds(), manager.PhysicalMaterials(), sound, audio.world.gaps);
}

struct SurfaceStep {
    const char* event; // In the older sound bank; null when it has none.
    glm::vec3 contact;
    std::string_view material;
    bool wet;
    float depth_m; // Of the water over the surface.
    bool buried;   // Well below the terrain surface, so out of the rain.
};

// Deeper water than this is splashed through instead of stepped on.
constexpr float kPawDepthM = 0.1f;

// The footstep of the ground below `at`.
SurfaceStep StepOn(const Luminumbra::Systems::SHIELD_WorldSystem& world, const glm::vec3& at) {
    const float height = world.GetTerrainHeightAt(at.x, at.z);
    const auto support = world.SurfaceVertexMaterial(at.x, at.z, height);
    // Shallow films wet the support even inside the camera's surface margin.
    const auto live = world.ResidentWaterAt(at.x, at.z);
    const float bed = live ? static_cast<float>(live->bed_mm) / 1000.0f : height;
    const glm::vec3 contact(at.x, bed, at.z);
    // Feet may rest a little under the coarse bed. Well below it is a cave.
    const bool buried = at.y < bed - 1.0f;
    const bool wet = !buried && (live ? live->wet() : world.IsUnderwater(contact));
    const float level =
        live ? static_cast<float>(live->level_mm) / 1000.0f : world.WaterLevelAt(at.x, at.z);
    return {FrameAudioState::FootstepEvent(support, wet),
            contact,
            Audio::GroundMaterialId(support),
            wet,
            wet ? std::max(0.0f, level - bed) : 0.0f,
            buried};
}

// Rain wets open ground. `openness` is how much sky the place sees.
Audio::GroundSurface
GroundOf(const SurfaceStep& step, const Audio::WeatherHeard& weather, float openness) {
    const float rain = weather.snow || step.buried ? 0.0f : weather.precipitation * openness;
    return {step.material, step.wet ? 1.0f : rain};
}

glm::vec3 Metres(const std::array<std::int64_t, 3>& mm) {
    return {static_cast<float>(static_cast<double>(mm[0]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[1]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[2]) / 1000.0)};
}

// The local body's sounds. The body controller decides when a foot or the whole body
// strikes the ground and when an action starts; this only names the surface under it.
// Live play only, never in scenario captures.
void UpdatePlayerFootsteps(ClientAppContext& app,
                           FrameAudioState& audio,
                           GameState currentState,
                           Luminumbra::Client::IAudioManager* audioManager,
                           Luminumbra::world::GameSession* gameSession,
                           const ScenarioHarness::RuntimeScenarioConfig& scenario_config,
                           const BodySoundUpdate& player,
                           const luminumbra::body::BodyState* body,
                           float openness) {
    if (currentState != GameState::IN_GAME || !audioManager || app.hud.paused ||
        scenario_config.active() || !gameSession || !gameSession->GetWorldSystem())
        return;
    for (const auto& event : player.play) {
        const glm::vec3 fp = Metres(event.position_mm);
        const auto step = StepOn(*gameSession->GetWorldSystem(), fp);
        const auto ground = GroundOf(step, audio.world.weather, openness);
        const auto requests = Audio::BodyEventSounds(event, ground, fp);
        // The first request of a strike is the contact itself, on ground or in water.
        bool heard = false;
        for (std::size_t i = 0; i < requests.size(); ++i)
            heard = (Send(audio, *audioManager, requests[i]) && i == 0) || heard;
        if (!StrikesSurface(event))
            continue;
        if (!heard && step.event)
            audioManager->PlayOneShot(step.event, fp);
        audio.traversalCue = .35f;
    }
    if (body) {
        const glm::vec3 at = Metres(body->position_mm);
        const auto step = StepOn(*gameSession->GetWorldSystem(), at);
        const auto ground = GroundOf(step, audio.world.weather, openness);
        for (const auto& sound : audio.world.motion.Frame(*body, ground, at))
            Send(audio, *audioManager, sound);
    }
}

// Read one local sample for the beds and the fallback thunder timer. An invalidated
// listener gets a fresh sample even between the regular environment ticks.
float UpdateListenerWeather(EnvironmentalAudioSystem& environment,
                            const Systems::SHIELD_WorldSystem* world,
                            const Systems::WeatherSystem* weather,
                            const glm::vec3& listener,
                            bool poll,
                            bool has_physics,
                            Audio::WeatherHeard& heard) {
    if (!weather)
        heard = {};
    if (!weather && environment.CurrentAtmosphere().applied)
        environment.ResetAtmosphere();
    if (!poll && (!weather || environment.CurrentAtmosphere().applied))
        return 0.f;
    if (world) {
        const auto& base = world->BiomeReverbAt(listener.x, listener.z);
        if (base.override_estimate) {
            environment.SetBiomeReverbOverride(Luminumbra::Client::Audio::AcousticReverbOverride{
                .label = base.preset,
                .wet = base.wet,
                .dry = base.dry,
                .decay = base.decay,
            });
        } else {
            environment.SetBiomeReverbOverride(std::nullopt);
        }
        if (!has_physics)
            environment.ApplyBiomeReverb(base.preset, base.wet, base.dry, base.decay);
    }
    if (!weather)
        return 0.f;
    const auto biome =
        world ? world->BiomeAtmosphereAt(listener.x, listener.z) : World::BiomeAtmosphere{};
    const auto local = Rendering::WeatherBridge::LocalSample(weather->SampleAt(listener), biome);
    heard = {.wind_mps = {local.wind.x, local.wind.y},
             .precipitation = local.precip_intensity,
             .snow = local.category == Systems::WeatherCategory::Snow};
    environment.UpdateAtmosphere(
        {local.wind.x, 0.f, local.wind.y}, local.precip_intensity, local.storm_intensity);
    return local.precip_intensity;
}

// Objects near the listener that can burn, in their state of this frame.
std::vector<Audio::FireSource> FiresNear(const entt::registry& registry,
                                         const glm::vec3& listener) {
    using namespace Luminumbra::Components;
    // Embers fade over their last ten seconds.
    constexpr float kFadingEmberTicks = 300.0f;
    std::vector<Audio::FireSource> fires;
    const auto view = registry.view<const CombustibleComponent, const TransformComponent>();
    for (const auto entity : view) {
        const auto& at = view.get<const TransformComponent>(entity).position;
        if (glm::distance(at, listener) > Audio::FireSounds::kRangeM)
            continue;
        const auto& fuel = view.get<const CombustibleComponent>(entity);
        const auto* prop = registry.try_get<const PropCombustionComponent>(entity);
        Audio::FirePhase phase = Audio::FirePhase::Unburnt;
        if (fuel.state() == BurnState::Burning)
            phase = Audio::FirePhase::Burning;
        else if (fuel.state() == BurnState::Burnt)
            phase = Audio::FirePhase::Burnt;
        fires.push_back({.key = static_cast<std::uint64_t>(entt::to_integral(entity)) + 1,
                         .position = at,
                         .phase = phase,
                         .fuel = fuel.fuel(),
                         .moisture = fuel.moisture(),
                         .embers = prop ? std::min(1.0f,
                                                   static_cast<float>(prop->ember_ticks_remaining) /
                                                       kFadingEmberTicks)
                                        : 0.0f});
    }
    return fires;
}

// Living-world ambience: rain/stream/waterfall/wind beds, creature
// calls/sleep/feeding/colony/locomotion, and the dawn/dusk cues.
void UpdateLivingWorldAudio(ClientAppContext& app,
                            FrameAudioState& audio,
                            GameState currentState,
                            float deltaTime,
                            Luminumbra::Client::IAudioManager* audioManager,
                            Luminumbra::Client::EnvironmentalAudioSystem* envAudio,
                            Luminumbra::Rendering::Camera* camera,
                            luminumbra::core::SystemConfig& systemConfig,
                            Luminumbra::world::GameSession* gameSession,
                            Luminumbra::Rendering::RenderPipeline& renderPipeline,
                            const ScenarioHarness::RuntimeScenarioConfig& scenario_config) {
    if (currentState == GameState::IN_GAME && audioManager && camera && !app.hud.paused &&
        gameSession) {
        const glm::vec3 pc = camera->Position;
        const auto* world = gameSession->GetWorldSystem();
        const auto* rain = gameSession->GetWeatherSystem();
        // Scripted weather drives the same loops. Keep incidental cues live-play only.
        const bool scripted = scenario_config.active();
        if (scripted)
            audio.envTimer += deltaTime;
        else
            audio.AdvanceTimers(deltaTime);
        const bool poll = audio.envTimer >= 0.5f;
        const auto* sounds = audioManager->Sounds();
        const bool engineWind = Audio::HasEvents(sounds, {"wind_open", "wind_sheltered"});
        envAudio->SetEngineWeather(engineWind,
                                   Audio::HasEvents(sounds, {"rain_open", "rain_sheltered"}));
        const float precip = UpdateListenerWeather(*envAudio,
                                                   world,
                                                   rain,
                                                   pc,
                                                   poll,
                                                   gameSession->GetPhysicsSystem() != nullptr,
                                                   audio.world.weather);
        const float openness = envAudio->CurrentAcousticEstimate().openness;
        for (const auto& sound : Audio::SurroundingSounds(
                 {.position = pc,
                  .openness = openness,
                  .underwater = world && world->IsUnderwater(Vec3(pc.x, pc.y, pc.z))},
                 audio.world.weather,
                 audio.world.tree,
                 audio.world.shore))
            Send(audio, *audioManager, sound);
        if (scripted) {
            if (poll)
                audio.envTimer = 0.f;
            return;
        }
        const float rainOnFire =
            audio.world.weather.snow ? 0.0f : audio.world.weather.precipitation * openness;
        for (const auto& sound :
             audio.world.fire.Frame(FiresNear(gameSession->GetRegistry(), pc), pc, rainOnFire))
            Send(audio, *audioManager, sound);
        audio.hum.update(
            *audioManager, renderPipeline.prepared_landmarks(), audio.traversalCue > 0);
        audio.traversalCue = std::max(0.f, audio.traversalCue - deltaTime);
        if (world) {
            envAudio->UpdateSoundscape(audio.soundscape, *world, pc, deltaTime);
            const auto& table = world->biome_table();
            if (table.has_environment()) {
                const auto blend = world->BiomeBlendAt(pc.x, pc.z);
                auto mix = table.ambient_mix(blend);
                if (engineWind)
                    mix.erase("ambient_wind");
                audio.UpdateBiomeBeds(*audioManager, pc, mix);
            }
        }
        // The nearest live baked sheet drives the roar, using the last
        // prepared frame's water/support factors without another survey.
        {
            auto& roarOn = audio.waterfallRoarOn;
            auto& roarPosition = audio.waterfallRoarPosition;
            const auto source = renderPipeline.waterfall_roar_source(pc);
            const auto* best = source.site;
            if (best != nullptr) {
                const auto roar = Luminumbra::Client::AudioPropagationSystem::ComputeWaterfallRoar(
                    best->crest, best->drop_height, pc);
                if (roar.audible) {
                    if (!roarOn || roarPosition != best->crest) {
                        if (roarOn) {
                            audioManager->StopAmbientLoop("waterfall_roar");
                        }
                        audioManager->PlayAmbientLoop("waterfall_roar", best->crest, 400.0f);
                        roarOn = true;
                        roarPosition = best->crest;
                    }
                    audioManager->SetAmbientVolume("waterfall_roar", source.gain(roar.volume));
                } else if (roarOn) {
                    audioManager->StopAmbientLoop("waterfall_roar");
                    roarOn = false;
                }
            } else if (roarOn) {
                audioManager->StopAmbientLoop("waterfall_roar");
                roarOn = false;
            }
        }
        if (audio.envTimer >= 0.5f) {
            audio.envTimer = 0.0f;
            const auto* foliage = renderPipeline.foliage();
            const auto rustle =
                foliage ? foliage->rustle_source() : Rendering::FoliagePass::RustleSource{};
            const float wetness =
                rain && rustle.sound ? rain->PrecipitationAt(Luminumbra::Vec3(
                                           rustle.position.x, rustle.position.y, rustle.position.z))
                                     : 0.0f;
            audio.UpdateRustle(*audioManager, rustle.sound, rustle.site, rustle.position, wetness);
            const auto tree = renderPipeline.canopy_source(pc);
            const float treeWetness =
                rain && tree.sound ? rain->PrecipitationAt(tree.position) : 0.f;
            audio.world.tree.reset();
            if (tree.sound)
                audio.world.tree = {.position = tree.position, .precipitation = treeWetness};
            audio.UpdateCanopy(*audioManager,
                               Audio::HasEvents(sounds, {"leaves_wind"}) ? nullptr : tree.sound,
                               tree.site,
                               tree.level,
                               tree.position,
                               treeWetness);
            if (rain) {
                // Live strikes are dispatched when the flash is presented. Keep the periodic
                // ambience fallback for worlds without the live weather bridge.
                if (!systemConfig.enabled(luminumbra::core::SysKey::RenderLiveWeather)) {
                    if (precip > 0.40f && !Audio::HasEvents(sounds, {"thunder_near"})) {
                        audio.thunderTimer += 0.5f; // this branch runs once per 0.5 s tick above
                        if (audio.thunderTimer >= 22.0f) {
                            audio.thunderTimer = 0.0f;
                            audioManager->PlayOneShot2D("thunder",
                                                        Luminumbra::Client::BusId::Events);
                        }
                    } else {
                        audio.thunderTimer = 0.0f;
                    }
                }
            }
            // Follow the closest shoreline of the current wet volume.
            if (auto* ws2 = gameSession->GetWorldSystem()) {
                auto bank = Rendering::Liquid::Listen(*ws2, pc, audio.streamTile);
                audio.world.shore = bank;
                if (Audio::HasEvents(sounds, {"shore_water"}))
                    bank.reset();
                if (bank.has_value()) {
                    if (!audio.waterOn || glm::distance(audio.streamPosition, *bank) > 8.f) {
                        audioManager->PlayAmbientLoop("ambient_stream", *bank, 28.f);
                        audio.streamPosition = *bank;
                        audio.waterOn = true;
                    }
                } else if (audio.waterOn) {
                    audioManager->StopAmbientLoop("ambient_stream");
                    audio.waterOn = false;
                }
            }
        }
        // Occasional call from the nearest LIVE creature (<50 m) so the world has voices.
        if (audio.callTimer >= 11.0f) {
            audio.callTimer = 0.0f;
            const auto& reg = gameSession->GetRegistry();
            auto cview = reg.view<const Luminumbra::Components::CreatureComponent,
                                  const Luminumbra::Components::TransformComponent>();
            entt::entity best = entt::null;
            float bestD = 50.0f * 50.0f;
            glm::vec3 bestPos(0.0f);
            std::uint16_t bestSpecies = 0;
            for (auto e : cview) {
                const auto& cc = cview.get<const Luminumbra::Components::CreatureComponent>(e);
                if (cc.eaten)
                    continue;
                const auto& tf = cview.get<const Luminumbra::Components::TransformComponent>(e);
                const float dx = tf.position.x - pc.x, dz = tf.position.z - pc.z;
                const float d2 = dx * dx + dz * dz;
                if (d2 < bestD) {
                    bestD = d2;
                    best = e;
                    bestSpecies = cc.species_id;
                    bestPos = glm::vec3(tf.position.x, tf.position.y, tf.position.z);
                }
            }
            if (best != entt::null) {
                // Per-species voice: map the species id -> "creature_<id>_call". Every species
                // has a call event in the bank; an unspecified/legacy id falls back to
                // grovestrider.
                std::string ev = "creature_grovestrider_call";
                for (const auto& sp : app.hud.creatureSpecies.all()) {
                    if (sp.species_id() == bestSpecies) {
                        ev = "creature_" + sp.id + "_call";
                        break;
                    }
                }
                audioManager->PlayOneShot(ev, bestPos);
            } else {
                audio.callTimer = 8.0f; // nobody near -> check again soon
            }
        }
        // a soft sleeping breath from the nearest SLEEPING creature (<18 m) every
        // ~6 s, so a creature bedded down for the night reads as alive, not frozen. last_action
        // == Sleep (CreatureAction::Sleep = 5). Render-only; one breath at a time stays subtle.
        if (audio.sleepTimer >= 6.0f) {
            audio.sleepTimer = 0.0f;
            const auto& reg = gameSession->GetRegistry();
            auto sview = reg.view<const Luminumbra::Components::CreatureComponent,
                                  const Luminumbra::Components::TransformComponent>();
            entt::entity best = entt::null;
            float bestD = 18.0f * 18.0f;
            glm::vec3 bestPos(0.0f);
            for (auto e : sview) {
                const auto& cc = sview.get<const Luminumbra::Components::CreatureComponent>(e);
                if (cc.eaten || cc.last_action != 5 /* CreatureAction::Sleep */)
                    continue;
                const auto& tf = sview.get<const Luminumbra::Components::TransformComponent>(e);
                const float dx = tf.position.x - pc.x, dz = tf.position.z - pc.z;
                const float d2 = dx * dx + dz * dz;
                if (d2 < bestD) {
                    bestD = d2;
                    best = e;
                    bestPos = glm::vec3(tf.position.x, tf.position.y, tf.position.z);
                }
            }
            if (best != entt::null)
                audioManager->PlayOneShot("creature_sleep", bestPos);
            else
                audio.sleepTimer = 4.0f; // none asleep nearby -> re-check sooner
        }
        // per-action audio: the nearest GRAZING creature (<20 m) emits a
        // soft feed/chew every ~5 s (a drink/sip instead if it is feeding right at the water's
        // edge). last_action == Graze (CreatureAction::Graze = 1). Render-only.
        if (audio.feedTimer >= 5.0f) {
            audio.feedTimer = 0.0f;
            const auto& reg = gameSession->GetRegistry();
            auto* ws3 = gameSession->GetWorldSystem();
            auto gview = reg.view<const Luminumbra::Components::CreatureComponent,
                                  const Luminumbra::Components::TransformComponent>();
            entt::entity best = entt::null;
            float bestD = 20.0f * 20.0f;
            glm::vec3 bestPos(0.0f);
            for (auto e : gview) {
                const auto& cc = gview.get<const Luminumbra::Components::CreatureComponent>(e);
                if (cc.eaten || cc.last_action != 1 /* CreatureAction::Graze */)
                    continue;
                const auto& tf = gview.get<const Luminumbra::Components::TransformComponent>(e);
                const float dx = tf.position.x - pc.x, dz = tf.position.z - pc.z;
                const float d2 = dx * dx + dz * dz;
                if (d2 < bestD) {
                    bestD = d2;
                    best = e;
                    bestPos = glm::vec3(tf.position.x, tf.position.y, tf.position.z);
                }
            }
            if (best != entt::null) {
                // Drinking proxy: if the grazer is at the water's edge, it sips instead of
                // chews.
                const bool atWater =
                    ws3 && ws3->WaterLevelAt(bestPos.x, bestPos.z) >
                               ws3->GetTerrainHeightAt(bestPos.x, bestPos.z) + 0.2f;
                audioManager->PlayOneShot(atWater ? "creature_drink" : "creature_feed", bestPos);
            } else {
                audio.feedTimer = 3.0f; // nobody grazing nearby -> re-check sooner
            }
        }
        // colony bed: a faint chitter from the nearest forager NEST (<25 m)
        // every ~5 s, so an active ant colony reads as alive. Keyed on the colony's shared home
        // cell (every ForagerComponent carries it). Render-only.
        if (audio.colonyTimer >= 5.0f) {
            audio.colonyTimer = 0.0f;
            const auto& reg = gameSession->GetRegistry();
            auto* ws4 = gameSession->GetWorldSystem();
            auto nview = reg.view<const Luminumbra::Components::ForagerComponent>();
            bool haveNest = false;
            glm::vec3 nestPos(0.0f);
            float bestD = 25.0f * 25.0f;
            for (auto e : nview) {
                const auto& fg = nview.get<const Luminumbra::Components::ForagerComponent>(e);
                const float wx = gameSession->ScentCellToWorldX(fg.home_x);
                const float wz = gameSession->ScentCellToWorldZ(fg.home_z);
                const float dx = wx - pc.x, dz = wz - pc.z;
                const float d2 = dx * dx + dz * dz;
                if (d2 < bestD) {
                    bestD = d2;
                    haveNest = true;
                    const float wy = (ws4 ? ws4->GetTerrainHeightAt(wx, wz) : 0.0f) + 0.3f;
                    nestPos = glm::vec3(wx, wy, wz);
                }
            }
            if (haveNest)
                audioManager->PlayOneShot("creature_colony", nestPos);
            else
                audio.colonyTimer = 3.0f;
        }
        // Animals step when a drawn foot lands in the walk clip. Those without feet in their
        // model stay silent. Fliers (corvid/heron/finch/moth) have no contacts: their
        // wingbeats follow the distance they travel. Render-only.
        {
            static const std::unordered_set<std::uint16_t> fliers{
                Luminumbra::Components::CreatureSpeciesId16("ashen_corvid"),
                Luminumbra::Components::CreatureSpeciesId16("dusk_heron"),
                Luminumbra::Components::CreatureSpeciesId16("glimmer_finch"),
                Luminumbra::Components::CreatureSpeciesId16("lumen_moth")};
            auto& dressing = app.worldDressing;
            dressing.wildlifeFootfalls =
                HeardFootfalls(std::exchange(dressing.wildlifeContacts, {}),
                               pc,
                               [](const glm::vec3&) { return std::string(kSurfaceSound); });
            for (const auto& footfall : dressing.wildlifeFootfalls) {
                Audio::WorldSound sound;
                std::string recorded = footfall.event;
                if (footfall.event == kSurfaceSound) {
                    if (!world)
                        continue;
                    const auto step = StepOn(*world, footfall.position + glm::vec3(0.f, .5f, 0.f));
                    sound = Audio::AnimalStep(GroundOf(step, audio.world.weather, openness),
                                              step.depth_m > kPawDepthM,
                                              footfall.position);
                    recorded = step.event ? step.event : "";
                } else {
                    sound.event = footfall.event;
                    sound.state.position = footfall.position;
                }
                if (!Send(audio, *audioManager, sound) && !recorded.empty())
                    audioManager->PlayOneShot(recorded, footfall.position);
            }
            audio.BeginCreatureFrame();
            const auto& reg = gameSession->GetRegistry();
            auto fview = reg.view<const Luminumbra::Components::CreatureComponent,
                                  const Luminumbra::Components::TransformComponent>();
            for (auto e : fview) {
                const auto& cc = fview.get<const Luminumbra::Components::CreatureComponent>(e);
                if (cc.eaten || !fliers.contains(cc.species_id))
                    continue;
                const auto& tf = fview.get<const Luminumbra::Components::TransformComponent>(e);
                const float dx = tf.position.x - pc.x, dz = tf.position.z - pc.z;
                if (dx * dx + dz * dz > 35.0f * 35.0f)
                    continue; // only the audible ones
                constexpr float kStride = 3.0f;
                const glm::vec2 cur(tf.position.x, tf.position.z);
                const auto key = static_cast<std::uint32_t>(entt::to_integral(e));
                if (audio.CreatureFootfall(key, cur, kStride)) {
                    audioManager->PlayOneShot(
                        "creature_wingbeat",
                        glm::vec3(tf.position.x, tf.position.y, tf.position.z));
                }
            }
        }
        // Day/night: a soft cue as the sun crosses the horizon — brightening at dawn, settling
        // at dusk. Sun elevation = -sun_direction.y (the vector points away from the sun).
        // The state only flips once clearly past the horizon, so it fires once per transition.
        {
            const float elev = -renderPipeline.sun_direction().y;
            const int up = elev > 0.0f ? 1 : 0;
            if (audio.sunUp == -1) {
                audio.sunUp = up;
            } else if (up != audio.sunUp) {
                if (up == 1 && elev > 0.03f) {
                    audioManager->PlayOneShot2D("time_dawn", Luminumbra::Client::BusId::Events);
                    audioManager->PlayMusic("music_exploration");
                    audio.sunUp = 1;
                } else if (up == 0 && elev < -0.03f) {
                    audioManager->PlayOneShot2D("time_dusk", Luminumbra::Client::BusId::Events);
                    audioManager->PlayMusic("music_dusk");
                    audio.sunUp = 0;
                }
            }
        }
    }
}

} // namespace

void UpdateFrameAudio(ClientAppContext& app,
                      FrameAudioState& audio,
                      GameState currentState,
                      float deltaTime,
                      Luminumbra::Client::IAudioManager* audioManager,
                      Luminumbra::Client::EnvironmentalAudioSystem* envAudio,
                      Luminumbra::Rendering::Camera* camera,
                      luminumbra::core::SystemConfig& systemConfig,
                      Luminumbra::world::GameSession* gameSession,
                      Luminumbra::Rendering::RenderPipeline& renderPipeline,
                      const ScenarioHarness::RuntimeScenarioConfig& scenario_config,
                      const BodySoundUpdate& player,
                      const luminumbra::body::BodyState* body) {
    UpdateListenerEnvironment(
        currentState, deltaTime, audioManager, envAudio, camera, gameSession, renderPipeline);
    // Drain even when muted. Re-enabling playback must not replay a stale hit.
    audio.props.Flush(currentState == GameState::IN_GAME && !app.hud.paused &&
                              scenario_config.audio_playback_enabled()
                          ? audioManager
                          : nullptr);
    // Even while paused: a sound the server took back must not carry on.
    if (auto* sounds = audioManager ? audioManager->Sounds() : nullptr) {
        for (const auto& id : player.fade)
            Audio::RejectBodyEvent(*sounds, id);
    }
    UpdatePlayerFootsteps(app,
                          audio,
                          currentState,
                          audioManager,
                          gameSession,
                          scenario_config,
                          player,
                          body,
                          envAudio ? envAudio->CurrentAcousticEstimate().openness : 1.0f);
    UpdateLivingWorldAudio(app,
                           audio,
                           currentState,
                           deltaTime,
                           audioManager,
                           envAudio,
                           camera,
                           systemConfig,
                           gameSession,
                           renderPipeline,
                           scenario_config);
    for (const auto& gap : audio.world.gaps.TakeNew())
        LUMINUMBRA_CORE_WARN("Sound left out: {}", gap);
}

} // namespace Luminumbra::Client::App
