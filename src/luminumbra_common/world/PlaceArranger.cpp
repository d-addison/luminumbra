#include "PlaceArranger.h"

#include <algorithm>
#include <cstdlib>

#include "../core/DeterministicRng.h"
#include "nlohmann/json.hpp"

namespace luminumbra::world::places {
namespace {

using core::DeterministicRng;

constexpr int kPositionAttempts = 64;
constexpr int kSignatureAttempts = 32;
constexpr int kPicksPerSlot = 4;
constexpr int kRoundingMarginMm = 2;

struct Local {
    std::int64_t x = 0, z = 0;
};

[[nodiscard]] std::int64_t Sq(std::int64_t v) {
    return v * v;
}

[[nodiscard]] std::int64_t DistSq(Local a, Local b) {
    return Sq(a.x - b.x) + Sq(a.z - b.z);
}

// Squared distance from a point to a segment. Integer only: the nearest point is rounded to a
// millimetre, which is the same on every machine.
[[nodiscard]] std::int64_t DistSqToSegment(Local p, Point a, Point b) {
    const std::int64_t dx = b.x_mm - a.x_mm, dz = b.z_mm - a.z_mm;
    const std::int64_t len2 = dx * dx + dz * dz;
    const Local la{a.x_mm, a.z_mm};
    if (len2 == 0)
        return DistSq(p, la);
    const std::int64_t dot = (p.x - a.x_mm) * dx + (p.z - a.z_mm) * dz;
    if (dot <= 0)
        return DistSq(p, la);
    if (dot >= len2)
        return DistSq(p, Local{b.x_mm, b.z_mm});
    return DistSq(p, Local{a.x_mm + (dx * dot) / len2, a.z_mm + (dz * dot) / len2});
}

[[nodiscard]] std::int64_t DistSqToLine(Local p, const Line& line) {
    std::int64_t best = DistSqToSegment(p, line.points[0], line.points[0]);
    for (std::size_t i = 0; i + 1 < line.points.size(); ++i)
        best = std::min(best, DistSqToSegment(p, line.points[i], line.points[i + 1]));
    return best;
}

[[nodiscard]] int FloorDiv(int value, int divisor) {
    int q = value / divisor;
    if ((value % divisor != 0) && ((value < 0) != (divisor < 0)))
        --q;
    return q;
}

[[nodiscard]] Local Rotate(Local p, int quarter_turns) {
    switch (((quarter_turns % 4) + 4) % 4) {
        case 1:
            return {p.z, -p.x};
        case 2:
            return {-p.x, -p.z};
        case 3:
            return {-p.z, p.x};
        default:
            return p;
    }
}

// An integer in [low, high] from one draw.
[[nodiscard]] std::int64_t Draw(DeterministicRng& rng, std::int64_t low, std::int64_t high) {
    const auto span = static_cast<std::uint64_t>(high - low) + 1;
    return low + static_cast<std::int64_t>(rng.next_u64() % span);
}

[[nodiscard]] DeterministicRng
Stream(std::uint64_t seed, std::uint64_t place, std::uint64_t group, std::uint64_t slot) {
    return DeterministicRng::seeded(DeterministicRng::mix(seed ^ place), group, slot);
}

[[nodiscard]] bool HasAll(const std::vector<std::string>& have,
                          const std::vector<std::string>& want) {
    return std::all_of(want.begin(), want.end(), [&](const std::string& tag) {
        return std::find(have.begin(), have.end(), tag) != have.end();
    });
}

class Arranger {
public:
    Arranger(const Catalogue& catalogue,
             const Place& place,
             std::uint64_t seed,
             const PlaceSite& site,
             const GroundQuery& ground)
        : m_cat(catalogue)
        , m_place(place)
        , m_seed(seed)
        , m_site(Normalised(site))
        , m_ground(ground)
        , m_place_key(HashName(place.id)) {}

    // Turns of 1 and 5, or -3, are one turn: the same positions, yaws and ids.
    [[nodiscard]] static PlaceSite Normalised(PlaceSite site) {
        site.quarter_turns = ((site.quarter_turns % 4) + 4) % 4;
        return site;
    }

