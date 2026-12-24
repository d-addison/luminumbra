#include "../support/GameSessionTestWorld.h"
#include "../support/UniqueTempPath.h"

#include "luminumbra_client/rendering/MotionVectors.h"
#include "luminumbra_client/rendering/RenderHistory.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/replay/ReplayStream.h"
#include "luminumbra_common/world/GameSession.h"

#include <glm/vec2.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace net = Luminumbra::Net;
namespace persistence = Luminumbra::Persistence;
namespace rendering = Luminumbra::Rendering;
namespace motion = Luminumbra::Rendering::Motion;
namespace replay = Luminumbra::Replay;
using Luminumbra::JobSystem;
using Luminumbra::TestSupport::ClockTestPlant;
using Luminumbra::TestSupport::CreateUniqueTempDirectory;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::TestSupport::ReadClockTestFile;
using Luminumbra::TestSupport::SessionWorldHash;
using Luminumbra::world::GameSession;

constexpr std::uint64_t kCheckpointCadence = 30;
constexpr std::uint64_t kScenarioTicks = 60;
constexpr std::uint16_t kTickRateHz = 30;

constexpr std::array kAllResources{rendering::HistoryResource::Color,
                                   rendering::HistoryResource::Depth,
                                   rendering::HistoryResource::Motion,
                                   rendering::HistoryResource::AmbientOcclusion,
                                   rendering::HistoryResource::Volumetrics,
                                   rendering::HistoryResource::Exposure};

struct AuthoritySnapshot {
    std::uint64_t tick = 0;
    std::string world_hash;
    std::string composite;
    std::string chunk;
    std::string streamed;
    std::string terrain;
    std::string water;
    std::string entities;
    std::string wind;
    std::string weather;
    std::string aether;
    std::string aether_state;
    std::string schedule_digest;
};

struct HistoryDriver {
    rendering::RenderHistory camera_history{1};
    rendering::RenderHistory entity_history{2};
    std::uint64_t rendered_frame_count = 0;
    glm::dvec2 last_jitter{0.0, 0.0};
    glm::dvec2 last_entity_pos{16.0, 12.0};
    bool has_previous = false;

    void render_one(std::uint64_t sim_tick, std::optional<rendering::HistoryReset> reset_reason) {
        if (reset_reason.has_value()) {
            camera_history.reset(*reset_reason);
            entity_history.reset(*reset_reason);
            has_previous = false;
        }
        const auto cam_key = camera_history.next_write();
        const auto ent_key = entity_history.next_write();
        const auto jitter = motion::JitterPixels(cam_key.rendered_frame);
        const glm::dvec2 current_pos{16.0 + static_cast<double>(sim_tick) * 0.5, 12.0};
        if (has_previous) {
            const auto vector_px = motion::VectorPixels(
                {current_pos + jitter, jitter}, {last_entity_pos + last_jitter, last_jitter});
            (void)motion::PreviousUv({0.5, 0.5}, vector_px, {64.0, 64.0});
        }
        rendering::HistoryWrites all_planes;
        all_planes.set();
        EXPECT_TRUE(camera_history.publish(cam_key, all_planes));
        EXPECT_TRUE(entity_history.publish(ent_key, all_planes));
        last_jitter = jitter;
        last_entity_pos = current_pos;
        has_previous = true;
        ++rendered_frame_count;
    }

    void advance_for_sim_tick(std::uint64_t sim_tick) {
        if (sim_tick == 15) {
            render_one(sim_tick, rendering::HistoryReset::CameraCut);
            return;
        }
        if (sim_tick == 30) {
            render_one(sim_tick, rendering::HistoryReset::Resize);
            return;
        }
        if (sim_tick == 45) {
            render_one(sim_tick, rendering::HistoryReset::Teleport);
            return;
        }
        // Alternate between skipped rendered frames (multiple sim ticks per frame)
        // and duplicated rendered frames (multiple frames at one fixed sim tick).
        if (sim_tick % 3 == 1) {
            return;
        }
        if (sim_tick % 5 == 0) {
            render_one(sim_tick, std::nullopt);
            render_one(sim_tick, std::nullopt);
            return;
        }
        render_one(sim_tick, std::nullopt);
    }
};

std::optional<AuthoritySnapshot> CaptureSnapshot(GameSession& session, std::uint64_t tick) {
    const auto result = session.CaptureAuthorityHashes({}, persistence::AuthorityCaptureParts::All);
    if (!result.capture.has_value()) {
        return std::nullopt;
    }
    const auto& cap = *result.capture;
    AuthoritySnapshot snap;
    snap.tick = tick;
    snap.world_hash = SessionWorldHash(session);
    snap.composite = cap.composite;
    snap.chunk = cap.chunk;
    snap.streamed = cap.streamed;
    snap.terrain = cap.sub.terrain;
    snap.water = cap.sub.water;
    snap.entities = cap.sub.entities;
    snap.wind = cap.sub.wind;
    snap.weather = cap.sub.weather;
    snap.aether = cap.sub.aether;
    snap.aether_state = cap.sub.aether_state;
    snap.schedule_digest = session.GetRegionSchedule().digest;
    return snap;
}

