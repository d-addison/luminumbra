#include "app/FrameAudio.h"
#include "app/WildlifeContacts.h"

#include "app/HudGameState.h"
#include "audio/AudioPropagationSystem.h"   // ComputeWaterfallRoar (static)
#include "audio/EnvironmentalAudioSystem.h" // day/night beds + biome/weather reverb
#include "audio/IAudioManager.h"
#include "audio/WorldSounds.h"
#include "core/Log.h"
#include "game/AntColony.h"
#include "luminumbra_common/body/BodySoundEvents.h"
#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/ForagingComponents.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/GameSession.h"
#include "player/BodySounds.h"
#include "rendering/Camera.h"
#include "rendering/Canopy.h"
#include "rendering/LiquidBody.h"
#include "rendering/RenderPipeline.h"
#include "rendering/TimeOfDayModel.h"
#include "rendering/WeatherRenderBridge.h"
#include "rendering/passes/FoliagePass.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <span>
#include <string>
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
    bool structure = false;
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

SurfaceStep OnFloor(SurfaceStep step, const WorldKits& kits, const glm::vec3& point) {
    if (const auto* floor = Audio::StructureAt(kits.Surfaces(), point, true)) {
        if (step.wet) {
            step.depth_m = std::max(0.0f, step.contact.y + step.depth_m - floor->high.y);
            step.wet = step.depth_m > 0.0f;
        }
        step.material = floor->material;
        step.structure = true;
        step.event = nullptr;
    }
    return step;
}

// Rain wets open ground. `openness` is how much sky the place sees.
Audio::GroundSurface
GroundOf(const SurfaceStep& step, const Audio::WeatherHeard& weather, float openness) {
    const float rain = weather.snow || step.buried ? 0.0f : weather.precipitation * openness;
    return {step.material, step.wet ? 1.0f : rain, step.structure};
}

glm::vec3 Metres(const std::array<std::int64_t, 3>& mm) {
    return {static_cast<float>(static_cast<double>(mm[0]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[1]) / 1000.0),
            static_cast<float>(static_cast<double>(mm[2]) / 1000.0)};
}

// A host can supply aggregate loads. Otherwise read the actual hand and pack at
// the contact, without changing resources or predicting the next inventory update.
float CarriedKg(const world::GameSession& session, const luminumbra::body::BodyKey& key) {
    luminumbra::body::BodyLoad load;
    for (const auto& body : session.BodyParticipants())
        if (body.key == key) {
            load = body.load;
            break;
        }
    float grams = static_cast<float>(load.gear_g) + static_cast<float>(load.inventory_g) +
                  static_cast<float>(load.supported_g);
    if (const auto* items = session.Items()) {
        if (!load.supported_g)
            if (const auto* held = session.HeldItemOf(key))
                if (const auto* item = items->FindByType(held->type))
                    grams += static_cast<float>(item->mass_g);
        if (!load.inventory_g && session.Packs()) {
            for (const auto& pack : session.Packs()->All()) {
                if (pack.body != key.id)
                    continue;
                for (const auto& stack : pack.store.slots)
                    if (const auto* item = items->FindByContainerId(stack.item_id))
                        grams += static_cast<float>(item->mass_g) * static_cast<float>(stack.count);
            }
        }
    }
    return grams / 1000.0f;
}

