#pragma once

// Speech in the sound engine. A spoken line is not a second player: it is an event of the
// same mixer, on the Dialogue bus, with the same voice limits and ducking as any other
// voice. The only difference is where its recording comes from. A pack store loads one line
// when it is needed, so each speech event owns a *lent* clip slot (see SoundClipStore::Lend)
// that is filled just before the event plays.
//
// Nothing here names a speaker or a word. The events are numbered slots; which line sits in
// which slot, and what it says, is data from the pack. See docs/audio-voice-packs.md.

#include "audio/SoundClips.h"
#include "audio/SoundEvents.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace Luminumbra::Client::Audio {

// Lines that can sound at once. It matches the Dialogue bus cap, so a ninth line would be
// refused by the mixer anyway.
inline constexpr std::size_t kSpeechSlots = 8;

// The lowest cutoff a speech slot's Cover curve reaches (Cover 1); VoiceMaskFilter.h maps to it.
inline constexpr float kSpeechMaskLowpassFloorHz = 200.0f;

struct SpeechSlot {
    std::uint32_t event = 0; // Index in the library the mixer was built from.
    std::uint32_t clip = 0;  // Index of the lent clip, for SoundClipStore::Lend and Recall.
};
using SpeechSlots = std::array<SpeechSlot, kSpeechSlots>;

// The base library plus one speech event per slot: role Voice (so Dialogue bus, voice
// priority and the role's level), placed in the world, one instance each, and the beds step
// back while it speaks. Throws std::invalid_argument when the base already uses the names.
[[nodiscard]] SoundLibrary WithSpeechSlots(SoundLibrary base);

// The slots of a library made by WithSpeechSlots; empty for any other library.
[[nodiscard]] std::optional<SpeechSlots> FindSpeechSlots(const SoundLibrary& library);

// Levels a clip as one whole line. The mixer brings a one-shot recording to its event's level
// by the recording's loudest 400 ms; for speech the loudness of the whole line must land at
// the event's level, or a line with one loud word would play quieter than an even one. So the
// clip's peak level is set to the level of the whole clip. VoicePackStore does this for every
// line it loads.
void MeasureWholeLine(SoundClip& clip);

} // namespace Luminumbra::Client::Audio
