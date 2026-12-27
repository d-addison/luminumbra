#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/replay/BodyTrace.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>

namespace {
using namespace luminumbra::body;
namespace net = Luminumbra::Net;
namespace replay = Luminumbra::Replay;
using Preset = BipedPreset;
constexpr BodyKey kOwner{BodyKind::Avatar, 1, 1};
constexpr BodyKey kOther{BodyKind::Creature, 1, 1};
constexpr BodyKey kGuest{BodyKind::Avatar, 2, 1};

auto Boot() {
    Luminumbra::world::AuthorityBootDescriptor boot;
    boot.authority_rules_revision = 20;
    boot.system_config_identity = "body.trace.fixture.v1";
    boot.resolved_world_seed = 424242;
    boot.bodies = replay::MakeBodyReplayBoot(boot.authority_rules_revision,
                                             {{3, kOther, true, {6000, 0, 0}, {}},
                                              {2, kGuest, false, {3000, 0, 0}, {}},
                                              {1, kOwner, false, {}, {}}});
    return boot;
}

net::BodyPredictionProxy View(std::uint64_t tick) {
    net::BodyPredictionProxy proxy{{17, 41, tick < 12 ? 97u : 98u}, {}};
    SweepCandidate floor;
    floor.kind = floor.target.kind = CandidateKind::Box;
    floor.priority = Obstruction::Solid;
    floor.target.geometry = detail::SolidId({1, 1, 0}, 0);
    floor.origin_mm = {0, -500, 0};
    floor.half_mm = {50000, 500, 50000};
    auto wall = floor;
    wall.target.geometry.primary = 2;
    wall.origin_mm = {0, 1000, 2200};
    wall.half_mm = {1800, 1000, 5};
    proxy.candidates = {wall, floor};
    return proxy;
}

BodyIntentV1 Command(std::uint64_t tick) {
    BodyIntentV1 cmd;
    cmd.key = kOwner;
    cmd.session_epoch = cmd.control_epoch = 1;
    cmd.tick = tick;
    cmd.command_sequence = static_cast<std::uint32_t>(tick);
    if (tick > 1) {
        cmd.axes[1] = kAxisMax;
        cmd.pace = UINT16_MAX;
    }
    if (tick == 2 || tick == 9) {
        for (const auto seq :
             tick == 2 ? std::vector<unsigned>{1, 2, 3} : std::vector<unsigned>{4}) {
            auto& edge = cmd.edges.emplace_back();
            edge.sequence = seq;
            edge.verb_namespace = verbs::kHandling;
            edge.verb = verbs::kUse;
        }
    }
    return cmd;
}

replay::BodyTickRecord Input(std::uint64_t tick) {
    replay::BodyTickRecord input;
    input.tick = tick;
    input.policy_epoch = tick < 3 ? 1 : 2;
    auto& owner = input.sources.emplace_back();
    owner.key = kOwner;
    owner.source = 1;
    owner.commands.push_back(Command(tick));
    auto& guest = input.sources.emplace_back();
    guest.key = kGuest;
    guest.source = 2;
    if (tick == 7) {
        auto late = Command(6);
        late.key = kGuest;
        auto& edge = late.edges.emplace_back();
        edge.sequence = 1;
        edge.verb_namespace = verbs::kHandling;
        edge.verb = verbs::kGuard;
        guest.commands.push_back(late);
    }
    auto& ai = input.sources.emplace_back();
    ai.key = kOther;
    ai.source = 3;
    return input;
}

const ProfileOffer& Offer(const ProfileEpoch& epochs) {
    const auto& staged = epochs.offer();
    if (!staged.has_value())
        throw std::logic_error("missing staged profile");
    return staged.value();
}

struct Documents {
    RigGeometry rig;
    std::string pin = Sha256Hex("test rig");
    std::string modules = Sha256Hex("trusted binaries");
    std::string json;
    Documents() {
        rig.envelope = {1800000, 150000, 350000};
    }
    ProfileInputs Input(unsigned revision, unsigned bytes = 4, unsigned module = 1) {
        json = R"({"schema":"luminumbra.body_profile.v1","id":"test","revision":)" +
               std::to_string(revision) + R"(,"rig":{"plan":"biped","authority":")" + pin +
               R"("},"physical":{"mass_g":80000},"features":[{"id":"test","module":)" +
               std::to_string(module) +
               R"(,"api":{"major":1,"minor":0},"state":{"schema":1,"bytes":)" +
               std::to_string(bytes) + R"(},"phase":"motion","params":{"use_ticks":6}}]})";
        ProfileInputs input{};
        input.profile = json;
        input.rig = &rig;
        input.rig_authority = pin;
        input.mode =
            R"({"schema":"luminumbra.body_restriction.v1","id":"mode","assist_max_ppm":400000})";
        input.server =
            R"({"schema":"luminumbra.body_restriction.v1","id":"server","assist_max_ppm":100000})";
        return input;
    }
};

