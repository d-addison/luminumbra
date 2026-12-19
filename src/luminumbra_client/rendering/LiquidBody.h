#pragma once

#include "LiquidObservation.h"
#include <array>
#include <optional>
#include <set>
#include <vector>

namespace Luminumbra::Rendering::Liquid {

// XZ are signed lattice coordinates. All tiles in a survey use one pitch.
// Face loops share integer corner keys, including the split points on a
// vertical edge where a third or fourth column changes bed or surface.
struct Vertex {
    Cell corner;
    std::int64_t y;
    auto operator<=>(const Vertex&) const = default;
};
enum class Role {
    Surface,
    Bed,
    Bank,
    Step,
    Cap
};
struct Face {
    Cell owner;
    Role role;
    std::vector<Vertex> loop;
};
struct Body {
    Grid columns;
    std::map<Cell, Cell> component;
    std::vector<Face> faces;
    std::vector<glm::vec3> banks;
    double pitch = 1;
    std::optional<glm::vec3> nearest_bank(glm::vec3 listener, float radius) const {
        std::optional<glm::vec3> nearest;
        float best = radius * radius;
        for (const auto& bank : banks) {
            const auto delta = bank - listener;
            const float d2 = glm::dot(delta, delta);
            if (d2 < best) {
                nearest = bank;
                best = d2;
            }
        }
        return nearest;
    }
    // Bed, banks buried in terrain and artificial survey caps are query-only.
    template<class Draw>
    void exposed(Draw draw) const {
        for (const auto& face : faces)
            if (face.role == Role::Surface || face.role == Role::Step)
                draw(face, columns.at(face.owner));
    }
};
inline constexpr auto offsets = std::to_array<Cell>({{-1, 0}, {0, 1}, {1, 0}, {0, -1}});
inline Cell Add(Cell a, Cell b) {
    return {a.x + b.x, a.z + b.z};
}

inline Body Build(Grid grid, double pitch) {
    if (grid.empty() || !(pitch > 0) || !std::isfinite(pitch))
        throw std::invalid_argument("empty liquid survey or invalid pitch");
    Body out;
    out.pitch = pitch;
    out.columns = std::move(grid);
    const auto wet = [&](Cell c) -> const Column* {
        const auto i = out.columns.find(c);
        return i != out.columns.end() && i->second.depth() > 0 ? &i->second : nullptr;
    };
    // Flood in key order. The least cell is stable across tile input order.
    for (const auto& [c, column] : out.columns) {
        if (!wet(c) || out.component.contains(c))
            continue;
        std::vector<Cell> queue{c};
        out.component.emplace(c, c);
        for (std::size_t i = 0; i < queue.size(); ++i) {
            const auto& current = out.columns.at(queue[i]);
            for (const auto d : offsets) {
                const Cell n = Add(queue[i], d);
                const auto* other = wet(n);
                if (other && other->bed < current.level && current.bed < other->level &&
                    out.component.emplace(n, c).second)
                    queue.push_back(n);
            }
        }
    }
    const auto vertical =
        [&](std::vector<Vertex>& loop, Cell corner, std::int64_t a, std::int64_t b) {
            std::set<std::int64_t> heights{a, b};
            for (int dx : {-1, 0})
                for (int dz : {-1, 0})
                    if (const auto col = out.columns.find(Add(corner, {dx, dz}));
                        col != out.columns.end())
                        for (auto y :
                             {col->second.bed, std::max(col->second.bed, col->second.level)})
                            if (y > std::min(a, b) && y < std::max(a, b))
                                heights.insert(y);
            if (a < b)
                for (auto y : heights)
                    loop.push_back({corner, y});
            else
                for (auto i = heights.rbegin(); i != heights.rend(); ++i)
                    loop.push_back({corner, *i});
        };
    for (const auto& [c, col] : out.columns) {
        if (!wet(c))
            continue;
        const auto corners =
            std::to_array<Cell>({c, Add(c, {0, 1}), Add(c, {1, 1}), Add(c, {1, 0})});
        Face top{c, Role::Surface, {}}, bottom{c, Role::Bed, {}};
        for (auto vertex : corners) {
            top.loop.push_back({vertex, col.level});
            bottom.loop.push_back({vertex, col.bed});
        }
        std::ranges::reverse(bottom.loop);
        out.faces.push_back(std::move(top));
        out.faces.push_back(std::move(bottom));
        for (std::size_t i = 0; i < 4; ++i) {
            const Cell a = corners[i], b = corners[(i + 1) % 4];
            const auto side = [&](auto lo, auto hi, Role role) {
                if (lo >= hi)
                    return;
                Face face{c, role, {}};
                vertical(face.loop, b, lo, hi);
                vertical(face.loop, a, hi, lo);
                out.faces.push_back(std::move(face));
            };
            const Cell n = Add(c, offsets[i]);
            if (const auto* adjacent = wet(n)) {
                // Subtract the neighbour's interval rather than emitting an internal wall.
                side(col.bed, std::min(col.level, adjacent->bed), Role::Bank);
                side(std::max(col.bed, adjacent->level), col.level, Role::Step);
            } else if (const auto dry = out.columns.find(n); dry != out.columns.end()) {
                const auto divide = std::clamp(dry->second.bed, col.bed, col.level);
                side(col.bed, divide, Role::Bank);
                side(divide, col.level, Role::Step);
                // Survey coordinates denote cell centres. The bank is the
                // midpoint of the wet and dry sample positions.
                out.banks.emplace_back((c.x * .5 + n.x * .5) * pitch,
                                       static_cast<double>(col.level) * .001,
                                       (c.z * .5 + n.z * .5) * pitch);
            } else {
                side(col.bed, col.level, Role::Cap);
            }
        }
    }
    return out;
}

// Compute signed volume by integrating y over the oriented horizontal faces.
// Vertical walls have zero projected area. Refuse holes even if their omission
// would leave this integral unchanged.
inline double Validate(const Body& body, const Grid& reference) {
    if (body.faces.empty() || reference.size() != body.columns.size())
        throw std::invalid_argument("missing liquid observations");
    double expected = 0;
    for (const auto& [cell, ref] : reference) {
        const auto& col = body.columns.at(cell);
        if (col.source != ref.source || col.identity != ref.identity || col.bed != ref.bed ||
            std::abs(col.level - ref.level) > 1)
            throw std::invalid_argument("liquid level or source");
        if (!std::isfinite(col.flow.x) || !std::isfinite(col.flow.y) ||
            glm::length(col.flow - ref.flow) > 1e-5f)
            throw std::invalid_argument("liquid flow");
        expected += static_cast<double>(col.depth());
    }
    struct Uses {
        int forward = 0, backward = 0;
    };
    // A checkerboard at a corner has two disjoint wet sectors. They may
    // join elsewhere in the same body. Keep their coincident vertical edges
    // separate, just as we would for two disconnected islands.
    std::map<std::tuple<Cell, Vertex, Vertex, Cell>, Uses> edges;
    double volume = 0;
    for (const auto& face : body.faces) {
        if (face.loop.size() < 3)
            throw std::invalid_argument("degenerate liquid face");
        for (std::size_t i = 0; i < face.loop.size(); ++i) {
            const auto& a = face.loop[i];
            const auto& b = face.loop[(i + 1) % face.loop.size()];
            if (a == b)
                throw std::invalid_argument("degenerate liquid edge");
            Cell sector = std::min(a.corner, b.corner);
            if (a.corner == b.corner) {
                const auto covers = [&](Cell key) {
                    const auto column = body.columns.find(key);
                    return column != body.columns.end() &&
                           column->second.bed <= std::min(a.y, b.y) &&
                           column->second.level >= std::max(a.y, b.y);
                };
                const Cell acrossX = Add(face.owner, {a.corner.x == face.owner.x ? -1 : 1, 0});
                const Cell acrossZ = Add(face.owner, {0, a.corner.z == face.owner.z ? -1 : 1});
                if (!covers(acrossX) && !covers(acrossZ))
                    sector = face.owner;
            } else {
                // Two intervals that only touch at an endpoint do not
                // communicate, even if joined around the back of this edge.
                const Cell across{a.corner.x + b.corner.x - face.owner.x - 1,
                                  a.corner.z + b.corner.z - face.owner.z - 1};
                const auto n = body.columns.find(across);
                const auto& own = body.columns.at(face.owner);
                if (n != body.columns.end() && n->second.depth() > 0 &&
                    (n->second.bed == own.level || n->second.level == own.bed))
                    sector = face.owner;
            }
            auto& e =
                edges[{body.component.at(face.owner), std::min(a, b), std::max(a, b), sector}];
            if (a < b)
                ++e.forward;
            else
                ++e.backward;
            if (face.role == Role::Surface || face.role == Role::Bed)
                volume += static_cast<double>(a.y) * (a.corner.x - face.owner.x) *
                          (a.corner.z - b.corner.z);
        }
    }
    for (const auto& [edge, uses] : edges) {
        if (uses.forward != 1 || uses.backward != 1) {
            const auto& a = std::get<1>(edge);
            throw std::invalid_argument("open liquid edge at " + std::to_string(a.corner.x) + "," +
                                        std::to_string(a.corner.z) + " y_mm " +
                                        std::to_string(a.y));
        }
    }
    if (!(volume > 0 && volume == expected))
        throw std::invalid_argument("liquid signed volume");
    return volume * body.pitch * body.pitch * .001;
}

// Keep a single listening tile. Live depth can change without a new edit
// epoch, so compare the copied columns before deciding to reuse its banks.
inline std::optional<glm::vec3>
Listen(const WorldSampler& world, glm::vec3 listener, std::shared_ptr<const Body>& previous) {
    constexpr int spacing = 8;
    const int x = static_cast<int>(std::round(listener.x / spacing));
    const int z = static_cast<int>(std::round(listener.z / spacing));
    Grid samples;
    for (int dz = -2; dz <= 2; ++dz)
        for (int dx = -2; dx <= 2; ++dx) {
            const Cell key{x + dx, z + dz};
            samples.emplace(key,
                            Observe(world,
                                    static_cast<float>(key.x * spacing),
                                    static_cast<float>(key.z * spacing),
                                    world.water_seed_terrain_generation()));
        }
    if (!previous || previous->columns != samples)
        previous = std::make_shared<const Body>(Build(std::move(samples), spacing));
    return previous->nearest_bank(listener, 14);
}

class TileCache {
    struct Stamp {
        std::uint64_t terrain, water;
        bool operator==(const Stamp&) const = default;
    };
    std::map<Cell, Stamp> dirty, ready;
    std::map<Cell, Body> tiles;
    double pitch;

public:
    explicit TileCache(double spacing)
        : pitch(spacing) {}
    void invalidate(Cell tile, std::uint64_t terrain, std::uint64_t water) {
        const Stamp stamp{terrain, water};
        if (!ready.contains(tile) || ready.at(tile) != stamp)
            dirty[tile] = stamp;
        else
            dirty.erase(tile);
    }
    template<class Sample>
    std::size_t update(Sample sample) {
        std::size_t rebuilt = 0;
        while (rebuilt < 2 && !dirty.empty()) {
            const auto [tile, stamp] = *dirty.begin();
            tiles[tile] = Build(sample(tile), pitch);
            ready[tile] = stamp;
            dirty.erase(tile);
            ++rebuilt;
        }
        return rebuilt;
    }
    // Independent offline seam audit. The frame consumer reads cached tiles.
    const Body* current(Cell tile) const {
        const auto i = tiles.find(tile);
        return dirty.contains(tile) || i == tiles.end() ? nullptr : &i->second;
    }
    Body survey() const {
        if (!dirty.empty())
            throw std::invalid_argument("stale liquid tile");
        Grid stitched;
        for (const auto& [tile, image] : tiles)
            for (const auto& [key, col] : image.columns) {
                const auto [it, inserted] = stitched.emplace(key, col);
                if (!inserted && (it->second.bed != col.bed || it->second.level != col.level ||
                                  it->second.flow != col.flow))
                    throw std::invalid_argument("liquid seam");
            }
        return Build(std::move(stitched), pitch);
    }
};
} // namespace Luminumbra::Rendering::Liquid
