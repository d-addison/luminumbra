#include "audio/VoicePerformance.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <exception>
#include <string>

namespace Luminumbra::Client::Audio {
namespace {

constexpr std::size_t kHeaderBytes = 48;
constexpr std::uint16_t kNoString = 0xFFFF;
constexpr std::array<std::uint8_t, 4> kMagic{'L', 'V', 'P', 'F'};

struct Refusal {
    std::string message;
};

// Reads little-endian values from a span and reports where it ends.
class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> bytes) noexcept
        : m_bytes(bytes) {}

    [[nodiscard]] std::size_t Left() const noexcept {
        return m_bytes.size() - m_position;
    }

    void Need(std::size_t count, const char* what) const {
        if (count > Left())
            throw Refusal{std::string("file ends inside ") + what};
    }
    std::uint8_t U8(const char* what) {
        return static_cast<std::uint8_t>(Read(1, what));
    }
    std::uint16_t U16(const char* what) {
        return static_cast<std::uint16_t>(Read(2, what));
    }
    std::uint32_t U32(const char* what) {
        return static_cast<std::uint32_t>(Read(4, what));
    }
    std::int16_t I16(const char* what) {
        return static_cast<std::int16_t>(U16(what));
    }
    std::string Text(std::size_t count, const char* what) {
        Need(count, what);
        std::string text(reinterpret_cast<const char*>(m_bytes.data() + m_position), count);
        m_position += count;
        return text;
    }

private:
    std::uint32_t Read(std::size_t size, const char* what) {
        Need(size, what);
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < size; ++i)
            value |= static_cast<std::uint32_t>(m_bytes[m_position + i]) << (8 * i);
        m_position += size;
        return value;
    }

    std::span<const std::uint8_t> m_bytes;
    std::size_t m_position = 0;
};

bool IsAlpha(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
bool IsDigit(char c) noexcept {
    return c >= '0' && c <= '9';
}
bool IsLower(char c) noexcept {
    return c >= 'a' && c <= 'z';
}

// ^[A-Za-z][A-Za-z0-9_.-]{0,63}$
bool IsIdentifier(const std::string& text) noexcept {
    if (text.empty() || text.size() > kVoicePerfMaxStringBytes || !IsAlpha(text[0]))
        return false;
    return std::ranges::all_of(
        text, [](char c) { return IsAlpha(c) || IsDigit(c) || c == '_' || c == '.' || c == '-'; });
}

// ^[a-z][a-z0-9_]*(\.[a-z0-9_]+)*$
bool IsTextKey(const std::string& text) noexcept {
    if (text.empty() || text.size() > kVoicePerfMaxStringBytes || !IsLower(text[0]))
        return false;
    bool segment_empty = false;
    for (std::size_t i = 1; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '.') {
            if (segment_empty)
                return false;
            segment_empty = true;
        } else if (IsLower(c) || IsDigit(c) || c == '_') {
            segment_empty = false;
        } else {
            return false;
        }
    }
    return !segment_empty;
}

void CheckSpan(std::uint32_t start, std::uint32_t end, std::uint32_t duration, const char* what) {
    if (start > end)
        throw Refusal{std::string(what) + " ends before it starts"};
    if (end > duration)
        throw Refusal{std::string(what) + " is past the clip end"};
}

