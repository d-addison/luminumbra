// Take choice on a synthetic manifest: the clips are made up here, nothing real.
#include "audio/VoiceMaskFilter.h"
#include "audio/VoiceTakeChooser.h"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <vector>

using namespace Luminumbra::Client::Audio;

namespace {

VoiceClipInfo
Clip(std::string id, std::string line, std::string mask, std::string feeling, std::uint32_t take) {
    VoiceClipInfo info;
    info.id = std::move(id);
    info.line = std::move(line);
    info.voice = "v1";
    info.mask = std::move(mask);
    info.feeling = std::move(feeling);
    info.take = take;
    return info;
}

VoicePackManifest ThreeTakes() {
    VoicePackManifest manifest;
    manifest.clips = {Clip("a_t1", "a", "", "calm", 1),
                      Clip("a_t2", "a", "", "calm", 2),
                      Clip("a_t3", "a", "", "calm", 3)};
    return manifest;
}

} // namespace

TEST(VoiceTakeChooser, ALineOfThreeTakesNeverRepeatsTheLastTakeAndUsesEveryTakeEnough) {
    const VoicePackManifest manifest = ThreeTakes();
    VoiceTakeChooser chooser(manifest, 1234);
    std::array<int, 3> counts{};
    std::size_t last = manifest.clips.size();
    for (int i = 0; i < 1000; ++i) {
        const auto choice = chooser.Choose("v1", "a", "", "s1");
        if (!choice)
            FAIL() << "missing take on play " << i;
        ASSERT_NE(choice->clip, last) << "play " << i;
        ASSERT_FALSE(choice->needs_runtime_mask);
        last = choice->clip;
        ++counts[last];
    }
    for (const int count : counts)
        EXPECT_GE(count, 250);
}

TEST(VoiceTakeChooser, TheSameSeedAndRequestsPickTheSameTakes) {
    const VoicePackManifest manifest = ThreeTakes();
    VoiceTakeChooser first(manifest, 77), second(manifest, 77), other(manifest, 78);
    bool differs = false;
    for (int i = 0; i < 200; ++i) {
        const auto a = first.Choose("v1", "a", "", "s1");
        const auto b = second.Choose("v1", "a", "", "s1");
        const auto c = other.Choose("v1", "a", "", "s1");
        if (!a || !b || !c)
            FAIL() << "missing take on play " << i;
        EXPECT_EQ(a->clip, b->clip);
        differs = differs || a->clip != c->clip;
    }
    EXPECT_TRUE(differs);
}

TEST(VoiceTakeChooser, EachSpeakerHasItsOwnLastTake) {
    VoicePackManifest manifest;
    manifest.clips = {Clip("a_t1", "a", "", "", 1), Clip("a_t2", "a", "", "", 2)};
    VoiceTakeChooser chooser(manifest, 5);
    // With two takes, a speaker alternates. A second speaker's plays do not disturb that.
    const auto first = chooser.Choose("v1", "a", "", "s1");
    if (!first)
        FAIL() << "missing first take";
    std::size_t last_one = first->clip;
    for (int i = 0; i < 50; ++i) {
        const auto one = chooser.Choose("v1", "a", "", "s1");
        if (!one)
            FAIL() << "missing take on play " << i;
        EXPECT_NE(one->clip, last_one);
        last_one = one->clip;
        (void)chooser.Choose("v1", "a", "", "s2");
        (void)chooser.Choose("v1", "a", "", "s2");
        (void)chooser.Choose("v1", "a", "", "s2");
    }
}

TEST(VoiceTakeChooser, ALineWithOneTakePlaysThatTakeEveryTime) {
    VoicePackManifest manifest;
    manifest.clips = {Clip("b_t1", "b", "", "", 1)};
    VoiceTakeChooser chooser(manifest, 9);
    for (int i = 0; i < 5; ++i) {
        const auto choice = chooser.Choose("v1", "b", "", "s1");
        if (!choice)
            FAIL() << "missing take on play " << i;
        EXPECT_EQ(choice->clip, 0u);
    }
}

