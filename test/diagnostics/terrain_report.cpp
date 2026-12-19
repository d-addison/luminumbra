#include "TerrainAnalysis.h"
#include "luminumbra_client/rendering/LiquidBody.h"
#include "world/FarLodStore.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra;
using namespace Luminumbra::World::Analysis;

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
    if (argc < 2 || argc > 4) {
        std::cerr << "usage: terrain_report OUTPUT.json [preset-directory] [png-directory]\n";
        return 2;
    }
    const fs::path root = LUMINUMBRA_SOURCE_ROOT;
    const fs::path presets = argc >= 3 ? fs::path(argv[2]) : root / "worlds/atlas/presets";
    if (argc == 4)
        fs::create_directories(argv[3]);
    nlohmann::json report;
    // One independently addressable row per signed sample, including dry beds.
    // Keep the aggregate report and its historical pins byte-compatible.
    std::ofstream liquids(std::string(argv[1]) + ".liquid.jsonl");
    liquids.exceptions(std::ios::badbit | std::ios::failbit);
    for (const auto& entry : fs::directory_iterator(presets)) {
        if (entry.path().extension() != ".json")
            continue;
        const auto name = entry.path().stem().string();
        const auto loaded = world::LoadTerrainPreset(entry.path(), root / "data");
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
            constexpr auto sources =
                std::to_array<const char*>({"sea", "lake", "river", "resident"});
            for (std::size_t i = 0; i < grid.size(); ++i) {
                const int x = (static_cast<int>(i % side) - static_cast<int>(side / 2)) * pitch;
                const int z = (static_cast<int>(i / side) - static_cast<int>(side / 2)) * pitch;
                const auto column = Liquid::Observe(
                    generator, static_cast<float>(x), static_cast<float>(z), identity);
                if (column.bed != Liquid::Millimetres(grid[i].height) ||
                    std::abs(column.level - Liquid::Millimetres(grid[i].water)) > 1)
                    throw std::runtime_error("liquid disagreement at " + std::to_string(x) + "," +
                                             std::to_string(z));
                observed.emplace(Liquid::Cell{x / pitch, z / pitch}, column);
            }
            const auto body = Liquid::Build(std::move(observed), pitch);
            if (!body.faces.empty())
                (void)Liquid::Validate(body, body.columns);
            for (const auto& [cell, column] : body.columns) {
                nlohmann::json component = nullptr;
                if (const auto found = body.component.find(cell); found != body.component.end())
                    component = {found->second.x, found->second.z};
                liquids << nlohmann::json{{"schema", "luminumbra.liquid_body.v1"},
                                          {"preset", name},
                                          {"seed", seed},
                                          {"terrain_identity", std::to_string(identity)},
                                          {"kind", "water"},
                                          {"source",
                                           sources.at(static_cast<std::size_t>(column.source))},
                                          {"component", component},
                                          {"x_m", cell.x * pitch},
                                          {"z_m", cell.z * pitch},
                                          {"pitch_m", pitch},
                                          {"bed_mm", column.bed},
                                          {"level_mm", column.level},
                                          {"depth_mm", column.depth()},
                                          {"flow_m_s", {column.flow.x, column.flow.y}},
                                          {"material", "Water"},
                                          {"sound_id", "ambient_stream"}}
                               .dump()
                        << '\n';
            }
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
