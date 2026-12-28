// Every melee scheme on every movement preset, through both input adapters.
//
// The player's commands come from real key events through LocalBodyHost; the
// NPC's are built directly, as a brain does. Red: drop a pair, shift a strike
// window by a tick or change one preset's curve. Green: nine pairs, both owners,
// 60 ticks each, against speeds and windows transcribed by hand.

#include "../support/BodyCourse.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/game/BodyEffects.h"
#include "player/LocalBodyHost.h"
#include "rendering/Camera.h"

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <array>
#include <set>

namespace {
using namespace body_course;
using Luminumbra::Client::InputAction;
using Luminumbra::Client::LocalBodyHost;

constexpr int kStrikeTick = 20;

// Ticks from the press to release, recovery and ready.
struct Pair {
    std::string_view preset;
    MeleeScheme scheme;
    int release, recovery, ready;
};
using enum MeleeScheme;
constexpr auto kPairs = std::to_array<Pair>({{"balanced", Directional, 9, 15, 25},
                                             {"agile", Directional, 7, 12, 20},
                                             {"milsim", Directional, 11, 18, 30},
                                             {"balanced", FiveWay, 10, 16, 25},
                                             {"agile", FiveWay, 10, 16, 25},
                                             {"milsim", FiveWay, 10, 16, 25},
                                             {"balanced", Simple, 6, 10, 17},
                                             {"agile", Simple, 6, 10, 17},
                                             {"milsim", Simple, 6, 10, 17}});

std::shared_ptr<const BodyProfile> StrikeProfile(const Pair& pair) {
    RigGeometry rig;
    rig.envelope = {1800000, 150000, 350000};
    const auto pin = Sha256Hex("body-feel-matrix/strike/1");
    const std::string source =
        R"({"schema":"luminumbra.body_profile.v1","id":"duel","revision":1,"rig":{"plan":"biped","authority":")" +
        pin +
        R"("},"physical":{"mass_g":80000,"media":["ground"],"materials":[1]},
"features":[{"id":"melee","module":63,"api":{"major":1,"minor":0},
"state":{"schema":1,"bytes":274},"phase":"action","queries":16,"events":16,
"writes":["constraint","cost"],"verbs":["handling.melee","handling.guard","module"],"params":{)" +
        (pair.scheme == FiveWay  ? R"("five_way_flag":1)"
         : pair.scheme == Simple ? R"("simple_flag":1)"
                                 : "") +
        R"(}},{"id":"stamina","module":3,"api":{"major":1,"minor":0},"phase":"cost"},
{"id":"motion.)" +
        std::string(pair.preset) +
        R"(","module":42,"api":{"major":1,"minor":0},"phase":"motion",
"state":{"schema":1,"bytes":52},"queries":8,
"writes":["root","posture","gait","camera","cost"]}]})";
    ProfileInputs inputs;
    inputs.rig = &rig;
    inputs.profile = source;
    inputs.rig_authority = pin;
    ProfileError error;
    std::shared_ptr<const BodyProfile> compiled;
    if (!CompileBodyProfile(inputs, compiled, error))
        throw std::runtime_error(error.message);
    return compiled;
}

// The strike clock of one owner, fed the same command as its body.
struct Strike {
    std::shared_ptr<const BodyProfile> profile;
    BodyState state;
    MeleeState melee;

    Strike(const Pair& pair, const BodyState& owner)
        : profile(StrikeProfile(pair)) {
        state.key = owner.key;
        state.session_epoch = owner.session_epoch;
        state.control_epoch = owner.control_epoch;
        state.stamina = 10000;
        if (!ReadMelee(*profile, state, melee) || !WriteMelee(*profile, melee, state))
            throw std::runtime_error("strike state");
    }

