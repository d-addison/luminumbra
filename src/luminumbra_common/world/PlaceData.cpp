#include "PlaceData.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <set>
#include <system_error>

#include "nlohmann/json.hpp"

namespace luminumbra::world::places {
namespace {

using Json = nlohmann::json;
using Errors = std::vector<std::string>;

constexpr int kMaxCoord = 200000;

// Strict reader for one JSON object: every key must be asked for, so an unknown one is an error.
class Reader {
public:
    Reader(const Json& object, std::string where, Errors& errors)
        : m_object(object)
        , m_where(std::move(where))
        , m_errors(errors) {
        if (!object.is_object())
            Fail("must be an object");
    }

    [[nodiscard]] bool ok() const {
        return m_object.is_object();
    }

    void Fail(const std::string& message) {
        m_errors.push_back(m_where + ": " + message);
    }

    // Reports unknown keys; call last.
    void Finish() {
        if (!m_object.is_object())
            return;
        for (const auto& [key, value] : m_object.items()) {
            static_cast<void>(value);
            if (!m_asked.contains(key))
                Fail("unknown key '" + key + "'");
        }
    }

    bool Int(const char* key, int low, int high, int& out, bool required = true) {
        m_asked.insert(key);
        const Json* value = Find(key, required);
        if (!value)
            return false;
        if (!value->is_number_integer() || value->get<std::int64_t>() < low ||
            value->get<std::int64_t>() > high) {
            Fail(std::string(key) + " must be an integer in " + std::to_string(low) + ".." +
                 std::to_string(high));
            return false;
        }
        out = static_cast<int>(value->get<std::int64_t>());
        return true;
    }

    bool String(const char* key, std::string& out, bool required = true) {
        m_asked.insert(key);
        const Json* value = Find(key, required);
        if (!value)
            return false;
        if (!value->is_string() || value->get_ref<const std::string&>().empty() ||
            value->get_ref<const std::string&>().size() > 64) {
            Fail(std::string(key) + " must be a string of 1..64 bytes");
            return false;
        }
        out = value->get<std::string>();
        return true;
    }

    bool Bool(const char* key, bool& out) {
        m_asked.insert(key);
        const Json* value = Find(key, true);
        if (!value)
            return false;
        if (!value->is_boolean()) {
            Fail(std::string(key) + " must be a boolean");
            return false;
        }
        out = value->get<bool>();
        return true;
    }

    bool Strings(const char* key, std::vector<std::string>& out, bool required, bool non_empty) {
        m_asked.insert(key);
        const Json* value = Find(key, required);
        if (!value)
            return false;
        out.clear();
        if (!value->is_array() || (non_empty && value->empty())) {
            Fail(std::string(key) + " must be an array of names");
            return false;
        }
        for (const auto& item : *value) {
            if (!item.is_string() || item.get_ref<const std::string&>().empty()) {
                Fail(std::string(key) + " must hold names");
                return false;
            }
            out.push_back(item.get<std::string>());
        }
        return true;
    }

    // Returns the array under `key`, or null when absent and optional or wrong.
    const Json* Array(const char* key, bool required, bool non_empty) {
        m_asked.insert(key);
        const Json* value = Find(key, required);
        if (!value)
            return nullptr;
        if (!value->is_array() || (non_empty && value->empty())) {
            Fail(std::string(key) + " must be " + (non_empty ? "a non-empty " : "an ") + "array");
            return nullptr;
        }
        return value;
    }

    // An enum spelled as a string; `names[i]` is the value for index i.
    template<typename E, std::size_t N>
    bool Enum(const char* key, const char* const (&names)[N], E& out, bool required = true) {
        m_asked.insert(key);
        const Json* value = Find(key, required);
        if (!value)
            return false;
        if (value->is_string()) {
            for (std::size_t i = 0; i < N; ++i) {
                if (value->get_ref<const std::string&>() == names[i]) {
                    out = static_cast<E>(i);
                    return true;
                }
            }
        }
        Fail(std::string(key) + " is not a known name");
        return false;
    }

