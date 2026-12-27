#include "diagnostics/LimitLedger.h"
#include "diagnostics/TerrainAnalysis.h"
#include "world/FarLodStore.h"
#include "world/TerrainSpawn.h"

#include <cmath>
#include <fstream>
#include <gtest/gtest.h>
#include <iostream>
#include <map>
#include <set>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::World;
using namespace Luminumbra::World::Analysis;
using Json = nlohmann::json;
namespace fs = std::filesystem;
const fs::path root = LUMINUMBRA_SOURCE_ROOT;
const auto presets = root / "worlds/atlas/presets";
const auto fixtures = root / "test/fixtures/worldgen";

struct Limits {
    double steep, jaggedness, connected;
};
struct Bounds {
    Limits terrain;
    double landMin, landMax, boundary;
};

// The new dramatic presets (green karst, stepped rivers) are limited by what a player can do and
// what the owner asked for, not by what they measured when first tuned: dramatic land that can
// still be crossed on foot. Their terrain and land limits are those of the steepest shipped
// world that is crossed on foot, mountains, and their habitats use the shared table. At a biome
// border the ground may rise at most two thirds of what the player's own slope limit lets a body
// climb, so a border is never a wall.
const double kBorderRise =
    std::tan(kPlayerMaxSlopeDegrees * 3.14159265358979323846 / 180.0) * (2.0 / 3.0);

const std::map<std::string, Bounds> worlds{
    {"default", {{.02, .23, .90}, .80, .98, .50}},
    {"temperate_forest", {{.02, .20, .90}, .80, .98, .50}},
    {"flat_lands", {{.001, .05, .99}, 1, 1, .20}},
    {"archipelago", {{.02, .18, .30}, .10, .30, .50}},
    {"caverns", {{.04, .23, .90}, .80, .98, .65}},
    {"cave_dense", {{.04, .23, .90}, .80, .98, .65}},
    {"mountains", {{.06, .32, .90}, .80, .98, .65}},
    {"mountains_band_limited", {{.05, .27, .90}, .80, .98, .65}},
    {"amplified", {{.06, .32, .90}, .80, .98, .65}},
    {"green_karst", {{.06, .32, .90}, .80, .98, kBorderRise}},
    {"stepped_rivers", {{.06, .32, .90}, .80, .98, kBorderRise}},
};
const std::map<std::string, Limits> biomes{
    {"alpine", {.16, .45, .80}},
    {"highlands", {.22, .55, .75}},
    {"badlands", {.10, .50, .85}},
    {"woodland", {.08, .45, .85}},
    {"desert", {.06, .33, .85}},
    {"plains", {.06, .33, .85}},
    {"strand", {.06, .33, .85}},
    {"tundra", {.06, .33, .85}},
    {"wetland", {.06, .33, .85}},
};

std::string Violation(const Json& row, const Bounds& bounds) {
    const auto check = [](const Json& stats, const Limits& limits, bool islands) -> std::string {
        if (!(stats.at("steep").get<double>() <= limits.steep))
            return "steep";
        if (!(stats.at("jaggedness").get<double>() <= limits.jaggedness))
            return "jaggedness";
        if (stats.at("land") != 0 &&
            !(stats.at(islands ? "best_component" : "connected").get<double>() >=
              (islands ? .10 : limits.connected)))
            return "connected";
        return {};
    };
    const auto issue = check(row, bounds.terrain, false);
    if (!issue.empty())
        return issue;
    const double land = row.at("land");
    if (!(bounds.landMin <= land && land <= bounds.landMax))
        return "land";
    if (!(row.at("boundary_p95").get<double>() <= bounds.boundary))
        return "boundary";
    if (!row.at("viable").get<bool>())
        return "spawn";
    if (row.at("count").get<int>() < 8)
        return "variety";
    if (!(row.at("dominance").get<double>() <= .30))
        return "dominance";
    for (const auto& [name, stats] : row.at("biomes").items()) {
        if (!biomes.contains(name))
            return "unbounded biome " + name;
        const auto problem = check(stats, biomes.at(name), bounds.landMax < .5);
        if (!problem.empty())
            return name + " " + problem;
    }
    return {};
}