    Arrangement Run(const std::set<std::uint64_t>& taken) {
        m_out.place = m_place.id;
        m_out.seed = m_seed;
        m_out.site = m_site;
        for (const auto& spot : m_place.spots) {
            for (const auto& group : spot.groups)
                RunSpotGroup(spot, group);
        }
        for (const auto& hidden : m_place.hidden)
            RunHidden(hidden);
        for (const auto& plants : m_place.plant_groups)
            RunPlants(plants);
        for (const auto& wear : m_place.wear)
            RunWear(wear);
        std::erase_if(m_out.things, [&](const PlacedThing& t) { return taken.contains(t.id); });
        return std::move(m_out);
    }

private:
    struct Occupied {
        Local at;
        int radius = 0;
        bool surface = false;
        std::string spot; // surface things only conflict on the same top
    };

    [[nodiscard]] Local ToWorld(Local p) const {
        const Local r = Rotate(p, m_site.quarter_turns);
        return {r.x + m_site.x_mm, r.z + m_site.z_mm};
    }

    [[nodiscard]] std::int64_t GroundAt(Local local) const {
        const Local w = ToWorld(local);
        return m_ground(w.x, w.z);
    }

    [[nodiscard]] std::vector<const TableEntry*> Candidates(const std::vector<std::string>& tags,
                                                            const std::vector<Layer>& layers,
                                                            bool surface,
                                                            bool plants) const {
        std::vector<const TableEntry*> out;
        for (const auto& table : m_cat.tables) {
            for (const auto& entry : table.entries) {
                if ((entry.kind == ThingKind::Plant) != plants || !HasAll(entry.tags, tags))
                    continue;
                if (!entry.regions.empty() &&
                    std::find(entry.regions.begin(), entry.regions.end(), m_place.region) ==
                        entry.regions.end())
                    continue;
                if (entry.level != 0 && entry.level != m_place.making_level)
                    continue;
                if (!layers.empty() &&
                    std::find(layers.begin(), layers.end(), entry.layer) == layers.end())
                    continue;
                if (!plants && entry.support != Support::Any &&
                    entry.support != (surface ? Support::Surface : Support::Ground))
                    continue;
                out.push_back(&entry);
            }
        }
        return out;
    }

    // Weighted pick that leaves out entries already used in the group while others remain.
    [[nodiscard]] const TableEntry* Pick(DeterministicRng& rng,
                                         const std::vector<const TableEntry*>& all,
                                         const std::set<std::string>& used,
                                         bool items_only) const {
        std::vector<const TableEntry*> pool;
        for (const auto* e : all) {
            if ((!items_only || e->kind == ThingKind::Item) && !used.contains(e->id))
                pool.push_back(e);
        }
        if (pool.empty()) {
            for (const auto* e : all) {
                if (!items_only || e->kind == ThingKind::Item)
                    pool.push_back(e);
            }
        }
        if (pool.empty())
            return nullptr;
        std::int64_t total = 0;
        for (const auto* e : pool)
            total += e->weight;
        std::int64_t at = Draw(rng, 0, total - 1);
        for (const auto* e : pool) {
            if (at < e->weight)
                return e;
            at -= e->weight;
        }
        return pool.back();
    }

    [[nodiscard]] bool Clear(Local at, int radius, bool surface, const std::string& top) const {
        if (std::llabs(at.x) + radius > m_place.extent_x_mm ||
            std::llabs(at.z) + radius > m_place.extent_z_mm)
            return false;
        const auto& lim = m_cat.limits;
        if (!surface) {
            for (const auto& line : m_place.lines) {
                // The nearest point is rounded to a millimetre, so keep two millimetres in hand.
                const std::int64_t need =
                    line.width_mm / 2 + lim.line_edge_mm + radius + kRoundingMarginMm;
                if (DistSqToLine(at, line) < Sq(need))
                    return false;
            }
            for (const auto& spot : m_place.spots) {
                if (spot.kind != SpotKind::Door)
                    continue;
                if (DistSq(at, {spot.x_mm, spot.z_mm}) < Sq(lim.door_clearance_mm + radius))
                    return false;
            }
            for (const auto& calm : m_place.calm) {
                if (DistSq(at, {calm.x_mm, calm.z_mm}) < Sq(calm.radius_mm + radius))
                    return false;
            }
        }
        for (const auto& other : m_occupied) {
            if (other.surface != surface || (surface && other.spot != top))
                continue;
            if (DistSq(at, other.at) < Sq(other.radius + radius + lim.thing_gap_mm))
                return false;
        }
        return true;
    }

