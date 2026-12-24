#include "RockField.h"

#include "../authoring/KitJson.h"
#include "../core/CaptureContentPaths.h"
#include "../core/DeterministicRng.h"
#include "../core/FilesystemPath.h"
#include "luminumbra/core/Types.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <string>

namespace Luminumbra::World {
namespace {
namespace body = ::luminumbra::body;
namespace fs = std::filesystem;
using Authoring::KitJson::Json;
using Authoring::KitJson::Require;
using ::luminumbra::core::DeterministicRng;

constexpr std::uint64_t kRockShare = 4;    // One rock in four comes from the kit.
constexpr double kRockSink = 0.08;         // Share of the height below the surface.
constexpr std::size_t kColumnCache = 4096; // About one kilometre around a player.
constexpr std::size_t kMaxProxies = 8;     // docs/prop-kit-contract.md
constexpr std::size_t kMaxHullPoints = 32;
constexpr double kCoordinateLimit = 100;

std::string Read(const fs::path& path) {
    constexpr std::uintmax_t kMaxBytes = 16u << 20;
    if (!fs::is_regular_file(path) || fs::file_size(path) > kMaxBytes)
        throw std::runtime_error("missing or oversized " + path.filename().string());
    Filesystem::ContentInput stream(path);
    return {std::istreambuf_iterator<char>(stream), {}};
}

float Number(const Json& value, double low, double high) {
    Require(value.is_number(), "a collision proxy needs numbers");
    const auto number = value.get<double>();
    Require(std::isfinite(number) && number >= low && number <= high,
            "a collision proxy value is out of range");
    return static_cast<float>(number);
}

glm::vec3 Vector(const Json& value, double low) {
    Require(value.is_array() && value.size() == 3, "a collision proxy needs three coordinates");
    return {Number(value[0], low, kCoordinateLimit),
            Number(value[1], low, kCoordinateLimit),
            Number(value[2], low, kCoordinateLimit)};
}

body::RockSolid Solid(const Json& proxy) {
    constexpr double kSmallest = 0.001;
    body::RockSolid solid;
    const auto kind = proxy.at("shape").get<std::string>();
    if (kind == "hull") {
        solid.kind = body::RockSolid::Kind::Hull;
        const auto& points = proxy.at("points");
        Require(points.is_array() && points.size() >= 4 && points.size() <= kMaxHullPoints,
                "a collision hull needs 4 to 32 points");
        for (const auto& point : points)
            solid.points.push_back(Vector(point, -kCoordinateLimit));
        return solid;
    }
    solid.center = Vector(proxy.at("center"), -kCoordinateLimit);
    if (kind == "box") {
        solid.half_extents = Vector(proxy.at("half_extents"), kSmallest);
        return solid;
    }
    solid.radius = Number(proxy.at("radius"), kSmallest, kCoordinateLimit);
    if (kind == "sphere") {
        solid.kind = body::RockSolid::Kind::Sphere;
        return solid;
    }
    Require(kind == "capsule", "unknown collision proxy shape " + kind);
    solid.kind = body::RockSolid::Kind::Capsule;
    solid.half_height = Number(proxy.at("half_height"), kSmallest, kCoordinateLimit);
    return solid;
}

body::RockShape Shape(const Json& part) {
    body::RockShape shape;
    shape.part = part.at("id").get<std::string>();
    const auto& proxies = part.at("prop").at("proxies");
    Require(proxies.is_array() && !proxies.empty() && proxies.size() <= kMaxProxies,
            "rock " + shape.part + " needs 1 to 8 collision proxies");
    float low = std::numeric_limits<float>::max();
    float high = std::numeric_limits<float>::lowest();
    for (const auto& proxy : proxies) {
        shape.solids.push_back(Solid(proxy));
        const auto box = body::BoxOf(shape.solids.back());
        low = std::min(low, box.center.y - box.half_extents.y);
        high = std::max(high, box.center.y + box.half_extents.y);
    }
    shape.bottom = low;
    shape.height = high - low;
    return shape;
}

class Digest {
public:
    void fold(std::uint64_t word) {
        m_value = DeterministicRng::mix(m_value ^ word);
    }
    void fold(float value) {
        fold(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(value + 0.0f)));
    }
    void fold(const glm::vec3& value) {
        fold(value.x);
        fold(value.y);
        fold(value.z);
    }
    [[nodiscard]] std::uint64_t value() const {
        return m_value;
    }

private:
    std::uint64_t m_value = 0x524F434B46494C44ull;
};

double Unit(std::uint64_t hash) {
    return static_cast<double>(hash >> 40) / 16777216.0;
}
} // namespace

