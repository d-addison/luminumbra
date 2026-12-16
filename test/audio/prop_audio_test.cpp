#include <gtest/gtest.h>

#include "app/FrameAudioState.h"
#include "audio/NullAudioManager.h"
#include "audio/PropAudioDrive.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <utility>

namespace {
using namespace Luminumbra::Client::PropAudio;
using Luminumbra::Client::App::FrameAudioState;

constexpr std::array required{
    Layer::Contact,        Layer::Refusal,    Layer::Footstep, Layer::Impact, Layer::Scrape,
    Layer::Roll,           Layer::Start,      Layer::Loaded,   Layer::Coast,  Layer::Jam,
    Layer::Stop,           Layer::Wind,       Layer::Drip,     Layer::Fire,   Layer::Field,
    Layer::Ignite,         Layer::Extinguish, Layer::BurnOut,  Layer::Crack,  Layer::Release,
    Layer::FragmentImpact, Layer::Settle,     Layer::Collapse};
PartSound Fixture(std::string id, float hz) {
    PartSound sound;
    sound.kit_id = "kit";
    sound.part_id = "part";
    sound.surface_id = "surface";
    sound.sound_id = "sound";
    sound.material_id = std::move(id);
    sound.revision = 8;
    for (Layer layer : required) {
        sound.layers.emplace(layer, Recipe{480, 128, 0.5f, 1, 0.25f, hz, "missing", false});
        hz += 30;
    }
    sound.events["click"] = Layer::Contact;
    return sound;
}

struct Rows final : SoundMaterials {
    PartSound wood = Fixture("wood", 220);
    PartSound metal = Fixture("metal", 880);
    const PartSound* Lookup(std::string_view id) const override {
        return id == "wood" ? &wood : id == "metal" ? &metal : nullptr;
    }
};
const Site pawl{42, 1, "pawl"};
const Site base{13, 1, "base"};

float Energy(const Cue& cue) {
    std::array<float, kTick> output{};
    MixDry({&cue, 1}, cue.sample, output);
    return std::inner_product(output.begin(), output.end(), output.begin(), 0.0f);
}

// Independently scan the actual dry stem. Missing or extra markers, a
// different contact frame, and shifts beyond one sample all fail.
bool ContactSync(std::span<const Cue> cues, std::uint64_t expected) {
    std::array<float, 9600> samples{};
    MixDry(cues, 0, samples);
    const auto onset =
        std::ranges::find_if(samples, [](float sample) { return std::abs(sample) > 0.00001f; });
    const auto index = static_cast<std::uint64_t>(onset - samples.begin());
    return cues.size() == 1 && onset != samples.end() && index / 800 == expected / 800 &&
           index + 1 >= expected && index <= expected + 1;
}

TEST(ContactSync, GeometricOnsetWaitsForContactAndFollowsReversal) {
    const auto sound = Fixture("wood", 220);
    EXPECT_EQ(FrameSample(8, 60, 1), 6400u);
    EXPECT_EQ(FrameSample(1, 96000, 1), 0u);
    EXPECT_EQ(FrameSample(3, 96000, 1), 2u);
    EXPECT_EQ(FrameSample(5, 30000, 1001), 8008u);
    EXPECT_THROW(static_cast<void>(FrameSample(1, 0, 1)), std::invalid_argument);
    const Marker tooth{"drive", "tooth", "pawl", "click", 6400, "seat", 0, Layer::Contact};
    const std::array markers{tooth};
    ASSERT_TRUE(ValidMarkers(markers, 8000, true));
    EXPECT_FALSE(ValidMarkers(markers, 6400, true));
    EXPECT_FALSE(ValidMarkers(std::array{tooth, tooth}, 8000, true));
    const auto resolve = [&](unsigned start, int from, int to) {
        const Crossing crossing{"seat", from, to, 0, {1, 2, 3}};
        return ResolveMarkers(sound, markers, pawl, 5, start, {&crossing, 1});
    };
    auto cues = resolve(4800, -4, 0);
    ASSERT_TRUE(ContactSync(cues, tooth.sample));
    cues.front().sample += 2;
    EXPECT_FALSE(ContactSync(cues, tooth.sample));
    EXPECT_FALSE(ContactSync({}, tooth.sample));
    EXPECT_TRUE(resolve(4800, -4, -1).empty());
    EXPECT_TRUE(resolve(4800, -1, -1).empty());
    EXPECT_TRUE(ContactSync(resolve(6400, -1, 0), 8000));
    EXPECT_TRUE(ContactSync(resolve(6400, 1, -3), 6800));
    EXPECT_TRUE(resolve(6400, 0, -3).empty());
    const std::array<Crossing, 3> wraps{
        {{"seat", -3, 1, 9, {}}, {"seat", -1, 3, 8, {}}, {"seat", -1, 3, 8, {}}}};
    const auto multiple = ResolveMarkers(sound, markers, pawl, 6, 0, wraps);
    ASSERT_EQ(multiple.size(), 2u);
    EXPECT_TRUE(ContactSync({&multiple[0], 1}, 400));
    EXPECT_TRUE(ContactSync({&multiple[1], 1}, 1200));
    FrameAudioState frame;
    for (const auto& cue : multiple)
        EXPECT_TRUE(frame.props.Submit(cue));
    Luminumbra::Client::NullAudioManager disabled;
    frame.props.Flush(&disabled);
    EXPECT_EQ(disabled.RecordedRequestCount(), 0u);
    EXPECT_TRUE(frame.props.Pending().empty());
    EXPECT_FALSE(frame.props.Submit(multiple.front()));
    frame.Reset();
    EXPECT_TRUE(frame.props.Submit(multiple.front()));
}

TEST(FeedbackCoverage, AllLayersHaveAnAudibleDryApproximation) {
    auto sound = Fixture("wood", 220);
    ASSERT_TRUE(sound.Covers(required, 8));
    EXPECT_FALSE(sound.Covers(required, 9));
    for (const Layer layer : required) {
        auto& recipe = sound.layers.at(layer);
        recipe.suppress_recording = true;
        const Cue cue{{pawl, 1, "marker"}, layer, 0, {}, recipe};
        EXPECT_GT(Energy(cue), 0.0f);
        auto bad = sound;
        bad.layers.at(layer).gain = 0;
        EXPECT_FALSE(bad.Covers(required, 8));
        bad.layers.at(layer) = Recipe{};
        bad.layers.at(layer).bank_event = "unavailable";
        EXPECT_FALSE(bad.Covers(required, 8));
        bad.layers.erase(layer);
        EXPECT_FALSE(bad.Covers(required, 8));
        EXPECT_THROW(static_cast<void>(bad.Require(layer)), std::invalid_argument);
    }
}

Contact Strike() {
    return {{pawl, "wood", 1}, {base, "metal"}, {0, 1, 0}, {0, 0, 0}, 1};
}

TEST(MaterialContactMix, PairSymmetryMassSpeedDampingWetnessAndActualSupport) {
    Rows rows;
    const auto mix = [&](const Contact& hit) {
        return ContactMixer{}.Advance(rows, 8, 1, std::array{hit, hit});
    };
    auto hit = Strike();
    const auto dry = mix(hit);
    ASSERT_EQ(dry.size(), 2u);
    EXPECT_FLOAT_EQ(ImpactEnergy(hit), 0.5f);
    std::swap(hit.striker, hit.receiver);
    hit.normal = -hit.normal;
    const auto swapped = mix(hit);
    ASSERT_EQ(swapped.size(), 2u);
    EXPECT_EQ(Energy(dry.front()), Energy(swapped.front()));
    EXPECT_EQ(dry.back().recipe.resonance_hz, swapped.back().recipe.resonance_hz);
    hit = Strike();
    hit.striker.inverse_kg = 0.5f;
    EXPECT_EQ(ImpactEnergy(hit), 1);
    EXPECT_FLOAT_EQ(mix(hit).front().gain, 2 * dry.front().gain);
    hit = Strike();
    hit.closing_mps = 2;
    EXPECT_EQ(ImpactEnergy(hit), 2);
    EXPECT_FLOAT_EQ(mix(hit).front().gain, 4 * dry.front().gain);
    EXPECT_GT(Energy(mix(hit).front()), Energy(dry.front()));
    hit = Strike();
    hit.point.x = 1;
    hit.striker.inverse_inertia = glm::mat3(1);
    EXPECT_FLOAT_EQ(ImpactEnergy(hit), 0.25f);
    hit = Strike();
    hit.striker.wet = 1;
    EXPECT_LT(Energy(mix(hit).front()), Energy(dry.front()));
    hit.striker.wet = 0;
    hit.striker.damping = 3;
    EXPECT_LT(Energy(mix(hit).front()), Energy(dry.front()));
    hit.striker.size = 2;
    EXPECT_LT(mix(hit).front().pitch, dry.front().pitch);
    hit.footstep = true;
    const auto foot = mix(hit);
    ASSERT_EQ(foot.size(), 1u);
    EXPECT_EQ(foot[0].recipe.resonance_hz, rows.metal.Require(Layer::Footstep).resonance_hz);
    hit.footstep = false;
    rows.metal.impact_overrides["wood"] = rows.metal.Require(Layer::Contact);
    EXPECT_EQ(mix(hit).size(), 1u);
    rows.wood.impact_overrides["metal"] = rows.wood.Require(Layer::Contact);
    EXPECT_FALSE(rows.wood.Covers(required, 8));
}

TEST(MaterialContactMix, ReverseSlipSurvivesManifoldMerge) {
    const Rows rows;
    auto stationary = Strike();
    stationary.closing_mps = 0;
    stationary.load_n = 4;
    auto sliding = stationary;
    sliding.slip_mps = -0.1f;
    std::array hits{stationary, sliding};
    for (int order = 0; order < 2; ++order) {
        const auto mix = ContactMixer{}.Advance(rows, 8, 1, hits);
        EXPECT_EQ(mix.size(), 1u);
        if (!mix.empty()) {
            EXPECT_EQ(mix.front().layer, Layer::Scrape);
            EXPECT_GT(Energy(mix.front()), 0);
        }
        std::ranges::reverse(hits);
    }
}

TEST(MaterialContactMix, ContactHysteresisAndImmediateSeparation) {
    ContactMixer mixer;
    const Rows rows;
    auto hit = Strike();
    hit.closing_mps = 0;
    hit.load_n = 20;
    const auto run = [&](unsigned tick, float slip, float rim) {
        hit.slip_mps = slip;
        hit.rim_mps = rim;
        return mixer.Advance(rows, 8, tick, {&hit, 1});
    };
    EXPECT_TRUE(run(1, 0.05f, 0).empty());
    const auto roll = run(2, 0, 0.2f);
    ASSERT_EQ(roll.size(), 1u);
    EXPECT_EQ(roll[0].layer, Layer::Roll);
    EXPECT_GT(Energy(roll[0]), 0);
    EXPECT_TRUE(run(2, 1, 1).empty()); // same physics tick after draw replacement
    const auto scrape = run(3, 0.06f, 0.2f);
    ASSERT_EQ(scrape.size(), 1u);
    EXPECT_EQ(scrape[0].layer, Layer::Scrape);
    EXPECT_EQ(run(4, 0.04f, 0).size(), 1u);
    EXPECT_EQ(run(5, 0.02f, 0).size(), 1u);
    EXPECT_TRUE(run(6, 0, 0).empty());
    EXPECT_TRUE(run(7, 0, 0).empty());
    EXPECT_EQ(run(8, 0, -0.3f).size(), 1u);
    EXPECT_TRUE(mixer.Advance(rows, 8, 9, {}).empty());
    EXPECT_TRUE(run(10, 0, 0.04f).empty());
}

TEST(MaterialContactMix, DrivePhaseJamCoastAndQuietRest) {
    const auto sound = Fixture("metal", 400);
    const Machine loaded{Mode::Loaded, 2.25f, 1, 0.8f};
    const auto start = Drive(sound, pawl, {}, 3, Mode::Stopped, loaded);
    ASSERT_EQ(start.size(), 2u);
    EXPECT_EQ(start[0].layer, Layer::Start);
    EXPECT_EQ(start[1].layer, Layer::Loaded);
    EXPECT_EQ(start[1].sample, 4800u);
    EXPECT_EQ(start[1].phase, 120u);
    // The acoustic carrier remains audible even when a slow shaft has not
    // moved through a whole loop sample during this interval.
    const auto slow = Drive(sound, pawl, {}, 4, Mode::Loaded, {Mode::Loaded, 0, 0.01f, 1});
    ASSERT_EQ(slow.size(), 1u);
    EXPECT_GT(Energy(slow.front()), 0.0f);
    EXPECT_DOUBLE_EQ(start[1].phase + kTick * start[1].phase_step, 136.0);
    const auto resumed = Drive(sound, pawl, {}, 3, {}, loaded);
    ASSERT_EQ(resumed.size(), 1u);
    EXPECT_EQ(Energy(start[1]), Energy(resumed[0]));
    const auto jam = Drive(sound, pawl, {}, 4, Mode::Loaded, {Mode::Jammed, 2.25f, 0, 1});
    ASSERT_EQ(jam.size(), 1u);
    EXPECT_EQ(jam[0].layer, Layer::Jam);
    EXPECT_GT(Energy(jam[0]), 0);
    const auto coast = Drive(sound, pawl, {}, 5, Mode::Jammed, {Mode::Coasting, -0.25f, -0.2f, 0});
    ASSERT_EQ(coast.size(), 1u);
    EXPECT_EQ(coast[0].phase, 360u);
    EXPECT_EQ(coast[0].layer, Layer::Coast);
    EXPECT_LT(coast[0].gain, start[1].gain);
    const Machine stopped{Mode::Stopped, 0, 0, 0};
    const auto stop = Drive(sound, pawl, {}, 6, Mode::Coasting, stopped);
    ASSERT_EQ(stop.size(), 1u);
    EXPECT_EQ(stop[0].layer, Layer::Stop);
    EXPECT_TRUE(Drive(sound, pawl, {}, 7, Mode::Stopped, stopped).empty());
    for (Layer layer : {Layer::Wind, Layer::Drip, Layer::Field, Layer::Fire}) {
        EXPECT_FALSE(Bed(sound, base, {}, 0, layer, 0));
        const auto bed = Bed(sound, base, {}, 0, layer, 1);
        if (!bed.has_value())
            FAIL() << "no bed for layer " << static_cast<int>(layer);
        EXPECT_GT(Energy(*bed), 0);
        std::array<float, 482> stem{};
        MixDry({&*bed, 1}, 0, stem);
        EXPECT_NEAR(stem[0], stem[480], 2.0 / 32768);
        EXPECT_NEAR(stem[1] - stem[0], stem[480] - stem[479], 2.0 / 32768);
    }
}

TEST(FeedbackCoverage, CausalBreakLayersWithoutRecordings) {
    const auto sound = Fixture("wood", 220);
    const std::array<DestructionEvent, 6> events{
        {{{base, 2, "release"}, Layer::Release, 200, {}},
         {{base, 1, "crack"}, Layer::Crack, 200, {}},
         {{base, 3, "support"}, Layer::Collapse, 205, {}, true},
         {{base, 4, "hit"}, Layer::FragmentImpact, 240, {}},
         {{base, 5, "settle"}, Layer::Settle, 350, {}},
         {{base, 5, "settle"}, Layer::Settle, 350, {}}}};
    const auto cues = Destruction(sound, events);
    ASSERT_EQ(cues.size(), 5u);
    EXPECT_EQ(cues.front().layer, Layer::Crack);
    EXPECT_EQ(cues[1].sample, 201u);
    EXPECT_EQ(cues[2].layer, Layer::Collapse);
    EXPECT_EQ(cues[3].sample, 240u);
    EXPECT_EQ(cues.back().layer, Layer::Settle);
    for (const auto& cue : cues)
        EXPECT_GT(Energy(cue), 0);
    std::array<float, 1000> mix{};
    MixDry(cues, 0, mix);
    EXPECT_GT(mix[200], 0);
    EXPECT_EQ(mix.back(), 0);
    auto standing = events;
    standing[2].support_lost = false;
    EXPECT_EQ(Destruction(sound, standing).size(), 4u);
}
} // namespace