    // Lowest and highest ground under a footprint: the centre and eight points on its edge, on
    // the axes and on the diagonals (707 / 1000 is the cosine of 45 degrees). A slope that runs
    // across a diagonal is seen, and a quarter turn maps the probes onto themselves.
    void GroundSpan(Local at, int radius, std::int64_t& low, std::int64_t& high) const {
        const std::int64_t d = (static_cast<std::int64_t>(radius) * 707) / 1000;
        const Local probes[] = {at,
                                {at.x + radius, at.z},
                                {at.x - radius, at.z},
                                {at.x, at.z + radius},
                                {at.x, at.z - radius},
                                {at.x + d, at.z + d},
                                {at.x + d, at.z - d},
                                {at.x - d, at.z + d},
                                {at.x - d, at.z - d}};
        low = high = GroundAt(at);
        for (const auto& p : probes) {
            const std::int64_t g = GroundAt(p);
            low = std::min(low, g);
            high = std::max(high, g);
        }
    }

    // Fills the placement fields common to every thing. False when the ground refuses it.
    [[nodiscard]] bool
    Settle(PlacedThing& thing, Local at, const TableEntry& entry, const Spot* top) const {
        const Local w = ToWorld(at);
        thing.x_mm = w.x;
        thing.z_mm = w.z;
        thing.radius_mm = entry.radius_mm;
        thing.height_mm = entry.height_mm;
        thing.sink_mm = entry.sink_mm >= 0 ? entry.sink_mm : m_cat.limits.sink_default_mm;
        if (top) {
            const std::int64_t base = GroundAt({top->x_mm, top->z_mm});
            thing.on_surface = true;
            thing.support_y_mm = base + top->surface_mm;
            thing.y_mm = thing.support_y_mm;
            thing.ground_min_mm = thing.ground_max_mm = base;
            return true;
        }
        std::int64_t low = 0, high = 0;
        GroundSpan(at, entry.radius_mm, low, high);
        if (high - low > thing.sink_mm)
            return false;
        // An item lies on the ground under its centre, like any item that is dropped, and the
        // span check above keeps its footprint within the sink allowance of that. Everything
        // else stands on the lowest ground of its footprint.
        const std::int64_t stand = entry.kind == ThingKind::Item ? GroundAt(at) : low;
        thing.support_y_mm = stand;
        thing.y_mm = stand;
        thing.ground_min_mm = low;
        thing.ground_max_mm = high;
        return true;
    }

    void
    Fill(PlacedThing& thing, const TableEntry& entry, std::uint64_t slot, std::uint64_t group_key) {
        // The id names the seed, the site and the slot, so two sites of one place never share one.
        std::uint64_t id = DeterministicRng::mix(m_seed ^ m_place_key);
        id = DeterministicRng::mix(id ^ static_cast<std::uint64_t>(m_site.x_mm));
        id = DeterministicRng::mix(id ^ static_cast<std::uint64_t>(m_site.z_mm));
        id = DeterministicRng::mix(id ^ static_cast<std::uint64_t>(m_site.quarter_turns));
        thing.id = DeterministicRng::mix(id ^ DeterministicRng::mix(group_key ^ slot));
        thing.kind = entry.kind;
        thing.entry = entry.id;
        thing.layer = entry.layer;
        thing.is_small = entry.is_small;
        thing.placeholder = entry.placeholder;
        switch (entry.kind) {
            case ThingKind::Item:
                thing.ref = entry.item;
                break;
            case ThingKind::Kit:
                thing.ref = entry.part;
                thing.bundle = entry.bundle;
                break;
            case ThingKind::Plant:
                thing.ref = entry.plant;
                break;
        }
    }

