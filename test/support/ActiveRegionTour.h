#pragma once

// Bounded diagnostic driver only; never include from src/.
#include "../../tools/active_regions_dump.h"
#include "ActiveRegionAcceptanceWorld.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/persistence/WorldSaveService.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace Luminumbra::TestSupport {

struct ActiveRegionTourOptions {
    unsigned workers = 1;
    std::filesystem::path output;
    std::filesystem::path save_directory;
};

inline ActiveRegionTourOptions ParseActiveRegionTourOptions(int argc, const char* const* argv) {
    constexpr auto usage = "usage: active_region_tour --workers <1|2|4> --out <packet.json> "
                           "--save-dir <new directory>";
    if (argc != 7) {
        throw std::invalid_argument(usage);
    }
    ActiveRegionTourOptions options;
    bool workers = false, output = false, save = false;
    for (int index = 1; index < argc; index += 2) {
        const std::string_view token(argv[index]), value(argv[index + 1]);
        if (value.empty() || value.starts_with("--")) {
            throw std::invalid_argument(usage);
        }
        if (token == "--workers" && !workers && (value == "1" || value == "2" || value == "4")) {
            options.workers = static_cast<unsigned>(value.front() - '0');
            workers = true;
        } else if (token == "--out" && !output) {
            options.output = Filesystem::PathFromUtf8(value);
            output = true;
        } else if (token == "--save-dir" && !save) {
            options.save_directory = Filesystem::PathFromUtf8(value);
            save = true;
        } else {
            throw std::invalid_argument(usage);
        }
    }
    if (!workers || !output || !save) {
        throw std::invalid_argument(usage);
    }
    if (std::filesystem::symlink_status(options.save_directory).type() !=
        std::filesystem::file_type::not_found) {
        throw std::invalid_argument("save directory must not exist");
    }
    const auto save_path = Filesystem::WeaklyCanonicalPath(options.save_directory);
    const auto output_path = Filesystem::WeaklyCanonicalPath(options.output);
    auto save_component = save_path.begin();
    auto output_component = output_path.begin();
    // Compare complete native components, including Windows short-name expansion
    // and ordinal case folding, so publishing cannot overwrite the copied ledger.
    while (save_component != save_path.end() && output_component != output_path.end() &&
           Filesystem::PathSpellingEqual(*save_component, *output_component)) {
        ++save_component;
        ++output_component;
    }
    if (save_component == save_path.end()) {
        throw std::invalid_argument("packet must be outside save directory");
    }
    return options;
}

inline void WriteActiveRegionTour(const std::filesystem::path& path, const nlohmann::json& packet) {
    // The shared writer closes staging handles before replacement on Windows and POSIX.
    if (!Persistence::WorldSaveService::write_file_durably(path, packet.dump() + '\n')) {
        throw std::runtime_error("cannot write active-region tour packet");
    }
}

class ActiveRegionTour {
public:
    static constexpr unsigned kDwellTicks = 8;
    static constexpr unsigned kSettleLimit = 256;
    static constexpr unsigned kReliefLimit = 256;
    static constexpr unsigned kContinuationTicks = 2;

    explicit ActiveRegionTour(unsigned workers)
        : fixture_(CheckedWorkers(workers))
        , workers_(workers) {}

