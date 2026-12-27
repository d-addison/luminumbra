#include "audio/SpeechClock.h"

#include <algorithm>
#include <cmath>

namespace Luminumbra::Client::Audio {

float ChannelValueAt(const VoicePerfChannel& channel, double time_ms) noexcept {
    const auto& keys = channel.keys;
    if (keys.empty())
        return 0.0f;
    if (time_ms <= keys.front().time_ms)
        return static_cast<float>(keys.front().permille) / 1000.0f;
    if (time_ms >= keys.back().time_ms)
        return static_cast<float>(keys.back().permille) / 1000.0f;
    const auto after = std::ranges::upper_bound(keys, time_ms, {}, [](const VoicePerfKey& key) {
        return static_cast<double>(key.time_ms);
    });
    const VoicePerfKey& b = *after;
    const VoicePerfKey& a = *(after - 1);
    const double span = static_cast<double>(b.time_ms) - static_cast<double>(a.time_ms);
    const double t = span > 0.0 ? (time_ms - static_cast<double>(a.time_ms)) / span : 1.0;
    const double permille = static_cast<double>(a.permille) +
                            (static_cast<double>(b.permille) - static_cast<double>(a.permille)) * t;
    return static_cast<float>(permille / 1000.0);
}

SpeechClock::SpeechClock(const VoicePerformance& performance)
    : m_performance(&performance)
    , m_event_started(performance.events.size(), false) {}

SpeechFrame SpeechClock::Advance(double position_s) {
    if (std::isfinite(position_s))
        m_position_s = std::max(m_position_s, position_s);
    const VoicePerformance& perf = *m_performance;
    // Whole microseconds, so a position that is a millisecond in the file's own units (0.57 s is
    // 569.9999999999999 ms in doubles) is not taken to be before it.
    const double now_ms = std::floor(m_position_s * 1.0e6 + 0.5) / 1000.0;

    SpeechFrame frame;
    frame.position_s = m_position_s;
    frame.channels.reserve(perf.channels.size());
    for (const VoicePerfChannel& channel : perf.channels)
        frame.channels.push_back(ChannelValueAt(channel, now_ms));
    for (std::size_t i = 0; i < perf.events.size(); ++i) {
        if (!m_event_started[i] && perf.events[i].start_ms <= now_ms) {
            m_event_started[i] = true;
            frame.events_started.push_back(static_cast<std::uint32_t>(i));
        }
    }
    frame.words_revealed = static_cast<std::uint32_t>(std::ranges::count_if(
        perf.words, [now_ms](const VoicePerfWord& word) { return word.start_ms <= now_ms; }));
    frame.caption_visible = now_ms >= perf.caption_start_ms && now_ms < perf.caption_end_ms;
    if (!m_caption_started && now_ms >= perf.caption_start_ms) {
        m_caption_started = true;
        frame.caption_started = true;
    }
    frame.finished = now_ms >= perf.duration_ms;
    return frame;
}

} // namespace Luminumbra::Client::Audio