void ExpectSnapshotsIdentical(const AuthoritySnapshot& lhs, const AuthoritySnapshot& rhs) {
    EXPECT_EQ(lhs.tick, rhs.tick);
    EXPECT_EQ(lhs.world_hash, rhs.world_hash);
    EXPECT_EQ(lhs.composite, rhs.composite);
    EXPECT_EQ(lhs.chunk, rhs.chunk);
    EXPECT_EQ(lhs.streamed, rhs.streamed);
    EXPECT_EQ(lhs.terrain, rhs.terrain);
    EXPECT_EQ(lhs.water, rhs.water);
    EXPECT_EQ(lhs.entities, rhs.entities);
    EXPECT_EQ(lhs.wind, rhs.wind);
    EXPECT_EQ(lhs.weather, rhs.weather);
    EXPECT_EQ(lhs.aether, rhs.aether);
    EXPECT_EQ(lhs.aether_state, rhs.aether_state);
    EXPECT_EQ(lhs.schedule_digest, rhs.schedule_digest);
}

std::vector<std::uint8_t> ScriptedTickInput(std::uint64_t tick) {
    if (tick == 1) {
        return {4, 2};
    }
    if (tick == 20) {
        return {3};
    }
    if (tick == 35) {
        return {5, 1};
    }
    return {};
}

void ApplyTickInputsAndStep(GameSession& session, const std::vector<std::uint8_t>& merged_inputs) {
    auto& bus = session.GetSimulationEventBus();
    for (const auto delay : merged_inputs) {
        (void)bus.schedule_after(session.GetSimulationClock(), delay, "alarm", "armed");
    }
    session.SetReplicatedSimulationAnchors({});
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_FALSE(session.GetRegionSchedulerFault().has_value());
}

void ConfigureSession(GameSession& session, const HeadlessRoot& root, JobSystem& jobs) {
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(true);
    session.SetAetherStateEnabled(true);
}

void RunReplayScenario(GameSession& session,
                       const fs::path& replay_path,
                       HistoryDriver* history,
                       std::vector<AuthoritySnapshot>& out_checkpoints) {
    replay::ReplayWriter writer;
    auto header = replay::CaptureReplayHeader(session, 0, 0);
    const auto initial = CaptureSnapshot(session, 0);
    ASSERT_TRUE(initial.has_value());
    if (!initial.has_value()) {
        return;
    }
    header.start_world_hash = initial->composite;
    ASSERT_TRUE(writer.Open(replay_path.string(), header));
    out_checkpoints.push_back(*initial);

    replay::RegionScheduleTrace schedule;
    for (std::uint64_t tick = 1; tick <= kScenarioTicks; ++tick) {
        const auto inputs = ScriptedTickInput(tick);
        writer.RecordInput(tick, inputs);
        ApplyTickInputsAndStep(session, inputs);
        if (history != nullptr) {
            history->advance_for_sim_tick(tick);
        }
        schedule.emplace_back(tick, session.GetRegionSchedule().digest);
        if (tick % kCheckpointCadence == 0) {
            const auto snap = CaptureSnapshot(session, tick);
            ASSERT_TRUE(snap.has_value());
            if (!snap.has_value()) {
                return;
            }
            replay::CheckpointRecord cp;
            cp.tick = tick;
            cp.world_hash = snap->composite;
            cp.terrain = snap->terrain;
            cp.water = snap->water;
            cp.entities = snap->entities;
            writer.RecordCheckpoint(cp);
            out_checkpoints.push_back(*snap);
        }
    }
    ASSERT_TRUE(writer.Finalize(kScenarioTicks, &schedule));
}

struct LockstepPeer {
    GameSession* session = nullptr;
    HistoryDriver* history = nullptr;
    std::vector<net::HashMsg> checkpoints;
    bool failed = false;
};

std::vector<std::uint8_t> LockstepCollectInput(std::uint64_t tick, void* /*user*/) {
    return ScriptedTickInput(tick);
}

bool LockstepApplyAndStep(std::uint64_t tick, const std::vector<std::uint8_t>& merged, void* user) {
    auto* peer = static_cast<LockstepPeer*>(user);
    if (peer == nullptr || peer->session == nullptr) {
        return false;
    }
    auto& bus = peer->session->GetSimulationEventBus();
    for (const auto delay : merged) {
        (void)bus.schedule_after(peer->session->GetSimulationClock(), delay, "alarm", "armed");
    }
    peer->session->SetReplicatedSimulationAnchors({});
    if (peer->session->TickSimulation(peer->session->GetSimulationClock().fixed_dt()) != 1u) {
        peer->failed = true;
        return false;
    }
    if (peer->session->GetRegionSchedulerFault().has_value()) {
        peer->failed = true;
        return false;
    }
    if (peer->history != nullptr) {
        peer->history->advance_for_sim_tick(tick);
    }
    return true;
}

void LockstepCaptureHashes(std::uint64_t tick, net::HashMsg& out, void* user) {
    auto* peer = static_cast<LockstepPeer*>(user);
    if (peer == nullptr || peer->session == nullptr) {
        return;
    }
    const auto result =
        peer->session->CaptureAuthorityHashes({}, persistence::AuthorityCaptureParts::All);
    if (!result.capture.has_value()) {
        peer->failed = true;
        return;
    }
    out.tick = tick;
    out.world_hash = result.capture->composite;
    out.terrain = result.capture->sub.terrain;
    out.water = result.capture->sub.water;
    out.entities = result.capture->sub.entities;
    if (tick > 0) {
        peer->checkpoints.push_back(out);
    }
}