    nlohmann::json Capture(const std::filesystem::path& destination) {
        // Exclusive creation also refuses a destination introduced after option parsing.
        if (!std::filesystem::create_directory(destination)) {
            throw std::invalid_argument("save directory must not exist");
        }
        world::GameSession source, loaded;
        fixture_.Configure(source);
        // The snapshot index hashes world_info.json. Give this fixture a fixed
        // creation time before the real save so independent worker runs match.
        const_cast<world::WorldMetadata&>(source.GetMetadata()).creationTime = 0;
        nlohmann::json regions = nlohmann::json::array(), stops = nlohmann::json::array();
        for (unsigned index = 0; index < kRoles.size(); ++index) {
            const auto key = Key(index);
            const IVec3 coords(key.x * 32, 0, 0);
            auto chunk = std::make_shared<Chunk>(coords);
            chunk->set_state(ChunkState::Idle);
            chunk->heightmap_data = {8.0f, 8.5f, 9.0f};
            chunk->mark_voxel_data_dirty();
            if (!source.GetWorldSystem()->adopt_streamed_chunk(chunk)) {
                throw std::runtime_error("cannot adopt tour authority");
            }
            // Declare the authority owner before the first frame using public inputs.
            // Unpin immediately; the route applies the persistent role only on arrival.
            source.PinActiveRegion(key, true);
            source.PinActiveRegion(key, false);
            regions.push_back({{"key", {key.x, key.z}},
                               {"role", kRoles[index]},
                               {"rank", Rank(kRoles[index])},
                               {"chunk", {coords.x, coords.y, coords.z}},
                               {"saved_member", Member(key)}});
        }
        nlohmann::json frames = nlohmann::json::array(), phases = nlohmann::json::array();
        std::size_t entries = 0;
        for (unsigned index = 0; index < kRoles.size(); ++index) {
            const auto position = Anchor(index);
            source.SetLocalPlayerSimulationPosition(position, true);
            if (kRoles[index] == "pinned") {
                source.PinActiveRegion(Key(index), true);
            } else if (kRoles[index] == "edited") {
                source.NotifyGroundObjectEdit(position);
            }
            stops.push_back({{"index", index},
                             {"name", "stop-" + std::to_string(index)},
                             {"anchor", Coordinates(position)},
                             {"role", kRoles[index]},
                             {"region", {Key(index).x, 0}},
                             {"arrival_tick", source.GetSimulationTickCount() + 1},
                             {"dwell_ticks", kDwellTicks}});
            for (unsigned dwell = 0; dwell < kDwellTicks; ++dwell) {
                Step(source, Key(index), 11);
                AppendFrame(source, frames, entries);
            }
        }
        phases.push_back(
            {{"name", "tour"}, {"first_tick", 1}, {"last_tick", frames.back()["tick"]}});
        const auto settle_first = source.GetSimulationTickCount() + 1;
        unsigned settle = 0;
        do {
            if (++settle > kSettleLimit) {
                throw std::runtime_error("tour settle did not freeze all departed records");
            }
            Step(source, Key(5), 11);
            AppendFrame(source, frames, entries);
        } while (!Settled(source));
        const auto save_tick = source.GetSimulationTickCount();
        phases.push_back(
            {{"name", "settle"}, {"first_tick", settle_first}, {"last_tick", save_tick}});
        if (!source.IsSimulationTickBoundary() || !source.SaveWorldState()) {
            throw std::runtime_error("cannot save tour: " + source.GetWorldOpenError());
        }
        const auto& ledger = source.GetActiveRegionLedger();
        const auto ledger_digest = Persistence::StableChecksum(ledger.encode());
        const auto world_hash = SessionWorldHash(source);
        // Save acknowledges last_save; the saved frame describes this boundary exactly.
        frames.back()["ledger_digest"] = Persistence::StableChecksum(ledger.canonical_bytes());
        fixture_.Configure(loaded);
        if (!loaded.LoadWorldStateFrom(source.GetWorldSaveDir())) {
            throw std::runtime_error("cannot reopen tour: " + loaded.GetWorldOpenError());
        }
        RequireEqual(source, loaded);
        CopySaveTree(source.GetWorldSaveDir(), destination);
        const auto dump =
            Tools::DumpActiveRegions(destination / "chunks/region/active-regions.arl");
        if (dump.status != Tools::ActiveRegionDumpStatus::Ok) {
            throw std::runtime_error("cannot dump tour ledger: " + dump.error);
        }
        const auto document = nlohmann::json::parse(dump.document);
        nlohmann::json members = nlohmann::json::object();
        for (unsigned index = 0; index < kRoles.size(); ++index) {
            const auto key = Key(index);
            members[std::to_string(key.x) + ',' + std::to_string(key.z)] = Member(key);
        }
        nlohmann::json continuation = nlohmann::json::array();
        for (unsigned index = 0; index < kContinuationTicks; ++index) {
            Step(source, Key(5), 11);
            Step(loaded, Key(5), 11);
            RequireEqual(source, loaded);
            if (source.GetRegionSchedule().digest != loaded.GetRegionSchedule().digest) {
                throw std::runtime_error("tour continuation schedule mismatch");
            }
            continuation.push_back({{"tick", loaded.GetSimulationTickCount()},
                                    {"source_digest", source.GetRegionSchedule().digest},
                                    {"loaded_digest", loaded.GetRegionSchedule().digest},
                                    {"ledger_equal", true}});
            AppendFrame(loaded, frames, entries);
        }
        phases.push_back({{"name", "continuation"},
                          {"first_tick", save_tick + 1},
                          {"last_tick", loaded.GetSimulationTickCount()}});
        const auto relief_first = loaded.GetSimulationTickCount() + 1;
        unsigned relief = 0;
        do {
            if (++relief > kReliefLimit) {
                throw std::runtime_error("tour relief did not recover pinned regions");
            }
            Step(loaded, Key(5), 0);
            AppendFrame(loaded, frames, entries);
        } while (loaded.GetActiveRegionLedger().records().at(Key(1)).state ==
                     world::RegionState::Frozen ||
                 loaded.GetActiveRegionLedger().records().at(Key(5)).state ==
                     world::RegionState::Frozen);
        phases.push_back({{"name", "relief"},
                          {"first_tick", relief_first},
                          {"last_tick", loaded.GetSimulationTickCount()}});
        return {{"schema", "luminumbra.active_region_tour_packet.v1"},
                {"scenario",
                 {{"name", "luminumbra.persistent_region_tour.v1"},
                  {"seed", "1337"},
                  {"preset", "default"},
                  {"workers", workers_},
                  {"scheduler", {{"work_limit", 10}, {"hold_ticks", 2}, {"reduced_shift", 1}}},
                  {"stops", std::move(stops)},
                  {"phases", std::move(phases)},
                  {"regions", std::move(regions)}}},
                {"frames", std::move(frames)},
                {"save",
                 {{"tick", save_tick},
                  {"ledger_bytes", document.at("source_bytes")},
                  {"ledger_digest", ledger_digest},
                  {"world_hash", world_hash},
                  {"members", std::move(members)}}},
                {"reopen",
                 {{"exact_equal", true},
                  {"ledger_digest", ledger_digest},
                  {"world_hash", world_hash},
                  {"continuation_ticks", kContinuationTicks}}},
                {"continuation", std::move(continuation)},
                {"ledger_dump", document}};
    }

private:
    static void CopySaveTree(const std::filesystem::path& source,
                             const std::filesystem::path& destination) {
        // At most 4096 files / 8192 entries, 256 MiB per file and 1 GiB total.
        // Size and bytes use the same replacement-safe handle on both platforms.
        std::uint64_t remaining = 1024u * 1024u * 1024u;
        std::size_t entries = 0, files = 0;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(source)) {
            if (++entries > 8192) {
                throw std::runtime_error("tour save entry bound exceeded");
            }
            const auto relative = entry.path().lexically_relative(source);
            const auto target = destination / relative;
            const auto status = entry.symlink_status();
            if (status.type() == std::filesystem::file_type::directory) {
                if (!std::filesystem::create_directory(target)) {
                    throw std::runtime_error("tour copy directory already exists");
                }
                continue;
            }
            if (++files > 4096 || status.type() != std::filesystem::file_type::regular) {
                throw std::runtime_error("cannot open tour save member");
            }
            Filesystem::VerifiedFileInput input(entry.path());
            const auto size = input.size();
            std::string bytes;
            if (size > 256u * 1024u * 1024u || size > remaining || size > bytes.max_size()) {
                throw std::runtime_error("tour save byte bound exceeded");
            }
            remaining -= size;
            bytes.reserve(static_cast<std::size_t>(size));
            std::array<char, 65536> buffer{}; // At most 64 KiB per verified handle read.
            while (bytes.size() < size) {
                const auto count = input.read(buffer);
                if (count == 0 || count > size - bytes.size()) {
                    throw std::runtime_error("tour save member changed while copying");
                }
                bytes.append(buffer.data(), count);
            }
            if (input.read(buffer) != 0 ||
                !Persistence::WorldSaveService::write_file_durably(target, bytes)) {
                throw std::runtime_error("cannot copy tour save member");
            }
        }
    }
    static unsigned CheckedWorkers(unsigned workers) {
        if (workers != 1 && workers != 2 && workers != 4) {
            throw std::invalid_argument("unsupported worker count");
        }
        return workers;
    }
    static constexpr std::array<std::string_view, 6> kRoles{
        "visited", "pinned", "edited", "visited", "edited", "pinned"};
    static world::RegionKey Key(unsigned index) {
        return {static_cast<std::int32_t>(8 * index), 0};
    }
    static Vec3 Anchor(unsigned index) {
        return {static_cast<float>(8 * index * 512 + 256), 0, 256};
    }
    static nlohmann::json Coordinates(const Vec3& position) {
        return {static_cast<std::int32_t>(position.x),
                static_cast<std::int32_t>(position.y),
                static_cast<std::int32_t>(position.z)};
    }
    static unsigned Rank(std::string_view role) {
        return role == "pinned" ? 0u : role == "edited" ? 1u : 2u;
    }
    static std::string Member(world::RegionKey key) {
        return "chunks/region/r." + std::to_string(key.x) + '.' + std::to_string(key.z) + ".lmr";
    }
    static void Step(world::GameSession& session, world::RegionKey key, std::uint64_t work) {
        // Same diagnostic reset as ActiveRegionAcceptance: exclude ambient completed work.
        auto& ledger = const_cast<world::ActiveRegionLedger&>(session.GetActiveRegionLedger());
        ledger.clear_completed_work();
        session.RecordActiveRegionWork({key, work, 0, 0, 0});
        if (session.TickSimulation(session.GetSimulationClock().fixed_dt()) != 1 ||
            session.GetRegionSchedulerFault()) {
            throw std::runtime_error("tour simulation tick refused");
        }
    }
    static bool Settled(const world::GameSession& session) {
        const auto tick = session.GetSimulationTickCount();
        for (const auto& [key, record] : session.GetActiveRegionLedger().records()) {
            (void)key;
            if (record.last_proximity != tick && record.state != world::RegionState::Frozen) {
                return false;
            }
        }
        return true;
    }
    static void RequireEqual(world::GameSession& source, world::GameSession& loaded) {
        const auto& original = source.GetActiveRegionLedger();
        const auto& reopened = loaded.GetActiveRegionLedger();
        if (original.encode() != reopened.encode() ||
            original.canonical_bytes() != reopened.canonical_bytes() ||
            SessionWorldHash(source) != SessionWorldHash(loaded)) {
            throw std::runtime_error("tour reopen authority mismatch");
        }
    }
    static std::string Hex(std::uint64_t value) {
        constexpr std::string_view digits = "0123456789abcdef";
        std::string result(16, '0');
        for (unsigned index = 0; index < 16; ++index) {
            result[index] = digits[(value >> (4 * (15 - index))) & 15];
        }
        return result;
    }
    static void
    AppendFrame(const world::GameSession& session, nlohmann::json& frames, std::size_t& entries) {
        const auto& ledger = session.GetActiveRegionLedger();
        // At most 200,000 recorded entries and 562 ticks; bound before allocating JSON.
        if (frames.size() >= 562 || ledger.records().size() > 200000 - entries) {
            throw std::runtime_error("tour frame capacity exceeded");
        }
        entries += ledger.records().size();
        nlohmann::json records = nlohmann::json::array(), due = nlohmann::json::array();
        nlohmann::json transitions = nlohmann::json::array();
        for (const auto& [key, record] : ledger.records()) {
            records.push_back({{"key", {key.x, key.z}},
                               {"rank",
                                record.pinned   ? 0
                                : record.edited ? 1
                                                : 2},
                               {"state", static_cast<unsigned>(record.state)},
                               {"cadence_shift", record.cadence_shift},
                               {"cadence_phase", record.cadence_phase},
                               {"last_ticked", record.last_ticked},
                               {"last_proximity", record.last_proximity},
                               {"last_edit", record.last_edit},
                               {"frozen_at", record.frozen_at},
                               {"frozen_digest", Hex(record.frozen_digest)},
                               {"over_hold", record.over_hold},
                               {"under_hold", record.under_hold}});
        }
        const auto& schedule = session.GetRegionSchedule();
        for (const auto& key : schedule.due) {
            due.push_back({key.x, key.z});
        }
        for (const auto& transition : schedule.transitions) {
            transitions.push_back({{"key", {transition.key.x, transition.key.z}},
                                   {"from", static_cast<unsigned>(transition.from)},
                                   {"to", static_cast<unsigned>(transition.to)}});
        }
        const auto& anchor = ledger.local_anchor();
        if (!anchor) {
            throw std::runtime_error("tour lost its walking anchor");
        }
        frames.push_back({{"tick", session.GetSimulationTickCount()},
                          {"anchor", Coordinates(*anchor)},
                          {"schedule_digest", schedule.digest},
                          {"schedule_work", schedule.work},
                          {"ledger_digest", Persistence::StableChecksum(ledger.canonical_bytes())},
                          {"due", std::move(due)},
                          {"transitions", std::move(transitions)},
                          {"records", std::move(records)}});
    }
    ActiveRegionAcceptanceWorld fixture_;
    unsigned workers_;
};
} // namespace Luminumbra::TestSupport
