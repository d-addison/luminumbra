#include "../support/ActiveRegionTour.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {
using Luminumbra::TestSupport::ActiveRegionTour;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::TestSupport::ParseActiveRegionTourOptions;
using Luminumbra::TestSupport::ReadClockTestFile;
using Luminumbra::TestSupport::WriteActiveRegionTour;
using Json = nlohmann::json;
using Key = std::array<int, 2>;

Key RegionKey(const Json& value) {
    return {value.at(0).get<int>(), value.at(1).get<int>()};
}

void Structure(const Json& value, const std::string& path, Json& result) {
    if (value.is_object()) {
        std::vector<std::string> keys;
        for (auto entry = value.begin(); entry != value.end(); ++entry) {
            keys.push_back(entry.key());
            Structure(entry.value(), path + '/' + entry.key(), result);
        }
        result[path] = keys;
    } else if (value.is_array()) {
        for (const auto& child : value) {
            Structure(child, path + "[]", result);
        }
    }
}

struct TourTally {
    std::map<Key, Json> previous;
    std::set<Key> freezes, recoveries;
    bool reduced = false, degrade = false;
};

void ScenarioInvariants(const Json& packet) {
    const auto& regions = packet.at("scenario").at("regions");
    ASSERT_EQ(regions.size(), 6u);
    const std::array<std::string, 6> roles{
        "visited", "pinned", "edited", "visited", "edited", "pinned"};
    for (unsigned index = 0; index < roles.size(); ++index) {
        EXPECT_EQ(regions.at(index).at("role"), roles[index]);
        EXPECT_EQ(regions.at(index).at("key"), Json::array({8 * index, 0}));
    }
    const auto& phases = packet.at("scenario").at("phases");
    EXPECT_EQ(phases.at(0).at("first_tick"), 1);
    EXPECT_EQ(phases.at(0).at("last_tick"), 48);
    EXPECT_EQ(phases.at(1).at("first_tick"), 49);
    EXPECT_EQ(phases.at(1).at("last_tick"), 101);
    EXPECT_EQ(phases.at(2).at("first_tick"), 102);
    EXPECT_EQ(phases.at(2).at("last_tick"), 103);
    EXPECT_EQ(phases.at(3).at("first_tick"), 104);
    EXPECT_EQ(phases.at(3).at("last_tick"), 105);
    EXPECT_LE(phases.at(3).at("last_tick").get<unsigned>() -
                  phases.at(3).at("first_tick").get<unsigned>() + 1,
              ActiveRegionTour::kReliefLimit);
}

std::map<Key, Json> FrameRecords(const Json& frame, const Json& regions, bool& reduced) {
    std::map<Key, Json> records;
    for (const auto& record : frame.at("records")) {
        records.emplace(RegionKey(record.at("key")), record);
        reduced = reduced || record.at("state") == 1;
        for (const auto& name : {"rank",
                                 "state",
                                 "cadence_shift",
                                 "cadence_phase",
                                 "last_ticked",
                                 "last_proximity",
                                 "last_edit",
                                 "frozen_at",
                                 "over_hold",
                                 "under_hold"}) {
            EXPECT_TRUE(record.at(name).is_number_integer());
        }
    }
    for (const auto& region : regions) {
        EXPECT_TRUE(records.contains(RegionKey(region.at("key"))));
    }
    return records;
}

void DueInvariants(const Json& frame, std::uint64_t tick, const std::map<Key, Json>& records) {
    unsigned rank = 0;
    std::set<Key> due;
    for (const auto& key_json : frame.at("due")) {
        const auto key = RegionKey(key_json);
        ASSERT_TRUE(records.contains(key));
        const auto& record = records.at(key);
        EXPECT_TRUE(due.insert(key).second);
        EXPECT_GE(record.at("rank").get<unsigned>(), rank);
        rank = record.at("rank").get<unsigned>();
        EXPECT_NE(record.at("state"), 2);
    }
    for (const auto& [key, record] : records) {
        const auto shift = record.at("cadence_shift").get<unsigned>();
        EXPECT_EQ(due.contains(key),
                  record.at("state") != 2 && (tick & ((std::uint64_t{1} << shift) - 1)) ==
                                                 record.at("cadence_phase").get<std::uint64_t>());
    }
}

