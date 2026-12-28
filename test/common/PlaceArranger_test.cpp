// Places worth exploring (#3051): the data loads strictly, and the arranger is a pure function
// that keeps doors, walking lines and calm areas clear, never floats or sinks a thing, varies its
// plants, leaves a past, a recent and a present thing in each place, and changes nothing in a
// world that does not switch places on.

#include "luminumbra_common/world/PlaceArranger.h"
#include "luminumbra_common/world/PlaceData.h"
#include "luminumbra_common/world/PlaceSettings.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

namespace {

using namespace luminumbra::world::places;
using Json = nlohmann::json;
namespace fs = std::filesystem;

fs::path PlacesDir() {
    return fs::path(LUMINUMBRA_SOURCE_ROOT) / "data" / "common" / "places";
}

std::string ReadText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("cannot read " + path.string());
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

const Catalogue& Shipped() {
    static const Catalogue catalogue = [] {
        Catalogue loaded;
        std::vector<std::string> errors;
        if (!LoadCatalogue(PlacesDir(), loaded, errors)) {
            std::string all;
            for (const auto& error : errors)
                all += error + "\n";
            throw std::runtime_error("places: " + all);
        }
        return loaded;
    }();
    return catalogue;
}

// Three grounds, all integer: flat, a gentle slope and a bowl.
std::int64_t Flat(std::int64_t, std::int64_t) {
    return 0;
}
std::int64_t Slope(std::int64_t x, std::int64_t z) {
    return x / 50 + z / 80;
}
std::int64_t Bowl(std::int64_t x, std::int64_t z) {
    return (x * x + z * z) / 200000;
}

const std::vector<std::string> kPlaceIds = {
    "net-mender-home", "sifter-camp", "line-fitter-workshop", "tide-mill-ruin"};

Arrangement At(const std::string& id, std::uint64_t seed, const GroundQuery& ground = Flat) {
    const Place* place = Shipped().FindPlace(id);
    if (!place)
        throw std::runtime_error("no place " + id);
    return Arrange(Shipped(), *place, seed, PlaceSite{}, ground);
}

double DistToSegment(double px, double pz, double ax, double az, double bx, double bz) {
    const double dx = bx - ax, dz = bz - az;
    const double len2 = dx * dx + dz * dz;
    double t = len2 == 0 ? 0 : ((px - ax) * dx + (pz - az) * dz) / len2;
    t = std::clamp(t, 0.0, 1.0);
    return std::hypot(px - (ax + t * dx), pz - (az + t * dz));
}

double DistToLine(double px, double pz, const Line& line) {
    double best = 1e18;
    for (std::size_t i = 0; i + 1 < line.points.size(); ++i) {
        best = std::min(best,
                        DistToSegment(px,
                                      pz,
                                      line.points[i].x_mm,
                                      line.points[i].z_mm,
                                      line.points[i + 1].x_mm,
                                      line.points[i + 1].z_mm));
    }
    return best;
}

std::set<std::string> ItemNames() {
    const Json items = Json::parse(
        ReadText(fs::path(LUMINUMBRA_SOURCE_ROOT) / "data" / "common" / "items" / "items.json"));
    std::set<std::string> names;
    for (const auto& item : items.at("items"))
        names.insert(item.at("id").get<std::string>());
    return names;
}

TEST(PlaceData, TheShippedPlacesLoadAndAreDifferent) {
    const auto& catalogue = Shipped();
    ASSERT_EQ(catalogue.places.size(), kPlaceIds.size());
    std::set<std::string> regions, kinds;
    for (const auto& id : kPlaceIds) {
        const Place* place = catalogue.FindPlace(id);
        ASSERT_NE(place, nullptr) << id;
        regions.insert(place->region);
        kinds.insert(place->kind);
        EXPECT_FALSE(place->views.empty()) << id;
        EXPECT_FALSE(place->users.empty()) << id;
    }
    EXPECT_EQ(regions.size(), kPlaceIds.size()) << "each example stands in its own region";
    EXPECT_EQ(kinds.size(), kPlaceIds.size());
    EXPECT_EQ(catalogue.FindPlace("no-such-place"), nullptr);
}

TEST(PlaceData, LimitsAreTheValuesOfTheSharedFile) {
    const Json file = Json::parse(ReadText(PlacesDir() / "limits.json"));
    const auto& limits = Shipped().limits;
    EXPECT_EQ(limits.small_things_min, file.at("view").at("small_things_min").get<int>());
    EXPECT_EQ(limits.plant_kinds_min, file.at("view").at("plant_kinds_min").get<int>());
    EXPECT_EQ(limits.age_bucket, file.at("signature").at("age_bucket").get<int>());
    EXPECT_EQ(limits.scale_bucket_permille,
              file.at("signature").at("scale_bucket_permille").get<int>());
    EXPECT_EQ(limits.lean_bucket_deg, file.at("signature").at("lean_bucket_deg").get<int>());
    EXPECT_EQ(limits.door_clearance_mm, file.at("clearance").at("door_mm").get<int>());
    EXPECT_EQ(limits.line_edge_mm, file.at("clearance").at("line_edge_mm").get<int>());
    EXPECT_EQ(limits.thing_gap_mm, file.at("clearance").at("thing_gap_mm").get<int>());
    EXPECT_EQ(limits.float_tolerance_mm, file.at("ground").at("float_tolerance_mm").get<int>());
    EXPECT_EQ(limits.sink_default_mm, file.at("ground").at("sink_default_mm").get<int>());
}

TEST(PlaceData, TheLoaderIsStrict) {
    std::vector<std::string> errors;
    Place place;
    Json json = Json::parse(ReadText(PlacesDir() / "net-mender-home.json"));
    ASSERT_TRUE(ParsePlace(json.dump(), place, errors)) << (errors.empty() ? "" : errors[0]);

    Json extra = json;
    extra["unknown_key"] = 1;
    errors.clear();
    EXPECT_FALSE(ParsePlace(extra.dump(), place, errors));
    EXPECT_FALSE(errors.empty());

    Json wrong_type = json;
    wrong_type["making_level"] = "high";
    errors.clear();
    EXPECT_FALSE(ParsePlace(wrong_type.dump(), place, errors));

    Json wrong_schema = json;
    wrong_schema["schema"] = "luminumbra.place.v0";
    errors.clear();
    EXPECT_FALSE(ParsePlace(wrong_schema.dump(), place, errors));

    errors.clear();
    EXPECT_FALSE(ParsePlace("{not json", place, errors));

    Json bad_group = json;
    bad_group["spots"][1]["groups"][0]["min"] = 9;
    bad_group["spots"][1]["groups"][0]["max"] = 2;
    errors.clear();
    EXPECT_FALSE(ParsePlace(bad_group.dump(), place, errors))
        << "a group with min above max is refused";

    Table table;
    Json table_json = Json::parse(ReadText(PlacesDir() / "tables" / "home.json"));
    errors.clear();
    ASSERT_TRUE(ParseTable(table_json.dump(), table, errors));
    table_json["entries"][0]["kind"] = "person";
    errors.clear();
    EXPECT_FALSE(ParseTable(table_json.dump(), table, errors));
}

bool Refused(const Json& place, const Limits& limits = {}) {
    Place out;
    std::vector<std::string> errors;
    const bool ok = ParsePlace(place.dump(), out, errors, limits);
    return !ok && !errors.empty();
}

Json ShippedPlaceJson() {
    return Json::parse(ReadText(PlacesDir() / "net-mender-home.json"));
}

TEST(PlaceData, AnIdIsUsedOnceInAPlace) {
    const Json base = ShippedPlaceJson();
    Place out;
    std::vector<std::string> errors;
    ASSERT_TRUE(ParsePlace(base.dump(), out, errors)) << (errors.empty() ? "" : errors[0]);

    // One repeated id of every kind the place holds.
    const std::vector<std::pair<const char*, std::function<void(Json&)>>> repeats = {
        {"spot",
         [](Json& j) {
             j["spots"][2]["id"] = j["spots"][1]["id"];
         }},
        {"group in one spot",
         [](Json& j) {
             j["spots"][1]["groups"][1]["id"] = j["spots"][1]["groups"][0]["id"];
         }},
        {"group in two spots",
         [](Json& j) {
             j["spots"][2]["groups"][0]["id"] = j["spots"][1]["groups"][0]["id"];
         }},
        {"group named like a spot",
         [](Json& j) {
             j["spots"][1]["groups"][0]["id"] = "door";
         }},
        {"line",
         [](Json& j) {
             j["lines"][1]["id"] = j["lines"][0]["id"];
         }},
        {"calm area",
         [](Json& j) {
             j["calm"][1]["id"] = j["calm"][0]["id"];
         }},
        {"hidden spot",
         [](Json& j) {
             j["hidden"][1]["id"] = j["hidden"][0]["id"];
         }},
        {"plant group",
         [](Json& j) {
             j["plant_groups"][1]["id"] = j["plant_groups"][0]["id"];
         }},
        {"wear",
         [](Json& j) {
             j["wear"][1]["id"] = j["wear"][0]["id"];
         }},
        {"view",
         [](Json& j) {
             j["views"][1]["id"] = j["views"][0]["id"];
         }},
        {"hidden spot named like a group",
         [](Json& j) {
             j["hidden"][0]["id"] = j["spots"][1]["groups"][0]["id"];
         }},
        {"plant group named like a wear entry",
         [](Json& j) {
             j["plant_groups"][0]["id"] = j["wear"][0]["id"];
         }},
        {"view named like a line",
         [](Json& j) {
             j["views"][0]["id"] = j["lines"][0]["id"];
         }},
    };
    for (const auto& [name, repeat] : repeats) {
        Json json = base;
        repeat(json);
        EXPECT_TRUE(Refused(json)) << name << " repeated";
    }
}

TEST(PlaceData, TooManyThingsInOneFileAreRefused) {
    const Json base = ShippedPlaceJson();
    // For each cap: the number the file holds, then a limit one below it must refuse the file
    // and the exact number must still load.
    struct Cap {
        const char* name;
        int Limits::*field;
        int held;
    };
    int groups_in_place = 0, groups_in_spot = 0;
    for (const auto& spot : base["spots"]) {
        groups_in_place += static_cast<int>(spot["groups"].size());
        groups_in_spot = std::max(groups_in_spot, static_cast<int>(spot["groups"].size()));
    }
    int reactions = 0;
    for (const auto& group : base["plant_groups"])
        reactions = std::max(reactions, static_cast<int>(group["reactions"].size()));
    const Cap caps[] = {
        {"spots", &Limits::max_spots, static_cast<int>(base["spots"].size())},
        {"groups per spot", &Limits::max_groups_per_spot, groups_in_spot},
        {"groups per place", &Limits::max_groups_per_place, groups_in_place},
        {"lines", &Limits::max_lines, static_cast<int>(base["lines"].size())},
        {"calm areas", &Limits::max_calm, static_cast<int>(base["calm"].size())},
        {"hidden spots", &Limits::max_hidden, static_cast<int>(base["hidden"].size())},
        {"plant groups", &Limits::max_plant_groups, static_cast<int>(base["plant_groups"].size())},
        {"reactions", &Limits::max_reactions, reactions},
        {"wear", &Limits::max_wear, static_cast<int>(base["wear"].size())},
        {"views", &Limits::max_views, static_cast<int>(base["views"].size())},
    };
    for (const auto& cap : caps) {
        ASSERT_GT(cap.held, 0) << cap.name;
        Limits fits;
        fits.*cap.field = cap.held;
        Place out;
        std::vector<std::string> errors;
        EXPECT_TRUE(ParsePlace(base.dump(), out, errors, fits)) << cap.name;
        Limits one_less;
        one_less.*cap.field = cap.held - 1;
        EXPECT_TRUE(Refused(base, one_less)) << cap.name;
    }

    // A walking line of too many points, and a name list that is too long.
    Json long_line = base;
    for (int i = 0; i < 40; ++i)
        long_line["lines"][0]["points"].push_back(Json::array({1000 + i, 1000}));
    EXPECT_TRUE(Refused(long_line));
    Json many_users = base;
    for (int i = 0; i < 80; ++i)
        many_users["users"].push_back("user-" + std::to_string(i));
    EXPECT_TRUE(Refused(many_users));

    const Json table = Json::parse(ReadText(PlacesDir() / "tables" / "home.json"));
    Table out;
    std::vector<std::string> errors;
    Limits small;
    small.max_entries_per_table = static_cast<int>(table["entries"].size());
    EXPECT_TRUE(ParseTable(table.dump(), out, errors, small));
    small.max_entries_per_table -= 1;
    errors.clear();
    EXPECT_FALSE(ParseTable(table.dump(), out, errors, small));
    EXPECT_FALSE(errors.empty());
}

TEST(PlaceData, WholeNumbersOutsideTheRangeAreRefusedNotWrapped) {
    // 2^64 - 1 is -1 once it is read as a signed number, which would pass a lower bound.
    const Json wide = std::uint64_t{18446744073709551615ull};
    Json place = ShippedPlaceJson();
    place["making_level"] = wide;
    EXPECT_TRUE(Refused(place));
    place = ShippedPlaceJson();
    place["spots"][0]["x_mm"] = wide;
    EXPECT_TRUE(Refused(place));
    place = ShippedPlaceJson();
    place["extent_mm"][0] = wide;
    EXPECT_TRUE(Refused(place));
    place = ShippedPlaceJson();
    place["lines"][0]["points"][0][0] = wide;
    EXPECT_TRUE(Refused(place));

    Json table = Json::parse(ReadText(PlacesDir() / "tables" / "home.json"));
    table["entries"][0]["weight"] = wide;
    Table out;
    std::vector<std::string> errors;
    EXPECT_FALSE(ParseTable(table.dump(), out, errors));
    EXPECT_FALSE(errors.empty());
}

// A copy of the shipped data in a folder of its own, for the loader's cross-file rules.
class PlacesCopy {
public:
    PlacesCopy() {
        static int counter = 0;
        std::random_device entropy;
        m_dir = fs::temp_directory_path() /
                ("places-copy-" + std::to_string(entropy()) + "-" + std::to_string(counter++));
        fs::remove_all(m_dir);
        fs::create_directories(m_dir);
        fs::copy(PlacesDir(), m_dir, fs::copy_options::recursive);
    }
    ~PlacesCopy() {
        std::error_code ignored;
        fs::remove_all(m_dir, ignored);
    }
    PlacesCopy(const PlacesCopy&) = delete;
    PlacesCopy& operator=(const PlacesCopy&) = delete;
    const fs::path& dir() const {
        return m_dir;
    }
    bool Loads(std::vector<std::string>& errors) const {
        Catalogue out;
        return LoadCatalogue(m_dir, out, errors);
    }
    void Write(const fs::path& relative, const Json& json) const {
        std::ofstream(m_dir / relative, std::ios::binary) << json.dump(2) << "\n";
    }

private:
    fs::path m_dir;
};

TEST(PlaceData, TablesEntriesAndPlacesAreUniqueOverTheFiles) {
    {
        PlacesCopy copy;
        std::vector<std::string> errors;
        ASSERT_TRUE(copy.Loads(errors)) << (errors.empty() ? "" : errors[0]);
    }
    {
        // A second file with the id of a table that exists.
        PlacesCopy copy;
        copy.Write("tables/z-again.json",
                   Json::parse(ReadText(PlacesDir() / "tables" / "home.json")));
        std::vector<std::string> errors;
        EXPECT_FALSE(copy.Loads(errors));
        EXPECT_FALSE(errors.empty());
    }
    {
        // A new table that reuses one entry id of another table: it would count twice in a draw.
        PlacesCopy copy;
        Json home = Json::parse(ReadText(PlacesDir() / "tables" / "home.json"));
        Json other = Json::parse(ReadText(PlacesDir() / "tables" / "camp.json"));
        other["id"] = "z-other";
        other["entries"] = Json::array({home["entries"][0]});
        copy.Write("tables/z-other.json", other);
        std::vector<std::string> errors;
        EXPECT_FALSE(copy.Loads(errors));
        EXPECT_FALSE(errors.empty());
    }
    {
        // The same place id in two files.
        PlacesCopy copy;
        copy.Write("z-again.json", ShippedPlaceJson());
        std::vector<std::string> errors;
        EXPECT_FALSE(copy.Loads(errors));
        EXPECT_FALSE(errors.empty());
    }
    {
        // More files than the shared limits allow.
        PlacesCopy copy;
        Json limits = Json::parse(ReadText(PlacesDir() / "limits.json"));
        limits["counts"]["tables"] = 2;
        copy.Write("limits.json", limits);
        std::vector<std::string> errors;
        EXPECT_FALSE(copy.Loads(errors));
        EXPECT_FALSE(errors.empty());
    }
    {
        PlacesCopy copy;
        Json limits = Json::parse(ReadText(PlacesDir() / "limits.json"));
        limits["counts"]["places"] = 3;
        copy.Write("limits.json", limits);
        std::vector<std::string> errors;
        EXPECT_FALSE(copy.Loads(errors));
        EXPECT_FALSE(errors.empty());
    }
}

TEST(PlaceData, TheSharedFileDecidesTheCaps) {
    const Json file = Json::parse(ReadText(PlacesDir() / "limits.json"));
    const auto& counts = file.at("counts");
    const auto& limits = Shipped().limits;
    EXPECT_EQ(limits.max_spots, counts.at("spots").get<int>());
    EXPECT_EQ(limits.max_groups_per_spot, counts.at("groups_per_spot").get<int>());
    EXPECT_EQ(limits.max_groups_per_place, counts.at("groups_per_place").get<int>());
    EXPECT_EQ(limits.max_lines, counts.at("lines").get<int>());
    EXPECT_EQ(limits.max_calm, counts.at("calm").get<int>());
    EXPECT_EQ(limits.max_hidden, counts.at("hidden").get<int>());
    EXPECT_EQ(limits.max_plant_groups, counts.at("plant_groups").get<int>());
    EXPECT_EQ(limits.max_reactions, counts.at("reactions").get<int>());
    EXPECT_EQ(limits.max_wear, counts.at("wear").get<int>());
    EXPECT_EQ(limits.max_views, counts.at("views").get<int>());
    EXPECT_EQ(limits.max_entries_per_table, counts.at("entries_per_table").get<int>());
    EXPECT_EQ(limits.max_tables, counts.at("tables").get<int>());
    EXPECT_EQ(limits.max_places, counts.at("places").get<int>());
}

TEST(PlaceData, ItemEntriesNameCatalogueItemsOnly) {
    const auto names = ItemNames();
    for (const auto& table : Shipped().tables) {
        for (const auto& entry : table.entries) {
            if (entry.kind == ThingKind::Item) {
                EXPECT_TRUE(names.contains(entry.item))
                    << table.id << "/" << entry.id << " names " << entry.item;
                EXPECT_FALSE(entry.placeholder) << "an item is a real item";
            }
        }
    }
}

TEST(PlaceArranger, TheSameInputsGiveTheSameBytes) {
    for (const auto& id : kPlaceIds) {
        EXPECT_EQ(ToJson(At(id, 77)), ToJson(At(id, 77))) << id;
        EXPECT_EQ(ToJson(At(id, 77, Slope)), ToJson(At(id, 77, Slope))) << id;
    }
}

// The arrangements are pinned: a saved world arranges its places again from the seed on every
// load, so a change of the data, of the arranger or of a random stream that moves one thing
// changes what a player finds in an existing world. When that is meant, move the digests here
// in the same change and say why. The digest is the name hash of the arrangement JSON for seed 7,
// the sloped ground and a site that moves and turns the place.
TEST(PlaceArranger, TheArrangementsAreAPinnedFunctionOfTheirInputs) {
    const std::map<std::string, std::uint64_t> pinned = {
        {"net-mender-home", 0xcd83de876814a8c3ull},
        {"sifter-camp", 0xa88747a57ce0d46aull},
        {"line-fitter-workshop", 0xe7d472f9f245dafbull},
        {"tide-mill-ruin", 0x28e3036afdf49100ull},
    };
    ASSERT_EQ(pinned.size(), kPlaceIds.size());
    for (const auto& [id, digest] : pinned) {
        const Place* place = Shipped().FindPlace(id);
        ASSERT_NE(place, nullptr) << id;
        const auto arrangement = Arrange(Shipped(), *place, 7, PlaceSite{1000, -2000, 1}, Slope);
        EXPECT_EQ(HashName(ToJson(arrangement)), digest) << id;
    }
}

TEST(PlaceArranger, ASeedChangesTheArrangement) {
    for (const auto& id : kPlaceIds)
        EXPECT_NE(ToJson(At(id, 1)), ToJson(At(id, 2))) << id;
}

TEST(PlaceArranger, AGroupWithoutWeightLeavesItsSlotEmpty) {
    Catalogue catalogue;
    auto& entry = catalogue.tables.emplace_back().entries.emplace_back();
    entry.id = "only";
    Place place;
    place.extent_x_mm = place.extent_z_mm = 1000;
    auto& group = place.spots.emplace_back().groups.emplace_back();
    group.id = "one";
    group.min = group.max = 1;
    group.ring_max_mm = 0;
    ASSERT_EQ(Arrange(catalogue, place, 1, {}, Flat).things.size(), 1u);

    entry.weight = 0;
    const auto result = Arrange(catalogue, place, 1, {}, Flat);
    EXPECT_TRUE(result.things.empty());
    ASSERT_EQ(result.groups.size(), 1u);
    EXPECT_EQ(result.groups.front().placed, 0);
}

TEST(PlaceArranger, EveryPlaceFillsItsGroups) {
    for (const auto& id : kPlaceIds) {
        for (std::uint64_t seed = 1; seed <= 20; ++seed) {
            const auto arrangement = At(id, seed, Slope);
            ASSERT_FALSE(arrangement.groups.empty());
            for (const auto& group : arrangement.groups)
                EXPECT_GE(group.placed, group.min)
                    << id << " seed " << seed << " group " << group.id;
        }
    }
}

TEST(PlaceArranger, ASiteMovesAndTurnsTheArrangementAndNothingElse) {
    for (const auto& id : kPlaceIds) {
        const auto origin = At(id, 5);
        for (int turns = 0; turns < 4; ++turns) {
            const PlaceSite site{12345, -6789, turns};
            const auto moved = Arrange(Shipped(), *Shipped().FindPlace(id), 5, site, Flat);
            ASSERT_EQ(moved.things.size(), origin.things.size()) << id << " turns " << turns;
            for (std::size_t i = 0; i < origin.things.size(); ++i) {
                const auto& a = origin.things[i];
                const auto& b = moved.things[i];
                std::int64_t x = a.x_mm, z = a.z_mm;
                if (turns == 1) {
                    x = a.z_mm;
                    z = -a.x_mm;
                } else if (turns == 2) {
                    x = -a.x_mm;
                    z = -a.z_mm;
                } else if (turns == 3) {
                    x = -a.z_mm;
                    z = a.x_mm;
                }
                EXPECT_EQ(b.x_mm, x + site.x_mm) << id << " thing " << i;
                EXPECT_EQ(b.z_mm, z + site.z_mm) << id << " thing " << i;
                EXPECT_EQ(b.y_mm, a.y_mm);
                EXPECT_EQ(b.yaw_deg, (a.yaw_deg + 90 * turns) % 360);
                EXPECT_EQ(b.ref, a.ref);
                EXPECT_EQ(b.age, a.age);
                EXPECT_EQ(b.state, a.state);
            }
        }
    }
}

TEST(PlaceArranger, TwoSitesOfOnePlaceShareNoThingId) {
    const Place& place = *Shipped().FindPlace("sifter-camp");
    const auto first = Arrange(Shipped(), place, 9, PlaceSite{0, 0, 0}, Flat);
    const auto second = Arrange(Shipped(), place, 9, PlaceSite{500000, 0, 0}, Flat);
    std::set<std::uint64_t> ids;
    for (const auto& t : first.things)
        EXPECT_TRUE(ids.insert(t.id).second) << "ids are unique within a site";
    for (const auto& t : second.things)
        EXPECT_TRUE(ids.insert(t.id).second) << "ids are unique across sites";
}

TEST(PlaceArranger, ATakenThingLeavesWithoutMovingAnyOther) {
    for (const auto& id : kPlaceIds) {
        const auto full = At(id, 11);
        ASSERT_GT(full.things.size(), 6u);
        const std::set<std::uint64_t> taken = {full.things[3].id,
                                               full.things[full.things.size() / 2].id};
        const Place& place = *Shipped().FindPlace(id);
        const auto rest = Arrange(Shipped(), place, 11, PlaceSite{}, Flat, taken);
        ASSERT_EQ(rest.things.size(), full.things.size() - taken.size()) << id;
        std::size_t next = 0;
        for (const auto& thing : full.things) {
            if (taken.contains(thing.id))
                continue;
            const auto& same = rest.things[next++];
            EXPECT_EQ(same.id, thing.id);
            EXPECT_EQ(same.x_mm, thing.x_mm);
            EXPECT_EQ(same.z_mm, thing.z_mm);
            EXPECT_EQ(same.yaw_deg, thing.yaw_deg);
            EXPECT_EQ(same.age, thing.age);
        }
        // What was counted before the filter stays the same, so a taken thing is not "missing".
        ASSERT_EQ(rest.groups.size(), full.groups.size());
        for (std::size_t i = 0; i < full.groups.size(); ++i)
            EXPECT_EQ(rest.groups[i].placed, full.groups[i].placed);
    }
}

TEST(PlaceArranger, DoorsLinesAndCalmAreasStayClear) {
    const auto& limits = Shipped().limits;
    for (const auto& id : kPlaceIds) {
        const Place& place = *Shipped().FindPlace(id);
        for (std::uint64_t seed = 1; seed <= 25; ++seed) {
            for (const GroundQuery& ground : {GroundQuery(Flat), GroundQuery(Slope)}) {
                const auto arrangement = Arrange(Shipped(), place, seed, PlaceSite{}, ground);
                for (const auto& thing : arrangement.things) {
                    if (thing.on_surface)
                        continue;
                    for (const auto& line : place.lines) {
                        EXPECT_GE(DistToLine(thing.x_mm, thing.z_mm, line),
                                  line.width_mm / 2.0 + limits.line_edge_mm + thing.radius_mm)
                            << id << " seed " << seed << " " << thing.ref << " on line " << line.id;
                    }
                    for (const auto& spot : place.spots) {
                        if (spot.kind != SpotKind::Door)
                            continue;
                        EXPECT_GE(std::hypot(double(thing.x_mm - spot.x_mm),
                                             double(thing.z_mm - spot.z_mm)),
                                  limits.door_clearance_mm + thing.radius_mm)
                            << id << " seed " << seed << " " << thing.ref << " at door " << spot.id;
                    }
                    for (const auto& calm : place.calm) {
                        EXPECT_GE(std::hypot(double(thing.x_mm - calm.x_mm),
                                             double(thing.z_mm - calm.z_mm)),
                                  calm.radius_mm + thing.radius_mm)
                            << id << " seed " << seed << " " << thing.ref << " in calm " << calm.id;
                    }
                }
            }
        }
    }
}

// Steep grounds that fall in one direction only, 250 mm per metre: a footprint of 150 mm radius
// spans 75 mm and is over the default sink of 60 mm. The arranger probes the axes, so these are
// exact for it; a slope along a diagonal is not (reported as open).
std::int64_t SteepEast(std::int64_t x, std::int64_t) {
    return x / 4;
}
std::int64_t SteepWest(std::int64_t x, std::int64_t) {
    return -x / 4;
}
std::int64_t SteepNorth(std::int64_t, std::int64_t z) {
    return z / 4;
}
std::int64_t SteepSouth(std::int64_t, std::int64_t z) {
    return -z / 4;
}
// The lowest and highest ground under a round footprint, from the ground function alone:
// the centre, three rings (full, three quarters and half the radius) of sixteen points.
void SpanOf(const GroundQuery& ground,
            std::int64_t cx,
            std::int64_t cz,
            int radius,
            std::int64_t& low,
            std::int64_t& high) {
    low = high = ground(cx, cz);
    for (const double scale : {1.0, 0.75, 0.5}) {
        for (int step = 0; step < 16; ++step) {
            const double angle = step * 3.14159265358979323846 / 8.0;
            const auto g = ground(cx + std::llround(std::cos(angle) * radius * scale),
                                  cz + std::llround(std::sin(angle) * radius * scale));
            low = std::min(low, g);
            high = std::max(high, g);
        }
    }
}

TEST(PlaceArranger, NothingFloatsOrSinksOnUnevenGround) {
    const auto& limits = Shipped().limits;
    // The span a thing sits on is measured here from the ground function, not read back from
    // what the arranger reports; so a footprint with fewer probes gets caught.
    int placed_on_steep = 0, placed_on_flat = 0, lifted_things = 0, items_above_low = 0;
    for (const auto& id : kPlaceIds) {
        for (std::uint64_t seed = 1; seed <= 12; ++seed) {
            placed_on_flat += static_cast<int>(At(id, seed, Flat).things.size());
            placed_on_steep += static_cast<int>(At(id, seed, SteepEast).things.size());
        }
        for (std::uint64_t seed = 1; seed <= 12; ++seed) {
            for (const GroundQuery& ground : {GroundQuery(Slope),
                                              GroundQuery(Bowl),
                                              GroundQuery(SteepEast),
                                              GroundQuery(SteepWest),
                                              GroundQuery(SteepNorth),
                                              GroundQuery(SteepSouth)}) {
                const auto arrangement = At(id, seed, ground);
                for (const auto& thing : arrangement.things) {
                    if (thing.on_surface)
                        continue;
                    std::int64_t low = 0, high = 0;
                    SpanOf(ground, thing.x_mm, thing.z_mm, thing.radius_mm, low, high);
                    const auto centre = ground(thing.x_mm, thing.z_mm);
                    if (thing.kind == ThingKind::Item) {
                        // An item lies on the ground under its centre, as a dropped item does.
                        EXPECT_EQ(thing.y_mm, centre)
                            << id << " seed " << seed << " " << thing.ref << " is off the ground";
                    } else {
                        EXPECT_LE(thing.y_mm, low + limits.float_tolerance_mm)
                            << id << " seed " << seed << " " << thing.ref << " floats";
                    }
                    // The arranger samples nine points; a ring point between two of its probes
                    // can lie a few millimetres further out, which the tolerance allows for.
                    EXPECT_GE(thing.y_mm, high - thing.sink_mm - limits.float_tolerance_mm)
                        << id << " seed " << seed << " " << thing.ref << " sinks";
                    EXPECT_LE(high - low, thing.sink_mm + limits.float_tolerance_mm)
                        << id << " seed " << seed << " " << thing.ref
                        << " stands on ground that is too steep for it";
                    EXPECT_GE(centre, low);
                    EXPECT_LE(centre, high);
                    lifted_things += high - low > limits.float_tolerance_mm ? 1 : 0;
                    items_above_low +=
                        thing.kind == ThingKind::Item && centre > low + limits.float_tolerance_mm
                            ? 1
                            : 0;
                }
            }
        }
    }
    // The check above must have had something to measure: things stand on ground that falls by
    // more than the float tolerance under their feet ...
    EXPECT_GT(lifted_things, 20);
    // ... and items whose centre lies higher than the lowest ground of their footprint, which
    // is where lying on the lowest ground and lying under the centre differ.
    EXPECT_GT(items_above_low, 0);
    // ... and ground that is too steep for a thing refuses it instead of sinking or floating it.
    EXPECT_LT(placed_on_steep, placed_on_flat) << "steep ground leaves fewer things than flat";
}

TEST(PlaceArranger, ThingsOnAWorkTopRestOnIt) {
    for (const auto& id : kPlaceIds) {
        const Place& place = *Shipped().FindPlace(id);
        const auto arrangement = At(id, 3, Slope);
        int on_top = 0;
        int work_tops = 0;
        for (const auto& spot : place.spots) {
            for (const auto& group : spot.groups) {
                if (group.on_surface && spot.surface_mm > 0)
                    ++work_tops;
            }
        }
        for (const auto& thing : arrangement.things) {
            if (!thing.on_surface)
                continue;
            ++on_top;
            const Spot* spot = nullptr;
            for (const auto& s : place.spots) {
                if (s.id == thing.spot)
                    spot = &s;
            }
            ASSERT_NE(spot, nullptr);
            EXPECT_EQ(thing.y_mm, Slope(spot->x_mm, spot->z_mm) + spot->surface_mm)
                << id << " " << thing.ref;
            EXPECT_EQ(thing.y_mm, thing.support_y_mm);
        }
        // A place without a work top has nothing to rest on; one with a work top must show things
        // on it.
        if (work_tops > 0) {
            EXPECT_GT(on_top, 0) << id << " has work tops with things on them";
        } else {
            EXPECT_EQ(on_top, 0) << id;
        }
    }
}

TEST(PlaceArranger, PlantsFormVariedGroupsThatReact) {
    for (const auto& id : kPlaceIds) {
        for (std::uint64_t seed = 1; seed <= 20; ++seed) {
            const auto arrangement = At(id, seed);
            std::set<PlantSignature> seen;
            std::set<std::string> kinds;
            bool reacted = false;
            for (const auto& thing : arrangement.things) {
                if (thing.kind != ThingKind::Plant)
                    continue;
                EXPECT_TRUE(seen.insert(SignatureOf(thing, Shipped().limits)).second)
                    << id << " seed " << seed << ": " << thing.ref << " repeats";
                kinds.insert(thing.ref);
                reacted = reacted || thing.state != Reaction::None;
            }
            EXPECT_GE(static_cast<int>(kinds.size()), Shipped().limits.plant_kinds_min)
                << id << " seed " << seed;
            EXPECT_TRUE(reacted) << id << " seed " << seed
                                 << ": no plant shows the use of the place";
        }
    }
}

TEST(PlaceArranger, QuarterTurnsCountAsTheirRemainder) {
    const Place& place = *Shipped().FindPlace("sifter-camp");
    for (int turns = -8; turns <= 8; ++turns) {
        const int same = ((turns % 4) + 4) % 4;
        const auto a = Arrange(Shipped(), place, 13, PlaceSite{700, -300, turns}, Slope);
        const auto b = Arrange(Shipped(), place, 13, PlaceSite{700, -300, same}, Slope);
        EXPECT_EQ(ToJson(a), ToJson(b)) << turns << " turns are " << same;
        ASSERT_EQ(a.things.size(), b.things.size());
        for (const auto& thing : a.things) {
            EXPECT_GE(thing.yaw_deg, 0);
            EXPECT_LT(thing.yaw_deg, 360);
        }
    }
}

// Plants on a small catalogue, with buckets so coarse that a group of twelve almost cannot avoid
// a repeated look unless the arranger looks for another one.
TEST(PlaceArranger, APlantLookIsNeverRepeatedEvenWhenTheChoicesAreFew) {
    Catalogue small;
    small.limits = Shipped().limits;
    small.limits.age_bucket = 128;            // 2 buckets
    small.limits.scale_bucket_permille = 300; // 3 buckets over 700..1300
    small.limits.lean_bucket_deg = 12;        // 2 buckets over -12..12 (plus the edge)
    Table table;
    table.id = "few";
    TableEntry plant;
    plant.id = "plant-a";
    plant.kind = ThingKind::Plant;
    plant.plant = "cupwort";
    plant.radius_mm = 40;
    plant.height_mm = 100;
    table.entries.push_back(plant);
    small.tables.push_back(table);

    Place place;
    place.id = "few-plants";
    place.region = "plains";
    place.kind = "camp";
    place.extent_x_mm = place.extent_z_mm = 6000;
    PlantGroup group;
    group.id = "patch";
    group.radius_mm = 5000;
    group.kinds = {"cupwort"};
    group.min = group.max = 8;
    place.plant_groups.push_back(group);

    int placed_total = 0;
    for (std::uint64_t seed = 1; seed <= 20; ++seed) {
        const auto arrangement = Arrange(small, place, seed, PlaceSite{}, Flat);
        std::set<PlantSignature> seen;
        for (const auto& thing : arrangement.things) {
            ASSERT_EQ(thing.kind, ThingKind::Plant);
            EXPECT_TRUE(seen.insert(SignatureOf(thing, small.limits)).second)
                << "seed " << seed << " repeats a look";
        }
        placed_total += static_cast<int>(arrangement.things.size());
    }
    // Most of the 160 plants find a place: a repeated look is sent away, not given up on.
    EXPECT_GT(placed_total, 140);
}

TEST(PlaceArranger, ThePlantSignatureUsesFloorDivisionForNegativeLean) {
    PlacedThing plant;
    plant.ref = "cupwort";
    plant.age = 33;
    plant.scale_permille = 1010;
    plant.lean_deg = -1;
    const auto& limits = Shipped().limits;
    const auto first = SignatureOf(plant, limits);
    EXPECT_EQ(first.kind, "cupwort");
    EXPECT_EQ(first.age_bucket, 33 / limits.age_bucket);
    EXPECT_EQ(first.scale_bucket, 1010 / limits.scale_bucket_permille);
    EXPECT_EQ(first.lean_bucket, -1);
    plant.lean_deg = -3;
    EXPECT_EQ(SignatureOf(plant, limits).lean_bucket, -1);
    plant.lean_deg = -4;
    EXPECT_EQ(SignatureOf(plant, limits).lean_bucket, -2);
    plant.lean_deg = 2;
    EXPECT_EQ(SignatureOf(plant, limits).lean_bucket, 0);
}

TEST(PlaceArranger, EveryPlaceShowsThePastYesterdayAndNow) {
    for (const auto& id : kPlaceIds) {
        for (std::uint64_t seed = 1; seed <= 20; ++seed) {
            std::set<Layer> layers;
            for (const auto& thing : At(id, seed).things) {
                if (thing.kind != ThingKind::Plant)
                    layers.insert(thing.layer);
            }
            EXPECT_TRUE(layers.contains(Layer::Past)) << id << " seed " << seed;
            EXPECT_TRUE(layers.contains(Layer::Recent)) << id << " seed " << seed;
            EXPECT_TRUE(layers.contains(Layer::Now)) << id << " seed " << seed;
        }
    }
}

TEST(PlaceArranger, HiddenFindsAreRealItemsInsideTheirCircles) {
    const auto names = ItemNames();
    for (const auto& id : kPlaceIds) {
        const Place& place = *Shipped().FindPlace(id);
        for (std::uint64_t seed = 1; seed <= 20; ++seed) {
            const auto arrangement = At(id, seed);
            bool item_found = false;
            for (const auto& thing : arrangement.things) {
                if (!thing.hidden)
                    continue;
                const Hidden* circle = nullptr;
                for (const auto& h : place.hidden) {
                    if (h.id == thing.spot)
                        circle = &h;
                }
                ASSERT_NE(circle, nullptr);
                EXPECT_LE(std::hypot(double(thing.x_mm - circle->x_mm),
                                     double(thing.z_mm - circle->z_mm)),
                          circle->radius_mm);
                if (thing.kind == ThingKind::Item) {
                    item_found = true;
                    EXPECT_TRUE(names.contains(thing.ref));
                }
            }
            EXPECT_TRUE(item_found) << id << " seed " << seed << ": no hidden real item";
        }
    }
}

TEST(PlaceArranger, WearFollowsTheUseOfThePlace) {
    for (const auto& id : kPlaceIds) {
        const Place& place = *Shipped().FindPlace(id);
        const auto arrangement = At(id, 4);
        std::map<std::string, int> per_source;
        for (const auto& stamp : arrangement.wear) {
            ++per_source[stamp.source];
            EXPECT_GE(stamp.strength, 1);
            EXPECT_LE(stamp.strength, 255);
        }
        for (const auto& wear : place.wear) {
            EXPECT_EQ(per_source[wear.id], wear.count) << id << " " << wear.id;
            if (wear.kind != WearKind::Trodden)
                continue;
            for (const auto& stamp : arrangement.wear) {
                if (stamp.source != wear.id)
                    continue;
                for (const auto& line : place.lines) {
                    if (line.id != wear.at)
                        continue;
                    EXPECT_LE(DistToLine(stamp.x_mm, stamp.z_mm, line), line.width_mm / 2.0)
                        << id << " trodden stamp off its line";
                }
            }
        }
    }
}

TEST(PlaceArranger, WhatWasAskedBeforeNeverChangesTheResult) {
    // A joining player, a far view and a loaded save each ask in their own order.
    std::map<std::string, std::string> alone;
    for (const auto& id : kPlaceIds)
        alone[id] = ToJson(At(id, 31, Slope));
    for (auto it = kPlaceIds.rbegin(); it != kPlaceIds.rend(); ++it) {
        static_cast<void>(At(*it, 99, Bowl)); // other seeds and grounds in between
        EXPECT_EQ(ToJson(At(*it, 31, Slope)), alone[*it]) << *it;
    }
    PlaceSettings settings;
    settings.sites = {{"tide-mill-ruin", {1000, 2000, 1}}, {"net-mender-home", {-9000, 400, 3}}};
    const auto forward = ArrangeAll(Shipped(), settings, 31, Slope);
    std::reverse(settings.sites.begin(), settings.sites.end());
    const auto backward = ArrangeAll(Shipped(), settings, 31, Slope);
    ASSERT_EQ(forward.size(), 2u);
    ASSERT_EQ(backward.size(), 2u);
    EXPECT_EQ(ToJson(forward[0]), ToJson(backward[1]));
    EXPECT_EQ(ToJson(forward[1]), ToJson(backward[0]));
}

TEST(PlaceSettings, AWorldWithoutThePlacesBlockIsOff) {
    PlaceSettings settings;
    std::vector<std::string> errors;
    EXPECT_TRUE(ParsePlaceSettings("", settings, errors));
    EXPECT_FALSE(settings.enabled());
    EXPECT_TRUE(ParsePlaceSettingsFromPreset(
        R"({"schema_revision": 9, "generation_params": {"terrain": {}}})", settings, errors));
    EXPECT_FALSE(settings.enabled());
    EXPECT_TRUE(ParsePlaceSettingsFromPreset(R"({"schema_revision": 9})", settings, errors));
    EXPECT_FALSE(settings.enabled());
    EXPECT_TRUE(errors.empty());
    EXPECT_TRUE(ArrangeAll(Shipped(), settings, 5, Flat).empty());
    // The shipped default world has no places block, so it stays as it was.
    PlaceSettings shipped;
    const auto preset = ReadText(fs::path(LUMINUMBRA_SOURCE_ROOT) / "worlds" / "atlas" / "presets" /
                                 "default.json");
    EXPECT_TRUE(ParsePlaceSettingsFromPreset(preset, shipped, errors));
    EXPECT_FALSE(shipped.enabled());
}

TEST(PlaceSettings, ThePlacesBlockNamesSitesStrictly) {
    PlaceSettings settings;
    std::vector<std::string> errors;
    ASSERT_TRUE(ParsePlaceSettingsFromPreset(
        R"({"generation_params": {"places": {"sites": [
            {"place": "net-mender-home", "x_mm": 120000, "z_mm": -40000, "quarter_turns": 1},
            {"place": "sifter-camp"}]}}})",
        settings,
        errors));
    ASSERT_TRUE(settings.enabled());
    ASSERT_EQ(settings.sites.size(), 2u);
    EXPECT_EQ(settings.sites[0].site.x_mm, 120000);
    EXPECT_EQ(settings.sites[0].site.z_mm, -40000);
    EXPECT_EQ(settings.sites[0].site.quarter_turns, 1);
    EXPECT_EQ(settings.sites[1].site.quarter_turns, 0);
    EXPECT_TRUE(CheckSites(settings, Shipped(), errors));

    for (const char* bad : {R"({"sites": [{"place": "p", "quarter_turns": 4}]})",
                            R"({"sites": [{"place": "p", "x_mm": 1.5}]})",
                            R"({"sites": [{"x_mm": 1}]})",
                            R"({"sites": [{"place": "p", "colour": 1}]})",
                            R"({"sites": {}})",
                            R"({"sites": [], "extra": 1})",
                            R"({"sites": [{"place": "p", "x_mm": 999999999999}]})",
                            R"({})"}) {
        PlaceSettings refused;
        std::vector<std::string> bad_errors;
        EXPECT_FALSE(ParsePlaceSettings(bad, refused, bad_errors)) << bad;
        EXPECT_FALSE(bad_errors.empty()) << bad;
    }

    PlaceSettings unknown;
    unknown.sites = {{"no-such-place", {}}};
    std::vector<std::string> unknown_errors;
    EXPECT_FALSE(CheckSites(unknown, Shipped(), unknown_errors));
    EXPECT_EQ(unknown_errors.size(), 1u);
}