    const Json* Find(const char* key, bool required) {
        if (!m_object.is_object())
            return nullptr;
        const auto it = m_object.find(key);
        if (it == m_object.end()) {
            if (required)
                Fail(std::string("missing key '") + key + "'");
            return nullptr;
        }
        return &*it;
    }

    void Ask(const char* key) {
        m_asked.insert(key);
    }

    [[nodiscard]] std::string Path(const std::string& suffix) const {
        return m_where + suffix;
    }

private:
    const Json& m_object;
    std::string m_where;
    Errors& m_errors;
    std::set<std::string> m_asked;
};

constexpr const char* kSpotKinds[] = {
    "bench", "fire", "bed", "door", "store", "path", "ruin_machine"};
constexpr const char* kLayers[] = {"past", "recent", "now"};
constexpr const char* kThingKinds[] = {"item", "kit", "plant"};
constexpr const char* kSupports[] = {"ground", "surface", "any"};
constexpr const char* kReactions[] = {"none", "trampled", "cut", "climbing", "drying", "harvested"};
constexpr const char* kWearKinds[] = {"soot", "mud", "stain", "dust", "trodden"};

bool Parse(std::string_view text, Json& out, Errors& errors) {
    out = Json::parse(text.begin(), text.end(), nullptr, false);
    if (out.is_discarded()) {
        errors.emplace_back("not valid JSON");
        return false;
    }
    return true;
}

bool ParseLayers(Reader& reader, const char* key, std::vector<Layer>& out) {
    std::vector<std::string> names;
    if (!reader.Strings(key, names, false, false))
        return true;
    for (const auto& name : names) {
        const auto* found = std::find(std::begin(kLayers), std::end(kLayers), name);
        if (found == std::end(kLayers)) {
            reader.Fail(std::string(key) + " names an unknown layer");
            return false;
        }
        out.push_back(static_cast<Layer>(found - std::begin(kLayers)));
    }
    return true;
}

void ParseGroup(const Json& json, std::string where, Group& group, Errors& errors) {
    Reader reader(json, std::move(where), errors);
    if (!reader.ok())
        return;
    reader.String("id", group.id);
    reader.Strings("tags", group.tags, true, true);
    reader.Int("min", 0, 40, group.min);
    reader.Int("max", 1, 40, group.max);
    reader.Int("ring_min_mm", 0, 8000, group.ring_min_mm);
    reader.Int("ring_max_mm", 1, 8000, group.ring_max_mm);
    std::string on = "ground";
    reader.String("on", on, false);
    if (on != "ground" && on != "surface")
        reader.Fail("on must be ground or surface");
    group.on_surface = on == "surface";
    ParseLayers(reader, "layers", group.layers);
    if (group.min > group.max)
        reader.Fail("min exceeds max");
    if (group.ring_min_mm >= group.ring_max_mm)
        reader.Fail("ring_min_mm must be below ring_max_mm");
    reader.Finish();
}

} // namespace

std::string_view Name(Layer value) {
    return kLayers[static_cast<int>(value)];
}
std::string_view Name(Reaction value) {
    return kReactions[static_cast<int>(value)];
}
std::string_view Name(WearKind value) {
    return kWearKinds[static_cast<int>(value)];
}
std::string_view Name(ThingKind value) {
    return kThingKinds[static_cast<int>(value)];
}

const Place* Catalogue::FindPlace(std::string_view id) const {
    for (const auto& place : places) {
        if (place.id == id)
            return &place;
    }
    return nullptr;
}

bool ParseLimits(std::string_view text, Limits& out, Errors& errors) {
    const auto before = errors.size();
    Json json;
    if (!Parse(text, json, errors))
        return false;
    Reader top(json, "limits", errors);
    if (!top.ok())
        return false;
    std::string schema;
    top.String("schema", schema);
    if (schema != "luminumbra.place-limits.v1")
        top.Fail("schema must be luminumbra.place-limits.v1");
    const auto section = [&](const char* key) -> const Json* {
        const Json* value = top.Find(key, true);
        top.Ask(key);
        return value;
    };
    if (const Json* view = section("view")) {
        Reader reader(*view, "limits.view", errors);
        reader.Int("small_things_min", 1, 1000, out.small_things_min);
        reader.Int("plant_kinds_min", 1, 100, out.plant_kinds_min);
        reader.Int("small_thing_max_radius_mm", 10, 2000, out.small_thing_max_radius_mm);
        reader.Finish();
    }
    top.Ask("layers_required");
    if (const Json* signature = section("signature")) {
        Reader reader(*signature, "limits.signature", errors);
        reader.Int("age_bucket", 1, 255, out.age_bucket);
        reader.Int("scale_bucket_permille", 1, 1000, out.scale_bucket_permille);
        reader.Int("lean_bucket_deg", 1, 90, out.lean_bucket_deg);
        reader.Finish();
    }
    if (const Json* clearance = section("clearance")) {
        Reader reader(*clearance, "limits.clearance", errors);
        reader.Int("door_mm", 0, 10000, out.door_clearance_mm);
        reader.Int("line_edge_mm", 0, 2000, out.line_edge_mm);
        reader.Int("thing_gap_mm", 0, 2000, out.thing_gap_mm);
        reader.Finish();
    }
    if (const Json* ground = section("ground")) {
        Reader reader(*ground, "limits.ground", errors);
        reader.Int("float_tolerance_mm", 0, 500, out.float_tolerance_mm);
        reader.Int("sink_default_mm", 0, 500, out.sink_default_mm);
        reader.Finish();
    }
    // Used by the offline tools only.
    top.Ask("start_landmark");
    top.Ask("accepted_plants");
    top.Ask("regions");
    top.Finish();
    return errors.size() == before;
}

bool ParseTable(std::string_view text, Table& out, Errors& errors) {
    const auto before = errors.size();
    Json json;
    if (!Parse(text, json, errors))
        return false;
    Reader top(json, "table", errors);
    if (!top.ok())
        return false;
    std::string schema;
    top.String("schema", schema);
    if (schema != "luminumbra.place-table.v1")
        top.Fail("schema must be luminumbra.place-table.v1");
    top.String("id", out.id);
    top.Ask("note");
    const Json* entries = top.Array("entries", true, true);
    top.Finish();
    if (!entries)
        return false;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < entries->size(); ++i) {
        const std::string where = "table.entries[" + std::to_string(i) + "]";
        Reader reader((*entries)[i], where, errors);
        if (!reader.ok())
            continue;
        TableEntry entry;
        reader.String("id", entry.id);
        if (!seen.insert(entry.id).second)
            reader.Fail("duplicate id '" + entry.id + "'");
        reader.Enum("kind", kThingKinds, entry.kind);
        reader.Strings("tags", entry.tags, true, true);
        reader.Int("weight", 1, 1000, entry.weight);
        reader.Int("radius_mm", 10, 2000, entry.radius_mm);
        reader.Int("height_mm", 10, 8000, entry.height_mm);
        reader.Enum("layer", kLayers, entry.layer);
        reader.Bool("small", entry.small);
        reader.Enum("support", kSupports, entry.support);
        reader.Int("level", 0, 3, entry.level);
        reader.Strings("regions", entry.regions, true, false);
        reader.Bool("placeholder", entry.placeholder);
        reader.Int("sink_mm", 0, 500, entry.sink_mm, false);
        reader.String("item", entry.item, false);
        reader.String("bundle", entry.bundle, false);
        reader.String("part", entry.part, false);
        reader.String("plant", entry.plant, false);
        if (entry.kind == ThingKind::Item && entry.item.empty())
            reader.Fail("an item needs 'item'");
        if (entry.kind == ThingKind::Kit && (entry.bundle.empty() || entry.part.empty()))
            reader.Fail("a kit needs 'bundle' and 'part'");
        if (entry.kind == ThingKind::Plant && entry.plant.empty())
            reader.Fail("a plant needs 'plant'");
        if (entry.kind == ThingKind::Plant && entry.small)
            reader.Fail("a plant is not a small thing");
        reader.Finish();
        out.entries.push_back(std::move(entry));
    }
    return errors.size() == before;
}