    void step(BodyIntentV1 command) {
        MeleeClock clock;
        if (!clock.Begin(*profile, state, luminumbra::game::BodyEffects{}.Rules()))
            throw std::runtime_error("strike begin");
        IntentLedger ledger(state, profile->verbs);
        command.key = state.key;
        command.session_epoch = state.session_epoch;
        command.control_epoch = state.control_epoch;
        command.tick = state.tick + 1;
        command.command_sequence = static_cast<std::uint32_t>(command.tick);
        if (ledger.Admit(command).status != AdmitStatus::Accepted)
            throw std::runtime_error("strike admission");
        const auto resolved =
            ledger.Resolve([&](const LegalityQuery& query) { return clock.Legal(query); });
        if (!clock.Decide(resolved))
            throw std::runtime_error("strike decision");
        melee = clock.state;
        state = resolved.next;
        if (!WriteMelee(*profile, melee, state))
            throw std::runtime_error("strike write");
    }
};

MeleePhase ExpectedPhase(const Pair& pair, int tick) {
    const int age = tick - kStrikeTick;
    if (age < 0 || age >= pair.ready)
        return MeleePhase::Ready;
    return age < pair.release    ? MeleePhase::Windup
           : age < pair.recovery ? MeleePhase::Release
                                 : MeleePhase::Recovery;
}

TEST(BodyAQualification, CourseFeelMatrix) {
    std::set<std::pair<std::string_view, MeleeScheme>> covered;
    for (const auto& pair : kPairs) {
        SCOPED_TRACE(testing::Message()
                     << pair.preset << " scheme " << static_cast<int>(pair.scheme));
        const auto ref = std::ranges::find(kPresets, pair.preset, &Reference::preset);
        ASSERT_NE(ref, kPresets.end());
        Course course(CompilePolicy(pair.preset), Standing(), [](std::uint64_t) {
            return std::vector{Box(1, {0, -500, 0}, {2500, 500, 40000})};
        });
        Luminumbra::Rendering::Camera camera{glm::vec3(0.0f)};
        LocalBodyHost host(camera, course.state(kPlayer));
        host.ProcessKeyInput(host.key(InputAction::MoveForward), GLFW_PRESS);
        host.ProcessKeyInput(host.key(InputAction::Sprint), GLFW_PRESS);
        Strike player(pair, course.state(kPlayer)), npc(pair, course.state(kNpc));
        int samples = 0;
        for (int tick = 1; tick <= 60; ++tick) {
            SCOPED_TRACE(tick);
            auto direct = Forward(true);
            if (tick == kStrikeTick) {
                const int key = host.key(InputAction::Melee);
                host.ProcessKeyInput(key, GLFW_PRESS);
                host.ProcessKeyInput(key, GLFW_RELEASE);
                direct = Press(direct, 1, verbs::kHandling, verbs::kMelee);
                direct.edges.back().sector = 1; // forward, as the keyed press sends
            }
            BodyIntentV1 keyed;
            int sent = 0;
            ASSERT_TRUE(
                host.Dispatch(static_cast<std::uint64_t>(tick), [&](const BodyIntentV1& intent) {
                    keyed = intent;
                    ++sent;
                    return true;
                }));
            ASSERT_EQ(sent, 1);
            course.step(keyed, direct);
            player.step(keyed);
            npc.step(direct);
            for (const auto& key : {kPlayer, kNpc}) {
                const auto& strike = key == kNpc ? npc : player;
                SCOPED_TRACE(key == kNpc ? "npc" : "player");
                EXPECT_EQ(course.state(key).velocity_mm_s[2],
                          Accelerated(ref->sprint, tick, ref->accel));
                EXPECT_EQ(strike.melee.phase, ExpectedPhase(pair, tick));
                // The body on the course swings by itself, by the scheme the game ships.
                if (pair.scheme == Directional) {
                    MeleeState own;
                    ASSERT_TRUE(ReadMelee(*course.policy->profile, course.state(key), own));
                    EXPECT_EQ(own.phase, ExpectedPhase(pair, tick));
                }
                ++samples;
            }
            if (HasFailure())
                return;
        }
        EXPECT_EQ(samples, 120);
        EXPECT_TRUE(covered.emplace(pair.preset, pair.scheme).second);
    }
    EXPECT_EQ(covered.size(), kPresets.size() * 3);
}
} // namespace