TEST(PlaceSettings, AnUnsignedNumberBeyondTheRangeIsRefusedNotWrapped) {
    for (const char* bad : {R"({"sites": [{"place": "p", "x_mm": 18446744073709551615}]})",
                            R"({"sites": [{"place": "p", "z_mm": 18446744073709551615}]})",
                            R"({"sites": [{"place": "p", "quarter_turns": 18446744073709551615}]})",
                            R"({"sites": [{"place": "p", "x_mm": 9223372036854775808}]})"}) {
        PlaceSettings refused;
        std::vector<std::string> errors;
        EXPECT_FALSE(ParsePlaceSettings(bad, refused, errors)) << bad;
        EXPECT_FALSE(errors.empty()) << bad;
    }
}

TEST(PlaceSettings, OnePlaceStandsOnceAtOneSpotAndSitesAreFewEnough) {
    PlaceSettings settings;
    std::vector<std::string> errors;
    // Two sites of one place at different spots are fine; the same spot twice is not.
    EXPECT_TRUE(ParsePlaceSettings(
        R"({"sites": [{"place": "sifter-camp", "x_mm": 0, "z_mm": 0},
                      {"place": "sifter-camp", "x_mm": 40000, "z_mm": 0}]})",
        settings,
        errors));
    PlaceSettings twice;
    errors.clear();
    EXPECT_FALSE(ParsePlaceSettings(
        R"({"sites": [{"place": "sifter-camp", "x_mm": 5, "z_mm": 6, "quarter_turns": 0},
                      {"place": "sifter-camp", "x_mm": 5, "z_mm": 6, "quarter_turns": 2}]})",
        twice,
        errors));
    EXPECT_FALSE(errors.empty());

    // A place that stands at hundreds of sites is refused, not arranged.
    std::string many = R"({"sites": [)";
    for (int i = 0; i < 300; ++i)
        many += std::string(i ? "," : "") + R"({"place": "sifter-camp", "x_mm": )" +
                std::to_string(i * 1000) + "}";
    many += "]}";
    PlaceSettings flood;
    errors.clear();
    EXPECT_FALSE(ParsePlaceSettings(many, flood, errors));
    EXPECT_FALSE(errors.empty());
}

} // namespace
