#pragma once

#include <array>
#include <cstdint>

namespace Luminumbra::Client {

// Files normal play loads to draw one kind of animal, relative to the runtime root.
struct WildlifeModel {
    const char* mesh;
    const char* idle_clip;
    const char* walk_clip;
    const char* albedo;
    const char* normal;
};

// Every species still shares one placeholder rig.
// tools/release/validate_package.py reads the paths in this table and refuses a
// binary package that lacks one, so a model added here is required without a
// second list to maintain.
inline constexpr std::array<WildlifeModel, 1> kWildlifeModels{{
    {"data/models/creatures/grovestrider/grovestrider.lmesh",
     "data/models/creatures/grovestrider/grovestrider.idle.lanim",
     "data/models/creatures/grovestrider/grovestrider.walk.lanim",
     "data/textures/creatures/grovestrider/grovestrider_albedo_256.ltex",
     "data/textures/creatures/grovestrider/grovestrider_normal_256.ltex"},
}};

// The one place that maps a species to its model. A per-species table replaces
// this body; callers already pass the species they are drawing.
constexpr const WildlifeModel& WildlifeModelFor(std::uint16_t /*species_id*/) {
    return kWildlifeModels.front();
}

} // namespace Luminumbra::Client