// Every limit a row misses, not only the first one that `Violation` names.
Ledger::Readings Misses(const Json& row, const Bounds& bounds) {
    Ledger::Readings out;
    const auto note = [&](const std::string& key, double value, double limit, bool upper) {
        // The same test as `Violation` makes: a value that is not within its limit misses it.
        if (!(upper ? value <= limit : value >= limit))
            out[key] = {Ledger::Round3(value), limit, upper};
    };
    const auto terrain =
        [&](const std::string& prefix, const Json& stats, const Limits& limits, bool islands) {
            note(prefix + "steep", stats.at("steep"), limits.steep, true);
            note(prefix + "jaggedness", stats.at("jaggedness"), limits.jaggedness, true);
            if (stats.at("land") != 0)
                note(prefix + "connected",
                     stats.at(islands ? "best_component" : "connected"),
                     islands ? .10 : limits.connected,
                     false);
        };
    terrain("", row, bounds.terrain, false);
    const double land = row.at("land");
    note("land (min)", land, bounds.landMin, false);
    note("land (max)", land, bounds.landMax, true);
    note("boundary_p95", row.at("boundary_p95"), bounds.boundary, true);
    note("spawn viable", row.at("viable").get<bool>() ? 1 : 0, 1, false);
    note("biome count", row.at("count"), 8, false);
    note("dominance", row.at("dominance"), .30, true);
    for (const auto& [name, stats] : row.at("biomes").items()) {
        if (!biomes.contains(name))
            out["unbounded biome " + name] = {1, 0, true};
        else
            terrain(name + " ", stats, biomes.at(name), bounds.landMax < .5);
    }
    return out;
}

// The presets that are offered but marked experimental: only these two may carry the marker.
const std::set<std::string> kMayBeExperimental{"green_karst", "stepped_rivers"};

TEST(TerrainPlayability, ShippingAtlas) {
    std::set<std::string> declared, seen;
    for (const auto& [name, bounds] : worlds) {
        // A marked preset is measured against all its limits by ExperimentalAtlas.
        if (Ledger::Marked(presets / (name + ".json")))
            continue;
        SCOPED_TRACE(name);
        const auto preset = world::LoadTerrainPreset(presets / (name + ".json"), root / "data");
        ASSERT_TRUE(preset.ok);
        for (int seed : seeds) {
            SCOPED_TRACE(seed);
            Generator generator(nullptr, nullptr, preset.params, seed);
            for (const auto& biome : generator.biome_table().biomes())
                declared.insert(biome.name);
            auto stats = Measure(Sample(generator), generator);
            for (const auto& [key, entry] : stats.at("biomes").items())
                seen.insert(key);
            EXPECT_EQ(Violation(stats, bounds), "") << stats.dump();
        }
    }
    EXPECT_EQ(seen, declared);
    EXPECT_EQ(seen.size(), biomes.size());
}

// A marked preset is judged against every limit of the shipping atlas, unchanged, and each miss
// is printed and compared with the checked-in ledger. A new, worse or gone miss fails; so does a
// ledger for a preset that is not marked, a marker on a preset that misses nothing, and a marker
// on any preset outside the two that carry it today.
TEST(TerrainPlayability, ExperimentalAtlas) {
    std::ifstream in(fixtures / "experimental_ledger.json");
    ASSERT_TRUE(in.good()) << "test/fixtures/worldgen/experimental_ledger.json";
    const Json ledger = Json::parse(in);
    std::set<std::string> marked;
    for (const auto& entry : fs::directory_iterator(presets)) {
        const auto id = entry.path().stem().string();
        if (entry.path().extension() == ".json" && Ledger::Marked(entry.path()))
            marked.insert(id);
    }
    for (const auto& id : marked)
        EXPECT_TRUE(kMayBeExperimental.contains(id) && worlds.contains(id))
            << id << " carries the experimental marker; only green_karst and stepped_rivers may";
    for (const auto& [id, entry] : ledger.items())
        EXPECT_TRUE(marked.contains(id)) << id << " is in the ledger but not marked experimental";
    for (const auto& id : marked) {
        if (!worlds.contains(id))
            continue;
        SCOPED_TRACE(id);
        const auto preset = world::LoadTerrainPreset(presets / (id + ".json"), root / "data");
        ASSERT_TRUE(preset.ok);
        std::size_t missed = 0;
        for (int seed : seeds) {
            Generator generator(nullptr, nullptr, preset.params, seed);
            const auto now = Misses(Measure(Sample(generator), generator), worlds.at(id));
            missed += now.size();
            for (const auto& [key, reading] : now)
                std::cout << "[experimental] " << id << " seed " << seed << ": " << key << " "
                          << reading.value << (reading.upper ? " > max " : " < min ")
                          << reading.limit << "\n";
            const auto held =
                ledger.value(id, Json::object()).value(std::to_string(seed), Json::object());
            for (const auto& complaint :
                 Ledger::Compare(id + " seed " + std::to_string(seed), now, held))
                ADD_FAILURE() << complaint << "\n  measured ledger entry: " << Ledger::Record(now);
        }
        EXPECT_GT(missed, 0u) << id << " misses no limit in any seed: remove its marker and ledger";
    }
}