BodyRegistry Roster() {
    const auto descriptor = Boot();
    if (!descriptor.bodies.has_value())
        throw std::logic_error("missing spawn roster");
    const auto& boot = descriptor.bodies.value();
    BodyRegistry registry;
    registry.Add(replay::detail::SpawnBody(boot, boot.roster.front(), {}));
    return registry;
}

void CheckCompatibility() {
    Documents docs;
    {
        ProfileEpoch epochs(docs.Input(1), docs.modules);
        auto roster = Roster();
        auto result =
            epochs.Step(roster, 1, [&](BodyRegistry&, const EpochBoundary&, StepHooks& hooks) {
                hooks.settle = [&](const BodyKey&, const BodyState&) {
                    EXPECT_EQ(epochs.Stage(2, docs.Input(2), docs.modules).rule, "epoch.mid_tick");
                    return true;
                };
                return true;
            });
        EXPECT_EQ(result.step.status, StepStatus::Published);
        EXPECT_FALSE(epochs.offer().has_value());
    }
    {
        ProfileEpoch epochs(docs.Input(1), docs.modules);
        EXPECT_EQ(epochs.Stage(1, docs.Input(2), Sha256Hex("other binary")).rule,
                  "restart.native modules");
        EXPECT_FALSE(epochs.offer().has_value());
    }
    {
        ProfileEpoch epochs(docs.Input(1), docs.modules);
        EXPECT_EQ(epochs.current().profile->policy.assist_max_ppm, 100000);
        EXPECT_EQ(epochs.Stage(1, docs.Input(2, 5), docs.modules).rule, "restart.state layout");
        EXPECT_EQ(epochs.Stage(1, docs.Input(2, 4, 2), docs.modules).rule, "restart.modules");
        docs.rig.envelope.radius += 1000;
        EXPECT_EQ(epochs.Stage(1, docs.Input(2), docs.modules).rule, "restart.shape");
        docs.rig.envelope.radius -= 1000;
        docs.rig.roles.resize(1);
        EXPECT_EQ(epochs.Stage(1, docs.Input(2), docs.modules).rule, "restart.rig");
        docs.rig.roles.clear();
        auto override = docs.Input(2);
        override.server = {};
        EXPECT_EQ(epochs.Stage(1, override, docs.modules).rule, "restriction.session");
        EXPECT_FALSE(epochs.offer().has_value());
    }
    {
        ProfileEpoch epochs(docs.Input(1), docs.modules);
        auto roster = Roster();
        auto& entry = *roster.Find(kOwner);
        auto state = entry.ledger.state();
        state.action_id = 17;
        state.stamina = 9000;
        entry.ledger = IntentLedger(state);
        for (unsigned tick : {1u, 2u}) {
            ASSERT_TRUE(epochs.Stage(tick, docs.Input(tick + 1), docs.modules).rule.empty());
            const auto step = epochs.Step(roster, tick, [&](auto&, const auto& view, auto&) {
                EXPECT_EQ(epochs.current().epoch, tick);
                EXPECT_EQ(view.current.epoch, tick + 1);
                EXPECT_EQ(view.Action(kOwner).profile->revision, 1u);
                return true;
            });
            ASSERT_TRUE(step.activated);
            EXPECT_EQ(roster.Find(kOwner)->ledger.state().stamina, 9000);
        }
    }
}

