// The voice pack store under a memory limit, on a synthetic pack of tones that the
// test builds itself. The decoder and the "folder" are in memory.
#include "audio/VoicePackStore.h"

#include "audio/LoudnessMeter.h"
#include "audio/SoundFileDecoder.h"

#include "VoicePackTestSupport.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <string>
#include <thread>
#include <vector>

using namespace Luminumbra::Client::Audio;
using namespace Luminumbra::Client::Audio::Testing;

namespace {

constexpr std::uint32_t kFrames = 40000; // 0.83 s: about 160 kB decoded.
// The longest clip the manifest allows (1000 ms) plus the most a performance can hold.
constexpr std::uint64_t kLeastLimit =
    1000 * 48 * sizeof(float) + kVoicePerfMaxResidentBytes + sizeof(VoiceClipData);
// Three-line eviction tests need a valid manifest whose limit holds exactly three lines:
// 3 * (3 s * 48 kHz * 4 B) > 3 s * 48 kHz * 4 B + kVoicePerfMaxResidentBytes +
// sizeof(VoiceClipData).
constexpr std::uint32_t kLongClipMs = 3000;
constexpr std::uint32_t kLongFrames = kLongClipMs * 48;
constexpr std::uint64_t kLeastLongLimit =
    std::uint64_t{kLongFrames} * sizeof(float) + kVoicePerfMaxResidentBytes + sizeof(VoiceClipData);

SyntheticPack Uniform(std::size_t count, std::uint64_t limit) {
    return SyntheticPack(count, limit, [](std::size_t) { return kFrames; });
}

SyntheticPack UniformLong(std::size_t count, std::uint64_t limit) {
    return SyntheticPack(count, limit, [](std::size_t) { return kLongFrames; }, kLongClipMs);
}

VoicePackManifest CheckedManifest(const SyntheticPack& pack) {
    const auto parsed = ParseVoicePackManifest(pack.manifest_json);
    EXPECT_TRUE(parsed.manifest.has_value()) << parsed.error;
    return parsed.manifest ? *parsed.manifest : VoicePackManifest{};
}

VoicePackStore MakeStore(const SyntheticPack& pack) {
    return VoicePackStore(CheckedManifest(pack), pack.Decoder(), pack.Reader());
}

// What one line of the uniform pack costs the store.
std::uint64_t CostOfOneLine() {
    const SyntheticPack pack = Uniform(1, kLeastLimit);
    VoicePackStore store = MakeStore(pack);
    const auto load = store.Acquire(0);
    EXPECT_EQ(load.status, VoiceLoadStatus::Loaded);
    return store.Stats().resident_bytes;
}

// What one line of the long uniform pack costs the store.
std::uint64_t CostOfOneLongLine() {
    const SyntheticPack pack = UniformLong(1, kLeastLongLimit);
    VoicePackStore store = MakeStore(pack);
    const auto load = store.Acquire(0);
    EXPECT_EQ(load.status, VoiceLoadStatus::Loaded);
    return store.Stats().resident_bytes;
}

std::string Replaced(std::string text, const std::string& from, const std::string& to) {
    const auto at = text.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    if (at != std::string::npos)
        text.replace(at, from.size(), to);
    return text;
}

TEST(VoiceManifest, ReadsALegalPackWithEveryLine) {
    const SyntheticPack pack = Uniform(3, 2 * kLeastLimit);
    const auto parsed = ParseVoicePackManifest(pack.manifest_json);
    if (!parsed.manifest)
        FAIL() << parsed.error;
    EXPECT_EQ(parsed.manifest->clips.size(), 3u);
    EXPECT_EQ(parsed.manifest->resident_limit_bytes, 2 * kLeastLimit);
    EXPECT_EQ(parsed.manifest->clips[1].voice, "vb");
    EXPECT_EQ(parsed.manifest->clips[1].AudioPath(), "lines/l1.flac");
    EXPECT_EQ(parsed.manifest->clips[1].PerformancePath(), "lines/l1.perf");
}

TEST(VoiceManifest, EachBrokenRuleIsRefused) {
    const SyntheticPack pack = Uniform(2, 2 * kLeastLimit);
    const std::string good = pack.manifest_json;
    const struct {
        const char* from;
        const char* to;
        const char* expected;
    } faults[] = {
        {"luminumbra.voice_pack.v1", "luminumbra.voice_pack.v2", "schema"},
        {"\"sample_rate\":48000", "\"sample_rate\":44100", "sample_rate"},
        {"bs1770-4-dual-mono", "bs1770-4-mono", "loudness_meter"},
        {"\"revision\":1", "\"revision\":0", "revision"},
        {"\"id\":\"l1\"", "\"id\":\"l0\"", "twice"},
        {"\"id\":\"l1\"", "\"id\":\"L1\"", "lower-case id"},
        {"\"id\":\"l1\"", "\"id\":\"com3\"", "lower-case id"},
        {"\"id\":\"l1\"", "\"id\":\"nul\"", "lower-case id"},
        {"\"take\":0,\"kind\":\"line\",\"voice\":\"vb\"",
         "\"take\":256,\"kind\":\"line\",\"voice\":\"vb\"",
         "take"},
        {"\"frames\":40000}]", "\"frames\":48001}]", "frames"},
        {"\"max_clip_ms\":1000", "\"max_clip_ms\":60001", "max_clip_ms"},
        {"\"frames\":40000}]", "\"frames\":0}]", "frames"},
        {"\"mask\":null,\"feeling\":\"fe\",\"frames\":40000}]",
         "\"feeling\":\"fe\",\"frames\":40000}]",
         "mask"},
        {"{\"schema\"", "{{\"schema\"", "JSON"},
    };
    for (const auto& fault : faults) {
        SCOPED_TRACE(fault.expected);
        const auto parsed = ParseVoicePackManifest(Replaced(good, fault.from, fault.to));
        EXPECT_FALSE(parsed.manifest.has_value());
        EXPECT_NE(parsed.error.find(fault.expected), std::string::npos) << parsed.error;
    }
}

TEST(VoiceLoudnessConvention, ThePackLoudnessConventionIsTheEngineMonoMeterPlusThreeDecibel) {
    // A 997 Hz sine of amplitude 0.1 has a mean power of 0.005, so the mono meter reads
    // 10 * log10(0.005) - 0.691 + 0.691 (the K-weighting at that frequency) = -23.01 LUFS, and the
    // same samples on two channels (the pack's meter) read -20.00.
    constexpr std::size_t kFrames = 48000;
    std::vector<float> sine(kFrames);
    for (std::size_t i = 0; i < kFrames; ++i)
        sine[i] = 0.1f * std::sin(2.0f * 3.14159265f * 997.0f * static_cast<float>(i) / 48000.0f);
    const auto mono = WindowLoudness(sine, 1, kFrames, kFrames);
    ASSERT_EQ(mono.size(), 1u);
    EXPECT_NEAR(mono.front(), -23.01, 0.05);
    EXPECT_NEAR(PackLufsToEngineMonoLufs(-20.0), mono.front(), 0.05);
}

TEST(VoiceManifest, APackWithoutLinesIsRefused) {
    const auto parsed = ParseVoicePackManifest(Uniform(0, kLeastLimit).manifest_json);
    EXPECT_FALSE(parsed.manifest.has_value());
    EXPECT_NE(parsed.error.find("clips"), std::string::npos) << parsed.error;
}

TEST(VoiceManifest, ALimitThatCannotHoldOneLongestClipIsRefused) {
    const SyntheticPack pack = Uniform(1, kLeastLimit - 1);
    const auto parsed = ParseVoicePackManifest(pack.manifest_json);
    EXPECT_FALSE(parsed.manifest.has_value());
    EXPECT_NE(parsed.error.find("one longest clip"), std::string::npos) << parsed.error;
    EXPECT_TRUE(ParseVoicePackManifest(Uniform(1, kLeastLimit).manifest_json).manifest.has_value());
}

TEST(VoiceManifest, ATextOverTheSizeLimitIsRefusedUnparsed) {
    const auto parsed = ParseVoicePackManifest(std::string(kVoiceManifestMaxBytes + 1, ' '));
    EXPECT_FALSE(parsed.manifest.has_value());
    EXPECT_NE(parsed.error.find("size limit"), std::string::npos);
}

TEST(VoicePackStore, ResidentBytesNeverPassTheLimitWhile200LinesAreRequested) {
    const std::uint64_t limit = 2u << 20;
    const SyntheticPack pack =
        SyntheticPack(200, limit, [](std::size_t i) { return 20000u + 140u * (i % 190u); });
    VoicePackStore store = MakeStore(pack);
    std::uint32_t state = 99;
    for (int request = 0; request < 1000; ++request) {
        state = state * 1664525u + 1013904223u;
        const auto load = store.Acquire((state >> 8) % 200);
        ASSERT_EQ(load.status, VoiceLoadStatus::Loaded);
        EXPECT_LE(store.Stats().resident_bytes, limit);
    }
    const auto stats = store.Stats();
    EXPECT_LE(stats.peak_resident_bytes, limit);
    EXPECT_GT(stats.evictions, 0u);
    EXPECT_LT(stats.resident_clips, 200u);
}

TEST(VoicePackStore, AnEvictedLineReloadsWithTheSameSamplesAndPerformance) {
    const SyntheticPack pack = UniformLong(12, 3 * CostOfOneLongLine() + 1);
    VoicePackStore store = MakeStore(pack);
    std::vector<float> samples;
    VoicePerformance performance;
    {
        const auto first = store.Acquire(0);
        ASSERT_EQ(first.status, VoiceLoadStatus::Loaded);
        samples = first.data->clip.samples;
        performance = first.data->performance;
    }
    for (std::size_t other = 1; other < 12; ++other)
        ASSERT_EQ(store.Acquire(other).status, VoiceLoadStatus::Loaded);
    ASSERT_FALSE(store.IsResident(0));
    const auto again = store.Acquire(0);
    ASSERT_EQ(again.status, VoiceLoadStatus::Loaded);
    EXPECT_EQ(again.data->clip.samples, samples);
    EXPECT_EQ(again.data->performance, performance);
}

TEST(VoicePackStore, TheLeastRecentlyUsedLineIsDroppedFirst) {
    const SyntheticPack pack = UniformLong(5, 3 * CostOfOneLongLine() + 1);
    VoicePackStore store = MakeStore(pack);
    for (const std::size_t index : {0u, 1u, 2u, 0u, 3u})
        ASSERT_EQ(store.Acquire(index).status, VoiceLoadStatus::Loaded);
    EXPECT_TRUE(store.IsResident(0));
    EXPECT_FALSE(store.IsResident(1));
    EXPECT_TRUE(store.IsResident(2));
    EXPECT_TRUE(store.IsResident(3));
}

TEST(VoicePackStore, ALineInUseIsNeverDroppedAndARequestThatCannotFitIsRefused) {
    const SyntheticPack pack = UniformLong(5, 3 * CostOfOneLongLine() + 1);
    VoicePackStore store = MakeStore(pack);
    auto held = std::vector{store.Acquire(0), store.Acquire(1), store.Acquire(2)};
    const auto before = store.Stats();
    const auto refused = store.Acquire(3);
    EXPECT_EQ(refused.status, VoiceLoadStatus::OverLimit);
    EXPECT_EQ(refused.data, nullptr);
    EXPECT_EQ(store.Stats().resident_bytes, before.resident_bytes);
    EXPECT_EQ(store.Stats().evictions, before.evictions);
    for (std::size_t i = 0; i < 3; ++i)
        EXPECT_TRUE(store.IsResident(i));
    held.erase(held.begin());
    EXPECT_EQ(store.Acquire(3).status, VoiceLoadStatus::Loaded);
    EXPECT_FALSE(store.IsResident(0));
    EXPECT_NE(held[0].data, nullptr);
}

TEST(VoicePackStore, APerformanceThatContradictsTheManifestIsRefusedAndLeavesNothing) {
    SyntheticPack pack = Uniform(2, 2 * kLeastLimit);
    VoicePerformance wrong;
    wrong.duration_ms = DurationMsOf(kFrames) + 1; // One millisecond longer than the audio.
    wrong.voice = "va";
    wrong.feeling = "fe";
    wrong.text_key = "speech.l0";
    wrong.caption_end_ms = wrong.duration_ms;
    wrong.channels = {{"c0", {{0, 0}}}};
    pack.files["lines/l0.perf"] = WritePerformanceFile(wrong);
    VoicePackStore store = MakeStore(pack);
    EXPECT_EQ(store.Acquire(0).status, VoiceLoadStatus::BadPerformance);
    EXPECT_EQ(store.Stats().resident_bytes, 0u);
    wrong.duration_ms = DurationMsOf(kFrames);
    wrong.caption_end_ms = wrong.duration_ms;
    wrong.voice = "vb"; // Line 0 is voiced by "va".
    pack.files["lines/l0.perf"] = WritePerformanceFile(wrong);
    VoicePackStore other = MakeStore(pack);
    EXPECT_EQ(other.Acquire(0).status, VoiceLoadStatus::BadPerformance);
}

TEST(VoicePackStore, AMissingOrHostilePerformanceFileIsReportedWithoutDecoding) {
    SyntheticPack pack = Uniform(2, 2 * kLeastLimit);
    pack.files.erase("lines/l0.perf");
    pack.files["lines/l1.perf"] = std::vector<std::uint8_t>(64, 0xFF);
    std::atomic<int> decodes{0};
    auto decoder = pack.Decoder();
    VoicePackStore store(
        pack.Manifest(),
        [&](const std::string& path, SoundClip& clip) {
            ++decodes;
            return decoder(path, clip);
        },
        pack.Reader());
    EXPECT_EQ(store.Acquire(0).status, VoiceLoadStatus::ReadFailed);
    EXPECT_EQ(store.Acquire(1).status, VoiceLoadStatus::BadPerformance);
    EXPECT_EQ(decodes.load(), 0);
}

TEST(VoicePackStore, ADecoderThatFailsThrowsOrReturnsTheWrongLengthLeavesNothingBehind) {
    const SyntheticPack pack = Uniform(2, 2 * kLeastLimit);
    const auto good = pack.Decoder();
    const SoundClipDecoder broken[] = {
        [](const std::string&, SoundClip&) { return false; },
        [](const std::string&, SoundClip&) -> bool { throw 1; },
        [&](const std::string& path, SoundClip& clip) {
            const bool ok = good(path, clip);
            clip.samples.pop_back();
            return ok;
        },
        [&](const std::string& path, SoundClip& clip) {
            const bool ok = good(path, clip);
            clip.channels = 2;
            return ok;
        },
        [&](const std::string& path, SoundClip& clip) {
            const bool ok = good(path, clip);
            clip.samples[5] = std::numeric_limits<float>::quiet_NaN();
            return ok;
        },
    };
    for (const auto& decoder : broken) {
        VoicePackStore store(pack.Manifest(), decoder, pack.Reader());
        EXPECT_EQ(store.Acquire(0).status, VoiceLoadStatus::DecodeFailed);
        EXPECT_EQ(store.Stats().resident_bytes, 0u);
        EXPECT_FALSE(store.IsResident(0));
    }
}

TEST(VoicePackStore, UnknownLinesAreReported) {
    const SyntheticPack pack = Uniform(2, 2 * kLeastLimit);
    VoicePackStore store = MakeStore(pack);
    EXPECT_EQ(store.Acquire(2).status, VoiceLoadStatus::UnknownClip);
    EXPECT_FALSE(store.Find("l9").has_value());
    const auto line = store.Find("l1");
    if (!line)
        FAIL() << "expected the second line in the pack";
    EXPECT_EQ(*line, 1u);
}

TEST(VoicePackStore, EvictUnusedDropsEverythingNobodyHolds) {
    const std::uint64_t one = CostOfOneLongLine();
    const SyntheticPack pack = UniformLong(3, 3 * one + 1);
    VoicePackStore store = MakeStore(pack);
    const auto held = store.Acquire(0);
    ASSERT_EQ(store.Acquire(1).status, VoiceLoadStatus::Loaded);
    ASSERT_EQ(store.Acquire(2).status, VoiceLoadStatus::Loaded);
    EXPECT_EQ(store.EvictUnused(), 2 * one);
    EXPECT_TRUE(store.IsResident(0));
    EXPECT_FALSE(store.IsResident(1));
    EXPECT_EQ(store.Stats().resident_bytes, one);
}

TEST(VoicePackStore, SeveralThreadsRequestingLinesKeepTheLimit) {
    const std::uint64_t limit = 8 * CostOfOneLine();
    const SyntheticPack pack = Uniform(40, limit);
    VoicePackStore store = MakeStore(pack);
    std::atomic<int> failures{0};
    std::atomic<std::uint64_t> highest{0};
    std::vector<std::thread> threads;
    for (std::uint32_t t = 0; t < 4; ++t)
        threads.emplace_back([&, t] {
            std::uint32_t state = 7 + t;
            for (int i = 0; i < 150; ++i) {
                state = state * 1664525u + 1013904223u;
                const auto load = store.Acquire((state >> 8) % 40);
                if (load.status != VoiceLoadStatus::Loaded ||
                    load.data->clip.samples.size() != kFrames)
                    ++failures;
                const std::uint64_t seen = store.Stats().resident_bytes;
                std::uint64_t old = highest.load();
                while (seen > old && !highest.compare_exchange_weak(old, seen)) {}
            }
        });
    for (auto& thread : threads)
        thread.join();
    EXPECT_EQ(failures.load(), 0);
    EXPECT_LE(highest.load(), limit);
    EXPECT_LE(store.Stats().peak_resident_bytes, limit);
}

} // namespace

