#include "animation/RigCompanion.h"
#include "body/BodyCodec.h"
#include "core/EngineVersion.h"
#include "game/BodyEffects.h"

#include <gtest/gtest.h>

#include <stdexcept>

namespace {
using namespace luminumbra::body;
using namespace luminumbra::game;
namespace net = Luminumbra::Net;

constexpr BodyKey kOwner{BodyKind::Avatar, 17, 1};
constexpr BodyKey kOther{BodyKind::Creature, 17, 1};
constexpr std::uint16_t kModule = 63;

// Absolute release, recovery, ready, first illegal feint/cancel, buffer.
// Transcribed from the scheme table for a start at 100. Heavy has its own
// Simple rows. No production duration or phase helper computes these values.
struct Window {
    const char* motion;
    MeleeScheme scheme;
    bool heavy;
    int release, recovery, ready, cancel, buffer;
};
using enum MeleeScheme;
constexpr auto kWindows =
    std::to_array<Window>({{"balanced", Directional, false, 109, 115, 125, 107, 5},
                           {"agile", Directional, false, 107, 112, 120, 105, 4},
                           {"milsim", Directional, false, 111, 118, 130, 109, 6},
                           {"balanced", FiveWay, false, 110, 116, 125, 106, 6},
                           {"agile", FiveWay, false, 110, 116, 125, 106, 6},
                           {"milsim", FiveWay, false, 110, 116, 125, 106, 6},
                           {"balanced", Simple, false, 106, 110, 117, 103, 5},
                           {"agile", Simple, false, 106, 110, 117, 103, 4},
                           {"milsim", Simple, false, 106, 110, 117, 103, 6},
                           {"balanced", Simple, true, 112, 119, 131, 106, 5},
                           {"agile", Simple, true, 112, 119, 131, 106, 4},
                           {"milsim", Simple, true, 112, 119, 131, 106, 6}});

BodyEdge Press(std::uint8_t verb, std::uint8_t sector = 0) {
    BodyEdge e;
    e.verb_namespace = verbs::kHandling;
    e.verb = verb;
    e.sector = sector;
    return e;
}

BodyEdge Module(MeleeVerb verb, std::uint8_t sector = 0, std::uint32_t address = 0) {
    auto e = Press(static_cast<std::uint8_t>(verb), sector);
    e.verb_namespace = verbs::kModule;
    e.module = kModule;
    if (address)
        e.addressed = address;
    return e;
}

std::shared_ptr<const BodyProfile> Profile(const Window& w) {
    RigGeometry rig;
    rig.envelope = {1800000, 150000, 350000};
    const auto pin = Sha256Hex("melee-clock/biped/1800/150/350");
    const std::string source =
        R"({"schema":"luminumbra.body_profile.v1","id":"duel","revision":1,)"
        R"("rig":{"plan":"biped","authority":")" +
        pin +
        R"("},)"
        R"("physical":{"mass_g":80000,"media":["ground"],"materials":[1]},)"
        R"("features":[{"id":"melee","module":63,"api":{"major":1,"minor":0},)"
        R"("state":{"schema":1,"bytes":274},"phase":"action","queries":16,"events":16,)"
        R"("writes":["constraint","cost"],"verbs":["handling.melee","handling.guard","module"],)"
        R"("params":{)" +
        (w.scheme == FiveWay  ? R"("five_way_flag":1)"
         : w.scheme == Simple ? R"("simple_flag":1)"
                              : "") +
        R"(}},)"
        R"({"id":"stamina","module":3,"api":{"major":1,"minor":0},"phase":"cost"},)"
        R"({"id":"motion.)" +
        w.motion +
        R"(","module":42,"api":{"major":1,"minor":0},)"
        R"("phase":"motion","state":{"schema":1,"bytes":52},"queries":8,)"
        R"("writes":["root","posture","gait","camera","cost"]}]})";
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

struct Timeline {
    const BodyProfile& profile;
    BodyState state;
    MeleeState s;
    MeleeClock clock;
    std::uint64_t commands = 17, digest = 17;
    std::uint32_t sequence = 0;
    int now = 99;

    explicit Timeline(const BodyProfile& p)
        : profile(p) {
        state.key = kOwner;
        state.stamina = 10000;
        if (!ReadMelee(profile, state, s))
            throw std::runtime_error("melee profile");
        state.tick = 99;
    }