void HoldOrderInvariants(const Json& record,
                         std::uint64_t tick,
                         bool degrading,
                         const std::map<Key, Json>& previous,
                         const std::map<Key, Json>& records) {
    for (const auto& [other_key, old] : previous) {
        const auto& current = records.at(other_key);
        const auto counter = degrading ? "over_hold" : "under_hold";
        if (old.at(counter).get<unsigned>() >= 1 && old.at("state") != (degrading ? 2 : 0) &&
            current.at("last_proximity") != tick && current.at("last_edit") != tick) {
            if (degrading) {
                EXPECT_LE(current.at("rank"), record.at("rank"));
            } else {
                EXPECT_GE(current.at("rank"), record.at("rank"));
            }
        }
    }
}

void TransitionInvariants(const Json& frame,
                          std::uint64_t tick,
                          const Json& phases,
                          const std::map<Key, Json>& records,
                          TourTally& tally) {
    unsigned budget = 0;
    for (const auto& transition : frame.at("transitions")) {
        const auto key = RegionKey(transition.at("key"));
        const auto& record = records.at(key);
        const auto before = transition.at("from").get<unsigned>();
        const auto after = transition.at("to").get<unsigned>();
        if (after == 2) {
            EXPECT_EQ(before, 1u);
            EXPECT_GT(record.at("frozen_at").get<std::uint64_t>(), 0u);
            EXPECT_LT(record.at("last_ticked").get<std::uint64_t>(), tick);
            if (key[1] == 0 && key[0] % 8 == 0) {
                EXPECT_NE(record.at("frozen_digest"), "0000000000000000");
                tally.freezes.insert(key);
            }
        }
        if (before == 2 && after < 2 &&
            tick >= phases.at(3).at("first_tick").get<std::uint64_t>()) {
            tally.recoveries.insert(key);
        }
        const bool arrival = key[1] == 0 && key[0] >= 0 && key[0] <= 40 && key[0] % 8 == 0 &&
                             tick == static_cast<unsigned>(key[0]) + 1;
        if (record.at("last_proximity") != tick && !arrival) {
            ++budget;
            HoldOrderInvariants(record, tick, after > before, tally.previous, records);
            tally.degrade = tally.degrade || after > before;
        }
    }
    EXPECT_LE(budget, 1u);
}

void PersistenceInvariants(const Json& packet) {
    for (const auto& region : packet.at("scenario").at("regions")) {
        const auto key = RegionKey(region.at("key"));
        bool found = false;
        for (const auto& row : packet.at("ledger_dump").at("records")) {
            if (row.at("x") == key[0] && row.at("z") == key[1]) {
                EXPECT_TRUE(row.at("visited").get<bool>());
                EXPECT_EQ(row.at("last_save"), packet.at("save").at("tick"));
                found = true;
            }
        }
        EXPECT_TRUE(found);
    }
    EXPECT_EQ(packet.at("reopen").at("exact_equal"), true);
    EXPECT_EQ(packet.at("reopen").at("ledger_digest"), packet.at("save").at("ledger_digest"));
    EXPECT_EQ(packet.at("reopen").at("world_hash"), packet.at("save").at("world_hash"));
    EXPECT_EQ(packet.at("continuation").size(), ActiveRegionTour::kContinuationTicks);
    for (const auto& row : packet.at("continuation")) {
        EXPECT_EQ(row.at("source_digest"), row.at("loaded_digest"));
        EXPECT_EQ(row.at("ledger_equal"), true);
    }
    Json structure = Json::object();
    Structure(packet, "", structure);
    const auto golden = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                        "tools/perf/fixtures/active-region-tour-structure.json";
    EXPECT_EQ(structure, Json::parse(ReadClockTestFile(golden)));
}