TEST(VoiceTakeChooser, ATakeOfTheAskedFeelingIsPreferredButNeverARepeat) {
    VoicePackManifest manifest;
    manifest.clips = {Clip("c_t1", "c", "", "calm", 1),
                      Clip("c_t2", "c", "", "tense", 2),
                      Clip("c_t3", "c", "", "tense", 3),
                      Clip("c_t4", "c", "", "calm", 4)};
    VoiceTakeChooser chooser(manifest, 3);
    std::size_t last = manifest.clips.size();
    for (int i = 0; i < 200; ++i) {
        const auto choice = chooser.Choose("v1", "c", "", "s1", "tense");
        if (!choice)
            FAIL() << "missing take on play " << i;
        EXPECT_EQ(manifest.clips[choice->clip].feeling, "tense");
        EXPECT_NE(choice->clip, last);
        last = choice->clip;
    }
    // A feeling the line has no take of: any take, still no repeat.
    last = manifest.clips.size();
    for (int i = 0; i < 50; ++i) {
        const auto choice = chooser.Choose("v1", "c", "", "s1", "absent");
        if (!choice)
            FAIL() << "missing take on play " << i;
        EXPECT_NE(choice->clip, last);
        last = choice->clip;
    }
}

TEST(VoiceTakeChooser, AMaskedVariantIsASeparateSetAndTheBareLineIsTheFallback) {
    VoicePackManifest manifest;
    manifest.clips = {Clip("d_t1", "d", "", "", 1),
                      Clip("d_t2", "d", "", "", 2),
                      Clip("d_m1", "d", "veil", "", 1),
                      Clip("e_t1", "e", "", "", 1),
                      Clip("e_t2", "e", "", "", 2)};
    VoiceTakeChooser chooser(manifest, 11);
    EXPECT_EQ(chooser.TakeCount("v1", "d", ""),
              2u); // The masked clip is not a take of the bare line.
    EXPECT_EQ(chooser.TakeCount("v1", "d", "veil"), 1u);
    for (int i = 0; i < 20; ++i) {
        const auto masked = chooser.Choose("v1", "d", "veil", "s1");
        if (!masked)
            FAIL() << "missing masked take on play " << i;
        EXPECT_EQ(manifest.clips[masked->clip].id, "d_m1");
        EXPECT_FALSE(masked->needs_runtime_mask);
        const auto bare = chooser.Choose("v1", "d", "", "s1");
        if (!bare)
            FAIL() << "missing bare take on play " << i;
        EXPECT_NE(manifest.clips[bare->clip].id, "d_m1");
    }
    // No rendered variant of this line in that mask: a bare take, flagged for the runtime filter.
    const auto fallback = chooser.Choose("v1", "e", "veil", "s1");
    if (!fallback)
        FAIL() << "missing fallback take";
    EXPECT_TRUE(fallback->needs_runtime_mask);
    EXPECT_EQ(manifest.clips[fallback->clip].mask, "");
}

TEST(VoiceTakeChooser, AnUnknownLineHasNoChoice) {
    const VoicePackManifest manifest = ThreeTakes();
    VoiceTakeChooser chooser(manifest, 1);
    EXPECT_FALSE(chooser.Choose("v1", "zz", "", "s1").has_value());
    EXPECT_FALSE(chooser.Choose("v1", "zz", "veil", "s1").has_value());
    EXPECT_EQ(chooser.TakeCount("v1", "zz", ""), 0u);
}

TEST(VoiceTakeChooser, TheHistoryIsBoundedAndOnlyTheOldestSpeakersAreForgotten) {
    VoicePackManifest manifest;
    manifest.clips = {Clip("f_t1", "f", "", "", 1), Clip("f_t2", "f", "", "", 2)};
    VoiceTakeChooser chooser(manifest, 2);
    const auto first = chooser.Choose("v1", "f", "", "first");
    ASSERT_TRUE(first.has_value());
    // More distinct speakers than the table holds: every request still gets a take, and the
    // speaker asked last is never given the take it just had.
    std::size_t kept_clip = 0; // What the last speaker that fitted in the table played.
    for (std::size_t i = 0; i < kVoiceTakeHistoryMax + 100; ++i) {
        const std::string speaker = "speaker" + std::to_string(i);
        const auto one = chooser.Choose("v1", "f", "", speaker);
        if (!one)
            FAIL() << "missing first take on play " << i;
        const auto two = chooser.Choose("v1", "f", "", speaker);
        if (!two)
            FAIL() << "missing second take on play " << i;
        ASSERT_NE(one->clip, two->clip) << i;
        if (i == kVoiceTakeHistoryMax - 1)
            kept_clip = two->clip;
    }
    // The table was full 100 requests ago and dropped only its oldest entries (a wholesale clear
    // would have lost this one): the take that speaker had is never repeated.
    const auto next =
        chooser.Choose("v1", "f", "", "speaker" + std::to_string(kVoiceTakeHistoryMax - 1));
    if (!next)
        FAIL() << "missing next take";
    EXPECT_NE(next->clip, kept_clip);
}

