// land_look_report OUTPUT.json [preset ...]
// Measures what a walker sees in the land presets named in test/fixtures/worldgen/look_limits.json
// (or the presets named here) over the seeds and starts of that file, writes every row, and says
// which limits the rows break.

#include "LandLook.h"
#include "LandLookWorld.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

int main(int argc, char** argv) try {
    namespace fs = std::filesystem;
    using namespace Luminumbra::World::Look;
    if (argc < 2) {
        std::cerr << "usage: land_look_report OUTPUT.json [preset ...]\n";
        return 2;
    }
    const fs::path root = LUMINUMBRA_SOURCE_ROOT;
    std::ifstream file(root / "test/fixtures/worldgen/look_limits.json");
    const auto limits = nlohmann::json::parse(file);
    std::vector<std::string> names;
    for (int i = 2; i < argc; ++i)
        names.emplace_back(argv[i]);
    if (names.empty()) {
        for (const auto& [name, entry] : limits.at("presets").items())
            names.push_back(name);
    }
    const auto params = ParamsFrom(limits.at("measure"));
    const auto seeds = limits.at("seeds").get<std::vector<int>>();
    const unsigned workers = std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
    nlohmann::json report = nlohmann::json::object();
    int broken = 0;
    for (const auto& name : names) {
        const auto rows =
            PresetRows(root / "worlds/atlas/presets" / (name + ".json"), seeds, params, workers);
        report[name] = rows;
        const auto problems = limits.at("presets").contains(name)
                                  ? RowsViolate(rows, limits.at("presets").at(name))
                                  : std::vector<std::string>{};
        std::cout << name << ": " << rows.size() << " windows, " << problems.size()
                  << " limits broken\n";
        for (const auto& problem : problems)
            std::cout << "  " << problem << '\n';
        broken += static_cast<int>(problems.size());
    }
    std::ofstream(argv[1]) << report.dump(1) << '\n';
    return broken ? 1 : 0;
} catch (const std::exception& error) {
    std::cerr << "land_look_report: " << error.what() << '\n';
    return 2;
}
