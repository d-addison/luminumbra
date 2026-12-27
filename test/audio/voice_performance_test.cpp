// The binary performance reader: the same bytes as tools/audio/test_voice_perf.py,
// and a refusal for each rule a hostile file can break.
#include "audio/VoicePerformance.h"

#include "VoicePackTestSupport.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

using namespace Luminumbra::Client::Audio;
using namespace Luminumbra::Client::Audio::Testing;

namespace {

// The bytes of tools/audio/test_voice_perf.py GOLDEN_HEX.
constexpr const char* kGoldenHex =
    "4c56504601000000e803000006ff16005a0000000100020003000a000000840300000a000900020002000200030000"
    "00"
    "027661026d6b0266650a7370656563682e6f6e650263300263310273300273310373743004000300000000000000f4"
    "01"
    "0000e803e8030000fa000500010014000000070000000000640000000600ffff64000000c800000007000800000001"
    "00"
    "320000009600000001000200a00000002c0100009cff0000640078ec60f0ff7f";

std::vector<std::uint8_t> Golden() {
    std::vector<std::uint8_t> bytes;
    const std::string text = kGoldenHex;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoi(text.substr(i, 2), nullptr, 16)));
    return bytes;
}

// Offsets into the golden file: header 48, strings 36, channels 22 + 10, then events.
constexpr std::size_t kLevel = 16;
constexpr std::size_t kVoiceIndex = 18;
constexpr std::size_t kCaptionEnd = 30;
constexpr std::size_t kC0KeyCount = 86;
constexpr std::size_t kC0Key1Time = 94;
constexpr std::size_t kC0Key1Value = 98;
constexpr std::size_t kC0Key2Time = 100;
constexpr std::size_t kEvent0Source = 124;
constexpr std::size_t kEvent1End = 132;
constexpr std::size_t kWord1Start = 156;

void Set16(std::vector<std::uint8_t>& bytes, std::size_t at, std::uint32_t value) {
    bytes[at] = static_cast<std::uint8_t>(value);
    bytes[at + 1] = static_cast<std::uint8_t>(value >> 8);
}
void Set32(std::vector<std::uint8_t>& bytes, std::size_t at, std::uint32_t value) {
    Set16(bytes, at, value & 0xFFFF);
    Set16(bytes, at + 2, value >> 16);
}

void ExpectRefused(const std::vector<std::uint8_t>& bytes, const std::string& reason) {
    const auto result = ParseVoicePerformance(bytes);
    EXPECT_FALSE(result.performance.has_value()) << "accepted although: " << reason;
    EXPECT_NE(result.error.find(reason), std::string::npos) << "error was: " << result.error;
}

TEST(VoicePerformance, ReadsEveryFieldOfTheGoldenBytes) {
    const auto result = ParseVoicePerformance(Golden());
    ASSERT_TRUE(result.performance.has_value()) << result.error;
    EXPECT_EQ(*result.performance, GoldenModel());
}

TEST(VoicePerformance, WriterAndReaderAgreeOnTheGoldenBytes) {
    EXPECT_EQ(WritePerformanceFile(GoldenModel()), Golden());
}

TEST(VoicePerformance, ALineWithoutMaskStyleOrContourReadsBack) {
    VoicePerformance model = GoldenModel();
    model.mask.clear();
    model.events = {{5, 6, "s0", ""}};
    model.words.clear();
    model.contour_hop_ms = 0;
    model.pitch_cst.clear();
    model.loudness_cdb.clear();
    const auto result = ParseVoicePerformance(WritePerformanceFile(model));
    ASSERT_TRUE(result.performance.has_value()) << result.error;
    EXPECT_EQ(*result.performance, model);
}

TEST(VoicePerformance, HeaderRulesAreEnforced) {
    auto bytes = Golden();
    bytes[0] = 'X';
    ExpectRefused(bytes, "bad magic");
    bytes = Golden();
    Set16(bytes, 4, 2);
    ExpectRefused(bytes, "unsupported version");
    for (const std::size_t reserved : {std::size_t{6}, std::size_t{17}, std::size_t{46}}) {
        bytes = Golden();
        bytes[reserved] = 1;
        ExpectRefused(bytes, "reserved");
    }
    bytes = Golden();
    Set32(bytes, 8, 0);
    ExpectRefused(bytes, "duration");
    Set32(bytes, 8, kVoicePerfMaxDurationMs + 1);
    ExpectRefused(bytes, "duration");
    bytes = Golden();
    bytes[kLevel] = 101;
    ExpectRefused(bytes, "level");
}

TEST(VoicePerformance, EveryCountOverItsLimitIsRefusedBeforeItIsUsed) {
    const struct {
        std::size_t offset;
        std::uint32_t over;
    } counts[] = {{36, kVoicePerfMaxStrings + 1},
                  {38, kVoicePerfMaxChannels + 1},
                  {40, kVoicePerfMaxEvents + 1},
                  {42, kVoicePerfMaxWords + 1},
                  {44, kVoicePerfMaxContourSamples + 1}};
    for (const auto& count : counts) {
        SCOPED_TRACE(count.offset);
        auto bytes = Golden();
        Set16(bytes, count.offset, count.over);
        ExpectRefused(bytes, "over its limit");
    }
}

TEST(VoicePerformance, AKeyCountThatTheFileCannotHoldIsRefusedWithoutReadingPastTheEnd) {
    auto bytes = Golden();
    Set16(bytes, kC0KeyCount, kVoicePerfMaxKeysPerChannel);
    ExpectRefused(bytes, "ends inside channel keys");
    Set16(bytes, kC0KeyCount, kVoicePerfMaxKeysPerChannel + 1);
    ExpectRefused(bytes, "key count");
    Set16(bytes, kC0KeyCount, 0);
    ExpectRefused(bytes, "key count");
}