    EdgeStatus Tick(std::vector<BodyEdge> edges = {}, std::int16_t yaw = 0) {
        if (!WriteMelee(profile, s, state) || !clock.Begin(profile, state, BodyEffects{}.Rules()))
            throw std::runtime_error("begin at " + std::to_string(now));
        ++now;
        SCOPED_TRACE(testing::Message() << "tick " << now << " avatar 17 edge " << sequence);
        IntentLedger ledger(state, profile.verbs);
        BodyIntentV1 command;
        command.key = state.key;
        command.tick = state.tick + 1;
        command.look_yaw = yaw;
        command.command_sequence = static_cast<std::uint32_t>(now);
        for (auto& e : edges)
            e.sequence = ++sequence;
        command.edges = edges;
        const auto bytes =
            net::EncodeBodyCommand({command.command_sequence, command.tick, 0, {command}, {}});
        net::BodyCommandEnvelope packet;
        if (!net::DecodeBodyCommand(bytes, packet) || packet.commands.size() != 1 ||
            ledger.Admit(packet.commands.front()).status != AdmitStatus::Accepted)
            throw std::runtime_error("wire admission");
        detail::fold(commands, HashBytes(bytes));
        auto resolved = ledger.Resolve([&](const LegalityQuery& q) { return clock.Legal(q); });
        if (!clock.Decide(resolved))
            throw std::runtime_error("decision");
        s = clock.state;
        state = resolved.next;
        state.stamina = static_cast<std::uint16_t>(state.stamina - clock.debit());
        std::vector<std::uint8_t> encoded;
        BodyState restored;
        if (!WriteMelee(profile, s, state) || !EncodeState(state, encoded).ok() ||
            !DecodeState(encoded, restored).ok() || !ReadMelee(profile, restored, s))
            throw std::runtime_error("continuation at " + std::to_string(now));
        EXPECT_EQ(s, clock.state);
        detail::fold(digest, HashBytes(encoded));
        state = std::move(restored);
        return resolved.receipts.empty() ? EdgeStatus::Pending : resolved.receipts.back().status;
    }
    EdgeStatus At(int tick, BodyEdge edge) {
        while (now + 1 < tick)
            Tick();
        return Tick({edge});
    }
    void Until(int tick) {
        while (now < tick)
            Tick();
    }
};

void Bounds(const Window& w, const Timeline& start) {
    for (int delta : {-1, 0}) {
        auto cancel = start;
        const auto verb = w.scheme == FiveWay ? MeleeVerb::Cancel : MeleeVerb::Feint;
        EXPECT_EQ(cancel.At(w.cancel + delta, Module(verb, 0, 1)),
                  delta ? EdgeStatus::Started : EdgeStatus::Refused);
        if (delta) {
            cancel.Until(w.cancel + 1);
            EXPECT_EQ(cancel.s.phase, MeleePhase::Reset);
            cancel.Tick();
            EXPECT_EQ(cancel.s.phase, MeleePhase::Ready);
        }
        auto buffered = start;
        buffered.At(w.ready - w.buffer + 1 + delta, Press(verbs::kMelee, 2));
        buffered.Until(w.ready - 1);
        EXPECT_EQ(buffered.s.phase, MeleePhase::Recovery);
        EXPECT_EQ(buffered.Tick(), delta ? EdgeStatus::Refused : EdgeStatus::Started);
        EXPECT_EQ(buffered.s.action, delta ? 0u : 2u);
        auto guard = start;
        guard.At(w.ready - 3 + delta, Press(verbs::kGuard));
        EXPECT_EQ(guard.s.guard, delta ? 0u : 2u);
        guard.Until(w.ready - 3);
        EXPECT_EQ(guard.s.guard, 2u);
        auto morph = start;
        EXPECT_EQ(morph.At(w.release - 2 + delta, Module(MeleeVerb::Morph, 3, 1)),
                  w.scheme == Directional && delta ? EdgeStatus::Started : EdgeStatus::Refused);
        if (w.scheme == Directional && delta) {
            EXPECT_EQ(morph.s.action, 1u);
            EXPECT_EQ(morph.s.sector, 3);
            EXPECT_EQ(morph.state.stamina, 9500);
        }
        auto correction = start;
        EXPECT_EQ(correction.At(104 + delta, Module(MeleeVerb::Correct, 4, 1)),
                  w.scheme == FiveWay && delta ? EdgeStatus::Started : EdgeStatus::Refused);
        auto chain = start;
        ASSERT_TRUE(chain.s.Record({kOther, 0}));
        EXPECT_EQ(chain.At(w.ready - 4 + delta, Module(MeleeVerb::Chain, 3, 1)),
                  w.scheme == FiveWay && !delta ? EdgeStatus::Started : EdgeStatus::Refused);
        chain.Until(w.ready);
        EXPECT_EQ(chain.s.action, w.scheme == FiveWay && !delta ? 2u : 0u);
    }
    auto release = start;
    EXPECT_EQ(release.At(w.release, Module(MeleeVerb::Feint, 0, 1)), EdgeStatus::Refused);
    auto early = start;
    EXPECT_EQ(early.At(101, Module(MeleeVerb::Morph, 2, 1)),
              w.scheme == Directional ? EdgeStatus::Started : EdgeStatus::Refused);
    EXPECT_EQ(early.At(102, Module(MeleeVerb::Morph, 3, 1)), EdgeStatus::Refused);
    auto wrong = start;
    wrong.sequence = 2;
    EXPECT_EQ(wrong.At(101, Module(MeleeVerb::Feint, 0, 2)), EdgeStatus::Refused);
}