net::LockstepConfig MakePeerConfig(const GameSession& session,
                                   const std::shared_ptr<const replay::ReplayHeader>& header,
                                   std::uint32_t local_id,
                                   std::uint32_t peer_id) {
    net::LockstepConfig cfg;
    cfg.seed = session.GetMetadata().resolvedSeed;
    cfg.preset = session.GetMetadata().worldType;
    cfg.tick_rate_hz = kTickRateHz;
    cfg.local_client_id = local_id;
    cfg.peer_client_id = peer_id;
    cfg.system_config_identity = session.SystemConfigIdentity();
    cfg.preset_content_hash = session.PresetContentHash();
    cfg.hash_cadence_ticks = kCheckpointCadence;
    cfg.replay_header = header;
    return cfg;
}

net::LockstepHooks MakePeerHooks(LockstepPeer* peer) {
    net::LockstepHooks hooks;
    hooks.collect_local_input = &LockstepCollectInput;
    hooks.apply_and_step = &LockstepApplyAndStep;
    hooks.capture_hashes = &LockstepCaptureHashes;
    hooks.user = peer;
    return hooks;
}

struct LockstepDriveResult {
    net::TickOutcome a_outcome = net::TickOutcome::WaitingForPeer;
    net::TickOutcome b_outcome = net::TickOutcome::WaitingForPeer;
};

LockstepDriveResult DriveLockstep(net::LockstepSession& peer_a,
                                  net::LockstepSession& peer_b,
                                  std::uint64_t budget_ticks) {
    net::TickResult result_a;
    net::TickResult result_b;
    constexpr int kMaxPumps = 50000;
    for (int pump = 0; pump < kMaxPumps; ++pump) {
        result_a = peer_a.PumpTick(budget_ticks);
        result_b = peer_b.PumpTick(budget_ticks);
        const bool any_terminal_error = result_a.outcome == net::TickOutcome::Desync ||
                                        result_a.outcome == net::TickOutcome::PeerDisconnected ||
                                        result_b.outcome == net::TickOutcome::Desync ||
                                        result_b.outcome == net::TickOutcome::PeerDisconnected;
        if (any_terminal_error) {
            break;
        }
        if (result_a.outcome == net::TickOutcome::Finished &&
            result_b.outcome == net::TickOutcome::Finished) {
            break;
        }
    }
    return {result_a.outcome, result_b.outcome};
}

// ============================================================================
// Simulation boundary detector (render-owned history must never leak into
// luminumbra_common or luminumbra_server sources).
// ============================================================================

constexpr std::array<std::string_view, 7> kForbiddenIncludeFragments{
    "renderhistory.h",
    "motionvectors.h",
    "motionfixtures.h",
    "ghostingmetrics.h",
    "temporalaudit.h",
    "temporalsweep.h",
    "luminumbra_client/rendering/",
};

constexpr auto kForbiddenIdentifiers = std::to_array<std::string_view>({
    "RenderHistory",
    "HistoryKey",
    "HistoryResource",
    "HistoryReset",
    "HistoryWrites",
    "JitterPixels",
    "VectorPixels",
    "PreviousUv",
    "NdcDeltaToPixels",
});

struct BoundaryViolation {
    std::string path;
    std::size_t line = 0;
    std::string reason;
};

bool IsIdentChar(char ch) {
    const auto u = static_cast<unsigned char>(ch);
    return std::isalnum(u) != 0 || ch == '_';
}

bool IsIdentStart(char ch) {
    const auto u = static_cast<unsigned char>(ch);
    return std::isalpha(u) != 0 || ch == '_';
}

std::string ToLowerNormalizedPath(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        if (ch == '\\') {
            out.push_back('/');
        } else {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }
    return out;
}

bool HasRawStringPrefix(std::string_view text, std::size_t quote_pos) {
    if (quote_pos == 0 || text[quote_pos - 1] != 'R') {
        return false;
    }
    std::size_t prefix_start = quote_pos - 1;
    if (prefix_start >= 2 && text[prefix_start - 2] == 'u' && text[prefix_start - 1] == '8') {
        prefix_start -= 2;
    } else if (prefix_start >= 1 &&
               (text[prefix_start - 1] == 'u' || text[prefix_start - 1] == 'U' ||
                text[prefix_start - 1] == 'L')) {
        prefix_start -= 1;
    }
    return prefix_start == 0 || !IsIdentChar(text[prefix_start - 1]);
}

std::size_t SkipRawString(std::string_view text, std::size_t quote_pos, std::size_t& line) {
    const std::size_t open_paren = text.find('(', quote_pos + 1);
    if (open_paren == std::string_view::npos) {
        return text.size();
    }
    const std::string_view delim = text.substr(quote_pos + 1, open_paren - quote_pos - 1);
    if (delim.find('\n') != std::string_view::npos || delim.size() > 16) {
        return quote_pos + 1;
    }
    std::string terminator = ")";
    terminator.append(delim);
    terminator.push_back('"');
    const std::size_t end_pos = text.find(terminator, open_paren + 1);
    const std::size_t stop =
        (end_pos == std::string_view::npos) ? text.size() : end_pos + terminator.size();
    for (std::size_t i = quote_pos; i < stop; ++i) {
        if (text[i] == '\n') {
            ++line;
        }
    }
    return stop;
}

