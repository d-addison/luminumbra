// Standalone mountain survey. Only test data and diagnostic outputs live here.
#include "MountainSurvey.h"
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
    int seeds = 1;            // consecutive seeds from --seed; maps only for the first
    double require_share = 0; // each seed must put a landmark in reach of this share of starts
    double require_walkable = 0; // each seed must keep this share of its land walkable
    bool require_passes = false; // every long ridge line needs two walkable passes
    bool require_spawn = false;  // the player start must not be walled in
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

// What one seed measured that a --require flag can judge.
struct Verdict {
    double landmark_share = 0;
    double walkable_share = 0;
    bool every_ridge_line_passable = true;
    bool spawn_trapped = false;
};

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
    report["spawn"] = Spawn(World::TerrainSpawn(generator), grid, survey);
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
    const auto& passes = report.at("passes");
    const auto& trapped = report.at("spawn").at("trapped");
    return {report.at("landmarks").at("share").get<double>(),
            report.at("walkable_share_of_land").get<double>(),
            passes.at("ridge_lines_over_1500m") ==
                passes.at("ridge_lines_over_1500m_with_two_walkable_passes"),
            trapped.is_boolean() && trapped.get<bool>()};
}

void Judge(
    const Options& options, const fs::path& preset, int seed, const Verdict& verdict, int& status) {
    const auto fail = [&](const std::string& what) {
        std::cerr << preset.string() << " seed " << seed << ": " << what << '\n';
        status = 3;
    };
    if (verdict.landmark_share < options.require_share) {
        fail("landmark share " + std::to_string(verdict.landmark_share) + " below " +
             std::to_string(options.require_share));
    }
    if (verdict.walkable_share < options.require_walkable) {
        fail("walkable share of land " + std::to_string(verdict.walkable_share) + " below " +
             std::to_string(options.require_walkable));
    }
    if (options.require_passes && !verdict.every_ridge_line_passable) {
        fail("a ridge line over 1500 m has fewer than two walkable passes");
    }
    if (options.require_spawn && verdict.spawn_trapped) {
        fail("the player start cannot reach a kilometre of walkable ground");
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
                Judge(options, options.presets[index], each.seed, Run(each, index, jobs), status);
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
                 "[--require-spawn] PRESET.json ...\n";
    return 2;
}
