#include "luminumbra_client/rendering/FarTileVertex.h"
#include "luminumbra_client/rendering/FarVolumeRenderMesh.h"
#include "luminumbra_client/rendering/FarWorldRenderer.h"
#include "luminumbra_client/rendering/FarWorldWaterMesh.h"
#include "luminumbra_common/world/FarVolumeRuntime.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::World;
using Point = std::array<double, 3>;

std::uint32_t NextValue(std::uint32_t& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}
FarVolumeMesh
Source(std::size_t level = 1, std::int64_t tx = 0, std::int64_t tz = 0, std::int64_t bottom = 0) {
    const auto edge = std::int64_t(kFarTierTable[level - 1].tile_edge_meters);
    FarVolumeMesh mesh;
    mesh.request = {{level, tx, tz}, {bottom, bottom + 2048}, 42};
    mesh.origin_meters = {tx * edge, bottom, tz * edge};
    mesh.sampled_max_meters = {tx * edge + edge, bottom + 2048, tz * edge + edge};
    mesh.content = FarVolumeContent::Mixed;
    return mesh;
}
FarVolumeRenderMesh
Build(const FarVolumeMesh& source, FarVolumeMemoryPool& pool, FarVolumeMemoryLease& retained) {
    FarVolumeRenderMesh mesh;
    EXPECT_TRUE(
        AdaptFarVolumeRenderMesh(source, 16 * 1024 * 1024, {&pool, &retained, nullptr}, mesh));
    return mesh;
}
Point WorldPoint(const FarTileVertex& vertex, const FarVolumeRenderMesh& mesh) {
    const auto position =
        DecodeFarTilePosition(vertex, kFarTierTable[mesh.request.key.tier - 1].tile_edge_meters);
    return {double(mesh.origin_meters.x) + position.x,
            double(mesh.origin_meters.y) + position.y,
            double(mesh.origin_meters.z) + position.z};
}
std::vector<Point> ProductionQuantiser(const FarVolumeMesh& source) {
    FarVolumeMemoryPool pool(1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    const auto mesh = Build(source, pool, retained);
    std::vector<Point> points(source.vertices.size());
    for (const auto& vertex : mesh.vertices) {
        EXPECT_LT(vertex.material, points.size());
        if (vertex.material < points.size()) {
            points[vertex.material] = WorldPoint(vertex, mesh);
        }
    }
    return points;
}
std::vector<Point> NaivePerTileBoundsQuantiser(const FarVolumeMesh& source) {
    Point minimum = source.vertices.front().position, maximum = minimum;
    for (const auto& vertex : source.vertices) {
        for (std::size_t axis = 0; axis < 3; ++axis) {
            minimum[axis] = std::min(minimum[axis], vertex.position[axis]);
            maximum[axis] = std::max(maximum[axis], vertex.position[axis]);
        }
    }
    const Point origin{double(source.origin_meters.x),
                       double(source.origin_meters.y),
                       double(source.origin_meters.z)};
    std::vector<Point> points;
    for (const auto& vertex : source.vertices) {
        Point point{};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const double extent = maximum[axis] - minimum[axis];
            const double step = extent / 65535.0;
            point[axis] =
                origin[axis] + minimum[axis] +
                (step == 0
                     ? 0
                     : std::floor((vertex.position[axis] - minimum[axis]) / step + 0.5) * step);
        }
        points.push_back(point);
    }
    return points;
}
// Both quantisers see identical sources and comparisons. Only the first 18
// vertices are paired border points; three interior points vary the bounds.
template<class Quantiser>
std::size_t CountBorderCracks(std::size_t level, const Quantiser& quantiser) {
    std::size_t cracks = 0;
    const double edge = kFarTierTable[level - 1].tile_edge_meters;
    for (const std::size_t axis : {0u, 2u}) {
        for (const bool change_span : {false, true}) {
            auto left = Source(level, -1, -1);
            auto right =
                Source(level, axis == 0 ? 0 : -1, axis == 2 ? 0 : -1, change_span ? -256 : 0);
            std::uint32_t state = 0x42181418u;
            for (std::uint8_t index = 0; index < 18; ++index) {
                Point position{16 + double(NextValue(state) % 2048) / 16,
                               512 + double(NextValue(state) % 4096) / 16,
                               16 + double(NextValue(state) % 2048) / 16};
                position[axis] = edge;
                left.vertices.push_back({position, {0, 1, 0}, index});
                position[axis] = 0;
                position[1] -= double(right.origin_meters.y);
                right.vertices.push_back({position, {0, 1, 0}, index});
            }
            for (auto* mesh : {&left, &right}) {
                for (std::uint8_t index = 18; index < 21; ++index) {
                    const double height =
                        mesh == &left ? double(index - 18) * 512 : double(index - 18) * 640;
                    mesh->vertices.push_back(
                        {{edge * 0.25, height, edge * 0.25}, {0, 1, 0}, index});
                }
                mesh->indices.resize(mesh->vertices.size());
                std::iota(mesh->indices.begin(), mesh->indices.end(), 0u);
            }
            const auto decoded_left = quantiser(left), decoded_right = quantiser(right);
            EXPECT_EQ(decoded_left.size(), 21u);
            EXPECT_EQ(decoded_right.size(), 21u);
            if (decoded_left.size() != 21 || decoded_right.size() != 21) {
                return std::numeric_limits<std::size_t>::max();
            }
            for (std::size_t index = 0; index < 18; ++index) {
                cracks += std::memcmp(decoded_left[index].data(),
                                      decoded_right[index].data(),
                                      sizeof(Point)) != 0;
            }
        }
    }
    return cracks;
}
using Triangle = std::array<Point, 3>;
Triangle CanonicalTriangle(Triangle triangle) {
    const auto lowest = std::min_element(triangle.begin(), triangle.end());
    std::rotate(triangle.begin(), lowest, triangle.end());
    return triangle;
}
std::vector<Triangle> SourceTriangles(const FarVolumeMesh& mesh) {
    std::vector<Triangle> triangles;
    const Point origin{
        double(mesh.origin_meters.x), double(mesh.origin_meters.y), double(mesh.origin_meters.z)};
    for (std::size_t index = 0; index < mesh.indices.size(); index += 3) {
        Triangle triangle{};
        for (std::size_t corner = 0; corner < 3; ++corner) {
            triangle[corner] = mesh.vertices[mesh.indices[index + corner]].position;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                triangle[corner][axis] += origin[axis];
            }
        }
        triangles.push_back(CanonicalTriangle(triangle));
    }
    std::sort(triangles.begin(), triangles.end());
    return triangles;
}
std::vector<Triangle> RenderTriangles(const FarVolumeRenderMesh& mesh) {
    std::vector<Triangle> triangles;
    for (std::size_t index = 0; index < mesh.indices.size(); index += 3) {
        Triangle triangle{};
        for (std::size_t corner = 0; corner < 3; ++corner) {
            EXPECT_LT(mesh.indices[index + corner], mesh.vertices.size());
            if (mesh.indices[index + corner] >= mesh.vertices.size()) {
                return {};
            }
            triangle[corner] = WorldPoint(mesh.vertices[mesh.indices[index + corner]], mesh);
        }
        triangles.push_back(CanonicalTriangle(triangle));
    }
    std::sort(triangles.begin(), triangles.end());
    return triangles;
}
double CacheMissRatio(const std::vector<std::uint32_t>& indices) {
    std::array<std::uint32_t, 16> cache{};
    cache.fill(std::numeric_limits<std::uint32_t>::max());
    std::size_t cursor = 0, misses = 0;
    for (const auto index : indices) {
        if (std::find(cache.begin(), cache.end(), index) == cache.end()) {
            cache[cursor] = index;
            cursor = (cursor + 1) % cache.size();
            ++misses;
        }
    }
    return double(misses) / double(indices.size() / 3);
}
FarVolumeMesh Grid() {
    auto mesh = Source();
    constexpr std::uint32_t width = 32;
    for (std::uint32_t z = 0; z <= width; ++z) {
        for (std::uint32_t x = 0; x <= width; ++x) {
            mesh.vertices.push_back({{double(x * 4), 0, double(z * 4)}, {0, 1, 0}, 3});
        }
    }
    std::vector<std::array<std::uint32_t, 3>> triangles;
    for (std::uint32_t z = 0; z < width; ++z) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const auto base = z * (width + 1) + x;
            triangles.push_back({base, base + width + 1, base + 1});
            triangles.push_back({base + 1, base + width + 1, base + width + 2});
        }
    }
    std::uint32_t state = 1418;
    for (std::size_t count = triangles.size(); count > 1; --count) {
        std::swap(triangles[count - 1], triangles[NextValue(state) % count]);
    }
    for (const auto& triangle : triangles) {
        mesh.indices.insert(mesh.indices.end(), triangle.begin(), triangle.end());
    }
    return mesh;
}
FarVolumeMesh TinyMesh() {
    auto mesh = Source();
    mesh.vertices = {
        {{0, 0, 0}, {0, 1, 0}, 0}, {{4, 0, 0}, {1, 0, 0}, 200}, {{0, 4, 4}, {0, 0, 1}, 255}};
    mesh.indices = {2, 0, 1};
    return mesh;
}
} // namespace

