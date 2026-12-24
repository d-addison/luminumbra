#include "app/ComponentPresentation.h"

#include "luminumbra_common/core/ComponentRegistry.h"

#include <algorithm>
#include <cmath>
#include <entt/entt.hpp>
#include <utility>

namespace Luminumbra::Client::App {

bool ComponentPresenter::Register(ComponentPresentation presentation) {
    if (presentation.component.empty() || (!presentation.lights && !presentation.sounds) ||
        std::ranges::find(m_presentations,
                          presentation.component,
                          &ComponentPresentation::component) != m_presentations.end())
        return false;
    m_presentations.push_back(std::move(presentation));
    return true;
}

void ComponentPresenter::Unregister(std::string_view component, IAudioManager* audio) {
    std::erase_if(m_presentations, [&](const auto& entry) { return entry.component == component; });
    std::erase_if(m_voices, [&](const auto& entry) {
        const auto& [key, voice] = entry;
        if (std::get<0>(key) != component)
            return false;
        if (audio && voice.handle != 0)
            audio->StopEvent(voice.handle);
        return true;
    });
}

void ComponentPresenter::Present(const ComponentRegistry& components,
                                 const entt::registry& entities,
                                 Rendering::LightAndEffectSubmissionQueue& lights,
                                 IAudioManager* audio,
                                 bool audible) {
    const auto& codecs = components.codecs();
    for (const auto& entry : m_presentations) {
        if (std::ranges::find(codecs, entry.component, &ComponentCodec::id) == codecs.end())
            continue;
        if (entry.lights) {
            m_light_scratch.clear();
            entry.lights(entry.state, entities, m_light_scratch);
            auto submit = lights.for_mod(entry.mod_id);
            for (const auto& light : m_light_scratch)
                static_cast<void>(submit(light)); // the queue counts what it refuses
        }
        if (entry.sounds && audio && audible) {
            m_sound_scratch.clear();
            entry.sounds(entry.state, entities, m_sound_scratch);
            for (const auto& sound : m_sound_scratch)
                Want(entry.component, sound, *audio);
        }
    }
    StopUnwanted(audio);
}

void ComponentPresenter::Silence(IAudioManager* audio) {
    StopUnwanted(audio);
}

void ComponentPresenter::StopUnwanted(IAudioManager* audio) {
    std::erase_if(m_voices, [&](auto& entry) {
        auto& voice = entry.second;
        if (std::exchange(voice.wanted, false))
            return false;
        if (audio && voice.handle != 0)
            audio->StopEvent(voice.handle);
        return true;
    });
}

void ComponentPresenter::Want(const std::string& component,
                              const ComponentSound& sound,
                              IAudioManager& audio) {
    if (!std::isfinite(sound.position.x) || !std::isfinite(sound.position.y) ||
        !std::isfinite(sound.position.z) || !std::isfinite(sound.volume))
        return;
    const float volume = std::clamp(sound.volume, 0.0f, 1.0f);
    const auto [found, added] =
        m_voices.try_emplace(VoiceKey{component, sound.entity, sound.event});
    auto& voice = found->second;
    voice.wanted = true;
    if (added && !audio.PlayEvent(sound.event, voice.handle))
        voice.handle = 0;
    if (voice.handle != 0 && (added || voice.position != sound.position) &&
        !audio.SetEventPosition(voice.handle, sound.position))
        voice.handle = 0;
    if (voice.handle != 0 && (added || voice.volume != volume) &&
        !audio.SetEventVolume(voice.handle, volume))
        voice.handle = 0;
    voice.position = sound.position;
    voice.volume = volume;
}

} // namespace Luminumbra::Client::App
