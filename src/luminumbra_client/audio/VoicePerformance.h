#pragma once

// The performance data of one spoken line: mouth channels, events, word timing, a
// caption window and a pitch/loudness contour. Read from the binary `.perf` file
// described in docs/audio-voice-packs.md. The reader treats the file as hostile:
// every count is checked against its limit and the bytes left before anything is
// allocated, and anything off the layout is refused whole.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Client::Audio {

// These match tools/audio/voice_perf.py; both readers refuse the same files.
inline constexpr std::size_t kVoicePerfMaxFileBytes = 262144;
// The most memory a parsed file and the object around it can hold (about 0.5 MiB for the worst
// legal file: every event with two 64-character names, the most channel keys, the longest contour),
// rounded up.
inline constexpr std::size_t kVoicePerfMaxResidentBytes = 1u << 20;
inline constexpr std::uint32_t kVoicePerfMaxDurationMs = 60000;
inline constexpr std::size_t kVoicePerfMaxStrings = 64;
inline constexpr std::size_t kVoicePerfMaxStringBytes = 64;
inline constexpr std::size_t kVoicePerfMaxChannels = 16;
inline constexpr std::size_t kVoicePerfMaxKeysPerChannel = 2048;
inline constexpr std::size_t kVoicePerfMaxEvents = 1024;
inline constexpr std::size_t kVoicePerfMaxWords = 512;
inline constexpr std::size_t kVoicePerfMaxContourSamples = 4096;
inline constexpr std::uint16_t kVoicePerfMaxPermille = 1000;
inline constexpr std::uint16_t kVoicePerfVersion = 1;

struct VoicePerfKey {
    std::uint32_t time_ms = 0;
    std::uint16_t permille = 0; // 0..1000
    bool operator==(const VoicePerfKey&) const = default;
};

struct VoicePerfChannel {
    std::string name;
    std::vector<VoicePerfKey> keys; // Strictly increasing in time, at least one.
    bool operator==(const VoicePerfChannel&) const = default;
};

struct VoicePerfEvent {
    std::uint32_t start_ms = 0;
    std::uint32_t end_ms = 0;
    std::string source;
    std::string style; // Empty when the event has none.
    bool operator==(const VoicePerfEvent&) const = default;
};

struct VoicePerfWord {
    std::uint16_t index = 0;
    std::uint16_t beat = 0;
    std::uint32_t start_ms = 0;
    std::uint32_t end_ms = 0;
    bool operator==(const VoicePerfWord&) const = default;
};

struct VoicePerformance {
    std::uint32_t duration_ms = 0;
    std::int16_t gain_cdb = 0;     // Centi-decibels, on top of the pack level.
    std::uint16_t distance_dm = 0; // Decimetres the line was performed for.
    std::uint8_t level_pct = 0;    // 0..100
    std::string voice;
    std::string mask; // Empty when the line has none.
    std::string feeling;
    std::string text_key;
    std::uint32_t caption_start_ms = 0;
    std::uint32_t caption_end_ms = 0;
    std::vector<VoicePerfChannel> channels;
    std::vector<VoicePerfEvent> events;
    std::vector<VoicePerfWord> words;
    std::uint16_t contour_hop_ms = 0;       // 0 when there is no contour.
    std::vector<std::int16_t> pitch_cst;    // Centi-semitones, one per hop.
    std::vector<std::int16_t> loudness_cdb; // Centi-decibels, one per hop.
    bool operator==(const VoicePerformance&) const = default;
};

struct VoicePerformanceParse {
    std::optional<VoicePerformance> performance; // Empty when the file was refused.
    std::string error;                           // Names the rule that was broken.
};

// What a parsed performance holds in memory: the structure, the vectors at their capacity and
// the text of every string. More than the file, which is packed. Counted by the pack store.
[[nodiscard]] std::size_t ResidentBytes(const VoicePerformance& performance) noexcept;

// Never throws, never reads outside `bytes`, never allocates past the limits above.
[[nodiscard]] VoicePerformanceParse ParseVoicePerformance(std::span<const std::uint8_t> bytes);

} // namespace Luminumbra::Client::Audio