    static void StyleSmall(PlacedThing& thing, DeterministicRng& rng) {
        thing.yaw_deg = static_cast<int>(Draw(rng, 0, 359));
        thing.scale_permille = static_cast<int>(Draw(rng, 900, 1100));
        switch (thing.layer) {
            case Layer::Past:
                thing.age = static_cast<int>(Draw(rng, 160, 255));
                thing.damage = static_cast<int>(Draw(rng, 60, 200));
                break;
            case Layer::Recent:
                thing.age = static_cast<int>(Draw(rng, 60, 160));
                thing.damage = static_cast<int>(Draw(rng, 0, 80));
                break;
            case Layer::Now:
                thing.age = static_cast<int>(Draw(rng, 0, 80));
                break;
        }
    }

    // Places `count` things of a table around a centre. Shared by spots and hidden spots.
    int PlaceAround(const std::string& group_id,
                    const std::string& spot_id,
                    const Spot* top,
                    Local centre,
                    int ring_min,
                    int ring_max,
                    int count,
                    const std::vector<const TableEntry*>& candidates,
                    bool first_is_item,
                    bool hidden) {
        const std::uint64_t group_key = HashName(group_id);
        std::set<std::string> used;
        int placed = 0;
        for (int slot = 0; slot < count; ++slot) {
            DeterministicRng rng =
                Stream(m_seed, m_place_key, group_key, static_cast<std::uint64_t>(slot));
            // When the ground refuses every position for one pick (a wide thing on a slope), the
            // slot tries another pick from the same stream, so the count holds where it can.
            bool done = false;
            for (int pick = 0; pick < kPicksPerSlot && !done; ++pick) {
                const TableEntry* entry = Pick(rng, candidates, used, first_is_item && slot == 0);
                if (!entry)
                    break;
                for (int attempt = 0; attempt < kPositionAttempts; ++attempt) {
                    const Local at{centre.x + Draw(rng, -ring_max, ring_max),
                                   centre.z + Draw(rng, -ring_max, ring_max)};
                    const std::int64_t d2 = DistSq(at, centre);
                    if (d2 < Sq(ring_min) || d2 > Sq(ring_max))
                        continue;
                    if (!Clear(at, entry->radius_mm, top != nullptr, spot_id))
                        continue;
                    PlacedThing thing;
                    if (!Settle(thing, at, *entry, top))
                        continue;
                    Fill(thing, *entry, static_cast<std::uint64_t>(slot), group_key);
                    thing.group = group_id;
                    thing.spot = spot_id;
                    thing.hidden = hidden;
                    StyleSmall(thing, rng);
                    thing.yaw_deg = (thing.yaw_deg + 90 * m_site.quarter_turns) % 360;
                    m_occupied.push_back({at, entry->radius_mm, top != nullptr, spot_id});
                    m_out.things.push_back(std::move(thing));
                    used.insert(entry->id);
                    ++placed;
                    done = true;
                    break;
                }
            }
        }
        return placed;
    }

    void RunSpotGroup(const Spot& spot, const Group& group) {
        DeterministicRng rng = Stream(m_seed, m_place_key, HashName(group.id), 0xC0FFEEull);
        const int count = static_cast<int>(Draw(rng, group.min, group.max));
        const auto candidates = Candidates(group.tags, group.layers, group.on_surface, false);
        const int placed = PlaceAround(group.id,
                                       spot.id,
                                       group.on_surface ? &spot : nullptr,
                                       {spot.x_mm, spot.z_mm},
                                       group.ring_min_mm,
                                       group.ring_max_mm,
                                       count,
                                       candidates,
                                       false,
                                       false);
        m_out.groups.push_back({group.id, placed, group.min, group.max});
    }

