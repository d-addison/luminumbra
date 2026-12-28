#pragma once

// The arranger of a place: a pure function of the world seed, a place description, a site
// and a ground query. Groups of small things stand around work spots, hidden finds sit in
// their circles, plants form varied groups that react to the place, and wear stamps follow
// use. Everything is integer millimetres and integer draws (no floating point), so the same
// seed gives the same result on every machine, for every player, after every save and load.
//
// Every thing draws from its own stream keyed by (seed, place, group, slot). A thing that a
// player took (its id is in `taken`) is left out of the result without moving any other, so
// the arrangement is a pure function and only taken things are records. Ids are stable.
//
// Placement rules: nothing on the ground lies on a walking line (corridor plus edge), inside
// a door's clearance, inside a calm area, or over another thing; a thing rests on the lowest
// ground under its footprint (an item, on the ground under its centre, like a dropped item) and
// is refused where the ground under it spans more than its sink allowance, so it neither floats
// nor sinks. Things on a work top rest on that top.

#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "PlaceData.h"

namespace luminumbra::world::places {

struct PlaceSite {
    std::int64_t x_mm = 0, z_mm = 0;
    int quarter_turns = 0; // clockwise seen from above; any value counts as its remainder 0..3
};

// Ground height in millimetres at a world position. It must be the generator's own height, as
// it was before any digging or building, and bit-exact on every machine: the arrangement is
// never saved, so a ground that differs between machines (or after an edit) moves things.
using GroundQuery = std::function<std::int64_t(std::int64_t x_mm, std::int64_t z_mm)>;

struct PlacedThing {
    std::uint64_t id = 0;
    std::string group, spot; // spot: the work spot, hidden spot or plant group
    ThingKind kind = ThingKind::Kit;
    std::string entry;  // table entry id
    std::string ref;    // item id, kit part or plant name
    std::string bundle; // kit only
    Layer layer = Layer::Now;
    std::int64_t x_mm = 0, y_mm = 0, z_mm = 0; // world frame
    int yaw_deg = 0;
    int scale_permille = 1000;
    int radius_mm = 0, height_mm = 0;
    bool is_small = false, hidden = false, on_surface = false, placeholder = false;
    std::int64_t support_y_mm = 0, ground_min_mm = 0, ground_max_mm = 0;
    int sink_mm = 0;
    int age = 0;      // 0..255, UNORM8 like the prop story state
    int damage = 0;   // 0..255
    int lean_deg = 0; // plants
    Reaction state = Reaction::None;
};

struct GroupResult {
    std::string id;
    int placed = 0, min = 0, max = 0;
};

struct WearStamp {
    std::string source; // the wear entry id
    WearKind kind = WearKind::Dust;
    std::int64_t x_mm = 0, z_mm = 0;
    int radius_mm = 0, strength = 0;
};

struct Arrangement {
    std::string place;
    std::uint64_t seed = 0;
    PlaceSite site;
    std::vector<PlacedThing> things; // in placement order, taken things removed
    std::vector<GroupResult> groups; // counts before taken things are removed
    std::vector<WearStamp> wear;
};

// A stable hash of a name, used in stream keys and thing ids.
[[nodiscard]] std::uint64_t HashName(std::string_view name);

// `tables` are searched in the given order. Never throws for a valid place; a group that
// cannot reach its minimum reports `placed < min` in `groups` and the checker fails it.
[[nodiscard]] Arrangement Arrange(const Catalogue& catalogue,
                                  const Place& place,
                                  std::uint64_t world_seed,
                                  const PlaceSite& site,
                                  const GroundQuery& ground,
                                  const std::set<std::uint64_t>& taken = {});

// The plant signature bucket a player can tell apart; shared with tools/places/places_common.py.
struct PlantSignature {
    std::string kind;
    int age_bucket = 0, scale_bucket = 0, lean_bucket = 0;
    Reaction state = Reaction::None;
    auto operator<=>(const PlantSignature&) const = default;
};
[[nodiscard]] PlantSignature SignatureOf(const PlacedThing& plant, const Limits& limits);

// The arrangement as luminumbra.place-arrangement.v1 JSON (stable key order, one thing per line).
[[nodiscard]] std::string ToJson(const Arrangement& arrangement);

} // namespace luminumbra::world::places
