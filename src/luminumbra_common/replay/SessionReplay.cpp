// Game half of ReplayStream.h: reads replay identity from, and applies recorded body
// ticks to, the composed game session. The stream format itself stays in ReplayStream.cpp.

#include "replay/ReplayStream.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>

#include "core/EngineVersion.h"
#include "systems/WeatherSystem.h"
#include "world/GameSession.h"
#include "world/SurfaceWorkBudget.h"

namespace Luminumbra::Replay {

const BodyReplayBoot* BodyBootOf(const world::GameSession& session) {
    return session.GetRegistry().ctx().find<BodyReplayBoot>();
}

bool InstallBodyReplay(world::GameSession& session,
                       const BodyReplayBoot& boot,
                       bool reverse_storage) {
    if (session.GetSimulationTickCount() || session.BodyParticipationActive() ||
        BodyBootOf(session) || session.GetWeatherSchedule() || EncodeBodyBoot(boot).empty() ||
        boot.identity.rules_revision !=
            session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision())
        return false;
    const auto spawn = session.GetMetadata().spawnPoint;
    std::array<std::int64_t, 3> origin{};
    for (int i = 0; i < 3; ++i)
        if (!body::MetresToMm(
                spawn[i], body::kSweepWorldRangeMm / 2, origin[static_cast<std::size_t>(i)]))
            return false;
    auto members = boot.roster;
    if (reverse_storage)
        std::ranges::reverse(members);
    for (const auto& member : members) {
        auto entry = detail::SpawnBody(boot, member, origin);
        if (!session.AddBodyParticipant(std::move(entry))) {
            for (const auto& added : members)
                session.RemoveBodyParticipant(added.key);
            return false;
        }
    }
    session.GetRegistry().ctx().emplace<BodyReplayBoot>(boot);
    session.GetRegistry().ctx().emplace<BodyReplayWork>();
    return true;
}

BodyTickStatus ConsumeBodyTick(world::GameSession& session,
                               BodyTickRecord& record,
                               const std::function<bool()>& step,
                               std::string& error) {
    const auto* boot = BodyBootOf(session);
    auto& roster = session.BodyRoster();
    error = "body roster or tick";
    if (!boot || !record.tick || record.tick != session.GetSimulationTickCount() + 1)
        return BodyTickStatus::Refused;
    auto& work = session.GetRegistry().ctx().get<BodyReplayWork>();
    if (!work.Begin(*boot, record.tick, record.sources.size()) ||
        roster.size() != boot->roster.size() || record.sources.size() != roster.size() ||
        !record.WithinLimits())
        return BodyTickStatus::Refused;
    auto staged = roster;
    auto consumed = record;
    if (!detail::StageBodyInputs(
            *boot, session.GetMetadata().resolvedSeed, staged, consumed, work, error))
        return BodyTickStatus::Refused;
    std::swap(roster, staged);
    if (!step()) {
        std::swap(roster, staged);
        return BodyTickStatus::Retry;
    }
    const auto& result = session.LastBodyStep();
    error = "body publication";
    if (result.status != body::StepStatus::Published || result.tick != record.tick ||
        result.published.size() != roster.size()) {
        std::swap(roster, staged);
        return BodyTickStatus::Refused;
    }
    for (const auto& input : consumed.sources) {
        const auto* entry = roster.Find(input.key);
        if (!entry || entry->ledger.state().tick != record.tick ||
            entry->ledger.state().ledger.carry.gap_run != input.gap_run) {
            std::swap(roster, staged);
            return BodyTickStatus::Refused;
        }
    }
    record = std::move(consumed);
    error.clear();
    return BodyTickStatus::Consumed;
}

world::AuthorityBootDescriptor CaptureReplayBoot(const world::GameSession& session,
                                                 std::uint32_t seed,
                                                 const world::WorldCalendar& calendar,
                                                 world::AuthorityBootDescriptor boot) {
    const auto values = session.EffectiveIdentityValues();
    boot.authority_rules_revision = values.EffectiveAuthorityRulesRevision();
    boot.resolved_world_seed = seed;
    boot.system_config_identity = session.SystemConfigIdentity(calendar);
    static_assert(boot.system_gates.size() == values.enabled.size());
    static_assert(boot.scalar_bits.size() + boot.lifetime_bits.size() == values.scalars.size());
    // Fixed registry slots: 25 gates, 46 scalar/vector settings and 4 lifetime scalars.
    for (std::size_t i = 0; i < boot.system_gates.size(); ++i) {
        boot.system_gates[i] = static_cast<std::uint8_t>(values.enabled[i]);
    }
    for (std::size_t i = 0; i < boot.scalar_bits.size(); ++i) {
        boot.scalar_bits[i] = std::bit_cast<std::uint64_t>(values.scalars[i]);
        for (std::size_t axis = 0; axis < 3; ++axis) {
            boot.vector_bits[i][axis] =
                std::bit_cast<std::uint32_t>(values.vectors[i][static_cast<int>(axis)]);
        }
    }
    for (std::size_t i = 0; i < boot.lifetime_bits.size(); ++i) {
        boot.lifetime_bits[i] =
            std::bit_cast<std::uint64_t>(values.scalars[boot.scalar_bits.size() + i]);
    }
    boot.finite_hydrology = values.finite_hydrology_enabled;
    boot.weather_rain_scale_mm = values.weather_rain_scale_mm;
    boot.region_work_limit = values.region_work_limit;
    boot.region_hold_ticks = values.region_hold_ticks;
    boot.region_reduced_shift = values.region_reduced_shift;
    boot.day_length_ticks = calendar.dayLengthTicks;
    boot.days_per_year = calendar.daysPerYear;
    boot.daylight_numerator = calendar.daylightNumerator;
    boot.daylight_denominator = calendar.daylightDenominator;
    boot.lunar_cycle_days = calendar.lunarCycleDays;
    return boot;
}

ReplayHeader CaptureReplayHeader(const world::GameSession& session,
                                 std::uint32_t surface_radius,
                                 std::uint32_t collision_radius,
                                 world::AuthorityBootDescriptor workload) {
    if (session.GetSimulationTickCount() != 0 ||
        !World::SurfaceRadiiSupported(surface_radius, collision_radius) ||
        session.PresetContentHash().empty()) {
        throw std::invalid_argument("Replay requires a fresh boot at tick zero");
    }
    ReplayHeader header;
    const auto* bodies = BodyBootOf(session);
    // A host's own avatars start from the boot alone, so their count pins them.
    // Any other body needs its own sealed boot.
    const auto& roster = session.BodyRoster().entries();
    const bool host_avatars =
        !bodies && !workload.bodies && !roster.empty() && workload.avatar_count == roster.size() &&
        std::ranges::all_of(roster, [&](const auto& entry) {
            const auto& key = entry.ledger.state().key;
            return key.kind == luminumbra::body::BodyKind::Avatar && key.generation == 1 &&
                   key.id >= 1 && key.id <= workload.avatar_count;
        });
    if (!host_avatars && (session.BodyParticipationActive() || bodies || workload.bodies)) {
        if (!bodies || bodies->roster.size() != session.BodyRoster().size() ||
            (workload.bodies && *workload.bodies != *bodies) ||
            std::ranges::any_of(bodies->roster, [&](const auto& spawn) {
                return !session.BodyRoster().Find(spawn.key);
            }))
            throw std::invalid_argument("Unpinned body replay roster");
        workload.bodies = *bodies;
    }
    header.version = workload.bodies ? kLrec1BodyVersion : kLrec1BootVersion;
    header.packages = session.PackageIdentities();
    header.seed_string = session.GetMetadata().seed;
    header.seed = kResolvedSeedTag | session.GetMetadata().resolvedSeed;
    header.preset = session.GetMetadata().worldType;
    header.preset_hash = std::strtoull(Fnv1a64Hex(header.preset).c_str(), nullptr, 16);
    header.surface_radius = surface_radius;
    header.collision_radius = collision_radius;
    header.engine_version = std::string(luminumbra::core::GetEngineVersionString());
    header.system_config_identity = session.SystemConfigIdentity();
    header.preset_content_hash = session.PresetContentHash();
    if (const auto* schedule = session.GetWeatherSchedule()) {
        if (const auto unsupported = UnsupportedScheduledWorkload(workload); !unsupported.empty()) {
            throw std::invalid_argument("Scheduled weather recordings cannot record " +
                                        std::string(unsupported) +
                                        ": the schedule-only replay header cannot reconstruct it");
        }
        header.version = kLrec1WeatherVersion;
        header.weather_schedule = schedule->canonical_bytes();
    } else {
        header.authority_boot = CaptureReplayBoot(session,
                                                  session.GetMetadata().resolvedSeed,
                                                  session.GetRenderCalendar(),
                                                  std::move(workload));
    }
    return header;
}

} // namespace Luminumbra::Replay
