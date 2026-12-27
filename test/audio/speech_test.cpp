// Speech through the sound engine, on a synthetic pack of tones that the tests build
// themselves: a lent recording is heard at the engine's level, the playback clock follows the
// audio, and a spoken line reaches the game as channel values, events and caption words.
#include "audio/SpeechClock.h"
#include "audio/SpeechPlayback.h"
#include "audio/SpeechSound.h"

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
#include <string>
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

SoundClip Tone(std::size_t frames, float amplitude) {
    SoundClip clip;
    clip.channels = 1;
    clip.samples.resize(frames);
    for (std::size_t i = 0; i < frames; ++i)
        clip.samples[i] =
            amplitude * static_cast<float>(std::sin(2.0 * std::numbers::pi * 400.0 *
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
        EXPECT_NEAR(IntegratedLoudness(out, 2), level + gain_db, 0.5) << "gain " << gain_db;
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
        , store(pack.Manifest(), MakeSpeechDecoder(pack.Decoder()), pack.Reader())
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
            EXPECT_TRUE(playback.Say({.clip = *store.Find("l0"), .speaker = 1}));
        }
    });
    const double level = DefaultRoleMix(SoundRole::Voice).level_lufs - 6.0; // The file's gain.
    EXPECT_NEAR(IntegratedLoudness(heard.audio, 2), level, 0.5);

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
            EXPECT_TRUE(playback.Say({.clip = *store.Find("l0"), .speaker = 1}));
        }
        if (std::abs(t - 0.2) < 1e-9) {
            EXPECT_TRUE(playback.Say({.clip = *store.Find("l1"), .speaker = 1}));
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

TEST_F(SpeechPlaybackTest, ARecordingStaysLentUntilAfterTheAudioThreadCannotHoldIt) {
    double finished_at = -1.0;
    std::size_t lent_before_delay = 0;
    std::size_t checks_before_delay = 0;
    bool recalled = false;
    (void)Run(2.0, [&](double t) {
        if (t == 0.0) {
            EXPECT_TRUE(playback.Say({.clip = *store.Find("l0"), .speaker = 1}));
        }
        if (finished_at < 0.0 && playback.Counters().finished > 0)
            finished_at = t;
        const bool lent = rig.mixer->Clips().Get(rig.slots[0].clip) != nullptr;
        if (finished_at >= 0.0 && t < finished_at + 0.45) {
            ++checks_before_delay;
            lent_before_delay += lent ? 1 : 0;
        }
        if (finished_at >= 0.0 && t > finished_at + 0.7)
            recalled = recalled || !lent;
    });
    ASSERT_GE(finished_at, 0.0);
    EXPECT_GT(checks_before_delay, 0u);
    EXPECT_EQ(lent_before_delay, checks_before_delay);
    EXPECT_TRUE(recalled);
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
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->strings.at("k"), "aa bb");
    EXPECT_FALSE(ParseVoiceCaptions(text("luminumbra.locale.v1", "yy", {{"k", "a"}}), "xx"));
    EXPECT_FALSE(ParseVoiceCaptions(text("other.v1", "xx", {{"k", "a"}}), "xx"));
    EXPECT_FALSE(ParseVoiceCaptions(text("luminumbra.locale.v1", "xx", {{"k", ""}}), "xx"));
    EXPECT_FALSE(ParseVoiceCaptions(
        text("luminumbra.locale.v1", "xx", {{"k", std::string(241, 'a')}}), "xx"));
    EXPECT_FALSE(ParseVoiceCaptions("not json", "xx"));
}
