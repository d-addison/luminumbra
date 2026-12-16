#include "WorldAnomalySweep.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <locale>
#include <map>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <utility>

#include <nlohmann/json.hpp>

#include "../systems/SHIELD_WorldSystem.h"
#include "FarLodStore.h"
#include "FarTierTable.h"
#include "FarVolume.h"

namespace Luminumbra::world {
namespace {
constexpr double kMaxCoordinateM = 1000000;
constexpr double kMaxExtentM = 65536;
constexpr double kProbeSpacingM = 32;
constexpr std::array<const char*, 5> kClasses{
    "steep_slope", "cave_mouth", "water_edge", "biome_border", "lod_seam"};

class SplitMix {
public:
    explicit SplitMix(std::uint64_t seed)
        : m_state(seed) {}
    std::uint64_t Next() {
        auto value = (m_state += 0x9e3779b97f4a7c15ULL);
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        return value ^ (value >> 31);
    }
    double Coordinate(double extent) {
        const auto bound = static_cast<std::int64_t>(std::floor(extent));
        return static_cast<double>(
            static_cast<std::int64_t>(Next() % static_cast<std::uint64_t>(2 * bound + 1)) - bound);
    }

private:
    std::uint64_t m_state;
};

double Checked(double value) {
    if (!std::isfinite(value) || std::abs(value) > kMaxCoordinateM) {
        throw std::runtime_error("sweep query outside finite diagnostic domain");
    }
    return value;
}
std::int64_t Mm(double value) {
    return std::llround(Checked(value) * 1000.0);
}
SplitMix ClassRng(const SweepOptions& options, std::size_t class_index) {
    return SplitMix(
        static_cast<std::uint64_t>(options.sampling_seed.value_or(options.seed)) ^
        (std::uint64_t{0xd1b54a32d192ed03ULL} * static_cast<std::uint64_t>(class_index + 1)));
}
SweepSample RandomSample(SplitMix& rng, const SweepOptions& options) {
    SweepSample sample;
    sample.x = rng.Coordinate(options.extent_m);
    sample.z = rng.Coordinate(options.extent_m);
    return sample;
}

double Height(const SweepSource& source, double x, double z) {
    return Checked(source.height(x, z));
}

void SelectSlopes(const SweepSource& source, SweepReport& report) {
    auto& result = report.classes[0];
    auto rng = ClassRng(report.options, 0);
    struct Ranked {
        SweepSample sample;
        double score = 0;
    };
    std::vector<Ranked> candidates;
    // Options validation bounds this allocation to kSweepMaxCandidatesPerClass.
    candidates.reserve(report.options.candidate_pool_per_class);
    for (std::size_t i = 0; i < report.options.candidate_pool_per_class; ++i) {
        const auto sample = RandomSample(rng, report.options);
        const double dx =
            (Height(source, sample.x + 4, sample.z) - Height(source, sample.x - 4, sample.z)) / 8;
        const double dz =
            (Height(source, sample.x, sample.z + 4) - Height(source, sample.x, sample.z - 4)) / 8;
        candidates.push_back({sample, dx * dx + dz * dz});
        ++result.examined;
    }
    std::sort(candidates.begin(), candidates.end(), [](const Ranked& lhs, const Ranked& rhs) {
        if (lhs.score != rhs.score) {
            return lhs.score > rhs.score;
        }
        return std::tie(lhs.sample.x, lhs.sample.z) < std::tie(rhs.sample.x, rhs.sample.z);
    });
    for (const auto& candidate : candidates) {
        if (result.samples.size() == report.options.samples_per_class) {
            break;
        }
        result.samples.push_back(candidate.sample);
    }
}

void SelectCaves(const SweepSource& source, SweepReport& report) {
    auto& result = report.classes[1];
    if (!source.surface_break || source.surface_break_cell_size_m <= 0) {
        result.skipped_reason = "surface breaks disabled or catalogue unavailable";
        return;
    }
    const double cell_size = source.surface_break_cell_size_m;
    if (!std::isfinite(cell_size) || cell_size < 1 || cell_size > kMaxCoordinateM) {
        throw std::invalid_argument("unsupported surface-break cell size");
    }
    const int first = static_cast<int>(std::floor(-report.options.extent_m / cell_size));
    const int last = static_cast<int>(std::floor(report.options.extent_m / cell_size));
    struct Ranked {
        SweepSample sample;
        int cell_x = 0, cell_z = 0;
    };
    std::vector<Ranked> candidates;
    candidates.reserve(kSweepMaxCatalogueCells);
    for (int cell_z = first; cell_z <= last; ++cell_z) {
        for (int cell_x = first; cell_x <= last; ++cell_x) {
            if (result.examined == kSweepMaxCatalogueCells) {
                result.skipped_reason = "catalogue coverage truncated at cell budget";
                break;
            }
            ++result.examined;
            const auto opening = source.surface_break(cell_x, cell_z);
            if (!opening.found) {
                continue;
            }
            Checked(opening.x);
            Checked(opening.z);
            Checked(opening.radius);
            Checked(opening.depth);
            if (opening.radius < 0 || opening.depth < 0) {
                throw std::runtime_error("negative surface-break dimensions");
            }
            if (std::abs(opening.x) <= report.options.extent_m &&
                std::abs(opening.z) <= report.options.extent_m) {
                candidates.push_back(
                    {{opening.x, opening.z, opening.radius, opening.depth}, cell_x, cell_z});
            }
        }
        if (result.examined == kSweepMaxCatalogueCells) {
            if (cell_z != last) {
                result.skipped_reason = "catalogue coverage truncated at cell budget";
            }
            break;
        }
    }
    std::sort(candidates.begin(), candidates.end(), [](const Ranked& lhs, const Ranked& rhs) {
        const double lhs_score = lhs.sample.radius_m + lhs.sample.depth_m;
        const double rhs_score = rhs.sample.radius_m + rhs.sample.depth_m;
        if (lhs_score != rhs_score) {
            return lhs_score > rhs_score;
        }
        return std::tie(lhs.cell_z, lhs.cell_x) < std::tie(rhs.cell_z, rhs.cell_x);
    });
    for (const auto& candidate : candidates) {
        if (result.samples.size() == report.options.samples_per_class) {
            break;
        }
        result.samples.push_back(candidate.sample);
    }
    if (result.samples.empty() && result.skipped_reason.empty()) {
        result.skipped_reason = "no surface breaks in examined cells";
    }
}

void SelectBorders(const SweepSource& source, SweepReport& report, bool water) {
    const std::size_t class_index = water ? 2 : 3;
    auto& result = report.classes[class_index];
    if (water ? !source.water_level : (!source.biomes_enabled || !source.biome_id)) {
        result.skipped_reason = water ? "water provider unavailable" : "biomes disabled";
        return;
    }
    auto rng = ClassRng(report.options, class_index);
    for (std::size_t i = 0; i < report.options.candidate_pool_per_class; ++i) {
        auto start = RandomSample(rng, report.options);
        auto finish = start;
        if ((rng.Next() & 1) != 0) {
            finish.x += start.x > 0 ? -kProbeSpacingM : kProbeSpacingM;
        } else {
            finish.z += start.z > 0 ? -kProbeSpacingM : kProbeSpacingM;
        }
        ++result.examined;
        const auto label = [&](const SweepSample& point) -> int {
            if (water) {
                const double level = Checked(source.water_level(point.x, point.z));
                return level > Height(source, point.x, point.z) ? 1 : 0;
            }
            return source.biome_id(point.x, point.z);
        };
        const int start_label = label(start);
        const int finish_label = label(finish);
        if (start_label == finish_label || start_label == 255 || finish_label == 255) {
            continue;
        }
        bool valid_border = true;
        for (int iteration = 0; iteration < kSweepRefinementSteps; ++iteration) {
            const SweepSample midpoint{(start.x + finish.x) / 2, (start.z + finish.z) / 2, 0, 0};
            const int midpoint_label = label(midpoint);
            if (midpoint_label == 255) {
                valid_border = false;
                break;
            }
            if (midpoint_label == start_label) {
                start = midpoint;
            } else {
                finish = midpoint;
            }
        }
        if (valid_border && result.samples.size() < report.options.samples_per_class) {
            result.samples.push_back({(start.x + finish.x) / 2, (start.z + finish.z) / 2, 0, 0});
        }
    }
    if (result.samples.empty()) {
        result.skipped_reason =
            water ? "no wet/dry crossing in candidate pool" : "no biome border in candidate pool";
    }
}

struct DensityBudgetReached {};
class DensitySampler {
public:
    DensitySampler(const SweepSource& source, SweepReport& report)
        : m_source(source)
        , m_report(report) {}
    double At(double x, double y, double z, int spacing = 0, double height = 0) {
        if (m_report.density_samples == kSweepMaxDensitySamples) {
            throw DensityBudgetReached{};
        }
        ++m_report.density_samples;
        Checked(x);
        Checked(y);
        Checked(z);
        const double value =
            spacing ? m_source.volume_density(x, y, z, height, spacing) : m_source.density(x, y, z);
        if (!std::isfinite(value)) {
            throw std::runtime_error("non-finite density query");
        }
        return value;
    }
    // Endpoints have opposite signs. Return the air-side boundary to sub-millimetre precision.
    double Crossing(double x, double z, double upper, double lower, bool upper_solid) {
        for (int i = 0; i < kSweepRefinementSteps; ++i) {
            const double midpoint = (upper + lower) / 2;
            if ((At(x, midpoint, z) < 0) == upper_solid) {
                upper = midpoint;
            } else {
                lower = midpoint;
            }
        }
        return upper_solid ? lower : upper;
    }

private:
    const SweepSource& m_source;
    SweepReport& m_report;
};

SweepFinding Finding(const SweepClassResult& result,
                     std::size_t sample_index,
                     const std::string& check_id,
                     double x,
                     double y,
                     double z,
                     double measured,
                     double threshold,
                     const std::string& detail) {
    SweepFinding finding;
    finding.class_id = result.class_id;
    finding.sample_index = sample_index;
    finding.check_id = check_id;
    finding.x = x;
    finding.y = y;
    finding.z = z;
    finding.measured_m = measured;
    finding.threshold_m = threshold;
    finding.detail = detail;
    return finding;
}

void CheckRoof(const SweepSource& source,
               DensitySampler& density,
               SweepReport& report,
               const SweepClassResult& result,
               std::size_t sample_index,
               double x,
               double z) {
    const double scan_top = Height(source, x, z) + kSweepColumnAboveM;
    bool previous_solid = density.At(x, scan_top, z) < 0;
    if (previous_solid) {
        return; // no observed open sky above this column
    }
    double roof_top = 0;
    bool entered_roof = false;
    constexpr int kColumnSteps =
        static_cast<int>((kSweepColumnDepthM + kSweepColumnAboveM) / kSweepColumnStepM);
    for (int step = 1; step <= kColumnSteps; ++step) {
        const double y = scan_top - step * kSweepColumnStepM;
        const bool solid = density.At(x, y, z) < 0;
        if (solid && !previous_solid) {
            roof_top = density.Crossing(x, z, y + kSweepColumnStepM, y, false);
            entered_roof = true;
        } else if (!solid && previous_solid && entered_roof) {
            const double roof_bottom = density.Crossing(x, z, y + kSweepColumnStepM, y, true);
            const double thickness = roof_top - roof_bottom;
            if (thickness < report.options.thin_roof_threshold_m) {
                report.findings.push_back(Finding(result,
                                                  sample_index,
                                                  "thin_roof",
                                                  x,
                                                  roof_top,
                                                  z,
                                                  thickness,
                                                  report.options.thin_roof_threshold_m,
                                                  "sky-facing roof; bounded column"));
            }
            return; // a deeper layer is covered by this first roof
        }
        previous_solid = solid;
    }
}

void CheckProps(const SweepSource& source,
                DensitySampler& density,
                SweepReport& report,
                const SweepClassResult& result,
                std::size_t sample_index) {
    const auto& sample = result.samples[sample_index];
    ++report.prop_anchors;
    const auto props = source.props(sample.x, sample.z);
    if (props.size() > kSweepMaxPropsPerAnchor) {
        throw std::runtime_error("prop producer exceeded placement budget");
    }
    for (const auto& prop : props) {
        Checked(prop.x);
        Checked(prop.y);
        Checked(prop.z);
        Checked(prop.base_offset_m);
        if (prop.base_offset_m < 0) {
            throw std::runtime_error("negative prop settle depth");
        }
        const double dx = prop.x - sample.x;
        const double dz = prop.z - sample.z;
        if (dx * dx + dz * dz > kSweepPropRadiusM * kSweepPropRadiusM) {
            continue;
        }
        ++report.props_checked;
        const double base = Checked(prop.y + prop.base_offset_m);
        const double scan_top = base + kSweepColumnAboveM;
        bool found = false;
        double surface = base - kSweepColumnDepthM;
        const bool starts_solid = density.At(prop.x, scan_top, prop.z) < 0;
        if (starts_solid) {
            // A deeply buried base needs a bounded upward search before a surface
            // can be measured. Never treat an interior point as the surface.
            constexpr int kUpwardSteps =
                static_cast<int>((kSweepPropSearchAboveM - kSweepColumnAboveM) / kSweepColumnStepM);
            for (int step = 1; step <= kUpwardSteps; ++step) {
                const double y = scan_top + step * kSweepColumnStepM;
                if (density.At(prop.x, y, prop.z) >= 0) {
                    surface = density.Crossing(prop.x, prop.z, y, y - kSweepColumnStepM, false);
                    found = true;
                    break;
                }
            }
            if (!found) {
                report.skipped_classes.push_back(
                    {"prop_surface", "no air above prop within bounded upward search"});
                continue;
            }
        }
        constexpr int kPropSteps =
            static_cast<int>((kSweepColumnDepthM + kSweepColumnAboveM) / kSweepColumnStepM);
        for (int step = 1; !found && step <= kPropSteps; ++step) {
            const double y = scan_top - step * kSweepColumnStepM;
            if (density.At(prop.x, y, prop.z) < 0) {
                surface = density.Crossing(prop.x, prop.z, y + kSweepColumnStepM, y, false);
                found = true;
                break;
            }
        }
        const double delta = found ? base - surface : kSweepColumnDepthM;
        const bool floating = !found || delta > report.options.floating_tolerance_m;
        if (floating || delta < -report.options.buried_tolerance_m) {
            auto finding = Finding(result,
                                   sample_index,
                                   floating ? "prop_floating" : "prop_buried",
                                   prop.x,
                                   prop.y,
                                   prop.z,
                                   delta,
                                   floating ? report.options.floating_tolerance_m
                                            : report.options.buried_tolerance_m,
                                   prop.kind);
            finding.no_ground_found = !found;
            report.findings.push_back(std::move(finding));
        }
    }
}

// Quantise precisely as the legacy tile builder, without allocating whole tiles.
// The volume ladder is a height proxy only; the actual mesher is reported skipped.
double Coarse(const SweepSource& source, double x, double z, int spacing) {
    return World::DequantizeFarLodHeight(World::QuantizeFarLodHeight(
        static_cast<float>(Checked(source.coarse_height(x, z, spacing)))));
}

void SeamGap(SweepReport& report,
             const SweepClassResult& result,
             std::size_t sample_index,
             double x,
             double z,
             double fine_height,
             double coarse_height,
             const std::string& detail,
             double skirt = 0) {
    const double gap = std::max(0.0, std::abs(fine_height - coarse_height) - skirt);
    if (gap > report.options.lod_seam_tolerance_m) {
        auto finding = Finding(result,
                               sample_index,
                               "lod_seam_gap",
                               x,
                               fine_height,
                               z,
                               gap,
                               report.options.lod_seam_tolerance_m,
                               detail);
        finding.fine_height_m = fine_height;
        finding.coarse_height_m = coarse_height;
        report.findings.push_back(std::move(finding));
    }
}

// The volume ladder overlaps. Probe the fields at a common horizontal
// coordinate, including off-grid on the coarser side. Use each tier's own
// vertical lattice and linear edge crossing, as in the volume mesher.
double VolumeHeight(DensitySampler& density, double x, double z, double height, int step) {
    double y = (std::ceil(height / step) + 1) * step;
    double above = density.At(x, y, z, step, height);
    while (y > height - World::kFarVolumeInteriorDepthMeters) {
        y -= step;
        const double below = density.At(x, y, z, step, height);
        if (above >= 0 && below < 0)
            return y + step * (-below / (above - below));
        above = below;
    }
    throw std::runtime_error("volume proxy found no surface in the tier column");
}

void CheckSeams(const SweepSource& source, SweepReport& report, DensitySampler& density) {
    const auto& result = report.classes[4];
    if (!source.volume_density)
        report.skipped_classes.push_back(
            {"volumetric_proxy", "volume density provider unavailable"});
    for (std::size_t i = 0; i < result.samples.size(); ++i) {
        const auto& camera = result.samples[i];
        for (const auto& probe : PlanLegacySeamProbes(camera.x, camera.z)) {
            const double x = probe.x, z = probe.z;
            const int step = probe.fine_step;
            const double fine = Coarse(source, x, z, step);
            if (probe.full_resolution) {
                SeamGap(report, result, i, x, z, Height(source, x, z), fine, probe.detail);
                continue;
            }
            const double dx = probe.along_x ? step : 0;
            const double dz = probe.along_x ? 0 : step;
            const double coarse = (Coarse(source, x - dx, z - dz, 2 * step) +
                                   Coarse(source, x + dx, z + dz, 2 * step)) /
                                  2;
            // Only the downward skirt on the higher side can cover this gap.
            const auto higher = fine > coarse ? World::FarLodTier::F1 : World::FarLodTier::F2;
            SeamGap(report,
                    result,
                    i,
                    x,
                    z,
                    fine,
                    coarse,
                    probe.detail,
                    World::FarLodSkirtDepthMeters(higher));
        }
        if (!source.volume_density)
            continue;
        for (std::size_t tier_index = 0; tier_index + 1 < World::kFarTierTable.size();
             ++tier_index) {
            const auto& tier = World::kFarTierTable[tier_index];
            const int spacing = static_cast<int>(tier.sample_spacing_meters);
            const double coarse_step = 2 * spacing;
            const double x =
                std::floor((camera.x + tier.outer_radius_meters) / coarse_step) * coarse_step;
            const double z = std::floor(camera.z / coarse_step) * coarse_step + spacing;
            const double height = Height(source, x, z);
            const double fine = VolumeHeight(density, x, z, height, spacing);
            const double coarse = VolumeHeight(density, x, z, height, 2 * spacing);
            SeamGap(report,
                    result,
                    i,
                    x,
                    z,
                    fine,
                    coarse,
                    "V" + std::to_string(tier_index + 1) + "/V" + std::to_string(tier_index + 2) +
                        ":height_proxy");
        }
    }
}

// World-up look-at pose. Integer millimetres keep the portable report independent
// of libm angle conversions. The scene writer derives native yaw and pitch.
nlohmann::ordered_json ReviewCamera(const SweepReport& report, const SweepFinding& finding) {
    const std::array target{Mm(finding.x), Mm(finding.y), Mm(finding.z)};
    auto eye = target;
    const bool lod = finding.check_id == "lod_seam_gap";
    if (lod) {
        // The sampled X/Z determines which regions own the adjoining LOD tiers.
        const auto& sample = report.classes.at(4).samples.at(finding.sample_index);
        eye = {Mm(sample.x),
               Mm(std::max({0.0, sample.camera_ground_m, finding.y})) + 32000,
               Mm(sample.z)};
    } else {
        eye[0] += 3000;
        eye[1] += 4000;
        eye[2] += 4000;
        if (finding.check_id == "prop_buried") {
            eye[1] -= Mm(finding.measured_m);
        }
    }
    return {{"position_mm", eye}, {"target_mm", target}, {"fov_deg", lod ? 18 : 60}};
}

void SortFindings(SweepReport& report) {
    const auto class_order = [](const std::string& id) {
        return std::find(kClasses.begin(), kClasses.end(), id) - kClasses.begin();
    };
    std::stable_sort(report.findings.begin(),
                     report.findings.end(),
                     [&](const SweepFinding& lhs, const SweepFinding& rhs) {
                         return std::tuple(class_order(lhs.class_id),
                                           lhs.sample_index,
                                           lhs.check_id,
                                           Mm(lhs.x),
                                           Mm(lhs.z),
                                           Mm(lhs.y),
                                           lhs.detail) < std::tuple(class_order(rhs.class_id),
                                                                    rhs.sample_index,
                                                                    rhs.check_id,
                                                                    Mm(rhs.x),
                                                                    Mm(rhs.z),
                                                                    Mm(rhs.y),
                                                                    rhs.detail);
                     });
}
} // namespace

std::vector<SweepSeamProbe> PlanLegacySeamProbes(double camera_x, double camera_z) {
    constexpr int kRegion = World::kFarLodRegionSizeMeters;
    constexpr int kFine = World::FarLodSampleStepMeters(World::FarLodTier::F1);
    constexpr int kCoarse = World::FarLodSampleStepMeters(World::FarLodTier::F2);
    static_assert(kCoarse == 2 * kFine && kRegion % kCoarse == 0,
                  "F2 vertices must be every second F1 vertex on a shared region edge");
    // Regions farther than the F1 range plus one region from the camera region are all F2,
    // so no ownership change can occur beyond this window.
    constexpr int kWindow =
        (static_cast<int>(World::kFarLodF1OuterRangeMeters) + kRegion - 1) / kRegion + 1;
    const auto camera_xf = static_cast<float>(Checked(camera_x));
    const auto camera_zf = static_cast<float>(Checked(camera_z));
    const auto tier_of = [&](int rx, int rz) {
        return World::FarLodTierForNearestDistance(
            World::FarLodRegionNearestDistance(rx, rz, camera_xf, camera_zf));
    };
    const auto camera_region = [](double value) {
        return static_cast<int>(std::floor(value / kRegion));
    };
    // The odd fine vertex nearest the camera along a shared edge, inside one region's span.
    const auto along_edge = [&](double camera_value, int region) {
        const double low = static_cast<double>(region) * kRegion + kFine;
        const double high = static_cast<double>(region + 1) * kRegion - kFine;
        const double odd = std::floor(camera_value / kCoarse) * kCoarse + kFine;
        return std::clamp(odd, low, high);
    };
    const auto tier_name = [](World::FarLodTier tier) {
        return tier == World::FarLodTier::F1 ? "F1" : "F2";
    };
    std::vector<SweepSeamProbe> probes;
    const int center_x = camera_region(camera_x);
    const int center_z = camera_region(camera_z);
    for (int rz = center_z - kWindow; rz <= center_z + kWindow; ++rz) {
        for (int rx = center_x - kWindow; rx <= center_x + kWindow; ++rx) {
            const auto here = tier_of(rx, rz);
            // Only edges where the renderer's owner changes are seams; equal owners share
            // one tile grid and are never probed.
            if (here != tier_of(rx + 1, rz)) {
                probes.push_back({static_cast<double>(rx + 1) * kRegion,
                                  along_edge(camera_z, rz),
                                  kFine,
                                  false,
                                  false,
                                  "region_x:F1/F2"});
            }
            if (here != tier_of(rx, rz + 1)) {
                probes.push_back({along_edge(camera_x, rx),
                                  static_cast<double>(rz + 1) * kRegion,
                                  kFine,
                                  true,
                                  false,
                                  "region_z:F1/F2"});
            }
        }
    }
    // Live meshes hand over to far geometry at the inner clip, where the far owner is the
    // tier of the region holding that point.
    const double handover_x =
        std::floor((camera_x + World::kFarLodLiveInnerClipMeters) / kFine) * kFine;
    const double handover_z = std::floor(camera_z / kFine) * kFine;
    const auto handover_tier = tier_of(camera_region(handover_x), camera_region(handover_z));
    probes.push_back({handover_x,
                      handover_z,
                      World::FarLodSampleStepMeters(handover_tier),
                      false,
                      true,
                      std::string("full_resolution/") + tier_name(handover_tier) + "@" +
                          std::to_string(static_cast<int>(World::kFarLodLiveInnerClipMeters)) +
                          "m"});
    return probes;
}

void ValidateSweepOptions(const SweepOptions& options) {
    const int sampling_seed = options.sampling_seed.value_or(options.seed);
    if (options.seed < 0 || options.seed > 2147483615 || sampling_seed < 0 ||
        sampling_seed > 2147483615 || options.samples_per_class == 0 ||
        options.samples_per_class > kSweepMaxSamplesPerClass ||
        options.candidate_pool_per_class < options.samples_per_class ||
        options.candidate_pool_per_class > kSweepMaxCandidatesPerClass ||
        !std::isfinite(options.extent_m) || options.extent_m < 32 ||
        options.extent_m > kMaxExtentM) {
        throw std::invalid_argument("sweep options exceed supported sample, seed or extent bounds");
    }
    for (const double tolerance : {options.floating_tolerance_m,
                                   options.buried_tolerance_m,
                                   options.thin_roof_threshold_m,
                                   options.lod_seam_tolerance_m}) {
        if (!std::isfinite(tolerance) || tolerance < 0 || tolerance > kSweepColumnAboveM) {
            throw std::invalid_argument("sweep tolerance outside [0, 8] metres");
        }
    }
}

SweepSource MakeSweepSource(const Systems::SHIELD_WorldSystem& world) {
    SweepSource source;
    source.height = [&world](double x, double z) {
        return world.GetTerrainHeightAt(static_cast<float>(x), static_cast<float>(z));
    };
    source.coarse_height = [&world](double x, double z, int spacing) {
        return world.GetTerrainHeightAtCoarse(
            static_cast<float>(x), static_cast<float>(z), spacing);
    };
    source.density = [&world](double x, double y, double z) {
        return world.get_density_at(
            {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)});
    };
    source.volume_density = [&world](double x, double y, double z, double height, int step) {
        return world.SamplePristineFarDensity(
            {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)},
            static_cast<float>(height),
            static_cast<std::uint32_t>(step),
            World::FarCaveMode::BandLimited);
    };
    source.water_level = [&world](double x, double z) {
        return world.WaterLevelAt(static_cast<float>(x), static_cast<float>(z));
    };
    source.biome_id = [&world](double x, double z) {
        return world.BiomeIdAt(static_cast<float>(x), static_cast<float>(z));
    };
    source.surface_break = [&world](int x, int z) {
        const auto opening = world.SurfaceBreakInCell(x, z);
        return SweepSurfaceBreak{
            opening.found, opening.x, opening.z, opening.radius, opening.depth};
    };
    source.surface_break_cell_size_m = world.SurfaceBreakCellSize();
    source.biomes_enabled = world.biomes_enabled();
    return source;
}

