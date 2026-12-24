#include "EnvironmentalAudioSystem.h"
#include "EnvironmentalAudioModel.h"
#include "core/Log.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/Ecotope.h"
#include "luminumbra_common/world/WorldgenFileReader.h"
#include <algorithm>
#include <stdexcept>

namespace Luminumbra::Client {
namespace {
AudioModel::BiomeReverbParams WeatherReverb(float wet, float dry, float decay, float shift) {
    return {std::clamp(wet + shift * kAtmosphereReverbWetBoost, 0.0f, 1.0f),
            std::clamp(dry - shift * kAtmosphereReverbWetBoost, 0.0f, 1.0f),
            std::max(0.0f, decay + shift * kAtmosphereReverbDecayBoost)};
}
} // namespace

EnvironmentalAudioSystem::EnvironmentalAudioSystem(MiniaudioManager* audioManager)
    : m_audioManager(audioManager) {
    // Initialize material-to-footstep sound mapping
    m_materialFootstepMap["grass"] = "footstep_grass";
    m_materialFootstepMap["stone"] = "footstep_stone";
    m_materialFootstepMap["dirt"] = "footstep_grass"; // Use grass sounds for dirt
    m_materialFootstepMap["sand"] = "footstep_sand";
    m_materialFootstepMap["metal"] = "footstep_metal";
    m_materialFootstepMap["wood"] = "footstep_wood";
    m_materialFootstepMap["water"] = "footstep_water_splash";

    LUMINUMBRA_CORE_INFO("Environmental Audio System Initialized");
}

EnvironmentalAudioSystem::~EnvironmentalAudioSystem() {
    ResetAtmosphere();
    // Clean up ambient zones
    for (auto& [id, zone] : m_ambientZones) {
        if (zone->isActive && m_audioManager) {
            m_audioManager->StopAmbientLoop(zone->soundEvent);
        }
    }
    // stop the day/night beds this system owns.
    if (m_audioManager) {
        if (m_dayNight.day_bed_started)
            m_audioManager->StopAmbientLoop(m_dayBedEvent);
        if (m_dayNight.night_bed_started)
            m_audioManager->StopAmbientLoop(m_nightBedEvent);
    }
}

void EnvironmentalAudioSystem::Update(const glm::vec3& listenerPosition, float deltaTime) {
    // Match the render camera jump threshold. Invalidate before this frame samples
    // the destination so it need not wait for the next half-second weather poll.
    constexpr float jumpDistance = 16.f;
    if (m_hasListener && glm::distance(listenerPosition, m_lastListener) >= jumpDistance)
        ResetAtmosphere();
    m_lastListener = listenerPosition;
    m_hasListener = true;
    if (m_atmosphere.applied && m_audioManager &&
        m_playbackRevision != m_audioManager->PlaybackRevision())
        ApplyAtmosphere();
    if (m_physicsSystem != nullptr) {
        UpdateAcousticEnvironment(listenerPosition, deltaTime);
    }

    m_updateTimer += deltaTime;

    if (m_updateTimer >= UPDATE_INTERVAL) {
        UpdateAmbientZones(listenerPosition);
        UpdateDayNightBeds(listenerPosition, m_updateTimer); //
        m_updateTimer = 0.0f;
    }
}

void EnvironmentalAudioSystem::SetEnvironment(AudioEnvironmentType type,
                                              const glm::vec3& position) {
    if (type == m_currentEnvironmentType)
        return;

    m_currentEnvironmentType = type;
    AudioEnvironment environment = CreateEnvironmentProfile(type);

    m_audioManager->SetEnvironment(environment);

    // Start appropriate ambient sounds based on environment
    switch (type) {
        case AudioEnvironmentType::Cave:
            RegisterAmbientZone("cave_main", position, 50.0f, "cave_ambience");
            break;
        case AudioEnvironmentType::Forest:
            RegisterAmbientZone("forest_main", position, 80.0f, "forest_ambience");
            break;
        case AudioEnvironmentType::Water:
            RegisterAmbientZone("water_main", position, 30.0f, "water_flow");
            break;
        default:
            break;
    }

    LUMINUMBRA_CORE_INFO("Environment changed to: {}", static_cast<int>(type));
}

void EnvironmentalAudioSystem::UpdateWeatherConditions(float windStrength,
                                                       const glm::vec3& windDirection,
                                                       bool isRaining) {
    const glm::vec3 horizontal(windDirection.x, 0.f, windDirection.z);
    const auto direction =
        glm::length(horizontal) > 1e-4f ? glm::normalize(horizontal) : m_weatherState.windDirection;
    UpdateAtmosphere(direction * (AudioModel::Clamp01(windStrength) * kAtmosphereWindRefSpeed),
                     isRaining ? 1.f : 0.f,
                     0.f);
}

void EnvironmentalAudioSystem::RegisterAmbientZone(const std::string& zoneId,
                                                   const glm::vec3& center,
                                                   float radius,
                                                   const AudioEventID& ambientSound) {
    auto zone = std::make_unique<AmbientZone>();
    zone->id = zoneId;
    zone->center = center;
    zone->radius = radius;
    zone->soundEvent = ambientSound;
    zone->fadeDistance = radius * 0.2f; // 20% of radius for fade

    m_ambientZones[zoneId] = std::move(zone);

    LUMINUMBRA_CORE_INFO(
        "Registered ambient zone: {} at ({}, {}, {})", zoneId, center.x, center.y, center.z);
}

void EnvironmentalAudioSystem::UnregisterAmbientZone(const std::string& zoneId) {
    auto it = m_ambientZones.find(zoneId);
    if (it != m_ambientZones.end()) {
        if (it->second->isActive) {
            m_audioManager->StopAmbientLoop(it->second->soundEvent);
        }
        m_ambientZones.erase(it);
        LUMINUMBRA_CORE_INFO("Unregistered ambient zone: {}", zoneId);
    }
}

void EnvironmentalAudioSystem::PlayFootstepSound(const glm::vec3& position,
                                                 const std::string& materialType) {
    auto it = m_materialFootstepMap.find(materialType);
    if (it != m_materialFootstepMap.end()) {
        m_audioManager->PlayOneShot(it->second, position);
    } else {
        // Default to grass footsteps
        m_audioManager->PlayOneShot("footstep_grass", position);
    }
}

void EnvironmentalAudioSystem::SetTimeOfDay(float timeNormalized) {
    m_weatherState.timeOfDay = std::clamp(timeNormalized, 0.0f, 1.0f);
}

void EnvironmentalAudioSystem::SetSeasonalEffects(float seasonFactor) {
    m_weatherState.seasonalFactor = std::clamp(seasonFactor, 0.0f, 1.0f);
}

void EnvironmentalAudioSystem::ApplyBiomeReverb(const std::string& preset,
                                                float wet,
                                                float dry,
                                                float decay) {
    // Idempotent: skip when the active profile already matches (avoids churning
    // the audio backend every Update tick while the listener stays in a biome).
    if (!m_useAcousticReverb && m_biomeReverb.applied && m_biomeReverb.preset == preset &&
        m_biomeReverb.wet == wet && m_biomeReverb.dry == dry && m_biomeReverb.decay == decay) {
        return;
    }
    m_biomeReverb.applied = true;
    m_biomeReverb.preset = preset;
    m_biomeReverb.wet = wet;
    m_biomeReverb.dry = dry;
    m_biomeReverb.decay = decay;
    ++m_biomeReverb.apply_count;
    m_useAcousticReverb = false;
    PublishReverb();
    LUMINUMBRA_CORE_INFO(
        "Biome reverb applied: preset={} wet={} dry={} decay={}", preset, wet, dry, decay);
}

void EnvironmentalAudioSystem::ApplyBiomeReverbFromSize(const std::string& preset, float size01) {
    // canonical monotone size->reverb curve (see EnvironmentalAudioModel.h).
    const AudioModel::BiomeReverbParams p = AudioModel::BiomeReverbFromSize(size01);
    ApplyBiomeReverb(preset, p.wet, p.dry, p.decay);
}

AtmosphereAudioState EnvironmentalAudioSystem::ComputeAtmosphere(const glm::vec3& wind,
                                                                 float precipIntensity,
                                                                 float stormIntensity,
                                                                 float biomeWet,
                                                                 float biomeDry,
                                                                 float biomeDecay) {
    //  (AU1) PINNED model (the deterministic runtime contract ). Pure function of the
    // replicated weather sample -> two ambience layers + a weather reverb shift.
    AtmosphereAudioState state;
    state.applied = true;

    const float windSpeed = glm::length(glm::vec3(wind.x, 0.0f, wind.z));
    const float windSpeed01 = std::clamp(windSpeed / kAtmosphereWindRefSpeed, 0.0f, 1.0f);
    const float precip01 = std::clamp(precipIntensity, 0.0f, 1.0f);
    const float storm01 = std::clamp(stormIntensity, 0.0f, 1.0f);

    // Wind ambience: scales with wind speed, never fully silent in open air (a
    // faint air bed remains so a calm scene still moves).
    state.wind.intensity = windSpeed01;
    state.wind.volume = std::max(kAtmosphereWindFloor, windSpeed01);
    state.wind.present = state.wind.volume > kAtmosphereLayerFloor;

    // Rain ambience: silent when clear; rises with rain/storm precipitation. The
    // heavier of the category precip and the nearest-storm contribution drives it.
    const float rain01 = std::max(precip01, storm01);
    state.rain.intensity = rain01;
    state.rain.volume = rain01;
    state.rain.present = state.rain.volume > kAtmosphereLayerFloor;

    // Weather reverb shift: wet, overcast, precipitation-laden air carries early
    // reflections longer + wetter. The shift is precipitation-driven (so it tracks
    // weather, not just wind) and bounded so it cannot invert the dry/wet mix.
    const float shift = rain01;
    state.reverb_weather_shift = shift;
    const auto room = WeatherReverb(biomeWet, biomeDry, biomeDecay, shift);
    state.reverb_wet = room.wet;
    state.reverb_dry = room.dry;
    state.reverb_decay = room.decay;
    return state;
}

void EnvironmentalAudioSystem::UpdateAtmosphere(const glm::vec3& wind,
                                                float precipIntensity,
                                                float stormIntensity) {
    AtmosphereAudioState next = ComputeAtmosphere(wind,
                                                  precipIntensity,
                                                  stormIntensity,
                                                  m_biomeReverb.wet,
                                                  m_biomeReverb.dry,
                                                  m_biomeReverb.decay);
    // Keep the listener's storm-edge hysteresis. Either rain or a storm can
    // open the loop, and both must subside before the release starts.
    next.rain.present =
        m_atmosphere.rain.present ? next.rain.intensity >= .08f : next.rain.intensity > .18f;
    next.apply_count = m_atmosphere.apply_count;

    // Idempotent at the backend: only push when the audible state changed (keeps
    // the per-tick Update path from churning the audio engine while weather holds).
    const bool changed = !m_atmosphere.applied || next.wind.volume != m_atmosphere.wind.volume ||
                         next.rain.volume != m_atmosphere.rain.volume ||
                         next.reverb_wet != m_atmosphere.reverb_wet ||
                         next.reverb_dry != m_atmosphere.reverb_dry ||
                         next.reverb_decay != m_atmosphere.reverb_decay;

    if (!changed) {
        if (m_audioManager && m_playbackRevision != m_audioManager->PlaybackRevision())
            ApplyAtmosphere();
        return;
    }
    ++next.apply_count;
    m_atmosphere = next;

    m_weatherState.windStrength = m_atmosphere.wind.intensity;
    const glm::vec3 horizontal(wind.x, 0.f, wind.z);
    if (glm::length(horizontal) > 1e-4f)
        m_weatherState.windDirection = glm::normalize(horizontal);
    ApplyAtmosphere();

    LUMINUMBRA_CORE_INFO("Atmosphere audio: wind={:.2f} rain={:.2f} reverb wet={:.2f} dry={:.2f} "
                         "decay={:.2f} (shift={:.2f})",
                         m_atmosphere.wind.volume,
                         m_atmosphere.rain.volume,
                         m_atmosphere.reverb_wet,
                         m_atmosphere.reverb_dry,
                         m_atmosphere.reverb_decay,
                         m_atmosphere.reverb_weather_shift);
}

void EnvironmentalAudioSystem::UpdateAmbientZones(const glm::vec3& listenerPosition) {
    for (auto& [id, zone] : m_ambientZones) {
        float distance = glm::distance(listenerPosition, zone->center);
        bool shouldBeActive = distance <= zone->radius;

        if (shouldBeActive && !zone->isActive) {
            // Start ambient sound
            m_audioManager->PlayAmbientLoop(zone->soundEvent, zone->center, zone->radius);
            zone->isActive = true;
        } else if (!shouldBeActive && zone->isActive) {
            // Stop ambient sound
            m_audioManager->StopAmbientLoop(zone->soundEvent);
            zone->isActive = false;
        }

        // Adjust volume based on distance for smooth fading
        if (zone->isActive) {
            float fadeFactor = 1.0f;
            if (distance > zone->radius - zone->fadeDistance) {
                fadeFactor =
                    1.0f - ((distance - (zone->radius - zone->fadeDistance)) / zone->fadeDistance);
                fadeFactor = std::clamp(fadeFactor, 0.0f, 1.0f);
            }
            // Volume adjustment would require extending the audio manager interface
        }
    }
}

void EnvironmentalAudioSystem::SetEngineWeather(bool wind, bool rain) {
    if (m_engineWind == wind && m_engineRain == rain)
        return;
    m_engineWind = wind;
    m_engineRain = rain;
    if (m_atmosphere.applied)
        ApplyAtmosphere();
}

void EnvironmentalAudioSystem::ApplyAtmosphere() {
    if (!m_audioManager)
        return;
    m_playbackRevision = m_audioManager->PlaybackRevision();
    m_audioManager->SetWindParameters(m_weatherState.windDirection, m_atmosphere.wind.volume);
    PublishReverb();
    m_audioManager->SetAmbientBedTarget(m_windSoundEvent,
                                        m_engineWind ? 0.f : m_atmosphere.wind.volume);
    m_audioManager->SetAmbientBedTarget(
        m_rainSoundEvent,
        m_atmosphere.rain.present && !m_engineRain ? m_atmosphere.rain.volume : 0.f);
}

void EnvironmentalAudioSystem::ResetAtmosphere() {
    if (m_audioManager && m_atmosphere.applied) {
        m_audioManager->ReleaseAmbientBed(m_windSoundEvent);
        m_audioManager->ReleaseAmbientBed(m_rainSoundEvent);
        m_audioManager->SetWindParameters({1.f, 0.f, 0.f}, 0.f);
        m_audioManager->SetGlobalReverb(0.f, 1.f, 0.f);
    }
    m_hasListener = false;
    m_weatherState.windStrength = 0.f;
    m_weatherState.windDirection = {1.f, 0.f, 0.f};
    m_atmosphere = {};
    m_biomeReverb = {};
}

void EnvironmentalAudioSystem::ConfigureDayNightBeds(const AudioEventID& dayBed,
                                                     const AudioEventID& nightBed) {
    m_dayBedEvent = dayBed;
    m_nightBedEvent = nightBed;
    m_dayNight.configured = true;
    LUMINUMBRA_CORE_INFO("Day/night soundscape configured: day='{}' night='{}'", dayBed, nightBed);
}

void EnvironmentalAudioSystem::LoadSoundscape(const std::filesystem::path& path) {
    std::string bytes;
    if (!m_audioManager || !World::ReadWorldgenFile(path, bytes))
        return;
    try {
        m_soundscape = AudioModel::Soundscape::Load(bytes, "sfx_main", [this](const auto& key) {
            return m_audioManager->HasSpatialOneShot(key) ? key : std::string{};
        });
    } catch (const std::invalid_argument& error) {
        LUMINUMBRA_CORE_WARN("Ignoring invalid soundscape: {}", error.what());
    }
}

void EnvironmentalAudioSystem::LoadPhysicalMaterials(const std::filesystem::path& path) {
    std::string bytes;
    if (!World::ReadWorldgenFile(path, bytes)) {
        return;
    }
    try {
        m_loadedMaterialRegistry = Materials::PhysicalMaterialRegistry::Parse(bytes);
        m_acousticEstimator.SetMaterialRegistry(ActiveMaterialRegistry());
    } catch (const std::invalid_argument& error) {
        LUMINUMBRA_CORE_WARN("Ignoring invalid physical materials table: {}", error.what());
        m_loadedMaterialRegistry.reset();
        m_acousticEstimator.SetMaterialRegistry(ActiveMaterialRegistry());
    }
}

void EnvironmentalAudioSystem::SetPhysicsSystem(const Systems::PhysicsSystem* physicsSystem) {
    if (m_physicsSystem == physicsSystem) {
        return;
    }
    m_physicsSystem = physicsSystem;
    m_acousticEstimator.Reset();
}

void EnvironmentalAudioSystem::SetMaterialRegistry(
    const Materials::PhysicalMaterialRegistry* registry) {
    m_externalMaterialRegistry = registry;
    m_acousticEstimator.SetMaterialRegistry(ActiveMaterialRegistry());
}

void EnvironmentalAudioSystem::SetBiomeReverbOverride(
    const std::optional<Audio::AcousticReverbOverride>& biomeOverride) {
    m_acousticEstimator.SetBiomeOverride(biomeOverride);
}

void EnvironmentalAudioSystem::RegisterReverbOverrideZone(const Audio::AcousticOverrideZone& zone) {
    m_acousticEstimator.RegisterOverrideZone(zone);
}

void EnvironmentalAudioSystem::UnregisterReverbOverrideZone(const std::string& zoneId) {
    m_acousticEstimator.UnregisterOverrideZone(zoneId);
}

void EnvironmentalAudioSystem::ResetAcousticEstimate() {
    m_acousticEstimator.Reset();
}

const Materials::PhysicalMaterialRegistry*
EnvironmentalAudioSystem::ActiveMaterialRegistry() const {
    if (m_externalMaterialRegistry != nullptr) {
        return m_externalMaterialRegistry;
    }
    if (m_loadedMaterialRegistry.has_value()) {
        return &(*m_loadedMaterialRegistry);
    }
    return nullptr;
}

void EnvironmentalAudioSystem::ApplyReverbParameters(
    const Audio::AcousticReverbParameters& params) {
    const std::string preset = (params.from_override && !params.override_label.empty())
                                   ? params.override_label
                                   : std::string("estimated_acoustics");
    const bool unchanged = m_useAcousticReverb && m_biomeReverb.preset == preset &&
                           m_biomeReverb.wet == params.wet && m_biomeReverb.dry == params.dry &&
                           m_biomeReverb.decay == params.decay &&
                           m_acousticReverb.rt60_bands == params.rt60_bands &&
                           m_acousticReverb.pre_delay_ms == params.pre_delay_ms &&
                           m_acousticReverb.hf_damping == params.hf_damping &&
                           m_acousticReverb.diffusion == params.diffusion &&
                           m_acousticReverb.from_override == params.from_override;
    if (unchanged) {
        return;
    }

    m_useAcousticReverb = true;
    m_acousticReverb = params;
    m_biomeReverb.applied = true;
    m_biomeReverb.preset = preset;
    m_biomeReverb.wet = params.wet;
    m_biomeReverb.dry = params.dry;
    m_biomeReverb.decay = params.decay;
    ++m_biomeReverb.apply_count;

    PublishReverb();
}

void EnvironmentalAudioSystem::PublishReverb() {
    if (!m_audioManager)
        return;

    // Always start from the unshifted room, whichever input changed last.
    const float shift = m_atmosphere.reverb_weather_shift;
    const auto room =
        WeatherReverb(m_biomeReverb.wet, m_biomeReverb.dry, m_biomeReverb.decay, shift);
    if (!m_useAcousticReverb) {
        m_audioManager->SetGlobalReverb(room.wet, room.dry, room.decay);
        return;
    }
    auto effective = m_acousticReverb;
    effective.wet = room.wet;
    effective.dry = room.dry;
    effective.decay = room.decay;
    for (float& seconds : effective.rt60_bands)
        seconds += shift * kAtmosphereReverbDecayBoost;
    m_audioManager->SetGlobalReverb(effective);
}

Audio::AcousticReverbParameters
EnvironmentalAudioSystem::UpdateAcousticEnvironment(const glm::vec3& listenerPosition,
                                                    float deltaTime) {
    if (m_physicsSystem != nullptr) {
        const Audio::AcousticProbeFn probe =
            Audio::MakePhysicsProbe(*m_physicsSystem, ActiveMaterialRegistry());
        const Audio::AcousticReverbParameters params =
            m_acousticEstimator.Update(listenerPosition, deltaTime, probe);
        ApplyReverbParameters(params);
        return params;
    }
    const Audio::AcousticReverbParameters params =
        m_acousticEstimator.EffectiveReverbParameters(listenerPosition);
    if (params.from_override) {
        ApplyReverbParameters(params);
    }
    return params;
}

void EnvironmentalAudioSystem::UpdateSoundscape(AudioModel::SoundscapeState& state,
                                                const Systems::SHIELD_WorldSystem& world,
                                                const glm::vec3& listener,
                                                float dt) {
    if (!m_audioManager || !world.biomes_enabled())
        return;

    const auto& table = world.biome_table();
    // The host supplies the ecotope channels at the candidate, even across biome edges.
    const World::EcotopeSampler sample = [&](int x, int z) {
        const float wx = static_cast<float>(x);
        const float wz = static_cast<float>(z);
        const auto biome = world.BiomeIdAt(wx, wz);
        return AudioModel::Soundscape::Habitat(
            biome, table.vegetation_for(biome).density, world.RiverInfluenceAt(wx, wz));
    };
    const auto shots = m_soundscape.Advance(state,
                                            static_cast<std::uint64_t>(world.get_seed()),
                                            dt,
                                            {listener.x, listener.z, m_dayNight.night_factor},
                                            table.biomes(),
                                            sample);
    for (const auto& shot : shots) {
        const auto x = static_cast<float>(shot.x);
        const auto z = static_cast<float>(shot.z);
        const float y = std::max(world.GetTerrainHeightAt(x, z), world.WaterLevelAt(x, z));
        m_audioManager->PlayOneShot(shot.event, glm::vec3(x, y + 2.f, z), BusId::Ambient);
    }
}

void EnvironmentalAudioSystem::SetSunElevation(float sinSunElevation) {
    m_dayNight.sin_sun_elevation = std::clamp(sinSunElevation, -1.0f, 1.0f);
    if (!m_dayNight.has_sun_input) {
        // First feed SNAPS to the current day/night state so loading a world at
        // midnight starts on crickets, not a 2.5 s fade out of phantom birdsong.
        m_dayNight.has_sun_input = true;
        m_dayNight.night_factor = AudioModel::NightFactor(m_dayNight.sin_sun_elevation);
    }
}

void EnvironmentalAudioSystem::UpdateDayNightBeds(const glm::vec3& listenerPosition, float dt) {
    // sun-gated day/night ambient-bed crossfade (replaces the old
    // do-nothing time-of-day no-op: the birdsong bed used to play 24/7).
    if (!m_dayNight.configured)
        return;

    m_dayNight.target_night_factor = AudioModel::NightFactor(m_dayNight.sin_sun_elevation);
    m_dayNight.night_factor = AudioModel::SmoothTowards(m_dayNight.night_factor,
                                                        m_dayNight.target_night_factor,
                                                        dt,
                                                        AudioModel::kDayNightCrossfadeTau);
    const AudioModel::DayNightWeights weights =
        AudioModel::DayNightCrossfade(m_dayNight.night_factor);
    m_dayNight.day_weight = weights.day;
    m_dayNight.night_weight = weights.night;

    // Null-audio (telemetry/harness) keeps the model state observable without a
    // backend; only the bed start/stop/volume calls need a live manager.
    if (!m_audioManager)
        return;

    const auto driveBed = [&](const AudioEventID& bed, float weight, bool& started) {
        if (bed.empty())
            return;
        if (weight > AudioModel::kBedSilenceFloor) {
            if (!started) {
                // Huge radius = effectively constant world ambience (matches the
                // client's existing beds); the listener follows the player anyway.
                m_audioManager->PlayAmbientLoop(bed, listenerPosition, 1.0e6f);
                started = true;
                ++m_dayNight.apply_count;
                LUMINUMBRA_CORE_INFO("Day/night bed started: '{}'", bed);
            }
            m_audioManager->SetAmbientVolume(bed, weight);
        } else if (started) {
            m_audioManager->StopAmbientLoop(bed);
            started = false;
            ++m_dayNight.apply_count;
            LUMINUMBRA_CORE_INFO("Day/night bed stopped: '{}'", bed);
        }
    };
    driveBed(m_dayBedEvent, m_dayNight.day_weight, m_dayNight.day_bed_started);
    driveBed(m_nightBedEvent, m_dayNight.night_weight, m_dayNight.night_bed_started);
}

AudioEnvironment EnvironmentalAudioSystem::CreateEnvironmentProfile(AudioEnvironmentType type) {
    AudioEnvironment env;
    env.type = type;

    switch (type) {
        case AudioEnvironmentType::Cave:
            env.reverb_decay = 2.5f;
            env.reverb_wet = 0.6f;
            env.reverb_dry = 0.4f;
            env.echo_delay = 0.3f;
            env.echo_decay = 0.8f;
            env.ambient_volume = 1.2f;
            env.wind_strength = 0.0f;
            break;

        case AudioEnvironmentType::Forest:
            env.reverb_decay = 0.8f;
            env.reverb_wet = 0.2f;
            env.reverb_dry = 0.8f;
            env.echo_delay = 0.1f;
            env.echo_decay = 0.3f;
            env.ambient_volume = 1.0f;
            env.wind_strength = m_weatherState.windStrength * 0.8f;
            break;

        case AudioEnvironmentType::Water:
            env.reverb_decay = 1.0f;
            env.reverb_wet = 0.4f;
            env.reverb_dry = 0.6f;
            env.echo_delay = 0.15f;
            env.echo_decay = 0.5f;
            env.ambient_volume = 0.8f;
            env.wind_strength = m_weatherState.windStrength * 0.6f;
            break;

        case AudioEnvironmentType::Canyon:
            env.reverb_decay = 3.0f;
            env.reverb_wet = 0.7f;
            env.reverb_dry = 0.3f;
            env.echo_delay = 0.5f;
            env.echo_decay = 0.9f;
            env.ambient_volume = 1.1f;
            env.wind_strength = m_weatherState.windStrength * 1.2f;
            break;

        case AudioEnvironmentType::Underground:
            env.reverb_decay = 2.0f;
            env.reverb_wet = 0.5f;
            env.reverb_dry = 0.5f;
            env.echo_delay = 0.25f;
            env.echo_decay = 0.7f;
            env.ambient_volume = 0.9f;
            env.wind_strength = 0.0f;
            break;

        default: // Outdoor
            env.reverb_decay = 0.3f;
            env.reverb_wet = 0.1f;
            env.reverb_dry = 0.9f;
            env.echo_delay = 0.05f;
            env.echo_decay = 0.2f;
            env.ambient_volume = 1.0f;
            env.wind_strength = m_weatherState.windStrength;
            break;
    }

    env.wind_direction = m_weatherState.windDirection;

    return env;
}

} // namespace Luminumbra::Client
