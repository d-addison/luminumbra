#include "WorldAnomalyChecks.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/EngineVersion.h"
#include "world/SimulationTerrain.h"
#include "world/TerrainCollision.h"

namespace Luminumbra::WorldAnomalySweepTool {
using namespace Luminumbra::world;

namespace {
// The near lattice has one sample per metre, including both faces of the chunk.
static_assert(CHUNK_SIZE_X == SimulationTerrain::kChunkCells && CHUNK_SIZE_Y == CHUNK_SIZE_X &&
              CHUNK_SIZE_Z == CHUNK_SIZE_X);
constexpr std::size_t kSide = SimulationTerrain::kLatticeSide;
constexpr std::size_t kEdge = kSide - 1;
constexpr std::size_t kPropsPerPoint = 64;
constexpr double kChunkToleranceM = 0.25;

// Vary only the diagnostic pool. Terrain, the catalogue and the dressing
// producer retain the caller's world seed.
int SamplingSeed(int seed) {
    // Preserve the original published sweep pool across build IDs. The build
    // is still recorded as provenance. Other pools are replayable by seed.
    constexpr std::uint64_t salt = 1057169204;
    // Rotate the inclusive [0, 2147483615] range from ValidateSweepOptions.
    constexpr std::uint64_t seed_count = 2147483616;
    return static_cast<int>((static_cast<std::uint64_t>(seed) + salt) % seed_count);
}

int ChunkIndex(double coordinate) {
    if (!std::isfinite(coordinate) || std::abs(coordinate) > 1000000) {
        throw std::runtime_error("invalid voxel sweep coordinate");
    }
    return static_cast<int>(std::floor(coordinate / CHUNK_SIZE_X));
}

void Populate(Chunk& chunk, const GenerateChunk& generate) {
    generate(chunk);
    const auto finite = [](float value) {
        return std::isfinite(value);
    };
    if (chunk.heightmap_data.size() != kSide * kSide ||
        chunk.sdf_data.size() != SimulationTerrain::kLatticeSamples ||
        !std::ranges::all_of(chunk.heightmap_data, finite) ||
        !std::ranges::all_of(chunk.sdf_data, finite)) {
        throw std::runtime_error("incomplete or non-finite sweep chunk");
    }
}

// Compare both copies of the same world vertex. Comparing adjacent columns
// would incorrectly flag a steep but perfectly continuous hillside.
void CheckFace(const Chunk& here,
               const Chunk& next,
               bool x_face,
               const SweepFinding& location,
               SweepReport& report) {
    const auto origin = here.get_coords() * CHUNK_SIZE_X;
    for (std::size_t along = 0; along <= kEdge; ++along) {
        const std::size_t x = x_face ? kEdge : along;
        const std::size_t z = x_face ? along : kEdge;
        const std::size_t nx = x_face ? 0 : along;
        const std::size_t nz = x_face ? along : 0;
        const double a = here.heightmap_data[x + kSide * z];
        const double b = next.heightmap_data[nx + kSide * nz];
        // Clipped to the same vertical slab on both sides. This also catches
        // disagreement in a carved SDF where the two heightmaps still agree.
        const double sa = World::TerrainCollisionSurface(here, x, z);
        const double sb = World::TerrainCollisionSurface(next, nx, nz);
        const bool sdf = std::abs(sa - sb) > std::abs(a - b);
        const double gap = sdf ? std::abs(sa - sb) : std::abs(a - b);
        if (gap > kChunkToleranceM) {
            auto finding = location;
            finding.check_id = "chunk_seam_gap";
            finding.x = origin.x + static_cast<double>(x);
            finding.y = sdf ? sa : a;
            finding.z = origin.z + static_cast<double>(z);
            finding.measured_m = gap;
            finding.threshold_m = kChunkToleranceM;
            finding.detail = x_face ? "X face " : "Z face ";
            finding.detail += sdf ? "SDF surface" : "heightmap";
            report.findings.push_back(std::move(finding));
        }
    }
}

// Search the footprint around the point as well as the analytic sweep's exact
// column. Require air above the heightmap and at least two air nodes beneath
// the first solid run. A slab boundary cannot count as air.
void CheckRoofs(const Chunk& chunk,
                const Chunk& below,
                const SweepFinding& location,
                SweepReport& report) {
    const auto origin = chunk.get_coords() * CHUNK_SIZE_X;
    for (std::size_t z = 0; z < kEdge; ++z) {
        for (std::size_t x = 0; x < kEdge; ++x) {
            const auto solid = [&](int y) {
                const auto& slab = y < 0 ? below : chunk;
                const auto local = static_cast<std::size_t>(y < 0 ? y + CHUNK_SIZE_Y : y);
                return slab.sdf_data[x + kSide * (local + kSide * z)] < 0;
            };
            int y = CHUNK_SIZE_Y;
            if (solid(y) ||
                chunk.heightmap_data[x + kSide * z] > static_cast<float>(origin.y + y)) {
                continue;
            }
            while (y >= 0 && !solid(y)) {
                --y;
            }
            if (y < 0) {
                continue; // Only the slab containing the top owns this roof.
            }
            const int top = y;
            while (y >= -CHUNK_SIZE_Y && solid(y)) {
                --y;
            }
            const int thickness = top - y;
            if (y > -CHUNK_SIZE_Y && !solid(y - 1) &&
                thickness < report.options.thin_roof_threshold_m) {
                auto finding = location;
                finding.check_id = "thin_roof";
                finding.x = origin.x + static_cast<double>(x);
                finding.y = origin.y + top + 1;
                finding.z = origin.z + static_cast<double>(z);
                finding.measured_m = thickness;
                finding.threshold_m = report.options.thin_roof_threshold_m;
                finding.detail = "sky-facing solid voxels over cave air";
                report.findings.push_back(std::move(finding));
            }
        }
    }
}

// first_surface deliberately skips a surface above a solid starting point.
// Check the starting lattice plane with the same X-then-Z interpolation before
// interpreting a missing crossing as a floating prop.
bool StartsSolid(const Chunk& chunk, std::int64_t x_mm, int y, std::int64_t z_mm) {
    const auto origin = chunk.get_coords() * CHUNK_SIZE_X;
    const auto x = x_mm - origin.x * 1000;
    const auto z = z_mm - origin.z * 1000;
    const auto index =
        static_cast<std::size_t>(x / 1000) + kSide * (static_cast<std::size_t>(y - origin.y) +
                                                      kSide * static_cast<std::size_t>(z / 1000));
    const auto row = [&](std::size_t i) {
        const double a = chunk.sdf_data[i];
        return std::fma(chunk.sdf_data[i + 1] - a, static_cast<double>(x % 1000) / 1000, a);
    };
    const double a = row(index);
    return std::fma(row(index + kSide * kSide) - a, static_cast<double>(z % 1000) / 1000, a) < 0;
}

// Sample the same interpolated lattice used for simulation contact. Start at
// the terrain estimate so a displaced anchor cannot move the search off ground.
void CheckSupport(const SweepProp& prop,
                  double height,
                  const GenerateChunk& generate,
                  const SweepFinding& location,
                  SweepReport& report) {
    const auto mm = [](double value) {
        return std::llround(value * 1000);
    };
    const auto start = std::floor(height + kSweepColumnAboveM);
    const int first = ChunkIndex(start - 1); // exact Y contacts use the cell below
    const auto end = mm(height - kSweepColumnDepthM);
    const int last = ChunkIndex(static_cast<double>(end) / 1000);
    const auto x = mm(prop.x);
    const auto z = mm(prop.z);
    const int cx = ChunkIndex(static_cast<double>(x) / 1000);
    const int cz = ChunkIndex(static_cast<double>(z) / 1000);
    const double base = prop.y + prop.base_offset_m;
    if (!std::isfinite(base) || std::abs(base) > 1000000 || prop.base_offset_m < 0) {
        throw std::runtime_error("invalid prop base");
    }
    for (int cy = first; cy >= last; --cy) {
        const auto top = std::min(mm(start), mm((cy + 1) * CHUNK_SIZE_Y));
        const auto bottom = std::max(end, mm(cy * CHUNK_SIZE_Y));
        Chunk chunk({cx, cy, cz});
        Populate(chunk, generate);
        if (cy == first && StartsSolid(chunk, x, static_cast<int>(start), z)) {
            report.skipped_classes.push_back({"prop_surface", "support scan starts inside solid"});
            return;
        }
        // Each query stays within this slab. A disagreement elsewhere on the
        // face must not prevent inspection of this prop's support.
        SimulationTerrain terrain({.lattices = 1});
        if (terrain.admit({cx, cy, cz}, chunk.sdf_data) != SimulationTerrain::Admission::Accepted) {
            throw std::runtime_error("cannot inspect sweep lattice");
        }
        const auto hit = terrain.first_surface(x, z, top, bottom);
        if (hit.status == SimulationTerrain::Status::NoSurface && cy != last) {
            continue;
        }
        const bool missing = hit.status == SimulationTerrain::Status::NoSurface;
        if (!missing && hit.status != SimulationTerrain::Status::Surface) {
            throw std::runtime_error("voxel surface query unavailable");
        }
        const double delta = static_cast<double>(mm(base) - (missing ? bottom : hit.y_mm)) / 1000;
        if (missing && delta <= report.options.floating_tolerance_m) {
            report.skipped_classes.push_back({"prop_surface", "base outside support scan"});
            return;
        }
        ++report.props_checked;
        if (delta > report.options.floating_tolerance_m ||
            delta < -report.options.buried_tolerance_m) {
            auto finding = location;
            const bool floating = delta > 0;
            finding.check_id = floating ? "prop_floating" : "prop_buried";
            finding.x = prop.x;
            finding.y = prop.y;
            finding.z = prop.z;
            finding.measured_m = delta;
            finding.threshold_m =
                floating ? report.options.floating_tolerance_m : report.options.buried_tolerance_m;
            finding.detail = prop.kind;
            finding.no_ground_found = missing;
            report.findings.push_back(std::move(finding));
        }
        break;
    }
}
} // namespace

SweepReport RunVoxelSweep(SweepSource source,
                          const SweepOptions& options,
                          const GenerateChunk& generate,
                          std::optional<int> sampling_seed) {
    // Let the common sampler choose the points and inspect analytic roofs and
    // far ownership edges. Use a separate bounded voxel pass for the placements
    // so the first two anchors cannot consume all the coverage.
    auto placements = std::exchange(source.props, {});
    ValidateSweepOptions(options);
    auto selection = options;
    selection.seed = sampling_seed.value_or(SamplingSeed(options.seed));
    auto report = RunSweep(source, selection);
    report.options = options;
    if (placements) {
        std::erase_if(report.skipped_classes,
                      [](const SweepSkip& skip) { return skip.class_id == "props"; });
    }
    std::set<SimulationTerrain::Key> inspected;
    for (const auto& category : report.classes) {
        for (std::size_t i = 0; i < category.samples.size(); ++i) {
            const auto& sample = category.samples[i];
            SweepFinding location;
            location.class_id = category.class_id;
            location.sample_index = i;
            const double height = source.height(sample.x, sample.z);
            IVec3 coords{ChunkIndex(sample.x), ChunkIndex(height), ChunkIndex(sample.z)};
            if (height == coords.y * CHUNK_SIZE_Y) {
                --coords.y; // Exact contact belongs to the supporting slab below.
            }
            if (inspected.insert({coords.x, coords.y, coords.z}).second) {
                Chunk centre(coords);
                Populate(centre, generate);
                Chunk below(coords - IVec3{0, 1, 0});
                Populate(below, generate);
                CheckRoofs(centre, below, location, report);
                for (bool x_face : {true, false}) {
                    Chunk next(coords + (x_face ? IVec3{1, 0, 0} : IVec3{0, 0, 1}));
                    Populate(next, generate);
                    CheckFace(centre, next, x_face, location, report);
                }
            }
            if (!placements) {
                continue;
            }
            ++report.prop_anchors;
            auto props = placements(sample.x, sample.z);
            if (props.size() > kSweepMaxPropsPerAnchor) {
                throw std::runtime_error("placement count exceeds sweep budget");
            }
            const auto distance_squared = [&](const SweepProp& prop) {
                const double dx = prop.x - sample.x;
                const double dz = prop.z - sample.z;
                return dx * dx + dz * dz;
            };
            std::erase_if(props, [&](const SweepProp& prop) {
                const double distance = distance_squared(prop);
                if (!std::isfinite(distance)) {
                    throw std::runtime_error("invalid placement position");
                }
                return distance > kSweepPropRadiusM * kSweepPropRadiusM;
            });
            std::stable_sort(
                props.begin(), props.end(), [&](const SweepProp& a, const SweepProp& b) {
                    return distance_squared(a) < distance_squared(b);
                });
            for (std::size_t j = 0; j < std::min(props.size(), kPropsPerPoint); ++j) {
                const auto& prop = props[j];
                CheckSupport(prop, source.height(prop.x, prop.z), generate, location, report);
            }
        }
    }
    // Keep actual lattice findings visible in the bounded console preview.
    std::stable_partition(
        report.findings.begin(), report.findings.end(), [](const SweepFinding& finding) {
            return finding.check_id != "lod_seam_gap";
        });
    return report;
}

std::string VoxelSweepJson(const SweepReport& report, const std::string& preset_hash) {
    // Retain the common millimetre schema, replacing the analytic-only
    // placement limits with the bounds actually used by the CLI.
    auto document = nlohmann::ordered_json::parse(ToJson(report));
    document["build"] = std::string(luminumbra::core::kEngineVersionString);
    document["preset_content_hash"] = preset_hash;
    document["options"]["sampling_seed"] = report.sampling_seed;
    auto& limits = document["limits"];
    const auto anchors = report.classes.size() * report.options.samples_per_class;
    limits["prop_anchors"] = anchors;
    limits["total_density_sample_limit"] = (anchors + 1) * kSweepMaxDensitySamples;
    limits["voxel_props_per_anchor"] = kPropsPerPoint;
    const auto slabs = 1 + static_cast<std::size_t>(
                               std::ceil((kSweepColumnAboveM + kSweepColumnDepthM) / CHUNK_SIZE_Y));
    limits["generated_chunks"] = anchors * (4 + kPropsPerPoint * slabs);
    limits["density_nodes_per_chunk"] = SimulationTerrain::kLatticeSamples;
    limits.erase("prop_search_above_mm");
    document["options"]["chunk_seam_tolerance_mm"] = std::llround(kChunkToleranceM * 1000);
    for (auto& category : document["classes"]) {
        const auto& id = category.at("class").get_ref<const std::string&>();
        category["finding_count"] =
            std::count_if(report.findings.begin(),
                          report.findings.end(),
                          [&](const SweepFinding& finding) { return finding.class_id == id; });
    }
    return document.dump(2) + '\n';
}
} // namespace Luminumbra::WorldAnomalySweepTool