SweepReport RunSweep(const SweepSource& source, const SweepOptions& options) {
    ValidateSweepOptions(options);
    if (!source.height || !source.coarse_height || !source.density) {
        throw std::invalid_argument("sweep requires height, coarse height and density providers");
    }
    SweepReport report;
    report.options = options;
    for (const auto* id : kClasses) {
        SweepClassResult result;
        result.class_id = id;
        report.classes.push_back(std::move(result));
    }
    SelectSlopes(source, report);
    SelectCaves(source, report);
    SelectBorders(source, report, true);
    SelectBorders(source, report, false);
    auto rng = ClassRng(options, 4);
    for (std::size_t i = 0; i < options.samples_per_class; ++i) {
        auto camera = RandomSample(rng, options);
        camera.camera_ground_m = Height(source, camera.x, camera.z);
        report.classes[4].samples.push_back(camera);
        ++report.classes[4].examined;
    }
    for (auto& result : report.classes) {
        result.selected = result.samples.size();
    }
    report.skipped_classes.push_back({"volumetric_mesh",
                                      "actual volume mesher requires tile identity and density "
                                      "lattice; only height proxies checked"});
    if (!source.props) {
        report.skipped_classes.push_back({"props", "prop producer unavailable"});
    }
    DensitySampler density(source, report);
    try {
        CheckSeams(source, report, density);
        bool prop_coverage_truncated = false;
        for (std::size_t class_index = 0; class_index < report.classes.size(); ++class_index) {
            const auto& result = report.classes[class_index];
            auto roof_rng = ClassRng(options, class_index + kClasses.size());
            for (std::size_t i = 0; i < result.samples.size(); ++i) {
                const auto& sample = result.samples[i];
                CheckRoof(source, density, report, result, i, sample.x, sample.z);
                if (class_index == 1 && sample.radius_m > 0) {
                    // Two additional columns inside the footprint's inscribed square.
                    for (int column = 0; column < 2; ++column) {
                        const double dx = static_cast<double>(roof_rng.Next() % 1001) / 1000 - 0.5;
                        const double dz = static_cast<double>(roof_rng.Next() % 1001) / 1000 - 0.5;
                        CheckRoof(source,
                                  density,
                                  report,
                                  result,
                                  i,
                                  sample.x + dx * sample.radius_m,
                                  sample.z + dz * sample.radius_m);
                    }
                }
                if (class_index != 4 && source.props) {
                    if (report.prop_anchors < kSweepMaxPropAnchors) {
                        CheckProps(source, density, report, result, i);
                    } else {
                        prop_coverage_truncated = true;
                    }
                }
            }
        }
        if (prop_coverage_truncated) {
            report.skipped_classes.push_back(
                {"props", "remaining anchors omitted by two-run placement budget"});
        }
    } catch (const DensityBudgetReached&) {
        report.skipped_classes.push_back(
            {"density_checks", "density sample budget exhausted; remaining checks omitted"});
    }
    SortFindings(report);
    return report;
}

