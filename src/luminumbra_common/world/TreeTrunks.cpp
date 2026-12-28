#include "TreeTrunks.h"

#include "../authoring/KitJson.h"
#include "../authoring/StaticMeshFormat.h"
#include "../core/CaptureContentPaths.h"
#include "../core/DeterministicMath.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace Luminumbra::World {
namespace {
namespace body = ::luminumbra::body;
namespace fs = std::filesystem;
namespace dm = DeterministicMath;
using Authoring::KitJson::Require;

// The foot goes this far below the ground, so no slope opens a gap under it.
constexpr float kRoot = 0.3f;
// Nothing thinner than a wrist stops anything, however tall its tree is.
constexpr float kThinnest = 0.03f;

struct Ring {
    glm::vec3 center{0.0f};
    float radius = 0;
};

// Upright round pieces between neighbouring rings, because collision knows no leaning ones.
body::RockShape Trunk(std::string part, std::span<const Ring> rings) {
    body::RockShape shape;
    shape.part = std::move(part);
    for (std::size_t i = 0; i + 1 < rings.size(); ++i) {
        const auto& low = rings[i];
        const auto& high = rings[i + 1];
        const float radius = (low.radius + high.radius) * 0.5f;
        if (radius < kThinnest)
            break;
        const float bottom = i == 0 ? -kRoot : low.center.y;
        body::RockSolid solid;
        solid.kind = body::RockSolid::Kind::Capsule;
        solid.center = (low.center + high.center) * 0.5f;
        solid.center.y = (bottom + high.center.y) * 0.5f;
        solid.radius = radius;
        solid.half_height = (high.center.y - bottom) * 0.5f;
        shape.solids.push_back(std::move(solid));
    }
    if (!shape.solids.empty()) {
        const auto& top = shape.solids.back();
        const auto& foot = shape.solids.front();
        shape.bottom = foot.center.y - foot.half_height - foot.radius;
        shape.height = top.center.y + top.half_height + top.radius - shape.bottom;
    }
    return shape;
}

std::string Read(const fs::path& path) {
    constexpr std::uintmax_t kMaxBytes = 16u << 20;
    if (!fs::is_regular_file(path) || fs::file_size(path) > kMaxBytes)
        throw std::runtime_error("missing or oversized " + path.filename().string());
    Filesystem::ContentInput stream(path);
    return {std::istreambuf_iterator<char>(stream), {}};
}

std::vector<glm::vec3> TriangleCorners(const std::string& mesh, const std::string& name) {
    constexpr std::size_t kVertexBytes = 32; // position, normal, UV
    Authoring::LMeshHeader header{};
    Require(mesh.size() >= sizeof(header), "short trunk mesh " + name);
    std::memcpy(&header, mesh.data(), sizeof(header));
    const std::size_t indices = sizeof(header) + std::size_t{header.vertexCount} * kVertexBytes;
    Require((header.magic == Authoring::kLMeshLegacyMagic ||
             header.magic == Authoring::kLMeshMagic || Authoring::HasLMeshWind(header.magic)) &&
                header.indexCount % 3 == 0 &&
                mesh.size() >= indices + std::size_t{header.indexCount} * sizeof(std::uint32_t),
            "unknown trunk mesh " + name);
    if (header.magic == Authoring::kLMeshGrowthMagic) {
        Require(Authoring::ValidGrowthMesh(
                    std::as_bytes(std::span(mesh)), header.vertexCount, header.indexCount),
                "invalid trunk growth order " + name);
    }
    std::vector<glm::vec3> corners(header.indexCount);
    for (std::size_t i = 0; i < corners.size(); ++i) {
        std::uint32_t vertex = 0;
        std::memcpy(&vertex, mesh.data() + indices + i * sizeof(vertex), sizeof(vertex));
        Require(vertex < header.vertexCount, "trunk mesh index " + name);
        auto& at = corners[i];
        std::memcpy(&at, mesh.data() + sizeof(header) + vertex * kVertexBytes, sizeof(at));
        Require(std::isfinite(at.x) && std::isfinite(at.y) && std::isfinite(at.z),
                "trunk mesh position " + name);
    }
    return corners;
}

// Where the surface crosses a level: the middle and the mean radius of the cut.
std::optional<Ring> Cut(std::span<const glm::vec3> corners, float y) {
    std::vector<glm::vec2> points;
    for (std::size_t i = 0; i < corners.size(); ++i) {
        const auto& a = corners[i];
        const auto& b = corners[i % 3 == 2 ? i - 2 : i + 1];
        if ((a.y < y) == (b.y < y))
            continue;
        const float t = (y - a.y) / (b.y - a.y);
        points.emplace_back(a.x + (b.x - a.x) * t, a.z + (b.z - a.z) * t);
    }
    if (points.size() < 3)
        return {};
    glm::vec2 low = points.front(), high = low;
    for (const auto& point : points) {
        low = glm::min(low, point);
        high = glm::max(high, point);
    }
    const glm::vec2 middle = (low + high) * 0.5f;
    float sum = 0;
    for (const auto& point : points) {
        const glm::vec2 away = point - middle;
        sum += dm::Sqrt(away.x * away.x + away.y * away.y);
    }
    return Ring{{middle.x, y, middle.y}, sum / static_cast<float>(points.size())};
}

body::RockShape MeasuredTrunk(const fs::path& directory) {
    const auto tree = Authoring::KitJson::Parse(Read(directory / "canopy.json"));
    const auto stem = tree.at("roles").at("trunk").get<std::string>();
    Require(!stem.empty() && stem.find_first_of("/\\:.") == std::string::npos,
            "invalid trunk mesh " + stem);
    const auto name = stem + "_2.lmesh";
    const auto corners = TriangleCorners(Read(directory / name), name);
    constexpr std::array<float, 6> kLevels{0.1f, 0.9f, 1.7f, 2.5f, 3.3f, 4.1f};
    std::vector<Ring> rings;
    for (const float level : kLevels) {
        const auto ring = Cut(corners, level);
        // A cut that suddenly widens went through a fork.
        if (!ring || (!rings.empty() && ring->radius > rings.back().radius * 1.5f))
            break;
        rings.push_back(*ring);
    }
    auto shape = Trunk(stem, rings);
    Require(!shape.solids.empty(), "the trunk " + stem + " has no solid part");
    return shape;
}
} // namespace

