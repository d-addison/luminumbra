#pragma once
#include "ThunderPropagation.h"
#include "glm/glm.hpp"
#include "luminumbra_common/components/audio/AudioTypes.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

using Luminumbra::Common::AudioEventHandle;
using Luminumbra::Common::AudioEventID;
using Luminumbra::Common::AudioParamID;

namespace Luminumbra::Systems {
struct StrikeEvent;
}

namespace Luminumbra::Materials {
class PhysicalMaterialRegistry;
}
namespace Luminumbra::Client {

namespace App {
struct PartSound;
}
namespace Audio {
class SoundMixer;
}

// Pure presentation gain: stronger is louder; each additional 600 m attenuates
// the cue. Negative distance is treated as zero; unknown inputs are silent.
inline float ThunderCueGain(float magnitude, float distance_m) {
    if (std::isnan(magnitude) || std::isnan(distance_m)) {
        return 0.0f;
    }
    return std::clamp(magnitude, 0.0f, 1.0f) / (1.0f + std::max(distance_m, 0.0f) / 600.0f);
}

// the client mix-bus tree. Render/audio-side only
// (never sim). Hierarchy:
//   master (engine endpoint volume)
//     +-- music                       (existing per-track music path)
//     +-- sfx                         (everything that is not music)
//           +-- ambient               (looping beds: forest/birds/wind/rain/zones)
//           +-- events                (stings/thunder/discovery -- sidechain-ducks ambient)
//           +-- ui                    (button clicks/hovers)
// Sounds routed to a SUB-bus (ambient/events/ui) are also scaled by the parent
// sfx bus, so the persisted user.audio_sfx setting scales ALL non-music audio.
enum class BusId : uint8_t {
    Master = 0,
    Music,
    Sfx,
    Ambient,
    Events,
    Ui,
};

// Prepared off the device thread. Mono fallback PCM already includes gain
// and pitch. Optional recordings use the same start sample and position.
struct PropVoice {
    std::uint64_t sample;
    glm::vec3 point;
    std::string recording;
    float gain, pitch;
    std::vector<float> fallback;
};

class IAudioManager {
public:
    virtual ~IAudioManager() = default;

    virtual bool Init() = 0;
    virtual void Update() = 0;
    virtual void Shutdown() = 0;
    // Backend availability, independent of saved volume levels. This does not
    // assert that a particular sound is audible or that an output device works.
    virtual bool IsPlaybackEnabled() const = 0;
    // Why nothing can be heard right now, for the settings screen. Empty while an
    // output device is playing. Changes as devices come and go.
    virtual std::string OutputUnavailableReason() const {
        return IsPlaybackEnabled() ? "" : "Audio playback disabled or unavailable";
    }

    // The data-driven sound engine (docs/audio-sound-engine.md), or null when
    // playback is off. Valid until Shutdown; control thread only.
    virtual Audio::SoundMixer* Sounds() {
        return nullptr;
    }
    // The surfaces that name footsteps, impacts and scrapes; null if unavailable.
    virtual const Materials::PhysicalMaterialRegistry* PhysicalMaterials() const {
        return nullptr;
    }
    // A name in luminumbra_common/core/MixPresets.h; false for any other name.
    virtual bool SetSoundPreset(const std::string&) {
        return false;
    }
    virtual void SetHeadphones(bool) {}
    // Pitch change of moving sounds and a moving listener; off until asked for.
    virtual void SetDoppler(bool) {}
    // "automatic" follows the output device; "speakers" and "headphones" are fixed.
    virtual bool SetListening(const std::string&) {
        return false;
    }
    // False while headphone output would sound the same as loudspeakers.
    virtual bool HasHeadphoneMode() const {
        return false;
    }

    virtual void PlayPropVoices(std::span<const PropVoice>) {}
    virtual void ClearPropVoices() {}

    virtual bool LoadBank(const std::string& bankPath) = 0;
    virtual void UnloadBank(const std::string& bankPath) = 0;

    virtual void SetListenerTransform(const glm::vec3& position,
                                      const glm::vec3& forward,
                                      const glm::vec3& up) = 0;

