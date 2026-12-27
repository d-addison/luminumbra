#pragma once

// What a spoken line asks of the game at a given point of its audio: the value of each
// animation channel, the events that have started (a breath, say), how many caption words
// are showing, and whether the caption is up. It reads the line's performance file and
// nothing else; the position comes from the audio (SoundMixer::PlayClock), not from frame
// time, so mouth, breath and words stay with what is heard however the frames run.

#include "audio/VoicePerformance.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Luminumbra::Client::Audio {

// Value of a channel at `time_ms`, 0..1: linear between the two keys around it, the first
// key's value before it and the last key's value after it.
[[nodiscard]] float ChannelValueAt(const VoicePerfChannel& channel, double time_ms) noexcept;

struct SpeechFrame {
    double position_s = 0.0;
    std::vector<float> channels;               // One per performance channel, in file order.
    std::vector<std::uint32_t> events_started; // Indices into the performance's events, once each.
    std::uint32_t words_revealed = 0;          // Words whose start time has been reached.
    bool caption_started = false;              // True in exactly one frame.
    bool caption_visible = false;              // From caption_start_ms up to caption_end_ms.
    bool finished = false;                     // The position has reached the clip's end.
};

class SpeechClock {
public:
    // `performance` must outlive the clock (the line's data does: SpeechPlayback holds it).
    explicit SpeechClock(const VoicePerformance& performance);

    // The position only moves forward: an earlier value than the last one is read as the last.
    // Non-finite positions are read as the last one too.
    [[nodiscard]] SpeechFrame Advance(double position_s);

private:
    const VoicePerformance* m_performance;
    double m_position_s = 0.0;
    std::vector<bool> m_event_started;
    bool m_caption_started = false;
};

} // namespace Luminumbra::Client::Audio
