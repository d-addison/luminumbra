#include "TerrainAnalysis.h"
#include "luminumbra_client/rendering/LiquidReport.h"
#include "world/FarLodStore.h"
#include "world/FarTierTable.h"
#include "world/LakeField.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra;
using namespace Luminumbra::World::Analysis;

// Visit one column per lake cell. The second pass measures reuse of the finished lists.
void ReportLakeCache(const fs::path& root) {
    const auto preset =
        world::LoadTerrainPreset(root / "worlds/atlas/presets/default.json", root / "data");
    if (!preset.ok || !preset.params.lakes_enabled)
        throw std::runtime_error("expected a default preset with lakes");
    using World::LakeField;
    for (const bool client : {false, true}) {
        Generator generator(nullptr, nullptr, preset.params, 424242);
        if (client)
            generator.set_hydro_cache_regions(Generator::kClientHydroCacheRegions);
        const float radius = client ? static_cast<float>(World::kFarOuterRadiusMeters)
                                    : static_cast<float>(LakeField::kCellM);
        const auto first = LakeField::CellOf(-radius);
        const auto last = LakeField::CellOf(radius);
        for (int pass = 1; pass <= 2; ++pass) {
            for (auto z = first; z <= last; ++z) {
                for (auto x = first; x <= last; ++x) {
                    (void)generator.GeneratedWaterAt(static_cast<float>(x * LakeField::kCellM),
                                                     static_cast<float>(z * LakeField::kCellM));
                }
            }
            const auto stats = generator.lake_cache_stats();
            std::cout << (client ? "client" : "server") << " pass " << pass << " radius_m "
                      << radius << " payload_bytes " << stats.payload_bytes << " shape_bytes "
                      << stats.shape_bytes << " lake_bytes " << stats.lake_bytes
                      << " neighborhood_bytes " << stats.neighborhood_bytes << " shapes "
                      << stats.shapes.entries << " candidates " << stats.candidates.entries
                      << " neighborhoods " << stats.neighborhoods.entries << " shapes_built "
                      << stats.shapes.built << " candidates_built " << stats.candidates.built
                      << " neighborhoods_built " << stats.neighborhoods.built << '\n';
        }
    }
}

void Map(const fs::path& path, const Region& grid) {
    std::vector<unsigned char> rgb(3 * side * side * 3);
    for (std::size_t i = 0; i < grid.size(); ++i) {
        const auto& p = grid[i];
        const auto j = 3 * ((i / side) * 3 * side + i % side);
        const auto grey = static_cast<u8>(std::clamp(64.0f + p.height * 2, 0.0f, 255.0f));
        rgb[j] = rgb[j + 1] = grey;
        rgb[j + 2] = p.water >= p.height ? 255 : grey;
        rgb[j + 3 * side] = static_cast<u8>(p.slope * 2.8f);
        rgb[j + 3 * side + 1] = static_cast<u8>(240 - p.slope * 2.6f);
        for (std::size_t c = 0; c < 3; ++c)
            rgb[j + 6 * side + c] = static_cast<u8>(40 + ((p.biome + 1) * (83 + 47 * c)) % 210);
    }
    if (!stbi_write_png(path.string().c_str(), 3 * side, side, 3, rgb.data(), 0))
        throw std::runtime_error("failed to write terrain map");
}
} // namespace

int main(int argc, char** argv) try {
    const fs::path root = LUMINUMBRA_SOURCE_ROOT;
    if (argc == 2 && std::string_view(argv[1]) == "--lake-cache") {
        ReportLakeCache(root);
        return 0;
    }
    if (argc < 2 || argc > 4) {
        std::cerr << "usage: terrain_report OUTPUT.json [preset-directory] [png-directory]\n"
                  << "       terrain_report --lake-cache\n";
        return 2;
    }
    const fs::path presets = argc >= 3 ? fs::path(argv[2]) : root / "worlds/atlas/presets";
    if (argc == 4)
        fs::create_directories(argv[3]);
    nlohmann::json report;
    // One independently addressable row per signed sample, including dry beds.
    // Keep the aggregate report and its historical pins byte-compatible.
    std::ofstream liquids(std::string(argv[1]) + ".liquid.jsonl");
    liquids.exceptions(std::ios::badbit | std::ios::failbit);
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(presets))
        if (entry.path().extension() == ".json")
            paths.push_back(entry.path());
    std::ranges::sort(paths);
    for (const auto& path : paths) {
        const auto name = path.stem().string();
        const auto loaded = world::LoadTerrainPreset(path, root / "data");
        if (!loaded.ok)
            throw std::runtime_error(loaded.errors.front());
        for (int seed : seeds) {
            Generator generator(nullptr, nullptr, loaded.params, seed);
            const auto grid = Sample(generator);
            auto& row = report[name][std::to_string(seed)];
            row = Measure(grid, generator);
            row["digest"] = Digest(generator);
            namespace Liquid = Rendering::Liquid;
            const auto identity = World::ComputeTerrainParamsHash(generator.get_params(), seed);
            row["terrain_identity"] = std::to_string(identity);
            row["content_hash"] = loaded.preset_content_hash;
            Liquid::Grid observed;
            Liquid::Grid reference;
            for (std::size_t i = 0; i < grid.size(); ++i) {
                const int x = (static_cast<int>(i % side) - static_cast<int>(side / 2)) * pitch;
                const int z = (static_cast<int>(i / side) - static_cast<int>(side / 2)) * pitch;
                const auto column = Liquid::Observe(
                    generator, static_cast<float>(x), static_cast<float>(z), identity);
                const Liquid::Cell cell{x / pitch, z / pitch};
                observed.emplace(cell, column);
                const auto& terrain = grid[i];
                Vec2 flow(0);
                if (terrain.water_source == Liquid::Source::River &&
                    terrain.water > terrain.height && glm::length(terrain.downhill) > 0)
                    flow = glm::normalize(terrain.downhill);
                reference.emplace(cell,
                                  Liquid::Column{.source = terrain.water_source,
                                                 .identity = identity,
                                                 .bed = Liquid::Millimetres(terrain.height),
                                                 .level = Liquid::Millimetres(terrain.water),
                                                 .flow = flow});
            }
            const auto body = Liquid::Build(std::move(observed), pitch);
            Liquid::WriteReport(liquids, name, seed, body, reference);
            if (argc == 4)
                Map(fs::path(argv[3]) / (name + "-" + std::to_string(seed) + ".png"), grid);
        }
    }
    if (report.empty())
        throw std::runtime_error("no presets");
    liquids.close();
    std::ofstream output(argv[1]);
    output << report.dump(2) << '\n';
    output.close();
    return output ? 0 : 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
