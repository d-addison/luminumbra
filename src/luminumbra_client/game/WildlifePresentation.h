#pragma once

// How animals and ants look in normal play. Everything here reads simulation
// state and writes only render components, so animation can never change a
// position, a save or a world hash.

#include "../../../include/luminumbra/core/Types.h"
#include "app/GaitRig.h"
#include "game/WildlifeAssets.h"
#include "rendering/rhi/PlantDraw.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <unordered_map>
#include <vector>

#include <entt/entt.hpp>
#include <glm/glm.hpp>

namespace luminumbra::ai {
class CreatureSpeciesRegistry;
struct CreatureSpecies;
} // namespace luminumbra::ai

namespace Luminumbra::Rendering {
class PlantProcgenPass;
}
namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client {

// False, with an error naming each file that did not load, when the rig is unusable.
bool LoadWildlifeRig(const std::filesystem::path& root, const WildlifeModel& model, GaitRig& rig);

// Speeds in metres per second. The gap between the first two stops an animal
// that hovers around one speed from flickering between clips.
inline constexpr float kWalkStartSpeed = 0.35f;
inline constexpr float kWalkStopSpeed = 0.15f;
inline constexpr float kClipBlendSeconds = 0.25f;

// Client-only drawing state of one animal.
struct WildlifeMotion {
    const GaitRig* rig = nullptr;
    Vec3 last_position{0.0f}; // simulated position seen last frame
    Vec3 drawn_position{0.0f};
    Vec2 velocity{0.0f}; // smoothed x/z velocity
    float yaw = 0.0f;
    float walk_weight = 0.0f; // 0 = idle clip, 1 = walk clip
    float fallen = 0.0f;      // 0 = standing, 1 = lying on its side
    double idle_time = 0.0;
    double walk_time = 0.0;
    bool walking = false;
    bool placed = false;
};

// Gives an animal its mesh, species tint and clips. `phase` in [0, 1) staggers
// the clips so a herd does not move in step.
void AttachWildlifeModel(entt::registry& registry,
                         entt::entity entity,
                         const luminumbra::ai::CreatureSpecies& species,
                         const GaitRig& rig,
                         float phase);

// Attaches a model to each living newborn that has none. Returns how many.
// Leaves out distant animals, which DressRegionalWildlife keeps undrawn.
std::size_t DressNewbornWildlife(entt::registry& registry,
                                 const luminumbra::ai::CreatureSpeciesRegistry& species,
                                 const GaitRig& rig);

// Keeps the models of region-owned animals in step with their tier: a promoted or
// restored animal gets one, a demoted animal loses it. Visits at most
// kRegionalDressBudget animals per call and continues from `cursor` on the next.
inline constexpr std::size_t kRegionalDressBudget = 64;
void DressRegionalWildlife(entt::registry& registry,
                           const luminumbra::ai::CreatureSpeciesRegistry& species,
                           const GaitRig& rig,
                           std::size_t& cursor);

// Call once per frame after the simulation. Picks idle or walk from the speed the
// animal really moves at, turns it to face its path, and lays the dead down.
void UpdateWildlifePresentation(entt::registry& registry, float dt);

struct AntPose {
    Vec2 position{0.0f}; // x/z
    Vec2 heading{0.0f, 1.0f};
    bool laden = false;
};

// Where ant `index` of `count` is drawn on its trail. The simulated ants cross a
// one metre cell every tick and mostly share a cell, which would draw as one
// flickering dot. The trail ends come from the simulation; the walk between them
// is a pure function of time.
AntPose AntPoseAt(double time, std::size_t index, std::size_t count, Vec2 nest, Vec2 food);

// World-space triangles for every ant within view of `eye`. Empty when none are near.
struct AntMesh {
    std::vector<Rendering::Rhi::PlantVertex> vertices;
    std::vector<std::uint32_t> indices;
};
AntMesh BuildAntMesh(const entt::registry& registry,
                     double time,
                     const Vec3& eye,
                     const std::function<Vec2(int, int)>& cell_to_world,
                     const std::function<float(Vec2)>& ground_height);

// Uploads this frame's ants to `pass`, which nothing else may fill. `cell_heights`
// caches ground height per scent cell, keyed (x << 16) | z.
void UpdateAntMarkers(Rendering::PlantProcgenPass* pass,
                      world::GameSession& session,
                      std::unordered_map<std::uint32_t, float>& cell_heights,
                      double time,
                      const Vec3& eye);

} // namespace Luminumbra::Client
