#pragma once

// The lines of one voice pack, decoded on demand under a memory limit. The pack
// manifest says what exists; a line is decoded (and its performance file read) the
// first time it is asked for, kept while it is in use, and dropped least recently
// used first when room is needed. The store knows no language: ids, voices and
// feelings are strings from the pack. Layout and limits: docs/audio-voice-packs.md.
//
// Acquire() decodes on the calling thread. The game loop must not call it; the
// worker that serves speech requests does.

#include "audio/SoundClips.h"
#include "audio/VoicePerformance.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Luminumbra::Client::Audio {

// Limits shared with tools/audio/voice_pack.py.
inline constexpr std::size_t kVoiceManifestMaxBytes = 16u * 1024u * 1024u;
inline constexpr std::size_t kVoiceManifestMaxClips = 20000;
inline constexpr std::uint32_t kVoiceManifestMaxClipMs = kVoicePerfMaxDurationMs;
inline constexpr std::uint64_t kVoiceManifestMaxResidentBytes = 256ull << 20;
inline constexpr std::uint32_t kVoicePackSampleRate = 48'000;
inline constexpr const char* kVoicePackSchema = "luminumbra.voice_pack.v1";
// The meter a pack's loudness values are read with (tools/audio/voice_loudness.py): BS.1770-4
// with the mono clip on both channels, as a mono clip is heard on stereo speakers. The engine's
// LoudnessMeter fed the clip as one channel reads this much lower.
inline constexpr const char* kVoicePackLoudnessMeter = "bs1770-4-dual-mono";
inline constexpr double kVoiceDualMonoOffsetDb = 3.0102999566398120; // 10 * log10(2)

// A loudness stated by a pack (loudness_lufs, loudness_ref_lufs) as the engine's mono meter reads
// it.
[[nodiscard]] constexpr double PackLufsToEngineMonoLufs(double pack_lufs) noexcept {
    return pack_lufs - kVoiceDualMonoOffsetDb;
}

struct VoiceClipInfo {
    std::string id;
    std::string line; // Takes of one line share it.
    std::string voice;
    std::string mask; // Empty when none.
    std::string feeling;
    std::string kind;
    std::uint32_t frames = 0;
    std::uint32_t take = 0;
    [[nodiscard]] std::string AudioPath() const {
        return "lines/" + id + ".flac";
    }
    [[nodiscard]] std::string PerformancePath() const {
        return "lines/" + id + ".perf";
    }
};

struct VoicePackManifest {
    std::string pack_id;
    std::uint32_t revision = 0;
    std::uint32_t max_clip_ms = 0;
    std::uint64_t resident_limit_bytes = 0;
    std::vector<VoiceClipInfo> clips;
};

struct VoiceManifestParse {
    std::optional<VoicePackManifest> manifest; // Empty when the text was refused.
    std::string error;
};

// Reads `pack.json`. Checks the schema, the sample rate, every limit above, unique
// well-formed ids, frame counts within `max_clip_ms`, and that the resident limit can
// hold one longest clip with its largest performance file. Hashes are the installer's
// and the pack tool's business, not this reader's.
[[nodiscard]] VoiceManifestParse ParseVoicePackManifest(std::string_view json_text);

// What a loaded line is: its samples and its performance. Immutable once built.
struct VoiceClipData {
    SoundClip clip; // Mono, 48 kHz.
    VoicePerformance performance;
    std::size_t resident_bytes = 0; // Counted against the limit.
};

// The pack tool asks for this much room beyond a longest clip and its largest performance
// file; the object itself must not be larger (tools/audio/voice_pack.py CLIP_OBJECT_BYTES).
inline constexpr std::size_t kVoiceClipObjectMaxBytes = 4096;
static_assert(sizeof(VoiceClipData) <= kVoiceClipObjectMaxBytes);

enum class VoiceLoadStatus : std::uint8_t {
    Loaded,
    UnknownClip,
    ReadFailed,     // The performance file could not be read.
    BadPerformance, // Refused by the performance reader, or it contradicts the manifest.
    DecodeFailed,   // The decoder failed, or returned the wrong length or channel count.
    OverLimit       // Everything else resident is in use; the line would not fit.
};

struct VoiceLoad {
    VoiceLoadStatus status = VoiceLoadStatus::UnknownClip;
    // Holding this keeps the line resident. Null unless `status` is Loaded.
    std::shared_ptr<const VoiceClipData> data;
};

struct VoicePackStoreStats {
    std::uint64_t limit_bytes = 0;
    std::uint64_t resident_bytes = 0; // Includes lines being decoded.
    std::uint64_t peak_resident_bytes = 0;
    std::size_t resident_clips = 0;
    std::uint64_t loads = 0;
    std::uint64_t evictions = 0;
};

// Reads the file `path` (relative to the pack folder) into `bytes`; false when it is
// missing or longer than `max_bytes`.
using VoiceFileReader = std::function<bool(
    const std::string& path, std::size_t max_bytes, std::vector<std::uint8_t>& bytes)>;

// Reads files under `root` (a folder path ending in a separator).
[[nodiscard]] VoiceFileReader MakeVoiceDiskReader(std::string root);

class VoicePackStore {
public:
    // `decoder` gets the audio path relative to the pack folder, as MakeSoundFileDecoder
    // expects when it is made with the pack folder as its root.
    VoicePackStore(VoicePackManifest manifest, SoundClipDecoder decoder, VoiceFileReader reader);
    VoicePackStore(const VoicePackStore&) = delete;
    VoicePackStore& operator=(const VoicePackStore&) = delete;

    [[nodiscard]] const VoicePackManifest& Manifest() const noexcept {
        return m_manifest;
    }
    [[nodiscard]] std::optional<std::size_t> Find(std::string_view id) const;

    // Loads the line if it is not resident. Safe to call from several threads; loads run
    // one at a time, and a line that is already resident does not wait for them.
    [[nodiscard]] VoiceLoad Acquire(std::size_t index);
    [[nodiscard]] bool IsResident(std::size_t index) const;
    // Drops every line nobody holds. Returns the bytes freed.
    std::size_t EvictUnused();
    [[nodiscard]] VoicePackStoreStats Stats() const;

private:
    struct Entry {
        std::shared_ptr<const VoiceClipData> data;
        std::uint64_t last_use = 0;
    };
    // Frees unused lines, oldest first, until `needed` more bytes fit. False if they cannot.
    bool MakeRoom(std::uint64_t needed);
    // The resident line, marked as just used, or null.
    [[nodiscard]] std::shared_ptr<const VoiceClipData> FindResident(std::size_t index);
    void Release(std::uint64_t bytes);

    VoicePackManifest m_manifest;
    SoundClipDecoder m_decoder;
    VoiceFileReader m_reader;
    std::unordered_map<std::string, std::size_t> m_index;

    mutable std::mutex m_mutex; // Guards everything below.
    std::mutex m_load_mutex;    // One decode at a time; never held with m_mutex while decoding.
    std::unordered_map<std::size_t, Entry> m_entries;
    std::uint64_t m_clock = 0;
    VoicePackStoreStats m_stats;
};

} // namespace Luminumbra::Client::Audio
