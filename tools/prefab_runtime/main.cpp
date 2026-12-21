#include "authoring/PrefabRuntime.h"
#include "core/FilesystemPath.h"
#include "world/EcotopePreview.h"

#include <charconv>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace {
void InspectEcotope(int argc, char** argv) {
    std::uint64_t seed = 0;
    if (argc == 5 && std::string_view(argv[3]) == "--seed") {
        const std::string_view value(argv[4]);
        const auto* end = value.data() + value.size();
        const auto result = std::from_chars(value.data(), end, seed);
        if (result.ec != std::errc{} || result.ptr != end)
            throw std::invalid_argument("Expected an unsigned 64-bit seed");
    } else if (argc != 3) {
        throw std::invalid_argument("Expected --ecotope SCENE [--seed NUMBER]");
    }
    const auto scene = Luminumbra::Filesystem::PathFromUtf8(argv[2]);
    const auto preview = Luminumbra::World::EcotopePreview::Open(scene, {-2, -2, 4, 4}, seed);
    auto sites = nlohmann::json::array();
    for (const auto& entry : preview.sites()) {
        const auto& site = entry.placement;
        const auto& rule = preview.descriptions()[entry.rule];
        sites.push_back({{"ecotope", rule.ecotope},
                         {"rule", rule.index},
                         {"pool", rule.pool},
                         {"pass", static_cast<int>(site.pass)},
                         {"fields", rule.fields},
                         {"authority", entry.authority},
                         {"part", site.part},
                         {"x", site.x},
                         {"z", site.z},
                         {"variant_seed", site.seed}});
    }
    std::cout << nlohmann::json{{"seed", seed}, {"sites", std::move(sites)}}.dump(2) << '\n';
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc > 1 && std::string_view(argv[1]) == "--ecotope") {
            InspectEcotope(argc, argv);
            return 0;
        }
        std::string project, generation, manifest, instance;
        glm::dmat4 placement(1.0);
        bool have_placement = false;
        for (int i = 1; i < argc; ++i) {
            const std::string option(argv[i]);
            if (option == "--help" && argc == 2) {
                std::cout
                    << "luminumbra_prefab_inspect --project DIR --generation ID "
                       "--manifest-sha256 HASH --instance ID [--placement '[16 column-major "
                       "numbers]']\n"
                       "Loads a pinned compiled generation and instantiates its real ECS "
                       "hierarchy.\n"
                       "Headless inspection only; no rendering, physics, scripts or save writes.\n"
                       "luminumbra_prefab_inspect --ecotope SCENE [--seed NUMBER]\n"
                       "Lists placement sites in the central four by four cells.\n";
                return 0;
            }
            if (++i == argc)
                throw std::runtime_error("Missing option value");
            const std::string value(argv[i]);
            if (option == "--placement") {
                if (have_placement)
                    throw std::runtime_error("Duplicate placement option");
                const auto matrix = nlohmann::json::parse(value);
                if (!matrix.is_array() || matrix.size() != 16)
                    throw std::runtime_error("Placement requires 16 column-major numbers");
                for (int c = 0; c < 4; ++c)
                    for (int r = 0; r < 4; ++r) {
                        if (!matrix[c * 4 + r].is_number())
                            throw std::runtime_error("Placement must be numeric");
                        placement[c][r] = matrix[c * 4 + r].get<double>();
                    }
                have_placement = true;
                continue;
            }
            auto* target = option == "--project"           ? &project
                           : option == "--generation"      ? &generation
                           : option == "--manifest-sha256" ? &manifest
                           : option == "--instance"        ? &instance
                                                           : nullptr;
            if (!target || !target->empty() || value.empty())
                throw std::runtime_error("Unknown, duplicate or empty option: " + option);
            *target = value;
        }
        if (project.empty() || generation.empty() || manifest.empty() || instance.empty())
            throw std::runtime_error("Required option missing; use --help");
        const auto asset = Luminumbra::Authoring::PrefabAsset::Load(project, generation, manifest);
        entt::registry registry;
        Luminumbra::Authoring::PrefabScene scene(registry);
        scene.Replace(instance, asset, placement);
        std::cout << scene.Inspect(instance).dump(2) << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Prefab refused: " << error.what() << '\n';
        return 1;
    }
}