TEST(VoicePerformance, EveryTruncationIsRefused) {
    const auto whole = Golden();
    for (std::size_t length = 0; length < whole.size(); ++length) {
        const auto result =
            ParseVoicePerformance(std::span<const std::uint8_t>(whole.data(), length));
        EXPECT_FALSE(result.performance.has_value()) << "accepted " << length << " bytes";
    }
}

TEST(VoicePerformance, BytesAfterTheLastSectionAreRefused) {
    auto bytes = Golden();
    bytes.push_back(0);
    ExpectRefused(bytes, "bytes remain");
}

TEST(VoicePerformance, AFileOverTheSizeLimitIsRefusedUnread) {
    std::vector<std::uint8_t> bytes(kVoicePerfMaxFileBytes + 1, 0);
    ExpectRefused(bytes, "size limit");
}

TEST(VoicePerformance, StringTableRulesAreEnforced) {
    auto bytes = Golden();
    Set16(bytes, kVoiceIndex, 9);
    ExpectRefused(bytes, "outside the table");
    Set16(bytes, kVoiceIndex, 0xFFFF);
    ExpectRefused(bytes, "outside the table");
    bytes = Golden();
    Set16(bytes, kEvent0Source, 3 + 1); // Event 0 now names "c0"; "s0" is left unused.
    ExpectRefused(bytes, "nothing refers");
    bytes = Golden();
    bytes[52] = 'v'; // "mk" becomes "va": the same string twice.
    bytes[53] = 'a';
    ExpectRefused(bytes, "duplicate string");
    bytes = Golden();
    bytes[48 + 1] = 0x80;
    ExpectRefused(bytes, "ASCII");
}

TEST(VoicePerformance, NamesMustBeIdentifiersAndTheTextKeyALocaleKey) {
    VoicePerformance model = GoldenModel();
    model.voice = "1bad";
    ExpectRefused(WritePerformanceFile(model), "voice");
    model = GoldenModel();
    model.channels[1].name = "bad name";
    ExpectRefused(WritePerformanceFile(model), "channel name");
    model = GoldenModel();
    model.text_key = "Speech.one";
    ExpectRefused(WritePerformanceFile(model), "text key");
    model.text_key = "speech..one";
    ExpectRefused(WritePerformanceFile(model), "text key");
}

TEST(VoicePerformance, TimesMustLieInsideTheClipAndInOrder) {
    auto bytes = Golden();
    Set32(bytes, kCaptionEnd, 1001);
    ExpectRefused(bytes, "past the clip end");
    bytes = Golden();
    Set32(bytes, kC0Key2Time, 1001);
    ExpectRefused(bytes, "past the clip end");
    bytes = Golden();
    Set32(bytes, kEvent1End, 1001);
    ExpectRefused(bytes, "past the clip end");
    bytes = Golden();
    Set32(bytes, kEvent1End, 99);
    ExpectRefused(bytes, "ends before it starts");
    bytes = Golden();
    Set32(bytes, kC0Key1Time, 0);
    ExpectRefused(bytes, "must increase");
    bytes = Golden();
    Set32(bytes, kWord1Start, 40);
    ExpectRefused(bytes, "ordered by start");
}

TEST(VoicePerformance, AChannelValueOverOneThousandPermilleIsRefused) {
    auto bytes = Golden();
    Set16(bytes, kC0Key1Value, 1001);
    ExpectRefused(bytes, "over 1000");
}

TEST(VoicePerformance, TheSameChannelTwiceIsRefused) {
    VoicePerformance model = GoldenModel();
    model.channels[1].name = "c0";
    ExpectRefused(WritePerformanceFile(model), "duplicate channel");
}

TEST(VoicePerformance, ContourRulesAreEnforced) {
    VoicePerformance model = GoldenModel();
    model.contour_hop_ms = 0;
    ExpectRefused(WritePerformanceFile(model), "hop");
    model.contour_hop_ms = 1001;
    ExpectRefused(WritePerformanceFile(model), "hop");
    model.contour_hop_ms = 500; // Three samples: the last would sit at 1000 ms, which is allowed...
    EXPECT_TRUE(ParseVoicePerformance(WritePerformanceFile(model)).performance.has_value());
    model.contour_hop_ms = 501; // ...and this one at 1002 ms is not.
    ExpectRefused(WritePerformanceFile(model), "runs past the clip end");
    model = GoldenModel();
    model.pitch_cst.clear();
    model.loudness_cdb.clear();
    ExpectRefused(WritePerformanceFile(model), "no contour samples");
}

TEST(VoicePerformance, DamagedFilesAreRefusedOrReadBackCleanlyAndNeverCrash) {
    std::uint32_t state = 12345;
    const auto next = [&state] {
        state = state * 1664525u + 1013904223u;
        return state >> 8;
    };
    for (int round = 0; round < 3000; ++round) {
        auto bytes = Golden();
        for (std::uint32_t hits = 1 + next() % 4; hits > 0; --hits)
            bytes[next() % bytes.size()] = static_cast<std::uint8_t>(next());
        if (next() % 4 == 0)
            bytes.resize(next() % (bytes.size() + 1));
        const auto result = ParseVoicePerformance(bytes);
        if (result.performance) {
            const auto again = ParseVoicePerformance(WritePerformanceFile(*result.performance));
            ASSERT_TRUE(again.performance.has_value()) << again.error;
            EXPECT_EQ(*again.performance, *result.performance);
        } else {
            EXPECT_FALSE(result.error.empty());
        }
    }
}

} // namespace
