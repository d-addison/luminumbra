// Standalone mountain survey. Only test data and diagnostic outputs live here.
#include "MountainSurvey.h"
#include "world/LandmarkStart.h"
#include "world/TerrainPresetLoader.h"
#include "world/TerrainSpawn.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra;
using namespace Luminumbra::World::Mountains;

struct Options {
    fs::path output = "mountain-survey";
    std::vector<fs::path> presets;
    int seed = 424242;
    int size_m = 8000;
    int step_m = 16;
    int seeds = 1;               // consecutive seeds from --seed; maps only for the first
    double require_share = 0;    // each seed must put a landmark in reach of this share of starts
    double require_walkable = 0; // each seed must keep this share of its land walkable
    bool require_passes = false; // every long ridge line needs two walkable passes
    bool require_spawn = false;  // the player start must not be walled in
    bool require_start_landmark = false; // the real start sees a landmark, not only the lattice
    bool maps = true;
};

int Number(std::string_view input) {
    int parsed = 0;
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, parsed);
    if (result.ec != std::errc{} || result.ptr != end) {
        throw std::invalid_argument("expected an integer, got " + std::string(input));
    }
    return parsed;
}

Options ParseArgs(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (!arg.starts_with("-")) {
            options.presets.emplace_back(arg);
        } else if (arg == "--require-passes") {
            options.require_passes = true;
        } else if (arg == "--require-spawn") {
            options.require_spawn = true;
        } else if (arg == "--require-start-landmark") {
            options.require_start_landmark = true;
        } else if (i + 1 == argc) {
            throw std::invalid_argument("missing value for " + arg);
        } else if (arg == "--out") {
            options.output = argv[++i];
        } else if (arg == "--seed") {
            options.seed = Number(argv[++i]);
        } else if (arg == "--size-m") {
            options.size_m = Number(argv[++i]);
        } else if (arg == "--step-m") {
            options.step_m = Number(argv[++i]);
        } else if (arg == "--seeds") {
            options.seeds = Number(argv[++i]);
        } else if (arg == "--require-landmarks") {
            options.require_share = std::stod(argv[++i]);
        } else if (arg == "--require-walkable") {
            options.require_walkable = std::stod(argv[++i]);
        } else {
            throw std::invalid_argument("unknown argument " + arg);
        }
    }
    if (options.seeds < 1 || options.require_share < 0 || options.require_share > 1 ||
        options.require_walkable < 0 || options.require_walkable > 1) {
        throw std::invalid_argument(
            "--seeds needs 1 or more and --require-landmarks/--require-walkable 0 to 1");
    }
    if (options.presets.empty() || options.output.empty()) {
        throw std::invalid_argument("supply at least one preset and a nonempty output directory");
    }
    if (options.seed > std::numeric_limits<int>::max() - 32) {
        throw std::invalid_argument("seed leaves no room for generator channel offsets");
    }
    return options;
}

template<typename Pixel>
void WritePpm(const fs::path& path, std::size_t width, std::size_t height, const Pixel& pixel) {
    std::ofstream output(path.string(), std::ios::binary);
    output << "P6\n" << width << ' ' << height << "\n255\n";
    for (std::size_t y = 0; y < height; ++y) {
        for (std::size_t x = 0; x < width; ++x) {
            const Vec3 rgb = glm::clamp(pixel(x, y), 0.0f, 255.0f);
            for (const float value : {rgb.r, rgb.g, rgb.b}) {
                output.put(static_cast<char>(static_cast<u8>(std::lround(value))));
            }
        }
    }
    output.close();
    if (!output) {
        throw std::runtime_error("failed writing " + path.string());
    }
}

// Metres above sea level. Never normalize colours to the local maximum.
Vec3 Tint(float height) {
    struct Stop {
        float level;
        Vec3 rgb;
    };
    static const auto palette = std::to_array<Stop>({
        {0, {49, 106, 75}},
        {40, {132, 163, 90}},
        {90, {201, 185, 118}},
        {155, {167, 124, 89}},
        {215, {148, 144, 143}},
        {290, {245, 250, 255}},
    });
    for (std::size_t i = 1; i < palette.size(); ++i) {
        const auto& a = palette[i - 1];
        const auto& b = palette[i];
        if (height <= b.level) {
            const float t = std::max(0.0f, (height - a.level) / (b.level - a.level));
            return glm::mix(a.rgb, b.rgb, t);
        }
    }
    return palette.back().rgb;
}

