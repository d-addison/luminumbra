#pragma once

#include "app/CaveDressing.h"
#include "app/CaveLive.h"
#include "audio/IAudioManager.h"
#include "audio/PropAudio.h"
#include "audio/Soundscape.h"
#include "audio/ThunderPropagation.h"
#include "audio/WorldSounds.h"
#include "luminumbra/core/Types.h"
#include "luminumbra_common/systems/AmbientContinuation.h"
#include "rendering/Landmarks.h"

#include <glm/glm.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering::Liquid {
struct Body;
}
namespace Luminumbra::Client::App {

// Client presentation cues only; never serialized or included in authority hashes.
struct PendingThunder {
    Systems::StrikeEvent event;
    double fired_at_seconds = 0.0;
    float distance_m = 0.0f;
    float ground_y = 0.0f;
    glm::vec3 listener{};

    [[nodiscard]] bool due(double now_seconds) const {
        return now_seconds - fired_at_seconds >=
               static_cast<double>(distance_m) / Audio::kThunderSpeedOfSound;
    }

    [[nodiscard]] float gain() const {
        return ThunderCueGain(event.magnitude, distance_m);
    }
};

// App-owned history for one world presentation. Reset on replacement, clear or menu exit.
struct FrameAudioState {
    AudioModel::SoundscapeState soundscape;
    struct BiomeBed {
        AudioEventHandle handle = 0;
        float gain = 0;
    };
    std::map<AudioEventID, BiomeBed> biomeBeds;

    void UpdateBiomeBeds(IAudioManager& audio,
                         const glm::vec3& listener,
                         const std::map<AudioEventID, float>& mix) {
        std::erase_if(biomeBeds, [&](const auto& bed) {
            if (mix.contains(bed.first))
                return false;
            if (bed.second.handle)
                audio.StopEvent(bed.second.handle);
            return true;
        });
        for (const auto& [id, gain] : mix) {
            auto [it, added] = biomeBeds.try_emplace(id);
            auto& bed = it->second;
            // A missing bank event stays silent until the next entry.
            if (added || (bed.handle && bed.gain != gain)) {
                bed.handle = audio.UpdateBiomeLoop(id, bed.handle, listener, gain);
                bed.gain = gain;
            }
            if (bed.handle && !added)
                audio.SetEventPosition(bed.handle, listener);
        }
    }
    PropAudio::Queue props;
    Rendering::LandmarkHum hum;
    CavePresentation caves;
    CaveLive caveLive;
    float traversalCue = 0;
    Audio::WorldSoundState world;
    std::vector<PendingThunder> pendingThunder;

    // Submit during the flash frame. Backends without a device clock retain the due-time path.
    void DispatchThunder(IAudioManager& audio, double now_seconds) {
        const bool engine = Audio::HasEvents(audio.Sounds(), {"thunder_near", "thunder_far"});
        std::erase_if(pendingThunder, [&](const PendingThunder& pending) {
            if (engine) {
                if (!pending.due(now_seconds))
                    return false;
                const auto& strike = pending.event;
                Audio::SendWorldSound(
                    audio.Sounds(),
                    nullptr,
                    Audio::ThunderSound(
                        {.tick = strike.strike_tick,
                         .position = {strike.world_x, pending.ground_y, strike.world_z},
                         .magnitude = strike.magnitude,
                         .distance_m = pending.distance_m}),
                    world.gaps);
                return true;
            }
            if (audio.ScheduleThunder(pending.event,
                                      pending.ground_y,
                                      pending.listener,
                                      now_seconds - pending.fired_at_seconds)) {
                return true;
            }
            if (!pending.due(now_seconds)) {
                return false;
            }
            audio.PlayOneShot2D("thunder", BusId::Events, pending.gain());
            return true;
        });
    }

    bool waterfallRoarOn = false;
    glm::vec3 waterfallRoarPosition{0.0f};
    float envTimer = 0.0f;
    float callTimer = 0.0f;
    float sleepTimer = 0.0f;
    float feedTimer = 0.0f;
    float colonyTimer = 0.0f;
    float thunderTimer = 0.0f;
    bool waterOn = false;
    glm::vec3 streamPosition{};
    std::shared_ptr<const Rendering::Liquid::Body> streamTile;
    int sunUp = -1; // -1 uninitialized, 0 below horizon, 1 above
    std::unordered_map<std::uint32_t, std::pair<glm::vec2, float>> stride;