TEST(FarTileVertexQuantisation, ErrorBoundPerLevel) {
    for (std::size_t level = 1; level <= kFarTierCount; ++level) {
        SCOPED_TRACE(level);
        const auto& tier = kFarTierTable[level - 1];
        const double edge = tier.tile_edge_meters;
        // V1..V5 XZ: .0078125, .015625, .03125, .0625, .125 m;
        // Y: .03125, .0625, .125, .25, .5 m. Exact power-of-two products.
        const Point bounds{double(tier.sample_spacing_meters) / 512,
                           double(tier.sample_spacing_meters) / 128,
                           double(tier.sample_spacing_meters) / 512};
        std::uint32_t state = 1418;
        for (std::size_t sample = 0; sample < 4096; ++sample) {
            Point position{};
            for (std::size_t axis = 0; axis < 3; ++axis) {
                const std::uint32_t maximum = axis == 1 ? 65535 : 32768;
                const auto lattice = NextValue(state) % (maximum + 1);
                const double step = bounds[axis] * 2;
                switch (sample % 4) {
                    case 0:
                        position[axis] = lattice * step;
                        break;
                    case 1:
                        position[axis] = std::min(double(maximum), lattice + 0.5) * step;
                        break;
                    case 2:
                        position[axis] = sample % 8 == 2 ? 0 : maximum * step;
                        break;
                    default:
                        position[axis] =
                            double(NextValue(state) % (maximum * 256u + 1)) / 256 * step;
                        break;
                }
            }
            FarTileVertex vertex;
            ASSERT_TRUE(EncodeFarTileVertex(position, {0, 1, 0}, 0, edge, vertex));
            const auto decoded = DecodeFarTilePosition(vertex, edge);
            for (std::size_t axis = 0; axis < 3; ++axis) {
                EXPECT_LE(std::abs(double(decoded[static_cast<int>(axis)]) - position[axis]),
                          bounds[axis]);
                if (sample % 4 == 0 || sample % 4 == 2) {
                    EXPECT_EQ(double(decoded[static_cast<int>(axis)]), position[axis]);
                }
            }
        }
        FarTileVertex border;
        ASSERT_TRUE(EncodeFarTileVertex({edge, 2048, edge}, {0, 1, 0}, 0, edge, border));
        EXPECT_EQ(DecodeFarTilePosition(border, edge), glm::vec3(edge, 2048, edge));
    }
}