Vec3 Water(float depth) {
    return glm::mix(Vec3(58, 157, 196), Vec3(18, 65, 134), std::clamp(depth / 20.0f, 0.0f, 1.0f));
}

void WriteMap(const fs::path& path, const Grid& grid) {
    const auto side = grid.side;
    const Vec3 light = glm::normalize(Vec3(-1.0f, 1.3f, -1.0f));
    WritePpm(path, side, side, [&](std::size_t x, std::size_t z) {
        const auto i = z * side + x;
        const auto& cell = grid.cells[i];
        if (!cell.dry()) {
            return Water(cell.water - cell.height);
        }
        const auto gradient = [&](std::size_t axis, std::size_t stride) {
            const auto back = axis == 0 ? i : i - stride;
            const auto forward = axis + 1 == side ? i : i + stride;
            const float run = axis == 0 || axis + 1 == side ? grid.step : 2.0f * grid.step;
            return (grid.cells[forward].height - grid.cells[back].height) / run;
        };
        const Vec3 normal = glm::normalize(Vec3(-gradient(x, 1), 1.0f, -gradient(z, side)));
        const float shade = 0.42f + 0.75f * std::max(0.0f, glm::dot(normal, light));
        return Tint(cell.height) * shade;
    });
}

// Two pixels per interval horizontally and one per metre vertically. Extend
// the sky or bed for outliers without rescaling the other profiles.
void WriteProfile(const fs::path& path, const Grid& grid, std::size_t peak) {
    const auto start = peak / grid.side * grid.side;
    int top = 350, bottom = -50;
    for (std::size_t x = 0; x < grid.side; ++x) {
        const auto& p = grid.cells[start + x];
        top = std::max(top, 20 + static_cast<int>(std::ceil(std::max(p.height, p.water))));
        bottom = std::min(bottom, static_cast<int>(std::floor(p.height)) - 5);
    }
    const auto rows = static_cast<std::size_t>(top - bottom + 1);
    WritePpm(path, 2 * grid.side - 1, rows, [&](std::size_t x, std::size_t y) {
        const auto& a = grid.cells[start + x / 2];
        const auto& b = grid.cells[start + (x + 1) / 2];
        const float ground = (a.height + b.height) * 0.5f;
        const float level = (a.water + b.water) * 0.5f;
        const int metres = top - static_cast<int>(y);
        const float h = static_cast<float>(metres);
        if (h <= ground) {
            const float depth = std::min((ground - h) / 90.0f, 1.0f);
            return glm::mix(Tint(ground), Vec3(58, 48, 44), depth);
        }
        if (h <= level) {
            return Water(level - h);
        }
        if (x == 2 * (peak % grid.side) && h - ground < 16.0f) {
            return Vec3(194, 66, 35);
        }
        const auto sky = glm::mix(Vec3(152, 193, 222),
                                  Vec3(251, 244, 222),
                                  static_cast<float>(y) / static_cast<float>(rows));
        return metres % 50 == 0 ? sky * 0.86f : sky;
    });
}