float TrunkRadiusAt(const TrunkRecipe& recipe, float t) {
    return recipe.radius * dm::Sqrt(1 - t) + .012f;
}

TrunkLine GrowTrunk(const TrunkRecipe& recipe, ::luminumbra::core::DeterministicRng& rng) {
    TrunkLine line;
    const float lean_to = rng.next_range(0, dm::kTwoPi);
    for (int i = 0; i <= kTrunkSegments; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kTrunkSegments);
        const float wander = .05f * t;
        const float dx = rng.next_range(-wander, wander);
        const float dz = rng.next_range(-wander, wander);
        const float bend = recipe.lean * t * t;
        const auto k = static_cast<std::size_t>(i);
        line.points[k] = {
            dm::Cos(lean_to) * bend + dx, t * recipe.height * .93f, dm::Sin(lean_to) * bend + dz};
        line.radius[k] = TrunkRadiusAt(recipe, t) * (i ? 1.f : 1.45f);
    }
    return line;
}

RockShapes GeneratedTrunkShapes() {
    static const RockShapes shapes = [] {
        auto trunks = std::make_shared<std::vector<body::RockShape>>();
        for (const auto& recipe : kGeneratedTrunks) {
            auto rng = ::luminumbra::core::DeterministicRng::seeded(kTreeStream, recipe.seed);
            const auto line = GrowTrunk(recipe, rng);
            std::array<Ring, kTrunkSegments + 1> rings;
            for (std::size_t i = 0; i < rings.size(); ++i)
                rings[i] = {line.points[i], line.radius[i]};
            trunks->push_back(Trunk("generated", rings));
        }
        return trunks;
    }();
    return shapes;
}

RockShapes LoadTrunkShapes(std::span<const fs::path> packs) {
    auto shapes = std::make_shared<std::vector<body::RockShape>>();
    for (const auto& pack : packs) {
        const auto document = Authoring::KitJson::Parse(Read(pack / "kit.json"));
        if (!document.contains("canopy"))
            continue;
        Require(shapes->empty(), "another installed kit already supplies the trees");
        for (const auto& tree : document.at("canopy").at("trees")) {
            const auto directory = tree.at("directory").get<std::string>();
            Require(!directory.empty() && directory.find("..") == std::string::npos &&
                        directory.find_first_of("\\:") == std::string::npos &&
                        !fs::path(directory).is_absolute(),
                    "invalid tree directory " + directory);
            shapes->push_back(MeasuredTrunk(pack / directory));
        }
    }
    if (shapes->empty())
        return {};
    return shapes;
}

} // namespace Luminumbra::World