// The sounds of one or more bodies. The body controller decides when a foot or the whole
// body strikes the ground and when an action starts; this only names the surface under it.
// True when something struck a surface.
bool PlayBodies(FrameAudioState& audio,
                IAudioManager& audioManager,
                const Luminumbra::Systems::SHIELD_WorldSystem& world,
                const WorldKits& kits,
                const world::GameSession& session,
                const std::vector<luminumbra::body::BodySoundEvent>& events,
                std::span<const luminumbra::body::BodyState> present,
                float openness) {
    bool struck = false;
    for (const auto& event : events) {
        const glm::vec3 fp = Metres(event.position_mm);
        const auto step = OnFloor(StepOn(world, fp), kits, fp);
        const auto ground = GroundOf(step, audio.world.weather, openness);
        const float kg = StrikesSurface(event) ? CarriedKg(session, event.id.key) : 0.0f;
        const auto requests = Audio::BodyEventSounds(event, ground, fp, kg);
        // The first request of a strike is the contact itself, on ground or in water.
        bool heard = false;
        for (std::size_t i = 0; i < requests.size(); ++i)
            heard = (Send(audio, audioManager, requests[i]) && i == 0) || heard;
        if (!StrikesSurface(event))
            continue;
        if (ground.structure && !requests.empty() &&
            requests.front().contact == Audio::SurfaceContact::Footstep)
            Send(audio, audioManager, Audio::StructureSounds::Load(requests.front()));
        if (!heard && step.event)
            audioManager.PlayOneShot(step.event, fp);
        struck = true;
    }
    for (const auto& body : present) {
        const glm::vec3 at = Metres(body.position_mm);
        const auto ground = ContactGround(world, kits, at, audio.world.weather, openness);
        for (const auto& sound : audio.world.motion.Frame(body, ground, at))
            Send(audio, audioManager, sound);
    }
    return struck;
}

// The local body and those of other players. Live play only, never in scenario captures.
void UpdatePlayerFootsteps(ClientAppContext& app,
                           FrameAudioState& audio,
                           GameState currentState,
                           float deltaTime,
                           Luminumbra::Client::IAudioManager* audioManager,
                           const Luminumbra::Rendering::Camera* camera,
                           Luminumbra::world::GameSession* gameSession,
                           const ScenarioHarness::RuntimeScenarioConfig& scenario_config,
                           const BodySoundUpdate& player,
                           const luminumbra::body::BodyState* body,
                           float openness) {
    const auto arrived = std::exchange(audio.remoteBodies, {});
    if (currentState != GameState::IN_GAME || !audioManager || app.hud.paused ||
        scenario_config.active() || !gameSession || !gameSession->GetWorldSystem())
        return;
    const auto& world = *gameSession->GetWorldSystem();
    if (PlayBodies(audio,
                   *audioManager,
                   world,
                   app.kits,
                   *gameSession,
                   player.play,
                   body ? std::span(body, 1) : std::span<const luminumbra::body::BodyState>{},
                   openness))
        audio.traversalCue = .35f;
    if (camera) {
        const auto others = audio.remote.Observe(arrived, camera->Position, deltaTime);
        if (auto* sounds = audioManager->Sounds())
            for (const auto& id : others.events.fade)
                Audio::RejectBodyEvent(*sounds, id);
        PlayBodies(audio,
                   *audioManager,
                   world,
                   app.kits,
                   *gameSession,
                   others.events.play,
                   others.present,
                   openness);
    }
}

// Read one local sample for the beds. An invalidated
// listener gets a fresh sample even between the regular environment ticks.
void UpdateListenerWeather(EnvironmentalAudioSystem& environment,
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
        return;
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
        return;
    const auto biome =
        world ? world->BiomeAtmosphereAt(listener.x, listener.z) : World::BiomeAtmosphere{};
    const auto local = Rendering::WeatherBridge::LocalSample(weather->SampleAt(listener), biome);
    heard = {.wind_mps = {local.wind.x, local.wind.y},
             .precipitation = local.precip_intensity,
             .snow = local.category == Systems::WeatherCategory::Snow,
             .storm = local.storm_intensity};
    environment.UpdateAtmosphere(
        {local.wind.x, 0.f, local.wind.y}, local.precip_intensity, local.storm_intensity);
}

// The listener is in a cave when this far below the ground's surface.
constexpr float kCaveDepthM = 2.0f;