TEST(VoicePackStore, ALineAlreadyHereIsNotHeldUpByTheDecodeOfAnotherLine) {
    const SyntheticPack pack = UniformLong(2, 4 * CostOfOneLongLine());
    std::promise<void> reached;
    std::promise<void> may_finish;
    auto reached_future = reached.get_future();
    auto may_finish_future = may_finish.get_future().share();
    std::atomic<int> decodes{0};
    SoundClipDecoder inner = pack.Decoder();
    VoicePackStore store(
        CheckedManifest(pack),
        [&](const std::string& path, SoundClip& clip) {
            if (decodes.fetch_add(1) == 1) { // The second line stops here.
                reached.set_value();
                may_finish_future.wait();
            }
            return inner(path, clip);
        },
        pack.Reader());
    ASSERT_EQ(store.Acquire(0).status, VoiceLoadStatus::Loaded);

    auto slow = std::async(std::launch::async, [&] { return store.Acquire(1).status; });
    ASSERT_EQ(reached_future.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    auto quick = std::async(std::launch::async, [&] { return store.Acquire(0).status; });
    const bool answered = quick.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    may_finish.set_value(); // Whatever happened, let the slow decode end.
    EXPECT_TRUE(answered) << "a resident line waited for another line's decode";
    EXPECT_EQ(slow.get(), VoiceLoadStatus::Loaded);
    EXPECT_EQ(quick.get(), VoiceLoadStatus::Loaded);
}

TEST(VoicePackStore, TheLimitCountsWhatALineReallyHoldsNotWhatItsFileSays) {
    const SyntheticPack pack = Uniform(1, kLeastLimit);
    SoundClipDecoder inner = pack.Decoder();
    // A decoder that grows its vector in steps leaves room it does not use.
    VoicePackStore store(
        pack.Manifest(),
        [&](const std::string& path, SoundClip& clip) {
            if (!inner(path, clip))
                return false;
            clip.samples.reserve(clip.samples.size() * 2);
            return true;
        },
        pack.Reader());
    const auto load = store.Acquire(0);
    ASSERT_EQ(load.status, VoiceLoadStatus::Loaded);
    const std::uint64_t really_held =
        load.data->clip.samples.capacity() * sizeof(float) + ResidentBytes(load.data->performance);
    EXPECT_GE(store.Stats().resident_bytes, really_held);
    EXPECT_GE(load.data->resident_bytes, really_held);
    EXPECT_LE(store.Stats().peak_resident_bytes, kLeastLimit);
}

// The stream was written by tools/audio/flac_codec.py (480 samples; sample k is
// (k % 120) * 40 - 2400 + (k / 120) * 90). The engine's own decoder has to read it.
constexpr const char* kPythonFlacHex =
    "664c6143800000221000100000009b00009b0bb800f0000001e039746adf1dca150792f6"
    "7ba052efa600fff870080001df1c14f6a0f6c8143ffe1fffc3fff87fff0fffe1fffc3fff"
    "87fffa004cb004cc8010020040080100200400801002004008001fffc3fff87fff0fffe1"
    "fffc3fff87fffa004cb004cc8010020040080100200400801002004008001fffc3fff87f"
    "ff0fffe1fffc3fff87fffa004cb004cc8010020040080100200400801002004008001fff"
    "c3fff87fff0fffe1fffc3fff87fff0c31b";

std::filesystem::path WriteExportedFlac(const char* name) {
    std::vector<std::uint8_t> bytes;
    const std::string hex = kPythonFlacHex;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    const auto folder = std::filesystem::temp_directory_path() / name;
    std::filesystem::create_directories(folder);
    std::ofstream file(folder / "line.flac", std::ios::binary);
    file.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
    return folder;
}

TEST(VoiceFlac, TheEnginesOwnDecoderReadsAStreamWrittenByTheExportTool) {
    const auto folder = WriteExportedFlac("voice_flac_decoder_test");
    SoundClip clip;
    const bool decoded = MakeSoundFileDecoder((folder / "").string())("line.flac", clip);
    std::filesystem::remove_all(folder);
    ASSERT_TRUE(decoded);
    ASSERT_EQ(clip.channels, 1u);
    ASSERT_EQ(clip.samples.size(), 480u);
    for (std::size_t k = 0; k < 480; ++k) {
        const int expected = static_cast<int>((k % 120) * 40 + (k / 120) * 90) - 2400;
        ASSERT_FLOAT_EQ(clip.samples[k], static_cast<float>(expected) / 32768.0f) << "sample " << k;
    }
}

TEST(VoiceFlac, ADecoderGivenALimitRefusesAFileOneFrameOverItAndNeverGrowsPastIt) {
    const auto folder = WriteExportedFlac("voice_flac_limit_test");
    SoundClip too_long;
    SoundClip exact;
    const bool refused =
        MakeSoundFileDecoder((folder / "").string(), nullptr, 479)("line.flac", too_long);
    const bool read =
        MakeSoundFileDecoder((folder / "").string(), nullptr, 480)("line.flac", exact);
    std::filesystem::remove_all(folder);
    EXPECT_FALSE(refused);
    EXPECT_LE(too_long.samples.size(), 480u); // At most the limit plus the one frame that told it.
    EXPECT_TRUE(read);
    EXPECT_EQ(exact.samples.size(), 480u);
}