void Defenses(const Window& w, const BodyProfile& p) {
    Timeline guard(p);
    EXPECT_EQ(guard.At(100, Press(verbs::kGuard)), EdgeStatus::Started);
    for (int tick = 100; tick <= 104; ++tick) {
        guard.Until(tick);
        SCOPED_TRACE(tick);
        EXPECT_EQ(guard.s.Defend(1),
                  tick >= 103                         ? Defense::Block
                  : w.scheme == FiveWay && tick < 102 ? Defense::Perfect
                                                      : Defense::Parry);
        EXPECT_EQ(guard.s.Defend(2), tick >= 103 ? Defense::Block : Defense::Parry);
    }
    auto up = Press(verbs::kGuard);
    up.direction = EdgeDirection::Up;
    guard.Tick({up});
    EXPECT_EQ(guard.s.Defend(1), Defense::Open);
    Timeline tap(p);
    tap.Tick({Press(verbs::kGuard), up});
    EXPECT_NE(tap.s.Defend(1), Defense::Open);
    tap.Tick();
    EXPECT_EQ(tap.s.Defend(1), Defense::Open);
    Timeline parry(p);
    parry.At(100, Press(verbs::kGuard));
    parry.s.Parried(1);
    for (int tick : {101, 102, 103, 104, 105}) {
        auto reply = parry;
        EXPECT_EQ(reply.At(tick, Press(verbs::kMelee, 1)), EdgeStatus::Started);
        EXPECT_EQ(reply.s.variant, tick <= 104 ? Strike::Riposte : Strike::Light);
        const int normal = w.scheme == Simple ? 6 : w.release - 100;
        EXPECT_EQ(reply.s.windup, normal - (tick <= 104 ? 2 : 0));
        EXPECT_EQ(reply.s.reply, 0);
        auto master = parry;
        const bool allowed = w.scheme == FiveWay && tick <= 102;
        EXPECT_EQ(master.At(tick, Module(MeleeVerb::Counter, 4)),
                  allowed ? EdgeStatus::Started : EdgeStatus::Refused);
        if (allowed) {
            EXPECT_EQ(master.s.variant, Strike::Master);
            EXPECT_EQ(master.s.windup, 8);
            EXPECT_EQ(master.Tick({Module(MeleeVerb::Counter, 4)}), EdgeStatus::Refused);
        }
    }
    EXPECT_EQ(parry.At(101, Module(MeleeVerb::Counter, 2)), EdgeStatus::Refused);
}