VoicePerformance Parse(std::span<const std::uint8_t> bytes) {
    if (bytes.size() > kVoicePerfMaxFileBytes)
        throw Refusal{"file is over the size limit"};
    Reader in(bytes);
    in.Need(kHeaderBytes, "the header");
    if (std::memcmp(bytes.data(), kMagic.data(), kMagic.size()) != 0)
        throw Refusal{"not a performance file (bad magic)"};
    (void)in.Text(4, "the header");
    if (in.U16("the header") != kVoicePerfVersion)
        throw Refusal{"unsupported version"};
    const std::uint16_t flags = in.U16("the header");

    VoicePerformance out;
    out.duration_ms = in.U32("the header");
    out.gain_cdb = in.I16("the header");
    out.distance_dm = in.U16("the header");
    out.level_pct = in.U8("the header");
    const std::uint8_t reserved_a = in.U8("the header");
    const std::uint16_t voice = in.U16("the header");
    const std::uint16_t mask = in.U16("the header");
    const std::uint16_t feeling = in.U16("the header");
    const std::uint16_t text_key = in.U16("the header");
    out.caption_start_ms = in.U32("the header");
    out.caption_end_ms = in.U32("the header");
    out.contour_hop_ms = in.U16("the header");
    const std::uint16_t string_count = in.U16("the header");
    const std::uint16_t channel_count = in.U16("the header");
    const std::uint16_t event_count = in.U16("the header");
    const std::uint16_t word_count = in.U16("the header");
    const std::uint16_t sample_count = in.U16("the header");
    const std::uint16_t reserved_b = in.U16("the header");

    if (flags != 0 || reserved_a != 0 || reserved_b != 0)
        throw Refusal{"reserved header fields must be zero"};
    if (string_count > kVoicePerfMaxStrings || channel_count > kVoicePerfMaxChannels ||
        event_count > kVoicePerfMaxEvents || word_count > kVoicePerfMaxWords ||
        sample_count > kVoicePerfMaxContourSamples)
        throw Refusal{"a count is over its limit"};
    if (out.duration_ms < 1 || out.duration_ms > kVoicePerfMaxDurationMs)
        throw Refusal{"duration is out of range"};
    if (out.level_pct > 100)
        throw Refusal{"level is over 100 percent"};
    CheckSpan(out.caption_start_ms, out.caption_end_ms, out.duration_ms, "the caption");

    std::vector<std::string> table;
    table.reserve(string_count);
    for (std::uint16_t i = 0; i < string_count; ++i) {
        const std::uint8_t length = in.U8("a string");
        if (length < 1 || length > kVoicePerfMaxStringBytes)
            throw Refusal{"string length out of range"};
        std::string text = in.Text(length, "a string");
        if (std::ranges::any_of(text, [](char c) {
                return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E;
            }))
            throw Refusal{"string is not printable ASCII"};
        if (std::ranges::find(table, text) != table.end())
            throw Refusal{"duplicate string in the string table"};
        table.push_back(std::move(text));
    }
    std::vector<bool> used(table.size(), false);
    const auto lookup = [&](std::uint16_t index, bool optional) -> const std::string* {
        if (index == kNoString && optional)
            return nullptr;
        if (index >= table.size())
            throw Refusal{"string index is outside the table"};
        used[index] = true;
        return &table[index];
    };
    const auto identifier = [&](std::uint16_t index, bool optional, const char* what) {
        const std::string* text = lookup(index, optional);
        if (text == nullptr)
            return std::string();
        if (!IsIdentifier(*text))
            throw Refusal{std::string(what) + " is not an identifier"};
        return *text;
    };
    out.voice = identifier(voice, false, "voice");
    out.mask = identifier(mask, true, "mask");
    out.feeling = identifier(feeling, false, "feeling");
    out.text_key = *lookup(text_key, false);
    if (!IsTextKey(out.text_key))
        throw Refusal{"text key is not a lower-case locale key"};

    out.channels.reserve(channel_count);
    for (std::uint16_t i = 0; i < channel_count; ++i) {
        VoicePerfChannel channel;
        channel.name = identifier(in.U16("a channel"), false, "channel name");
        const std::uint16_t key_count = in.U16("a channel");
        if (key_count < 1 || key_count > kVoicePerfMaxKeysPerChannel)
            throw Refusal{"channel key count is out of range"};
        in.Need(static_cast<std::size_t>(key_count) * 6, "channel keys");
        channel.keys.reserve(key_count);
        for (std::uint16_t k = 0; k < key_count; ++k) {
            VoicePerfKey key;
            key.time_ms = in.U32("channel keys");
            key.permille = in.U16("channel keys");
            if (key.permille > kVoicePerfMaxPermille)
                throw Refusal{"channel value is over 1000"};
            if (key.time_ms > out.duration_ms)
                throw Refusal{"channel key is past the clip end"};
            if (!channel.keys.empty() && key.time_ms <= channel.keys.back().time_ms)
                throw Refusal{"channel key times must increase"};
            channel.keys.push_back(key);
        }
        if (std::ranges::any_of(out.channels,
                                [&](const auto& c) { return c.name == channel.name; }))
            throw Refusal{"duplicate channel"};
        out.channels.push_back(std::move(channel));
    }

    in.Need(static_cast<std::size_t>(event_count) * 12, "events");
    out.events.reserve(event_count);
    for (std::uint16_t i = 0; i < event_count; ++i) {
        VoicePerfEvent event;
        event.start_ms = in.U32("events");
        event.end_ms = in.U32("events");
        event.source = identifier(in.U16("events"), false, "event source");
        event.style = identifier(in.U16("events"), true, "event style");
        CheckSpan(event.start_ms, event.end_ms, out.duration_ms, "an event");
        if (!out.events.empty() && event.start_ms < out.events.back().start_ms)
            throw Refusal{"events must be ordered by start time"};
        out.events.push_back(std::move(event));
    }

    in.Need(static_cast<std::size_t>(word_count) * 12, "words");
    out.words.reserve(word_count);
    for (std::uint16_t i = 0; i < word_count; ++i) {
        VoicePerfWord word;
        word.index = in.U16("words");
        word.beat = in.U16("words");
        word.start_ms = in.U32("words");
        word.end_ms = in.U32("words");
        CheckSpan(word.start_ms, word.end_ms, out.duration_ms, "a word");
        if (!out.words.empty() && word.start_ms < out.words.back().start_ms)
            throw Refusal{"words must be ordered by start time"};
        out.words.push_back(word);
    }

    if (sample_count > 0) {
        if (out.contour_hop_ms < 1 || out.contour_hop_ms > 1000)
            throw Refusal{"contour hop must be 1..1000 ms"};
        if (static_cast<std::uint64_t>(sample_count - 1) * out.contour_hop_ms > out.duration_ms)
            throw Refusal{"contour runs past the clip end"};
        in.Need(static_cast<std::size_t>(sample_count) * 4, "the contour");
        out.pitch_cst.reserve(sample_count);
        out.loudness_cdb.reserve(sample_count);
        for (std::uint16_t i = 0; i < sample_count; ++i)
            out.pitch_cst.push_back(in.I16("the contour"));
        for (std::uint16_t i = 0; i < sample_count; ++i)
            out.loudness_cdb.push_back(in.I16("the contour"));
    } else if (out.contour_hop_ms != 0) {
        throw Refusal{"contour hop is set but there are no contour samples"};
    }

    if (in.Left() != 0)
        throw Refusal{"bytes remain after the last section"};
    if (std::ranges::find(used, false) != used.end())
        throw Refusal{"the string table holds a string nothing refers to"};
    return out;
}

} // namespace

