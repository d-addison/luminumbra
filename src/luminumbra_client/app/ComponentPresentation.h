#pragma once

// Lights and sounds for the components of a session module. Presentation only: an adapter
// reads const state, runs outside the simulation tick and cannot change the world hash.

#include "audio/IAudioManager.h"

#include <entt/entity/fwd.hpp>
#include <glm/glm.hpp>
#include <luminumbra/rendering/LightAndEffectSubmissionQueue.h>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace Luminumbra {
class ComponentRegistry;
}

namespace Luminumbra::Client::App {

// A sound that plays for as long as its adapter returns it. A sound that ends by itself
// plays again only after the adapter has left it out for a frame.
struct ComponentSound {
    std::uint64_t entity = 0; // the ComponentRecord identity
    AudioEventID event;
    glm::vec3 position{0.0f};
    // The voice's own gain, below the buses. It replaces the volume in the sound bank.
    float volume = 1.0f;
};

struct ComponentPresentation {
    // The ComponentCodec id. Nothing shows while the session has no such component.
    std::string component;
    // Whose light budget the lights use.
    std::uint32_t mod_id = 0;
    // Must outlive the registration, as must both functions. Either one can be missing.
    const void* state = nullptr;
    // Offers this frame's lights. The renderer draws point lights today.
    void (*lights)(const void*,
                   const entt::registry&,
                   std::vector<Rendering::LightAndEffectRequest>&) = nullptr;
    // Returns every sound that should play now.
    void (*sounds)(const void*, const entt::registry&, std::vector<ComponentSound>&) = nullptr;
};

// Client-owned; outlives worlds. Presentation thread only.
class ComponentPresenter {
public:
    // Refuses an adapter without a component or functions, and a second one for a component.
    [[nodiscard]] bool Register(ComponentPresentation presentation);
    // Its sounds stop now; its lights are gone from the next frame.
    void Unregister(std::string_view component, IAudioManager* audio);

    // Once per frame while a world shows. `audible` is false while paused or muted: sounds
    // stop then and start again after.
    void Present(const ComponentRegistry& components,
                 const entt::registry& entities,
                 Rendering::LightAndEffectSubmissionQueue& lights,
                 IAudioManager* audio,
                 bool audible);
    // Without a world: stops every sound.
    void Silence(IAudioManager* audio);

private:
    struct Voice {
        AudioEventHandle handle = 0; // zero once it has ended or could not start
        glm::vec3 position{0.0f};
        float volume = 1.0f;
        bool wanted = false;
    };
    using VoiceKey = std::tuple<std::string, std::uint64_t, AudioEventID>;

    void StopUnwanted(IAudioManager* audio);
    void Want(const std::string& component, const ComponentSound& sound, IAudioManager& audio);

    std::vector<ComponentPresentation> m_presentations;
    std::map<VoiceKey, Voice> m_voices;
    std::vector<Rendering::LightAndEffectRequest> m_light_scratch;
    std::vector<ComponentSound> m_sound_scratch;
};

} // namespace Luminumbra::Client::App
