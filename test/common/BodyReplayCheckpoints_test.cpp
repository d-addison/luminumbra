#include "../support/GameSessionTestWorld.h"
#include "core/EngineVersion.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/replay/RegionScheduleTrace.h"
#include "luminumbra_common/replay/ReplayStream.h"
#include "luminumbra_server/modes/ModeHelpers.h"
#include "luminumbra_server/modes/Modes.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

// Explicit fixture entry points. Ordinary CLI modes still select empty inputs.
int RunRecord(const ServerCliOptions&, const Luminumbra::Replay::BodyRecording*);
int RunLockstepLoopback(const ServerCliOptions&, const Luminumbra::Replay::BodyRecording*);

namespace {
namespace replay = Luminumbra::Replay;
namespace body = luminumbra::body;
namespace support = Luminumbra::TestSupport;
namespace fs = std::filesystem;

constexpr body::BodyKey kLeft{body::BodyKind::Avatar, 10, 1};
constexpr body::BodyKey kRight{body::BodyKind::Avatar, 20, 1};
constexpr body::BodyKey kPatrol{body::BodyKind::Creature, 10, 1};

body::BodyEdge Press(std::uint32_t sequence, std::uint8_t group, std::uint8_t verb) {
    body::BodyEdge edge;
    edge.sequence = sequence;
    edge.verb_namespace = group;
    edge.verb = verb;
    return edge;
}

replay::BodyTickRecord Requests(std::uint64_t tick) {
    replay::BodyTickRecord set;
    set.tick = tick;
    set.policy_epoch = tick >= 20 ? 2 : 1;
    for (const auto source : {20u, 10u}) {
        auto& input = set.sources.emplace_back();
        input.source = source;
        input.key = (source == 20) == (tick < 15) ? kLeft : kRight;
        input.control_epoch = tick < 15 ? 1 : 2;
        if (tick == 3)
            continue;
        body::BodyIntentV1 command;
        command.session_epoch = 1;
        command.key = input.key;
        command.control_epoch = input.control_epoch;
        command.tick = tick;
        command.command_sequence = static_cast<std::uint32_t>(tick);
        command.axes[1] = body::kAxisMax;
        command.pace = 1000;
        if (tick == 4 && source == 20) {
            auto late = command;
            late.tick = 3;
            late.command_sequence = 3;
            late.edges.push_back(Press(1, body::verbs::kHandling, body::verbs::kUse));
            input.commands.push_back(std::move(late));
        }
        if (tick == 7 && source == 10) {
            command.edges.push_back(Press(1, body::verbs::kHandling, body::verbs::kGuard));
            command.edges.push_back(Press(2, body::verbs::kCore, body::verbs::kJump));
        }
        input.commands.push_back(std::move(command));
    }
    auto& patrol = set.sources.emplace_back();
    patrol.key = kPatrol;
    patrol.source = 30;
    return set;
}

replay::BodyRecording Roster() {
    return {{{20, kLeft, false, {0, 18000, 0}, {}},
             {30, kPatrol, true, {6000, 18000, 0}, kLeft},
             {10, kRight, false, {3000, 18000, 0}, {}}},
            Requests,
            false};
}

ServerCliOptions Options(const support::HeadlessRoot& root, bool regional) {
    const auto preset = root.path() / "worlds/atlas/presets/default.json";
    auto data = nlohmann::json::parse(support::ReadClockTestFile(preset));
    data["generation_params"]["terrain"]["hydro"]["enabled"] = false;
    std::ofstream(preset) << data.dump();
    ServerCliOptions options;
    options.root = root.root_string();
    options.systems_config_override = luminumbra::core::SystemConfig::FromJsonString(
        regional ? R"({"sim":{"active_regions":{"enabled":true}}})"
                 : R"({"sim":{"active_regions":{"enabled":false}}})");
    options.test_streaming_radius_cap = 1;
    options.surface_radius = 0;
    options.collision_radius = 0;
    options.seed = "424242";
    options.ticks = 31;
    options.record_path = (root.path() / "body.lrec1").string();
    options.replay_path = options.record_path;
    options.artifact_path = (root.path() / "playback.json").string();
    options.lockstep_dump_path = (root.path() / "lockstep.lrec1").string();
    return options;
}

void ReplaceInput(const ServerCliOptions& options,
                  const replay::ReplayContents& original,
                  const replay::BodyTickRecord& changed) {
    replay::ReplayWriter writer;
    ASSERT_TRUE(writer.Open(options.record_path, original.header));
    for (const auto& input : original.inputs)
        writer.RecordInput(input.tick,
                           input.tick == changed.tick ? replay::EncodeBodyTick(changed)
                                                      : input.inputs);
    for (const auto& checkpoint : original.checkpoints)
        writer.RecordCheckpoint(checkpoint);
    ASSERT_TRUE(writer.Finalize(original.tick_count));
}

struct WorkerOverride {
    static constexpr const char* kName = "LUMINUMBRA_JOB_WORKERS";
    std::optional<std::string> saved = Luminumbra::Core::ReadEnvironment(kName);