    virtual bool PlayEvent(const AudioEventID& eventID, AudioEventHandle& outHandle) = 0;
    // A site is a stable world object identity, independent of the visual mesh.
    // Reissuing a live site updates it in place. Silent backends return handle zero.
    virtual AudioEventHandle PlayPart(const App::PartSound&,
                                      std::uint64_t /*site*/,
                                      std::size_t /*lod*/,
                                      const glm::vec3&,
                                      float /*wetness*/) {
        return {};
    }
    // One-shot playback with explicit bus routing. The default,
    // BusId::Sfx, preserves the pre-bus behaviour for every existing call site
    // (all bus volumes boot at 1.0, so audio is unchanged until a volume moves).
    // Route by semantics: ambient beds -> Ambient, stings/thunder/discovery ->
    // Events (these sidechain-duck the ambient bus), UI clicks -> Ui.
    virtual bool
    PlayOneShot(const AudioEventID& eventID, const glm::vec3& position, BusId bus = BusId::Sfx) = 0;
    // Per-voice gain is applied before playback; defaults preserve existing callers.
    virtual bool
    PlayOneShot2D(const AudioEventID& eventID, BusId bus = BusId::Sfx, float gain = 1.0f) = 0;

    // Return true when the backend takes ownership of the delayed strike.
    virtual bool ScheduleThunder(const Systems::StrikeEvent&, float, const glm::vec3&, double) {
        return false;
    }
    // How a strike reaches the listener: delay, absorption and bounded reflections, from the
    // acoustic world and its material table. Empty when the backend has neither; the caller then
    // uses ComputeStrikeThunder without a world, which is distance alone. Every way of playing
    // thunder, recorded or generated, plays the arrivals of this one cue.
    [[nodiscard]] virtual std::optional<Audio::ThunderCue> PlanThunder(
        const Systems::StrikeEvent&, float /*ground_y*/, const glm::vec3& /*listener*/) const {
        return std::nullopt;
    }

    // NEW
    virtual void PlayMusic(const AudioEventID& musicEventID) = 0;
    virtual void StopMusic() = 0;

    // Looping ambient bed (streamed, 3D). Re-calling with the same id restarts it; a huge
    // radius makes it an effectively constant world ambience. Render-only.
    virtual void
    PlayAmbientLoop(const AudioEventID& eventID, const glm::vec3& position, float radius) = 0;
    virtual void StopAmbientLoop(const AudioEventID& eventID) = 0;
    // Live volume scale for an active ambient loop (re-applies the bank base * scale * env).
    // No-op if that loop isn't currently playing. Lets a bed swell/fade at runtime — e.g. the
    // wind bed rising with the wind-field strength. Render-only.
    virtual void SetAmbientVolume(const AudioEventID& eventID, float scale) = 0;

    // Biome beds own handles independently of global loops using the same bank id.
    // Pass zero to start, then reuse the handle for crossfades. Stop with StopEvent.
    virtual AudioEventHandle
    UpdateBiomeLoop(const AudioEventID&, AudioEventHandle, const glm::vec3&, float) {
        return {};
    }

    // Master output gain [0,1] (user.audio.master). Render-only player setting.
    virtual void SetMasterVolume(float volume) = 0;
    // Music-bus gain [0,1] (user.audio.music): scales the music bed independently of master/SFX,
    // applied to the currently-playing track and all future PlayMusic. Render-only.
    virtual void SetMusicVolume(float volume) = 0;
    // SFX-bus gain [0,1] (user.audio_sfx): scales EVERY non-music sound (one-shots,
    // spatial events, ambient beds, UI) independently of master/music, applied live
    // to playing sounds and all future playback. Render-only.
    virtual void SetSfxVolume(float volume) = 0;
    // Generic bus gain [0,1]. Master/Music/Sfx forward to the dedicated
    // setters above; Ambient/Events/Ui scale their sub-bus underneath sfx. All
    // buses boot at 1.0 (audio identical until a volume moves). Render-only.
    virtual void SetBusVolume(BusId bus, float volume) = 0;

    virtual bool StopEvent(AudioEventHandle handle, bool immediate = true) = 0;
    virtual bool SetEventPosition(AudioEventHandle handle, const glm::vec3& position) = 0;
    virtual bool SetEventVolume(AudioEventHandle handle, float volume) = 0;
    virtual bool
    SetEventParameter(AudioEventHandle handle, const AudioParamID& paramID, float value) = 0;

    // Drop any non-owning reference to the live physics world. Called at every world
    // replacement / exit boundary (FrameAudioState::Reset) so Update() can never ray-cast
    // against a PhysicsSystem that GameSession already destroyed. Default: nothing bound.
    virtual void DetachPhysicsSystem() {}
};

// Factory function to create the concrete instance based on config/build flags
std::unique_ptr<IAudioManager> CreateAudioManager();

} // namespace Luminumbra::Client