// Each helper's fatal failure ends the whole check, as the single function it was split from did.
void PacketInvariants(const Json& packet) {
    ASSERT_NO_FATAL_FAILURE(ScenarioInvariants(packet));
    const auto& regions = packet.at("scenario").at("regions");
    const auto& phases = packet.at("scenario").at("phases");
    TourTally tally;
    for (const auto& frame : packet.at("frames")) {
        const auto tick = frame.at("tick").get<std::uint64_t>();
        ASSERT_TRUE(frame.at("tick").is_number_integer());
        auto records = FrameRecords(frame, regions, tally.reduced);
        ASSERT_NO_FATAL_FAILURE(DueInvariants(frame, tick, records));
        TransitionInvariants(frame, tick, phases, records, tally);
        tally.previous = std::move(records);
    }
    EXPECT_TRUE(tally.reduced);
    EXPECT_TRUE(tally.degrade);
    for (int index = 0; index < 5; ++index) {
        EXPECT_TRUE(tally.freezes.contains(Key{index * 8, 0}));
    }
    EXPECT_TRUE(tally.recoveries.contains(Key{8, 0}));
    PersistenceInvariants(packet);
}
} // namespace

TEST(ActiveRegionTour, OptionsAcceptAllWorkersAndRefuseMalformedInputs) {
    HeadlessRoot root;
    const auto save = Luminumbra::Filesystem::GenericPathString(root.path() / "save");
    for (const auto* workers : {"1", "2", "4"}) {
        const std::vector<const char*> args{
            "tour", "--workers", workers, "--out", "packet.json", "--save-dir", save.c_str()};
        const auto parsed =
            ParseActiveRegionTourOptions(static_cast<int>(args.size()), args.data());
        EXPECT_EQ(parsed.workers, static_cast<unsigned>(*workers - '0'));
        EXPECT_EQ(parsed.output, "packet.json");
        EXPECT_EQ(parsed.save_directory, root.path() / "save");
    }
    const std::vector<const char*> reordered{
        "tour", "--save-dir", save.c_str(), "--out", "packet", "--workers", "2"};
    EXPECT_EQ(ParseActiveRegionTourOptions(7, reordered.data()).workers, 2u);
    const std::vector<const char*> unicode{
        "tour", "--workers", "1", "--out", "packet-\xc3\xa9.json", "--save-dir", save.c_str()};
    EXPECT_EQ(ParseActiveRegionTourOptions(7, unicode.data()).output,
              Luminumbra::Filesystem::PathFromUtf8("packet-\xc3\xa9.json"));
    EXPECT_THROW(ActiveRegionTour(3), std::invalid_argument);
    const std::vector<std::vector<const char*>> invalid{
        {"tour"},
        {"tour", "--workers", "1"},
        {"tour", "--workers", "3", "--out", "packet", "--save-dir", save.c_str()},
        {"tour", "--workers", "0", "--out", "packet", "--save-dir", save.c_str()},
        {"tour", "--workers", "01", "--out", "packet", "--save-dir", save.c_str()},
        {"tour", "--workers", "-1", "--out", "packet", "--save-dir", save.c_str()},
        {"tour", "--workers", "", "--out", "packet", "--save-dir", save.c_str()},
        {"tour", "--workers", "1", "--out", "", "--save-dir", save.c_str()},
        {"tour", "--workers", "1", "--out", "--out", "--save-dir", save.c_str()},
        {"tour", "--workers", "1", "--out", "packet", "--save-dir"},
        {"tour", "--workers", "1", "--out", "packet", "--unknown", save.c_str()},
        {"tour", "--workers", "1", "--workers", "2", "--save-dir", save.c_str()},
        {"tour", "--workers", "1", "--out", "packet", "--out", "other"},
        {"tour",
         "--workers",
         "1",
         "--out",
         "packet",
         "--save-dir",
         save.c_str(),
         "--out",
         "other"}};
    for (const auto& args : invalid) {
        EXPECT_THROW(ParseActiveRegionTourOptions(static_cast<int>(args.size()), args.data()),
                     std::invalid_argument);
    }
    const auto nested_output =
        Luminumbra::Filesystem::GenericPathString(root.path() / "save/packet.json");
    const std::vector<const char*> overlapping{
        "tour", "--workers", "1", "--out", nested_output.c_str(), "--save-dir", save.c_str()};
    EXPECT_THROW(ParseActiveRegionTourOptions(7, overlapping.data()), std::invalid_argument);
    ASSERT_TRUE(std::filesystem::create_directory(root.path() / "save"));
    const std::vector<const char*> args{
        "tour", "--workers", "1", "--out", "packet", "--save-dir", save.c_str()};
    EXPECT_THROW(ParseActiveRegionTourOptions(static_cast<int>(args.size()), args.data()),
                 std::invalid_argument);
    ActiveRegionTour driver(1);
    EXPECT_THROW(driver.Capture(root.path() / "save"), std::invalid_argument);
    EXPECT_TRUE(std::filesystem::is_empty(root.path() / "save"));
}