    void RunHidden(const Hidden& hidden) {
        DeterministicRng rng = Stream(m_seed, m_place_key, HashName(hidden.id), 0xC0FFEEull);
        const int count = static_cast<int>(Draw(rng, hidden.min, hidden.max));
        const auto candidates = Candidates(hidden.tags, {}, false, false);
        const bool any_item =
            std::any_of(candidates.begin(), candidates.end(), [](const TableEntry* e) {
                return e->kind == ThingKind::Item;
            });
        const int placed = PlaceAround(hidden.id,
                                       hidden.id,
                                       nullptr,
                                       {hidden.x_mm, hidden.z_mm},
                                       0,
                                       hidden.radius_mm,
                                       count,
                                       candidates,
                                       any_item,
                                       true);
        m_out.groups.push_back({hidden.id, placed, hidden.min, hidden.max});
    }

    // The state a reaction gives a plant at a position; None when no reaction reaches it.
    [[nodiscard]] Reaction
    ReactionAt(Local at, const PlantGroup& group, DeterministicRng& rng) const {
        for (const auto& reaction : group.reactions) {
            std::int64_t d2 = -1;
            for (const auto& spot : m_place.spots) {
                if (spot.id == reaction.near_id)
                    d2 = DistSq(at, {spot.x_mm, spot.z_mm});
            }
            for (const auto& line : m_place.lines) {
                if (line.id == reaction.near_id)
                    d2 = DistSqToLine(at, line);
            }
            // Each reaction draws once until one applies; the first that reaches the plant wins
            // and later ones draw nothing.
            const bool lucky = Draw(rng, 1, 1000) <= reaction.permille;
            if (d2 >= 0 && d2 <= Sq(reaction.radius_mm) && lucky)
                return reaction.kind;
        }
        return Reaction::None;
    }

    void RunPlants(const PlantGroup& group) {
        const std::uint64_t group_key = HashName(group.id);
        DeterministicRng rng = Stream(m_seed, m_place_key, group_key, 0xC0FFEEull);
        const int count = static_cast<int>(Draw(rng, group.min, group.max));
        const auto all = Candidates({}, {}, false, true);
        std::vector<const TableEntry*> kinds;
        for (const auto& name : group.kinds) {
            const auto it = std::find_if(
                all.begin(), all.end(), [&](const TableEntry* e) { return e->plant == name; });
            if (it != all.end())
                kinds.push_back(*it);
        }
        // Kinds in a shuffled order, so the first plants are all different kinds.
        for (std::size_t i = kinds.size(); i > 1; --i)
            std::swap(
                kinds[i - 1],
                kinds[static_cast<std::size_t>(Draw(rng, 0, static_cast<std::int64_t>(i) - 1))]);
        int placed = 0;
        for (int slot = 0; slot < count && !kinds.empty(); ++slot) {
            DeterministicRng draw =
                Stream(m_seed, m_place_key, group_key, static_cast<std::uint64_t>(slot));
            bool done = false;
            // Kinds in rotation; when the ground or the neighbours leave no room for one kind,
            // the next kind of the group gets the slot.
            for (std::size_t offset = 0; offset < kinds.size() && !done; ++offset) {
                const TableEntry& entry =
                    *kinds[(static_cast<std::size_t>(slot) + offset) % kinds.size()];
                for (int attempt = 0; attempt < kPositionAttempts && !done; ++attempt) {
                    const Local at{group.x_mm + Draw(draw, -group.radius_mm, group.radius_mm),
                                   group.z_mm + Draw(draw, -group.radius_mm, group.radius_mm)};
                    if (DistSq(at, {group.x_mm, group.z_mm}) > Sq(group.radius_mm) ||
                        !Clear(at, entry.radius_mm, false, group.id))
                        continue;
                    PlacedThing plant;
                    if (!Settle(plant, at, entry, nullptr))
                        continue;
                    Fill(plant, entry, static_cast<std::uint64_t>(slot), group_key);
                    plant.group = group.id;
                    plant.spot = group.id;
                    plant.state = ReactionAt(at, group, draw);
                    bool fresh = false;
                    for (int variant = 0; variant < kSignatureAttempts && !fresh; ++variant) {
                        plant.age = static_cast<int>(Draw(draw, 0, 255));
                        plant.scale_permille = static_cast<int>(Draw(draw, 700, 1300));
                        plant.lean_deg = static_cast<int>(Draw(draw, -12, 12));
                        plant.damage = static_cast<int>(Draw(draw, 0, 255));
                        Shape(plant, draw);
                        fresh = m_signatures.insert(SignatureOf(plant, m_cat.limits)).second;
                    }
                    if (!fresh)
                        continue; // no unused look was found here; try another spot
                    plant.yaw_deg =
                        static_cast<int>((Draw(draw, 0, 359) + 90 * m_site.quarter_turns) % 360);
                    m_occupied.push_back({at, entry.radius_mm, false, {}});
                    m_out.things.push_back(std::move(plant));
                    ++placed;
                    done = true;
                }
            }
        }
        m_out.groups.push_back({group.id, placed, group.min, group.max});
    }

