#include "WorldContentKit.h"

#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/authoring/StaticMeshFormat.h"
#include "luminumbra_common/authoring/StaticPropLod.h"
#include "luminumbra_common/core/JsonCompare.h"
#include "luminumbra_common/destruction/FractureSet.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

namespace Luminumbra::Client::App {
std::size_t KitPart::TriangleLimit(std::size_t level) const {
    constexpr std::array<std::size_t, 4> placed{12000, 7200, 4200, 2400};
    constexpr std::array<std::size_t, 4> inHand{30000, 18000, 10500, 6000};
    if (level == 0 && plantGrowth) {
        for (const auto& stage : plantGrowth->stages) {
            if (stage.stage == "adult") {
                return stage.closeupTriangles.value_or(placed.front());
            }
        }
    }
    if (level == 4)
        return 600;
    return (held ? inHand : placed).at(level) * (hero ? 2U : 1U);
}

namespace {
using Json = nlohmann::json;
using Luminumbra::Core::JsonEquals;
using Names = std::set<std::string>;
using Authoring::Detail::Sha256;

using Authoring::KitJson::Fields;
using Authoring::KitJson::FieldsOptional;
using Authoring::KitJson::Id;
using Authoring::KitJson::Identifier;
using Authoring::KitJson::Number;
using Authoring::KitJson::Parse;
using Authoring::KitJson::Require;
using Authoring::KitJson::Vec3;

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

struct KitLods {
    bool v2;
    const Json& files;
    Names& usedFiles;
    Names& lodFiles;