std::size_t SkipBlockComment(std::string_view text, std::size_t pos, std::size_t& line) {
    pos += 2;
    while (pos + 1 < text.size()) {
        if (text[pos] == '\n') {
            ++line;
        }
        if (text[pos] == '*' && text[pos + 1] == '/') {
            return pos + 2;
        }
        ++pos;
    }
    return text.size();
}

std::size_t
SkipQuotedLiteral(std::string_view text, std::size_t pos, char quote, std::size_t& line) {
    ++pos;
    while (pos < text.size()) {
        if (text[pos] == '\\' && pos + 1 < text.size()) {
            if (text[pos + 1] == '\n') {
                ++line;
            }
            pos += 2;
            continue;
        }
        if (text[pos] == '\n') {
            ++line;
        }
        if (text[pos] == quote) {
            return pos + 1;
        }
        ++pos;
    }
    return text.size();
}

std::string JoinLineContinuations(std::string_view raw) {
    std::string joined;
    joined.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\n') {
            ++i;
            continue;
        }
        if (raw[i] == '\\' && i + 2 < raw.size() && raw[i + 1] == '\r' && raw[i + 2] == '\n') {
            i += 2;
            continue;
        }
        joined.push_back(raw[i]);
    }
    return joined;
}

void CheckIncludeOperand(std::string_view path,
                         std::size_t line,
                         std::string_view operand,
                         std::vector<BoundaryViolation>& out) {
    const std::string normalized = ToLowerNormalizedPath(operand);
    for (const auto fragment : kForbiddenIncludeFragments) {
        if (normalized.find(fragment) != std::string::npos) {
            out.push_back({std::string(path),
                           line,
                           "forbidden render-history include: " + std::string(operand)});
            return;
        }
    }
}

std::size_t ScanIncludeDirective(std::string_view path,
                                 std::string_view text,
                                 std::size_t pos,
                                 std::size_t& line,
                                 std::vector<BoundaryViolation>& out) {
    const std::size_t directive_line = line;
    std::string operand;
    while (pos < text.size() && text[pos] != '\n') {
        if (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
            while (pos < text.size() && text[pos] != '\n') {
                ++pos;
            }
            break;
        }
        if (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
            pos = SkipBlockComment(text, pos, line);
            continue;
        }
        if (text[pos] == '"' || text[pos] == '<') {
            const char close = text[pos] == '"' ? '"' : '>';
            const std::size_t start = pos + 1;
            const std::size_t close_pos = text.find(close, start);
            if (close_pos == std::string_view::npos ||
                text.substr(start, close_pos - start).find('\n') != std::string_view::npos) {
                break;
            }
            operand = std::string(text.substr(start, close_pos - start));
            pos = close_pos + 1;
            CheckIncludeOperand(path, directive_line, operand, out);
            continue;
        }
        ++pos;
    }
    return pos;
}

std::vector<BoundaryViolation> ScanSourceText(std::string_view path, std::string_view raw) {
    const std::string text = JoinLineContinuations(raw);
    std::vector<BoundaryViolation> violations;
    std::size_t line = 1;
    bool at_line_start = true;
    std::size_t pos = 0;

    while (pos < text.size()) {
        const char ch = text[pos];
        if (ch == '\n') {
            ++line;
            at_line_start = true;
            ++pos;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r') {
            ++pos;
            continue;
        }
        if (ch == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
            while (pos < text.size() && text[pos] != '\n') {
                ++pos;
            }
            continue;
        }
        if (ch == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
            pos = SkipBlockComment(text, pos, line);
            continue;
        }
        if (ch == '"' && HasRawStringPrefix(text, pos)) {
            at_line_start = false;
            pos = SkipRawString(text, pos, line);
            continue;
        }
        if (ch == '"') {
            at_line_start = false;
            pos = SkipQuotedLiteral(text, pos, '"', line);
            continue;
        }
        if (ch == '\'') {
            const bool is_digit_separator = pos > 0 && IsIdentChar(text[pos - 1]);
            at_line_start = false;
            if (is_digit_separator) {
                ++pos;
                continue;
            }
            pos = SkipQuotedLiteral(text, pos, '\'', line);
            continue;
        }
        const bool is_hash =
            ch == '#' || (ch == '%' && pos + 1 < text.size() && text[pos + 1] == ':');
        if (at_line_start && is_hash) {
            at_line_start = false;
            pos += (ch == '#') ? 1 : 2;
            while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) {
                ++pos;
            }
            const std::size_t kw_start = pos;
            while (pos < text.size() && IsIdentChar(text[pos])) {
                ++pos;
            }
            if (std::string_view(text).substr(kw_start, pos - kw_start) == "include") {
                pos = ScanIncludeDirective(path, text, pos, line, violations);
            }
            continue;
        }
        at_line_start = false;
        if (IsIdentStart(ch)) {
            const std::size_t start = pos;
            while (pos < text.size() && IsIdentChar(text[pos])) {
                ++pos;
            }
            const std::string_view ident = std::string_view(text).substr(start, pos - start);
            for (const auto forbidden : kForbiddenIdentifiers) {
                if (ident == forbidden) {
                    violations.push_back(
                        {std::string(path),
                         line,
                         "forbidden render-history reference: " + std::string(ident)});
                    break;
                }
            }
            continue;
        }
        ++pos;
    }
    return violations;
}