SweepReport RunSweep(const Systems::SHIELD_WorldSystem& world,
                     const SweepOptions& options,
                     const std::function<std::vector<SweepProp>(double, double)>& props) {
    const auto scope = world.acquire_worldgen_sample_scope();
    auto source = MakeSweepSource(world);
    source.props = props;
    return RunSweep(source, options);
}

std::string ToJson(const SweepReport& report) {
    using Json = nlohmann::ordered_json;
    const auto& options = report.options;
    Json document = Json::object();
    document["schema"] = "luminumbra.world_anomaly_sweep.v1";
    document["options"] = {{"seed", options.seed},
                           {"samples_per_class", options.samples_per_class},
                           {"extent_mm", Mm(options.extent_m)},
                           {"candidate_pool_per_class", options.candidate_pool_per_class},
                           {"floating_tolerance_mm", Mm(options.floating_tolerance_m)},
                           {"buried_tolerance_mm", Mm(options.buried_tolerance_m)},
                           {"thin_roof_threshold_mm", Mm(options.thin_roof_threshold_m)},
                           {"lod_seam_tolerance_mm", Mm(options.lod_seam_tolerance_m)}};
    if (options.sampling_seed) {
        document["options"]["sampling_seed"] = *options.sampling_seed;
    }
    document["limits"] = {
        {"density_samples", kSweepMaxDensitySamples},
        {"catalogue_cells", kSweepMaxCatalogueCells},
        {"prop_anchors", kSweepMaxPropAnchors},
        {"props_per_anchor", kSweepMaxPropsPerAnchor},
        {"prop_radius_mm", Mm(kSweepPropRadiusM)},
        {"column_step_mm", Mm(kSweepColumnStepM)},
        {"column_depth_mm", Mm(kSweepColumnDepthM)},
        {"column_above_mm", Mm(kSweepColumnAboveM)},
        {"prop_search_above_mm", Mm(kSweepPropSearchAboveM)},
        {"placement_density_samples_per_anchor", kSweepMaxDensitySamples},
        {"total_density_sample_limit", (kSweepMaxPropAnchors + 1) * kSweepMaxDensitySamples},
        {"refinement_steps", kSweepRefinementSteps}};
    document["density_samples"] = report.density_samples;
    document["prop_anchors"] = report.prop_anchors;
    document["props_checked"] = report.props_checked;
    document["classes"] = Json::array();
    for (const auto& result : report.classes) {
        Json samples = Json::array();
        for (const auto& sample : result.samples) {
            samples.push_back({{"x_mm", Mm(sample.x)},
                               {"z_mm", Mm(sample.z)},
                               {"radius_mm", Mm(sample.radius_m)},
                               {"depth_mm", Mm(sample.depth_m)}});
        }
        document["classes"].push_back({{"class", result.class_id},
                                       {"examined", result.examined},
                                       {"selected", result.selected},
                                       {"skipped_reason", result.skipped_reason},
                                       {"samples", std::move(samples)}});
    }
    document["skipped_classes"] = Json::array();
    for (const auto& skip : report.skipped_classes) {
        document["skipped_classes"].push_back({{"class", skip.class_id}, {"reason", skip.reason}});
    }
    document["findings"] = Json::array();
    for (const auto& finding : report.findings) {
        Json item = {{"class", finding.class_id},
                     {"sample_index", finding.sample_index},
                     {"check_id", finding.check_id},
                     {"x_mm", Mm(finding.x)},
                     {"y_mm", Mm(finding.y)},
                     {"z_mm", Mm(finding.z)},
                     {"measured_mm", Mm(finding.measured_m)},
                     {"threshold_mm", Mm(finding.threshold_m)},
                     {"detail", finding.detail},
                     {"no_ground_found", finding.no_ground_found}};
        if (finding.check_id == "lod_seam_gap") {
            item["fine_height_mm"] = Mm(finding.fine_height_m);
            item["coarse_interpolated_height_mm"] = Mm(finding.coarse_height_m);
        }
        item["review_camera"] = ReviewCamera(report, finding);
        document["findings"].push_back(std::move(item));
    }
    return document.dump(2) + '\n';
}