    void Load(const Json& lods, const std::string& id, auto& entry) const {
        Require(lods.is_array() && !lods.empty() && lods.size() <= (v2 ? 5U : 4U),
                "invalid LOD count " + id);
        double previous = 0;
        for (const auto& lod : lods) {
            Require(!lod.contains("sound_id"), "per-LOD sound change " + id);
            if (v2) {
                FieldsOptional(lod, {"level", "glb"}, {"max_deviation_m"});
            } else {
                Fields(lod, {"level", "glb"});
            }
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
    }
};

struct StageLimit {
    const char* name;
    std::size_t triangles;
    std::size_t mib;
};

constexpr auto kStageLimits = std::to_array<StageLimit>({
    {"sprout", 1200, 1},
    {"young", 4000, 2},
    {"adult", 12000, 4},
    {"old", 10000, 4},
    {"dead", 6000, 3},
});

KitPlantGrowth LoadPlantGrowth(const Json& part, const std::string& id, const KitLods& reader) {
    const auto& object = part.at("plant_growth");
    Fields(object, {"schema", "root", "up", "texture_page", "grows", "stages"});
    Require(object.at("schema") == "luminumbra.plant_growth.v1", "invalid plant_growth schema");
    (void)Vec3(object.at("root"), 0, 0, "plant root");
    Require(object.at("up") == "+Y", "invalid plant up");
    KitPlantGrowth growth;
    Require(object.at("texture_page").is_string(), "invalid texture_page");
    growth.texturePage = Id(object, "texture_page");
    Require(object.at("grows").is_boolean(), "grows must be a boolean");
    growth.grows = object.at("grows").get<bool>();
    const auto& stages = object.at("stages");
    Require(stages.is_array() && stages.size() == kStageLimits.size(),
            "expected five plant stages");
    Names seen;
    for (const auto& row : stages) {
        FieldsOptional(row, {"stage", "lods"}, {"closeup_triangles", "closeup_reason"});
        auto& stage = growth.stages.emplace_back();
        stage.stage = kStageLimits.at(growth.stages.size() - 1).name;
        Require(row.at("stage") == stage.stage, "expected plant stage " + stage.stage);
        if (row.contains("closeup_triangles") || row.contains("closeup_reason")) {
            Require(stage.stage == "adult" || stage.stage == "old",
                    "closeup requires adult or old");
            const auto cap = row.value("closeup_triangles", Json(nullptr));
            Require(cap.is_number_unsigned() && cap >= 1 && cap <= 20000,
                    "invalid closeup_triangles");
            stage.closeupTriangles = cap.get<std::size_t>();
            Require(row.contains("closeup_reason") && row.at("closeup_reason").is_string(),
                    "invalid closeup_reason");
            stage.closeupReason = row.at("closeup_reason").get<std::string>();
            Require(stage.closeupReason.find_first_not_of(" \t\r\n\f\v") != std::string::npos,
                    "invalid closeup_reason");
        }
        reader.Load(row.at("lods"), id + " " + stage.stage, stage);
        Require(stage.lodGlbs.size() == part.at("lods").size(),
                "plant LOD count mismatch " + stage.stage);
        if (stage.stage == "adult") {
            Require(row.at("lods") == part.at("lods"), "adult LOD mismatch");
        }
        for (const auto& name : stage.lodGlbs) {
            Require(seen.insert(name).second, "repeated plant GLB " + stage.stage);
        }
    }
    return growth;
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

// Profile validation owns pixel decoding. Reserve the uncompressed fallback without
// allocating any pixels, including the tail of non-square mip chains.
void MeasureTextures(const Json& doc, Bytes binary, KitGlbUsage& usage) {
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
        auto width = Word(data, isPng ? 16 : 20, isPng);
        auto height = Word(data, isPng ? 20 : 24, isPng);
        Require(width && height, "invalid map");
        usage.textureEdge = std::max({usage.textureEdge, width, height});
        for (;;) {
            const auto pixels = static_cast<std::uint64_t>(width) * height;
            Require(pixels <= (UINT64_MAX - usage.textureBytes) / 4, "texture size overflow");
            usage.textureBytes += pixels * 4;
            if (width == 1 && height == 1)
                break;
            width = std::max(1u, width / 2);
            height = std::max(1u, height / 2);
        }
    }
}

// Mesh accessors describe local draws. Traverse the selected scene to charge every instance,
// including nodes that reference the same mesh and excluding unselected library meshes.
std::uint64_t IndexedTriangles(const Json& doc, std::vector<std::size_t>* selected = nullptr) {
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
        if (selected) {
            selected->push_back(i);
        }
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

struct DetailGlb {
    Json doc;
    Bytes binary;
};

DetailGlb ReadDetail(Bytes bytes, const std::string& name) try {
    Require(bytes.size() >= 28 && Word(bytes, 0) == 0x46546c67 && Word(bytes, 4) == 2 &&
                Word(bytes, 8) == bytes.size() && Word(bytes, 16) == 0x4e4f534a,
            "invalid GLB");
    const auto size = Word(bytes, 12);
    Require(size <= bytes.size() - 28, "invalid GLB");
    auto doc = Parse({reinterpret_cast<const char*>(bytes.data() + 20), size});
    const auto bin = bytes.subspan(20 + size);
    Require(Word(bin, 4) == 0x004e4942 && Word(bin, 0) == bin.size() - 8, "invalid GLB");
    return {std::move(doc), bin.subspan(8)};
} catch (const std::exception&) {
    throw std::invalid_argument("invalid detail GLB " + name);
}

std::uint64_t MeasureTriangles(Bytes bytes, const std::string& name) try {
    return IndexedTriangles(ReadDetail(bytes, name).doc);
} catch (const std::exception&) {
    throw std::invalid_argument("invalid detail GLB " + name);
}

// A view into the pinned BIN chunk. Validate the entire strided range before any read.
struct PlantStream {
    Bytes bytes;
    std::size_t count;
    std::size_t stride;

    double Float(std::size_t vertex, std::size_t lane = 0) const {
        return std::bit_cast<float>(Word(bytes, vertex * stride + lane * 4));
    }
};

const Json& Accessor(const Json& doc, const Json& ref) {
    Require(ref.is_number_unsigned(), "attribute.accessor");
    const auto& accessors = doc.at("accessors");
    Require(accessors.is_array() && ref < accessors.size(), "accessor.reference");
    return accessors.at(Index(ref));
}

PlantStream
Stream(const DetailGlb& glb, const Json& accessor, std::size_t lanes, std::size_t width) {
    const auto& view = glb.doc.at("bufferViews").at(Index(accessor.at("bufferView")));
    const auto start = view.contains("byteOffset") ? Index(view.at("byteOffset")) : 0;
    const auto offset = accessor.contains("byteOffset") ? Index(accessor.at("byteOffset")) : 0;
    const auto length = Index(view.at("byteLength"));
    const auto count = Index(accessor.at("count"));
    const auto element = width * lanes;
    const auto stride = view.contains("byteStride") ? Index(view.at("byteStride")) : element;
    Require(Index(view.at("buffer")) == 0 && start % width == 0 && offset % width == 0 &&
                stride >= element &&
                (!view.contains("byteStride") || (stride <= 252 && stride % 4 == 0)) &&
                start <= glb.binary.size() && length <= glb.binary.size() - start &&
                offset <= length && element <= length - offset && count > 0 &&
                count - 1 <= (length - offset - element) / stride,
            "accessor.data");
    return {glb.binary.subspan(start + offset, length - offset), count, stride};
}

PlantStream FloatStream(const DetailGlb& glb,
                        const Json& attributes,
                        const std::string& key,
                        std::size_t lanes) {
    const auto& accessor = Accessor(glb.doc, attributes.at(key));
    Require(accessor.at("type") == (lanes == 3 ? "VEC3" : "VEC2") &&
                Index(accessor.at("componentType")) == 5126,
            "accessor.format");
    const auto stream = Stream(glb, accessor, lanes, 4);
    for (std::size_t i = 0; i < stream.count; ++i) {
        for (std::size_t j = 0; j < lanes; ++j) {
            Require(std::isfinite(stream.Float(i, j)), "accessor.non_finite");
        }
    }
    return stream;
}

void CheckPlantIndices(const DetailGlb& glb, const Json& ref, std::size_t vertices) {
    const auto& accessor = Accessor(glb.doc, ref);
    const auto type = Index(accessor.at("componentType"));
    Require(accessor.at("type") == "SCALAR" && (type == 5121 || type == 5123 || type == 5125),
            "accessor.format");
    const auto width = type == 5121 ? 1U : type == 5123 ? 2U : 4U;
    const auto stream = Stream(glb, accessor, 1, width);
    for (std::size_t i = 0; i < stream.count; ++i) {
        std::uint32_t vertex = 0;
        for (std::size_t j = 0; j < width; ++j) {
            vertex = (vertex << 8) | stream.bytes[i * stream.stride + width - 1 - j];
        }
        Require(vertex < vertices, "index.range");
    }
}

struct PlantPrimitive {
    PlantStream positions;
    std::optional<PlantStream> order;
};

PlantPrimitive ReadPlantPrimitive(const DetailGlb& glb, const Json& row, bool grows) {
    Require(!row.contains("targets"), "primitive.morph_targets");
    const auto& attrs = row.at("attributes");
    for (const auto& item : attrs.items()) {
        const auto& key = item.key();
        Require(!key.starts_with("JOINTS_") && !key.starts_with("WEIGHTS_"), "plant.skin");
        Require(!key.starts_with('_') || key == "_WIND" || key == "_GROWTH_ORDER",
                "attribute.custom");
    }
    Require(attrs.contains("POSITION"), "attribute.position");
    Require(attrs.contains("NORMAL"), "attribute.normal");
    PlantPrimitive result{FloatStream(glb, attrs, "POSITION", 3), std::nullopt};
    const auto count = result.positions.count;
    std::string uv = "TEXCOORD_0";
    if (row.contains("material")) {
        const auto slot = Index(row.at("material"));
        Require(glb.doc.contains("materials") && slot < glb.doc.at("materials").size(),
                "material.slot");
        const auto& material = glb.doc.at("materials").at(slot);
        if (material.contains("pbrMetallicRoughness")) {
            const auto& pbr = material.at("pbrMetallicRoughness");
            if (pbr.contains("baseColorTexture")) {
                const auto& texture = pbr.at("baseColorTexture");
                if (texture.contains("texCoord")) {
                    uv = "TEXCOORD_" + std::to_string(Index(texture.at("texCoord")));
                }
            }
        }
    }
    Require(attrs.contains(uv), "attribute.texcoord");
    Require(FloatStream(glb, attrs, "NORMAL", 3).count == count &&
                FloatStream(glb, attrs, uv, 2).count == count,
            "attribute.count");
    Require(attrs.contains("_GROWTH_ORDER") == grows,
            grows ? "plant.order_missing" : "plant.order_forbidden");
    if (grows) {
        const auto& order = Accessor(glb.doc, attrs.at("_GROWTH_ORDER"));
        Require(order.contains("type") && order.at("type") == "SCALAR" &&
                    order.contains("componentType") &&
                    order.at("componentType").is_number_unsigned() &&
                    order.at("componentType") == 5126,
                "plant.order_format");
        if (order.contains("normalized")) {
            const auto& flag = order.at("normalized");
            Require(flag.is_boolean() && !flag.get<bool>(), "plant.order_normalized");
        }
        Require(order.contains("count") && order.at("count").is_number_unsigned() &&
                    order.at("count") == count,
                "plant.order_count");
        const auto stream = Stream(glb, order, 1, 4);
        for (std::size_t i = 0; i < count; ++i) {
            Require(Authoring::ValidGrowthOrder(static_cast<float>(stream.Float(i))),
                    "plant.order_range");
        }
        result.order = stream;
    }
    Require(attrs.contains("_WIND"), "attribute.wind_missing");
    const auto& wind = Accessor(glb.doc, attrs.at("_WIND"));
    Require(wind.at("type") == "VEC4" && Index(wind.at("componentType")) == 5121,
            "accessor.format");
    Require(wind.contains("normalized") && wind.at("normalized").is_boolean() &&
                wind.at("normalized").get<bool>(),
            "attribute.wind_normalized");
    Require(Stream(glb, wind, 4, 1).count == count, "attribute.count");
    CheckPlantIndices(glb, row.at("indices"), count);
    return result;
}

// Column-major glTF transforms, matching kit_geometry.matrix and scene.
using PlantMatrix = std::array<double, 16>;
constexpr auto kIdentity = std::to_array<double>({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});

PlantMatrix LocalMatrix(const Json& node) {
    constexpr double limit = 3.4028234663852886e38;
    if (node.contains("matrix")) {
        const auto& values = node.at("matrix");
        Require(!node.contains("scale") && !node.contains("translation") &&
                    !node.contains("rotation") && values.is_array() && values.size() == 16,
                "scene.transform");
        PlantMatrix m{};
        for (std::size_t i = 0; i < m.size(); ++i) {
            m[i] = Number(values.at(i), -limit, limit, "matrix");
        }
        Require(m[3] == 0 && m[7] == 0 && m[11] == 0 && m[15] == 1, "scene.transform");
        const auto det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[4] * (m[1] * m[10] - m[2] * m[9]) +
                         m[8] * (m[1] * m[6] - m[2] * m[5]);
        Require(det != 0, "scene.transform");
        return m;
    }
    const auto scale = node.contains("scale") ? Vec3(node.at("scale"), -limit, limit, "scale")
                                              : std::to_array<double>({1, 1, 1});
    Require(scale[0] != 0 && scale[1] != 0 && scale[2] != 0, "scene.transform");
    const auto t = node.contains("translation")
                       ? Vec3(node.at("translation"), -limit, limit, "translation")
                       : KitVec3{};
    auto q = std::to_array<double>({0, 0, 0, 1});
    if (node.contains("rotation")) {
        const auto& values = node.at("rotation");
        Require(values.is_array() && values.size() == q.size(), "scene.transform");
        for (std::size_t i = 0; i < q.size(); ++i) {
            q[i] = Number(values.at(i), -limit, limit, "rotation");
        }
    }
    const auto [x, y, z, w] = q;
    Require(std::abs(x * x + y * y + z * z + w * w - 1) <= 1e-5, "scene.rotation");
    const auto [a, b, c] = scale;
    return std::to_array<double>({
        (1 - 2 * y * y - 2 * z * z) * a,
        (2 * x * y + 2 * z * w) * a,
        (2 * x * z - 2 * y * w) * a,
        0,
        (2 * x * y - 2 * z * w) * b,
        (1 - 2 * x * x - 2 * z * z) * b,
        (2 * y * z + 2 * x * w) * b,
        0,
        (2 * x * z + 2 * y * w) * c,
        (2 * y * z - 2 * x * w) * c,
        (1 - 2 * x * x - 2 * y * y) * c,
        0,
        t[0],
        t[1],
        t[2],
        1,
    });
}

PlantMatrix Compose(const PlantMatrix& parent, const PlantMatrix& local) {
    PlantMatrix result{};
    for (std::size_t i = 0; i < result.size(); ++i) {
        for (std::size_t j = 0; j < 4; ++j) {
            result[i] += parent[4 * j + i % 4] * local[i - i % 4 + j];
        }
        Require(std::isfinite(result[i]), "node.transform");
    }
    return result;
}

struct PlantBounds {
    KitVec3 low{}, high{};
    bool empty = true;

    void Include(const KitVec3& point) {
        for (std::size_t i = 0; i < point.size(); ++i) {
            low[i] = empty ? point[i] : std::min(low[i], point[i]);
            high[i] = empty ? point[i] : std::max(high[i], point[i]);
        }
        empty = false;
    }

    Point2 Size() const {
        return {high[1] - low[1], std::max(high[0] - low[0], high[2] - low[2])};
    }

    bool Matches(const PlantBounds& previous) const {
        if (empty || previous.empty) {
            return false;
        }
        // Any intersection means one uniform scale puts both dimensions within 25%.
        const auto before = previous.Size();
        const auto now = Size();
        double minimum = 0;
        double maximum = std::numeric_limits<double>::infinity();
        for (std::size_t i = 0; i < now.size(); ++i) {
            if (now[i] == 0 || before[i] == 0) {
                if (now[i] != before[i]) {
                    return false;
                }
            } else {
                minimum = std::max(minimum, 0.75 * before[i] / now[i]);
                maximum = std::min(maximum, 1.25 * before[i] / now[i]);
            }
        }
        return minimum <= maximum;
    }
};

struct PlantModel {
    std::uint64_t triangles = 0;
    Json slots = Json::array();
    Json page = Json::array();
    PlantBounds finished, initial;

    void Include(const std::vector<PlantPrimitive>& mesh, const PlantMatrix& matrix) {
        for (const auto& primitive : mesh) {
            const auto& positions = primitive.positions;
            for (std::size_t i = 0; i < positions.count; ++i) {
                KitVec3 point{};
                for (std::size_t j = 0; j < point.size(); ++j) {
                    point[j] = matrix[j] * positions.Float(i) +
                               matrix[4 + j] * positions.Float(i, 1) +
                               matrix[8 + j] * positions.Float(i, 2) + matrix[12 + j];
                    Require(std::isfinite(point[j]), "node.transform");
                }
                finished.Include(point);
                if (primitive.order && primitive.order->Float(i) == 0) {
                    initial.Include(point);
                }
            }
        }
    }
};

void MeasurePlantScene(PlantModel& model, const DetailGlb& glb, bool grows) {
    const auto& doc = glb.doc;
    Require(!doc.contains("skins") || doc.at("skins").empty(), "plant.skin");
    Require(!doc.contains("animations") ||
                (doc.at("animations").is_array() && doc.at("animations").empty()),
            "animation.static");
    Require(!doc.contains("nodes") || doc.at("nodes").is_array(), "scene.hierarchy");
    Require(!doc.contains("scenes") || doc.at("scenes").is_array(), "scene.hierarchy");
    Require(!doc.contains("scene") || (doc.contains("scenes") && !doc.at("scenes").empty()),
            "scene.ambiguous");
    Require(doc.at("meshes").is_array() && !doc.at("meshes").empty(), "mesh.missing");
    for (const auto& accessor : doc.at("accessors")) {
        Require(accessor.is_object(), "accessor.invalid");
        Require(!accessor.contains("sparse"), "accessor.sparse");
    }
    std::vector<std::vector<PlantPrimitive>> meshes;
    for (const auto& mesh : doc.at("meshes")) {
        Require(!mesh.contains("weights"), "plant.morph");
        Require(mesh.at("primitives").is_array() && !mesh.at("primitives").empty(),
                "primitive.missing");
        auto& primitives = meshes.emplace_back();
        for (const auto& row : mesh.at("primitives")) {
            primitives.push_back(ReadPlantPrimitive(glb, row, grows));
        }
    }
    std::vector<std::size_t> selected;
    model.triangles = IndexedTriangles(doc, &selected);
    if (selected.empty()) {
        for (const auto& mesh : meshes) {
            model.Include(mesh, kIdentity);
        }
        return;
    }
    const auto& nodes = doc.at("nodes");
    std::vector<std::optional<std::size_t>> parents(nodes.size());
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto& node = nodes.at(i);
        Require(node.is_object(), "scene.hierarchy");
        Require(!node.contains("skin"), "plant.skin");
        Require(!node.contains("weights"), "plant.morph");
        if (node.contains("children")) {
            Require(node.at("children").is_array(), "scene.hierarchy");
            for (const auto& child : node.at("children")) {
                auto& parent = parents.at(Index(child));
                Require(!parent, "scene.hierarchy");
                parent = i;
            }
        }
    }
    std::map<std::size_t, PlantMatrix> world;
    for (const auto i : selected) {
        const auto& node = nodes.at(i);
        auto matrix = LocalMatrix(node);
        if (const auto parent = parents.at(i)) {
            Require(world.contains(*parent), "scene.hierarchy");
            matrix = Compose(world.at(*parent), matrix);
        } else {
            Require(matrix[12] == 0 && matrix[13] == 0 && matrix[14] == 0, "plant.root");
            Require(matrix[4] == 0 && matrix[6] == 0 && matrix[5] > 0, "plant.up");
        }
        world.emplace(i, matrix);
        if (node.contains("mesh")) {
            model.Include(meshes.at(Index(node.at("mesh"))), matrix);
        }
    }
}

PlantModel ReadPlant(Bytes bytes, const std::string& name, const KitPlantGrowth& growth) {
    auto glb = ReadDetail(bytes, name);
    const auto& doc = glb.doc;
    PlantModel model;
    try {
        const std::string_view text(reinterpret_cast<const char*>(bytes.data() + 20),
                                    Word(bytes, 12));
        Require(!Authoring::KitJson::HasEscapedKey(text), "glb.escaped_key");
        if (growth.grows) {
            // A compressed view can override valid fallback bytes, even on a draw
            // omitted by --primitive. Refuse before interpreting either buffer.
            for (const auto& view : doc.at("bufferViews")) {
                Require(!view.contains("extensions") ||
                            !view.at("extensions").contains("EXT_meshopt_compression"),
                        "plant.order_compressed");
            }
        }
        Require(bytes.size() % 4 == 0 && Word(bytes, 12) % 4 == 0 &&
                    doc.at("asset").at("version") == "2.0" && doc.at("buffers").is_array() &&
                    doc.at("buffers").size() == 1 && !doc.at("buffers").front().contains("uri"),
                "glb.invalid");
        const auto length = Index(doc.at("buffers").front().at("byteLength"));
        Require(length <= glb.binary.size(), "glb.invalid");
        const auto& asset = doc.at("asset");
        if (asset.contains("extras") && asset.at("extras").contains("texture_page")) {
            Require(asset.at("extras").at("texture_page") == growth.texturePage,
                    "plant.texture_page");
        }
        Json images = Json::array();
        if (doc.contains("images")) {
            for (const auto& image : doc.at("images")) {
                const auto& view = doc.at("bufferViews").at(Index(image.at("bufferView")));
                const auto start = view.contains("byteOffset") ? Index(view.at("byteOffset")) : 0;
                const auto size = Index(view.at("byteLength"));
                Require(start <= length && size <= length - start, "invalid map");
                images.push_back(Sha256(glb.binary.subspan(start, size)));
            }
        }
        Json bindings = Json::array();
        if (doc.contains("materials")) {
            Require(doc.at("materials").is_array(), "material.invalid");
            for (const auto& row : doc.at("materials")) {
                Require(row.is_object() && (!row.contains("name") || row.at("name").is_string()),
                        "material.invalid");
                const auto extras = row.value("extras", Json::object());
                model.slots.push_back(Json::array(
                    {row.value("name", ""), extras.value("luminumbra_matlib", Json(nullptr))}));
                const auto pbr = row.value("pbrMetallicRoughness", Json::object());
                bindings.push_back(Json::array({
                    pbr.value("baseColorTexture", Json(nullptr)),
                    pbr.value("metallicRoughnessTexture", Json(nullptr)),
                    row.value("normalTexture", Json(nullptr)),
                    row.value("occlusionTexture", Json(nullptr)),
                    row.value("emissiveTexture", Json(nullptr)),
                }));
            }
        }
        model.page = Json::array({images, doc.value("textures", Json::array()), bindings});
        glb.binary = glb.binary.first(length);
        MeasurePlantScene(model, glb, growth.grows);
    } catch (const std::invalid_argument& error) {
        throw std::invalid_argument(name + ": " + error.what());
    } catch (const std::exception&) {
        throw std::invalid_argument("invalid detail GLB " + name);
    }
    return model;
}

void CheckPartDetail(const KitPart& part,
                     const std::string& id,
                     std::size_t level,
                     std::uint64_t triangles,
                     const KitGlbUsage& usage) {
    const auto where = id + " LOD" + std::to_string(level) + " limit ";
    if (part.prop || level == 4) {
        const auto cap = part.TriangleLimit(level);
        Require(triangles <= cap && (level != 4 || triangles > 0),
                "triangle budget exceeded " + where + std::to_string(cap));
    }
    if (part.held || !part.hero) {
        // Placed sets use density, with the 4k threshold reserved for heroes.
        const auto edge = part.held ? (part.hero ? 4096U : 2048U) : 4096U - 1;
        Require(usage.textureEdge <= edge,
                "texture budget exceeded " + where + std::to_string(edge));
    }
}

void CheckPlants(WorldContentKit& kit, const Json& manifest, const KitGlbs* glbs) {
    Names trees;
    if (manifest.contains("tree_species")) {
        for (const auto& anchor : kit.treeSpecies) {
            const auto& variants = kit.speciesVariants.at(anchor);
            trees.insert(variants.begin(), variants.end());
        }
    }
    std::map<std::tuple<std::string, bool, std::string>, PlantModel> models;
    for (auto& [id, part] : kit.parts) {
        if (!part.plantGrowth) {
            continue;
        }
        auto& growth = *part.plantGrowth;
        const PlantModel* reference = nullptr;
        std::vector<PlantBounds> previous(part.lodGlbs.size());
        for (std::size_t i = 0; i < growth.stages.size(); ++i) {
            const auto& stage = growth.stages.at(i);
            Require(!stage.closeupTriangles || trees.contains(id), "closeup requires tree_species");
            if (!glbs) {
                continue;
            }
            const auto limit = kStageLimits.at(i);
            const auto normal = limit.triangles;
            const auto caps = std::to_array<std::size_t>({
                stage.closeupTriangles.value_or(normal),
                normal * 60 / 100,
                normal * 35 / 100,
                normal * 20 / 100,
                Authoring::kLod4MaxTriangles,
            });
            for (std::size_t level = 0; level < stage.lodGlbs.size(); ++level) {
                const auto& name = stage.lodGlbs.at(level);
                const auto bytes = glbs->at(name);
                const auto where = id + " " + stage.stage + " LOD" + std::to_string(level);
                if (level == 0) {
                    const auto maxBytes = (stage.closeupTriangles ? 6 : limit.mib) * 1024 * 1024;
                    Require(bytes.size() <= maxBytes,
                            "byte budget exceeded " + where + " limit " + std::to_string(maxBytes));
                }
                const auto key = std::make_tuple(name, growth.grows, growth.texturePage);
                if (!models.contains(key)) {
                    models.emplace(key, ReadPlant(bytes, name, growth));
                }
                const auto& model = models.at(key);
                const auto cap = caps.at(level);
                Require(model.triangles > 0 && model.triangles <= cap,
                        "triangle budget exceeded " + where + " limit " + std::to_string(cap));
                CheckPartDetail(part, id, level, model.triangles, kit.glbUsage.at(name));
                if (!reference) {
                    reference = &model;
                }
                Require(model.slots == reference->slots, "plant material slots mismatch " + where);
                Require(model.page == reference->page, "plant texture page mismatch " + where);
                if (growth.grows && i > 0 && !model.initial.Matches(previous.at(level))) {
                    growth.warnings.push_back("plant initial bounds differ by over 25% " + where);
                }
                previous.at(level) = model.finished;
            }
        }
    }
}

void CheckDetails(const Json& parts, const WorldContentKit& kit, const KitGlbs& glbs) {
    std::map<std::string, std::uint64_t> cache;
    for (const auto& row : parts) {
        const auto& id = row.at("id").get_ref<const std::string&>();
        const auto& part = kit.parts.at(id);
        if (part.plantGrowth) {
            continue; // The stage checks include the adult.
        }
        for (std::size_t level = 0; level < part.lodGlbs.size(); ++level) {
            const auto& name = part.lodGlbs[level];
            if (!cache.contains(name)) {
                cache.emplace(name, MeasureTriangles(glbs.at(name), name));
            }
            CheckPartDetail(part, id, level, cache.at(name), kit.glbUsage.at(name));
        }
    }
}

void LoadSpecies(WorldContentKit& kit, const Json& manifest) {
    Names used;
    if (manifest.contains("species_variants")) {
        const auto& groups = manifest.at("species_variants");
        Require(groups.is_object(), "expected species_variants object");
        for (const auto& [anchor, ids] : groups.items()) {
            Require(Identifier(anchor), "invalid variant anchor");
            Require(ids.is_array() && !ids.empty() && ids.size() <= 5,
                    "species " + anchor + " needs 1 to 5 variants");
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
    if (manifest.contains("tree_species")) {
        const auto& trees = manifest.at("tree_species");
        Require(trees.is_array(), "invalid tree_species");
        for (const auto& tree : trees) {
            Require(tree.is_string(), "invalid tree_species");
            const auto& id = tree.get_ref<const std::string&>();
            Require(kit.speciesVariants.contains(id) && kit.treeSpecies.insert(id).second,
                    "invalid tree_species");
        }
    } else {
        // Unclassified species retain the original vegetation minimum.
        for (const auto& [anchor, ids] : kit.speciesVariants)
            kit.treeSpecies.insert(anchor);
    }
    if (kit.schemaVersion == 2) {
        for (const auto& [id, part] : kit.parts) {
            Require(part.kind != "scatter" || used.contains(id),
                    "species " + id + " has one part and needs 3 to 5 variants");
        }
    }
}

using Findings = std::vector<std::string>;

void RequireVariety(const Findings& findings) {
    if (findings.empty())
        return;
    std::string message;
    for (const auto& finding : findings) {
        if (!message.empty())
            message += '\n';
        message += finding;
    }
    throw std::invalid_argument(message);
}

void CheckMaterials(const WorldContentKit& kit, Findings& findings) {
    if (kit.librarySlots.empty())
        return;
    constexpr std::size_t untintedPartLimit = 4;
    std::map<std::string, std::size_t> counts;
    for (const auto& [id, part] : kit.parts) {
        Names untinted;
        const auto collect = [&](const std::string& file) {
            const auto slots = kit.librarySlots.find(file);
            if (slots == kit.librarySlots.end())
                return;
            for (const auto& slot : slots->second) {
                if (!slot.macroTint)
                    untinted.insert(slot.id);
            }
        };
        if (part.plantGrowth) {
            for (const auto& stage : part.plantGrowth->stages) {
                for (const auto& file : stage.lodGlbs) {
                    collect(file);
                }
            }
        } else {
            for (const auto& file : part.lodGlbs) {
                collect(file);
            }
        }
        if (part.prop && !part.prop->fractureGlb.empty())
            collect(part.prop->fractureGlb);
        for (const auto& name : untinted)
            ++counts[name];
    }
    for (const auto& [name, count] : counts) {
        if (count > untintedPartLimit)
            findings.push_back("material " + name + " shared by " + std::to_string(count) +
                               " parts needs macro tint");
    }
}

Findings VarietyFindings(const WorldContentKit& kit,
                         const VariationSets& variations,
                         bool strictVariants = false) {
    Findings findings;
    for (const auto& [anchor, ids] : kit.speciesVariants) {
        if (kit.treeSpecies.contains(anchor) && ids.size() < 3)
            findings.push_back("species " + anchor + " needs 3 to 5 variants, found " +
                               std::to_string(ids.size()));
        else if (ids.size() < 2)
            findings.push_back("scatter " + anchor + " needs at least 2 variants");
    }
    if (kit.schemaVersion == 1) {
        for (const auto& [id, part] : kit.parts) {
            if (part.kind == "scatter")
                findings.push_back("species " + id + " has one part and needs 3 to 5 variants");
        }
    }
    if (strictVariants)
        RequireVariety(findings);
    if (kit.bundle.count == 1)
        CheckMaterials(kit, findings);

    // Bindings may share a large ordered pool. Count selectable members just once.
    std::map<const VariationSet*, std::ptrdiff_t> counts;
    for (const auto& [name, set] : variations.sets) {
        counts.emplace(set.get(),
                       std::count_if(set->pool.begin(), set->pool.end(), [](const auto& part) {
                           return part.weight > 0;
                       }));
    }
    const auto check = [&](const VariationPools& pools, const std::string& group, int minimum) {
        for (const auto& [key, set] : pools) {
            if (counts.at(set.get()) < minimum)
                findings.push_back(group + " " + key + " needs at least " +
                                   std::to_string(minimum) + " positive weights");
        }
    };
    check(variations.cover, "cover", 2);
    check(variations.canopy, "canopy", 3);
    check(variations.vignetteSlots, "vignette_slots", 2);
    for (const auto& [name, set] : variations.sets) {
        for (const auto& entry : set->pool) {
            const auto share = entry.weight / set->totalWeight;
            if (share > 0.6) {
                const auto percent = static_cast<int>(share * 100 + 0.5);
                auto message =
                    "pool " + name + " part " + entry.part + " exceeds 60% of total weight";
                if (percent > 60)
                    message += " (about " + std::to_string(percent) + "%)";
                findings.push_back(std::move(message));
            }
        }
    }
    if (kit.admission != KitAdmission::Mod)
        RequireVariety(findings);
    return findings;
}

Findings KitWarnings(const WorldContentKit& kit,
                     const VariationSets& variations,
                     bool strictVariants = false) {
    auto findings = VarietyFindings(kit, variations, strictVariants);
    for (const auto& item : kit.parts) {
        if (const auto& growth = item.second.plantGrowth) {
            findings.insert(findings.end(), growth->warnings.begin(), growth->warnings.end());
        }
    }
    return findings;
}

std::vector<KitLibrarySlot> InspectGlb(Bytes bytes, KitGlbUsage& usage, bool& hasGrowth) {
    usage.glbBytes = bytes.size();
    // Opaque inventory members have no GLB material table. Geometry and scene
    // validation remain with the kit profile and the native importer.
    const std::string_view glb(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (!glb.starts_with("glTF"))
        return {};
    Require(bytes.size() >= 20 && glb.substr(16, 4) == "JSON", "matlib.glb");
    const auto length = Word(bytes, 12);
    Require(length <= bytes.size() - 20, "matlib.glb");
    auto text = glb.substr(20, length);
    while (text.ends_with('\0'))
        text.remove_suffix(1);
    const auto document = Parse(text);
    Require(!Authoring::KitJson::HasEscapedKey(text), "glb.escaped_key");
    if (document.contains("meshes")) {
        for (const auto& mesh : document.at("meshes")) {
            if (!mesh.contains("primitives")) {
                continue;
            }
            for (const auto& row : mesh.at("primitives")) {
                if (row.contains("attributes") && row.at("attributes").contains("_GROWTH_ORDER")) {
                    hasGrowth = true;
                }
            }
        }
    }
    if (document.contains("images")) {
        const auto bin = bytes.subspan(20 + length);
        Require(bin.size() >= 8 && Word(bin, 4) == 0x004e4942 && Word(bin, 0) == bin.size() - 8,
                "invalid texture data");
        MeasureTextures(document, bin.subspan(8), usage);
    }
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
            {"bundle", "species_variants", "fracture_sidecars", "tree_species"});
    else
        Fields(manifest,
               {"schema", "kit_id", "material_version", "acoustic_version", "glbs", "parts"});
    Require(v2 || JsonEquals(manifest.at("schema"), kSchemaV1), "unsupported kit schema");
    kit.schemaVersion = v2 ? 2 : 1;
    kit.admission = options.admission;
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
    Names fileNames, withGrowth, withoutGrowth;
    for (const auto& [name, digest] : files.items()) {
        Require(GlbPath(name), "invalid GLB name " + name);
        if (glbs) {
            const auto it = glbs->find(name);
            Require(it != glbs->end() && !it->second.empty() && digest == Sha256(it->second),
                    "GLB digest mismatch " + name);
            KitGlbUsage usage;
            bool hasGrowth = false;
            auto slots = InspectGlb(it->second, usage, hasGrowth);
            if (hasGrowth) {
                withGrowth.insert(name);
            }
            kit.glbUsage.emplace(name, usage);
            if (options.hasMacroTint) {
                for (auto& slot : slots)
                    slot.macroTint = options.hasMacroTint(slot);
            }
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
        } else if (v2 && part.contains("plant_growth")) {
            Fields(part, {"id", "kind", "sound_id", "lods", "plant_growth"});
            Require(part.at("kind") == "scatter", "plant_growth requires scatter");
        } else {
            Fields(part, {"id", "kind", "sound_id", "lods"});
        }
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
        const KitLods reader{v2, files, usedFiles, lodFiles};
        reader.Load(part.at("lods"), id, entry);
        if (part.contains("plant_growth")) {
            auto growth = LoadPlantGrowth(part, id, reader);
            auto& members = growth.grows ? withGrowth : withoutGrowth;
            for (const auto& stage : growth.stages) {
                members.insert(stage.lodGlbs.begin(), stage.lodGlbs.end());
            }
            entry.plantGrowth = std::move(growth);
        } else {
            withoutGrowth.insert(entry.lodGlbs.begin(), entry.lodGlbs.end());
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
    // A shared GLB must be legal for every use, even in a manifest-only check.
    for (const auto& name : withGrowth) {
        Require(!withoutGrowth.contains(name) && !fractureFiles.contains(name),
                name + ": plant.order_forbidden");
    }
    LoadFractures(kit, sidecars, glbs, fractureFiles.size());
    if (v2 && glbs) {
        CheckDetails(parts, kit, *glbs);
    }
    LoadSpecies(kit, manifest);
    if (std::any_of(parts.begin(), parts.end(), [](const Json& row) {
            return row.contains("plant_growth");
        })) {
        CheckPlants(kit, manifest, glbs);
    }
    kit.warnings = KitWarnings(kit, kit.variations, options.strictVariants);
}

BiomeScatterBindings ScatterBindings(const Json& bindings) {
    Fields(bindings, {"schema", "kit_id", "surface", "scatter"});
    Require(bindings.at("schema") == "luminumbra.biome_content.v1", "unsupported bindings schema");
    BiomeScatterBindings result;
    result.kitId = Id(bindings, "kit_id");
    const auto& scatter = bindings.at("scatter");
    Require(scatter.is_object() && !scatter.empty(), "missing scatter bindings");
    for (const auto& [key, value] : scatter.items()) {
        const auto part = value.get<std::string>();
        Require(Identifier(key) && Identifier(part), "invalid scatter binding " + key);
        result.parts.emplace(key, part);
    }
    return result;
}

Json ResolveBiomes(WorldContentKit& kit, const Json& atlas, const Json& bindings) {
    kit.scatterBindings = ScatterBindings(bindings);
    Require(kit.scatterBindings.kitId == kit.kitId, "kit_id mismatch");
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
        const auto id = std::string_view(kind) == "scatter" ? kit.scatterBindings.parts.at(key)
                                                            : table.at(key).get<std::string>();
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

BiomeScatterBindings LoadBiomeScatterBindings(std::string_view bindings) try {
    return ScatterBindings(Parse(bindings));
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}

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

static WorldContentKit ParseAssetKitManifest(std::string_view manifest) try {
    WorldContentKit kit;
    LoadParts(kit, Parse(manifest), nullptr, {[](std::string_view) {
                  return true;
              }});
    return kit;
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}

void ValidateAssetKitManifest(std::string_view manifest) {
    (void)ParseAssetKitManifest(manifest);
}

bool ValidatePlantMember(std::string_view manifest, const std::string& name, Bytes bytes) {
    const auto kit = ParseAssetKitManifest(manifest);
    Require(kit.glbDigests.contains(name), "GLB is missing from the kit inventory " + name);
    Require(kit.glbDigests.at(name) == Sha256(bytes), "GLB digest mismatch " + name);
    std::optional<bool> grows;
    for (const auto& item : kit.parts) {
        const auto& growth = item.second.plantGrowth;
        if (!growth) {
            continue;
        }
        for (const auto& stage : growth->stages) {
            if (std::ranges::find(stage.lodGlbs, name) != stage.lodGlbs.end()) {
                (void)ReadPlant(bytes, name, *growth);
                grows = growth->grows;
            }
        }
    }
    if (!grows.has_value()) {
        throw std::invalid_argument(name + ": expected a plant_growth stage model");
    }
    return *grows;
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
    merged.admission = first.admission;
    merged.kitId = first.kitId;
    Names sounds;
    for (const auto& bundle : bundles) {
        Require(bundle.admission == first.admission, "bundle admission mismatch");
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
        merged.glbUsage.insert(bundle.glbUsage.begin(), bundle.glbUsage.end());
        merged.treeSpecies.insert(bundle.treeSpecies.begin(), bundle.treeSpecies.end());
        merged.librarySlots.insert(bundle.librarySlots.begin(), bundle.librarySlots.end());
        for (const auto& [id, part] : bundle.parts) {
            Require(merged.parts.emplace(id, part).second, "duplicate part " + id);
            if (!part.soundId.empty())
                Require(sounds.insert(part.soundId).second, "duplicate sound_id " + part.soundId);
        }
    }
    Require(indices.size() == first.bundle.count && *indices.rbegin() + 1 == first.bundle.count,
            "missing bundle index");
    merged.warnings = KitWarnings(merged, merged.variations);
    return merged;
}

void WorldContentKit::loadVariationSets(std::string_view sidecar) {
    Require(bundle.count == 1, "merge bundles before variation binding");
    auto candidate = Authoring::LoadVariationSets(
        sidecar, kitId, [this](const std::string& id) { return parts.contains(id); });
    warnings = KitWarnings(*this, candidate);
    variations = std::move(candidate);
}

void ValidateOfficialModSet(std::span<const WorldContentKit> kits) {
    for (const auto& kit : kits) {
        Require(kit.bundle.count == 1, "merge bundles before variety admission");
        RequireVariety(VarietyFindings(kit, kit.variations));
    }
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