// Birds, insects, frogs and dripping rock around the listener.
void SendWildSounds(FrameAudioState& audio,
                    IAudioManager& manager,
                    Audio::WildPlace place,
                    float dt) {
    if (audio.world.tree)
        place.tree = audio.world.tree->position;
    place.shore = audio.world.shore;
    for (const auto& sound : Audio::WildlifeSounds(place))
        Send(audio, manager, sound);
    for (const auto& sound : audio.drips.Frame(place, dt))
        Send(audio, manager, sound);
}

// Objects near the listener that can burn, in their state of this frame.
// `fires` holds those other systems reported.
std::vector<Audio::FireSource> FiresNear(const entt::registry& registry,
                                         const glm::vec3& listener,
                                         std::vector<Audio::FireSource> fires) {
    using namespace Luminumbra::Components;
    // Embers fade over their last ten seconds.
    constexpr float kFadingEmberTicks = 300.0f;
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
                                        : 0.0f,
                         .heat = prop ? static_cast<float>(prop->heat_milli) / 1000.0f : 0.0f});
    }
    return fires;
}

// The forager nests near the listener and the food brought to each so far.
std::vector<Audio::NestHeard> NestsNear(world::GameSession& session,
                                        const entt::registry& registry,
                                        const AntGround& ground,
                                        const glm::vec3& listener) {
    std::map<std::pair<std::int32_t, std::int32_t>, Audio::NestHeard> nests;
    const auto view = registry.view<const Components::ForagerComponent>();
    for (const auto entity : view) {
        const auto& forager = view.get<const Components::ForagerComponent>(entity);
        const auto home = ground.World(forager.home_x, forager.home_z);
        const float x = home.x;
        const float z = home.y;
        if (glm::distance(glm::vec2(x, z), glm::vec2(listener.x, listener.z)) >
            Audio::ColonySounds::kRangeM)
            continue;
        auto& nest = nests[{forager.home_x, forager.home_z}];
        if (nest.foragers == 0) {
            const auto* world = session.GetWorldSystem();
            nest.key =
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(forager.home_x)) << 32) |
                static_cast<std::uint32_t>(forager.home_z);
            nest.position = {x, (world ? world->GetTerrainHeightAt(x, z) : 0.0f) + 0.3f, z};
        }
        ++nest.foragers;
        nest.deliveries += forager.deliveries;
    }
    std::vector<Audio::NestHeard> out;
    for (const auto& [cell, nest] : nests)
        out.push_back(nest);
    return out;
}

