#include "audio/SpeechSound.h"

#include "audio/LoudnessMeter.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client::Audio {

namespace {

constexpr std::string_view kSlotEventPrefix = "speech.slot.";
constexpr std::string_view kSlotClipPrefix = "lent:speech/";
constexpr float kSpeechReferenceDistanceM = 1.5f;
constexpr float kSpeechDuckBedsDb = -3.0f;

std::string SlotEventName(std::size_t slot) {
    return std::string(kSlotEventPrefix) + std::to_string(slot);
}
std::string SlotClipPath(std::size_t slot) {
    return std::string(kSlotClipPrefix) + std::to_string(slot);
}

} // namespace

SoundLibrary WithSpeechSlots(SoundLibrary base) {
    const RoleMix& mix = DefaultRoleMix(SoundRole::Voice);
    std::vector<SoundEvent> events;
    std::vector<std::string> paths;
    for (std::size_t slot = 0; slot < kSpeechSlots; ++slot) {
        SoundEvent event;
        event.name = SlotEventName(slot);
        event.role = SoundRole::Voice;
        event.bus = mix.bus;
        event.priority = mix.priority;
        event.level_lufs = mix.level_lufs;
        event.spatial = true;
        event.min_distance_m = kSpeechReferenceDistanceM;
        event.max_instances = 1;
        event.duck_beds_db = kSpeechDuckBedsDb;
        SoundLayer layer;
        layer.clips.push_back(static_cast<std::uint32_t>(slot));
        // A mask's runtime filter (VoiceMaskFilter.h) chooses its cutoff through Cover: open at 0,
        // the lowest cutoff at 1. A line with no mask leaves Cover at 0, so nothing is filtered.
        SoundCurve& cutoff =
            layer.modulation[static_cast<std::size_t>(SoundParameter::Cover)].lowpass_hz;
        cutoff.points[0] = {0.0f, kOpenLowpassHz};
        cutoff.points[1] = {1.0f, kSpeechMaskLowpassFloorHz};
        cutoff.count = 2;
        event.layers.push_back(std::move(layer));
        events.push_back(std::move(event));
        paths.push_back(SlotClipPath(slot));
    }
    return SoundLibrary::Extended(std::move(base), std::move(events), paths);
}

std::optional<SpeechSlots> FindSpeechSlots(const SoundLibrary& library) {
    SpeechSlots slots{};
    const auto& clip_paths = library.ClipPaths();
    for (std::size_t slot = 0; slot < kSpeechSlots; ++slot) {
        const auto event = library.Find(SlotEventName(slot));
        if (!event)
            return std::nullopt;
        const auto& layers = library.Events()[*event].layers;
        if (layers.size() != 1 || layers[0].clips.size() != 1)
            return std::nullopt;
        const std::uint32_t clip = layers[0].clips[0];
        if (clip >= clip_paths.size() || clip_paths[clip] != SlotClipPath(slot))
            return std::nullopt;
        slots[slot] = {*event, clip};
    }
    return slots;
}

void MeasureWholeLine(SoundClip& clip) {
    const std::size_t frames = clip.Frames();
    if (frames == 0 || clip.samples.empty())
        return;
    const auto whole = WindowLoudness(clip.samples, clip.channels, frames, frames);
    const auto lufs = whole.empty() ? -120.0f : static_cast<float>(whole.front());
    clip.mean_lufs = std::isfinite(lufs) ? lufs : -120.0f;
    clip.peak_lufs = clip.mean_lufs;
}

} // namespace Luminumbra::Client::Audio
