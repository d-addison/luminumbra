#include "PropKinds.h"

#include "../authoring/KitJson.h"
#include "../core/CaptureContentPaths.h"
#include "../core/FilesystemPath.h"
#include "../core/InstalledPacks.h"
#include "../core/IntegerPrimitives.h"
#include "../core/SimulationClock.h"
#include "../destruction/FractureSet.h"
#include "../materials/PhysicalMaterial.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Luminumbra::World {
namespace {
namespace fs = std::filesystem;
using Authoring::KitJson::Json;
using Authoring::KitJson::Require;
using Systems::PropSolid;
using Systems::PropVector;

constexpr std::size_t kMaxKinds = 64;
constexpr std::size_t kMaxProxies = 8; // docs/prop-kit-contract.md
constexpr double kCoordinateLimit = 8;
constexpr std::uint32_t kMaxMassGrams = 2'000'000;
// A prop survives a careless knock, and a few hard blows break even a heavy one.
constexpr double kLeastToughness = 40, kMostToughness = 400;

std::string Read(const fs::path& path) {
    constexpr std::uintmax_t kMaxBytes = 16u << 20;
    if (!fs::is_regular_file(path) || fs::file_size(path) > kMaxBytes)
        throw std::runtime_error("missing or oversized " + path.filename().string());
    Filesystem::ContentInput stream(path);
    return {std::istreambuf_iterator<char>(stream), {}};
}

float Number(const Json& value, double low, double high) {
    Require(value.is_number(), "a prop proxy needs numbers");
    const auto number = value.get<double>();
    Require(std::isfinite(number) && number >= low && number <= high,
            "a prop proxy value is out of range");
    return static_cast<float>(number);
}

PropVector Vector(const Json& value, double low) {
    Require(value.is_array() && value.size() == 3, "a prop proxy needs three coordinates");
    return {Number(value[0], low, kCoordinateLimit),
            Number(value[1], low, kCoordinateLimit),
            Number(value[2], low, kCoordinateLimit)};
}

glm::vec3 Glm(const PropVector& value) {
    return {value[0], value[1], value[2]};
}

PropSolid Box(const glm::vec3& center, const glm::vec3& half) {
    PropSolid solid;
    solid.offset = {center.x, center.y, center.z};
    solid.half_extent = {half.x, half.y, half.z};
    return solid;
}

PropSolid Solid(const Json& proxy) {
    constexpr double kThinnest = 0.005;
    const auto kind = proxy.at("shape").get<std::string>();
    if (kind == "hull") {
        // The solver has no hulls. Their box keeps the reach and the support.
        const auto& points = proxy.at("points");
        Require(points.is_array() && points.size() >= 4 && points.size() <= 32,
                "a prop hull needs 4 to 32 points");
        glm::vec3 low(std::numeric_limits<float>::max()), high(-low);
        for (const auto& point : points) {
            const auto at = Glm(Vector(point, -kCoordinateLimit));
            low = glm::min(low, at);
            high = glm::max(high, at);
        }
        return Box((low + high) * 0.5f,
                   glm::max((high - low) * 0.5f, glm::vec3(static_cast<float>(kThinnest))));
    }
    PropSolid solid;
    solid.offset = Vector(proxy.at("center"), -kCoordinateLimit);
    if (kind == "box") {
        solid.half_extent = Vector(proxy.at("half_extents"), kThinnest);
        return solid;
    }
    solid.half_extent[0] = Number(proxy.at("radius"), kThinnest, kCoordinateLimit);
    if (kind == "sphere") {
        solid.kind = PropSolid::Kind::Sphere;
        return solid;
    }
    Require(kind == "capsule", "unknown prop proxy shape " + kind);
    solid.kind = PropSolid::Kind::Capsule;
    solid.half_extent[1] = Number(proxy.at("half_height"), kThinnest, kCoordinateLimit);
    return solid;
}

glm::vec3 HalfBounds(const PropSolid& solid) {
    const auto [x, y, z] = solid.half_extent;
    switch (solid.kind) {
        case PropSolid::Kind::Sphere:
            return glm::vec3(x);
        case PropSolid::Kind::Capsule:
            return {x, y + x, x};
        default:
            return {x, y, z};
    }
}

double Volume(const PropSolid& solid) {
    constexpr double kPi = 3.14159265358979323846;
    const double x = solid.half_extent[0], y = solid.half_extent[1], z = solid.half_extent[2];
    switch (solid.kind) {
        case PropSolid::Kind::Sphere:
            return 4.0 / 3.0 * kPi * x * x * x;
        case PropSolid::Kind::Capsule:
            return kPi * x * x * (4.0 / 3.0 * x + 2.0 * y);
        default:
            return 8.0 * x * y * z;
    }
}

std::uint16_t Milli(float value) {
    return static_cast<std::uint16_t>(std::floor(static_cast<double>(value) * 1000.0 + 0.5));
}

Systems::PropMaterial Row(const Materials::PhysicalMaterial& material) {
    return {static_cast<std::uint32_t>(material.densityKgM3),
            Milli(material.friction),
            std::min<std::uint16_t>(Milli(material.restitution), 1000)};
}

const Materials::PhysicalMaterial& Material(const Materials::PhysicalMaterialRegistry& materials,
                                            const std::string& id) {
    const auto* found = materials.Find(id);
    Require(found != nullptr, "unknown physical material " + id);
    return *found;
}

PropShape Shape(std::string key,
                std::vector<PropSolid> solids,
                std::uint32_t mass_g,
                const Materials::PhysicalMaterial& material) {
    Require(mass_g > 0 && mass_g <= kMaxMassGrams && !solids.empty() &&
                solids.size() <= kMaxProxies,
            key + " needs a mass and 1 to 8 collision proxies");
    PropShape shape;
    shape.key = std::move(key);
    shape.mass_g = mass_g;
    shape.row = Row(material);
    double volume = 0;
    glm::dvec3 moment(0.0);
    shape.low = glm::vec3(std::numeric_limits<float>::max());
    shape.high = -shape.low;
    float thinnest = std::numeric_limits<float>::max();
    for (const auto& solid : solids) {
        const auto at = Glm(solid.offset);
        const auto half = HalfBounds(solid);
        shape.low = glm::min(shape.low, at - half);
        shape.high = glm::max(shape.high, at + half);
        thinnest = std::min({thinnest, half.x, half.y, half.z});
        const double part = Volume(solid);
        volume += part;
        moment += glm::dvec3(at) * part;
    }
    shape.center = glm::vec3(moment / volume);
    // A hollow prop fills only a share of its proxies. One whose proxies are smaller than its
    // material allows is denser instead.
    const double needed = shape.Kilograms() / volume;
    Require(needed <= 25'000.0, shape.key + " is too heavy for its proxies");
    shape.row.density_kg_m3 =
        std::max(shape.row.density_kg_m3, static_cast<std::uint32_t>(std::ceil(needed)) + 1);
    const double share = needed / shape.row.density_kg_m3;
    for (auto& solid : solids) {
        solid.material_id = shape.key;
        solid.volume_m3 = static_cast<float>(Volume(solid) * share * 0.9999);
    }
    const auto corner =
        glm::max(glm::abs(shape.low - shape.center), glm::abs(shape.high - shape.center));
    shape.reach = std::sqrt(glm::dot(corner, corner));
    constexpr double kDt = 1.0 / ::luminumbra::core::SimulationClock::kCanonicalTickRateHz;
    shape.max_spin = static_cast<float>(0.9 * 0.5 * thinnest / (kDt * shape.reach));
    shape.solids = std::move(solids);
    return shape;
}

struct BuiltPiece {
    glm::vec3 offset{0.0f};
    glm::vec3 half{0.0f};
    std::uint32_t mass_g = 0;
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
};

PropKind Kind(const std::string& part,
              const std::string& material_id,
              std::uint32_t mass_g,
              std::vector<PropSolid> solids,
              std::vector<BuiltPiece> pieces,
              const Materials::PhysicalMaterialRegistry& materials) {
    const auto& material = Material(materials, material_id);
    PropKind kind;
    kind.part = part;
    kind.key = PropKindKey(part);
    kind.material_id = material_id;
    // The solver's material rows are keyed by plain identifiers.
    const auto row = [&](std::size_t piece) {
        return "prop_" + std::to_string(kind.key) + "_" + std::to_string(piece);
    };
    kind.whole = Shape(row(0), std::move(solids), mass_g, material);
    if (pieces.empty())
        return kind;
    Require(pieces.size() <= kMaxPropPieces, "prop " + part + " breaks into too many pieces");
    // The pieces weigh exactly what the whole did.
    std::uint64_t total = 0;
    for (const auto& piece : pieces)
        total += piece.mass_g;
    Require(total > 0, "prop " + part + " breaks into nothing");
    std::uint32_t left = mass_g;
    for (std::size_t i = 0; i < pieces.size(); ++i) {
        auto& piece = pieces[i];
        const auto share =
            i + 1 == pieces.size()
                ? left
                : static_cast<std::uint32_t>(std::uint64_t{mass_g} * piece.mass_g / total);
        Require(share > 0 && share <= left, "prop " + part + " has a piece without a mass");
        left -= share;
        kind.pieces.push_back(
            {piece.offset,
             piece.rotation,
             Shape(row(i + 1), {Box(glm::vec3(0.0f), piece.half)}, share, material)});
    }
    kind.toughness_j =
        std::clamp(material.breakEnergyJ * kind.whole.Kilograms(), kLeastToughness, kMostToughness);
    return kind;
}

std::vector<PropKind> EngineKinds(const Materials::PhysicalMaterialRegistry& materials) {
    using glm::vec3;
    const auto wall = [](float x, float y, float z, vec3 half, std::uint32_t mass) {
        return BuiltPiece{vec3(x, y, z), half, mass};
    };
    std::vector<PropKind> kinds;
    kinds.push_back(Kind("engine_crate",
                         "wood_dry",
                         15'000,
                         {Box(vec3(0.0f), vec3(0.25f))},
                         {wall(0, -0.23f, 0, {0.25f, 0.02f, 0.25f}, 2'500),
                          wall(0, 0.23f, 0, {0.25f, 0.02f, 0.25f}, 2'500),
                          wall(0, 0, -0.23f, {0.25f, 0.21f, 0.02f}, 2'500),
                          wall(0, 0, 0.23f, {0.25f, 0.21f, 0.02f}, 2'500),
                          wall(-0.23f, 0, 0, {0.02f, 0.21f, 0.21f}, 2'500),
                          wall(0.23f, 0, 0, {0.02f, 0.21f, 0.21f}, 2'500)},
                         materials));
    kinds.push_back(
        Kind("engine_barrel",
             "wood_dry",
             30'000,
             {Box(vec3(0.0f), {0.28f, 0.4f, 0.16f}), Box(vec3(0.0f), {0.16f, 0.4f, 0.28f})},
             {wall(-0.26f, 0, 0, {0.02f, 0.4f, 0.16f}, 6'100),
              wall(0.26f, 0, 0, {0.02f, 0.4f, 0.16f}, 6'100),
              wall(0, 0, -0.26f, {0.16f, 0.4f, 0.02f}, 6'100),
              wall(0, 0, 0.26f, {0.16f, 0.4f, 0.02f}, 6'100),
              wall(0, -0.38f, 0, {0.16f, 0.02f, 0.16f}, 2'800),
              wall(0, 0.38f, 0, {0.16f, 0.02f, 0.16f}, 2'800)},
             materials));
    kinds.push_back(
        Kind("engine_pot",
             "fired_clay",
             4'000,
             {Box(vec3(0.0f), {0.16f, 0.18f, 0.09f}), Box(vec3(0.0f), {0.09f, 0.18f, 0.16f})},
             {wall(-0.14f, 0, 0, {0.02f, 0.18f, 0.09f}, 1'000),
              wall(0.14f, 0, 0, {0.02f, 0.18f, 0.09f}, 1'000),
              wall(0, 0, -0.14f, {0.09f, 0.18f, 0.02f}, 1'000),
              wall(0, 0, 0.14f, {0.09f, 0.18f, 0.02f}, 1'000)},
             materials));
    return kinds;
}

// The members of a bundle, as tools/assets/parts_library.py fetch installs them.
fs::path Members(const fs::path& pack, const std::string& bundle) {
    const auto bundles = Authoring::KitJson::Parse(Read(pack / "library/bundles.json"));
    const auto digest = bundles.at(bundle).at("sha256").get<std::string>();
    Require(digest.size() == 64 &&
                digest.find_first_not_of("0123456789abcdef") == std::string::npos,
            "invalid digest of prop bundle " + bundle);
    return pack / "installed" / bundle / digest;
}

std::vector<BuiltPiece> Pieces(const fs::path& members, const std::string& glb) {
    constexpr std::string_view kSuffix = ".glb";
    Require(glb.size() > kSuffix.size() && glb.ends_with(kSuffix) &&
                glb.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-./") ==
                    std::string::npos &&
                glb.find("..") == std::string::npos && glb.front() != '/',
            "invalid fracture file " + glb);
    const auto sidecar = glb.substr(0, glb.size() - kSuffix.size()) + ".fracture.json";
    const auto model = Read(members / glb);
    const auto loaded = Destruction::load_fracture_set(
        Read(members / sidecar),
        {reinterpret_cast<const std::uint8_t*>(model.data()), model.size()});
    Require(loaded.ok(),
            "refused fracture file " + glb +
                (loaded.errors.empty() ? std::string() : ": " + loaded.errors.front()));
    std::vector<BuiltPiece> pieces;
    for (const auto& fragment : loaded.set->fragments) {
        if (fragment.stage != Destruction::FragmentStageClass::Break)
            continue;
        const auto metres = [](const std::int32_t(&mm)[3]) {
            return glm::vec3(static_cast<float>(mm[0]),
                             static_cast<float>(mm[1]),
                             static_cast<float>(mm[2])) /
                   1000.0f;
        };
        BuiltPiece piece;
        const auto& q = fragment.rest_rot_q;
        piece.rotation = glm::normalize(glm::quat(static_cast<float>(q[3]),
                                                  static_cast<float>(q[0]),
                                                  static_cast<float>(q[1]),
                                                  static_cast<float>(q[2])));
        piece.offset =
            metres(fragment.rest_mm) + piece.rotation * metres(fragment.collider_center_mm);
        piece.half = metres(fragment.collider_half_mm);
        piece.mass_g = fragment.mass_g;
        pieces.push_back(piece);
    }
    return pieces;
}

void LoadPack(const fs::path& pack,
              const Materials::PhysicalMaterialRegistry& materials,
              std::vector<PropKind>& kinds) {
    const auto document = Authoring::KitJson::Parse(Read(pack / "kit.json"));
    if (!document.contains("props"))
        return;
    const auto& role = document.at("props");
    const auto bundle = role.at("bundle").get<std::string>();
    Require(!bundle.empty() && bundle.find_first_of("/\\:.") == std::string::npos,
            "invalid prop bundle " + bundle);
    const auto manifest =
        Authoring::KitJson::Parse(Read(pack / "library/manifests" / (bundle + ".json")));
    for (const auto& id : role.at("parts").get<std::vector<std::string>>()) {
        const auto& parts = manifest.at("parts");
        const auto part = std::find_if(
            parts.begin(), parts.end(), [&](const Json& value) { return value.at("id") == id; });
        Require(part != parts.end() && part->contains("prop"),
                "prop " + id + " is not a prop part");
        const auto& prop = part->at("prop");
        const auto& proxies = prop.at("proxies");
        Require(proxies.is_array(), "prop " + id + " has no collision proxies");
        std::vector<PropSolid> solids;
        for (const auto& proxy : proxies)
            solids.push_back(Solid(proxy));
        std::vector<BuiltPiece> pieces;
        if (prop.contains("fracture"))
            pieces = Pieces(Members(pack, bundle), prop.at("fracture").get<std::string>());
        kinds.push_back(Kind(id,
                             prop.at("material_id").get<std::string>(),
                             prop.at("mass_g").get<std::uint32_t>(),
                             std::move(solids),
                             std::move(pieces),
                             materials));
    }
}

class Digest {
public:
    void fold(std::uint64_t word) {
        for (int i = 0; i < 8; ++i)
            m_value = (m_value ^ ((word >> (8 * i)) & 0xff)) * 1099511628211ull;
    }
    void fold(float value) {
        fold(std::uint64_t{std::bit_cast<std::uint32_t>(value + 0.0f)});
    }
    void fold(const PropVector& value) {
        for (const float axis : value)
            fold(axis);
    }
    void fold(const PropShape& shape) {
        fold(std::uint64_t{shape.mass_g});
        fold(std::uint64_t{shape.row.density_kg_m3});
        fold(std::uint64_t{shape.row.friction_milli});
        fold(std::uint64_t{shape.row.restitution_milli});
        fold(std::uint64_t{shape.solids.size()});
        for (const auto& solid : shape.solids) {
            fold(static_cast<std::uint64_t>(solid.kind));
            fold(solid.offset);
            fold(solid.half_extent);
        }
    }
    [[nodiscard]] std::uint64_t value() const {
        return m_value != 0 ? m_value : 1;
    }

private:
    std::uint64_t m_value = Core::kFnv1a64StandardBasis;
};

} // namespace

const PropShape* PropKind::Shape(std::size_t piece) const {
    if (piece == 0)
        return &whole;
    return piece <= pieces.size() ? &pieces[piece - 1].shape : nullptr;
}

const PropKind* PropCatalog::Find(std::uint64_t key) const {
    const auto found = std::ranges::lower_bound(kinds, key, {}, &PropKind::key);
    return found != kinds.end() && found->key == key ? &*found : nullptr;
}

Systems::ResolvePropMaterial PropCatalog::Materials() const {
    return [this](std::string_view id) -> std::optional<Systems::PropMaterial> {
        if (id == kPropSoil)
            return soil;
        if (id == kPropRock)
            return stone;
        for (const auto& kind : kinds)
            for (std::size_t piece = 0; piece <= kind.pieces.size(); ++piece)
                if (const auto* shape = kind.Shape(piece); shape->key == id)
                    return shape->row;
        return std::nullopt;
    };
}

std::uint64_t PropKindKey(std::string_view part) {
    std::uint64_t key = Core::kFnv1a64StandardBasis;
    for (const char c : part)
        key = (key ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return key != 0 ? key : 1;
}

PropKinds LoadPropKinds(std::span<const fs::path> packs,
                        const Materials::PhysicalMaterialRegistry& materials) {
    auto catalog = std::make_shared<PropCatalog>();
    catalog->soil = Row(Material(materials, std::string(kPropSoil)));
    catalog->stone = Row(Material(materials, std::string(kPropRock)));
    for (const auto& pack : packs)
        LoadPack(pack, materials, catalog->kinds);
    const bool from_kits = !catalog->kinds.empty();
    if (!from_kits)
        catalog->kinds = EngineKinds(materials);
    auto& kinds = catalog->kinds;
    Require(kinds.size() <= kMaxKinds, "the kits name more than 64 loose props");
    std::ranges::sort(kinds, {}, &PropKind::key);
    Require(std::ranges::adjacent_find(kinds, {}, &PropKind::key) == kinds.end(),
            "a loose prop is named twice");
    if (from_kits) {
        Digest digest;
        for (const auto& kind : kinds) {
            digest.fold(kind.key);
            digest.fold(static_cast<float>(kind.toughness_j));
            digest.fold(kind.whole);
            digest.fold(std::uint64_t{kind.pieces.size()});
            for (const auto& piece : kind.pieces) {
                digest.fold(PropVector{piece.offset.x, piece.offset.y, piece.offset.z});
                for (const float q :
                     {piece.rotation.x, piece.rotation.y, piece.rotation.z, piece.rotation.w})
                    digest.fold(q);
                digest.fold(piece.shape);
            }
        }
        catalog->digest = digest.value();
    }
    return catalog;
}

PropKinds InstalledPropKinds(const fs::path& root) {
    const auto table = root / "data/common/physical_materials.json";
    std::error_code error;
    if (!fs::is_regular_file(table, error))
        return {};
    std::vector<fs::path> packs;
    for (const auto& pack : Content::InstalledKitPacks(root))
        packs.push_back(pack.directory);
    return LoadPropKinds(packs, Materials::PhysicalMaterialRegistry::Parse(Read(table)));
}

} // namespace Luminumbra::World