VoicePerformanceParse ParseVoicePerformance(std::span<const std::uint8_t> bytes) {
    VoicePerformanceParse result;
    try {
        result.performance = Parse(bytes);
    } catch (const Refusal& refusal) {
        result.error = refusal.message;
    } catch (const std::exception&) {
        result.error = "out of memory while reading";
    }
    return result;
}

std::size_t ResidentBytes(const VoicePerformance& performance) noexcept {
    // A string is counted at its capacity plus one, even when it sits inside the object: a
    // little too much is safe, too little would break the limit.
    const auto text = [](const std::string& value) {
        return value.capacity() + 1;
    };
    std::size_t bytes = sizeof(VoicePerformance) + text(performance.voice) +
                        text(performance.mask) + text(performance.feeling) +
                        text(performance.text_key);
    bytes += performance.channels.capacity() * sizeof(VoicePerfChannel);
    for (const VoicePerfChannel& channel : performance.channels)
        bytes += text(channel.name) + channel.keys.capacity() * sizeof(VoicePerfKey);
    bytes += performance.events.capacity() * sizeof(VoicePerfEvent);
    for (const VoicePerfEvent& event : performance.events)
        bytes += text(event.source) + text(event.style);
    bytes += performance.words.capacity() * sizeof(VoicePerfWord);
    bytes += (performance.pitch_cst.capacity() + performance.loudness_cdb.capacity()) *
             sizeof(std::int16_t);
    return bytes;
}

} // namespace Luminumbra::Client::Audio