TEST(MeleePhaseAndContactOracle, Windows) {
    std::uint64_t commands = 17, states = 17;
    for (const auto& w : kWindows) {
        SCOPED_TRACE(testing::Message() << w.motion << " scheme " << static_cast<int>(w.scheme)
                                        << " heavy " << w.heavy);
        const auto p = Profile(w);
        const auto attack = w.heavy ? Module(MeleeVerb::Heavy) : Press(verbs::kMelee, 1);
        Timeline run(*p), repeat(*p);
        ASSERT_EQ(run.At(100, attack), EdgeStatus::Started);
        ASSERT_EQ(repeat.At(100, attack), EdgeStatus::Started);
        const auto start = run;
        for (int t = 100; t <= w.ready; ++t) {
            SCOPED_TRACE(t);
            run.Until(t);
            repeat.Until(t);
            const auto expected = t < w.release    ? MeleePhase::Windup
                                  : t < w.recovery ? MeleePhase::Release
                                  : t < w.ready    ? MeleePhase::Recovery
                                                   : MeleePhase::Ready;
            EXPECT_EQ(run.s.phase, expected);
            EXPECT_EQ(run.s.elapsed,
                      t - (t < w.release    ? 100
                           : t < w.recovery ? w.release
                           : t < w.ready    ? w.recovery
                                            : w.ready));
            EXPECT_EQ(run.digest, repeat.digest);
            EXPECT_EQ(run.commands, repeat.commands);
        }
        detail::fold(commands, run.commands);
        detail::fold(states, run.digest);
        if (w.scheme == Directional) {
            Timeline simultaneous(*p);
            EXPECT_EQ(simultaneous.Tick({attack, Module(MeleeVerb::Morph, 2, 1)}),
                      EdgeStatus::Refused);
            EXPECT_EQ(simultaneous.s.variant, Strike::Light);
            EXPECT_EQ(simultaneous.state.stamina, 9700);
        }
        Bounds(w, start);
        Defenses(w, *p);
        Timeline tired(*p);
        tired.state.stamina = 1499;
        tired.At(100, attack);
        tired.Until(w.ready + 1);
        EXPECT_EQ(tired.s.phase, MeleePhase::Recovery);
        tired.Tick();
        EXPECT_EQ(tired.s.phase, MeleePhase::Ready);
        if (w.scheme == FiveWay) {
            auto late = start;
            ASSERT_TRUE(late.s.Record({kOther, 0}));
            EXPECT_EQ(late.At(125, Module(MeleeVerb::Chain, 3, 1)), EdgeStatus::Refused);
            auto miss = start;
            EXPECT_EQ(miss.At(121, Module(MeleeVerb::Chain, 3, 1)), EdgeStatus::Refused);
            auto wrong = start;
            ASSERT_TRUE(wrong.s.Record({kOther, 0}));
            EXPECT_EQ(wrong.At(121, Module(MeleeVerb::Chain, 2, 1)), EdgeStatus::Refused);
            EXPECT_EQ(wrong.At(122, Module(MeleeVerb::Chain, 3, 1)), EdgeStatus::Refused);
            auto c = start;
            for (const auto tick : {124, 149}) {
                ASSERT_TRUE(c.s.Record({kOther, 0}));
                EXPECT_EQ(c.At(tick, Module(MeleeVerb::Chain, tick == 124 ? 3 : 5, c.s.action)),
                          EdgeStatus::Started);
                // The saved chain would start on this boundary if the body were still up.
                BodyLoad down;
                down.condition.down = true;
                MeleeClock stopped;
                ASSERT_TRUE(stopped.Begin(*p, c.state, BodyEffects{}.Rules(), down));
                EXPECT_EQ(stopped.state.phase, MeleePhase::Ready);
                EXPECT_EQ(stopped.state.follow, 0u);
                EXPECT_EQ(stopped.state.hit_count, 0u);
                EXPECT_EQ(stopped.debit(), 0u);
                auto staggered = c;
                staggered.s.React(Reaction::Stagger, 8, false, false);
                staggered.Tick();
                EXPECT_EQ(staggered.s.phase, MeleePhase::Ready);
                c.Tick();
                EXPECT_EQ(c.s.link, tick == 124 ? 2 : 3);
            }
            EXPECT_EQ(c.At(174, Module(MeleeVerb::Chain, 1, 3)), EdgeStatus::Refused);
            Timeline stance(*p);
            EXPECT_EQ(stance.At(100, Module(MeleeVerb::Select, 5)), EdgeStatus::Started);
            EXPECT_EQ(stance.s.stance, 5);
            EXPECT_EQ(stance.At(101, Press(verbs::kMelee, 6)), EdgeStatus::Refused);
        }
        auto bad = run.state;
        bad.modules.front().bytes.pop_back();
        EXPECT_FALSE(ReadMelee(*p, bad, run.s));
    }
    EXPECT_EQ(commands, 3963383330077307838ULL);
    EXPECT_EQ(states, 17067183813291498980ULL);
    testing::Test::RecordProperty("Seed", "17");
    testing::Test::RecordProperty("Build", std::string(luminumbra::core::kEngineVersionString));
    testing::Test::RecordProperty("Commands", std::to_string(commands));
    testing::Test::RecordProperty("States", std::to_string(states));
}
} // namespace