void CheckAdmission() {
    Documents docs;
    const auto only = [](BodyRegistry&, const EpochBoundary&, StepHooks&) {
        return true;
    };
    const auto predictionForOwner = [] {
        auto prediction = std::make_shared<net::BodyPrediction>(Roster(), kOwner, 1, View);
        EXPECT_EQ(prediction->RecordInput(Command(1)), net::PredictionStatus::Predicted);
        return prediction;
    };
    for (const auto& reason : {"peer.refused", "peer.missing", "peer.mismatch"}) {
        SCOPED_TRACE(reason);
        auto prediction = predictionForOwner();
        const auto peers = std::to_array<ProfilePeer>({{2, {}}, {1, prediction}});
        ProfileEpoch epochs(docs.Input(1), docs.modules, peers);
        auto roster = Roster();
        const auto before = epochs.current().profile;
        ASSERT_TRUE(epochs.Stage(1, docs.Input(2), docs.modules).rule.empty());
        auto offer = Offer(epochs);
        EXPECT_TRUE(epochs.Admit(1, offer).rule.empty());
        if (std::string_view(reason) == "peer.refused") {
            EXPECT_EQ(epochs.Admit(2, offer, "asset unavailable").rule, reason);
            EXPECT_EQ(epochs.Admit(2, offer).rule, reason);
        } else if (std::string_view(reason) == "peer.mismatch") {
            offer.authority[0] ^= 1;
            EXPECT_EQ(epochs.Admit(2, offer).rule, reason);
        }
        auto result = epochs.Step(roster, 1, only);
        EXPECT_EQ(result.refusal.rule, reason);
        EXPECT_EQ(result.step.status, StepStatus::Published);
        EXPECT_FALSE(result.activated);
        EXPECT_EQ(epochs.current().profile, before);
        EXPECT_EQ(epochs.current().epoch, 1u);
        EXPECT_EQ(prediction->buffered(), 1u);
    }
    {
        auto prediction = predictionForOwner();
        const auto peers = std::to_array<ProfilePeer>({{2, {}}, {1, prediction}});
        ProfileEpoch epochs(docs.Input(1), docs.modules, peers);
        auto roster = Roster();
        const auto boot = Boot();
        if (!boot.bodies.has_value())
            FAIL() << "missing guest roster";
        ASSERT_TRUE(
            roster.Add(replay::detail::SpawnBody(*boot.bodies, boot.bodies->roster.at(1), {})));
        ASSERT_TRUE(epochs.Stage(2, docs.Input(2), docs.modules).rule.empty());
        for (auto id : {2u, 1u})
            ASSERT_TRUE(epochs.Admit(id, Offer(epochs)).rule.empty());
        EXPECT_FALSE(epochs.Step(roster, 1, only).activated);
        EXPECT_EQ(epochs.current().epoch, 1u);
        const auto before = HashRegistry(roster);
        auto removed = epochs.Step(
            roster, 2, [](auto& scratch, const auto&, auto&) { return scratch.Remove(kOwner); });
        EXPECT_EQ(removed.refusal.rule, "epoch.roster");
        EXPECT_EQ(HashRegistry(roster), before);
        const auto partial = epochs.Step(roster, 2, [](auto&, const auto&, StepHooks& hooks) {
            hooks.eligible = [](const BodyKey& key) {
                return key != kGuest;
            };
            return true;
        });
        EXPECT_EQ(partial.refusal.rule, "epoch.incomplete");
        EXPECT_TRUE(partial.step.published.empty());
        EXPECT_EQ(partial.step.outcomes.front().disposition, BodyDisposition::Refused);
        EXPECT_EQ(HashRegistry(roster), before);
        const auto failed =
            epochs.Step(roster, 2, [](auto&, const EpochBoundary& view, StepHooks& hooks) {
                EXPECT_EQ(view.current.epoch, 2u);
                hooks.settle = [](const auto&, const auto&) {
                    return false;
                };
                return true;
            });
        EXPECT_EQ(failed.step.reason, RefusalReason::Settle);
        EXPECT_EQ(HashRegistry(roster), before);
        EXPECT_EQ(epochs.current().epoch, 1u);
        EXPECT_EQ(prediction->buffered(), 1u);
        ASSERT_TRUE(epochs.Step(roster, 2, only).activated);
        EXPECT_EQ(epochs.current().epoch, 2u);
        EXPECT_EQ(prediction->buffered(), 0u);
        EXPECT_TRUE(prediction->suspended());
        EXPECT_EQ(prediction->resets(), 1u);
        EXPECT_EQ(epochs.Stage(2, docs.Input(3), docs.modules).rule, "epoch.tick");
    }
}

