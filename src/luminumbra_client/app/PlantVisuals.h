#pragma once

#include "PlantGrowthMotion.h"
#include "luminumbra_common/foliage/PlantLifeStage.h"
#include "rendering/MeshLod.h"
#include "rendering/passes/PlantProcgenPass.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {
struct MeshPayload;
}

namespace Luminumbra::Client::App {
struct WorldContentKit;

enum class BiomassBand : std::uint8_t {
    Grazed,
    Recovering,
    Healthy
};

// The cover profile owns the sound across all three silhouettes. Only the
// ground-cover patch requests playback, never the individual plant or leaf.
struct PlantProfile {
    std::string part;
    std::string soundId;
    glm::vec3 tint{0.19f, 0.34f, 0.11f};
    std::array<float, 3> scale{0.35f, 0.65f, 1.0f};
};

struct PlantVisuals {
    bool enabled = true;
    std::map<std::uint16_t, PlantProfile> profiles;
    // plant_visual.life_stages: which life stage a plant shows, and how a stage
    // change plays. Refused as a whole when it is corrupt or unknown.
    luminumbra::foliage::LifeStageRules lifeStages;
    bool load(const std::filesystem::path& scatterSet);

    struct Mesh {
        std::uint64_t signature = 0;
        // Growth order of an authored model, shared by every plant that uses
        // it. Empty for procedural plants, whose order follows their height.
        std::shared_ptr<const std::vector<float>> growthOrder;
        std::vector<Rendering::PlantProcgenPass::Vertex> vertices;
        std::vector<std::uint32_t> indices;
    };
    // Live vertices are root-relative at the current growth stage. Their
    // original offsets and topology survive changes in standing biomass.
    struct LiveMesh : Mesh {
        std::uint64_t shape = 0;
        glm::vec3 root{};
        float scale = 1;
        std::uint32_t first = 0;
        int previousLod = -1;
        // Simulation stage in the low byte and life stage above it. A change
        // is a growth change, any other rebake is not.
        std::uint16_t stageKey = 0;
    };
    // A plant that is changing stage. Only these plants own growth data. A plant
    // at rest has no entry, no stream and no dispatch.
    struct Growth {
        float progress = 0;
        float seconds = 1;
        std::vector<float> order;
        std::vector<GrowthMotion::StartPoint> start; // empty: grows out of its root
        std::uint32_t orderFirst = 0;
        std::uint32_t startFirst = GrowthMotion::kNoStream;
    };
    // Points of models that may be matched to the old ones in one frame. A
    // change that does not fit in what is left waits for the next frame, and a
    // plant with more points than this shows its new model at once.
    static constexpr std::size_t kGrowthMatchBudget = 2000;
    std::map<std::uint64_t, Growth> growing;
    bool growthStreamsStale = false;
    struct GrowthStats {
        std::size_t dispatchedPlants = 0; // in the last frame
        std::size_t orderPoints = 0;
        std::size_t startPoints = 0;
        std::size_t streamBytes = 0;
    };
    GrowthStats growthStats;
    // The content owner supplies validated static payloads keyed by source GLB.
    // Resolve once at bind time so frames only choose an instance and a level.
    void bind_variants(const WorldContentKit& kit,
                       const std::map<std::string, Rendering::MeshPayload>& meshes);
    struct Chain {
        std::vector<Mesh> meshes;
        std::vector<float> deviation;
    };
    std::map<std::uint16_t, std::vector<Chain>> variants;
    // Per life stage models of the variants above (same order). A variant
    // whose part has no stage manifest has none, and its adult chain serves all.
    struct StageChains {
        std::array<Chain, luminumbra::foliage::kLifeStageCount> stage;
        bool present = false;
    };
    std::map<std::uint16_t, std::vector<StageChains>> stageVariants;
    std::map<std::uint64_t, LiveMesh> applied;
    std::uint64_t uploadedScatter = 0;
    std::uint64_t nextId = 0;
};

} // namespace Luminumbra::Client::App