    // What a reaction does to the look of a plant.
    static void Shape(PlacedThing& plant, DeterministicRng& rng) {
        switch (plant.state) {
            case Reaction::Trampled:
                plant.lean_deg = static_cast<int>(Draw(rng, 0, 1) == 0 ? Draw(rng, -45, -25)
                                                                       : Draw(rng, 25, 45));
                plant.scale_permille = static_cast<int>(Draw(rng, 500, 800));
                break;
            case Reaction::Cut:
                plant.scale_permille = static_cast<int>(Draw(rng, 250, 500));
                break;
            case Reaction::Harvested:
                plant.damage = std::max(plant.damage, 100);
                break;
            case Reaction::Climbing:
                plant.lean_deg = std::clamp(plant.lean_deg, -6, 6);
                break;
            case Reaction::Drying:
            case Reaction::None:
                break;
        }
    }

    void RunWear(const Wear& wear) {
        DeterministicRng rng = Stream(m_seed, m_place_key, HashName(wear.id), 0xBEA2ull);
        const Line* line = nullptr;
        Local centre{};
        int jitter = wear.radius_mm / 2;
        for (const auto& l : m_place.lines) {
            if (l.id == wear.at)
                line = &l;
        }
        for (const auto& s : m_place.spots) {
            if (s.id == wear.at)
                centre = {s.x_mm, s.z_mm};
        }
        for (const auto& c : m_place.calm) {
            if (c.id == wear.at)
                centre = {c.x_mm, c.z_mm};
        }
        std::int64_t total = 0;
        if (line) {
            for (std::size_t i = 0; i + 1 < line->points.size(); ++i) {
                total += std::llabs(line->points[i + 1].x_mm - line->points[i].x_mm) +
                         std::llabs(line->points[i + 1].z_mm - line->points[i].z_mm);
            }
            jitter = line->width_mm / 6;
        }
        for (int i = 0; i < wear.count; ++i) {
            Local at = centre;
            if (line) {
                // Along the line by Manhattan length, a fixed integer rule.
                std::int64_t along = total * (2 * i + 1) / (2 * wear.count);
                for (std::size_t s = 0; s + 1 < line->points.size(); ++s) {
                    const Point a = line->points[s], b = line->points[s + 1];
                    const std::int64_t len =
                        std::llabs(b.x_mm - a.x_mm) + std::llabs(b.z_mm - a.z_mm);
                    if (along <= len || s + 2 == line->points.size()) {
                        const std::int64_t t = len == 0 ? 0 : std::min(along, len);
                        at = {a.x_mm + (len == 0 ? 0 : (b.x_mm - a.x_mm) * t / len),
                              a.z_mm + (len == 0 ? 0 : (b.z_mm - a.z_mm) * t / len)};
                        break;
                    }
                    along -= len;
                }
            }
            at.x += Draw(rng, -jitter, jitter);
            at.z += Draw(rng, -jitter, jitter);
            const int spread = std::max(1, wear.strength / 5);
            const Local w = ToWorld(at);
            m_out.wear.push_back(
                {wear.id,
                 wear.kind,
                 w.x,
                 w.z,
                 wear.radius_mm,
                 std::clamp(wear.strength + static_cast<int>(Draw(rng, -spread, spread)), 1, 255)});
        }
    }