TEST(ActiveRegionTour, WorkersMatchAndSaveReopenIsExact) {
    HeadlessRoot root;
    Json reference;
    std::string reference_index;
    for (const unsigned workers : {1u, 2u, 4u}) {
        SCOPED_TRACE(workers);
        ActiveRegionTour driver(workers);
        const auto save = root.path() / ("workers-" + std::to_string(workers));
        const auto packet = driver.Capture(save);
        ASSERT_NO_FATAL_FAILURE(PacketInvariants(packet));
        EXPECT_TRUE(std::filesystem::exists(save / "chunks/region/active-regions.arl"));
        // The index includes the metadata checksum. Catch a wall-clock input even
        // when all three workers happen to create their worlds in the same second.
        const auto metadata = Json::parse(ReadClockTestFile(save / "world_info.json"));
        EXPECT_EQ(metadata.at("creationTime"), 0);
        const auto index = ReadClockTestFile(save / "chunks/region/snapshot.json");
        ASSERT_FALSE(index.empty());
        if (workers == 1) {
            reference = packet;
            reference_index = index;
        } else {
            EXPECT_EQ(index, reference_index);
            EXPECT_EQ(packet.at("frames"), reference.at("frames"));
            EXPECT_EQ(packet.at("save"), reference.at("save"));
            EXPECT_EQ(packet.at("ledger_dump"), reference.at("ledger_dump"));
        }
    }
}

TEST(ActiveRegionTour, PacketWriterIsAtomicOnFailures) {
    using Luminumbra::Persistence::WorldSaveService;
    Luminumbra::TestSupport::ScopedTempFile output("tour_packet_", ".json");
    WriteActiveRegionTour(output.Path(), {{"value", 1}});
    const auto original = ReadClockTestFile(output.Path());
    WorldSaveService::set_interrupt_before_region_replace_for_testing(true);
    EXPECT_THROW(WriteActiveRegionTour(output.Path(), {{"value", 2}}), std::runtime_error);
    const auto absent = output.Path().parent_path() / "absent.json";
    WorldSaveService::set_interrupt_before_region_replace_for_testing(true);
    EXPECT_THROW(WriteActiveRegionTour(absent, {{"value", 1}}), std::runtime_error);
    WorldSaveService::set_interrupt_before_region_replace_for_testing(false);
    EXPECT_EQ(ReadClockTestFile(output.Path()), original);
    EXPECT_FALSE(std::filesystem::exists(absent));
    EXPECT_THROW(WriteActiveRegionTour(output.Path() / "child", {{"value", 1}}),
                 std::runtime_error);
    const auto occupied = output.Path().parent_path() / "occupied";
    ASSERT_TRUE(std::filesystem::create_directory(occupied));
    EXPECT_THROW(WriteActiveRegionTour(occupied, {{"value", 1}}), std::runtime_error);
    EXPECT_TRUE(std::filesystem::is_empty(occupied));
    EXPECT_THROW(
        WriteActiveRegionTour(output.Path(), {{"value", std::string(1, static_cast<char>(0xff))}}),
        Json::type_error);
    EXPECT_EQ(ReadClockTestFile(output.Path()), original);
    WriteActiveRegionTour(output.Path(), {{"value", 2}});
    EXPECT_EQ(Json::parse(ReadClockTestFile(output.Path())), (Json{{"value", 2}}));
}