// Living-world ambience: rain/stream/waterfall/wind beds, animals and nests, and the
// dawn/dusk cues.
void UpdateLivingWorldAudio(ClientAppContext& app,
                            FrameAudioState& audio,
                            GameState currentState,
                            float deltaTime,
                            Luminumbra::Client::IAudioManager* audioManager,
                            Luminumbra::Client::EnvironmentalAudioSystem* envAudio,
                            Luminumbra::Rendering::Camera* camera,
                            Luminumbra::world::GameSession* gameSession,
                            const entt::registry* scene,
                            Luminumbra::Rendering::RenderPipeline& renderPipeline,
                            const ScenarioHarness::RuntimeScenarioConfig& scenario_config) {
    auto reportedFires = std::exchange(audio.world.fires, {});
    Audio::AnimalSoundFrame voices(
        audio.world.animals, audio.soundscape.silenced, currentState == GameState::IN_GAME);
    if (currentState == GameState::IN_GAME && audioManager && camera && !app.hud.paused &&
        gameSession && scene) {
        const glm::vec3 pc = camera->Position;
        const auto* world = gameSession->GetWorldSystem();
        const auto* rain = gameSession->GetWeatherSystem();
        // Scripted weather drives the same loops. Keep incidental cues live-play only.
        const bool scripted = scenario_config.active();
        audio.envTimer += deltaTime;
        const bool poll = audio.envTimer >= 0.5f;
        const auto* sounds = audioManager->Sounds();
        const bool engineWind = Audio::HasEvents(sounds, {"wind_open"});
        envAudio->SetEngineWeather(engineWind, Audio::HasEvents(sounds, {"rain_open"}));
        UpdateListenerWeather(*envAudio,
                              world,
                              rain,
                              pc,
                              poll,
                              gameSession->GetPhysicsSystem() != nullptr,
                              audio.world.weather);
        const auto& surroundings = envAudio->CurrentAcousticEstimate();
        const float openness = surroundings.openness;
        const bool underwater = world && world->IsUnderwater(Vec3(pc.x, pc.y, pc.z));
        const auto place = audio.world.shelter.Follow({.position = pc,
                                                       .openness = openness,
                                                       .underwater = underwater,
                                                       .opening = surroundings.open_direction},
                                                      deltaTime);
        for (const auto& sound : Audio::SurroundingSounds(
                 place, audio.world.weather, audio.world.tree, audio.world.shore))
            Send(audio, *audioManager, sound);
        SendWildSounds(
            audio,
            *audioManager,
            {.listener = pc,
             .openness = place.openness,
             .underwater = underwater,
             .underground = world && pc.y + kCaveDepthM < world->GetTerrainHeightAt(pc.x, pc.z),
             .sun_height = -renderPipeline.sun_direction().y,
             .weather = audio.world.weather,
             .season = Rendering::ComputeSeason(gameSession->GetWorldClock()).wave,
             .danger = audio.world.danger},
            deltaTime);
        if (scripted) {
            if (poll)
                audio.envTimer = 0.f;
            return;
        }
        for (const auto& sound : audio.world.structures.Wind(app.kits.Surfaces(),
                                                             pc,
                                                             audio.world.weather,
                                                             gameSession->GetSimulationTickCount()))
            Send(audio, *audioManager, sound);
        auto fires = FiresNear(gameSession->GetRegistry(), pc, std::move(reportedFires));
        // Only the fires that make a sound this frame need weather, each as sheltered at the
        // fire itself: the nearest that burn, and any whose one-shot (catch, douse, collapse)
        // sounds now, however far down the order it is. Fires whose reporter already measured
        // it keep that. The shelter is measured with world rays at most a few times a frame,
        // each fire about once a second.
        audio.world.fireShelter.BeginFrame(deltaTime);
        if (rain) {
            const auto* physics = gameSession->GetPhysicsSystem();
            auto sounding = Audio::FireSounds::Nearest(fires, pc);
            for (const auto index : audio.world.fire.Changing(fires, pc))
                if (std::ranges::find(sounding, index) == sounding.end())
                    sounding.push_back(index);
            for (const auto index : sounding) {
                auto& fire = fires[index];
                if (fire.weathered)
                    continue;
                const auto local = rain->SampleAt(fire.position);
                fire.wind_mps = glm::length(local.wind);
                if (local.category == Systems::WeatherCategory::Snow)
                    continue;
                const float shelter =
                    physics ? audio.world.fireShelter.At(
                                  fire.key,
                                  openness,
                                  [&] {
                                      return static_cast<float>(physics->sky_open_milli(
                                                 fire.position + glm::vec3(0.0f, 0.5f, 0.0f))) /
                                             1000.0f;
                                  })
                            : openness;
                fire.moisture = std::max(fire.moisture, local.precip_intensity * shelter);
            }
        }
        for (const auto& sound : audio.world.fire.Frame(fires, pc, 0.0f, deltaTime))
            Send(audio, *audioManager, sound);
        audio.hum.update(
            *audioManager, renderPipeline.prepared_landmarks(), audio.traversalCue > 0);
        audio.traversalCue = std::max(0.f, audio.traversalCue - deltaTime);
        auto heard =
            AnimalsHeard(*scene, app.hud.game->creatureSpecies, app.worldDressing.wildlife, pc);
        if (sounds)
            Audio::UseKnownVoices(&sounds->Library(), heard);
        const auto animals = voices.Update(heard, pc, deltaTime, [&] {
            if (world) {
                audio.soundscape.activity =
                    audio.world.danger ? 0.0f
                                       : std::clamp(1.0f - audio.world.weather.storm, 0.0f, 1.0f);
                envAudio->UpdateSoundscape(audio.soundscape, *world, pc, deltaTime);
            }
        });
        if (world) {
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
        // Animals step when a drawn foot lands in the walk clip. Those without feet to
        // follow step by speed and size, so each animal has one source of steps.
        {
            auto& dressing = app.worldDressing;
            dressing.wildlifeFootfalls =
                HeardFootfalls(std::exchange(dressing.wildlifeContacts, {}),
                               pc,
                               [](const glm::vec3&) { return std::string(kSurfaceSound); });
            // The next frame's incidental calls yield to nearby pursuit or flight.
            audio.world.danger = std::ranges::any_of(heard, [&](const auto& animal) {
                return (animal.doing == Audio::AnimalDoing::Hunting ||
                        animal.doing == Audio::AnimalDoing::Fleeing) &&
                       glm::distance(animal.position, pc) <= Audio::AnimalSounds::kStepRangeM;
            });
            for (const auto& at : animals.steps)
                dressing.wildlifeFootfalls.push_back({std::string(kSurfaceSound), at});
            for (const auto& footfall : dressing.wildlifeFootfalls) {
                Audio::WorldSound sound;
                std::string recorded = footfall.event;
                if (footfall.event == kSurfaceSound) {
                    if (!world)
                        continue;
                    const auto step =
                        OnFloor(StepOn(*world, footfall.position + glm::vec3(0.f, .5f, 0.f)),
                                app.kits,
                                footfall.position);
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
            const auto play = [&](const Audio::WorldSound& sound) {
                if (!Send(audio, *audioManager, sound))
                    audioManager->PlayOneShot(sound.event, sound.state.position);
            };
            for (const auto& sound : animals.sounds)
                play(sound);
            const auto& visited = app.hud.game->visitedAnts;
            const auto nests =
                visited.settled()
                    ? NestsNear(*gameSession, visited.registry(), visited.ground(), pc)
                    : NestsNear(*gameSession,
                                gameSession->GetRegistry(),
                                Luminumbra::Client::AntGroundOf(*gameSession),
                                pc);
            for (const auto& sound : audio.world.colonies.Frame(nests, deltaTime))
                play(sound);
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

Audio::GroundSurface ContactGround(const Systems::SHIELD_WorldSystem& world,
                                   const WorldKits& kits,
                                   const glm::vec3& point,
                                   const Audio::WeatherHeard& weather,
                                   float openness) {
    return GroundOf(OnFloor(StepOn(world, point), kits, point), weather, openness);
}

void UpdateFrameAudio(ClientAppContext& app,
                      FrameAudioState& audio,
                      GameState currentState,
                      float deltaTime,
                      Luminumbra::Client::IAudioManager* audioManager,
                      Luminumbra::Client::EnvironmentalAudioSystem* envAudio,
                      Luminumbra::Rendering::Camera* camera,
                      luminumbra::core::SystemConfig&,
                      Luminumbra::world::GameSession* gameSession,
                      const entt::registry* scene,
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
    const auto handed = std::exchange(audio.world.handed, {});
    if (audioManager && currentState == GameState::IN_GAME && !app.hud.paused &&
        scenario_config.audio_playback_enabled()) {
        for (const auto& sound : handed)
            Send(audio, *audioManager, sound);
    }
    // Even while paused: a sound the server took back must not carry on.
    if (auto* sounds = audioManager ? audioManager->Sounds() : nullptr) {
        for (const auto& id : player.fade)
            Audio::RejectBodyEvent(*sounds, id);
    }
    UpdatePlayerFootsteps(app,
                          audio,
                          currentState,
                          deltaTime,
                          audioManager,
                          camera,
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
                           gameSession,
                           scene,
                           renderPipeline,
                           scenario_config);
    for (const auto& gap : audio.world.gaps.TakeNew())
        LUMINUMBRA_CORE_WARN("Sound left out: {}", gap);
}

} // namespace Luminumbra::Client::App
