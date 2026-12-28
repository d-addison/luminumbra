#pragma once

#include "app/CaveDressing.h"
#include "app/CaveLive.h"
#include "audio/IAudioManager.h"
#include "audio/PropAudio.h"
#include "audio/Soundscape.h"
#include "audio/ThunderPropagation.h"
#include "audio/WildSounds.h"
#include "audio/WorldSounds.h"
#include "luminumbra/core/Types.h"
#include "luminumbra_common/systems/AmbientContinuation.h"
#include "player/RemoteBodySounds.h"
#include "rendering/Landmarks.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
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
    // Filled once when the strike is first dispatched to a sound engine: the sounds that reach
    // the listener (one per arrival), and which of them went out already (bit i is sound i).
    std::vector<Audio::WorldSound> sounds{};
    std::uint32_t sent = 0;
    bool planned = false;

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
    Audio::CaveDrips drips;
    // Committed states of other players' bodies that arrived since the last frame, without
    // the local one. Networking fills it; the frame's audio reads and clears it.
    std::vector<luminumbra::body::BodyState> remoteBodies;
    RemoteBodySounds remote;
    std::vector<PendingThunder> pendingThunder;

    // An arrival goes to the sound engine this long before it is due, so the engine can start it
    // on the exact sample. At most kMaxStartDelayS.
    static constexpr float kSendAheadSeconds = 0.25f;

    // Submit during the flash frame. Backends without a device clock retain the due-time path.
    // The sound engine plays what ThunderPropagation plans, as the older backend does: the clap
    // after its travel time, absorbed by what stands between, and its bounded reflections.
    void DispatchThunder(IAudioManager& audio, double now_seconds) {
        const bool engine = Audio::HasEvents(audio.Sounds(), {"thunder_near", "thunder_far"});
        std::erase_if(pendingThunder, [&](PendingThunder& pending) {
            if (engine) {
                const auto& strike = pending.event;
                const glm::vec3 at{strike.world_x, pending.ground_y, strike.world_z};
                if (!pending.planned) {
                    // A backend without a plan still gets the distance delay and its volume.
                    auto cue = audio.PlanThunder(strike, pending.ground_y, pending.listener);
                    if (!cue)
                        cue = Audio::ComputeStrikeThunder(
                            strike, pending.ground_y, pending.listener, {}, {});
                    pending.sounds = Audio::ThunderSounds({.tick = strike.strike_tick,
                                                           .position = at,
                                                           .magnitude = strike.magnitude,
                                                           .distance_m = pending.distance_m},
                                                          Audio::ArrivalsOf(*cue));
                    pending.planned = true;
                }
                const double elapsed = std::max(0.0, now_seconds - pending.fired_at_seconds);
                const auto& sounds = pending.sounds;
                for (std::size_t i = 0; i < sounds.size(); ++i) {
                    const std::uint32_t bit = 1u << i;
                    const double remaining = static_cast<double>(sounds[i].delay_s) - elapsed;
                    if ((pending.sent & bit) || remaining > kSendAheadSeconds)
                        continue;
                    auto sound = sounds[i];
                    sound.delay_s = static_cast<float>(std::max(0.0, remaining));
                    Audio::SendWorldSound(audio.Sounds(), nullptr, sound, world.gaps);
                    pending.sent |= bit;
                }
                return pending.sent == (1u << sounds.size()) - 1u;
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
    bool waterOn = false;
    glm::vec3 streamPosition{};
    std::shared_ptr<const Rendering::Liquid::Body> streamTile;
    int sunUp = -1; // -1 uninitialized, 0 below horizon, 1 above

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
};

} // namespace Luminumbra::Client::App