Verdict Run(const Options& options, std::size_t index, JobSystem& jobs) {
    const auto start = std::chrono::steady_clock::now();
    const auto& path = options.presets[index];
    const auto loaded = world::LoadTerrainPreset(path, fs::path(LUMINUMBRA_SOURCE_ROOT) / "data");
    for (const auto& warning : loaded.warnings) {
        std::cerr << warning << '\n';
    }
    if (!loaded.ok) {
        std::string message = "preset load failed for " + path.string();
        for (const auto& error : loaded.errors) {
            message += "\n" + error;
        }
        throw std::runtime_error(message);
    }

    const Generator generator(&jobs, nullptr, loaded.params, options.seed);
    const auto grid = Sample(generator, jobs, options.size_m, options.step_m);
    auto survey = Measure(grid, jobs);
    const auto prefix =
        std::to_string(index + 1) + "-" + path.stem().string() + "-" + std::to_string(options.seed);
    const auto map = prefix + "-map.ppm";
    const auto profile = prefix + "-profile.ppm";
    auto& report = survey.report;
    report["schema"] = "luminumbra.mountain_probe.v1";
    report["preset"] = path.filename().string();
    report["content_hash"] = loaded.preset_content_hash;
    report["seed"] = options.seed;
    report["size_m"] = options.size_m;
    report["requested_step_m"] = options.step_m;
    report["activation"] = Activation(generator, jobs, grid, survey);
    // World creation does this once; time it on its own so the cost of a landmark start shows.
    const auto begun = std::chrono::steady_clock::now();
    const auto spawn_position = World::TerrainSpawn(generator);
    const std::chrono::duration<double, std::milli> search_ms =
        std::chrono::steady_clock::now() - begun;
    // Judge the real start with the preset's own landmark window when the rule is on, so the
    // report and map show the landmark the start search asked for.
    Window spawn_window{};
    if (loaded.params.start.enabled) {
        const auto& rule = loaded.params.start;
        spawn_window = {std::max(rule.min_relief_m, 1.0f),
                        World::LandmarkSight::kWalkSpeedMS * std::max(rule.min_walk_s, 0.0f),
                        World::LandmarkSight::kWalkSpeedMS *
                            std::max(rule.max_walk_s, rule.min_walk_s + 1.0f)};
    }
    report["spawn"] = Spawn(spawn_position, grid, survey, spawn_window);
    report["start_search"] = {{"landmark_rule", loaded.params.start.enabled},
                              {"milliseconds", search_ms.count()}};
    if (loaded.params.start.enabled) {
        const auto choice = World::ChooseStart(generator);
        auto& search = report["start_search"];
        search["met"] = choice.met;
        search["fallback"] = choice.fallback;
        search["capped"] = choice.capped;
        search["candidates"] = choice.candidates;
        search["rank"] = choice.rank;
        search["reach_m"] = choice.reach_m;
        search["path_m"] = choice.path_m;
        search["relief_m"] = choice.relief_m;
    }
    report["map"] = map;
    report["profile"] = profile;
    if (options.maps) {
        WriteMap(options.output / map, grid);
        WriteProfile(options.output / profile, grid, survey.peaks.front());
    }
    const auto json = options.output / (prefix + ".json");
    std::ofstream output(json.string());
    output << report.dump(2) << '\n';
    output.close();
    if (!output) {
        throw std::runtime_error("failed writing " + json.string());
    }
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
    std::cout << json.string() << "  " << grid.cells.size() << " samples at " << grid.step << " m  "
              << elapsed.count() << " s\n";
    const auto& spawn = report.at("spawn");
    if (report.at("start_search").at("landmark_rule").get<bool>()) {
        const auto& search = report.at("start_search");
        std::cout << "  start search: " << search.at("milliseconds").get<double>() << " ms, "
                  << search.at("candidates").get<int>() << " candidates, "
                  << (search.at("met").get<bool>() ? "met" : "NOT met") << '\n';
    }
    if (spawn.contains("landmark")) {
        const auto& landmark = spawn.at("landmark");
        std::cout << "  start landmark: " << (landmark.at("found").get<bool>() ? "yes" : "no");
        if (landmark.at("found").get<bool>()) {
            std::cout << "  path " << landmark.at("path_m").get<float>() << " m  relief "
                      << landmark.at("relief_m").get<float>() << " m";
        }
        std::cout << '\n';
    }
    return Judge(report);
}

void Report(
    const Options& options, const fs::path& preset, int seed, const Verdict& verdict, int& status) {
    const Requirements required{options.require_share,
                                options.require_walkable,
                                options.require_passes,
                                options.require_spawn,
                                options.require_start_landmark};
    for (const auto& what : Failures(verdict, required)) {
        std::cerr << preset.string() << " seed " << seed << ": " << what << '\n';
        status = 3;
    }
}
} // namespace

int main(int argc, char** argv) try {
    const auto options = ParseArgs(argc, argv);
    fs::create_directories(options.output);
    Luminumbra::JobSystem jobs;
    jobs.startup(kWorkers);
    int status = 0;
    for (std::size_t index = 0; index < options.presets.size(); ++index) {
        try {
            for (int k = 0; k < options.seeds; ++k) {
                auto each = options;
                each.seed += k;
                each.maps = k == 0;
                Report(options, options.presets[index], each.seed, Run(each, index, jobs), status);
            }
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            status = 1;
        }
    }
    return status;
} catch (const std::exception& error) {
    std::cerr << error.what()
              << "\nusage: mountain_probe [--out DIR] [--seed N] "
                 "[--size-m N] [--step-m N] [--seeds N] [--require-landmarks SHARE] "
                 "[--require-walkable SHARE] [--require-passes] "
                 "[--require-spawn] [--require-start-landmark] PRESET.json ...\n";
    return 2;
}