    const Catalogue& m_cat;
    const Place& m_place;
    std::uint64_t m_seed;
    PlaceSite m_site;
    const GroundQuery& m_ground;
    std::uint64_t m_place_key;
    Arrangement m_out;
    std::vector<Occupied> m_occupied;
    std::set<PlantSignature> m_signatures;
};

} // namespace

std::uint64_t HashName(std::string_view name) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const char c : name)
        hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return DeterministicRng::mix(hash);
}

PlantSignature SignatureOf(const PlacedThing& plant, const Limits& limits) {
    return {plant.ref,
            plant.age / limits.age_bucket,
            plant.scale_permille / limits.scale_bucket_permille,
            FloorDiv(plant.lean_deg, limits.lean_bucket_deg),
            plant.state};
}

Arrangement Arrange(const Catalogue& catalogue,
                    const Place& place,
                    std::uint64_t world_seed,
                    const PlaceSite& site,
                    const GroundQuery& ground,
                    const std::set<std::uint64_t>& taken) {
    return Arranger(catalogue, place, world_seed, site, ground).Run(taken);
}

std::string ToJson(const Arrangement& arrangement) {
    using Json = nlohmann::json;
    std::string out = "{\"schema\": \"luminumbra.place-arrangement.v1\", \"place\": " +
                      Json(arrangement.place).dump() +
                      ", \"seed\": " + std::to_string(arrangement.seed) + ", \"site\": " +
                      Json{{"x_mm", arrangement.site.x_mm},
                           {"z_mm", arrangement.site.z_mm},
                           {"quarter_turns", arrangement.site.quarter_turns}}
                          .dump() +
                      ",\n\"things\": [\n";
    for (std::size_t i = 0; i < arrangement.things.size(); ++i) {
        const auto& t = arrangement.things[i];
        const Json j = {{"id", t.id},
                        {"group", t.group},
                        {"spot", t.spot},
                        {"kind", Name(t.kind)},
                        {"entry", t.entry},
                        {"ref", t.ref},
                        {"bundle", t.bundle},
                        {"layer", Name(t.layer)},
                        {"x_mm", t.x_mm},
                        {"y_mm", t.y_mm},
                        {"z_mm", t.z_mm},
                        {"yaw_deg", t.yaw_deg},
                        {"scale_permille", t.scale_permille},
                        {"radius_mm", t.radius_mm},
                        {"height_mm", t.height_mm},
                        {"small", t.is_small},
                        {"hidden", t.hidden},
                        {"support", t.on_surface ? "surface" : "ground"},
                        {"support_y_mm", t.support_y_mm},
                        {"ground_min_mm", t.ground_min_mm},
                        {"ground_max_mm", t.ground_max_mm},
                        {"sink_mm", t.sink_mm},
                        {"age", t.age},
                        {"damage", t.damage},
                        {"lean_deg", t.lean_deg},
                        {"state", Name(t.state)},
                        {"placeholder", t.placeholder}};
        out += j.dump();
        out += i + 1 < arrangement.things.size() ? ",\n" : "\n";
    }
    out += "],\n\"groups\": [\n";
    for (std::size_t i = 0; i < arrangement.groups.size(); ++i) {
        const auto& g = arrangement.groups[i];
        out += Json{{"id", g.id}, {"placed", g.placed}, {"min", g.min}, {"max", g.max}}.dump();
        out += i + 1 < arrangement.groups.size() ? ",\n" : "\n";
    }
    out += "],\n\"wear\": [\n";
    for (std::size_t i = 0; i < arrangement.wear.size(); ++i) {
        const auto& w = arrangement.wear[i];
        out += Json{{"source", w.source},
                    {"kind", Name(w.kind)},
                    {"x_mm", w.x_mm},
                    {"z_mm", w.z_mm},
                    {"radius_mm", w.radius_mm},
                    {"strength", w.strength}}
                   .dump();
        out += i + 1 < arrangement.wear.size() ? ",\n" : "\n";
    }
    out += "]}\n";
    return out;
}

} // namespace luminumbra::world::places
