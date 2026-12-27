#pragma once

// The runtime filter that stands in for a rendered mask variant (slice 9 of #3055). A voice's
// `mask_filters` in voices.json give, per mask id, a playback rate (pitch and speed together, like
// a slower tape), a low-pass cutoff and a gain offset; tools/audio/voice_mask_fit.py fits them from
// pairs of renderings. The engine applies exactly those numbers through the mixer's own pitch,
// gain and the speech slots' Cover low-pass curve. It knows no mask by name. Limits are shared with
// tools/audio/voice_pack.py; layout and rules: docs/audio-voice-packs.md.

#include "audio/SoundEvents.h"
#include "audio/SoundMixer.h"
#include "audio/SpeechSound.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Luminumbra::Client::Audio {

inline constexpr float kMaskPitchRatioMin = 0.5f;
inline constexpr float kMaskPitchRatioMax = 2.0f;
inline constexpr float kMaskLowpassMinHz = kSpeechMaskLowpassFloorHz;
inline constexpr float kMaskLowpassMaxHz = kOpenLowpassHz; // The top is "open": no filtering.
inline constexpr float kMaskGainMinDb = -24.0f;
inline constexpr float kMaskGainMaxDb = 12.0f;
inline constexpr const char* kVoiceSetSchema = "luminumbra.voice_set.v1";
inline constexpr std::size_t kVoiceSetMaxBytes = 16u * 1024u * 1024u;

struct VoiceMaskFilter {
    float pitch_ratio = 1.0f;
    float lowpass_hz = kOpenLowpassHz;
    float gain_db = 0.0f;
};

class VoiceMaskFilters {
public:
    // The filter of `mask` on `voice`; null when that mask has no runtime filter.
    [[nodiscard]] const VoiceMaskFilter* Find(std::string_view voice, std::string_view mask) const;
    [[nodiscard]] std::size_t Count() const noexcept {
        return filters_.size();
    }

    void Set(std::string_view voice, std::string_view mask, const VoiceMaskFilter& filter);

private:
    std::unordered_map<std::string, VoiceMaskFilter> filters_; // voice + 0x1f + mask
};

struct VoiceMaskFiltersParse {
    std::optional<VoiceMaskFilters> filters; // Empty when the text was refused.
    std::string error;
};

// Reads the `mask_filters` of every voice in a voices.json text. A voice without them is fine (an
// empty table). Refuses a wrong schema, a filter for a mask the voice does not declare, a missing
// or non-numeric field, and any number outside the limits above.
[[nodiscard]] VoiceMaskFiltersParse ParseVoiceMaskFilters(std::string_view json_text);

// Where the Cover curve of a speech slot is 20000 Hz open at 0 and kMaskLowpassMinHz at 1; Cover is
// how a request chooses its cutoff (a straight line between the two, so this is exact).
[[nodiscard]] float CoverForLowpassHz(float hz) noexcept;

// Puts the filter on a request: `pitch` times the ratio, `gain_db` plus the offset, and the Cover
// parameter that closes the slot's low-pass to the cutoff. A Cover already on the request (some
// other muffling) is kept when it is the lower cutoff: the result is the larger of the two.
void ApplyVoiceMaskFilter(const VoiceMaskFilter& filter, SoundState& state) noexcept;

} // namespace Luminumbra::Client::Audio