TEST(FarTileVertexQuantisation, FirstHalfStepRoundsOnlyAtTheMidpoint) {
    for (const auto& tier : kFarTierTable) {
        SCOPED_TRACE(tier.tile_edge_meters);
        const double horizontal = tier.sample_spacing_meters / 512.0;
        const Point half{horizontal, horizontal * 4, horizontal};
        Point below = half;
        for (auto& component : below)
            component = std::nextafter(component, 0.0);
        FarTileVertex vertex;
        ASSERT_TRUE(EncodeFarTileVertex(below, {0, 1, 0}, 0, tier.tile_edge_meters, vertex));
        // Subtracting in double can round an excess of half an ulp away.
        EXPECT_EQ(DecodeFarTilePosition(vertex, tier.tile_edge_meters), glm::vec3(0));
        ASSERT_TRUE(EncodeFarTileVertex(half, {0, 1, 0}, 0, tier.tile_edge_meters, vertex));
        for (const auto code : vertex.position)
            EXPECT_EQ(code, 1u);
    }
}

TEST(FarTileVertexQuantisation, InvalidSourcesPreserveOutputAndCharge) {
    FarVolumeMemoryPool pool(1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    const auto source = TinyMesh();
    auto output = Build(source, pool, retained);
    const auto previous = output.vertices;
    const auto charge = retained.bytes(), attempts = pool.attempts();
    for (int mode = 0; mode < 12; ++mode) {
        auto invalid = source;
        switch (mode) {
            case 0:
                invalid.vertices[0].position[0] = -0.001;
                break;
            case 1:
                invalid.vertices[0].position[2] = 512.001;
                break;
            case 2:
                invalid.vertices[0].position[1] = 4096;
                break;
            case 3:
                invalid.vertices[0].position[1] = std::numeric_limits<double>::quiet_NaN();
                break;
            case 4:
                invalid.vertices[0].normal = {0, 0, 0};
                break;
            case 5:
                invalid.vertices[0].normal[0] = std::numeric_limits<double>::infinity();
                break;
            case 6:
                invalid.origin_meters.y = 1;
                break;
            case 7:
                invalid.request.span.max_y = 4096;
                invalid.sampled_max_meters.y = 4096;
                break;
            case 8:
                invalid.vertices[0].position[0] = 1e38;
                break;
            case 9:
                invalid.vertices[0].position[1] = -1;
                break;
            case 10:
                invalid.vertices[0].position[1] = 2049;
                break;
            default:
                invalid.vertices[0].normal[1] = std::numeric_limits<double>::max();
                break;
        }
        FarVolumeRenderError error;
        EXPECT_FALSE(
            AdaptFarVolumeRenderMesh(invalid, 4096, {&pool, &retained, nullptr}, output, &error));
        EXPECT_EQ(error, FarVolumeRenderError::InvalidSource);
        EXPECT_EQ(output.vertices, previous);
        EXPECT_EQ(retained.bytes(), charge);
        EXPECT_EQ(pool.attempts(), attempts);
    }
    EXPECT_FALSE(FarTileOriginOnLattice({0, 1, 0}, 16384));
    FarTileVertex unchanged = output.vertices.front();
    const auto saved = unchanged;
    for (const double edge : {0.0,
                              -1.0,
                              std::numeric_limits<double>::infinity(),
                              std::numeric_limits<double>::quiet_NaN(),
                              std::numeric_limits<double>::denorm_min()}) {
        EXPECT_FALSE(EncodeFarTileVertex({0, 0, 0}, {0, 1, 0}, 0, edge, unchanged));
        EXPECT_EQ(unchanged, saved);
    }
}

TEST(FarTileVertexCracks, AdjacentTilesDecodeIdenticalBorderPositions) {
    for (std::size_t level = 1; level <= kFarTierCount; ++level) {
        SCOPED_TRACE(level);
        EXPECT_EQ(CountBorderCracks(level, ProductionQuantiser), 0u);
    }
}

TEST(FarTileVertexCracks, ShaderAdditionMatchesAcrossOriginsAndUnequalSpans) {
    struct Allocation final : FarVolumeGpuAllocation {
        std::uint64_t bytes() const noexcept override {
            return 48;
        }
    } allocation;
    FarVolumeMemoryPool pool(1024 * 1024);
    const Point camera{173.123456, -10.01234, -219.98765};
    for (std::size_t level = 1; level <= kFarTierCount; ++level) {
        SCOPED_TRACE(level);
        const auto& tier = kFarTierTable[level - 1];
        const double edge = tier.tile_edge_meters;
        for (const std::size_t axis : {0u, 2u}) {
            SCOPED_TRACE(axis);
            auto left = Source(level, -1, -1);
            auto right = Source(level, axis == 0 ? 0 : -1, axis == 2 ? 0 : -1, -256);
            // Canonical vertical edge crossings just below, on and above
            // the first Y half-step, from binary32 density pairs.
            for (float density :
                 {std::nextafter(127.f, 128.f), 127.f, std::nextafter(127.f, 0.f)}) {
                Point p{edge / 2, tier.sample_spacing_meters / (1.0 + density), edge / 2};
                p[axis] = edge;
                p[2 - axis] += double(left.vertices.size()) * tier.sample_spacing_meters;
                left.vertices.push_back({p, {0, 1, 0}, 1});
                p[axis] = 0;
                p[1] += 256;
                right.vertices.push_back({p, {0, 1, 0}, 1});
            }
            left.indices = right.indices = {0, 1, 2};
            std::array<std::array<std::uint32_t, 3>, 3> border_bits{};
            for (const auto* source : {&left, &right}) {
                FarVolumeMemoryLease retained(pool);
                const auto mesh = Build(*source, pool, retained);
                ASSERT_EQ(mesh.indices.size(), border_bits.size());
                FarVolumeDrawRecord record;
                record.request = mesh.request;
                record.origin_meters = mesh.origin_meters;
                record.resource = &allocation;
                ASSERT_TRUE(ToFarTileKey(mesh.request.key, record.identity.key));
                FarWorldDrawCommand command;
                ASSERT_TRUE(MakeFarWorldDrawCommand(record, camera, 3, command));
                for (std::size_t i = 0; i < border_bits.size(); ++i) {
                    const auto& v = mesh.vertices[mesh.indices[i]];
                    const auto local = DecodeFarTilePosition(v, command.tile_edge_meters);
                    const auto world = WorldPoint(v, mesh);
                    EXPECT_EQ(world[1], i == 0 ? 0.0 : tier.sample_spacing_meters / 64.0);
                    for (std::size_t j = 0; j < 3; ++j) {
                        // g_buffer.vert uses binary32 for the actual raster position.
                        const float relative =
                            local[static_cast<int>(j)] + command.relative_origin[j];
                        EXPECT_NEAR(
                            relative, world[j] - camera[j], j == 1 ? 1.0 / 256 : 1.0 / 1024);
                        const auto bits = std::bit_cast<std::uint32_t>(relative);
                        if (source == &left)
                            border_bits[i][j] = bits;
                        else
                            EXPECT_EQ(bits, border_bits[i][j]);
                    }
                }
            }
        }
    }
}

TEST(FarTileVertexCracks, DetectorRejectsNaivePerTileBoundsQuantiser) {
    for (std::size_t level = 1; level <= kFarTierCount; ++level) {
        SCOPED_TRACE(level);
        EXPECT_GT(CountBorderCracks(level, NaivePerTileBoundsQuantiser), 0u);
    }
}

TEST(FarTileVertexNormals, OctahedralErrorBound) {
    double worst_degrees = 0;
    // Six faces of a 257x257 cube direction grid: 396294 deterministic
    // directions include all axes, diagonals, both poles and both fold seams.
    for (int face = 0; face < 6; ++face) {
        for (int u = -128; u <= 128; ++u) {
            for (int v = -128; v <= 128; ++v) {
                Point direction{};
                const auto axis = std::size_t(face / 2);
                direction[axis] = face % 2 ? -128 : 128;
                direction[(axis + 1) % 3] = u;
                direction[(axis + 2) % 3] = v;
                FarTileVertex encoded;
                ASSERT_TRUE(EncodeFarTileVertex({0, 0, 0}, direction, 0, 512, encoded));
                const auto decoded = DecodeFarTileNormal(encoded);
                const double length =
                    std::sqrt(direction[0] * direction[0] + direction[1] * direction[1] +
                              direction[2] * direction[2]);
                const double decoded_length =
                    std::sqrt(double(decoded.x) * decoded.x + double(decoded.y) * decoded.y +
                              double(decoded.z) * decoded.z);
                const double cosine = (direction[0] * decoded.x + direction[1] * decoded.y +
                                       direction[2] * decoded.z) /
                                      (length * decoded_length);
                const double degrees =
                    std::acos(std::clamp(cosine, -1.0, 1.0)) * (180.0 / std::acos(-1.0));
                worst_degrees = std::max(worst_degrees, degrees);
            }
        }
    }
    EXPECT_LT(worst_degrees, 1.0);
    RecordProperty("maximum_degrees", worst_degrees);
    for (const auto direction : std::array{glm::vec3(1, 0, 0),
                                           glm::vec3(-1, 0, 0),
                                           glm::vec3(0, 1, 0),
                                           glm::vec3(0, -1, 0),
                                           glm::vec3(0, 0, 1),
                                           glm::vec3(0, 0, -1)}) {
        FarTileVertex encoded;
        ASSERT_TRUE(EncodeFarTileVertex(
            {0, 0, 0}, {direction.x, direction.y, direction.z}, 0, 512, encoded));
        EXPECT_EQ(DecodeFarTileNormal(encoded), direction);
        if (direction.y == 1) {
            EXPECT_EQ(encoded.normal[0], 0);
            EXPECT_EQ(encoded.normal[1], 0);
        }
    }
}

TEST(FarTileVertexMaterial, RoundTripExact) {
    auto source = Source();
    for (std::uint32_t material = 0; material < 256; ++material) {
        source.vertices.push_back(
            {{double(material), 0, 0}, {0, 1, 0}, static_cast<std::uint8_t>(material)});
        source.indices.insert(source.indices.end(), {material, material, material});
    }
    std::reverse(source.indices.begin(), source.indices.end());
    FarVolumeMemoryPool pool(1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    const auto mesh = Build(source, pool, retained);
    std::array<bool, 256> seen{};
    for (const auto& vertex : mesh.vertices) {
        std::array<std::uint32_t, 3> uploaded{};
        std::memcpy(uploaded.data(), &vertex, sizeof(vertex));
        EXPECT_EQ(uploaded[2], vertex.material);
        EXPECT_EQ(DecodeFarTilePosition(vertex, 512).x, vertex.material);
        ASSERT_LT(vertex.material, seen.size());
        EXPECT_FALSE(seen[vertex.material]);
        seen[vertex.material] = true;
    }
    EXPECT_TRUE(std::all_of(seen.begin(), seen.end(), [](bool value) { return value; }));
    FarTileVertex water;
    ASSERT_TRUE(EncodeFarTileVertex({512, 32, 512}, {0, 1, 0}, kFarWorldWaterMaterial, 512, water));
    std::array<std::uint32_t, 3> words{};
    std::memcpy(words.data(), &water, sizeof(water));
    EXPECT_EQ(words[2], 200u);
    // The two position words mirror the GLSL SSBO unpack, including border 32768.
    EXPECT_EQ(words[0] & 65535u, 32768u);
    EXPECT_EQ(words[0] >> 16u, 512u);
    EXPECT_EQ(words[1] & 65535u, 32768u);
}

TEST(FarTileVertexOrder, CacheOptimisedIndicesArePermutationOfTriangles) {
    auto shared = TinyMesh();
    shared.vertices.push_back({{4, 4, 4}, {0, 1, 0}, 1});
    shared.indices = {0, 1, 2, 1, 3, 2};
    auto closed = shared;
    closed.indices.insert(closed.indices.end(), {0, 3, 1, 0, 2, 3});
    // An unused source vertex must survive the fetch remap exactly once.
    closed.vertices.push_back({{8, 8, 8}, {0, 1, 0}, 19});
    const std::array sources{Grid(), shared, closed};
    for (std::size_t variant = 0; variant < sources.size(); ++variant) {
        const auto& source = sources[variant];
        FarVolumeMemoryPool pool(16 * 1024 * 1024);
        FarVolumeMemoryLease retained(pool);
        const auto mesh = Build(source, pool, retained);
        EXPECT_EQ(mesh.vertices.size(), source.vertices.size());
        EXPECT_EQ(mesh.indices.size(), source.indices.size());
        EXPECT_EQ(RenderTriangles(mesh), SourceTriangles(source));
        std::vector<Point> original_points, reordered_points;
        for (const auto& vertex : source.vertices) {
            original_points.push_back(vertex.position);
        }
        for (const auto& vertex : mesh.vertices) {
            reordered_points.push_back(WorldPoint(vertex, mesh));
        }
        std::sort(original_points.begin(), original_points.end());
        std::sort(reordered_points.begin(), reordered_points.end());
        EXPECT_EQ(original_points, reordered_points);
        const auto before = CacheMissRatio(source.indices), after = CacheMissRatio(mesh.indices);
        EXPECT_LE(after, before);
        if (variant == 0) {
            EXPECT_LT(after, before);
        }
        std::vector<bool> used(mesh.vertices.size(), false);
        std::uint32_t next = 0;
        for (const auto index : mesh.indices) {
            ASSERT_LT(index, used.size());
            if (!used[index]) {
                EXPECT_EQ(index, next++);
                used[index] = true;
            }
        }
    }
}

TEST(FarTileVertexDeterminism, BuildBytesAreStable) {
    const auto source = TinyMesh();
    FarVolumeMemoryPool pool(1024 * 1024), fresh_pool(1024 * 1024);
    FarVolumeMemoryLease first_charge(pool), second_charge(pool), fresh_charge(fresh_pool);
    const auto first = Build(source, pool, first_charge);
    const auto second = Build(source, pool, second_charge);
    const auto fresh = Build(source, fresh_pool, fresh_charge);
    for (const auto* mesh : {&second, &fresh}) {
        ASSERT_EQ(mesh->vertices.size(), first.vertices.size());
        ASSERT_EQ(mesh->indices.size(), first.indices.size());
        EXPECT_EQ(std::memcmp(mesh->vertices.data(),
                              first.vertices.data(),
                              first.vertices.size() * sizeof(FarTileVertex)),
                  0);
        EXPECT_EQ(std::memcmp(mesh->indices.data(),
                              first.indices.data(),
                              first.indices.size() * sizeof(std::uint32_t)),
                  0);
    }
    // Single triangle keeps its winding, then fetch order is source 2,0,1.
    // V1 steps XZ=1/64, Y=1/16. Little-endian upload words are fixed by GLSL.
    static_assert(std::endian::native == std::endian::little);
    const std::array<std::uint8_t, 36> golden{0, 0, 64, 0, 0, 1, 0,   127, 255, 0, 0, 0,
                                              0, 0, 0,  0, 0, 0, 0,   0,   0,   0, 0, 0,
                                              0, 1, 0,  0, 0, 0, 127, 0,   200, 0, 0, 0};
    const std::array<std::uint8_t, 12> golden_indices{0, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0};
    ASSERT_EQ(first.vertices.size() * sizeof(FarTileVertex), golden.size());
    EXPECT_EQ(std::memcmp(first.vertices.data(), golden.data(), golden.size()), 0);
    EXPECT_EQ(std::memcmp(first.indices.data(), golden_indices.data(), golden_indices.size()), 0);
    EXPECT_EQ(FarVolumeRenderRetainedBytes(first),
              12 * first.vertices.size() + 4 * first.indices.size());
    EXPECT_EQ(first_charge.bytes(), 48u);
    EXPECT_EQ(pool.used(), first_charge.bytes() + second_charge.bytes());
}

TEST(FarTileVertexDeterminism, EveryOptimizerAdmissionPreservesPriorOutputOnRefusal) {
    const auto source = TinyMesh();
    // Two output buffers, cache scratch, remap and reordered vertex scratch.
    for (std::uint64_t admission = 0; admission < 5; ++admission) {
        FarVolumeMemoryPool pool(1024 * 1024);
        FarVolumeMemoryLease retained(pool);
        auto mesh = Build(source, pool, retained);
        const auto previous_vertices = mesh.vertices;
        const auto previous_indices = mesh.indices;
        const auto held = retained.bytes();
        pool.RefuseAttemptsFrom(pool.attempts() + admission);
        FarVolumeRenderError error;
        EXPECT_FALSE(
            AdaptFarVolumeRenderMesh(source, 4096, {&pool, &retained, nullptr}, mesh, &error));
        EXPECT_EQ(error, FarVolumeRenderError::AllocationFailure);
        EXPECT_EQ(mesh.vertices, previous_vertices);
        EXPECT_EQ(mesh.indices, previous_indices);
        EXPECT_EQ(pool.used(), held);
        EXPECT_EQ(retained.bytes(), held);
    }
}

TEST(FarTileVertexQuantisation, SourceDoubleHalfStepsAndDecodedBounds) {
    auto source = TinyMesh();
    source.vertices[0].position = {1.0 / 128 - 1e-12, 1.0 / 32 + 1e-12, 1.0 / 128};
    FarVolumeMemoryPool pool(1024 * 1024);
    FarVolumeMemoryLease retained(pool);
    const auto mesh = Build(source, pool, retained);
    ASSERT_TRUE(mesh.bounds);
    if (mesh.bounds) {
        EXPECT_EQ(mesh.bounds->min, glm::vec3(0));
        EXPECT_EQ(mesh.bounds->max, glm::vec3(4));
    }
    const auto found = std::find_if(mesh.vertices.begin(),
                                    mesh.vertices.end(),
                                    [](const auto& vertex) { return vertex.material == 0; });
    ASSERT_NE(found, mesh.vertices.end());
    EXPECT_EQ(DecodeFarTilePosition(*found, 512), glm::vec3(0, 1.0 / 16, 1.0 / 64));
    FarTileVertex positive, negative;
    ASSERT_TRUE(EncodeFarTileVertex({0, 0, 0}, {1, 253, 0}, 0, 512, positive));
    ASSERT_TRUE(EncodeFarTileVertex({0, 0, 0}, {-1, 253, 0}, 0, 512, negative));
    EXPECT_EQ(positive.normal[0], 1);
    EXPECT_EQ(negative.normal[0], -1);
}