TEST(TerrainPlayability, TheLedgerNoticesNewWorseBetterAndGoneMisses) {
    const Ledger::Readings now{{"steep", {.144, .06, true}},
                               {"connected", {.82, .90, false}},
                               {"land (max)", {.99, .98, true}}};
    const Json held{{"steep", .144}, {"connected", .82}, {"land (max)", .99}};
    EXPECT_TRUE(Ledger::Compare("x", now, held).empty());
    // New: a miss the ledger does not know.
    auto fewer = held;
    fewer.erase("steep");
    EXPECT_EQ(Ledger::Compare("x", now, fewer).size(), 1u);
    // Worse on an upper and on a lower limit.
    EXPECT_EQ(
        Ledger::Compare("x", now, Json{{"steep", .120}, {"connected", .82}, {"land (max)", .99}})
            .size(),
        1u);
    EXPECT_EQ(
        Ledger::Compare("x", now, Json{{"steep", .144}, {"connected", .85}, {"land (max)", .99}})
            .size(),
        1u);
    // Better than the ledger says: still a difference, so the improvement is recorded.
    EXPECT_EQ(
        Ledger::Compare("x", now, Json{{"steep", .200}, {"connected", .82}, {"land (max)", .99}})
            .size(),
        1u);
    // Gone: the ledger lists a miss that no longer happens.
    auto more = held;
    more["alpine jaggedness"] = .5;
    const auto gone = Ledger::Compare("x", now, more);
    ASSERT_EQ(gone.size(), 1u);
    EXPECT_NE(gone.front().find("GONE"), std::string::npos);
    EXPECT_EQ(Ledger::Compare("x", Ledger::Readings{}, Json::object()).size(), 0u);
}

TEST(TerrainPlayability, ClimateProducesDistinctHabitats) {
    const auto preset = world::LoadTerrainPreset(presets / "default.json", root / "data");
    ASSERT_TRUE(preset.ok);
    double rise = 0, wetness = 0;
    for (int seed : seeds) {
        Generator generator(nullptr, nullptr, preset.params, seed);
        const auto habitats = Measure(Sample(generator), generator).at("biomes");
        const auto& wetland = habitats.at("wetland");
        rise += habitats.at("highlands").at("height_mean").get<double>() -
                wetland.at("height_mean").get<double>();
        wetness +=
            wetland.at("water").get<double>() - habitats.at("desert").at("water").get<double>();
    }
    // A climate-independent height and water field must fail the same test.
    const auto distinct = [](double elevationGap, double waterGap) {
        return elevationGap > 2 && waterGap > .05;
    };
    EXPECT_FALSE(distinct(0, .1));
    EXPECT_FALSE(distinct(3, 0));
    EXPECT_TRUE(distinct(rise / seeds.size(), wetness / seeds.size()));
    Generator generator(nullptr, nullptr, preset.params, seeds.front());
    std::map<std::string, BiomeDefinition> habitats;
    for (const auto& biome : generator.biome_table().biomes())
        habitats.emplace(biome.name, biome);
    const auto& desert = habitats.at("desert");
    const auto& woodland = habitats.at("woodland");
    EXPECT_GT(woodland.vegetation.density - desert.vegetation.density, .5f);
    EXPECT_NE(woodland.palette.top, desert.palette.top);
    EXPECT_NE(habitats.at("alpine").palette.top, woodland.palette.top);
}