bool ParsePlace(std::string_view text, Place& out, Errors& errors) {
    const auto before = errors.size();
    Json json;
    if (!Parse(text, json, errors))
        return false;
    Reader top(json, "place", errors);
    if (!top.ok())
        return false;
    std::string schema;
    top.String("schema", schema);
    if (schema != "luminumbra.place.v1")
        top.Fail("schema must be luminumbra.place.v1");
    top.String("id", out.id);
    top.String("region", out.region);
    top.String("kind", out.kind);
    top.Strings("users", out.users, true, true);
    top.Int("making_level", 1, 3, out.making_level);
    if (const Json* extent = top.Array("extent_mm", true, true)) {
        if (extent->size() != 2 || !(*extent)[0].is_number_integer() ||
            !(*extent)[1].is_number_integer() || (*extent)[0].get<std::int64_t>() < 1000 ||
            (*extent)[0].get<std::int64_t>() > kMaxCoord ||
            (*extent)[1].get<std::int64_t>() < 1000 ||
            (*extent)[1].get<std::int64_t>() > kMaxCoord) {
            top.Fail("extent_mm must be [half_x, half_z] in 1000..200000");
        } else {
            out.extent_x_mm = (*extent)[0].get<int>();
            out.extent_z_mm = (*extent)[1].get<int>();
        }
    }

    if (const Json* spots = top.Array("spots", true, true)) {
        for (std::size_t i = 0; i < spots->size(); ++i) {
            Reader reader((*spots)[i], "place.spots[" + std::to_string(i) + "]", errors);
            if (!reader.ok())
                continue;
            Spot spot;
            reader.String("id", spot.id);
            reader.Enum("kind", kSpotKinds, spot.kind);
            reader.Int("x_mm", -kMaxCoord, kMaxCoord, spot.x_mm);
            reader.Int("z_mm", -kMaxCoord, kMaxCoord, spot.z_mm);
            reader.Int("yaw_deg", 0, 359, spot.yaw_deg);
            reader.Int("radius_mm", 300, 6000, spot.radius_mm);
            reader.Int("surface_mm", 0, 2500, spot.surface_mm, false);
            if (const Json* groups = reader.Array("groups", false, false)) {
                for (std::size_t g = 0; g < groups->size(); ++g) {
                    Group group;
                    ParseGroup((*groups)[g],
                               reader.Path(".groups[" + std::to_string(g) + "]"),
                               group,
                               errors);
                    if (group.on_surface && spot.surface_mm == 0)
                        reader.Fail("a surface group needs surface_mm above 0");
                    spot.groups.push_back(std::move(group));
                }
            }
            reader.Finish();
            out.spots.push_back(std::move(spot));
        }
    }

    if (const Json* lines = top.Array("lines", true, true)) {
        for (std::size_t i = 0; i < lines->size(); ++i) {
            Reader reader((*lines)[i], "place.lines[" + std::to_string(i) + "]", errors);
            if (!reader.ok())
                continue;
            Line line;
            reader.String("id", line.id);
            reader.Int("width_mm", 400, 4000, line.width_mm);
            if (const Json* points = reader.Array("points", true, true)) {
                if (points->size() < 2 || points->size() > 16)
                    reader.Fail("points must hold 2..16 pairs");
                for (const auto& p : *points) {
                    if (!p.is_array() || p.size() != 2 || !p[0].is_number_integer() ||
                        !p[1].is_number_integer() ||
                        std::abs(p[0].get<std::int64_t>()) > kMaxCoord ||
                        std::abs(p[1].get<std::int64_t>()) > kMaxCoord) {
                        reader.Fail("points must be integer [x, z] pairs");
                        break;
                    }
                    line.points.push_back({p[0].get<std::int32_t>(), p[1].get<std::int32_t>()});
                }
            }
            reader.Finish();
            out.lines.push_back(std::move(line));
        }
    }

    if (const Json* calm = top.Array("calm", true, true)) {
        for (std::size_t i = 0; i < calm->size(); ++i) {
            Reader reader((*calm)[i], "place.calm[" + std::to_string(i) + "]", errors);
            if (!reader.ok())
                continue;
            Calm entry;
            reader.String("id", entry.id);
            reader.Int("x_mm", -kMaxCoord, kMaxCoord, entry.x_mm);
            reader.Int("z_mm", -kMaxCoord, kMaxCoord, entry.z_mm);
            reader.Int("radius_mm", 500, 4000, entry.radius_mm);
            reader.Finish();
            out.calm.push_back(std::move(entry));
        }
    }

    if (const Json* hidden = top.Array("hidden", true, true)) {
        for (std::size_t i = 0; i < hidden->size(); ++i) {
            Reader reader((*hidden)[i], "place.hidden[" + std::to_string(i) + "]", errors);
            if (!reader.ok())
                continue;
            Hidden entry;
            reader.String("id", entry.id);
            reader.Int("x_mm", -kMaxCoord, kMaxCoord, entry.x_mm);
            reader.Int("z_mm", -kMaxCoord, kMaxCoord, entry.z_mm);
            reader.Int("radius_mm", 200, 3000, entry.radius_mm);
            reader.Strings("tags", entry.tags, true, true);
            reader.Int("min", 1, 8, entry.min);
            reader.Int("max", 1, 8, entry.max);
            if (entry.min > entry.max)
                reader.Fail("min exceeds max");
            reader.Finish();
            out.hidden.push_back(std::move(entry));
        }
    }

    if (const Json* groups = top.Array("plant_groups", true, false)) {
        for (std::size_t i = 0; i < groups->size(); ++i) {
            Reader reader((*groups)[i], "place.plant_groups[" + std::to_string(i) + "]", errors);
            if (!reader.ok())
                continue;
            PlantGroup group;
            reader.String("id", group.id);
            reader.Int("x_mm", -kMaxCoord, kMaxCoord, group.x_mm);
            reader.Int("z_mm", -kMaxCoord, kMaxCoord, group.z_mm);
            reader.Int("radius_mm", 500, 6000, group.radius_mm);
            reader.Strings("kinds", group.kinds, true, true);
            reader.Int("min", 1, 40, group.min);
            reader.Int("max", 1, 40, group.max);
            if (group.min > group.max)
                reader.Fail("min exceeds max");
            if (const Json* reactions = reader.Array("reactions", false, false)) {
                for (std::size_t r = 0; r < reactions->size(); ++r) {
                    Reader inner((*reactions)[r],
                                 reader.Path(".reactions[" + std::to_string(r) + "]"),
                                 errors);
                    if (!inner.ok())
                        continue;
                    PlantReaction reaction;
                    inner.Enum("kind", kReactions, reaction.kind);
                    if (reaction.kind == Reaction::None)
                        inner.Fail("kind must name a reaction");
                    inner.String("near", reaction.near);
                    inner.Int("radius_mm", 200, 8000, reaction.radius_mm);
                    inner.Int("permille", 1, 1000, reaction.permille);
                    inner.Finish();
                    group.reactions.push_back(std::move(reaction));
                }
            }
            reader.Finish();
            out.plant_groups.push_back(std::move(group));
        }
    }

    if (const Json* wear = top.Array("wear", true, false)) {
        for (std::size_t i = 0; i < wear->size(); ++i) {
            Reader reader((*wear)[i], "place.wear[" + std::to_string(i) + "]", errors);
            if (!reader.ok())
                continue;
            Wear entry;
            reader.String("id", entry.id);
            reader.Enum("kind", kWearKinds, entry.kind);
            reader.String("at", entry.at);
            reader.Int("radius_mm", 100, 4000, entry.radius_mm);
            reader.Int("strength", 1, 255, entry.strength);
            reader.Int("count", 1, 16, entry.count);
            reader.Finish();
            out.wear.push_back(std::move(entry));
        }
    }

    if (const Json* views = top.Array("views", true, true)) {
        for (std::size_t i = 0; i < views->size(); ++i) {
            Reader reader((*views)[i], "place.views[" + std::to_string(i) + "]", errors);
            if (!reader.ok())
                continue;
            View view;
            reader.String("id", view.id);
            reader.Int("x_mm", -kMaxCoord, kMaxCoord, view.x_mm);
            reader.Int("z_mm", -kMaxCoord, kMaxCoord, view.z_mm);
            reader.Int("yaw_deg", 0, 359, view.yaw_deg);
            reader.Int("fov_deg", 30, 180, view.fov_deg);
            reader.Int("range_mm", 1000, 60000, view.range_mm);
            std::string plants;
            reader.String("plants", plants);
            if (plants != "required" && plants != "none")
                reader.Fail("plants must be required or none");
            view.plants_required = plants == "required";
            reader.Finish();
            out.views.push_back(std::move(view));
        }
    }
    top.Finish();

    // Names that other parts refer to must be unique and must exist.
    std::set<std::string> ids;
    const auto claim = [&](const std::string& id) {
        if (!ids.insert(id).second)
            top.Fail("id '" + id + "' is used twice");
    };
    for (const auto& s : out.spots)
        claim(s.id);
    for (const auto& l : out.lines)
        claim(l.id);
    for (const auto& c : out.calm)
        claim(c.id);
    for (const auto& pg : out.plant_groups) {
        for (const auto& r : pg.reactions) {
            const bool spot = std::any_of(
                out.spots.begin(), out.spots.end(), [&](const Spot& s) { return s.id == r.near; });
            const bool line = std::any_of(
                out.lines.begin(), out.lines.end(), [&](const Line& l) { return l.id == r.near; });
            if (!spot && !line)
                top.Fail("reaction near '" + r.near + "' is not a spot or line");
        }
    }
    for (const auto& w : out.wear) {
        if (!ids.contains(w.at))
            top.Fail("wear at '" + w.at + "' is not a spot, line or calm area");
    }
    return errors.size() == before;
}

bool LoadCatalogue(const std::filesystem::path& dir, Catalogue& out, Errors& errors) {
    const auto before = errors.size();
    const auto read = [&](const std::filesystem::path& path, std::string& text) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            errors.push_back(path.string() + ": cannot be read");
            return false;
        }
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return true;
    };
    const auto listing = [&](const std::filesystem::path& where) {
        std::vector<std::filesystem::path> files;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(where, ec)) {
            if (entry.is_regular_file() && entry.path().extension() == ".json")
                files.push_back(entry.path());
        }
        if (ec)
            errors.push_back(where.string() + ": cannot be listed");
        std::sort(files.begin(), files.end());
        return files;
    };
    std::string text;
    if (read(dir / "limits.json", text))
        ParseLimits(text, out.limits, errors);
    for (const auto& path : listing(dir / "tables")) {
        Table table;
        if (read(path, text) && ParseTable(text, table, errors))
            out.tables.push_back(std::move(table));
    }
    for (const auto& path : listing(dir)) {
        if (path.filename() == "limits.json")
            continue;
        Place place;
        if (read(path, text) && ParsePlace(text, place, errors))
            out.places.push_back(std::move(place));
    }
    return errors.size() == before;
}

} // namespace luminumbra::world::places