RockShapes LoadRockShapes(std::span<const fs::path> packs) {
    auto shapes = std::make_shared<std::vector<body::RockShape>>();
    for (const auto& pack : packs) {
        const auto document = Authoring::KitJson::Parse(Read(pack / "kit.json"));
        if (!document.contains("rocks"))
            continue;
        const auto& role = document.at("rocks");
        const auto bundle = role.at("bundle").get<std::string>();
        Require(!bundle.empty() && bundle.find_first_of("/\\:.") == std::string::npos,
                "invalid rock bundle " + bundle);
        const auto manifest =
            Authoring::KitJson::Parse(Read(pack / "library/manifests" / (bundle + ".json")));
        for (const auto& id : role.at("parts").get<std::vector<std::string>>()) {
            const auto& parts = manifest.at("parts");
            const auto part = std::find_if(parts.begin(), parts.end(), [&](const Json& value) {
                return value.at("id") == id;
            });
            Require(part != parts.end() && part->contains("prop"),
                    "rock " + id + " has no collision data");
            shapes->push_back(Shape(*part));
        }
    }
    if (shapes->empty())
        return {};
    return shapes;
}

std::uint64_t RockId(const glm::vec3& surface) {
    return DeterministicRng::mix(
        (static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(surface.x + 0.0f)) << 32) |
        std::bit_cast<std::uint32_t>(surface.z + 0.0f));
}

std::optional<RockChoice> ChooseRock(const glm::vec3& surface,
                                     std::span<const body::RockShape> shapes) {
    auto hash = RockId(surface);
    if (shapes.empty() || hash % kRockShare != 0)
        return {};
    RockChoice choice;
    choice.id = hash;
    const auto next = [&hash] {
        return hash = DeterministicRng::mix(hash);
    };
    choice.shape = static_cast<std::uint32_t>(next() % shapes.size());
    choice.yaw = 2 * std::numbers::pi * Unit(next());
    choice.scale = 0.85 + 0.35 * Unit(next());
    const auto& shape = shapes[choice.shape];
    choice.sink = choice.scale * (static_cast<double>(shape.bottom) + kRockSink * shape.height);
    return choice;
}

std::uint64_t RockShapesDigest(const RockShapes& shapes) {
    if (!shapes || shapes->empty())
        return 0;
    Digest digest;
    for (const auto& shape : *shapes) {
        digest.fold(shape.bottom);
        digest.fold(shape.height);
        digest.fold(shape.solids.size());
        for (const auto& solid : shape.solids) {
            digest.fold(static_cast<std::uint64_t>(solid.kind));
            digest.fold(solid.center);
            digest.fold(solid.half_extents);
            digest.fold(solid.radius);
            digest.fold(solid.half_height);
            digest.fold(solid.points.size());
            for (const auto& point : solid.points)
                digest.fold(point);
        }
    }
    const std::uint64_t value = digest.value();
    return value != 0 ? value : 1;
}

RockField::RockField(RockShapes shapes, Sites sites)
    : m_shapes(std::move(shapes))
    , m_sites(std::move(sites)) {
    if (!m_shapes || m_shapes->empty() || !m_sites)
        throw std::invalid_argument("a rock field needs shapes and sites");
    m_digest = RockShapesDigest(m_shapes);
}

body::ColumnRocksPtr RockField::column(int x, int z) const {
    const std::pair key{x, z};
    if (const auto found = m_columns.find(key); found != m_columns.end())
        return found->second;
    const double corner_x = static_cast<double>(x) * CHUNK_SIZE_X;
    const double corner_z = static_cast<double>(z) * CHUNK_SIZE_Z;
    auto rocks = std::make_shared<body::ColumnRocks>();
    for (const auto& surface : m_sites(x, z)) {
        const double local_x = surface.x - corner_x;
        const double local_z = surface.z - corner_z;
        if (!std::isfinite(surface.y) || !(local_x >= 0 && local_x < CHUNK_SIZE_X) ||
            !(local_z >= 0 && local_z < CHUNK_SIZE_Z))
            continue;
        const auto choice = ChooseRock(surface, *m_shapes);
        if (!choice)
            continue;
        rocks->poses.push_back({choice->id,
                                choice->shape,
                                {static_cast<float>(local_x),
                                 static_cast<float>(surface.y - choice->sink),
                                 static_cast<float>(local_z)},
                                static_cast<float>(choice->yaw),
                                static_cast<float>(choice->scale)});
    }
    // The order and any repeats of the scatter do not matter.
    auto& poses = rocks->poses;
    std::ranges::sort(poses, {}, &body::RockPose::id);
    const auto repeats = std::ranges::unique(poses, {}, &body::RockPose::id);
    poses.erase(repeats.begin(), repeats.end());
    if (poses.size() > kMaxPerColumn)
        poses.resize(kMaxPerColumn);
    body::ColumnRocksPtr result;
    if (!poses.empty()) {
        Digest digest;
        digest.fold(m_digest);
        for (const auto& pose : poses) {
            digest.fold(pose.id);
            digest.fold(static_cast<std::uint64_t>(pose.shape));
            digest.fold(pose.origin);
            digest.fold(pose.yaw);
            digest.fold(pose.scale);
        }
        rocks->digest = digest.value();
        rocks->shapes = m_shapes;
        result = std::move(rocks);
    }
    if (m_columns.size() >= kColumnCache)
        m_columns.clear();
    m_columns.emplace(key, result);
    return result;
}

} // namespace Luminumbra::World