TEST(TerrainPlayability, RejectsEachBrokenGuard) {
    const auto preset = world::LoadTerrainPreset(presets / "default.json", root / "data");
    ASSERT_TRUE(preset.ok);
    Generator generator(nullptr, nullptr, preset.params, seeds.front());
    auto grid = Sample(generator);
    const auto good = Measure(grid, generator);
    auto check = [&](const std::string& pointer, Json value, const std::string& expected) {
        auto bad = good;
        bad[Json::json_pointer(pointer)] = std::move(value);
        EXPECT_EQ(Violation(bad, worlds.at("default")), expected);
    };
    check("/steep", .10, "steep");
    check("/jaggedness", .8, "jaggedness");
    check("/connected", .2, "connected");
    check("/land", .01, "land");
    check("/viable", false, "spawn");
    check("/boundary_p95", 2, "boundary");
    check("/count", 1, "variety");
    check("/dominance", 1, "dominance");
    check("/biomes/alpine/steep", .30, "alpine steep");
    check("/biomes/highlands/jaggedness", 1, "highlands jaggedness");
    check("/biomes/tundra/connected", .5, "tundra connected");
    check("/biomes/unknown", {}, "unbounded biome unknown");

    // One flooded column splits a level plain exactly in two.
    for (std::size_t i = 0; i < grid.size(); ++i)
        grid[i] = {1, 0, 0, i % side == side / 2 ? 2.0f : 0.0f, 0};
    EXPECT_DOUBLE_EQ(Measure(grid, generator).at("connected").get<double>(), .5);
    for (auto& column : grid) {
        column.slope = TerrainSlopeDegrees(2, 0, 0, 2, 2);
        column.residual = 2;
    }
    const auto cliffs = Measure(grid, generator);
    EXPECT_EQ(cliffs.at("steep"), 1);
    EXPECT_EQ(cliffs.at("jaggedness"), 2);
    EXPECT_EQ(cliffs.at("connected"), 0);
    grid.front().height = std::numeric_limits<float>::infinity();
    EXPECT_THROW(Measure(grid, generator), std::domain_error);
}

TEST(TerrainPlayability, AvoidsFloodedStartAndUsesDryPalette) {
    const auto preset = world::LoadTerrainPreset(presets / "archipelago.json", root / "data");
    ASSERT_TRUE(preset.ok);
    bool moved = false;
    for (int seed : seeds) {
        Generator w(nullptr, nullptr, preset.params, seed);
        if (!ViableSpawn(w, 8, 8)) {
            const auto spawn = TerrainSpawn(w);
            EXPECT_TRUE(ViableSpawn(w, spawn.x, spawn.z));
            moved = true;
        }
        for (const auto& biome : w.biome_table().biomes()) {
            EXPECT_EQ(static_cast<u8>(w.SurfaceMaterialForColumn(5, 5, biome.id)),
                      biome.palette.top);
            EXPECT_EQ(static_cast<u8>(w.SurfaceMaterialForColumn(-1, -1, biome.id)),
                      biome.palette.underwater);
        }
    }
    EXPECT_TRUE(moved);
}

TEST(TerrainDeterminism, GoldenChunksInBothOrdersAndParallel) {
    const auto pins = Json::parse(std::ifstream(fixtures / "digests.json"));
    std::size_t count = 0;
    for (const auto& file : fs::directory_iterator(presets)) {
        if (file.path().extension() != ".json")
            continue;
        ++count;
        const auto name = file.path().stem().string();
        SCOPED_TRACE(name);
        ASSERT_TRUE(worlds.contains(name));
        ASSERT_EQ(pins.at(name).size(), seeds.size());
        const auto preset = world::LoadTerrainPreset(file.path(), root / "data");
        ASSERT_TRUE(preset.ok);
        std::set<std::string> unique;
        for (int seed : seeds) {
            SCOPED_TRACE(seed);
            const auto generate = [&](unsigned threads, bool reverse) {
                Generator generator(nullptr, nullptr, preset.params, seed);
                return Digest(generator, threads, reverse);
            };
            const auto hash = generate(1, false);
            EXPECT_EQ(hash, pins.at(name).at(std::to_string(seed)).get<std::string>());
            EXPECT_EQ(hash, generate(1, false));
            EXPECT_EQ(hash, generate(1, true));
            EXPECT_EQ(hash, generate(4, true));
            EXPECT_TRUE(unique.insert(hash).second);
        }
    }
    EXPECT_EQ(count, pins.size());
    EXPECT_EQ(count, worlds.size());
}

TEST(TerrainDeterminism, HistoricalTerrainAndClimateCacheIdentity) {
    const auto old = world::LoadTerrainPreset(fixtures / "default-rev8.json", root / "data");
    ASSERT_TRUE(old.ok);
    Generator historical(nullptr, nullptr, old.params, 424242);
    EXPECT_EQ(Digest(historical), "114b1d168ca27a07");
    auto params = old.params;
    const auto before = ComputeTerrainParamsHash(params, 424242);
    params.surface_sampling_revision = Systems::kClimateTerrainRevision;
    const auto climate = ComputeTerrainParamsHash(params, 424242);
    EXPECT_NE(before, climate);
    Generator updated(nullptr, nullptr, params, 424242);
    EXPECT_NE(Digest(updated), Digest(historical));
    params.temperature_frequency *= 2;
    EXPECT_NE(ComputeTerrainParamsHash(params, 424242), climate);
    params.temperature_frequency *= .5f;
    params.humidity_frequency *= 2;
    EXPECT_NE(ComputeTerrainParamsHash(params, 424242), climate);
}
} // namespace
