#include "WorldContentKit.h"

#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/authoring/StaticPropLod.h"
#include "luminumbra_common/core/JsonCompare.h"
#include "luminumbra_common/destruction/FractureSet.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace Luminumbra::Client::App {
std::size_t KitPart::TriangleLimit(std::size_t level) const {
    constexpr std::array<std::size_t, 4> placed{12000, 7200, 4200, 2400};
    constexpr std::array<std::size_t, 4> inHand{30000, 18000, 10500, 6000};
    if (level == 4)
        return 600;
    return (held ? inHand : placed).at(level) * (hero ? 2U : 1U);
}

namespace {
using Json = nlohmann::json;
using Luminumbra::Core::JsonEquals;
using Names = std::set<std::string>;
using Authoring::Detail::Sha256;

void Require(bool condition, const std::string& error) {
    if (!condition)
        throw std::invalid_argument(error);
}

Json Parse(std::string_view bytes) {
    // The parser otherwise treats an embedded zero byte as end of input.
    Require(bytes.find('\0') == std::string_view::npos, "embedded zero byte in kit JSON");
    // Reject ambiguous documents before the JSON library overwrites duplicate keys.
    std::vector<Names> objects;
    return Json::parse(bytes, [&](int depth, Json::parse_event_t event, const Json& value) {
        Require(depth <= 32, "kit JSON nesting exceeds limit");
        if (event == Json::parse_event_t::object_start)
            objects.emplace_back();
        else if (event == Json::parse_event_t::object_end)
            objects.pop_back();
        else if (event == Json::parse_event_t::key) {
            const auto& key = value.get_ref<const std::string&>();
            Require(objects.back().insert(key).second, "duplicate JSON key " + key);
        }
        return true;
    });
}

void Fields(const Json& object, std::initializer_list<const char*> keys) {
    Require(object.is_object() && object.size() == keys.size(), "unexpected kit fields");
    for (const auto* key : keys)
        Require(object.contains(key), std::string("missing field ") + key);
}

// Exact field check with optional keys: every required key present, nothing else allowed.
void FieldsOptional(const Json& object,
                    std::initializer_list<const char*> required,
                    std::initializer_list<const char*> optional) {
    Require(object.is_object(), "unexpected kit fields");
    for (const auto* key : required)
        Require(object.contains(key), std::string("missing field ") + key);
    for (const auto& item : object.items()) {
        const std::string& key = item.key();
        bool known = false;
        for (const char* name : required)
            known = known || key == name;
        for (const char* name : optional)
            known = known || key == name;
        Require(known, "unexpected kit fields");
    }
}

bool Identifier(std::string_view id, bool surface = false) {
    const auto lower = [](char c) {
        return c >= 'a' && c <= 'z';
    };
    const auto upper = [](char c) {
        return c >= 'A' && c <= 'Z';
    };
    return !id.empty() && id.size() <= 64 && (surface ? upper(id.front()) : lower(id.front())) &&
           std::all_of(id.begin(), id.end(), [&](char c) {
               return lower(c) || (surface && upper(c)) || (c >= '0' && c <= '9') || c == '_';
           });
}

// Producer kits key GLBs by relative path (parts/<id>/<version>/<variant>/lod<N>.glb).
// Directory segments start with a lowercase letter or digit, which rules out "." and "..";
// the file stem is an identifier. Absolute, empty and parent segments are refused.
bool GlbPath(std::string_view path) {
    constexpr std::size_t kMaxSegments = 8;
    if (path.size() > 255 || !path.ends_with(".glb"))
        return false;
    std::size_t segments = 0;
    std::size_t start = 0;
    for (;;) {
        const auto end = path.find('/', start);
        ++segments;
        if (end == std::string_view::npos) {
            const auto file = path.substr(start);
            return segments <= kMaxSegments && Identifier(file.substr(0, file.size() - 4));
        }
        const auto segment = path.substr(start, end - start);
        const auto plain = [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        };
        if (segment.empty() || segment.size() > 64 || !plain(segment.front()) ||
            !std::all_of(segment.begin(), segment.end(), [&](char c) {
                return plain(c) || c == '_' || c == '.' || c == '-';
            }))
            return false;
        start = end + 1;
    }
}

std::string Id(const Json& object, const char* field) {
    auto id = object.at(field).get<std::string>();
    Require(Identifier(id), std::string("invalid ") + field);
    return id;
}

// --- Prop admission (asset_kit.v2) -------------------------------------------------------
// Every constant here is mirrored by tools/assets/asset_kit.py; the shared fixture tests keep
// the two validators in agreement.
constexpr double kCoordinateLimit = 100.0; // Metres from the bench origin.
constexpr double kFrameTolerance = 1e-4;   // Orthonormality and unit-length slack.
constexpr double kMinLength = 1e-3;        // Smallest edge, radius or half extent, in metres.
constexpr double kMinFootprintArea = 1e-6; // Square metres.
constexpr double kMinHullVolume = 1e-9;    // Cubic metres, non-degenerate hull.
constexpr double kPointEpsilon = 1e-9;
constexpr std::size_t kMaxBundles = 16;

double Number(const Json& value, double lo, double hi, const char* what) {
    Require(value.is_number(), std::string(what) + " must be a number");
    const auto number = value.get<double>();
    Require(std::isfinite(number) && number >= lo && number <= hi,
            std::string(what) + " out of range");
    return number;
}

KitVec3 Vec3(const Json& value, double lo, double hi, const char* what) {
    Require(value.is_array() && value.size() == 3, std::string(what) + " must have 3 numbers");
    return {Number(value[0], lo, hi, what),
            Number(value[1], lo, hi, what),
            Number(value[2], lo, hi, what)};
}

double Dot(const KitVec3& a, const KitVec3& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

KitVec3 Cross(const KitVec3& a, const KitVec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

KitVec3 Sub(const KitVec3& a, const KitVec3& b) {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

KitFrame Frame(const Json& object, const char* what) {
    KitFrame frame;
    frame.origin = Vec3(object.at("origin"), -kCoordinateLimit, kCoordinateLimit, what);
    const auto& axes = object.at("axes");
    Require(axes.is_array() && axes.size() == 3, std::string(what) + " needs 3 axes");
    for (std::size_t i = 0; i < 3; ++i)
        frame.axes[i] = Vec3(axes[i], -1.0, 1.0, what);
    for (std::size_t i = 0; i < 3; ++i) {
        Require(std::abs(Dot(frame.axes[i], frame.axes[i]) - 1.0) <= kFrameTolerance,
                std::string(what) + " axis is not unit length");
        for (std::size_t j = i + 1; j < 3; ++j)
            Require(std::abs(Dot(frame.axes[i], frame.axes[j])) <= kFrameTolerance,
                    std::string(what) + " axes are not orthogonal");
    }
    const auto z = Cross(frame.axes[0], frame.axes[1]);
    Require(Dot(z, frame.axes[2]) >= 1.0 - kFrameTolerance,
            std::string(what) + " is not right-handed");
    return frame;
}

using Point2 = std::array<double, 2>;

double Turn(const Point2& a, const Point2& b, const Point2& c) {
    return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
}

bool Between(const Point2& a, const Point2& b, const Point2& p) {
    return std::min(a[0], b[0]) <= p[0] && p[0] <= std::max(a[0], b[0]) &&
           std::min(a[1], b[1]) <= p[1] && p[1] <= std::max(a[1], b[1]);
}

// Closed segments, so touching and collinear overlap both count as intersecting.
bool SegmentsMeet(const Point2& a, const Point2& b, const Point2& c, const Point2& d) {
    const auto d1 = Turn(a, b, c), d2 = Turn(a, b, d), d3 = Turn(c, d, a), d4 = Turn(c, d, b);
    if (((d1 > 0 && d2 < 0) || (d1 < 0 && d2 > 0)) && ((d3 > 0 && d4 < 0) || (d3 < 0 && d4 > 0)))
        return true;
    return (d1 == 0 && Between(a, b, c)) || (d2 == 0 && Between(a, b, d)) ||
           (d3 == 0 && Between(c, d, a)) || (d4 == 0 && Between(c, d, b));
}

std::vector<Point2> ConvexHull2(std::vector<Point2> points) {
    std::sort(points.begin(), points.end());
    std::vector<Point2> hull;
    for (int pass = 0; pass < 2; ++pass) {
        const auto start = hull.size();
        for (const auto& point : points) {
            while (hull.size() >= start + 2 && Turn(hull[hull.size() - 2], hull.back(), point) <= 0)
                hull.pop_back();
            hull.push_back(point);
        }
        hull.pop_back();
        std::reverse(points.begin(), points.end());
    }
    return hull;
}

void CheckFootprint(KitProp& prop, const Json& footprint, const Json& centroid) {
    Require(footprint.is_array() && footprint.size() >= 3 &&
                footprint.size() <= KitProp::maxFootprintVertices,
            "footprint needs 3 to 32 vertices");
    for (const auto& vertex : footprint) {
        Require(vertex.is_array() && vertex.size() == 2, "footprint vertex must have 2 numbers");
        prop.footprint.push_back(
            {Number(vertex[0], -kCoordinateLimit, kCoordinateLimit, "footprint"),
             Number(vertex[1], -kCoordinateLimit, kCoordinateLimit, "footprint")});
    }
    const auto& poly = prop.footprint;
    const auto n = poly.size();
    double area2 = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& a = poly[i];
        const auto& b = poly[(i + 1) % n];
        Require(std::hypot(b[0] - a[0], b[1] - a[1]) >= kMinLength, "footprint edge too short");
        area2 += a[0] * b[1] - b[0] * a[1];
    }
    Require(area2 * 0.5 >= kMinFootprintArea, "footprint must have positive area (x,z shoelace)");
    for (std::size_t i = 0; i < n; ++i)
        for (std::size_t j = i + 1; j < n; ++j) {
            if (j == i + 1 || (i == 0 && j == n - 1))
                continue; // Adjacent edges share a vertex.
            Require(!SegmentsMeet(poly[i], poly[(i + 1) % n], poly[j], poly[(j + 1) % n]),
                    "footprint polygon self-intersects");
        }
    Require(centroid.is_array() && centroid.size() == 2, "contact_centroid needs 2 numbers");
    prop.contactCentroid = {
        Number(centroid[0], -kCoordinateLimit, kCoordinateLimit, "contact_centroid"),
        Number(centroid[1], -kCoordinateLimit, kCoordinateLimit, "contact_centroid")};
    const auto hull = ConvexHull2(poly);
    for (std::size_t i = 0; i < hull.size(); ++i)
        Require(Turn(hull[i], hull[(i + 1) % hull.size()], prop.contactCentroid) >= -kPointEpsilon,
                "contact_centroid lies outside the footprint hull");
}

KitProxy Proxy(const Json& value) {
    Require(value.is_object() && value.contains("shape") && value.at("shape").is_string(),
            "proxy needs a shape");
    const auto shape = value.at("shape").get<std::string>();
    KitProxy proxy;
    const auto center = [&] {
        return Vec3(value.at("center"), -kCoordinateLimit, kCoordinateLimit, "proxy center");
    };
    const auto size = [&](const char* key) {
        return Number(value.at(key), kMinLength, kCoordinateLimit / 2, key);
    };
    if (shape == "box") {
        Fields(value, {"shape", "center", "half_extents"});
        proxy.shape = KitProxy::Shape::Box;
        proxy.center = center();
        proxy.halfExtents =
            Vec3(value.at("half_extents"), kMinLength, kCoordinateLimit / 2, "half_extents");
    } else if (shape == "sphere") {
        Fields(value, {"shape", "center", "radius"});
        proxy.shape = KitProxy::Shape::Sphere;
        proxy.center = center();
        proxy.radius = size("radius");
    } else if (shape == "capsule") {
        Fields(value, {"shape", "center", "radius", "half_height"});
        proxy.shape = KitProxy::Shape::Capsule;
        proxy.center = center();
        proxy.radius = size("radius");
        proxy.halfHeight = size("half_height");
    } else if (shape == "hull") {
        Fields(value, {"shape", "points"});
        proxy.shape = KitProxy::Shape::Hull;
        const auto& points = value.at("points");
        Require(points.is_array() && points.size() >= 4 && points.size() <= KitProp::maxHullPoints,
                "hull needs 4 to 32 points");
        for (const auto& point : points)
            proxy.points.push_back(Vec3(point, -kCoordinateLimit, kCoordinateLimit, "hull point"));
        for (std::size_t i = 0; i < proxy.points.size(); ++i)
            for (std::size_t j = i + 1; j < proxy.points.size(); ++j) {
                const auto d = Sub(proxy.points[i], proxy.points[j]);
                Require(Dot(d, d) > 1e-12, "hull has duplicate points");
            }
        // A hull needs volume: farthest point, farthest from that line, then the best tetrahedron.
        const auto& p0 = proxy.points[0];
        const auto farthest = [&](auto metric) {
            std::size_t best = 0;
            for (std::size_t i = 1; i < proxy.points.size(); ++i)
                if (metric(proxy.points[i]) > metric(proxy.points[best]))
                    best = i;
            return best;
        };
        const auto& p1 = proxy.points[farthest([&](const KitVec3& p) {
            const auto d = Sub(p, p0);
            return Dot(d, d);
        })];
        const auto edge = Sub(p1, p0);
        const auto& p2 = proxy.points[farthest([&](const KitVec3& p) {
            const auto c = Cross(edge, Sub(p, p0));
            return Dot(c, c);
        })];
        const auto normal = Cross(edge, Sub(p2, p0));
        double volume = 0;
        for (const auto& p : proxy.points)
            volume = std::max(volume, std::abs(Dot(normal, Sub(p, p0))) / 6.0);
        Require(volume >= kMinHullVolume, "hull is degenerate");
    } else {
        Require(false, "unknown proxy shape " + shape);
    }
    return proxy;
}

bool SlotName(std::string_view name) {
    return !name.empty() && name.size() <= 64 && std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '.' || c == '-';
    });
}

std::string KnownMaterial(const Json& value, const KitLoadOptions& options, const char* what) {
    Require(value.is_string(), std::string(what) + " must be a string");
    auto id = value.get<std::string>();
    Require(Identifier(id), std::string("invalid ") + what);
    Require(static_cast<bool>(options.hasPhysicalMaterial),
            "prop parts need a physical material registry");
    Require(options.hasPhysicalMaterial(id), "unknown physical material " + id);
    return id;
}

KitProp LoadProp(const Json& value, const KitLoadOptions& options, const Names& files) {
    FieldsOptional(value,
                   {"bench_frame",
                    "item_origin",
                    "footprint",
                    "contact_centroid",
                    "support_normal",
                    "mass_g",
                    "material_id",
                    "proxies",
                    "sockets"},
                   {"material_slots", "fracture", "container", "morph", "variation"});
    KitProp prop;
    if (value.contains("variation")) {
        const auto& ranges = value.at("variation");
        FieldsOptional(ranges, {}, {"tint", "dirt", "edge_wear"});
        const auto limit = [&](const char* key, double maximum) {
            return ranges.contains(key)
                       ? static_cast<float>(Number(ranges.at(key), 0, maximum, key))
                       : 0.f;
        };
        prop.variation = {limit("tint", Rendering::PropVariationRanges::maxTint),
                          limit("dirt", 1),
                          limit("edge_wear", 1)};
    }
    const auto& bench = value.at("bench_frame");
    Fields(bench, {"origin", "axes"});
    prop.bench = Frame(bench, "bench_frame");
    prop.itemOrigin =
        Vec3(value.at("item_origin"), -kCoordinateLimit, kCoordinateLimit, "item_origin");
    CheckFootprint(prop, value.at("footprint"), value.at("contact_centroid"));
    prop.supportNormal = Vec3(value.at("support_normal"), -1.0, 1.0, "support_normal");
    Require(std::abs(Dot(prop.supportNormal, prop.supportNormal) - 1.0) <= kFrameTolerance,
            "support_normal is not unit length");
    const auto& mass = value.at("mass_g");
    Require(mass.is_number_unsigned() && mass.get<std::uint64_t>() >= 1 &&
                mass.get<std::uint64_t>() <= KitProp::maxMassGrams,
            "mass_g out of range");
    prop.massGrams = mass.get<std::uint32_t>();
    prop.materialId = KnownMaterial(value.at("material_id"), options, "material_id");
    if (value.contains("material_slots")) {
        const auto& slots = value.at("material_slots");
        Require(slots.is_object() && !slots.empty() && slots.size() <= KitProp::maxMaterialSlots,
                "material_slots needs 1 to 16 entries");
        for (const auto& [slot, id] : slots.items()) {
            Require(SlotName(slot), "invalid material slot " + slot);
            prop.materialSlots.emplace(slot, KnownMaterial(id, options, "material slot"));
        }
    }
    const auto& proxies = value.at("proxies");
    Require(proxies.is_array() && !proxies.empty() && proxies.size() <= KitProp::maxProxies,
            "proxies needs 1 to 8 shapes");
    for (const auto& proxy : proxies)
        prop.proxies.push_back(Proxy(proxy));
    const auto& sockets = value.at("sockets");
    Require(sockets.is_array() && sockets.size() <= KitProp::maxSockets, "too many sockets");
    Names socketNames;
    for (const auto& socket : sockets) {
        Fields(socket, {"name", "origin", "axes"});
        KitSocket entry{Id(socket, "name"), Frame(socket, "socket")};
        Require(socketNames.insert(entry.name).second, "duplicate socket " + entry.name);
        prop.sockets.push_back(std::move(entry));
    }
    if (value.contains("fracture")) {
        const auto& fracture = value.at("fracture");
        Require(fracture.is_string() && files.contains(fracture.get<std::string>()),
                "unresolved fracture GLB");
        prop.fractureGlb = fracture.get<std::string>();
    }
    if (value.contains("container")) {
        const auto& container = value.at("container");
        Require(container.is_object(), "container must be an object");
        prop.containerJson = container.dump();
        Require(prop.containerJson.size() <= KitProp::maxContainerBytes, "container too large");
    }
    if (value.contains("morph")) {
        Require(value.at("morph").is_boolean(), "morph must be a boolean");
        prop.morph = value.at("morph").get<bool>();
    }
    return prop;
}

std::array<double, 2> VariationRange(const Json& row, const char* key, double lo, double hi) {
    const auto& range = row.at(key);
    Require(range.is_array() && range.size() == 2, std::string(key) + " needs 2 numbers");
    const auto low = Number(range.front(), lo, hi, key);
    const auto high = Number(range.back(), lo, hi, key);
    Require(low <= high, std::string(key) + " is reversed");
    return {low, high};
}

VariationSet LoadVariation(const WorldContentKit& kit, const Json& row) {
    VariationSet set;
    const auto& pool = row.at("pool");
    Require(pool.is_array() && !pool.empty(), "expected variation pool");
    Names seen;
    for (const auto& entry : pool) {
        Fields(entry, {"part", "weight"});
        Require(entry.at("part").is_string(), "invalid part");
        const auto part = Id(entry, "part");
        Require(kit.parts.contains(part), "unknown variation part " + part);
        Require(seen.insert(part).second, "duplicate variation part " + part);
        const auto weight =
            Number(entry.at("weight"), 0, std::numeric_limits<double>::max(), "variation weight");
        set.totalWeight += weight;
        Require(std::isfinite(set.totalWeight), "variation weight overflow");
        set.pool.push_back({part, weight, set.totalWeight});
    }
    Require(set.totalWeight > 0, "zero variation weight total");
    for (auto& member : set.pool)
        member.upperBound /= set.totalWeight;

    const auto& tint = row.at("tint_ramp");
    Require(tint.is_array() && tint.size() == 2, "tint_ramp needs 2 colors");
    set.tintRamp = {Vec3(tint.front(), 0, 1, "tint_ramp"), Vec3(tint.back(), 0, 1, "tint_ramp")};
    set.wearRange = VariationRange(row, "wear_range", 0, 1);
    set.scaleRange = VariationRange(row, "scale_range", 0.01, 10);
    const auto& season = row.at("season_ramp");
    Require(season.is_array() && season.size() == set.seasonRamp.size(),
            "season_ramp needs 4 numbers");
    for (std::size_t i = 0; i < set.seasonRamp.size(); ++i)
        set.seasonRamp[i] = Number(season.at(i), 0, 1, "season_ramp");
    return set;
}

constexpr std::string_view kSchemaV1 = "luminumbra.asset_kit.v1";
constexpr std::string_view kSchemaV2 = "luminumbra.asset_kit.v2";

void CheckVersions(const Json& document) {
    const auto& material = document.at("material_version");
    const auto& acoustic = document.at("acoustic_version");
    Require(material.is_number_unsigned() && material == WorldContentKit::materialVersion,
            "unsupported material version");
    Require(acoustic.is_number_unsigned() && acoustic == WorldContentKit::acousticVersion,
            "unsupported acoustic version");
}

using Bytes = std::span<const std::uint8_t>;

std::uint32_t Word(Bytes data, std::size_t offset, bool bigEndian = false) {
    std::uint32_t result = 0;
    for (std::size_t i = 0; i < 4; ++i)
        result = (result << 8) | data[offset + (bigEndian ? i : 3 - i)];
    return result;
}

std::size_t Index(const Json& value) {
    Require(value.is_number_unsigned() && value <= UINT32_MAX, "invalid index");
    return value.get<std::size_t>();
}

// Profile validation owns pixel decoding. Admission only needs the largest map axis.
std::uint32_t TextureEdge(const Json& doc, Bytes binary) {
    std::uint32_t edge = 0;
    if (!doc.contains("images"))
        return edge;
    for (const auto& image : doc.at("images")) {
        const auto& view = doc.at("bufferViews").at(Index(image.at("bufferView")));
        const auto start = view.contains("byteOffset") ? Index(view.at("byteOffset")) : 0;
        const auto length = Index(view.at("byteLength"));
        Require(!image.contains("uri") && length >= 24 && start <= binary.size() &&
                    length <= binary.size() - start,
                "invalid map");
        const auto data = binary.subspan(start, length);
        const std::string_view header(reinterpret_cast<const char*>(data.data()), data.size());
        constexpr std::string_view png("\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16);
        const bool isPng = header.starts_with(png);
        Require(isPng || (length >= 28 && header.starts_with("\xabKTX 20\xbb\r\n\x1a\n")),
                "invalid map");
        const auto width = Word(data, isPng ? 16 : 20, isPng);
        const auto height = Word(data, isPng ? 20 : 24, isPng);
        Require(width && height, "invalid map");
        edge = std::max({edge, width, height});
    }
    return edge;
}

// Mesh accessors describe local draws. Traverse the selected scene to charge every instance,
// including nodes that reference the same mesh and excluding unselected library meshes.
std::uint64_t IndexedTriangles(const Json& doc) {
    std::vector<std::uint64_t> counts;
    for (const auto& mesh : doc.at("meshes")) {
        std::uint64_t total = 0;
        for (const auto& primitive : mesh.at("primitives")) {
            const auto& indices = doc.at("accessors").at(Index(primitive.at("indices")));
            const auto count = Index(indices.at("count"));
            Require(count && count % 3 == 0 && primitive.value("mode", 4) == 4, "invalid draw");
            total += count / 3;
        }
        counts.push_back(total);
    }
    std::uint64_t total = 0;
    const bool scenes = doc.contains("scenes") && !doc.at("scenes").empty();
    if (!scenes && (!doc.contains("nodes") || doc.at("nodes").empty())) {
        for (const auto count : counts)
            total += count;
        return total;
    }
    const auto& nodes = doc.at("nodes");
    std::vector<std::size_t> pending;
    std::vector<bool> visited(nodes.size());
    if (scenes) {
        Require(doc.contains("scene") || doc.at("scenes").size() == 1, "ambiguous scene");
        const auto scene = doc.contains("scene") ? Index(doc.at("scene")) : 0;
        for (const auto& root : doc.at("scenes").at(scene).at("nodes"))
            pending.push_back(Index(root));
    } else {
        std::vector<bool> child(nodes.size());
        for (const auto& node : nodes)
            if (node.contains("children"))
                for (const auto& index : node.at("children"))
                    child.at(Index(index)) = true;
        for (std::size_t i = 0; i < nodes.size(); ++i)
            if (!child[i])
                pending.push_back(i);
    }
    while (!pending.empty()) {
        const auto i = pending.back();
        pending.pop_back();
        Require(!visited.at(i), "repeated node");
        visited[i] = true;
        const auto& node = nodes.at(i);
        if (node.contains("mesh"))
            total += counts.at(Index(node.at("mesh")));
        if (node.contains("children"))
            for (const auto& child : node.at("children"))
                pending.push_back(Index(child));
    }
    Require(total > 0, "empty scene");
    return total;
}

struct Measurement {
    std::uint64_t triangles;
    std::uint32_t edge;
};

Measurement Measure(Bytes bytes, const std::string& name) try {
    Require(bytes.size() >= 28 && Word(bytes, 0) == 0x46546c67 && Word(bytes, 4) == 2 &&
                Word(bytes, 8) == bytes.size() && Word(bytes, 16) == 0x4e4f534a,
            "invalid GLB");
    const auto size = Word(bytes, 12);
    Require(size <= bytes.size() - 28, "invalid GLB");
    const auto doc = Parse({reinterpret_cast<const char*>(bytes.data() + 20), size});
    const auto bin = bytes.subspan(20 + size);
    Require(Word(bin, 4) == 0x004e4942 && Word(bin, 0) == bin.size() - 8, "invalid GLB");
    return {IndexedTriangles(doc), TextureEdge(doc, bin.subspan(8))};
} catch (const std::exception&) {
    throw std::invalid_argument("invalid detail GLB " + name);
}

void CheckDetails(const Json& parts, const WorldContentKit& kit, const KitGlbs& glbs) {
    std::map<std::string, Measurement> cache;
    for (const auto& row : parts) {
        const auto& id = row.at("id").get_ref<const std::string&>();
        const auto& part = kit.parts.at(id);
        for (std::size_t level = 0; level < part.lodGlbs.size(); ++level) {
            const auto& name = part.lodGlbs[level];
            if (!cache.contains(name))
                cache.emplace(name, Measure(glbs.at(name), name));
            const auto& measurement = cache.at(name);
            const auto where = id + " LOD" + std::to_string(level) + " limit ";
            if (part.prop || level == 4) {
                const auto cap = part.TriangleLimit(level);
                Require(measurement.triangles <= cap && (level != 4 || measurement.triangles > 0),
                        "triangle budget exceeded " + where + std::to_string(cap));
            }
            if (part.held || !part.hero) {
                // Placed sets use density, with the 4k threshold reserved for heroes.
                const auto edge = part.held ? (part.hero ? 4096U : 2048U) : 4096U - 1;
                Require(measurement.edge <= edge,
                        "texture budget exceeded " + where + std::to_string(edge));
            }
        }
    }
}

void LoadSpecies(WorldContentKit& kit, const Json& manifest, bool strict) {
    Names used;
    if (manifest.contains("species_variants")) {
        const auto& groups = manifest.at("species_variants");
        Require(groups.is_object(), "expected species_variants object");
        for (const auto& [anchor, ids] : groups.items()) {
            Require(Identifier(anchor), "invalid variant anchor");
            Require(ids.is_array() && ids.size() >= 3 && ids.size() <= 5,
                    "species " + anchor + " needs 3 to 5 variants");
            Require(ids.front() == anchor, "first variant must be " + anchor);
            auto& variants = kit.speciesVariants[anchor];
            for (const auto& value : ids) {
                Require(value.is_string(), "invalid variant id");
                const auto id = value.get<std::string>();
                const auto part = kit.parts.find(id);
                Require(part != kit.parts.end() && part->second.kind == "scatter",
                        "unresolved scatter variant " + id);
                Require(used.insert(id).second, "duplicate variant " + id);
                variants.push_back(id);
            }
        }
    }
    for (const auto& [id, part] : kit.parts) {
        if (part.kind != "scatter" || used.contains(id))
            continue;
        const auto problem = "species " + id + " has one part and needs 3 to 5 variants";
        Require(!strict, problem);
        kit.warnings.push_back(problem);
    }
}

std::vector<KitLibrarySlot> LibrarySlots(std::span<const std::uint8_t> bytes) {
    // Opaque inventory members have no GLB material table. Geometry and scene
    // validation remain with the kit profile and the native importer.
    const std::string_view glb(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!glb.starts_with("glTF"))
        return {};
    Require(bytes.size() >= 20 && glb.substr(16, 4) == "JSON", "matlib.glb");
    std::uint32_t length = 0;
    for (unsigned i = 0; i < 4; ++i)
        length |= static_cast<std::uint32_t>(bytes[12 + i]) << (8 * i);
    Require(length <= bytes.size() - 20, "matlib.glb");
    auto text = glb.substr(20, length);
    while (text.ends_with('\0'))
        text.remove_suffix(1);
    const auto document = Parse(text);
    if (!document.contains("materials"))
        return {};
    const auto& rows = document.at("materials");
    if (std::none_of(rows.begin(), rows.end(), [](const Json& row) {
            return row.contains("extras") && row.at("extras").contains("luminumbra_matlib");
        }))
        return {};
    std::vector<KitLibrarySlot> result;
    for (const auto& row : rows) {
        Require(row.contains("extras") && row.at("extras").contains("luminumbra_matlib"),
                "matlib.material");
        const auto& extras = row.at("extras");
        const auto& ref = extras.at("luminumbra_matlib");
        Require(ref.contains("id") && ref.at("id").is_string(), "matlib.id");
        Require(ref.contains("sha256") && ref.at("sha256").is_string(), "matlib.pin");
        Require(!ref.contains("strip") || (ref.at("strip").is_string() && ref.at("strip") != ""),
                "matlib.strip");
        result.push_back({row.at("name").get<std::string>(),
                          ref.at("sha256").get<std::string>(),
                          ref.at("id").get<std::string>(),
                          ref.value("strip", ""),
                          extras.at("luminumbra_material_class").get<std::string>()});
    }
    return result;
}

void LoadFractures(WorldContentKit& kit,
                   const Json& pins,
                   const KitGlbs* members,
                   std::size_t count) {
    Require(pins.is_object() && pins.size() == count, "fracture sidecar inventory mismatch");
    for (auto& [id, part] : kit.parts) {
        if (!part.prop || part.prop->fractureGlb.empty())
            continue;
        const auto& glb = part.prop->fractureGlb;
        const auto name = glb.substr(0, glb.size() - 4) + ".fracture.json";
        Require(name.size() <= 255 && pins.contains(name) && pins.at(name).is_string(),
                "fracture sidecar pin missing " + name);
        const auto& pin = pins.at(name).get_ref<const std::string&>();
        Require(pin.size() == 64 && pin.find_first_not_of("0123456789abcdef") == std::string::npos,
                "invalid fracture sidecar pin " + name);
        kit.fractureSidecarDigests.emplace(name, pin);
        if (!members)
            continue;
        const auto found = members->find(name);
        Require(found != members->end() && !found->second.empty() &&
                    found->second.size() <= Destruction::kMaxSidecarBytes &&
                    Sha256(found->second) == pin,
                "fracture sidecar digest mismatch " + name);
        const auto bytes = found->second;
        auto loaded = Destruction::load_fracture_set(
            {reinterpret_cast<const char*>(bytes.data()), bytes.size()}, members->at(glb));
        Require(loaded.ok(), "invalid fracture set " + id);
        part.prop->fractureSet = std::move(loaded.set);
    }
}

void LoadParts(WorldContentKit& kit,
               const Json& manifest,
               const KitGlbs* glbs,
               const KitLoadOptions& options) {
    // Version 1 stays closed, including the canonical bytes used for its pin.
    const bool v2 = manifest.is_object() && manifest.contains("schema") &&
                    JsonEquals(manifest.at("schema"), kSchemaV2);
    if (v2)
        FieldsOptional(
            manifest,
            {"schema", "kit_id", "material_version", "acoustic_version", "glbs", "parts"},
            {"bundle", "species_variants", "fracture_sidecars"});
    else
        Fields(manifest,
               {"schema", "kit_id", "material_version", "acoustic_version", "glbs", "parts"});
    Require(v2 || JsonEquals(manifest.at("schema"), kSchemaV1), "unsupported kit schema");
    kit.schemaVersion = v2 ? 2 : 1;
    kit.kitId = Id(manifest, "kit_id");
    CheckVersions(manifest);
    if (manifest.contains("bundle")) {
        const auto& bundle = manifest.at("bundle");
        Fields(bundle, {"index", "count"});
        const auto& index = bundle.at("index");
        const auto& count = bundle.at("count");
        Require(index.is_number_unsigned() && count.is_number_unsigned() &&
                    count.get<std::uint64_t>() >= 1 && count.get<std::uint64_t>() <= kMaxBundles &&
                    index.get<std::uint64_t>() < count.get<std::uint64_t>(),
                "invalid bundle record");
        kit.bundle = {index.get<std::uint32_t>(), count.get<std::uint32_t>()};
    }

    const auto& files = manifest.at("glbs");
    const auto sidecars = manifest.value("fracture_sidecars", Json::object());
    Require(files.is_object() && !files.empty() &&
                (!glbs || files.size() + sidecars.size() == glbs->size()),
            "GLB inventory mismatch");
    Names fileNames;
    for (const auto& [name, digest] : files.items()) {
        Require(GlbPath(name), "invalid GLB name " + name);
        if (glbs) {
            const auto it = glbs->find(name);
            Require(it != glbs->end() && !it->second.empty() && digest == Sha256(it->second),
                    "GLB digest mismatch " + name);
            auto slots = LibrarySlots(it->second);
            if (!slots.empty())
                kit.librarySlots.emplace(name, std::move(slots));
        } else {
            Require(digest.is_string() && digest.get_ref<const std::string&>().size() == 64 &&
                        digest.get_ref<const std::string&>().find_first_not_of(
                            "0123456789abcdef") == std::string::npos,
                    "GLB digest mismatch " + name);
        }
        fileNames.insert(name);
        kit.glbDigests.emplace(name, digest.get<std::string>());
    }

    const auto& parts = manifest.at("parts");
    Require(parts.is_array() && !parts.empty(), "expected kit parts");
    Names sounds, usedFiles, lodFiles, fractureFiles;
    for (const auto& part : parts) {
        const bool prop =
            v2 && part.is_object() && part.contains("kind") && part.at("kind") == "prop";
        if (prop) {
            Require(part.contains("prop"), "unexpected kit fields");
            FieldsOptional(part, {"id", "kind", "lods", "prop"}, {"detail_role", "detail_tier"});
        } else
            Fields(part, {"id", "kind", "sound_id", "lods"});
        const auto id = Id(part, "id");
        KitPart entry;
        entry.kind = Id(part, "kind");
        if (!prop)
            entry.soundId = Id(part, "sound_id");
        if (part.contains("detail_role")) {
            const auto& role = part.at("detail_role");
            Require(role == "placed" || role == "held", "invalid detail_role " + id);
            entry.held = role == "held";
        }
        if (part.contains("detail_tier")) {
            const auto& tier = part.at("detail_tier");
            Require(tier == "default" || tier == "hero", "invalid detail_tier " + id);
            entry.hero = tier == "hero";
        }
        Require(prop || entry.kind == "surface" || entry.kind == "scatter",
                "unknown part kind " + id);
        if (!prop)
            Require(sounds.insert(entry.soundId).second, "duplicate sound_id " + entry.soundId);
        const auto& lods = part.at("lods");
        Require(lods.is_array() && !lods.empty() && lods.size() <= (v2 ? 5U : 4U),
                "invalid LOD count " + id);
        double previous = 0;
        for (const auto& lod : lods) {
            Require(!lod.contains("sound_id"), "per-LOD sound change " + id);
            if (v2)
                FieldsOptional(lod, {"level", "glb"}, {"max_deviation_m"});
            else
                Fields(lod, {"level", "glb"});
            const auto& level = lod.at("level");
            Require(level.is_number_unsigned() && level == entry.lodGlbs.size(),
                    "non-contiguous LOD " + id);
            entry.maxDeviationM.emplace_back();
            if (lod.contains("max_deviation_m")) {
                const auto& value = lod.at("max_deviation_m");
                const auto deviation = value.is_number() ? value.get<double>() : 0;
                Require(std::isfinite(deviation) && deviation > 0 && deviation >= previous,
                        "invalid max_deviation_m " + id + " LOD" +
                            std::to_string(entry.lodGlbs.size()));
                previous = deviation;
                entry.maxDeviationM.back() = deviation;
            }
            Require(lod.at("glb").is_string(), "unresolved GLB");
            const auto name = lod.at("glb").get<std::string>();
            Require(files.contains(name), "unresolved GLB " + name);
            Require(std::find(entry.lodGlbs.begin(), entry.lodGlbs.end(), name) ==
                        entry.lodGlbs.end(),
                    "repeated LOD file " + id);
            entry.lodGlbs.push_back(name);
            usedFiles.insert(name);
            lodFiles.insert(name);
        }
        if (prop) {
            entry.prop = LoadProp(part.at("prop"), options, fileNames);
            if (entry.lodGlbs.size() == Authoring::kStaticPropLodCount)
                Require(!entry.prop->morph, "invalid LOD count " + id);
            if (!entry.prop->fractureGlb.empty()) {
                // A fragment GLB belongs to exactly one prop and is never a render LOD.
                Require(fractureFiles.insert(entry.prop->fractureGlb).second,
                        "fracture GLB shared by two parts " + entry.prop->fractureGlb);
                usedFiles.insert(entry.prop->fractureGlb);
            }
        }
        Require(kit.parts.emplace(id, std::move(entry)).second, "duplicate part " + id);
    }
    for (const auto& name : fractureFiles)
        Require(!lodFiles.contains(name), "fracture GLB is also a LOD " + name);
    Require(usedFiles.size() == files.size(), "unused GLB");
    LoadFractures(kit, sidecars, glbs, fractureFiles.size());
    if (v2 && glbs)
        CheckDetails(parts, kit, *glbs);
    LoadSpecies(kit, manifest, v2 || options.strictVariants);
}

Json ResolveBiomes(WorldContentKit& kit, const Json& atlas, const Json& bindings) {
    Fields(bindings, {"schema", "kit_id", "surface", "scatter"});
    Require(bindings.at("schema") == "luminumbra.biome_content.v1", "unsupported bindings schema");
    Require(bindings.at("kit_id") == kit.kitId, "kit_id mismatch");
    Require(atlas.at("schema") == "luminumbra.biome_table.v1", "unsupported biome schema");
    const auto& rows = atlas.at("biomes");
    Require(rows.is_array() && !rows.empty(), "expected biome rows");
    Names usedParts, names, materials, scatterKeys;
    std::set<std::uint8_t> ids;
    const auto resolve = [&](const char* kind, const Json& value, Names& used) {
        const auto key = value.get<std::string>();
        const auto& table = bindings.at(kind);
        Require(Identifier(key, std::string_view(kind) == "surface") && table.contains(key),
                "unmapped biome key " + key);
        const auto id = table.at(key).get<std::string>();
        const auto part = kit.parts.find(id);
        Require(part != kit.parts.end() && part->second.kind == kind,
                "unresolved " + key + " part " + id);
        used.insert(key);
        usedParts.insert(id);
        return id;
    };

    Json projection = Json::array();
    for (const auto& row : rows) {
        const auto& id = row.at("id");
        Require(id.is_number_unsigned() && id.get<std::uint64_t>() < 255, "invalid biome id");
        BiomeContent biome{id.get<std::uint8_t>(), Id(row, "name"), {}, {}};
        Require(ids.insert(biome.id).second && names.insert(biome.name).second,
                "duplicate biome " + biome.name);
        const auto& palette = row.at("surface");
        Fields(palette, {"top", "filler", "depth", "underwater"});
        for (const auto& [slot, key] : palette.items())
            biome.surfaceParts.emplace(slot, resolve("surface", key, materials));
        const auto& scatter = row.at("vegetation").at("scatter");
        Require(scatter.is_array() && !scatter.empty(), "missing scatter " + biome.name);
        Names perBiome;
        for (const auto& key : scatter) {
            const auto part = resolve("scatter", key, scatterKeys);
            Require(perBiome.insert(key.get<std::string>()).second,
                    "duplicate scatter " + biome.name);
            if (kit.schemaVersion == 2) {
                const auto group = kit.speciesVariants.find(part);
                Require(group != kit.speciesVariants.end(), "expected species anchor " + part);
                usedParts.insert(group->second.begin(), group->second.end());
            }
            biome.scatterParts.push_back(part);
        }
        projection.push_back(Json::array({id, biome.name, palette, scatter}));
        kit.biomes.push_back(std::move(biome));
    }
    Require(materials.size() == bindings.at("surface").size() &&
                scatterKeys.size() == bindings.at("scatter").size(),
            "unused biome binding");
    // Props are placed by content, not by biome tables, so no binding may reach them.
    const auto bindable = static_cast<std::size_t>(
        std::count_if(kit.parts.begin(), kit.parts.end(), [](const auto& part) {
            return part.second.kind != "prop";
        }));
    Require(usedParts.size() == bindable, "unused kit part");
    return projection;
}
} // namespace

const std::string& WorldContentKit::scatterPart(const std::string& anchor,
                                                std::uint64_t seed) const {
    const auto group = speciesVariants.find(anchor);
    if (group == speciesVariants.end()) {
        const auto part = parts.find(anchor);
        Require(schemaVersion == 1 && part != parts.end() && part->second.kind == "scatter",
                "unknown scatter species " + anchor);
        return part->first;
    }
    const auto& ids = group->second;
    return ids.at(SpeciesVariantIndex(seed, ids.size()));
}

WorldContentKit LoadWorldContentKit(std::string_view atlas,
                                    std::string_view bindings,
                                    std::string_view manifest,
                                    const KitGlbs& glbs,
                                    std::string_view expectedSha256,
                                    const KitLoadOptions& options) try {
    WorldContentKit kit;
    const auto source = Parse(atlas);
    const auto mapping = Parse(bindings);
    const auto assets = Parse(manifest);
    LoadParts(kit, assets, &glbs, options);
    // Bindings resolve against one whole kit; a bundle of a split kit cannot stand alone here.
    Require(kit.bundle.count == 1, "split kit bundles must be merged before biome binding");
    const auto projection = ResolveBiomes(kit, source, mapping);
    const auto canonical = Json::array({source.at("schema"), projection, mapping, assets}).dump();
    const auto digest =
        Sha256({reinterpret_cast<const std::uint8_t*>(canonical.data()), canonical.size()});
    Require(digest == expectedSha256, "world content digest mismatch " + digest);
    return kit;
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}

void ValidateAssetKitManifest(std::string_view manifest) try {
    WorldContentKit kit;
    LoadParts(kit, Parse(manifest), nullptr, {[](std::string_view) {
                  return true;
              }});
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}

std::string AssetKitDigest(std::string_view manifest) try {
    const auto canonical = Parse(manifest).dump();
    return Sha256({reinterpret_cast<const std::uint8_t*>(canonical.data()), canonical.size()});
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}

WorldContentKit LoadAssetKit(std::string_view manifest,
                             const KitGlbs& glbs,
                             std::string_view expectedSha256,
                             const KitLoadOptions& options) try {
    WorldContentKit kit;
    const auto assets = Parse(manifest);
    Require(assets.is_object() && assets.contains("schema") &&
                JsonEquals(assets.at("schema"), kSchemaV2),
            "asset kit entry point needs the v2 schema");
    LoadParts(kit, assets, &glbs, options);
    const auto digest = AssetKitDigest(manifest);
    Require(digest == expectedSha256, "asset kit digest mismatch " + digest);
    return kit;
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}

WorldContentKit MergeKitBundles(std::span<const WorldContentKit> bundles) {
    Require(!bundles.empty(), "no bundles to merge");
    const auto& first = bundles.front();
    Require(first.schemaVersion == 2, "only v2 kits can be split");
    Require(bundles.size() == first.bundle.count, "bundle count mismatch");
    std::set<std::uint32_t> indices;
    WorldContentKit merged;
    merged.schemaVersion = 2;
    merged.kitId = first.kitId;
    Names sounds;
    for (const auto& bundle : bundles) {
        Require(bundle.kitId == first.kitId, "bundle kit_id mismatch");
        Require(bundle.schemaVersion == 2 && bundle.bundle.count == first.bundle.count,
                "bundle count mismatch");
        Require(indices.insert(bundle.bundle.index).second, "duplicate bundle index");
        for (const auto& [name, digest] : bundle.glbDigests) {
            const auto [it, inserted] = merged.glbDigests.emplace(name, digest);
            Require(inserted || it->second == digest, "bundle GLB digest conflict " + name);
        }
        for (const auto& [name, digest] : bundle.fractureSidecarDigests) {
            const auto [it, inserted] = merged.fractureSidecarDigests.emplace(name, digest);
            Require(inserted || it->second == digest,
                    "bundle fracture sidecar digest conflict " + name);
        }
        merged.speciesVariants.insert(bundle.speciesVariants.begin(), bundle.speciesVariants.end());
        merged.librarySlots.insert(bundle.librarySlots.begin(), bundle.librarySlots.end());
        for (const auto& [id, part] : bundle.parts) {
            Require(merged.parts.emplace(id, part).second, "duplicate part " + id);
            if (!part.soundId.empty())
                Require(sounds.insert(part.soundId).second, "duplicate sound_id " + part.soundId);
        }
    }
    Require(indices.size() == first.bundle.count && *indices.rbegin() + 1 == first.bundle.count,
            "missing bundle index");
    return merged;
}

void WorldContentKit::loadVariationSets(std::string_view sidecar) try {
    Require(bundle.count == 1, "merge bundles before variation binding");
    const auto data = Parse(sidecar);
    Fields(data, {"schema", "kit_id", "sets", "bindings"});
    Require(data.at("schema") == "luminumbra.variation_set.v1", "unsupported variation schema");
    Require(data.at("kit_id") == kitId, "variation kit_id mismatch");
    const auto& rows = data.at("sets");
    Require(rows.is_array() && !rows.empty(), "expected variation sets");
    VariationSets candidate;
    for (const auto& row : rows) {
        Fields(row, {"id", "pool", "tint_ramp", "wear_range", "scale_range", "season_ramp"});
        Require(row.at("id").is_string(), "invalid id");
        const auto id = Id(row, "id");
        Require(!candidate.sets.contains(id), "duplicate variation set " + id);
        candidate.sets.emplace(id, std::make_shared<const VariationSet>(LoadVariation(*this, row)));
    }

    const auto& bindings = data.at("bindings");
    FieldsOptional(bindings, {}, {"cover", "canopy", "vignette_slots", "loot", "soundscape"});
    const auto bind = [&](const char* group, VariationPools& output) {
        if (!bindings.contains(group))
            return;
        const auto& refs = bindings.at(group);
        Require(refs.is_object(), "expected variation bindings");
        for (const auto& [key, ref] : refs.items()) {
            Require(Identifier(key), "invalid variation binding");
            Require(ref.is_string() && Identifier(ref.get_ref<const std::string&>()),
                    "invalid variation set reference");
            const auto& id = ref.get_ref<const std::string&>();
            const auto found = candidate.sets.find(id);
            Require(found != candidate.sets.end(), "unknown variation set " + id);
            output.emplace(key, found->second);
        }
    };
    bind("cover", candidate.cover);
    bind("canopy", candidate.canopy);
    bind("vignette_slots", candidate.vignetteSlots);
    bind("loot", candidate.loot);
    bind("soundscape", candidate.soundscape);
    variations = std::move(candidate);
} catch (const Json::exception&) {
    // Includes invalid tokens such as NaN and numbers outside binary64.
    throw std::invalid_argument("invalid variation JSON");
}

PartSounds
LoadPartSounds(const WorldContentKit& kit, std::string_view sidecar, std::string_view bank) try {
    const auto document = Parse(sidecar);
    Fields(document, {"schema", "kit_id", "material_version", "acoustic_version", "bindings"});
    Require(document.at("schema") == "luminumbra.part_sound.v1", "unsupported part sound schema");
    Require(document.at("kit_id") == kit.kitId, "sound kit_id mismatch");
    CheckVersions(document);

    const auto metadata = Parse(bank);
    const auto& events = metadata.at("events");
    Require(metadata.at("bank_id") == "sfx_main" && events.is_object(), "invalid SFX bank");
    const auto& rows = document.at("bindings");
    Require(rows.is_array(), "expected sound bindings");
    // Props take their audio from the physical material, so only surface and scatter parts
    // carry a sound_id and take part in the binding join.
    std::map<std::string, std::string> partIds;
    for (const auto& [id, part] : kit.parts)
        if (part.kind != "prop")
            partIds.emplace(part.soundId, id);

    PartSounds result;
    for (const auto& row : rows) {
        Fields(row, {"sound_id", "acoustic_class", "event"});
        const auto sound = Id(row, "sound_id");
        const auto found = partIds.find(sound);
        Require(found != partIds.end(), "orphan sound_id " + sound);
        const auto& id = found->second;
        const auto& part = kit.parts.at(id);
        const auto kind = Id(row, "acoustic_class");
        const bool contact = part.kind == "surface";
        Require(kind == (contact ? "contact" : "rustle"), "invalid acoustic class " + id);
        const auto key = Id(row, "event");
        Require(events.contains(key), "orphan event " + key);
        const auto& event = events.at(key);
        Require(event.is_object() && event.value("is_3d", false) && !event.value("is_2d", false),
                "non-spatial event " + key);
        const auto& files = event.at("files");
        Require(files.is_array() && !files.empty() &&
                    std::all_of(files.begin(),
                                files.end(),
                                [](const Json& file) {
                                    return file.is_string() &&
                                           !file.get_ref<const std::string&>().empty();
                                }),
                "invalid recording metadata " + key);
        const auto cls = contact ? AcousticClass::Contact : AcousticClass::Rustle;
        Require(result.emplace(id, PartSound{sound, key, cls, part.lodGlbs.size()}).second,
                "duplicate sound binding " + sound);
    }
    for (const auto& [id, part] : kit.parts)
        Require(part.kind == "prop" || result.contains(id),
                "missing sound binding " + part.soundId);
    return result;
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}
} // namespace Luminumbra::Client::App
