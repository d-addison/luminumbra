#pragma once

// Place descriptions and the tables they draw from (luminumbra.place.v1 and
// luminumbra.place-table.v1). A place is data in a local frame in millimetres: work spots,
// walking lines, calm areas, hidden spots, plant groups, wear and standing points. The
// loader is strict (unknown keys, wrong types and out-of-range numbers are errors), and the
// numbers both this code and tools/places share live in data/common/places/limits.json.
// Schemas: docs/schemas/place.v1.schema.json, place-table.v1.schema.json. The offline twin
// is tools/places/validate_places.py.

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::world::places {

enum class SpotKind : std::uint8_t {
    Bench,
    Fire,
    Bed,
    Door,
    Store,
    Path,
    RuinMachine
};
enum class Layer : std::uint8_t {
    Past,
    Recent,
    Now
};
enum class ThingKind : std::uint8_t {
    Item,
    Kit,
    Plant
};
enum class Support : std::uint8_t {
    Ground,
    Surface,
    Any
};
enum class Reaction : std::uint8_t {
    None,
    Trampled,
    Cut,
    Climbing,
    Drying,
    Harvested
};
enum class WearKind : std::uint8_t {
    Soot,
    Mud,
    Stain,
    Dust,
    Trodden
};

[[nodiscard]] std::string_view Name(Layer value);
[[nodiscard]] std::string_view Name(Reaction value);
[[nodiscard]] std::string_view Name(WearKind value);
[[nodiscard]] std::string_view Name(ThingKind value);

struct Limits {
    int small_things_min = 10;
    int plant_kinds_min = 6;
    int small_thing_max_radius_mm = 400;
    int age_bucket = 16;
    int scale_bucket_permille = 50;
    int lean_bucket_deg = 3;
    int door_clearance_mm = 1200;
    int line_edge_mm = 100;
    int thing_gap_mm = 40;
    int float_tolerance_mm = 20;
    int sink_default_mm = 60;
    // Most things one file may hold. Each placement tests every spot, line, calm area and
    // placed thing, so the arranging cost grows with these numbers.
    int max_spots = 32;
    int max_groups_per_spot = 8;
    int max_groups_per_place = 64;
    int max_lines = 32;
    int max_calm = 16;
    int max_hidden = 16;
    int max_plant_groups = 16;
    int max_reactions = 8;
    int max_wear = 64;
    int max_views = 16;
    int max_entries_per_table = 256;
    int max_tables = 16;
    int max_places = 64;
};

struct TableEntry {
    std::string id;
    ThingKind kind = ThingKind::Kit;
    std::vector<std::string> tags;
    int weight = 1;
    int radius_mm = 100;
    int height_mm = 100;
    Layer layer = Layer::Now;
    bool is_small = true;
    Support support = Support::Any;
    int level = 0;                    // 0 fits every making level
    std::vector<std::string> regions; // empty fits every region
    bool placeholder = false;
    int sink_mm = -1;   // -1: Limits::sink_default_mm
    std::string item;   // Item: catalogue id
    std::string bundle; // Kit
    std::string part;   // Kit
    std::string plant;  // Plant: accepted plant name
};

struct Table {
    std::string id;
    std::vector<TableEntry> entries;
};

struct Group {
    std::string id;
    std::vector<std::string> tags;
    int min = 0, max = 1;
    int ring_min_mm = 0, ring_max_mm = 1;
    bool on_surface = false;
    std::vector<Layer> layers; // empty: any layer
};

struct Spot {
    std::string id;
    SpotKind kind = SpotKind::Path;
    int x_mm = 0, z_mm = 0, yaw_deg = 0, radius_mm = 300, surface_mm = 0;
    std::vector<Group> groups;
};

struct Point {
    std::int32_t x_mm = 0, z_mm = 0;
};

struct Line {
    std::string id;
    int width_mm = 900;
    std::vector<Point> points;
};

struct Calm {
    std::string id;
    int x_mm = 0, z_mm = 0, radius_mm = 500;
};

struct Hidden {
    std::string id;
    int x_mm = 0, z_mm = 0, radius_mm = 200;
    std::vector<std::string> tags;
    int min = 1, max = 1;
};

struct PlantReaction {
    Reaction kind = Reaction::None;
    std::string near_id; // a spot or line id
    int radius_mm = 0, permille = 0;
};

struct PlantGroup {
    std::string id;
    int x_mm = 0, z_mm = 0, radius_mm = 500;
    std::vector<std::string> kinds;
    int min = 1, max = 1;
    std::vector<PlantReaction> reactions;
};

struct Wear {
    std::string id;
    WearKind kind = WearKind::Dust;
    std::string at; // a spot, line or calm area id
    int radius_mm = 100, strength = 1, count = 1;
};

struct View {
    std::string id;
    int x_mm = 0, z_mm = 0, yaw_deg = 0, fov_deg = 90, range_mm = 1000;
    bool plants_required = false;
};

struct Place {
    std::string id, region, kind;
    std::vector<std::string> users;
    int making_level = 1;
    int extent_x_mm = 0, extent_z_mm = 0; // half sizes
    std::vector<Spot> spots;
    std::vector<Line> lines;
    std::vector<Calm> calm;
    std::vector<Hidden> hidden;
    std::vector<PlantGroup> plant_groups;
    std::vector<Wear> wear;
    std::vector<View> views;
};

struct Catalogue {
    Limits limits;
    std::vector<Table> tables;
    std::vector<Place> places;
    [[nodiscard]] const Place* FindPlace(std::string_view id) const;
};

// Each parser appends one message per fault to `errors` and returns false when it found any.
// ParseTable and ParsePlace refuse more things than `limits` allows. Every id inside one place
// (spots, groups, lines, calm areas, hidden spots, plant groups, wear, views) is unique.
bool ParseLimits(std::string_view json, Limits& out, std::vector<std::string>& errors);
bool ParseTable(std::string_view json,
                Table& out,
                std::vector<std::string>& errors,
                const Limits& limits = {});
bool ParsePlace(std::string_view json,
                Place& out,
                std::vector<std::string>& errors,
                const Limits& limits = {});

// Reads `<dir>/limits.json`, `<dir>/tables/*.json` and `<dir>/*.json`, each in
// ascending file-name order so the result never depends on directory order. Table ids, entry
// ids (over all tables) and place ids must be unique over the files.
bool LoadCatalogue(const std::filesystem::path& places_dir,
                   Catalogue& out,
                   std::vector<std::string>& errors);

} // namespace luminumbra::world::places