std::string ToSummary(const SweepReport& report) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "World anomaly sweep seed " << report.options.seed << ": " << report.findings.size()
        << " findings; " << report.density_samples << " check density queries; "
        << report.prop_anchors << " placement runs, " << report.props_checked << " props checked\n";
    for (const auto& result : report.classes) {
        out << result.class_id << ": " << result.selected << " selected / " << result.examined
            << " examined";
        if (!result.skipped_reason.empty()) {
            out << " (" << result.skipped_reason << ')';
        }
        out << '\n';
    }
    std::map<std::string, std::size_t> counts;
    for (const auto& finding : report.findings) {
        ++counts[finding.check_id];
    }
    for (const auto& [check, count] : counts) {
        out << check << ": " << count << '\n';
    }
    constexpr std::size_t kSummaryFindings = 12;
    for (std::size_t i = 0; i < std::min(kSummaryFindings, report.findings.size()); ++i) {
        const auto& finding = report.findings[i];
        out << finding.class_id << '/' << finding.check_id << " (" << Mm(finding.x) << ", "
            << Mm(finding.y) << ", " << Mm(finding.z) << ") mm: " << Mm(finding.measured_m)
            << " mm [" << finding.detail << "]\n";
    }
    for (const auto& skip : report.skipped_classes) {
        out << "skipped " << skip.class_id << ": " << skip.reason << '\n';
    }
    return out.str();
}
} // namespace Luminumbra::world