bool IsCppSourceFile(const fs::path& file) {
    constexpr auto kSuffixes = std::to_array<std::string_view>(
        {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp"});
    const std::string ext = ToLowerNormalizedPath(file.extension().string());
    return std::find(kSuffixes.begin(), kSuffixes.end(), ext) != kSuffixes.end();
}

std::size_t ScanDirectory(const fs::path& dir, std::vector<BoundaryViolation>& out) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) {
        return 0;
    }
    std::size_t scanned = 0;
    fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    while (!ec && it != end) {
        const auto& entry = *it;
        std::error_code file_ec;
        if (entry.is_regular_file(file_ec) && !file_ec && IsCppSourceFile(entry.path())) {
            const std::string contents = ReadClockTestFile(entry.path());
            auto found = ScanSourceText(entry.path().generic_string(), contents);
            out.insert(out.end(), found.begin(), found.end());
            ++scanned;
        }
        it.increment(ec);
    }
    return scanned;
}

TEST(RenderHistoryOwnership, WorldStateAndReplayHashesIdenticalWithHistoryOnAndOff) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    {
        GameSession history_off;
        GameSession history_on;
        ConfigureSession(history_off, root, jobs);
        ConfigureSession(history_on, root, jobs);
        ASSERT_TRUE(history_off.CreateWorld("HistoryOwnership", "1337", "default"));
        ASSERT_TRUE(history_on.LoadWorld(history_off.GetMetadata().worldId))
            << history_on.GetWorldOpenError();
        (void)ClockTestPlant(history_off.GetRegistry(), {5200, 0, 8});
        (void)ClockTestPlant(history_on.GetRegistry(), {5200, 0, 8});

        const fs::path replay_off = root.path() / "history_off.lrec1";
        const fs::path replay_on = root.path() / "history_on.lrec1";
        HistoryDriver driver;
        std::vector<AuthoritySnapshot> snaps_off;
        std::vector<AuthoritySnapshot> snaps_on;

        ASSERT_NO_FATAL_FAILURE(RunReplayScenario(history_off, replay_off, nullptr, snaps_off));
        ASSERT_NO_FATAL_FAILURE(RunReplayScenario(history_on, replay_on, &driver, snaps_on));

        EXPECT_GT(driver.rendered_frame_count, 0u);
        ASSERT_EQ(snaps_off.size(), 3u);
        ASSERT_EQ(snaps_on.size(), snaps_off.size());
        for (std::size_t i = 0; i < snaps_off.size(); ++i) {
            ExpectSnapshotsIdentical(snaps_off[i], snaps_on[i]);
        }
        EXPECT_NE(snaps_off.front().composite, snaps_off.back().composite);

        const auto loaded_off = replay::ReadReplay(replay_off.string());
        const auto loaded_on = replay::ReadReplay(replay_on.string());
        ASSERT_TRUE(loaded_off.has_value());
        ASSERT_TRUE(loaded_on.has_value());
        if (!loaded_off.has_value() || !loaded_on.has_value()) {
            return;
        }
        EXPECT_EQ(loaded_off->header.start_world_hash, loaded_on->header.start_world_hash);
        EXPECT_EQ(loaded_off->header.preset_content_hash, loaded_on->header.preset_content_hash);
        EXPECT_EQ(loaded_off->header.system_config_identity,
                  loaded_on->header.system_config_identity);
        EXPECT_EQ(loaded_off->tick_count, loaded_on->tick_count);
        ASSERT_EQ(loaded_off->checkpoints.size(), loaded_on->checkpoints.size());
        for (std::size_t i = 0; i < loaded_off->checkpoints.size(); ++i) {
            EXPECT_EQ(loaded_off->checkpoints[i].tick, loaded_on->checkpoints[i].tick);
            EXPECT_EQ(loaded_off->checkpoints[i].world_hash, loaded_on->checkpoints[i].world_hash);
            EXPECT_EQ(loaded_off->checkpoints[i].terrain, loaded_on->checkpoints[i].terrain);
            EXPECT_EQ(loaded_off->checkpoints[i].water, loaded_on->checkpoints[i].water);
            EXPECT_EQ(loaded_off->checkpoints[i].entities, loaded_on->checkpoints[i].entities);
        }
        EXPECT_EQ(ReadClockTestFile(replay_off), ReadClockTestFile(replay_on));
    }
    jobs.shutdown();
}