TEST(VoiceTakeChooser, TwoVoicesThatSpeakTheSameLineKeepTheirTakesAndTheirFiltersApart) {
    VoicePackManifest manifest;
    manifest.clips = {Clip("v1_t1", "shared", "", "", 1),
                      Clip("v1_t2", "shared", "", "", 2),
                      Clip("v2_t1", "shared", "", "", 1),
                      Clip("v1_m1", "shared", "veil", "", 1)};
    manifest.clips[2].voice = "v2";
    manifest.clips[3].voice = "v1";
    VoiceTakeChooser chooser(manifest, 5);
    EXPECT_EQ(chooser.TakeCount("v1", "shared", ""), 2u);
    EXPECT_EQ(chooser.TakeCount("v2", "shared", ""), 1u);
    EXPECT_EQ(chooser.TakeCount("v2", "shared", "veil"), 0u);
    for (int i = 0; i < 50; ++i) {
        const auto one = chooser.Choose("v1", "shared", "", "s1");
        const auto two = chooser.Choose("v2", "shared", "", "s1");
        if (!one || !two)
            FAIL() << "missing take for a voice on play " << i;
        EXPECT_EQ(manifest.clips[one->clip].voice, "v1");
        EXPECT_EQ(manifest.clips[two->clip].voice, "v2");
        // The other voice's takes do not count as the speaker's last take: v2 has one take and
        // plays it every time, v1 alternates between its two.
        EXPECT_EQ(manifest.clips[two->clip].id, "v2_t1");
    }
    // v2 has no clip in the mask: its bare take is flagged for the runtime filter, and the filter
    // asked for is the one of the voice that speaks (the clip's voice), never the other voice's.
    VoiceMaskFilters filters;
    filters.Set("v1", "veil", {0.9f, 2'000.0f, -3.0f});
    filters.Set("v2", "veil", {1.1f, 9'000.0f, 2.0f});
    const auto fallback = chooser.Choose("v2", "shared", "veil", "s1");
    if (!fallback)
        FAIL() << "missing fallback take";
    EXPECT_TRUE(fallback->needs_runtime_mask);
    const VoiceMaskFilter* filter = filters.Find(manifest.clips[fallback->clip].voice, "veil");
    ASSERT_NE(filter, nullptr);
    EXPECT_EQ(filter->pitch_ratio, 1.1f);
    const auto rendered = chooser.Choose("v1", "shared", "veil", "s1");
    if (!rendered)
        FAIL() << "missing rendered take";
    EXPECT_FALSE(rendered->needs_runtime_mask);
    EXPECT_EQ(manifest.clips[rendered->clip].id, "v1_m1");
}

TEST(VoiceTakeChooser, APackWhoseUnmaskedRenderingHasAMaskIdUsesItAsTheBase) {
    VoicePackManifest manifest;
    manifest.clips = {Clip("g_p1", "g", "plain", "", 1),
                      Clip("g_p2", "g", "plain", "", 2),
                      Clip("h_p1", "h", "plain", "", 1),
                      Clip("h_v1", "h", "veil", "", 1)};
    VoiceTakeChooser chooser(manifest, 4, "plain");
    EXPECT_EQ(chooser.TakeCount("v1", "g", ""), 2u);
    const auto none = chooser.Choose("v1", "g", "", "s1");
    if (!none)
        FAIL() << "missing base take";
    EXPECT_EQ(manifest.clips[none->clip].mask, "plain");
    EXPECT_FALSE(none->needs_runtime_mask);
    const auto filtered = chooser.Choose("v1", "g", "veil", "s1");
    if (!filtered)
        FAIL() << "missing filtered take";
    EXPECT_EQ(manifest.clips[filtered->clip].mask, "plain");
    EXPECT_TRUE(filtered->needs_runtime_mask);
    const auto rendered = chooser.Choose("v1", "h", "veil", "s1");
    if (!rendered)
        FAIL() << "missing rendered take";
    EXPECT_EQ(manifest.clips[rendered->clip].id, "h_v1");
    EXPECT_FALSE(rendered->needs_runtime_mask);
}
