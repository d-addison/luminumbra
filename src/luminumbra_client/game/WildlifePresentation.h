#pragma once

// How animals and ants look in normal play. Everything here reads simulation
// state and writes only render components, so animation can never change a
// position, a save or a world hash.

#include "../../../include/luminumbra/core/Types.h"
#include "app/VisitedAnimals.h"
#include "app/WildlifeContacts.h"
#include "app/WildlifeLibrary.h"
#include "game/AntColony.h"
#include "game/WildlifeFlight.h"
#include "rendering/EffectAnchors.h"
#include "rendering/rhi/PlantDraw.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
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

// Whether this run fills the world with animals and ants. Normal play always does:
// it is no scenario and takes no timelapse. Scenarios place their own animals, and so
// does the creature timelapse unless the world has regional animals to photograph.
struct WildlifeRun {
    bool scenario = false;
    bool timelapse_creatures = false;
    bool regional_wildlife = false;
    int timelapse_frames = 0;
    bool timelapse_living = false; // a timelapse that asks for the living world
};
constexpr bool WantsAmbientWildlife(const WildlifeRun& run) {
    if (run.scenario)
        return false;
    if (run.timelapse_creatures)
        return run.regional_wildlife;
    return run.timelapse_frames == 0 || run.timelapse_living;
}

// Loads the models of every registered species. See WildlifeLibrary::Load.
bool LoadWildlife(const std::filesystem::path& root,
                  const luminumbra::ai::CreatureSpeciesRegistry& species,
                  WildlifeLibrary& library,
                  std::vector<std::string>& errors);

// Speeds in metres per second. The gap between the first two stops an animal
// that hovers around one speed from flickering between clips.
inline constexpr float kWalkStartSpeed = 0.35f;
inline constexpr float kWalkStopSpeed = 0.15f;
inline constexpr float kClipBlendSeconds = 0.25f;

// Client-only drawing state of one animal.
struct WildlifeMotion {
    std::shared_ptr<const WildlifeLook> look;
    luminumbra::ai::LifeStage stage = luminumbra::ai::LifeStage::Adult;
    luminumbra::ai::GrowthPose build{};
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
    // A flyer that is off the ground: drawn banked into its turns and pitched with its climb,
    // with no walk clip and no footfalls. Radians; both are zero on the ground.
    bool airborne = false;
    float bank = 0.0f;
    float pitch = 0.0f;
    // The take-off, flight and landing clips of a species that has them; `None` plays the
    // idle and walk clips.
    FlightPlayback flight;
    // 0 = at ease, 1 = about to strike: head down and body low. A stopgap until the models have
    // clips for it, see docs/hunter-attacks.md.
    float threat = 0.0f;
    std::uint32_t pose_age = std::numeric_limits<std::uint32_t>::max(); // frames; max = never
};

// Gives an animal its species' mesh, tint, build and clips. `phase` in [0, 1) staggers
// the clips so a herd does not move in step. An empty library attaches nothing: the
// animal lives on undrawn.
void AttachWildlifeModel(entt::registry& registry,
                         entt::entity entity,
                         const luminumbra::ai::CreatureSpecies& species,
                         const WildlifeLibrary& library,
                         float phase);

// Attaches a model to each living newborn that has none. Returns how many.
// Leaves out distant animals, which DressRegionalWildlife keeps undrawn.
std::size_t DressNewbornWildlife(entt::registry& registry,
                                 const luminumbra::ai::CreatureSpeciesRegistry& species,
                                 const WildlifeLibrary& library);

// Keeps the models of region-owned animals in step with their tier: a promoted or
// restored animal gets one, a demoted animal loses it. Visits at most
// kRegionalDressBudget animals per call and continues from `cursor` on the next.
inline constexpr std::size_t kRegionalDressBudget = 64;
void DressRegionalWildlife(entt::registry& registry,
                           const luminumbra::ai::CreatureSpeciesRegistry& species,
                           const WildlifeLibrary& library,
                           std::size_t& cursor);

// Call once per frame after the simulation. Picks idle or walk from the speed the
// animal really moves at, turns it to face its path, and lays the dead down.
//
// Moving and turning are cheap and happen to every animal every frame. Posing the
// skeleton is not: at most kDetailedWildlife animals are posed per call. Those nearest
// to `viewer` are posed every frame; kRotatingWildlife of the places go round the
// rest, longest unposed first, which hold their last pose in between. Returns how
// many were posed. Replaces `contacts`, when given, with the feet that landed.
inline constexpr std::size_t kDetailedWildlife = 32;
inline constexpr std::size_t kRotatingWildlife = 8;
std::size_t UpdateWildlifePresentation(entt::registry& registry,
                                       float dt,
                                       const Vec3& viewer = Vec3(0.0f),
                                       std::vector<WildlifeContact>* contacts = nullptr);

// One low dust plume for the moving feet of a regional animal, shared by all its feet.
void OfferWildlifeDust(const entt::registry& scene,
                       const Vec3& eye,
                       Rendering::EffectAnchorSet& anchors);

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

// Uploads this frame's ants of `registry`, which walk on `ground`, to `pass`, which nothing
// else may fill. `cell_heights` caches ground height per scent cell, keyed (x << 16) | z.
void UpdateAntMarkers(Rendering::PlantProcgenPass* pass,
                      world::GameSession& session,
                      const entt::registry& registry,
                      const AntGround& ground,
                      std::unordered_map<std::uint32_t, float>& cell_heights,
                      double time,
                      const Vec3& eye);

// Draws the animals of a visited world. They belong to the host's simulation, so `world` is
// only read: what the drawing needs is copied to animals in the client's own `scene`, which
// must stay the same one for as long as `shown` is used. Call it once per frame after the
// ticks. Without `species` nothing is drawn.
void UpdateVisitedWildlife(VisitedAnimals& shown,
                           entt::registry& scene,
                           const entt::registry& world,
                           const luminumbra::ai::CreatureSpeciesRegistry* species,
                           const WildlifeLibrary& library,
                           float seconds,
                           const Vec3& viewer,
                           std::vector<WildlifeContact>* contacts = nullptr);

} // namespace Luminumbra::Client