TEST(RenderHistoryOwnership, LockstepHashesIdenticalWithHistoryOnAndOff) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    {
        GameSession session_on;
        GameSession session_off;
        ConfigureSession(session_on, root, jobs);
        ConfigureSession(session_off, root, jobs);
        ASSERT_TRUE(session_on.CreateWorld("LockstepOwnership", "2456", "default"));
        ASSERT_TRUE(session_off.LoadWorld(session_on.GetMetadata().worldId))
            << session_off.GetWorldOpenError();
        (void)ClockTestPlant(session_on.GetRegistry(), {5200, 0, 8});
        (void)ClockTestPlant(session_off.GetRegistry(), {5200, 0, 8});

        auto header_on = std::make_shared<const replay::ReplayHeader>(
            replay::CaptureReplayHeader(session_on, 0, 0));
        auto header_off = std::make_shared<const replay::ReplayHeader>(
            replay::CaptureReplayHeader(session_off, 0, 0));

        HistoryDriver driver;
        LockstepPeer peer_on{&session_on, &driver, {}, false};
        LockstepPeer peer_off{&session_off, nullptr, {}, false};

        auto [transport_a, transport_b] = net::MakeLoopbackPair();
        const auto config_a = MakePeerConfig(session_on, header_on, 0, 1);
        const auto config_b = MakePeerConfig(session_off, header_off, 1, 0);
        net::LockstepSession lockstep_a(config_a, transport_a.get(), MakePeerHooks(&peer_on));
        net::LockstepSession lockstep_b(config_b, transport_b.get(), MakePeerHooks(&peer_off));
        lockstep_a.SetDumpPath((root.path() / "parity_a.lrec1").string());
        lockstep_b.SetDumpPath((root.path() / "parity_b.lrec1").string());

        ASSERT_TRUE(transport_b->SendFrame(net::EncodeHello(
            net::MakeLockstepHello(config_b, transport_b->MaxFramePayloadBytes()))));
        ASSERT_TRUE(lockstep_a.Handshake()) << lockstep_a.Status().handshake_error;
        ASSERT_TRUE(lockstep_b.Handshake()) << lockstep_b.Status().handshake_error;

        const auto outcome = DriveLockstep(lockstep_a, lockstep_b, kScenarioTicks);
        EXPECT_EQ(outcome.a_outcome, net::TickOutcome::Finished);
        EXPECT_EQ(outcome.b_outcome, net::TickOutcome::Finished);
        EXPECT_FALSE(peer_on.failed);
        EXPECT_FALSE(peer_off.failed);
        EXPECT_FALSE(lockstep_a.Status().desynced) << lockstep_a.Status().desync_section;
        EXPECT_FALSE(lockstep_b.Status().desynced) << lockstep_b.Status().desync_section;
        EXPECT_EQ(lockstep_a.AgreedTick(), kScenarioTicks);
        EXPECT_EQ(lockstep_b.AgreedTick(), kScenarioTicks);
        EXPECT_GT(driver.rendered_frame_count, 0u);
        ASSERT_EQ(peer_on.checkpoints.size(), 2u);
        ASSERT_EQ(peer_off.checkpoints.size(), 2u);
        EXPECT_EQ(peer_on.checkpoints[0].tick, 30u);
        EXPECT_EQ(peer_on.checkpoints[1].tick, 60u);
        for (std::size_t i = 0; i < peer_on.checkpoints.size(); ++i) {
            EXPECT_EQ(peer_on.checkpoints[i].tick, peer_off.checkpoints[i].tick);
            EXPECT_EQ(peer_on.checkpoints[i].world_hash, peer_off.checkpoints[i].world_hash);
            EXPECT_EQ(peer_on.checkpoints[i].terrain, peer_off.checkpoints[i].terrain);
            EXPECT_EQ(peer_on.checkpoints[i].water, peer_off.checkpoints[i].water);
            EXPECT_EQ(peer_on.checkpoints[i].entities, peer_off.checkpoints[i].entities);
        }
    }
    jobs.shutdown();
}

TEST(RenderHistoryOwnership, LockstepNegativeControlDetectsRealSimulationMutation) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    {
        GameSession session_a;
        GameSession session_b;
        ConfigureSession(session_a, root, jobs);
        ConfigureSession(session_b, root, jobs);
        ASSERT_TRUE(session_a.CreateWorld("LockstepControl", "2457", "default"));
        ASSERT_TRUE(session_b.LoadWorld(session_a.GetMetadata().worldId))
            << session_b.GetWorldOpenError();
        (void)ClockTestPlant(session_a.GetRegistry(), {5200, 0, 8});
        const auto mutated = ClockTestPlant(session_b.GetRegistry(), {5200, 0, 8});
        session_b.GetRegistry()
            .get<Luminumbra::Components::PlantGenomeComponent>(mutated)
            .genes[0] = 0.25f;

        auto header_a = std::make_shared<const replay::ReplayHeader>(
            replay::CaptureReplayHeader(session_a, 0, 0));
        auto header_b = std::make_shared<const replay::ReplayHeader>(
            replay::CaptureReplayHeader(session_b, 0, 0));

        LockstepPeer peer_a{&session_a, nullptr, {}, false};
        LockstepPeer peer_b{&session_b, nullptr, {}, false};

        auto [transport_a, transport_b] = net::MakeLoopbackPair();
        const auto config_a = MakePeerConfig(session_a, header_a, 0, 1);
        const auto config_b = MakePeerConfig(session_b, header_b, 1, 0);
        net::LockstepSession lockstep_a(config_a, transport_a.get(), MakePeerHooks(&peer_a));
        net::LockstepSession lockstep_b(config_b, transport_b.get(), MakePeerHooks(&peer_b));
        lockstep_a.SetDumpPath((root.path() / "control_a.lrec1").string());
        lockstep_b.SetDumpPath((root.path() / "control_b.lrec1").string());

        ASSERT_TRUE(transport_b->SendFrame(net::EncodeHello(
            net::MakeLockstepHello(config_b, transport_b->MaxFramePayloadBytes()))));
        ASSERT_TRUE(lockstep_a.Handshake()) << lockstep_a.Status().handshake_error;
        ASSERT_TRUE(lockstep_b.Handshake()) << lockstep_b.Status().handshake_error;

        (void)DriveLockstep(lockstep_a, lockstep_b, kCheckpointCadence);
        EXPECT_TRUE(lockstep_a.Status().desynced || lockstep_b.Status().desynced);
    }
    jobs.shutdown();
}