    static void Set(const char* value) {
#ifdef _WIN32
        EXPECT_EQ(_putenv_s(kName, value ? value : ""), 0);
#else
        EXPECT_EQ(value ? setenv(kName, value, 1) : unsetenv(kName), 0);
#endif
    }
    ~WorkerOverride() {
        Set(saved ? saved->c_str() : nullptr);
    }
};

void CheckConsumed(bool regional) {
    const WorkerOverride workers;
    WorkerOverride::Set("1");
    const support::HeadlessRoot root;
    auto options = Options(root, regional);
    auto fixture = Roster();
    ASSERT_EQ(RunRecord(options, &fixture), 0);
    const auto recording = replay::ReadReplay(options.record_path);
    if (!recording.has_value())
        FAIL() << "consumed recording";
    const auto& header = recording->header;
    EXPECT_EQ(header.seed, replay::kResolvedSeedTag | 424242u);
    EXPECT_EQ(header.engine_version, luminumbra::core::GetEngineVersionString());
    if (!header.authority_boot.has_value() || !header.authority_boot->bodies.has_value())
        FAIL() << "body authority missing";
    const auto& pins = header.authority_boot->bodies->identity;
    EXPECT_EQ(pins.rig_digest, "b43b045a9e10d8049043f79387e408ce813855b6c98a29a67473208c88d15d16");
    EXPECT_EQ(pins.module_digest,
              "a969f81c60bf6c6f1923b42ffab357ea1a7ee95c16cf8a6acd678fcec3e9e818");
    EXPECT_EQ(pins.item_digest, "7b89e937799a1e8c177269faa3ab903b9653d0c9c53dc2f276c8aeb2cc44ebf0");
    EXPECT_EQ(header.version, replay::kLrec1BodyVersion);
    ASSERT_EQ(recording->inputs.size(), 31u);
    ASSERT_EQ(recording->checkpoints.size(), 2u);
    EXPECT_EQ(recording->checkpoints.front().tick, 30u);
    EXPECT_EQ(recording->checkpoints.back().tick, 31u);
    EXPECT_NE(recording->checkpoints.front().entities, recording->checkpoints.back().entities);
    for (const auto& input : recording->inputs) {
        SCOPED_TRACE(input.tick);
        replay::BodyTickRecord consumed;
        ASSERT_TRUE(replay::DecodeBodyTick(input.inputs, consumed));
        EXPECT_EQ(consumed.tick, input.tick);
        ASSERT_EQ(consumed.sources.size(), 3u);
        EXPECT_EQ(consumed.policy_epoch, input.tick >= 20 ? 2u : 1u);
        EXPECT_EQ(consumed.sources[0].source, 10u);
        EXPECT_EQ(consumed.sources[0].control_epoch, input.tick < 15 ? 1u : 2u);
        EXPECT_EQ(consumed.sources[0].key, input.tick < 15 ? kRight : kLeft);
        EXPECT_EQ(consumed.sources[1].gap_run, input.tick == 3 ? 1u : 0u);
        EXPECT_EQ(consumed.sources[1].late_receipts.empty(), input.tick != 4);
        if (input.tick == 4) {
            const auto& receipts = consumed.sources[1].late_receipts;
            ASSERT_EQ(receipts.size(), 2u);
            EXPECT_EQ(
                receipts.front(),
                (body::EdgeReceipt{1, body::EdgeStatus::Pending, body::EdgeReason::None, 0, 3, 8}));
            EXPECT_EQ(
                receipts.back(),
                (body::EdgeReceipt{1, body::EdgeStatus::Started, body::EdgeReason::None, 0, 4, 8}));
        }
        EXPECT_TRUE(consumed.sources[2].commands.empty());
        EXPECT_NE(consumed.sources[2].ai_digest, 0u);
    }
    // Independently packed profile v1 with a schema-1, 24-byte grant and event slice.
    EXPECT_EQ(pins.body_digest, "5333d45a003506edba26dc6b17d9fca52612df4202da6bb7ff4b6c565ae8b117");
    EXPECT_EQ(recording->inputs[6].inputs.size(), 274u);
    EXPECT_EQ(body::HashBytes(recording->inputs[6].inputs), UINT64_C(15687525851217041637));
    const auto bytes = support::ReadClockTestFile(options.record_path);
    const auto trace_path = options.record_path + ".regions.json";
    EXPECT_EQ(fs::exists(trace_path), regional);
    const auto trace = regional ? support::ReadClockTestFile(trace_path) : std::string{};
    WorkerOverride::Set("2");
    fixture.reverse_storage = true;
    std::ranges::reverse(fixture.roster);
    fixture.input = [](std::uint64_t tick) {
        auto request = Requests(tick);
        std::ranges::reverse(request.sources);
        return request;
    };
    ASSERT_EQ(RunRecord(options, &fixture), 0);
    EXPECT_EQ(support::ReadClockTestFile(options.record_path), bytes);
    if (regional) {
        EXPECT_EQ(support::ReadClockTestFile(trace_path), trace);
    }
    ASSERT_EQ(RunReplay(options), 0) << "nonempty body admission";
    const auto artifact = [&] {
        return nlohmann::json::parse(support::ReadClockTestFile(options.artifact_path));
    };
    EXPECT_EQ(artifact().at("checkpoints_verified"), 2);
    replay::BodyTickRecord mutant;
    ASSERT_TRUE(replay::DecodeBodyTick(recording->inputs[6].inputs, mutant));
    auto legacy = *recording;
    legacy.header.version = replay::kLrec1BootVersion;
    if (!legacy.header.authority_boot.has_value())
        FAIL() << "missing descriptor for legacy admission check";
    legacy.header.authority_boot->bodies.reset();
    ReplaceInput(options, legacy, mutant);
    EXPECT_EQ(RunReplay(options), 1) << "legacy playback must reject nonempty body inputs";
    auto& guard = mutant.sources.front().commands.front().edges.front();
    ASSERT_EQ(guard.verb, body::verbs::kGuard);
    guard.verb = body::verbs::kUse;
    ReplaceInput(options, *recording, mutant);
    EXPECT_EQ(RunReplay(options), 1);
    EXPECT_EQ(artifact().at("divergence_section"), "entities");
    EXPECT_EQ(artifact().at("divergence_tick"), 30);
    const auto entities = artifact().at("sections").at("entities");
    EXPECT_NE(entities.at("expected"), entities.at("actual"));
    ASSERT_TRUE(replay::DecodeBodyTick(recording->inputs[7].inputs, mutant));
    mutant.sources.back().ai_digest ^= 1;
    ReplaceInput(options, *recording, mutant);
    EXPECT_EQ(RunReplay(options), 1);
    EXPECT_EQ(artifact().at("divergence_section"), "ai_digest");
    EXPECT_EQ(artifact().at("divergence_tick"), 8);
    EXPECT_EQ(artifact().at("source"), 30);
    EXPECT_EQ(artifact().at("body").at("id"), kPatrol.id);

    fixture.input = [](std::uint64_t tick) {
        auto input = Requests(tick);
        if (tick == 2)
            input.sources.front().control_epoch = 9;
        return input;
    };
    options.record_path = (root.path() / "refused.lrec1").string();
    EXPECT_EQ(RunRecord(options, &fixture), 1);
    EXPECT_FALSE(fs::exists(options.record_path)) << "refused tick published";
}

TEST(BodyReplayCheckpoints, Consumed) {
    CheckConsumed(false);
}

TEST(BodyReplayCheckpoints, ConsumedRegional) {
    CheckConsumed(true);
}

TEST(BodyReplayCheckpoints, TimedPublicationsMatchLedgerBytesAndIndependentHashes) {
    const support::HeadlessRoot root;
    const auto options = Options(root, false);
    auto config = RunnerConfigFrom(options);
    config.world_id.clear();
    Luminumbra::Server::ServerWorldRunner runner(config, {.owner_continuation = true});
    ASSERT_TRUE(runner.Boot());
    auto& session = *runner.Session();
    const auto rules = session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision();
    const auto boot = replay::MakeBodyReplayBoot(rules, Roster().roster);
    ASSERT_TRUE(replay::InstallBodyReplay(session, boot, true));
    EXPECT_EQ(runner.RunFixedTicks(0).timing.ticks, 0u);
    for (std::uint64_t tick = 1; tick <= 4; ++tick) {
        SCOPED_TRACE(tick);
        auto input = Requests(tick);
        std::string error;
        Luminumbra::Server::ServerTickReport report;
        const auto advance = [&] {
            report = runner.RunFixedTicks(1);
            return report.ticks_executed == 1 && !report.region_fault;
        };
        ASSERT_EQ(replay::ConsumeBodyTick(session, input, advance, error),
                  replay::BodyTickStatus::Consumed)
            << error;
        EXPECT_EQ(report.timing.ticks, 1u);
        const auto& publications = session.LastBodyStep().published;
        ASSERT_EQ(publications.size(), 3u);
        for (const auto& publication : publications) {
            const auto* entry = session.BodyRoster().Find(publication.key);
            ASSERT_NE(entry, nullptr);
            std::vector<std::uint8_t> bytes;
            ASSERT_TRUE(body::EncodeState(entry->ledger.state(), bytes).ok());
            EXPECT_EQ(publication.state, entry->ledger.state());
            EXPECT_EQ(publication.state_hash, body::HashBytes(bytes));
        }
        const auto world = runner.ComputeWorldHash();
        const auto sub = runner.ComputeWorldSubHashes();
        std::string combined;
        Luminumbra::Persistence::WorldStreamingStateSubHashes checkpoint;
        runner.ComputeWorldHashAndSubHashes(combined, checkpoint, &report.timing);
        EXPECT_EQ(combined, world);
        EXPECT_EQ(checkpoint.terrain, sub.terrain);
        EXPECT_EQ(checkpoint.water, sub.water);
        EXPECT_EQ(checkpoint.entities, sub.entities);
    }
}

TEST(BodyReplayCheckpoints, RetryAndProjection) {
    const support::HeadlessRoot root;
    auto options = Options(root, false);
    auto config = RunnerConfigFrom(options);
    config.world_id.clear();
    Luminumbra::Server::ServerWorldRunner runner(config, {.owner_continuation = true});
    ASSERT_TRUE(runner.Boot());
    auto& session = *runner.Session();
    const auto legacy = runner.ComputeWorldSubHashes();
    const auto rules = session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision();
    auto boot = replay::MakeBodyReplayBoot(rules, Roster().roster);
    ASSERT_TRUE(replay::InstallBodyReplay(session, boot));
    const auto initial = runner.ComputeWorldSubHashes();
    EXPECT_NE(legacy.entities, initial.entities);
    auto input = Requests(1);
    std::string error;
    // A host can reach the publication boundary with no committed body
    // result. Neither that refusal nor a retry may be offered to the writer.
    replay::ReplayWriter writer;
    ASSERT_TRUE(writer.Open(options.record_path, runner.CaptureReplayHeader()));
    auto failed = input;
    const auto refused = replay::ConsumeBodyTick(session, failed, [] { return true; }, error);
    if (refused == replay::BodyTickStatus::Consumed)
        writer.RecordInput(1, replay::EncodeBodyTick(failed));
    EXPECT_EQ(refused, replay::BodyTickStatus::Refused);
    EXPECT_EQ(writer.InputRecordCount(), 0u) << "refused tick recorded";
    EXPECT_EQ(failed, Requests(1)) << "refused tick published decisions";
    EXPECT_EQ(replay::ConsumeBodyTick(
                  session, input, [] { return false; }, error),
              replay::BodyTickStatus::Retry);
    EXPECT_EQ(input, Requests(1)) << "retry changed sealed input";
    EXPECT_EQ(session.GetSimulationTickCount(), 0u);
    EXPECT_EQ(runner.ComputeWorldSubHashes().entities, initial.entities);
    const auto press = Press(1, body::verbs::kHandling, body::verbs::kGuard);
    input = Requests(1);
    input.sources.front().commands.front().edges.push_back(press);
    EXPECT_EQ(
        replay::ConsumeBodyTick(
            session, input, [&] { return runner.RunFixedTicks(1).ticks_executed == 1; }, error),
        replay::BodyTickStatus::Consumed)
        << error;
    ASSERT_EQ(session.LastBodyStep().published.size(), 3u);
    const auto& work = session.GetRegistry().ctx().get<replay::BodyReplayWork>();
    EXPECT_EQ(work.tick, 1u);
    EXPECT_EQ(work.profile, boot.identity.body_digest);
    EXPECT_EQ(work.sources, (body::WorkCounter{3, 3, 0, 3}));
    const auto separate = runner.ComputeWorldSubHashes();
    EXPECT_NE(separate.entities, initial.entities);
    Luminumbra::Persistence::WorldStreamingStateSubHashes together;
    std::string hash;
    runner.ComputeWorldHashAndSubHashes(hash, together);
    EXPECT_EQ(hash, runner.ComputeWorldHash());
    EXPECT_EQ(separate.entities, together.entities);
    EXPECT_EQ(separate.water, together.water);
    EXPECT_EQ(separate.terrain, together.terrain);
    EXPECT_EQ(separate.mesh, together.mesh);
    EXPECT_EQ(separate.wind, together.wind);
    EXPECT_EQ(separate.weather, together.weather);
    EXPECT_EQ(separate.aether, together.aether);
    EXPECT_EQ(separate.aether_state, together.aether_state);
    // An idempotent edge retransmission cannot create another fixture event.
    auto plain = Requests(2);
    auto repeated = plain;
    repeated.sources.front().commands.front().edges.push_back(press);
    auto first = session.BodyRoster();
    auto second = first;
    replay::BodyReplayWork counts;
    const auto seed = session.GetMetadata().resolvedSeed;
    ASSERT_TRUE(replay::detail::StageBodyInputs(boot, seed, first, plain, counts, error)) << error;
    ASSERT_TRUE(replay::detail::StageBodyInputs(boot, seed, second, repeated, counts, error))
        << error;
    EXPECT_EQ(first.Find(kLeft)->ledger.state(), second.Find(kLeft)->ledger.state())
        << "duplicate action event";

    auto published = session.LastBodyStep();
    auto roster = session.BodyRoster();
    const auto project = [&] {
        return Luminumbra::World::BuildSessionEntityProjection({}, roster, published, &boot);
    };
    const auto projection = project();
    published.published.front().pose_end ^= 1;
    std::ranges::reverse(roster.entries());
    EXPECT_EQ(project(), projection) << "presentation or storage leaked";
    published.published.front().contacts.emplace_back().toi = 5;
    EXPECT_NE(project(), projection) << "contact missing";
    published = session.LastBodyStep();
    auto& actor = *roster.Find(kLeft);
    actor.pending.push_back({1, kRight, {100, 0, 0}});
    EXPECT_NE(project(), projection) << "pending impulse missing";
    actor.pending.pop_back();
    auto state = actor.ledger.state();
    state.position_residual[0] = state.position_residual[0] == 1 ? 0 : 1;
    actor.ledger = body::IntentLedger(state);
    EXPECT_NE(project(), projection) << "integration remainder missing";
    auto members = boot.roster;
    members.back().parent = kRight;
    session.GetRegistry().ctx().get<replay::BodyReplayBoot>() =
        replay::MakeBodyReplayBoot(rules, std::move(members));
    EXPECT_NE(runner.ComputeWorldSubHashes().entities, separate.entities);
}

TEST(BodyReplayCheckpoints, Loopback) {
    const support::HeadlessRoot root;
    auto options = Options(root, true);
    auto fixture = Roster();
    fixture.input = [&](std::uint64_t tick) {
        EXPECT_LE(tick, options.ticks) << "collect beyond sealed workload";
        return Requests(tick);
    };
    options.lockstep_delay_input = 2;
    options.lockstep_corrupt_tick = 31;
    ASSERT_EQ(RunLockstepLoopback(options, &fixture), 0);
    const auto artifact = nlohmann::json::parse(support::ReadClockTestFile(options.artifact_path));
    EXPECT_EQ(artifact.at("desync_tick"), 31);
    options.replay_path = artifact.at("dump_path").get<std::string>();
    const auto dump = replay::ReadReplay(options.replay_path);
    if (!dump.has_value())
        FAIL() << "confirmed body loopback dump";
    EXPECT_EQ(dump->header.version, replay::kLrec1BodyVersion);
    EXPECT_EQ(dump->inputs.size(), 31u);
    ASSERT_EQ(dump->checkpoints.size(), 2u);
    EXPECT_EQ(dump->checkpoints.back().tick, 31u);
    // Fault injection corrupts only the peer's advertised hash.
    EXPECT_EQ(options.replay_path, options.lockstep_dump_path);
    EXPECT_EQ(RunReplay(options), 0);
    ASSERT_EQ(RunRecord(options, &fixture), 0);
    const auto direct = replay::ReadReplay(options.record_path);
    if (!direct.has_value())
        FAIL() << "direct comparison stream";
    ASSERT_EQ(direct->inputs.size(), dump->inputs.size());
    for (std::size_t i = 0; i < dump->inputs.size(); ++i) {
        EXPECT_EQ(dump->inputs[i].inputs, direct->inputs[i].inputs) << "tick " << i + 1;
    }
    EXPECT_EQ(support::ReadClockTestFile(options.replay_path + ".regions.json"),
              support::ReadClockTestFile(options.record_path + ".regions.json"));
}
} // namespace
