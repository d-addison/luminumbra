#pragma once

#include "app/CaveDressing.h"
#include "app/WorldContentKit.h"

#include <nlohmann/json_fwd.hpp>

#include <memory>
#include <string>
#include <vector>

namespace Luminumbra::Client::App {

// The parts that may dress an opening, from a verified kit pack or from the engine.
struct CaveSet {
    struct Part {
        std::string part;
        World::CaveRole role = World::CaveRole::Floor;
        std::string attachment;
        std::shared_ptr<const nlohmann::json> light; // luminumbra.emission.v1, or null.
    };
    WorldContentKit kit;
    CaveAssets assets;
    std::vector<Part> parts;
};
using CaveSetPtr = std::shared_ptr<const CaveSet>;

// Stalagmites, stalactites, rubble and glowing growth, built from code. Used while
// no installed pack supplies a cave set.
[[nodiscard]] CaveSetPtr MakeEngineCaveSet();

// Chooses a part for each surveyed mount and keeps only those that leave the return path
// free. The same world seed, route and set always give the same result. Worker-safe.
// Returns null when nothing fits.
[[nodiscard]] std::shared_ptr<const CaveDressing>
PlanCaveDressing(const std::shared_ptr<const World::CaveRoute>& route, const CaveSet& set);
} // namespace Luminumbra::Client::App
