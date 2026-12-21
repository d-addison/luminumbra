#pragma once

// Client scatter, live plant visuals, markers and instanced palettes.
// Mesh signatures are local upload keys and never enter the simulation hash.

#include "app/PlantVisuals.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "rendering/passes/PlantProcgenPass.h"

#include "entt/entity/registry.hpp"

#include <array>
#include <cstdint>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <vector>

namespace Luminumbra::Rendering {
class RenderPipeline;
}
namespace Luminumbra::world {
class GameSession;
}
namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::Client::App {

//  stored procgen plant instances so the geometry can be RE-BAKED at a changing
// growth stage (the live-growth render bridge) -- a plant grows sapling->tree over time.
struct ProcgenPlantInstance {
    glm::vec3 worldPos;
    glm::quat rot;
    float effScale;
    Luminumbra::Components::PlantGenomeComponent genome;
    // Plant unification: a decoration-tier scatter plant PROMOTED to a sim PlantTag entity (on
    // player interaction) is suppressed here so it is not double-drawn — the sim tier now owns it.
    bool suppressed = false;
};

// Showcase positions are relative to spawn. The caller supplies terrain height.
std::array<ProcgenPlantInstance, 5> ShowcasePlants(const glm::vec3& sunDir);

// Bundled procgen plant/scatter render state — formerly a set of main_client.cpp
// globals. main_client.cpp owns the single instance and passes it by reference.
struct ProcgenPlantState {
    std::vector<ProcgenPlantInstance> plants;
    std::uint64_t lastCombinedPlantSig = 0; // cache key for the composited scatter+sim mesh upload
    PlantVisuals live;
    PlantVisuals::Mesh scatter;
    float stageF = static_cast<float>(Components::PlantStage::Fruiting);
    glm::vec3 sunDir = glm::vec3(0.0f, 1.0f, 0.0f);
    float season = 0.0f; // 0 = summer green.. 1 = autumn ochre (seasonal leaf color)
    // Resolve after world entry resets the state, before baking each captured frame.
    void set_capture_frame(bool grow, bool drift, int captured, int frames) {
        const float progress =
            frames > 1 ? static_cast<float>(captured) / static_cast<float>(frames - 1) : 0.0f;
        stageF = static_cast<float>(Components::PlantStage::Fruiting) * (grow ? progress : 1.0f);
        season = drift ? progress : 0.0f;
    }

    // Instanced palette entry counts (each palette builds once per world load; 0 = not built).
    int treePaletteCount = 0;
    int rockPaletteCount = 0;
    int bushPaletteCount = 0;
    std::vector<float> rockTops;
    std::vector<float> bushTops;
};

// Instanced-mesh material-key suffixes the palette builders register bark/leaf
// submeshes under (the scatter consume code appends them to "procgen://tree_N").
inline const char* const kBarkMatKey = "_bark";
inline const char* const kLeafMatKey = "_leaf";

// Build the decoration cache on the CPU. RebakeAllPlants owns the single upload.
void BakeProcgenPlants(ProcgenPlantState& state);
std::uint64_t CombinedPlantSignature(const ProcgenPlantState& state);

// Composite the decoration-tier scatter with the sim-tier PlantTag plants into
// the single PlantProcgenPass upload. Returns the sim plant count.
std::size_t RebakeAllPlants(ProcgenPlantState& state,
                            Luminumbra::Rendering::PlantProcgenPass* pp,
                            const entt::registry& reg,
                            const glm::vec3& sunDir,
                            float season,
                            const glm::vec3* camera = nullptr,
                            Rendering::LodView lodView = {});

// Promote the decoration-tier scatter plant nearest `aim` (within `reach`) into
// a sim-tier PlantTag entity. Returns the new entity, or entt::null.
entt::entity PromoteNearestScatter(ProcgenPlantState& state,
                                   entt::registry& reg,
                                   const glm::vec3& aim,
                                   float reach,
                                   std::uint64_t tick);

// Rebuild the creature markers (and, with `gs`, the forager colony + lumin
// crystals) at the creatures' current positions and push them to the pass.
void BakeCreatureMarkers(Luminumbra::Rendering::PlantProcgenPass* pp,
                         entt::registry& reg,
                         Luminumbra::world::GameSession* gs = nullptr);

// Draw each combustible bush as an octahedron coloured by its burn_state.
void BakeCombustibleMarkers(Luminumbra::Rendering::PlantProcgenPass* pp,
                            entt::registry& reg,
                            Luminumbra::Systems::SHIELD_WorldSystem* ws);

// Build the procedural tree / rock / bush palettes into the instanced
// static-mesh cache (each builds once; the counts land in `state`).
void BuildProcgenTreePalette(ProcgenPlantState& state,
                             Luminumbra::Rendering::RenderPipeline& rp,
                             const glm::vec3& sunDir);
void BuildProcgenRockPalette(ProcgenPlantState& state, Luminumbra::Rendering::RenderPipeline& rp);
void BuildProcgenBushPalette(ProcgenPlantState& state, Luminumbra::Rendering::RenderPipeline& rp);

} // namespace Luminumbra::Client::App
