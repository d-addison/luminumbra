#include "../support/BodyAimFixture.h"
#include "core/EngineVersion.h"

#include <gtest/gtest.h>

namespace {
using namespace aim_fixture;

constexpr auto kTwice = std::to_array<std::uint32_t>({2, 2});
constexpr auto kOnce = std::to_array<std::uint32_t>({2});

void CheckTransitions() {
    // The phase advances by 4/24 or retreats by 6/24. A reversal at 1/2
    // must end at 1/4, never the start of a fresh full-length descent.
    constexpr auto eased = std::to_array<int>(
        {4854, 16991, 32768, 10240, 24651, 40884, 55295, 64246, 65535, 55295, 32768, 10240, 0});
    constexpr auto caps = std::to_array<int>(
        {3708, 3497, 3223, 3614, 3364, 3082, 2832, 2677, 2654, 2832, 3223, 3614, 3792});
    Course course;
    for (std::size_t i = 0; i < eased.size(); ++i) {
        SCOPED_TRACE(testing::Message() << "tick " << i + 1 << " owner 17 event 0");
        PollInput input;
        input.held = i == 3 || i >= 9 ? 0 : kHeldAim;
        const auto sample = course.Tick(input);
        EXPECT_EQ(sample.state.fraction, eased[i]) << "field ads.fraction";
        EXPECT_EQ(sample.turn_cap, caps[i]);
        if (i == 3) {
            EXPECT_EQ(sample.state.phase, 6);
            EXPECT_NE(sample.state.fraction, 55295);
        }
    }
    Course straight;
    constexpr auto up = std::to_array<int>({4854, 16991, 32768, 48544, 60681, 65535});
    PollInput raise;
    raise.held = kHeldAim;
    for (const auto f : up)
        EXPECT_EQ(straight.Tick(raise).state.fraction, f);
    raise.look_yaw = kLookDeltaMax;
    const auto first = straight.Tick(raise);
    EXPECT_EQ(first.turn_cap, 2654);
    EXPECT_EQ(straight.State().yaw, 1327);
    EXPECT_EQ(first.state.lag, -332);
    EXPECT_EQ(first.state.velocity, -332);
    const auto second = straight.Tick(raise);
    EXPECT_EQ(straight.State().yaw, 3981);
    EXPECT_EQ(second.state.lag, -747);
    EXPECT_EQ(second.state.velocity, -415);
    EXPECT_EQ(second.ray.angles.yaw, 2 * kLookDeltaMax - 747);
    Course heavy(false, 10000, 10000);
    EXPECT_EQ(heavy.Tick(raise).state.lag, -768);
    Course light(false, 10000, 1000);
    EXPECT_GT(light.Tick(raise).state.lag, -332);
    AimTuning custom;
    custom.raise_ticks = 2;
    custom.lower_ticks = 1;
    custom.turn_ppm = 500000;
    Course short_raise(false, 10000, 2000, custom);
    EXPECT_EQ(short_raise.Tick(raise).state.fraction, 32768);
    EXPECT_EQ(short_raise.Tick(raise).turn_cap, 1896);
    EXPECT_EQ(short_raise.Tick({}).state.fraction, 0);
    EXPECT_NE(short_raise.compiled->digest, straight.compiled->digest);
}

void CheckOrigin() {
    Course free, fixed;
    PollInput input;
    input.held = kHeldAim | kHeldFreeLook;
    input.look_yaw = kLookDeltaMax;
    input.look_pitch = -kLookDeltaMax;
    PollInput rest;
    rest.held = kHeldAim;
    for (int tick = 1; tick <= 6; ++tick) {
        SCOPED_TRACE(testing::Message() << "tick " << tick << " owner 17 event 0");
        const auto actual = free.Tick(input);
        const auto expected = fixed.Tick(rest);
        EXPECT_EQ(actual.ray, expected.ray);
        EXPECT_EQ(actual.ray.origin_mm, (Vec3i{150, 1350, 600})) << "field grip.origin_mm";
        EXPECT_NE(actual.ray.origin_mm, (Vec3i{30, 1680, 90}));
        EXPECT_EQ(actual.ray.angles.yaw, 0);
        EXPECT_EQ(actual.state.sight_offset_mm, (std::array<std::int16_t, 3>{30, 1680, 90}));
    }
    BipedMemory motion;
    ASSERT_TRUE(ReadBiped(*free.profile, free.State(), motion));
    EXPECT_EQ(motion.pose.look_yaw, 75 * 256);
    EXPECT_EQ(motion.pose.look_pitch, -45 * 256);
    PollInput lean;
    lean.axes[3] = kAxisMax;
    const auto shifted = free.Tick(lean);
    EXPECT_EQ(shifted.ray.origin_mm.x, 213);
    EXPECT_EQ(shifted.state.sight_offset_mm[0], 93);
}

void CheckResponse() {
    Course authority, ai(true), alternate;
    alternate.seed = 48;
    constexpr auto kicks = std::to_array<int>(
        {256, 192, 144, 108, 81, 61, 46, 34, 26, 19, 14, 11, 8, 6, 5, 3, 3, 2, 1, 1, 0});
    std::array<int, 90> wave{};
    int peak = 0, low = 0;
    for (int tick = 1; tick <= 180; ++tick) {
        SCOPED_TRACE(testing::Message() << "tick " << tick << " owner 17 event 2");
        PollInput poll;
        poll.held = kHeldAim;
        if (tick == 8)
            poll.edges.push_back(Use());
        const auto a = authority.Tick(poll, kTwice);
        const auto b = ai.Tick(poll, kOnce, true);
        EXPECT_EQ(a.ray, b.ray) << "field seeded direction";
        EXPECT_EQ(a.state, b.state);
        EXPECT_EQ(a.event, b.event);
        EXPECT_EQ(authority.State(), ai.State());
        EXPECT_EQ(authority.commands, ai.commands);
        EXPECT_EQ(authority.publications, ai.publications);
        EXPECT_EQ(authority.geometry, ai.geometry);
        EXPECT_EQ(a.event, tick == 8 ? 2u : 0u);
        if (tick <= 8) {
            const auto other = alternate.Tick(poll, kOnce);
            if (tick == 8) {
                EXPECT_EQ(a.state.kick_yaw_q16, -64 * kKickScale);
                EXPECT_EQ(other.state.kick_yaw_q16, 64 * kKickScale);
            } else {
                EXPECT_EQ(a.ray, other.ray);
            }
        }
        EXPECT_EQ(authority.State().rng_ordinal, tick >= 8 ? 1u : 0u) << "field rng_ordinal";
        if (tick >= 8 && tick < 8 + static_cast<int>(kicks.size())) {
            const auto kick = kicks[static_cast<std::size_t>(tick - 8)];
            EXPECT_EQ(a.ray.angles.pitch - a.sway, kick) << "field kick_pitch";
            EXPECT_NE(a.ray.angles.pitch - a.sway, 512);
            ASSERT_EQ(authority.State().rng_ordinal, 1u);
        }
        const auto index = static_cast<std::size_t>((tick - 1) % 90);
        if (tick <= 90) {
            wave[index] = a.sway;
        } else if (tick >= 96) {
            EXPECT_EQ(a.sway, wave[index]);
        }
        if (tick > 6) {
            peak = std::max(peak, a.sway);
            low = std::min(low, a.sway);
        }
        std::vector<std::uint8_t> bytes;
        BodyState restored;
        ASSERT_TRUE(EncodeState(authority.State(), bytes).ok());
        ASSERT_TRUE(DecodeState(bytes, restored).ok());
        AimState decoded;
        ASSERT_TRUE(ReadAim(*authority.profile, restored, decoded));
        EXPECT_EQ(decoded, a.state);
        EXPECT_LE(bytes.size(), kMaxStateBytes);
    }
    EXPECT_EQ(peak, 51);
    EXPECT_EQ(low, -51);
    EXPECT_EQ(wave[44], 0);
    EXPECT_EQ(wave[89], 0);
    // Fixed inputs for the 180-tick human/AI comparison. Keep the build
    // identity in the trace so separate binaries can be compared.
    EXPECT_EQ(authority.profile->rig_authority,
              "e7bdcc6eff08fe48521701b0ee3858b0b2766301af43de94be190560c24ebb06");
    EXPECT_EQ(authority.profile->authority_sha256,
              "9aac3ae92129361bf3e46d213232354e911cc95d716803da6198efb3a2ebef3a");
    EXPECT_EQ(authority.compiled->digest,
              "74353b329eee87f89350634206a1944ea04e4588ecc4a23315c81e476eb3254e");
    EXPECT_EQ(authority.geometry, 9956046651663910921ULL);
    EXPECT_EQ(authority.commands, 17145495830217304683ULL);
    EXPECT_EQ(authority.publications, 3323781158097766390ULL);
    testing::Test::RecordProperty("Seed", std::to_string(kSeed));
    testing::Test::RecordProperty("Build", std::string(luminumbra::core::kEngineVersionString));
    testing::Test::RecordProperty("Rig", authority.profile->rig_authority);
    testing::Test::RecordProperty("Profile", authority.profile->authority_sha256);
    testing::Test::RecordProperty("Item", authority.compiled->digest);
    testing::Test::RecordProperty("Geometry", std::to_string(authority.geometry));
    testing::Test::RecordProperty("Commands", std::to_string(authority.commands));
    testing::Test::RecordProperty("Publications", std::to_string(authority.publications));
    Course idle, tired(false, 1000);
    int maximum = 0;
    for (int i = 0; i < 90; ++i) {
        const auto lowered = idle.Tick({});
        maximum = std::max(maximum, lowered.sway);
        const int factor = tired.State().stamina < 1500 ? 2 : 1;
        EXPECT_EQ(tired.Tick({}).sway, factor * lowered.sway);
    }
    EXPECT_EQ(maximum, 154);
}

TEST(BodyAimTrace, Reverse) {
    CheckTransitions();
    CheckOrigin();
    CheckResponse();
}

TEST(HeldObjectCustody, AimResponse) {
    Course course;
    const auto ground = course.custody.ground.canonical_bytes();
    course.Queue({});
    const auto before = HashRegistry(course.registry);
    course.inputs.settle = [](const auto&, const auto&) {
        return false;
    };
    EXPECT_EQ(course.Run().reason, RefusalReason::Settle);
    EXPECT_EQ(HashRegistry(course.registry), before);
    EXPECT_EQ(course.custody.ground.canonical_bytes(), ground);
    EXPECT_TRUE(course.samples.empty());
    course.inputs.settle = {};
    const auto step = course.Run();
    ASSERT_EQ(step.status, StepStatus::Published);
    ASSERT_EQ(step.visits.size(), 18u);
    for (std::size_t i = 0; i < step.visits.size(); ++i)
        EXPECT_EQ(step.visits[i].stage, static_cast<StepStage>(i / 2));
    ASSERT_TRUE(course.custody.ground.empty());
    EXPECT_EQ(course.custody.retained.at(kItem.id).type, kType);
    EXPECT_EQ(course.report.traces.back().mass_g, 82000u);

    // A thin panel between the two clear endpoints is enough to deny use.
    course.world.push_back(Box(3, {90, 1515, 345}, {100, 150, 5}));
    PollInput use;
    use.edges.push_back(Use());
    const auto blocked = course.Tick(use, kTwice);
    EXPECT_GT(blocked.obstruction, 0);
    EXPECT_LT(blocked.ray.origin_mm.z, 340);
    EXPECT_EQ(blocked.event, 0u);
    EXPECT_EQ(blocked.state.kick_pitch_q16, 0);
    EXPECT_EQ(course.State().rng_ordinal, 0u);
    HandState hands;
    ASSERT_TRUE(BodyHands::Read(*course.profile, course.State(), hands));
    EXPECT_EQ(hands.obstruction, blocked.obstruction);
    EXPECT_EQ(hands.object, kItem);
    course.world.pop_back();
    EXPECT_EQ(course.Tick({}, kTwice).event, 0u);
    course.Queue(use);
    constexpr auto confirm = std::to_array<std::uint32_t>({3, 3});
    course.inputs.settle = [](const auto&, const auto&) {
        return false;
    };
    EXPECT_EQ(course.Run(confirm).reason, RefusalReason::Settle);
    EXPECT_TRUE(course.samples.empty());
    EXPECT_EQ(course.State().rng_ordinal, 0u);
    course.inputs.settle = {};
    ASSERT_EQ(course.Run(confirm).status, StepStatus::Published);
    ASSERT_EQ(course.samples.back().event, 3u);
    EXPECT_EQ(course.State().rng_ordinal, 1u);
    EXPECT_EQ(course.samples.back().state.kick_pitch_q16, 256 * kKickScale);
    EXPECT_EQ(course.custody.objects.front().parent, kOwner);
    EXPECT_EQ(course.report.traces.back().held.pairs.rejected, 0u);
    EXPECT_GT(course.report.traces.back().held.casts.accepted, 0u);
    EXPECT_LE(course.report.traces.back().budget.casts.peak, kSweepCastBudget);
}

TEST(BodyAimTrace, Admission) {
    Course c;
    const auto compile = [&](const BodyItemProfile& item) {
        return CompileBodyItemProfile(item, c.catalogue, *c.profile, c.rig);
    };
    auto invalid = c.item;
    invalid.type = 0;
    EXPECT_FALSE(compile(invalid));
    invalid = c.item;
    invalid.sight = 0;
    EXPECT_FALSE(compile(invalid));
    invalid = c.item;
    invalid.tuning.raise_ticks = 0;
    EXPECT_FALSE(compile(invalid));
    invalid = c.item;
    invalid.tuning.decay_ppm = kRigUnit;
    EXPECT_FALSE(compile(invalid));
    c.Tick({});
    auto broken = c.State();
    AimState aim;
    ASSERT_EQ(broken.modules.at(1).module_id, 20);
    broken.modules.at(1).bytes.pop_back();
    EXPECT_FALSE(ReadAim(*c.profile, broken, aim));
    broken = c.State();
    broken.modules.at(1).version = 2;
    EXPECT_FALSE(ReadAim(*c.profile, broken, aim));
    c.Queue({});
    const auto before = HashRegistry(c.registry);
    std::array<std::uint32_t, 17> excess{};
    EXPECT_EQ(c.Run(excess).fault, SweepFault::CandidateOverflow);
    EXPECT_EQ(before, HashRegistry(c.registry));
    EXPECT_TRUE(c.samples.empty());
}
} // namespace
