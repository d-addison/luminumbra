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
#include <map>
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

TEST(PlaceArranger, ASeedChangesTheArrangement) {
    for (const auto& id : kPlaceIds)
        EXPECT_NE(ToJson(At(id, 1)), ToJson(At(id, 2))) << id;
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
                    if (thing.on_surface || thing.hidden)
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

TEST(PlaceArranger, NothingFloatsOrSinksOnUnevenGround) {
    const auto& limits = Shipped().limits;
    for (const auto& id : kPlaceIds) {
        for (std::uint64_t seed = 1; seed <= 15; ++seed) {
            for (const GroundQuery& ground : {GroundQuery(Slope), GroundQuery(Bowl)}) {
                const auto arrangement = At(id, seed, ground);
                for (const auto& thing : arrangement.things) {
                    if (thing.on_surface)
                        continue;
                    EXPECT_LE(thing.y_mm, thing.ground_min_mm + limits.float_tolerance_mm)
                        << id << " " << thing.ref << " floats";
                    EXPECT_GE(thing.y_mm, thing.ground_max_mm - thing.sink_mm)
                        << id << " " << thing.ref << " sinks";
                    const auto centre = ground(thing.x_mm, thing.z_mm);
                    EXPECT_GE(centre, thing.ground_min_mm);
                    EXPECT_LE(centre, thing.ground_max_mm);
                }
            }
        }
    }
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
        if (work_tops > 0)
            EXPECT_GT(on_top, 0) << id << " has work tops with things on them";
        else
            EXPECT_EQ(on_top, 0) << id;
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

} // namespace