void CheckRefusedTrace() {
    const auto peers = std::to_array<ProfilePeer>({{1, {}}, {2, {}}});
    replay::BodyTracePlayer shared(Boot(), Preset::Balanced, true, true, peers);
    replay::BodyTracePlayer unchanged(Boot(), Preset::Balanced, false);
    ASSERT_TRUE(shared.Stage(3, {2, 5000}).rule.empty());
    const auto offer = Offer(shared.epochs());
    EXPECT_TRUE(shared.Admit(1, offer).rule.empty());
    EXPECT_EQ(shared.Admit(2, offer, "missing pin").rule, "peer.refused");
    std::string error;
    for (std::uint64_t tick = 1; tick <= 4; ++tick) {
        auto input = Input(tick);
        input.policy_epoch = 1;
        ASSERT_TRUE(shared.Advance(input, View(tick), error)) << error;
        ASSERT_TRUE(unchanged.Advance(input, View(tick), error)) << error;
        EXPECT_EQ(shared.digest(), unchanged.digest());
        EXPECT_EQ(shared.epochs().current().epoch, 1u);
        EXPECT_FALSE(shared.trace().frames.back().edit.has_value());
        EXPECT_TRUE(shared.last().disposed.empty());
        if (tick == 3) {
            EXPECT_EQ(shared.last().refusal.rule, "peer.refused");
            EXPECT_EQ(shared.registry().Find(kOwner)->ledger.state().ledger.queue.size(), 2u);
        }
    }
    EXPECT_FALSE(shared.epochs().offer().has_value());
}

TEST(BodyProfileEpoch, Atomic) {
    CheckCompatibility();
    CheckAdmission();
    CheckRefusedTrace();
    replay::BodyTracePlayer run(Boot(), Preset::Balanced, true);
    ASSERT_TRUE(run.Stage(3, {2, 5000}).rule.empty());
    std::string error;
    for (std::uint64_t tick = 1; tick <= 11; ++tick) {
        SCOPED_TRACE(tick);
        ASSERT_TRUE(run.Advance(Input(tick), View(tick), error)) << error;
        const auto& state = run.registry().Find(kOwner)->ledger.state();
        EXPECT_EQ(run.epochs().current().epoch, tick < 3 ? 1u : 2u);
        EXPECT_EQ(state.stamina, tick < 2 ? 10000 : tick < 9 ? 9900 : 9800);
        EXPECT_EQ(state.action_id, tick >= 2 && tick < 7 ? 1u : tick == 9 ? 4u : 0u);
        EXPECT_EQ(run.owners().front().action_revision, tick <= 7 ? 1u : 2u);
        EXPECT_EQ(run.owners().front().duration, tick <= 7 ? 6 : 2);
        EXPECT_EQ(state.ledger.queue.size(), tick == 2 ? 2u : 0u);
        if (tick == 3) {
            ASSERT_TRUE(run.last().activated);
            ASSERT_EQ(run.last().disposed.size(), 2u);
            EXPECT_EQ(state.ledger.receipt_cursor, 3u);
            for (const auto& item : run.last().disposed) {
                EXPECT_EQ(item.owner, kOwner);
                EXPECT_EQ(item.receipt.status, EdgeStatus::Refused);
                EXPECT_EQ(item.receipt.reason, EdgeReason::HostRefused);
                EXPECT_EQ(item.receipt.host_code, kProfileChanged);
                EXPECT_EQ(item.receipt.tick, 3u);
                EXPECT_EQ(item.receipt.deadline, 7u);
            }
        } else {
            EXPECT_TRUE(run.last().disposed.empty());
        }
    }
}

constexpr std::uint64_t kTicks = 36;

