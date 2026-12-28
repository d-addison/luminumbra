// Speech through the sound engine, on a synthetic pack of tones that the tests build
// themselves: a lent recording is heard at the engine's level, the playback clock follows the
// audio, and a spoken line reaches the game as channel values, events and caption words.
#include "audio/SpeechClock.h"
#include "audio/SpeechPlayback.h"
#include "audio/SpeechSound.h"
#include "audio/VoiceMaskFilter.h"

#include "audio/LoudnessMeter.h"
#include "audio/OfflineSoundRender.h"
#include "audio/SoundMixer.h"

#include "VoicePackTestSupport.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace Luminumbra::Client::Audio;
using namespace Luminumbra::Client::Audio::Testing;
using Json = nlohmann::json;

namespace {

constexpr double kBlockSeconds = static_cast<double>(kMixBlockFrames) / kMixSampleRate;

bool DecodeBase(const std::string& path, SoundClip& clip) {
    if (path != "tone_440")
        return false;
    clip.channels = 1;
    clip.samples.assign(48'000, 0.1f);
    return true;
}

SoundClip Tone(std::size_t frames, float amplitude, double hz = 400.0) {
    SoundClip clip;
    clip.channels = 1;
    clip.samples.resize(frames);
    for (std::size_t i = 0; i < frames; ++i)
        clip.samples[i] =
            amplitude * static_cast<float>(std::sin(2.0 * std::numbers::pi * hz *
                                                    static_cast<double>(i) / kMixSampleRate));
    MeasureWholeLine(clip);
    return clip;
}

SoundLibrary BaseLibrary() {
    const Json events = {{"base", {{"role", "impact"}, {"layers", {{{"clips", {"tone_440"}}}}}}}};
    return SoundLibrary::Parse(
        Json{{"schema", "luminumbra.sound_events.v1"}, {"events", events}}.dump());
}

// A mixer with the speech slots and no recording to decode for them.
struct Rig {
    std::unique_ptr<SoundMixer> mixer;
    SpeechSlots slots{};
};

Rig MakeRig() {
    SoundMixerConfig config;
    config.library = WithSpeechSlots(BaseLibrary());
    config.decoder = DecodeBase;
    config.telemetry = true;
    Rig rig;
    rig.mixer = std::make_unique<SoundMixer>(std::move(config));
    rig.mixer->Clips().Wait();
    const auto slots = FindSpeechSlots(rig.mixer->Library());
    EXPECT_TRUE(slots.has_value());
    if (slots)
        rig.slots = *slots;
    return rig;
}

// Loudness of a rendering that holds one line and silence, as the line's own mean power:
// the K-weighted energy of everything rendered divided by the line's frames. By hand, a line
// at level L (LUFS) renders at L. Not the integrated loudness: its 400 ms windows would
// average in the part-silent windows at the edges of a short line.
double LineLoudness(const std::vector<float>& stereo, std::size_t line_frames) {
    const std::size_t frames = stereo.size() / 2;
    const auto whole = WindowLoudness(stereo, 2, frames, frames); // Energy / all frames.
    EXPECT_EQ(whole.size(), 1u);
    if (whole.empty())
        return kSilenceLufs;
    return whole.front() +
           10.0 * std::log10(static_cast<double>(frames) / static_cast<double>(line_frames));
}

SoundRequest Request(const SpeechSlot& slot, float gain_db = 0.0f) {
    SoundRequest request;
    request.event = slot.event;
    request.state.gain_db = gain_db;
    return request;
}

} // namespace

TEST(SpeechSound, ALentRecordingIsNeverDecodedAndIsHeardOnlyWhileLent) {
    Rig rig = MakeRig();
    SoundClipStore& clips = rig.mixer->Clips();
    EXPECT_TRUE(SoundClipStore::IsLentPath("lent:anything"));
    EXPECT_FALSE(SoundClipStore::IsLentPath("tone_440"));
    EXPECT_EQ(clips.Get(rig.slots[0].clip), nullptr);

    SoundClip tone = Tone(24'000, 0.3f);
    clips.Lend(rig.slots[0].clip, &tone);
    EXPECT_EQ(clips.Get(rig.slots[0].clip), &tone);
    EXPECT_TRUE(rig.mixer->Play(Request(rig.slots[0])));

    clips.Recall(rig.slots[0].clip);
    EXPECT_EQ(clips.Get(rig.slots[0].clip), nullptr);
    const auto not_loaded = rig.mixer->Counters().not_loaded;
    EXPECT_FALSE(rig.mixer->Play(Request(rig.slots[1])));
    EXPECT_EQ(rig.mixer->Counters().not_loaded, not_loaded + 1);
}

TEST(SoundLibrary, ExtendedKeepsTheBaseAndRefusesNamesAndClipsThatDoNotFit) {
    const SoundLibrary base = BaseLibrary();
    const SoundLibrary extended = WithSpeechSlots(base);
    EXPECT_EQ(extended.Events().size(), base.Events().size() + kSpeechSlots);
    ASSERT_TRUE(extended.Find("base").has_value());
    EXPECT_EQ(extended.ClipPaths().size(), base.ClipPaths().size() + kSpeechSlots);
    EXPECT_THROW((void)WithSpeechSlots(extended), std::invalid_argument); // Names taken.

    SoundEvent event;
    event.name = "extra";
    SoundLayer layer;
    layer.clips.push_back(7); // No such recording.
    event.layers.push_back(layer);
    EXPECT_THROW((void)SoundLibrary::Extended(base, {event}, {}), std::invalid_argument);
}

TEST(SpeechSound, ALineRendersAtTheDialogueLevelPlusItsGain) {
    const double level = DefaultRoleMix(SoundRole::Voice).level_lufs;
    for (const float gain_db : {0.0f, -6.0f}) {
        Rig rig = MakeRig();
        SoundClip line = Tone(48'000, 0.3f);
        rig.mixer->Clips().Lend(rig.slots[0].clip, &line);
        const auto out = RenderOffline(*rig.mixer, 1.6, [&](double t) {
            if (t == 0.0) {
                EXPECT_TRUE(rig.mixer->Play(Request(rig.slots[0], gain_db)));
            }
        });
        EXPECT_NEAR(LineLoudness(out, 48'000), level + gain_db, 0.5) << "gain " << gain_db;
    }
}

TEST(SpeechSound, TwoSlotsPlayTwoLinesAtOnce) {
    Rig rig = MakeRig();
    SoundClip a = Tone(24'000, 0.3f);
    SoundClip b = Tone(24'000, 0.3f);
    rig.mixer->Clips().Lend(rig.slots[0].clip, &a);
    rig.mixer->Clips().Lend(rig.slots[1].clip, &b);
    EXPECT_TRUE(rig.mixer->Play(Request(rig.slots[0])));
    EXPECT_TRUE(rig.mixer->Play(Request(rig.slots[1])));
    rig.mixer->Update(0.0f);
    rig.mixer->Update(0.01f);
    EXPECT_EQ(rig.mixer->PlayingCount(), 2u);
}

TEST(SoundMixer, PlayClockFollowsTheAudioPositionNotTheFrameTime) {
    Rig rig = MakeRig();
    SoundClip line = Tone(96'000, 0.3f); // 2 s.
    rig.mixer->Clips().Lend(rig.slots[0].clip, &line);
    constexpr double kPlayedAt = 0.1;
    SoundHandle handle;
    double previous = 0.0;
    bool saw_audio_clock = false;
    bool ended = false;
    (void)RenderOffline(*rig.mixer, 3.0, [&](double t) {
        if (!handle && t >= kPlayedAt) {
            handle = rig.mixer->Play(Request(rig.slots[0]));
            EXPECT_TRUE(handle);
            return;
        }
        if (!handle)
            return;
        const auto clock = rig.mixer->PlayClock(handle);
        if (!clock) {
            ended = true;
            return;
        }
        EXPECT_GE(clock->seconds, previous);
        previous = clock->seconds;
        if (t - kPlayedAt > 0.1 && t - kPlayedAt < 1.9) {
            // The mixer renders a spatial sound from its second update: up to a few blocks late.
            EXPECT_TRUE(clock->from_audio);
            EXPECT_NEAR(clock->seconds, t - kPlayedAt, 4 * kBlockSeconds);
            saw_audio_clock = saw_audio_clock || clock->from_audio;
        }
    });
    EXPECT_TRUE(saw_audio_clock);
    EXPECT_TRUE(ended);
}

TEST(SoundMixer, ARecalledRecordingIsFreedByAudioBlocksNotByTimeOrUpdates) {
    Rig rig = MakeRig();
    auto line = std::make_shared<SoundClip>(Tone(48'000, 0.3f));
    const std::weak_ptr<const SoundClip> watcher = line;
    rig.mixer->LendClip(rig.slots[0].clip, std::move(line));
    ASSERT_TRUE(rig.mixer->Play(Request(rig.slots[0])));
    std::vector<float> block(2 * kMixBlockFrames);
    rig.mixer->Update(0.01f);
    rig.mixer->Update(0.01f);
    rig.mixer->MixInto(block); // The audio thread now holds a pointer to the clip.
    ASSERT_EQ(rig.mixer->AudioBlocks(), 1u);

    rig.mixer->RecallClip(rig.slots[0].clip);
    EXPECT_EQ(rig.mixer->RetiredClips(), 1u);
    // The device stands still while the game goes on for ten seconds of updates.
    for (int i = 0; i < 100; ++i)
        rig.mixer->Update(0.1f);
    EXPECT_FALSE(watcher.expired());
    EXPECT_EQ(rig.mixer->RetiredClips(), 1u);

    // Blocks, but fewer than the audio thread needs to be past the clip.
    for (std::uint64_t i = 1; i < SoundMixer::kRetireBlocks; ++i)
        rig.mixer->MixInto(block);
    rig.mixer->Update(0.01f);
    EXPECT_FALSE(watcher.expired());

    rig.mixer->MixInto(block);
    rig.mixer->MixInto(block);
    rig.mixer->Update(0.01f);
    EXPECT_TRUE(watcher.expired());
    EXPECT_EQ(rig.mixer->RetiredClips(), 0u);
}

TEST(SpeechClock, EveryValueAtEveryTwentyMsStepMatchesTheFile) {
    const VoicePerformance perf = GoldenModel();
    SpeechClock clock(perf);
    // An independent reading of the first channel's three keys: 0 at 0, 1000 at 500, 250 at 1000.
    const auto expected = [](int ms) {
        return ms <= 500 ? ms / 500.0 : 1.0 - 0.75 * (ms - 500) / 500.0;
    };
    std::vector<int> started_at(perf.events.size(), -1);
    bool caption_started_seen = false;
    for (int ms = 0; ms <= 1000; ms += 20) {
        const SpeechFrame frame = clock.Advance(ms / 1000.0);
        ASSERT_EQ(frame.channels.size(), 2u);
        EXPECT_NEAR(frame.channels[0], expected(ms), 1e-6) << ms << " ms";
        EXPECT_NEAR(frame.channels[1], 0.007, 1e-6) << ms << " ms"; // One key: held throughout.
        const auto revealed = static_cast<std::uint32_t>(
            (ms >= 50 ? 1 : 0) + (ms >= 160 ? 1 : 0)); // Word starts: 50 and 160.
        EXPECT_EQ(frame.words_revealed, revealed) << ms << " ms";
        EXPECT_EQ(frame.caption_visible, ms >= 10 && ms < 900) << ms << " ms";
        EXPECT_EQ(frame.finished, ms >= 1000) << ms << " ms";
        for (const std::uint32_t event : frame.events_started) {
            ASSERT_LT(event, started_at.size());
            EXPECT_EQ(started_at[event], -1) << "event " << event << " twice";
            started_at[event] = ms;
        }
        if (frame.caption_started) {
            EXPECT_FALSE(caption_started_seen) << "caption started twice";
            caption_started_seen = true;
            EXPECT_EQ(ms, 20); // The first step at or after caption_start_ms (10).
        }
    }
    EXPECT_EQ(started_at[0], 0);   // Starts at 0.
    EXPECT_EQ(started_at[1], 100); // Starts at 100.
    EXPECT_TRUE(caption_started_seen);
}

TEST(SpeechClock, AReportedPositionNeverGoesBackAndAnUnusableOneIsIgnored) {
    const VoicePerformance perf = GoldenModel();
    SpeechClock clock(perf);
    EXPECT_DOUBLE_EQ(clock.Advance(0.5).position_s, 0.5);
    EXPECT_DOUBLE_EQ(clock.Advance(0.3).position_s, 0.5);
    EXPECT_DOUBLE_EQ(clock.Advance(std::nan("")).position_s, 0.5);
    EXPECT_DOUBLE_EQ(clock.Advance(-1.0).position_s, 0.5);
}

namespace {

// Two tone lines of half a second. The first one carries words, an event, a caption window
// and a gain of -6 dB, so what the playback reports can be compared with what the file says.
SyntheticPack MakePack() {
    SyntheticPack pack(2, 4'000'000, [](std::size_t) { return 24'000u; });
    VoicePerformance perf;
    perf.duration_ms = DurationMsOf(24'000);
    perf.gain_cdb = -600;
    perf.voice = "va";
    perf.feeling = "fe";
    perf.text_key = "speech.l0";
    perf.caption_start_ms = 20;
    perf.caption_end_ms = 480;
    perf.channels = {{"c0", {{0, 0}, {perf.duration_ms, 1000}}}};
    perf.events = {{100, 200, "s0", ""}};
    perf.words = {{0, 1, 60, 200}, {1, 2, 220, 480}};
    pack.files["lines/l0.perf"] = WritePerformanceFile(perf);
    return pack;
}

VoiceCaptionTable Captions() {
    return {{{"speech.l0", "aa bb"}, {"speech.l1", "cc dd"}}};
}

std::size_t ClipIndex(const VoicePackStore& store, std::string_view id) {
    const auto clip = store.Find(id);
    if (!clip)
        throw std::runtime_error("Missing voice clip " + std::string(id));
    return *clip;
}

struct Heard {
    std::vector<SpeechLineFrame> frames;
    std::vector<SpeechCaption> captions;
    std::vector<float> audio;
};

} // namespace

class SpeechPlaybackTest : public ::testing::Test {
protected:
    SpeechPlaybackTest()
        : pack(MakePack())
        , store(pack.Manifest(), pack.Decoder(), pack.Reader())
        , rig(MakeRig())
        , playback(*rig.mixer, store, rig.slots, Captions(), SpeechConfig{.worker = false}) {}

    // `act` runs before each update with the time in seconds.
    template<class Act>
    Heard Run(double seconds, Act act) {
        Heard heard;
        heard.audio = RenderOffline(*rig.mixer, seconds, [&](double t) {
            act(t);
            SpeechUpdate update = playback.Update(static_cast<float>(kBlockSeconds));
            for (auto& line : update.lines) {
                line.performance = nullptr; // Only valid until the next update.
                heard.frames.push_back(std::move(line));
            }
            for (auto& caption : update.captions)
                heard.captions.push_back(std::move(caption));
        });
        return heard;
    }

    SyntheticPack pack;
    VoicePackStore store;
    Rig rig;
    SpeechPlayback playback;
};

TEST_F(SpeechPlaybackTest, ASaidLineIsHeardAtItsLevelCaptionedAndEndsOnceAtItsEnd) {
    const Heard heard = Run(1.5, [&](double t) {
        if (t == 0.0) {
            EXPECT_TRUE(playback.Say({.clip = ClipIndex(store, "l0"), .speaker = 1}));
        }
    });
    const double level = DefaultRoleMix(SoundRole::Voice).level_lufs - 6.0; // The file's gain.
    EXPECT_NEAR(LineLoudness(heard.audio, 24'000), level, 0.5);

    ASSERT_EQ(heard.captions.size(), 1u);
    EXPECT_EQ(heard.captions[0].text, "aa bb");
    EXPECT_EQ(heard.captions[0].start_ms, 20u);
    EXPECT_EQ(heard.captions[0].end_ms, 480u);
    // Reveal times of the words, counted from the start of the caption.
    EXPECT_EQ(heard.captions[0].word_ms, (std::vector<std::uint32_t>{40, 200}));

    std::size_t finished = 0;
    std::size_t events = 0;
    double previous = 0.0;
    for (const SpeechLineFrame& line : heard.frames) {
        EXPECT_EQ(line.speaker, 1u);
        EXPECT_GE(line.frame.position_s, previous);
        previous = line.frame.position_s;
        events += line.frame.events_started.size();
        if (line.frame.finished) {
            ++finished;
            EXPECT_NEAR(line.frame.position_s, 0.5, 0.001);
            EXPECT_EQ(line.frame.words_revealed, 2u);
            EXPECT_NEAR(line.frame.channels[0], 1.0, 1e-6);
        }
    }
    EXPECT_EQ(finished, 1u);
    EXPECT_EQ(events, 1u);
    EXPECT_TRUE(heard.frames.back().frame.finished);

    const SpeechCounters counters = playback.Counters();
    EXPECT_EQ(counters.started, 1u);
    EXPECT_EQ(counters.finished, 1u);
}

TEST_F(SpeechPlaybackTest, ANewLineOfTheSameSpeakerEndsTheEarlierOneWhereItWas) {
    std::size_t most_at_once = 0;
    const Heard heard = Run(1.5, [&](double t) {
        if (t == 0.0) {
            EXPECT_TRUE(playback.Say({.clip = ClipIndex(store, "l0"), .speaker = 1}));
        }
        if (std::abs(t - 0.2) < 1e-9) {
            EXPECT_TRUE(playback.Say({.clip = ClipIndex(store, "l1"), .speaker = 1}));
        }
        most_at_once = std::max(most_at_once, playback.PlayingCount());
    });
    EXPECT_EQ(most_at_once, 1u);
    EXPECT_EQ(playback.Counters().started, 2u);
    EXPECT_EQ(playback.Counters().finished, 2u);
    // The first line (id 1) was cut short, well before its half second.
    for (const SpeechLineFrame& line : heard.frames) {
        if (line.line == 1 && line.frame.finished) {
            EXPECT_LT(line.frame.position_s, 0.35);
        }
    }
}

TEST_F(SpeechPlaybackTest, ALineTakenAwayMidwayEndsInterruptedAndFiresNothingMore) {
    const Heard heard = Run(1.0, [&](double t) {
        if (t == 0.0) {
            EXPECT_TRUE(
                playback.Say({.clip = ClipIndex(store, "l0"), .speaker = 1, .event_id = 77}));
        }
        if (std::abs(t - 0.04) < 1e-9)
            rig.mixer->Reject(77); // The mixer fades it out in 80 ms; the file runs to 500 ms.
    });
    std::size_t finished = 0;
    for (const SpeechLineFrame& line : heard.frames) {
        if (!line.frame.finished)
            continue;
        ++finished;
        EXPECT_TRUE(line.interrupted);
        EXPECT_LT(line.frame.position_s, 0.2);
        EXPECT_LT(line.frame.words_revealed, 2u); // The second word starts at 220 ms.
        EXPECT_LT(line.frame.channels[0], 0.5);   // Not the file's last value.
        EXPECT_TRUE(line.frame.events_started.empty());
    }
    EXPECT_EQ(finished, 1u);
    EXPECT_EQ(playback.Counters().interrupted, 1u);
}

TEST_F(SpeechPlaybackTest, ACaptionWhoseFirstCrossingIsInTheLastFrameIsNotLost) {
    // One update starts the line, then none while it plays out: the next one is a long hitch.
    (void)RenderOffline(*rig.mixer, 1.5, [&](double t) {
        if (t == 0.0) {
            EXPECT_TRUE(playback.Say({.clip = ClipIndex(store, "l0"), .speaker = 1}));
            (void)playback.Update(static_cast<float>(kBlockSeconds));
        }
    });
    const SpeechUpdate update = playback.Update(1.5f);
    ASSERT_EQ(update.lines.size(), 1u);
    EXPECT_TRUE(update.lines[0].frame.finished);
    EXPECT_FALSE(update.lines[0].interrupted); // A hitch as long as the line is not a cut.
    ASSERT_EQ(update.captions.size(), 1u);
    EXPECT_EQ(update.captions[0].text, "aa bb");
}

TEST(SpeechLifetime,
     AStalledDeviceKeepsEveryLineTheAudioThreadCouldReadAlsoAfterThePlaybackIsGone) {
    SyntheticPack pack = MakePack();
    VoicePackStore store(pack.Manifest(), pack.Decoder(), pack.Reader());
    Rig rig = MakeRig();
    {
        SpeechPlayback playback(
            *rig.mixer, store, rig.slots, Captions(), SpeechConfig{.worker = false});
        ASSERT_TRUE(playback.Say({.clip = ClipIndex(store, "l0"), .speaker = 1}));
        ASSERT_TRUE(playback.Say({.clip = ClipIndex(store, "l1"), .speaker = 2}));
        for (int i = 0; i < 3; ++i) {
            (void)playback.Update(0.01f);
            rig.mixer->Update(0.01f);
        }
        ASSERT_EQ(playback.PlayingCount(), 2u);
    } // Gone with two lines playing, and not one block was ever rendered.
    EXPECT_EQ(rig.mixer->AudioBlocks(), 0u);
    EXPECT_EQ(rig.mixer->RetiredClips(), 2u);
    EXPECT_EQ(store.EvictUnused(), 0u); // Both lines are still held.
    EXPECT_EQ(store.Stats().resident_clips, 2u);

    for (int i = 0; i < 100; ++i) // Ten seconds of game with a device that does not run.
        rig.mixer->Update(0.1f);
    EXPECT_EQ(rig.mixer->RetiredClips(), 2u);
    EXPECT_EQ(store.EvictUnused(), 0u);

    std::vector<float> blocks(2 * kMixBlockFrames * (SoundMixer::kRetireBlocks + 2));
    rig.mixer->MixInto(blocks); // The device wakes up.
    rig.mixer->Update(0.01f);
    EXPECT_EQ(rig.mixer->RetiredClips(), 0u);
    EXPECT_GT(store.EvictUnused(), 0u); // Nobody holds them now.
    EXPECT_EQ(store.Stats().resident_clips, 0u);
}

TEST_F(SpeechPlaybackTest, AFullQueueRefusesAndCountsAndAnUnknownLineNeverPlays) {
    for (std::size_t i = 0; i < 16; ++i)
        EXPECT_TRUE(playback.Say({.clip = 0, .speaker = i}));
    EXPECT_FALSE(playback.Say({.clip = 0, .speaker = 99}));
    EXPECT_EQ(playback.Counters().dropped_queue_full, 1u);
    (void)Run(0.1, [](double) {});
    EXPECT_EQ(playback.Counters().started, 8u); // Eight slots; the rest found none free.
    EXPECT_EQ(playback.Counters().no_free_slot, 8u);

    EXPECT_TRUE(playback.Say({.clip = 99, .speaker = 50}));
    (void)Run(0.05, [](double) {});
    EXPECT_EQ(playback.Counters().load_failed, 1u);
}

TEST(SpeechCaptions, OnlyTheRightLocaleWithinTheLimitsIsAccepted) {
    const auto text =
        [](const std::string& schema, const std::string& locale, const Json& strings) {
            return Json{{"schema", schema}, {"locale", locale}, {"strings", strings}}.dump();
        };
    const auto parsed =
        ParseVoiceCaptions(text("luminumbra.locale.v1", "xx", {{"k", "aa bb"}}), "xx");
    if (!parsed)
        FAIL() << "Expected valid captions";
    EXPECT_EQ(parsed->strings.at("k"), "aa bb");
    EXPECT_FALSE(ParseVoiceCaptions(text("luminumbra.locale.v1", "yy", {{"k", "a"}}), "xx"));
    EXPECT_FALSE(ParseVoiceCaptions(text("other.v1", "xx", {{"k", "a"}}), "xx"));
    EXPECT_FALSE(ParseVoiceCaptions(text("luminumbra.locale.v1", "xx", {{"k", ""}}), "xx"));
    EXPECT_FALSE(ParseVoiceCaptions(
        text("luminumbra.locale.v1", "xx", {{"k", std::string(241, 'a')}}), "xx"));
    EXPECT_FALSE(ParseVoiceCaptions("not json", "xx"));
}

// ---- Mask runtime filter: the numbers of a VoiceMaskFilter reach the audio as stated.

namespace {

// Renders one line on slot 0 with `filter` (none: as it is) and returns the stereo output.
std::vector<float>
RenderFiltered(std::size_t frames, double tone_hz, const VoiceMaskFilter* filter, double seconds) {
    Rig rig = MakeRig();
    SoundClip line = Tone(frames, 0.3f, tone_hz);
    rig.mixer->Clips().Lend(rig.slots[0].clip, &line);
    return RenderOffline(*rig.mixer, seconds, [&](double t) {
        if (t == 0.0) {
            SoundRequest request = Request(rig.slots[0]);
            if (filter)
                ApplyVoiceMaskFilter(*filter, request.state);
            EXPECT_TRUE(rig.mixer->Play(request));
        }
    });
}

// Root mean square of both channels between two times.
double RmsBetween(const std::vector<float>& stereo, double from_s, double to_s) {
    const auto first = static_cast<std::size_t>(from_s * kMixSampleRate) * 2;
    const auto last = std::min(stereo.size(), static_cast<std::size_t>(to_s * kMixSampleRate) * 2);
    double sum = 0.0;
    for (std::size_t i = first; i < last; ++i)
        sum += static_cast<double>(stereo[i]) * stereo[i];
    return std::sqrt(sum / static_cast<double>(last - first));
}

double Db(double ratio) {
    return 20.0 * std::log10(ratio);
}

} // namespace

TEST(VoiceMaskFilterAudio, ARatioBelowOnePlaysTheLineSlowerAndOnePlaysItAsRecorded) {
    // A 0.5 s line; between 0.7 s and 0.9 s only a line played at half speed is still sounding.
    const auto as_recorded = RenderFiltered(24'000, 400.0, nullptr, 1.2);
    const VoiceMaskFilter slow{0.5f, kOpenLowpassHz, 0.0f};
    const auto slowed = RenderFiltered(24'000, 400.0, &slow, 1.2);
    EXPECT_LT(RmsBetween(as_recorded, 0.7, 0.9), 1e-4);
    EXPECT_GT(RmsBetween(slowed, 0.7, 0.9), 1e-2);
}

TEST(VoiceMaskFilterAudio, TheGainOffsetMovesTheLevelByExactlyThatMuch) {
    const auto plain = RenderFiltered(48'000, 400.0, nullptr, 1.0);
    const VoiceMaskFilter quieter{1.0f, kOpenLowpassHz, -6.0f};
    const auto filtered = RenderFiltered(48'000, 400.0, &quieter, 1.0);
    EXPECT_NEAR(Db(RmsBetween(filtered, 0.2, 0.8) / RmsBetween(plain, 0.2, 0.8)), -6.0, 0.2);
}

TEST(VoiceMaskFilterAudio, TheCutoffIsTheEnginesOnePoleLowPassAtThatFrequency) {
    constexpr double kToneHz = 4'000.0;
    constexpr double kCutoffHz = 1'000.0;
    const auto plain = RenderFiltered(48'000, kToneHz, nullptr, 1.0);
    const VoiceMaskFilter dark{1.0f, static_cast<float>(kCutoffHz), 0.0f};
    const auto filtered = RenderFiltered(48'000, kToneHz, &dark, 1.0);
    // |H|^2 of y += a (x - y), a = 1 - exp(-2 pi fc / fs), by hand.
    const double keep = std::exp(-2.0 * std::numbers::pi * kCutoffHz / kMixSampleRate);
    const double omega = 2.0 * std::numbers::pi * kToneHz / kMixSampleRate;
    const double power =
        (1.0 - keep) * (1.0 - keep) / (1.0 - 2.0 * keep * std::cos(omega) + keep * keep);
    EXPECT_NEAR(Db(RmsBetween(filtered, 0.2, 0.8) / RmsBetween(plain, 0.2, 0.8)),
                10.0 * std::log10(power),
                0.5);
}

TEST(VoiceMaskFilterAudio, CoverChoosesTheCutoffOfTheSlotsLowPassCurveExactlyAndZeroIsOpen) {
    const SoundLibrary library = WithSpeechSlots(BaseLibrary());
    const auto slots = FindSpeechSlots(library);
    if (!slots)
        FAIL() << "Expected speech slots";
    const SoundCurve& curve = library.Events()[(*slots)[0].event]
                                  .layers[0]
                                  .modulation[static_cast<std::size_t>(SoundParameter::Cover)]
                                  .lowpass_hz;
    EXPECT_EQ(curve.At(0.0f, 0.0f), kOpenLowpassHz);
    for (const float hz : {200.0f, 1'000.0f, 2'500.0f, 8'000.0f, 19'999.0f})
        EXPECT_NEAR(curve.At(CoverForLowpassHz(hz), 0.0f), hz, 0.5f) << hz;
    EXPECT_EQ(CoverForLowpassHz(kOpenLowpassHz), 0.0f);
    EXPECT_EQ(CoverForLowpassHz(kOpenLowpassHz + 1'000.0f),
              0.0f);                          // Clamped: never a negative cover.
    EXPECT_EQ(CoverForLowpassHz(1.0f), 1.0f); // Clamped: never past full cover.
}

TEST(VoiceMaskFilterAudio, TheFilterMultipliesPitchAndAddsGainOnTheRequestAndLeavesTheRestAlone) {
    SoundState state;
    state.position = {1.0f, 2.0f, 3.0f};
    state.gain_db = -2.0f;
    state.pitch = 1.1f;
    ApplyVoiceMaskFilter({0.9f, 3'000.0f, -4.0f}, state);
    EXPECT_NEAR(state.pitch, 0.99f, 1e-6f);
    EXPECT_NEAR(state.gain_db, -6.0f, 1e-6f);
    EXPECT_GT(state.parameters[static_cast<std::size_t>(SoundParameter::Cover)], 0.0f);
    EXPECT_EQ(state.parameters[static_cast<std::size_t>(SoundParameter::Intensity)], 1.0f);
    EXPECT_EQ(state.position.z, 3.0f);
}

TEST(VoiceMaskFilterAudio,
     ACoverAlreadyOnTheRequestIsKeptWhenItIsTheLowerCutoffAndTheMaskWinsOtherwise) {
    constexpr auto kCover = static_cast<std::size_t>(SoundParameter::Cover);
    const float mask_cover = CoverForLowpassHz(3'000.0f);
    SoundState muffled; // Something else already closed the low-pass further than the mask does.
    muffled.parameters[kCover] = 0.97f;
    ASSERT_LT(mask_cover, 0.97f);
    ApplyVoiceMaskFilter({1.0f, 3'000.0f, 0.0f}, muffled);
    EXPECT_EQ(muffled.parameters[kCover], 0.97f);
    SoundState open; // A lighter muffling: the mask's cutoff is the lower one.
    open.parameters[kCover] = 0.1f;
    ApplyVoiceMaskFilter({1.0f, 3'000.0f, 0.0f}, open);
    EXPECT_EQ(open.parameters[kCover], mask_cover);
}

TEST_F(SpeechPlaybackTest, ARequestsMaskFilterIsAppliedToTheLineItStarts) {
    const Heard heard = Run(1.5, [&](double t) {
        if (t == 0.0) {
            EXPECT_TRUE(
                playback.Say({.clip = ClipIndex(store, "l0"),
                              .speaker = 1,
                              .mask_filter = VoiceMaskFilter{1.0f, kOpenLowpassHz, -6.0f}}));
        }
    });
    const double level = DefaultRoleMix(SoundRole::Voice).level_lufs - 6.0 -
                         6.0; // The file's gain, then the filter's.
    EXPECT_NEAR(LineLoudness(heard.audio, 24'000), level, 0.5);
}

TEST_F(SpeechPlaybackTest, ALineSlowedByItsMaskStillEndsOnceAtItsOwnEndInLineTime) {
    const Heard heard = Run(1.8, [&](double t) {
        if (t == 0.0) {
            EXPECT_TRUE(playback.Say({.clip = ClipIndex(store, "l0"),
                                      .speaker = 1,
                                      .mask_filter = VoiceMaskFilter{0.5f, kOpenLowpassHz, 0.0f}}));
        }
    });
    EXPECT_GT(RmsBetween(heard.audio, 0.7, 0.9), 1e-2); // Still sounding: half speed.
    std::size_t finished = 0;
    for (const SpeechLineFrame& line : heard.frames) {
        if (line.frame.finished) {
            ++finished;
            EXPECT_NEAR(line.frame.position_s, 0.5, 0.001);
            EXPECT_EQ(line.frame.words_revealed, 2u);
        }
    }
    EXPECT_EQ(finished, 1u);
    EXPECT_EQ(heard.captions.size(), 1u);
}