    AudioEventHandle rustleHandle{};
    std::uint64_t rustleSite = 0;

    void UpdateRustle(IAudioManager& audio,
                      const PartSound* sound,
                      std::uint64_t site,
                      const glm::vec3& position,
                      float wetness) {
        if (rustleHandle && (!sound || site != rustleSite))
            audio.StopEvent(rustleHandle);
        rustleHandle = sound ? audio.PlayPart(*sound, site, 0, position, wetness) : 0;
        rustleSite = rustleHandle ? site : 0;
    }

    AudioEventHandle canopyHandle{};
    std::uint64_t canopySite = 0;
    void UpdateCanopy(IAudioManager& audio,
                      const PartSound* sound,
                      std::uint64_t site,
                      std::size_t level,
                      const glm::vec3& position,
                      float wetness) {
        if (canopyHandle && (!sound || site != canopySite))
            audio.StopEvent(canopyHandle);
        canopyHandle = sound ? audio.PlayPart(*sound, site, level, position, wetness) : 0;
        canopySite = canopyHandle ? site : 0;
    }

    // Stop owned loops before forgetting their flags. Null audio needs only the state reset.
    void Reset(Luminumbra::Client::IAudioManager* audioManager = nullptr) {
        // A new world can reuse the old address and revision counts.
        caveLive.Reset();
        caves.fitted.reset();
        if (audioManager) {
            UpdateBiomeBeds(*audioManager, {}, {});
            hum.update(*audioManager, {}, false);
            caves.Silence(*audioManager);
            audioManager->ClearPropVoices();
            if (auto* sounds = audioManager->Sounds()) {
                sounds->ResetWorld();
                sounds->ForgetEventIds();
            }
            if (canopyHandle)
                audioManager->StopEvent(canopyHandle);
            if (rustleHandle)
                audioManager->StopEvent(rustleHandle);
            if (waterOn)
                audioManager->StopAmbientLoop("ambient_stream");
            if (waterfallRoarOn)
                audioManager->StopAmbientLoop("waterfall_roar");
            // The audio spatial cluster holds a raw PhysicsSystem* that is only rebound once
            // the NEXT in-game frame reaches UpdateListenerEnvironment, AFTER the main loop's
            // audioManager->Update(). GameSession destroys the old physics world during a
            // reload, so unbind here, at the world-replacement boundary.
            audioManager->DetachPhysicsSystem();
        }
        // Rebuilt in place: GCC 13 reports a moved-from temporary here as uninitialised.
        std::destroy_at(this);
        std::construct_at(this);
    }

    void AdvanceTimers(float deltaTime) {
        envTimer += deltaTime;
        callTimer += deltaTime;
        sleepTimer += deltaTime;
        feedTimer += deltaTime;
        colonyTimer += deltaTime;
    }

    // The recording of the older sound bank, until the sound engine has the surface.
    // Null when nothing was recorded for it.
    static constexpr const char* FootstepEvent(MaterialType support, bool wet) {
        if (wet)
            return "footstep_water";
        switch (support) {
            case MaterialType::Stone:
            case MaterialType::Deepslate:
                return "footstep_stone";
            case MaterialType::Soil:
                return "footstep_soil";
            case MaterialType::Sand:
                return "footstep_sand";
            case MaterialType::Water:
                return "footstep_water";
            case MaterialType::LuminCrystal:
                return "footstep_crystal";
            case MaterialType::Grass:
                return "footstep_grass";
            case MaterialType::Air:
                break;
        }
        return nullptr;
    }

    void BeginCreatureFrame() {
        // Preserve the existing 512-entry clear threshold at the frame boundary.
        // A frame can add at most one entry per audible creature before the next clear.
        if (stride.size() > 512)
            stride.clear();
    }

    bool CreatureFootfall(std::uint32_t key, const glm::vec2& position, float strideLength) {
        auto it = stride.find(key);
        if (it == stride.end()) {
            stride.emplace(key, std::make_pair(position, 0.0f));
            return false;
        }
        const float moved = glm::distance(position, it->second.first);
        it->second.first = position;
        if (moved > 5.0f)
            return false;
        it->second.second += moved;
        if (it->second.second >= strideLength) {
            it->second.second -= strideLength;
            return true;
        }
        return false;
    }
};

} // namespace Luminumbra::Client::App
