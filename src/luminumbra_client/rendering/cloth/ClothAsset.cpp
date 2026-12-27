#include "ClothAsset.h"

#include "luminumbra_common/core/CaptureContentPaths.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

#include <glm/geometric.hpp>
#include <nlohmann/json.hpp>

namespace Luminumbra::Rendering::Cloth {
namespace {
using Json = nlohmann::json;
constexpr std::size_t kMaxBytes = 8 * 1024 * 1024;
constexpr std::size_t kMaxPoints = 8192;
constexpr std::size_t kMaxBindings = 65536;
constexpr std::size_t kMaxCapsules = 32;
constexpr std::size_t kMaxLevels = 8;

void Require(bool ok, const char* reason) {
    if (!ok)
        throw std::invalid_argument(reason);
}

bool Within(float value, float limit) {
    return value >= 0 && value <= limit;
}

bool ValidVector(glm::vec3 v) {
    return std::abs(v.x) <= 1000 && std::abs(v.y) <= 1000 && std::abs(v.z) <= 1000;
}

bool ValidJoint(std::string_view name) {
    return !name.empty() && name.size() <= 127 && name.front() != ' ' && name.back() != ' ' &&
           std::ranges::all_of(name, [](char c) { return c >= ' ' && c <= '~'; });
}

void CheckCounts(const Pattern& p) {
    Require(p.version == 1, "unsupported cloth version");
    Require(p.vertices && p.vertices <= 1'000'000, "invalid render vertex count");
    Require(p.points.size() >= 3 && p.points.size() <= kMaxPoints, "invalid cage point count");
    Require(!p.edges.empty() && p.edges.size() <= 4 * kMaxPoints, "invalid edge count");
    Require(p.shears.size() <= 2 * kMaxPoints, "too many shear edges");
    Require(p.tethers.size() <= kMaxPoints, "too many tethers");
    Require(p.bends.size() <= 2 * kMaxPoints, "too many bends");
    Require(!p.triangles.empty() && p.triangles.size() <= 2 * kMaxPoints, "invalid face count");
    Require(p.pins.size() <= p.points.size(), "too many pins");
    Require(!p.bindings.empty() &&
                p.bindings.size() <= std::min<std::size_t>(p.vertices, kMaxBindings),
            "invalid binding count");
    Require(p.capsules.size() <= kMaxCapsules, "too many capsules");
    Require(!p.levels.empty() && p.levels.size() <= kMaxLevels, "invalid level count");
}

void CheckParameters(const Pattern& p) {
    const auto& m = p.material;
    Require(m.weight >= 0.001f && m.weight <= 1000, "invalid material weight");
    Require(Within(m.stretch, 1) && Within(m.shear, 1) && Within(m.bend, 1) &&
                Within(m.compression, 1),
            "invalid material compliance");
    Require(Within(m.damping, 1000) && Within(m.air_drag, 1000) && Within(m.wetness_factor, 100) &&
                Within(m.recovery, 1000) && Within(m.friction, 1),
            "invalid damping, drag, wetness, recovery or friction");
    Require(p.teleport > 0 && p.teleport <= 1000 && Within(p.inertia, 1) &&
                Within(p.strain_limit, 1),
            "invalid teleport, inertia or strain limit");
    float previous = 0;
    for (const auto& level : p.levels) {
        Require(level.distance > previous && level.distance <= 100000 && level.substeps >= 1 &&
                    level.substeps <= 8 && level.strain_passes <= 8,
                "levels need increasing distances, 1..8 substeps and 0..8 strain passes");
        previous = level.distance;
    }
    for (const auto& c : p.capsules) {
        Require(ValidJoint(c.joint_a) && ValidJoint(c.joint_b), "invalid capsule joint name");
        Require(ValidVector(c.a) && ValidVector(c.b) && c.radius > 0 && c.radius <= 100,
                "invalid capsule endpoint or radius");
    }
}

void CheckGeometry(const Pattern& p) {
    const auto count = p.points.size();
    for (const auto& v : p.points) {
        Require(ValidVector(v.rest) && Within(v.excursion, 100) && v.vertex < p.vertices,
                "invalid point position, excursion or source vertex");
    }
    std::set<std::uint32_t> pinned, bound;
    for (const auto& pin : p.pins) {
        Require(pin.point < count && pinned.insert(pin.point).second, "invalid or duplicate pin");
        Require(pin.weight > 0 && pin.weight <= 1, "invalid pin weight");
    }
    for (const auto& binding : p.bindings) {
        Require(binding.vertex < p.vertices && bound.insert(binding.vertex).second,
                "invalid or duplicate bound vertex");
        for (const auto i : binding.points)
            Require(i < count, "binding references missing cage point");
        const auto w = binding.weights;
        Require(Within(w.x, 1) && Within(w.y, 1) && Within(w.z, 1) &&
                    std::abs(w.x + w.y + w.z - 1) <= 1e-5f,
                "binding weights must be nonnegative and sum to one");
    }
    const auto distinct = [count](Triple t) {
        const auto [a, b, c] = t;
        return a < count && b < count && c < count && a != b && b != c && c != a;
    };
    for (const auto& bend : p.bends)
        Require(distinct(bend), "invalid bend indices");
    for (const auto& face : p.triangles) {
        Require(distinct(face), "invalid triangle indices");
        const auto [a, b, c] = face;
        const auto normal =
            glm::cross(p.points[b].rest - p.points[a].rest, p.points[c].rest - p.points[a].rest);
        Require(glm::dot(normal, normal) > 1e-20f, "degenerate cage triangle");
    }
}

// Keep consecutive writes independent so the CPU can overlap distance calculations.
// Stable greedy colouring is done once, with a serial tail for high-valence graphs.
template<typename T>
void Schedule(std::vector<T>& links, std::size_t count) {
    if (links.empty())
        return;
    using Mask = std::uint32_t;
    constexpr int colors = std::numeric_limits<Mask>::digits;
    std::array<std::vector<T>, colors + 1> batches;
    std::vector<Mask> used(count);
    for (const auto& link : links) {
        Mask unavailable = used[link.a] | used[link.b];
        if constexpr (requires { link.c; })
            unavailable |= used[link.c];
        const auto color = std::countr_one(unavailable);
        batches[color].push_back(link);
        if (color == colors)
            continue;
        const Mask bit = Mask{1} << color;
        used[link.a] |= bit;
        used[link.b] |= bit;
        if constexpr (requires { link.c; })
            used[link.c] |= bit;
    }
    auto next = links.begin();
    for (const auto& batch : batches)
        next = std::copy(batch.begin(), batch.end(), next);
}

std::uint32_t Index(const Json& value) {
    Require(value.is_number_unsigned() &&
                value.get<std::uint64_t>() <= std::numeric_limits<std::uint32_t>::max(),
            "expected unsigned 32-bit integer");
    return value.get<std::uint32_t>();
}

float Scalar(const Json& value) {
    Require(value.is_number(), "expected number");
    const auto number = value.get<double>();
    Require(std::isfinite(number) && std::abs(number) <= 100000, "invalid scalar magnitude");
    const float result = static_cast<float>(number);
    Require(number == 0 || result != 0, "scalar underflow");
    return result;
}

glm::vec3 Vector(const Json& row, std::size_t start) {
    return {Scalar(row.at(start)), Scalar(row.at(start + 1)), Scalar(row.at(start + 2))};
}

template<typename T, typename Read>
void Rows(const Json& root,
          const char* key,
          std::size_t limit,
          std::size_t width,
          std::vector<T>& out,
          Read read) {
    const auto& rows = root.at(key);
    if (!rows.is_array() || rows.size() > limit)
        throw std::invalid_argument(std::string(key) + " array missing or too large");
    out.reserve(rows.size());
    for (const auto& row : rows) {
        if (!row.is_array() || row.size() != width)
            throw std::invalid_argument(std::string(key) + " row has wrong size");
        out.push_back(read(row));
    }
}

Pattern Parse(const Json& root) {
    Require(root.is_object() && root.size() == 14, "missing or unexpected cloth field");
    Pattern p;
    p.version = Index(root.at("version"));
    Require(p.version == 1, "unsupported cloth version");
    p.vertices = Index(root.at("vertices"));
    const auto& m = root.at("material");
    Require(m.is_object() && m.size() == 10, "missing or unexpected material field");
    p.material = {Scalar(m.at("weight")),
                  Scalar(m.at("stretch")),
                  Scalar(m.at("shear")),
                  Scalar(m.at("compression")),
                  Scalar(m.at("bend")),
                  Scalar(m.at("damping")),
                  Scalar(m.at("air_drag")),
                  Scalar(m.at("wetness_factor")),
                  Scalar(m.at("recovery")),
                  Scalar(m.at("friction"))};
    const auto& limits = root.at("limits");
    Require(limits.is_object() && limits.size() == 3, "missing or unexpected limit");
    p.teleport = Scalar(limits.at("teleport"));
    p.inertia = Scalar(limits.at("inertia"));
    p.strain_limit = Scalar(limits.at("strain_limit"));
    Rows(root, "points", kMaxPoints, 5, p.points, [](const Json& r) {
        return Point{Vector(r, 0), Scalar(r.at(3)), Index(r.at(4))};
    });
    const auto edge = [](const Json& r) {
        return Edge{Index(r.at(0)), Index(r.at(1))};
    };
    const auto triple = [](const Json& r) {
        return Triple{Index(r.at(0)), Index(r.at(1)), Index(r.at(2))};
    };
    Rows(root, "edges", 4 * kMaxPoints, 2, p.edges, edge);
    Rows(root, "shears", 2 * kMaxPoints, 2, p.shears, edge);
    Rows(root, "tethers", kMaxPoints, 2, p.tethers, edge);
    Rows(root, "bends", 2 * kMaxPoints, 3, p.bends, triple);
    Rows(root, "triangles", 2 * kMaxPoints, 3, p.triangles, triple);
    Rows(root, "pins", kMaxPoints, 2, p.pins, [](const Json& r) {
        return Pin{Index(r.at(0)), Scalar(r.at(1))};
    });
    Rows(root, "bindings", kMaxBindings, 7, p.bindings, [](const Json& r) {
        return Binding{
            Index(r.at(0)), {Index(r.at(1)), Index(r.at(2)), Index(r.at(3))}, Vector(r, 4)};
    });
    Rows(root, "capsules", kMaxCapsules, 9, p.capsules, [](const Json& r) {
        return Capsule{r.at(0).get<std::string>(),
                       r.at(1).get<std::string>(),
                       Vector(r, 2),
                       Vector(r, 5),
                       Scalar(r.at(8))};
    });
    Rows(root, "levels", kMaxLevels, 4, p.levels, [](const Json& r) {
        return Level{Scalar(r.at(0)), Index(r.at(1)), Index(r.at(2)), r.at(3).get<bool>()};
    });
    return p;
}
} // namespace

Asset::Ptr Asset::Decode(std::string_view json, std::string& error) {
    try {
        Require(!json.empty() && json.size() <= kMaxBytes, "invalid cloth byte count");
        Require(json.find('\0') == std::string_view::npos, "embedded NUL in cloth document");
        // Stop the DOM reader before untrusted nesting or a sea of tiny tokens can grow it.
        using Event = Json::parse_event_t;
        std::size_t events = 0;
        std::array<std::set<std::string>, 2> keys;
        const auto guard = [&](int depth, Event event, Json& value) {
            Require(depth <= 3 && ++events <= 1'200'000, "cloth nesting or token limit");
            if (event == Event::object_start) {
                Require(depth < 2, "unexpected nested object");
                keys[depth].clear();
            } else if (event == Event::key) {
                Require(depth == 1 || depth == 2, "unexpected key depth");
                const auto& key = value.get_ref<const std::string&>();
                auto& names = keys[depth - 1];
                Require(key.size() <= 32 && names.size() < 16 && names.insert(key).second,
                        "invalid or duplicate cloth key");
            }
            return true;
        };
        return Create(Parse(Json::parse(json.begin(), json.end(), guard)), error);
    } catch (const Json::exception& e) {
        error = std::string("invalid cloth JSON: ") + e.what();
    } catch (const std::invalid_argument& e) {
        error = e.what();
    }
    return {};
}

Asset::Ptr Asset::Load(const std::filesystem::path& path, std::string& error) {
    std::string bytes;
    if (!Filesystem::capture_content_paths().read_file(path, bytes, kMaxBytes)) {
        error = "cannot read cloth asset within byte limit";
        return {};
    }
    return Decode(bytes, error);
}

Asset::Ptr Asset::Create(Pattern data, std::string& error) {
    error.clear();
    try {
        CheckCounts(data);
        CheckParameters(data);
        CheckGeometry(data);
        std::shared_ptr<Asset> asset(new Asset);
        auto& mobility = asset->m_mobility;
        mobility.assign(data.points.size(), 1);
        for (const auto& pin : data.pins)
            mobility[pin.point] = 1 - pin.weight;
        for (std::size_t i = 0; i < data.points.size(); ++i)
            if (data.points[i].excursion == 0)
                mobility[i] = 0;

        const auto compact = [](std::uint32_t i) {
            return static_cast<std::uint16_t>(i);
        };
        const auto links = [&](const std::vector<Edge>& input, std::vector<Link>& out) {
            out.reserve(input.size());
            for (const auto& [a, b] : input) {
                Require(a < data.points.size() && b < data.points.size(), "invalid edge index");
                const auto rest = glm::length(data.points[a].rest - data.points[b].rest);
                Require(rest >= 1e-6f, "collapsed edge");
                if (mobility[a] + mobility[b] > 0)
                    out.push_back({compact(a), compact(b), rest});
            }
        };
        links(data.edges, asset->m_edges);
        links(data.shears, asset->m_shears);
        links(data.tethers, asset->m_tethers);
        asset->m_bends.reserve(data.bends.size());
        for (const auto& [a, b, c] : data.bends) {
            const auto delta = (data.points[a].rest - data.points[b].rest) +
                               (data.points[c].rest - data.points[b].rest);
            if (mobility[a] + mobility[b] + mobility[c] > 0)
                asset->m_bends.push_back({compact(a), compact(b), compact(c), glm::length(delta)});
        }
        Schedule(asset->m_edges, data.points.size());
        Schedule(asset->m_shears, data.points.size());
        Schedule(asset->m_bends, data.points.size());
        asset->m_data = std::move(data);
        return asset;
    } catch (const std::invalid_argument& e) {
        error = e.what();
        return {};
    }
}

const Level* Asset::level(float distance) const noexcept {
    if (distance >= 0)
        for (const auto& step : m_data.levels)
            if (distance < step.distance)
                return &step;
    return nullptr;
}
} // namespace Luminumbra::Rendering::Cloth
