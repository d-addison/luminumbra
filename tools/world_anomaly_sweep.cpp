// CPU-only diagnostic entry; stdout contains only the canonical JSON document.
#include "../src/startup/CommonLibraryIsa.h"
#include "HydroDomain.h"
#include "StationDiscoveryArguments.h"
#include "WorldAnomalyChecks.h"

#include <charconv>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include <spdlog/logger.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "../src/luminumbra_client/WorldDressing.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/BiomeTable.h"
#include "world/FarTierTable.h"
#include "world/TerrainPresetLoader.h"
#include "world/WorldAnomalySweep.h"

namespace Luminumbra::WorldAnomalySweepTool {
using namespace Luminumbra::world;
using Luminumbra::StationDiscoveryCli::ArgumentChar;
using Luminumbra::StationDiscoveryCli::ArgumentPath;
using Luminumbra::StationDiscoveryCli::ArgumentText;
using Luminumbra::StationDiscoveryCli::UsageError;

// Shared by the CLI and its headless engine regression, with no client library.
std::vector<SweepProp>
DressingProps(const Systems::SHIELD_WorldSystem& world, double anchor_x, double anchor_z) {
    Client::WorldDressingParams params;
    params.anchor_x = static_cast<float>(anchor_x);
    params.anchor_z = static_cast<float>(anchor_z);
    params.prop_radius_m = static_cast<float>(kSweepPropRadiusM);
    params.tree_palette_count = 1;
    params.rock_palette_count = 1;
    params.bush_palette_count = 1;
    params.compute_wildlife = false;
    Client::WorldDressingCallbacks callbacks;
    callbacks.terrain_height = [&world](float x, float z) {
        return world.GetTerrainHeightAt(x, z);
    };
    callbacks.water_level = [&world](float x, float z) {
        return world.WaterLevelAt(x, z);
    };
    std::size_t density_queries = 0;
    callbacks.density_at = [&world, &density_queries](float x, float y, float z) {
        if (density_queries == kSweepMaxDensitySamples) {
            throw std::runtime_error("placement density budget exhausted");
        }
        ++density_queries;
        return world.get_density_at({x, y, z});
    };
    callbacks.structure_in_cell = [&world](int x, int z) {
        return world.StructureOccupiesSurfaceCell(x, z);
    };
    callbacks.vegetation_density = [&world](float x, float z) {
        return world.biomes_enabled()
                   ? world.biome_table().vegetation_for(world.BiomeIdAt(x, z)).density
                   : 0.3f;
    };
    const auto placements = Client::ComputeWorldDressing(params, callbacks);
    // Check each addend before summing; the output vector is bounded to 65536 props.
    if (placements.trees.size() > kSweepMaxPropsPerAnchor ||
        placements.rocks.size() > kSweepMaxPropsPerAnchor - placements.trees.size() ||
        placements.bushes.size() >
            kSweepMaxPropsPerAnchor - placements.trees.size() - placements.rocks.size()) {
        throw std::runtime_error("placement count exceeds sweep budget");
    }
    std::vector<SweepProp> props;
    props.reserve(placements.trees.size() + placements.rocks.size() + placements.bushes.size());
    for (const auto& tree : placements.trees) {
        props.push_back({"tree", tree.position.x, tree.position.y, tree.position.z, 0});
    }
    for (const auto& rock : placements.rocks) {
        props.push_back(
            {"rock", rock.position.x, rock.position.y, rock.position.z, 0.35f * rock.scale.x});
    }
    for (const auto& bush : placements.bushes) {
        props.push_back(
            {"bush", bush.position.x, bush.position.y, bush.position.z, 0.12f * bush.scale.x});
    }
    return props;
}

namespace {
struct CliOptions {
    std::optional<int> sampling_seed;
    SweepOptions sweep{.thin_roof_threshold_m = 2};
    std::filesystem::path preset, output;
    bool fail_on_findings = false;
};

template<typename T>
T Number(const ArgumentChar* argument) {
    const auto text = ArgumentText(argument);
    T value{};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
        throw UsageError("invalid numeric argument");
    }
    return value;
}

CliOptions Parse(int argc, ArgumentChar** argv) {
    CliOptions options;
    std::set<std::string> seen;
    for (int index = 1; index < argc; ++index) {
        const auto key = ArgumentText(argv[index]);
        if (!seen.insert(key).second) {
            throw UsageError("duplicate argument");
        }
        if (key == "--fail-on-findings") {
            options.fail_on_findings = true;
            continue;
        }
        if (key != "--preset" && key != "--sampling-seed" && key != "--seed" &&
            key != "--samples-per-class" && key != "--extent-m" && key != "--out" &&
            key != "--thin-roof-voxels") {
            throw UsageError("unknown argument");
        }
        if (++index == argc) {
            throw UsageError("missing argument value");
        }
        if (key == "--preset") {
            options.preset = ArgumentPath(argv[index]);
        } else if (key == "--out") {
            options.output = ArgumentPath(argv[index]);
            if (options.output.empty()) {
                throw UsageError("empty output path");
            }
        } else if (key == "--sampling-seed") {
            options.sampling_seed = Number<int>(argv[index]);
        } else if (key == "--seed") {
            options.sweep.seed = Number<int>(argv[index]);
        } else if (key == "--thin-roof-voxels") {
            const auto voxels = Number<int>(argv[index]);
            if (voxels < 1 || voxels > 8) {
                throw UsageError("roof threshold must be 1 to 8 voxels");
            }
            options.sweep.thin_roof_threshold_m = voxels;
        } else if (key == "--samples-per-class") {
            options.sweep.samples_per_class = Number<std::size_t>(argv[index]);
        } else {
            options.sweep.extent_m = Number<double>(argv[index]);
        }
    }
    if (options.preset.empty() || seen.count("--seed") == 0) {
        throw UsageError("--preset and --seed are required");
    }
    try {
        ValidateSweepOptions(options.sweep);
        if (options.sampling_seed) {
            auto selection = options.sweep;
            selection.seed = *options.sampling_seed;
            ValidateSweepOptions(selection);
        }
    } catch (const std::invalid_argument& error) {
        throw UsageError(error.what());
    }
    return options;
}

void WriteDocument(const std::filesystem::path& path, const std::string& document) {
    if (path.empty()) {
        std::cout << document;
        std::cout.flush();
        if (!std::cout) {
            throw std::runtime_error("cannot write JSON to stdout");
        }
        return;
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << document;
    output.flush();
    if (!output) {
        throw std::runtime_error("cannot write JSON output file");
    }
    output.close();
    if (!output) {
        throw std::runtime_error("cannot close JSON output file");
    }
}
} // namespace

void CheckTerrainQueryParameters(const Systems::TerrainGenParams& params) {
    // Same refusal as station discovery: noise octave loops and the surface-break
    // feature search have no cap of their own, so a hostile preset would hang the sweep.
    if (params.octaves < 1 || params.octaves > 32 ||
        (params.surface_breaks_enabled &&
         (params.feature_cell_size <= 0 || params.max_feature_radius < 3 ||
          params.surface_break_density < 0 || params.surface_break_density > 1))) {
        throw std::runtime_error("unsupported terrain query parameters");
    }
}

int RunCli(int argc, ArgumentChar** argv) {
    try {
        const auto options = Parse(argc, argv);
        // Register before the engine's lazy logging initializer, avoiding log files
        // and keeping diagnostic logging separate from the JSON document.
        if (!spdlog::get("LUMINUMBRA")) {
            auto logger = std::make_shared<spdlog::logger>(
                "LUMINUMBRA", std::make_shared<spdlog::sinks::stderr_color_sink_mt>());
            logger->set_pattern("%v");
            spdlog::register_logger(logger);
        }
#ifdef _WIN32
        if (_setmode(_fileno(stdout), _O_BINARY) == -1) {
            throw std::runtime_error("cannot set binary stdout mode");
        }
#endif
        const auto loaded = LoadTerrainPreset(options.preset);
        if (!loaded.ok) {
            throw std::runtime_error("cannot load terrain preset");
        }
        // Cameras lie within +/-extent; every seam, handover, prop and gradient probe stays within
        // the far outer radius of its camera, so that bound covers all sampled positions.
        Tools::CheckHydroDomain(loaded.params,
                                {0, 0},
                                options.sweep.extent_m + Luminumbra::World::kFarOuterRadiusMeters);
        CheckTerrainQueryParameters(loaded.params);
        const Systems::SHIELD_WorldSystem world(
            nullptr, nullptr, loaded.params, options.sweep.seed);
        const auto scope = world.acquire_worldgen_sample_scope();
        auto source = MakeSweepSource(world);
        source.props = [&world](double x, double z) {
            return DressingProps(world, x, z);
        };
        // Restrict wet/dry bisection to river and lake water above the sea plane.
        source.water_level = [&world](double x, double z) {
            const auto wx = static_cast<float>(x);
            const auto wz = static_cast<float>(z);
            const float level = world.WaterLevelAt(wx, wz);
            return level == SEA_LEVEL ? world.GetTerrainHeightAt(wx, wz) : level;
        };
        const auto report = RunVoxelSweep(
            std::move(source),
            options.sweep,
            [&world](Chunk& chunk) { world.GenerateChunkData(chunk); },
            options.sampling_seed);
        const auto document = VoxelSweepJson(report, loaded.preset_content_hash);
        const auto summary = ToSummary(report);
        WriteDocument(options.output, document);
        std::cerr << summary;
        std::cerr.flush();
        if (!std::cerr) {
            return 1;
        }
        return options.fail_on_findings && !report.findings.empty() ? 1 : 0;
    } catch (const UsageError& error) {
        std::cerr
            << "usage: world_anomaly_sweep --preset <path> --seed <int> "
               "[--sampling-seed N] [--samples-per-class N] [--extent-m M] [--thin-roof-voxels N] "
               "[--out <file>] [--fail-on-findings]\n"
            << error.what() << '\n';
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "world anomaly sweep failed: " << error.what() << '\n';
        return 1;
    }
}
} // namespace Luminumbra::WorldAnomalySweepTool

#ifndef LUMINUMBRA_WORLD_ANOMALY_SWEEP_NO_MAIN
#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    if (!Luminumbra::Startup::SupportsCommonLibrary()) {
        return 1;
    }
    return Luminumbra::WorldAnomalySweepTool::RunCli(argc, argv);
}
#endif