TEST(RenderHistoryOwnership, MotionVectorsTrackRenderedFramesWhenSimTicksAreSkipped) {
    rendering::RenderHistory history(7);
    rendering::HistoryWrites all_planes;
    all_planes.set();
    constexpr glm::dvec2 kRenderSize{64.0, 64.0};
    constexpr glm::dvec2 kStaticPoint{20.5, 14.25};

    // Advance 3 simulation ticks per rendered frame.
    std::uint64_t expected_rendered_frame = 1;
    glm::dvec2 prev_pos{10.0, 12.0};
    glm::dvec2 prev_jitter{0.0, 0.0};
    bool has_prev = false;

    for (std::uint64_t sim_tick = 3; sim_tick <= 15; sim_tick += 3) {
        const auto key = history.next_write();
        EXPECT_EQ(key.rendered_frame, expected_rendered_frame);

        // Negative control: publishing keyed by sim_tick instead of rendered_frame fails.
        const rendering::HistoryKey sim_tick_key{key.id, key.generation, sim_tick};
        if (sim_tick_key != key) {
            EXPECT_FALSE(history.publish(sim_tick_key, all_planes));
        }

        const auto frame_jitter = motion::JitterPixels(key.rendered_frame);
        const glm::dvec2 curr_pos{10.0 + static_cast<double>(sim_tick), 12.0};
        if (has_prev) {
            // Stationary point cancels jitter exactly using rendered-frame jitter.
            EXPECT_EQ(motion::VectorPixels({kStaticPoint + frame_jitter, frame_jitter},
                                           {kStaticPoint + prev_jitter, prev_jitter}),
                      glm::vec2(0.0f, 0.0f));
            // Negative control: mistaking sim_tick jitter for rendered-frame jitter breaks zero.
            const auto wrong_jitter = motion::JitterPixels(sim_tick);
            EXPECT_NE(wrong_jitter, frame_jitter);
            EXPECT_NE(motion::VectorPixels({kStaticPoint + frame_jitter, wrong_jitter},
                                           {kStaticPoint + prev_jitter, prev_jitter}),
                      glm::vec2(0.0f, 0.0f));

            // Moving point encodes full rendered-frame displacement (-3, 0), not single-tick (-1,
            // 0).
            const auto motion_px = motion::VectorPixels({curr_pos + frame_jitter, frame_jitter},
                                                        {prev_pos + prev_jitter, prev_jitter});
            EXPECT_EQ(motion_px, glm::vec2(-3.0f, 0.0f));
            const auto reprojected =
                motion::PreviousUv(curr_pos / kRenderSize, motion_px, kRenderSize);
            EXPECT_DOUBLE_EQ(reprojected.x, prev_pos.x / kRenderSize.x);
            EXPECT_DOUBLE_EQ(reprojected.y, prev_pos.y / kRenderSize.y);
        }

        ASSERT_TRUE(history.publish(key, all_planes));
        prev_pos = curr_pos;
        prev_jitter = frame_jitter;
        has_prev = true;
        ++expected_rendered_frame;
    }
}

TEST(RenderHistoryOwnership, MotionVectorsTrackRenderedFramesWhenSimTickIsDuplicated) {
    rendering::RenderHistory history(11);
    rendering::HistoryWrites all_planes;
    all_planes.set();
    constexpr std::uint64_t kFixedSimTick = 10;
    constexpr glm::dvec2 kStaticPoint{18.5, 9.5};

    glm::dvec2 prev_jitter{0.0, 0.0};
    bool has_prev = false;
    std::vector<glm::dvec2> seen_jitters;

    for (std::uint64_t frame = 1; frame <= 4; ++frame) {
        const auto key = history.next_write();
        EXPECT_EQ(key.rendered_frame, frame);

        // Negative control: reusing the fixed simulation tick key is rejected.
        const rendering::HistoryKey fixed_sim_key{key.id, key.generation, kFixedSimTick};
        EXPECT_FALSE(history.publish(fixed_sim_key, all_planes));

        const auto frame_jitter = motion::JitterPixels(key.rendered_frame);
        for (const auto& earlier : seen_jitters) {
            EXPECT_NE(frame_jitter, earlier);
        }
        seen_jitters.push_back(frame_jitter);

        if (has_prev) {
            EXPECT_EQ(motion::VectorPixels({kStaticPoint + frame_jitter, frame_jitter},
                                           {kStaticPoint + prev_jitter, prev_jitter}),
                      glm::vec2(0.0f, 0.0f));
            // Negative control: subtracting fixed sim-tick jitter leaves nonzero residual.
            const auto stale_jitter = motion::JitterPixels(kFixedSimTick);
            EXPECT_NE(stale_jitter, frame_jitter);
            EXPECT_NE(motion::VectorPixels({kStaticPoint + frame_jitter, stale_jitter},
                                           {kStaticPoint + prev_jitter, prev_jitter}),
                      glm::vec2(0.0f, 0.0f));
        }

        ASSERT_TRUE(history.publish(key, all_planes));
        prev_jitter = frame_jitter;
        has_prev = true;
    }
}