void RecordAndCompare(replay::BodyTracePlayer& capture) {
    const auto boot = Boot();
    replay::BodyTracePlayer off(boot, Preset::Balanced, false, true);
    ASSERT_TRUE(capture.Stage(3, {2, 5000}).rule.empty());
    ASSERT_TRUE(off.Stage(3, {2, 5000}).rule.empty());
    std::string error;
    auto too_many = Input(1);
    too_many.sources.resize(replay::kBodyReplayOwners + 1);
    EXPECT_FALSE(capture.Advance(too_many, View(1), error));
    EXPECT_EQ(capture.work().sources.attempted, 65u);
    EXPECT_EQ(capture.work().sources.rejected, 65u);
    EXPECT_EQ(capture.work().sources.accepted, 0u);
    EXPECT_EQ(capture.epochs().tick(), 0u);
    auto conflict = View(1);
    conflict.candidates.push_back(conflict.candidates.front());
    ++conflict.candidates.back().origin_mm[0];
    EXPECT_FALSE(capture.Advance(Input(1), conflict, error));
    EXPECT_EQ(error, "trace.view at tick 1");
    for (std::uint64_t tick = 1; tick <= kTicks; ++tick) {
        SCOPED_TRACE(tick);
        auto input = Input(tick);
        auto proxy = View(tick);
        ASSERT_TRUE(capture.Advance(input, proxy, error)) << error;
        std::ranges::reverse(input.sources);
        std::ranges::reverse(proxy.candidates);
        ASSERT_TRUE(off.Advance(input, proxy, error)) << error;
        EXPECT_EQ(capture.digest(), off.digest());
        EXPECT_EQ(capture.owners(), off.owners());
        const auto& step = capture.last().step;
        EXPECT_EQ(step.visits, off.last().step.visits);
        ASSERT_EQ(step.published.size(), 3u);
        ASSERT_EQ(step.visits.size(), 27u);
        for (std::size_t i = 0; i < step.visits.size(); ++i) {
            EXPECT_EQ(step.visits[i].stage, static_cast<StepStage>(i / 3));
            EXPECT_EQ(step.visits[i].key, step.published[i % 3].key);
        }
        for (const auto& pub : step.published) {
            SCOPED_TRACE(pub.key.id);
            std::vector<std::uint8_t> on_bytes, off_bytes;
            ASSERT_TRUE(EncodeState(pub.state, on_bytes).ok());
            ASSERT_TRUE(EncodeState(off.registry().Find(pub.key)->ledger.state(), off_bytes).ok());
            EXPECT_EQ(on_bytes, off_bytes);
        }
    }
    EXPECT_TRUE(off.trace().frames.empty());
    const auto& trace = capture.trace();
    ASSERT_EQ(trace.frames.size(), kTicks);
    EXPECT_TRUE(trace.frames.at(2).edit.has_value()) << "trace.edit at tick 3";
    EXPECT_EQ(trace.frames.at(2).action_revisions, (std::vector<std::uint32_t>{1, 2, 2}));
    ASSERT_EQ(trace.frames.at(6).input.sources[1].late_receipts.size(), 2u);
    EXPECT_EQ(trace.frames.at(11).view.fields, 98u);
    EXPECT_EQ(trace.boot.resolved_world_seed, 424242u);
    EXPECT_EQ(trace.boot, boot);
}

void RejectBrokenTraces(const replay::BodyTrace& trace) {
    const auto& boot = trace.boot;
    std::string error;
    auto broken = trace;
    broken.frames.at(2).edit.reset();
    broken.frames.at(2).profiles.clear();
    replay::BodyTracePlayer reject(boot, Preset::Balanced, false);
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.edit at tick 3");
    EXPECT_EQ(reject.epochs().tick(), 0u);
    broken = trace;
    broken.frames.erase(broken.frames.begin() + 2);
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.tick at tick 3");
    broken = trace;
    ++broken.boot.resolved_world_seed;
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.boot");
    broken = trace;
    ++broken.frames.front().view.fields;
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.view at tick 1");
    broken = trace;
    broken.frames.front().geometry ^= 1;
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.view at tick 1");
    broken = trace;
    broken.profiles.front() ^= 1;
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.profiles");
    // A trace made under the movement rules before the slower crouch and crawl names the
    // same profiles, but other biped rules in its module set.
    broken = trace;
    ASSERT_GT(broken.profiles.size(), 64u);
    const auto earlier = Sha256Hex("grants.v1:patrol.v1:biped.v1:stamina.v1:use.v1");
    ASSERT_EQ(earlier.size(), 64u);
    ASSERT_NE(broken.profiles.substr(0, 64), earlier);
    broken.profiles.replace(0, 64, earlier);
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.profiles");
    broken = trace;
    broken.build.clear();
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.build");
    broken = trace;
    ++broken.frames.front().input.sources.back().ai_digest;
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.ai at tick 1 owner 2/1/1");
    broken = trace;
    broken.frames.at(2).action_revisions[0] = 2;
    EXPECT_FALSE(reject.Play(broken, View, error));
    EXPECT_EQ(error, "trace.action_revision at tick 3 owner 1/1/1");
    EXPECT_EQ(reject.epochs().tick(), 2u);
}

