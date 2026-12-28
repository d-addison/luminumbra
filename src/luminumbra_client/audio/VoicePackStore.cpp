#include "audio/VoicePackStore.h"

#include "audio/SpeechSound.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>

namespace Luminumbra::Client::Audio {
namespace {

using Json = nlohmann::json;

constexpr std::uint64_t kBytesPerSample = sizeof(float); // A decoded mono clip is 32 bit float.
constexpr std::size_t kMaxIdBytes = 64;
constexpr std::size_t kMaxNameBytes = 64;

// File names Windows keeps for devices (with or without an extension): a clip file may not use one.
bool IsDeviceName(const std::string& text) noexcept {
    if (text == "con" || text == "prn" || text == "aux" || text == "nul")
        return true;
    return text.size() == 4 && (text.starts_with("com") || text.starts_with("lpt")) &&
           text[3] >= '1' && text[3] <= '9';
}

bool IsClipId(const std::string& text) noexcept {
    if (text.empty() || text.size() > kMaxIdBytes || !(text[0] >= 'a' && text[0] <= 'z') ||
        IsDeviceName(text))
        return false;
    return std::ranges::all_of(
        text, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

bool IsName(const std::string& text) noexcept {
    return !text.empty() && text.size() <= kMaxNameBytes && std::ranges::all_of(text, [](char c) {
        return static_cast<unsigned char>(c) > 0x20 && static_cast<unsigned char>(c) < 0x7F;
    });
}

struct Refusal {
    std::string message;
};

const Json& Field(const Json& object, const char* name) {
    if (!object.is_object())
        throw Refusal{std::string("expected an object around '") + name + "'"};
    const auto found = object.find(name);
    if (found == object.end())
        throw Refusal{std::string("missing field '") + name + "'"};
    return *found;
}

std::string Text(const Json& object, const char* name) {
    const Json& value = Field(object, name);
    if (!value.is_string())
        throw Refusal{std::string("'") + name + "' must be a string"};
    return value.get<std::string>();
}

std::uint64_t Whole(const Json& object, const char* name, std::uint64_t low, std::uint64_t high) {
    const Json& value = Field(object, name);
    if (!value.is_number_integer())
        throw Refusal{std::string("'") + name + "' must be an integer"};
    const std::int64_t number = value.get<std::int64_t>();
    if (number < 0 || static_cast<std::uint64_t>(number) < low ||
        static_cast<std::uint64_t>(number) > high)
        throw Refusal{std::string("'") + name + "' is out of range"};
    return static_cast<std::uint64_t>(number);
}

VoicePackManifest ParseManifest(std::string_view json_text) {
    if (json_text.size() > kVoiceManifestMaxBytes)
        throw Refusal{"manifest is over the size limit"};
    const Json document = Json::parse(json_text.begin(), json_text.end(), nullptr, false);
    if (document.is_discarded())
        throw Refusal{"manifest is not valid JSON"};
    if (Text(document, "schema") != kVoicePackSchema)
        throw Refusal{"manifest schema is not a voice pack"};
    VoicePackManifest manifest;
    manifest.pack_id = Text(document, "pack_id");
    if (!IsName(manifest.pack_id))
        throw Refusal{"pack_id is not a name"};
    manifest.revision = static_cast<std::uint32_t>(Whole(document, "revision", 1, 0xFFFFFFFFu));
    if (Whole(document, "sample_rate", 0, 1u << 24) != kVoicePackSampleRate)
        throw Refusal{"sample_rate must be 48000"};
    if (Text(document, "loudness_meter") != kVoicePackLoudnessMeter)
        throw Refusal{"loudness_meter is not a meter this engine reads"};
    manifest.max_clip_ms =
        static_cast<std::uint32_t>(Whole(document, "max_clip_ms", 1, kVoiceManifestMaxClipMs));
    manifest.resident_limit_bytes =
        Whole(document, "resident_limit_bytes", 1, kVoiceManifestMaxResidentBytes);
    const std::uint64_t one_longest =
        std::uint64_t{manifest.max_clip_ms} * (kVoicePackSampleRate / 1000) * kBytesPerSample +
        kVoicePerfMaxResidentBytes + sizeof(VoiceClipData);
    if (manifest.resident_limit_bytes < one_longest)
        throw Refusal{"resident_limit_bytes cannot hold one longest clip"};

    const Json& clips = Field(document, "clips");
    if (!clips.is_array() || clips.empty() || clips.size() > kVoiceManifestMaxClips)
        throw Refusal{"clips must be a list of 1 to 20000"};
    const std::uint64_t most_frames =
        std::uint64_t{manifest.max_clip_ms} * (kVoicePackSampleRate / 1000);
    std::unordered_set<std::string> seen;
    manifest.clips.reserve(clips.size());
    for (const Json& item : clips) {
        VoiceClipInfo info;
        info.id = Text(item, "id");
        if (!IsClipId(info.id))
            throw Refusal{"a clip id is not a lower-case id"};
        if (!seen.insert(info.id).second)
            throw Refusal{"a clip id is listed twice"};
        info.line = Text(item, "line");
        if (!IsClipId(info.line))
            throw Refusal{"a clip line is not a lower-case id"};
        info.take = static_cast<std::uint32_t>(Whole(item, "take", 0, 255));
        info.kind = Text(item, "kind");
        info.voice = Text(item, "voice");
        info.feeling = Text(item, "feeling");
        if (!IsName(info.kind) || !IsName(info.voice) || !IsName(info.feeling))
            throw Refusal{"a clip kind, voice or feeling is not a name"};
        const Json& mask = Field(item, "mask");
        if (!mask.is_null()) {
            info.mask = Text(item, "mask");
            if (!IsName(info.mask))
                throw Refusal{"a clip mask is not a name"};
        }
        info.frames = static_cast<std::uint32_t>(Whole(item, "frames", 1, most_frames));
        manifest.clips.push_back(std::move(info));
    }
    return manifest;
}

// The audio length the performance file must state: frames at 48 kHz, rounded to ms.
std::uint32_t DurationMs(std::uint32_t frames) noexcept {
    return static_cast<std::uint32_t>((std::uint64_t{frames} * 1000 + kVoicePackSampleRate / 2) /
                                      kVoicePackSampleRate);
}

bool Matches(const VoiceClipInfo& info, const VoicePerformance& performance) {
    return performance.duration_ms == DurationMs(info.frames) && performance.voice == info.voice &&
           performance.mask == info.mask && performance.feeling == info.feeling;
}

} // namespace

VoiceManifestParse ParseVoicePackManifest(std::string_view json_text) {
    VoiceManifestParse result;
    try {
        result.manifest = ParseManifest(json_text);
    } catch (const Refusal& refusal) {
        result.error = refusal.message;
    } catch (const std::exception&) {
        result.error = "manifest could not be read";
    }
    return result;
}

VoiceFileReader MakeVoiceDiskReader(std::string root) {
    return [root = std::move(root)](
               const std::string& path, std::size_t max_bytes, std::vector<std::uint8_t>& bytes) {
        std::error_code error;
        const std::filesystem::path full = std::filesystem::path(root + path);
        const auto size = std::filesystem::file_size(full, error);
        if (error || size > max_bytes)
            return false;
        std::ifstream stream(full, std::ios::binary);
        if (!stream)
            return false;
        bytes.resize(static_cast<std::size_t>(size));
        stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
        return static_cast<std::uint64_t>(stream.gcount()) == size;
    };
}

VoicePackStore::VoicePackStore(VoicePackManifest manifest,
                               SoundClipDecoder decoder,
                               VoiceFileReader reader)
    : m_manifest(std::move(manifest))
    , m_decoder(std::move(decoder))
    , m_reader(std::move(reader)) {
    for (std::size_t i = 0; i < m_manifest.clips.size(); ++i)
        m_index.emplace(m_manifest.clips[i].id, i);
    m_stats.limit_bytes = m_manifest.resident_limit_bytes;
}

std::optional<std::size_t> VoicePackStore::Find(std::string_view id) const {
    const auto found = m_index.find(std::string(id));
    if (found == m_index.end())
        return std::nullopt;
    return found->second;
}

bool VoicePackStore::IsResident(std::size_t index) const {
    const std::lock_guard lock(m_mutex);
    return m_entries.contains(index);
}

VoicePackStoreStats VoicePackStore::Stats() const {
    const std::lock_guard lock(m_mutex);
    VoicePackStoreStats stats = m_stats;
    stats.resident_clips = m_entries.size();
    return stats;
}

bool VoicePackStore::MakeRoom(std::uint64_t needed) {
    // Called with m_mutex held. Look first, so a request that cannot fit frees nothing.
    std::uint64_t unused_bytes = 0;
    for (const auto& [index, entry] : m_entries)
        if (entry.data.use_count() == 1)
            unused_bytes += entry.data->resident_bytes;
    if (m_stats.resident_bytes - unused_bytes + needed > m_stats.limit_bytes)
        return false;
    while (m_stats.resident_bytes + needed > m_stats.limit_bytes) {
        auto oldest = m_entries.end();
        for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
            if (it->second.data.use_count() == 1 &&
                (oldest == m_entries.end() || it->second.last_use < oldest->second.last_use))
                oldest = it;
        if (oldest == m_entries.end())
            return false; // Cannot happen after the check above; stay safe if it does.
        m_stats.resident_bytes -= oldest->second.data->resident_bytes;
        ++m_stats.evictions;
        m_entries.erase(oldest);
    }
    return true;
}

void VoicePackStore::Release(std::uint64_t bytes) {
    const std::lock_guard lock(m_mutex);
    m_stats.resident_bytes -= bytes;
}

std::size_t VoicePackStore::EvictUnused() {
    const std::lock_guard lock(m_mutex);
    std::size_t freed = 0;
    for (auto it = m_entries.begin(); it != m_entries.end();) {
        if (it->second.data.use_count() == 1) {
            freed += it->second.data->resident_bytes;
            m_stats.resident_bytes -= it->second.data->resident_bytes;
            ++m_stats.evictions;
            it = m_entries.erase(it);
        } else {
            ++it;
        }
    }
    return freed;
}

VoiceLoad VoicePackStore::Acquire(std::size_t index) {
    if (index >= m_manifest.clips.size())
        return {VoiceLoadStatus::UnknownClip, nullptr};
    // A line that is already here is handed out without waiting for anyone else's decode.
    if (auto hit = FindResident(index))
        return {VoiceLoadStatus::Loaded, std::move(hit)};
    const std::lock_guard load_lock(m_load_mutex);
    if (auto hit = FindResident(index)) // Another thread may have loaded it while we waited.
        return {VoiceLoadStatus::Loaded, std::move(hit)};
    const VoiceClipInfo& info = m_manifest.clips[index];

    std::vector<std::uint8_t> file;
    bool read = false;
    try {
        read = m_reader && m_reader(info.PerformancePath(), kVoicePerfMaxFileBytes, file);
    } catch (...) {
        read = false;
    }
    if (!read)
        return {VoiceLoadStatus::ReadFailed, nullptr};
    auto parsed = ParseVoicePerformance(file);
    if (!parsed.performance || !Matches(info, *parsed.performance))
        return {VoiceLoadStatus::BadPerformance, nullptr};
    file = {}; // Only the parsed performance stays.

    // The line's footprint is reserved before decoding starts, so the limit holds while the
    // decoder runs, not only afterwards. It is what the line will hold: the samples, the
    // parsed performance with its vectors and strings, and the object that carries them.
    const std::uint64_t fixed = ResidentBytes(*parsed.performance) + sizeof(VoiceClipData);
    const std::uint64_t reserved = std::uint64_t{info.frames} * sizeof(float) + fixed;
    {
        const std::lock_guard lock(m_mutex);
        if (!MakeRoom(reserved))
            return {VoiceLoadStatus::OverLimit, nullptr};
        m_stats.resident_bytes += reserved;
        m_stats.peak_resident_bytes = std::max(m_stats.peak_resident_bytes, m_stats.resident_bytes);
    }
    // Whatever leaves this function before the line is in the table, including a throw from
    // the allocator, gives back what was reserved.
    struct Reservation {
        VoicePackStore& store;
        std::uint64_t bytes;
        ~Reservation() {
            if (bytes > 0)
                store.Release(bytes);
        }
    } reservation{*this, reserved};

    auto data = std::make_shared<VoiceClipData>();
    bool decoded = false;
    try {
        decoded = m_decoder && m_decoder(info.AudioPath(), data->clip);
    } catch (...) {
        decoded = false; // One bad file must not take the game down.
    }
    decoded = decoded && data->clip.channels == 1 && data->clip.samples.size() == info.frames &&
              std::ranges::all_of(data->clip.samples, [](float s) { return std::isfinite(s); });
    if (!decoded)
        return {VoiceLoadStatus::DecodeFailed, nullptr};
    // A decoder grows its vector in steps and may leave room it does not use. The line is
    // kept at its real size, and what it really holds is what counts.
    data->clip.samples.shrink_to_fit();
    const std::uint64_t held = data->clip.samples.capacity() * sizeof(float) + fixed;
    if (held > reservation.bytes) {
        const std::lock_guard lock(m_mutex);
        if (!MakeRoom(held - reservation.bytes))
            return {VoiceLoadStatus::OverLimit, nullptr};
        m_stats.resident_bytes += held - reservation.bytes;
        m_stats.peak_resident_bytes = std::max(m_stats.peak_resident_bytes, m_stats.resident_bytes);
        reservation.bytes = held;
    } else if (held < reservation.bytes) {
        Release(reservation.bytes - held);
        reservation.bytes = held;
    }
    // The mixer brings a one-shot recording to its event's level by the recording's loudest
    // 400 ms. A spoken line is leveled as a whole, or a line with one loud word would play
    // quieter than an even one. The store does it, so no caller can forget it.
    MeasureWholeLine(data->clip);
    data->performance = std::move(*parsed.performance);
    data->resident_bytes = static_cast<std::size_t>(held);

    const std::lock_guard lock(m_mutex);
    ++m_stats.loads;
    Entry& entry = m_entries[index];
    entry.data = std::move(data);
    entry.last_use = ++m_clock;
    reservation.bytes = 0; // The entry owns the bytes now.
    return {VoiceLoadStatus::Loaded, entry.data};
}

std::shared_ptr<const VoiceClipData> VoicePackStore::FindResident(std::size_t index) {
    const std::lock_guard lock(m_mutex);
    const auto found = m_entries.find(index);
    if (found == m_entries.end())
        return nullptr;
    found->second.last_use = ++m_clock;
    return found->second.data;
}

} // namespace Luminumbra::Client::Audio
