#pragma once

// A synthetic voice pack for the tests: tones for audio, a file writer for the
// performance format, and an in-memory "folder". Nothing here is real content.

#include "audio/VoicePackStore.h"
#include "audio/VoicePerformance.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client::Audio::Testing {

inline void PutU16(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
}
inline void PutU32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    PutU16(out, value & 0xFFFF);
    PutU16(out, value >> 16);
}

// Writes the layout of docs/audio-voice-packs.md, with strings in first-use order.
// It does not check anything, so tests can write files the reader must refuse.
inline std::vector<std::uint8_t> WritePerformanceFile(const VoicePerformance& p) {
    std::vector<std::string> table;
    const auto index_of = [&](const std::string& text) -> std::uint16_t {
        if (text.empty())
            return 0xFFFF;
        auto found = std::ranges::find(table, text);
        if (found == table.end())
            found = table.insert(table.end(), text);
        return static_cast<std::uint16_t>(found - table.begin());
    };
    const std::uint16_t voice = index_of(p.voice);
    const std::uint16_t mask = index_of(p.mask);
    const std::uint16_t feeling = index_of(p.feeling);
    const std::uint16_t text_key = index_of(p.text_key);
    for (const auto& channel : p.channels)
        index_of(channel.name);
    for (const auto& event : p.events) {
        index_of(event.source);
        index_of(event.style);
    }
    std::vector<std::uint8_t> out{'L', 'V', 'P', 'F'};
    PutU16(out, kVoicePerfVersion);
    PutU16(out, 0);
    PutU32(out, p.duration_ms);
    PutU16(out, static_cast<std::uint16_t>(p.gain_cdb));
    PutU16(out, p.distance_dm);
    out.push_back(p.level_pct);
    out.push_back(0);
    for (const std::uint16_t value : {voice, mask, feeling, text_key})
        PutU16(out, value);
    PutU32(out, p.caption_start_ms);
    PutU32(out, p.caption_end_ms);
    PutU16(out, p.contour_hop_ms);
    PutU16(out, static_cast<std::uint32_t>(table.size()));
    PutU16(out, static_cast<std::uint32_t>(p.channels.size()));
    PutU16(out, static_cast<std::uint32_t>(p.events.size()));
    PutU16(out, static_cast<std::uint32_t>(p.words.size()));
    PutU16(out, static_cast<std::uint32_t>(p.pitch_cst.size()));
    PutU16(out, 0);
    for (const auto& text : table) {
        out.push_back(static_cast<std::uint8_t>(text.size()));
        out.insert(out.end(), text.begin(), text.end());
    }
    for (const auto& channel : p.channels) {
        PutU16(out, index_of(channel.name));
        PutU16(out, static_cast<std::uint32_t>(channel.keys.size()));
        for (const auto& key : channel.keys) {
            PutU32(out, key.time_ms);
            PutU16(out, key.permille);
        }
    }
    for (const auto& event : p.events) {
        PutU32(out, event.start_ms);
        PutU32(out, event.end_ms);
        PutU16(out, index_of(event.source));
        PutU16(out, index_of(event.style));
    }
    for (const auto& word : p.words) {
        PutU16(out, word.index);
        PutU16(out, word.beat);
        PutU32(out, word.start_ms);
        PutU32(out, word.end_ms);
    }
    for (const std::int16_t value : p.pitch_cst)
        PutU16(out, static_cast<std::uint16_t>(value));
    for (const std::int16_t value : p.loudness_cdb)
        PutU16(out, static_cast<std::uint16_t>(value));
    return out;
}

// The fields of tools/audio/test_voice_perf.py's MODEL, whose bytes both tests share.
inline VoicePerformance GoldenModel() {
    VoicePerformance p;
    p.duration_ms = 1000;
    p.gain_cdb = -250;
    p.level_pct = 90;
    p.distance_dm = 22;
    p.voice = "va";
    p.mask = "mk";
    p.feeling = "fe";
    p.text_key = "speech.one";
    p.caption_start_ms = 10;
    p.caption_end_ms = 900;
    p.channels = {{"c0", {{0, 0}, {500, 1000}, {1000, 250}}}, {"c1", {{20, 7}}}};
    p.events = {{0, 100, "s0", ""}, {100, 200, "s1", "st0"}};
    p.words = {{0, 1, 50, 150}, {1, 2, 160, 300}};
    p.contour_hop_ms = 10;
    p.pitch_cst = {-100, 0, 100};
    p.loudness_cdb = {-5000, -4000, 32767};
    return p;
}