TEST(BodyProfileEpoch, Trace) {
    const auto boot = Boot();
    replay::BodyTracePlayer capture(boot, Preset::Balanced, true);
    ASSERT_NO_FATAL_FAILURE(RecordAndCompare(capture));
    const auto& trace = capture.trace();
    RejectBrokenTraces(trace);
    std::string error;
    const auto encoded = replay::EncodeBodyTrace(trace);
    ASSERT_FALSE(encoded.empty());
    replay::BodyTrace decoded;
    EXPECT_FALSE(replay::DecodeBodyTrace(encoded + "x", decoded, error));
    EXPECT_FALSE(replay::DecodeBodyTrace(encoded.substr(0, encoded.size() - 1), decoded, error));
    ASSERT_TRUE(replay::DecodeBodyTrace(encoded, decoded, error)) << error;
    EXPECT_EQ(replay::EncodeBodyTrace(decoded), encoded);
    const auto reversed = [](std::uint64_t tick) {
        auto view = View(tick);
        std::ranges::reverse(view.candidates);
        return view;
    };
    struct Golden {
        Preset preset;
        std::uint64_t digest;
        int first_speed;
        int distance;
    };
    // Ten full walk inputs after grounding. Integrate the two linear pieces
    // through (0,0), (A/2,2V/3) and (A,V), rounding each speed before summing.
    // The digests cover gait_phase, which follows the stride length of each preset.
    constexpr auto goldens =
        std::to_array<Golden>({{Preset::Balanced, 3489278731819597300ULL, 600, 860},
                               {Preset::Agile, 15629351087027063804ULL, 933, 1120},
                               {Preset::Milsim, 16702675616499583417ULL, 400, 633}});
    for (const auto& golden : goldens) {
        SCOPED_TRACE(static_cast<unsigned>(golden.preset));
        replay::BodyTracePlayer a(boot, golden.preset, false);
        replay::BodyTracePlayer b(boot, golden.preset, false, true);
        std::vector<std::vector<BodyPublication>> publications;
        std::vector<std::vector<replay::TraceOwner>> observations;
        const auto collect = [&](const replay::BodyTracePlayer& player) {
            publications.push_back(player.last().step.published);
            observations.push_back(player.owners());
        };
        const auto compare = [&](const replay::BodyTracePlayer& player) {
            const auto& step = player.last().step;
            SCOPED_TRACE("tick " + std::to_string(step.tick));
            const auto& expected = publications.at(step.tick - 1);
            const auto& samples = observations.at(step.tick - 1);
            ASSERT_EQ(step.published.size(), expected.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                const auto& pub = step.published[i];
                SCOPED_TRACE("owner " + std::to_string(static_cast<unsigned>(pub.key.kind)) + "/" +
                             std::to_string(pub.key.id));
                const auto& events = player.owners().at(i).receipts;
                ASSERT_EQ(events.size(), samples.at(i).receipts.size());
                for (std::size_t j = 0; j < events.size(); ++j)
                    EXPECT_EQ(events[j], samples[i].receipts[j]) << "event " << j;
                EXPECT_EQ(pub.state, expected[i].state);
                EXPECT_EQ(HashPublication(pub), HashPublication(expected[i]));
                EXPECT_EQ(player.owners()[i], samples[i]);
            }
        };
        ASSERT_TRUE(a.Play(decoded, View, error, collect)) << error;
        ASSERT_TRUE(b.Play(decoded, reversed, error, compare)) << error;
        EXPECT_EQ(publications.at(1).front().state.velocity_mm_s[2], golden.first_speed);
        EXPECT_EQ(publications.at(10).front().state.position_mm[2], golden.distance);
        EXPECT_EQ(a.epochs().tick(), kTicks);
        EXPECT_EQ(a.owners(), b.owners());
        EXPECT_EQ(a.inputs(), b.inputs());
        EXPECT_EQ(a.inputs(), 11920500513994269011ULL);
        EXPECT_EQ(a.digest(), b.digest());
        EXPECT_EQ(a.digest(), golden.digest);
        EXPECT_EQ(a.work().sources.accepted, 3u);
        EXPECT_EQ(a.work().sources.peak, 3u);
        EXPECT_EQ(a.work().sources.rejected, 0u);
        EXPECT_GE(a.registry().Find(kOwner)->ledger.state().position_mm[2], 2000);
        EXPECT_LE(a.registry().Find(kOwner)->ledger.state().position_mm[2], 2045);
    }
}
} // namespace