TEST(RenderHistoryOwnership, ExplicitResetClearsHistoryAndRejectsStaleWritesAcrossCadences) {
    constexpr std::array reasons{rendering::HistoryReset::CameraCut,
                                 rendering::HistoryReset::Resize,
                                 rendering::HistoryReset::Teleport,
                                 rendering::HistoryReset::MeshChange,
                                 rendering::HistoryReset::SkeletonChange,
                                 rendering::HistoryReset::DeviceReset};
    rendering::RenderHistory history(19);
    rendering::HistoryWrites all_planes;
    all_planes.set();

    for (const auto reason : reasons) {
        const auto valid_key = history.next_write();
        ASSERT_TRUE(history.publish(valid_key, all_planes));
        const auto stale_in_flight = history.next_write();

        history.reset(reason);
        EXPECT_EQ(history.last_reset(), reason);
        for (const auto resource : kAllResources) {
            if (reason == rendering::HistoryReset::Resize &&
                resource == rendering::HistoryResource::Exposure) {
                EXPECT_EQ(history.read(resource), valid_key);
            } else {
                EXPECT_FALSE(history.read(resource).has_value());
            }
        }
        EXPECT_EQ(history.next_write().generation, valid_key.generation + 1);
        EXPECT_EQ(history.next_write().rendered_frame, stale_in_flight.rendered_frame);
        EXPECT_FALSE(history.publish(stale_in_flight, all_planes));

        const auto post_reset_key = history.next_write();
        ASSERT_TRUE(history.publish(post_reset_key, all_planes));
        for (const auto resource : kAllResources) {
            EXPECT_EQ(history.read(resource), post_reset_key);
        }
    }
}

TEST(RenderHistoryOwnership, CommonAndServerSourcesContainNoRenderHistoryDependencies) {
    const fs::path source_root(LUMINUMBRA_SOURCE_ROOT);
    std::vector<BoundaryViolation> violations;
    const std::size_t common_files =
        ScanDirectory(source_root / "src/luminumbra_common", violations);
    const std::size_t server_files =
        ScanDirectory(source_root / "src/luminumbra_server", violations);

    EXPECT_GT(common_files, 0u);
    EXPECT_GT(server_files, 0u);
    EXPECT_TRUE(violations.empty()) << [&violations] {
        std::ostringstream out;
        for (const auto& v : violations) {
            out << v.path << ':' << v.line << ": " << v.reason << '\n';
        }
        return out.str();
    }();
}

TEST(RenderHistoryOwnership, BoundaryDetectorCatchesSimulatedLeaksAndIgnoresTrivia) {
    struct ScopedTempDir {
        fs::path path = CreateUniqueTempDirectory("render_history_boundary_");
        ~ScopedTempDir() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    };
    const ScopedTempDir temp_dir;
    const auto write_fixture = [&temp_dir](std::string_view rel, std::string_view content) {
        const fs::path dest = temp_dir.path / rel;
        fs::create_directories(dest.parent_path());
        std::ofstream out(dest, std::ios::binary | std::ios::trunc);
        out << content;
        return dest;
    };

    // Red-case 1: direct render-history header include.
    const auto include_leak =
        write_fixture("leak_include/SimSystem.cpp",
                      "#include \"luminumbra_client/rendering/RenderHistory.h\"\nvoid step() {}\n");
    // Red-case 2: backslash/case-variant include under a preprocessor branch.
    const auto branch_leak = write_fixture(
        "leak_branch/SimSystem.h",
        "#ifdef _WIN32\n#include <..\\luminumbra_client\\rendering\\MotionVectors.h>\n#endif\n");
    // Red-case 3: line-continuation obfuscated include.
    const auto continued_leak =
        write_fixture("leak_continued/SimSystem.cpp",
                      "#include \\\n\"luminumbra_client/rendering/GhostingMetrics.h\"\n");
    // Red-case 4: state reference without an include directive.
    const auto reference_leak =
        write_fixture("leak_ref/SimSystem.cpp",
                      "namespace Luminumbra::Rendering { class RenderHistory; }\n"
                      "void step(Luminumbra::Rendering::RenderHistory& h) { (void)h; }\n");
    // Green control: comments, raw strings, and C++20 digit separators only.
    const auto benign = write_fixture(
        "benign/SimSystem.cpp",
        "// RenderHistory is strictly render-owned; never #include \"RenderHistory.h\"\n"
        "/* MotionVectors.h JitterPixels HistoryKey */\n"
        "constexpr int kRate = 1'000'000;\n"
        "const char* kDoc = R\"doc(\n"
        "#include \"luminumbra_client/rendering/RenderHistory.h\"\n"
        "RenderHistory HistoryReset\n"
        ")doc\";\n"
        "const char* kNote = \"JitterPixels\";\n"
        "int value() { return kRate; }\n");

    std::vector<BoundaryViolation> v1;
    EXPECT_EQ(ScanDirectory(include_leak.parent_path(), v1), 1u);
    EXPECT_EQ(v1.size(), 1u);

    std::vector<BoundaryViolation> v2;
    EXPECT_EQ(ScanDirectory(branch_leak.parent_path(), v2), 1u);
    EXPECT_EQ(v2.size(), 1u);

    std::vector<BoundaryViolation> v3;
    EXPECT_EQ(ScanDirectory(continued_leak.parent_path(), v3), 1u);
    EXPECT_EQ(v3.size(), 1u);

    std::vector<BoundaryViolation> v4;
    EXPECT_EQ(ScanDirectory(reference_leak.parent_path(), v4), 1u);
    EXPECT_GE(v4.size(), 2u);

    std::vector<BoundaryViolation> v_benign;
    EXPECT_EQ(ScanDirectory(benign.parent_path(), v_benign), 1u);
    EXPECT_TRUE(v_benign.empty());
}

} // namespace