inline std::uint32_t DurationMsOf(std::uint32_t frames) {
    return static_cast<std::uint32_t>((std::uint64_t{frames} * 1000 + 24000) / 48000);
}

// A pack of `count` tone lines. Line i has `frames_of(i)` frames; its files live in `files`.
class SyntheticPack {
public:
    template<class FramesOf>
    SyntheticPack(std::size_t count,
                  std::uint64_t limit_bytes,
                  FramesOf frames_of,
                  std::uint32_t max_clip_ms = 1000) {
        std::string clips;
        for (std::size_t i = 0; i < count; ++i) {
            const std::string id = "l" + std::to_string(i);
            const std::uint32_t frames = frames_of(i);
            frames_by_path["lines/" + id + ".flac"] = {i, frames};
            VoicePerformance perf;
            perf.duration_ms = DurationMsOf(frames);
            perf.voice = i % 2 == 0 ? "va" : "vb";
            perf.feeling = "fe";
            perf.text_key = "speech." + id;
            perf.caption_end_ms = perf.duration_ms;
            perf.channels = {{"c0", {{0, 0}, {perf.duration_ms, 500}}}};
            files["lines/" + id + ".perf"] = WritePerformanceFile(perf);
            clips += std::string(i == 0 ? "" : ",") + "{\"id\":\"" + id + "\",\"line\":\"" + id +
                     "\",\"take\":0,\"kind\":\"line\",\"voice\":\"" + perf.voice +
                     "\",\"mask\":null,\"feeling\":\"fe\",\"frames\":" + std::to_string(frames) +
                     "}";
        }
        manifest_json = std::string("{\"schema\":\"") + kVoicePackSchema +
                        "\",\"pack_id\":\"synthetic\",\"revision\":1,\"sample_rate\":48000,"
                        "\"loudness_meter\":\"" +
                        std::string(kVoicePackLoudnessMeter) +
                        "\","
                        "\"max_clip_ms\":" +
                        std::to_string(max_clip_ms) +
                        ",\"resident_limit_bytes\":" + std::to_string(limit_bytes) +
                        ",\"clips\":[" + clips + "]}";
    }

    [[nodiscard]] VoicePackManifest Manifest() const {
        auto parsed = ParseVoicePackManifest(manifest_json);
        return parsed.manifest ? *parsed.manifest : VoicePackManifest{};
    }
    [[nodiscard]] SoundClipDecoder Decoder() const {
        return [paths = frames_by_path](const std::string& path, SoundClip& clip) {
            const auto found = paths.find(path);
            if (found == paths.end())
                return false;
            const auto [index, frames] = found->second;
            clip.channels = 1;
            clip.samples.resize(frames);
            for (std::uint32_t k = 0; k < frames; ++k)
                clip.samples[k] = 0.4f * std::sin(0.01f * static_cast<float>(k) *
                                                  static_cast<float>(1 + index % 7)) +
                                  1e-4f * static_cast<float>(index);
            return true;
        };
    }
    [[nodiscard]] VoiceFileReader Reader() const {
        return [copy = files](const std::string& path,
                              std::size_t max_bytes,
                              std::vector<std::uint8_t>& bytes) {
            const auto found = copy.find(path);
            if (found == copy.end() || found->second.size() > max_bytes)
                return false;
            bytes = found->second;
            return true;
        };
    }

    std::string manifest_json; // Compact, so a test can replace a field by text.
    std::map<std::string, std::pair<std::size_t, std::uint32_t>> frames_by_path;
    std::map<std::string, std::vector<std::uint8_t>> files;
};

} // namespace Luminumbra::Client::Audio::Testing
