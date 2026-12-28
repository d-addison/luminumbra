#pragma once

#include "PlantGrowthMotion.h"
#include "luminumbra_common/foliage/PlantLifeStage.h"
#include "rendering/MeshLod.h"
#include "rendering/passes/PlantProcgenPass.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace Luminumbra {
class JobSystem;
}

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
    // The work that makes a Growth for one plant: the point matching of the old
    // model against the new one. It runs on a job-system worker and reads only
    // its own copies, so it never touches this object. The main thread reads the
    // results only after `finished` is set.
    struct PlanJob {
        // Inputs, copied on the main thread.
        std::vector<glm::vec3> pose; // the points on screen, relative to the new root
        std::vector<float> outgoingOrder;
        bool backward = false;
        // The model the plant grows into. The plan is made for exactly this model.
        LiveMesh next;
        // Results.
        GrowthMotion::Plan plan;
        bool computed = false;
        std::atomic<bool> cancelled{false};
        std::atomic<bool> finished{false};
        static void Run(void* payload);
    };
    // The plant keeps showing its old model while its plan is made, then takes
    // the new model and the growth together. A ticket belongs to one change: the
    // model on screen (`base`) and the model it grows into (`target`) are the
    // signatures they were made from. A plant whose signatures no longer match
    // has changed again, so the plan is dropped.
    struct PlanTicket {
        std::shared_ptr<PlanJob> job;
        std::uint64_t base = 0;
        std::uint64_t target = 0;
        bool grew = false;         // the plant was growing when the plan started
        std::uint64_t started = 0; // the frame the plan was dispatched in
        std::uint64_t ready = 0;   // the frame it was first seen finished (0: not yet)
        bool expired = false;      // it took too long: the plant takes its new model at once
    };
    // At most this many plans are in flight. A job holds copies of the model it
    // grows into, about 80 bytes per point (0.8 MB at 10000 points), so the limit
    // bounds the memory to about 26 MB. A plant that finds them all taken keeps
    // its old model and tries again once a group has been applied.
    static constexpr std::size_t kPlansInFlight = 32;
    // Finished plans are applied as a group: every plan that is ready is taken in
    // one frame, so the plant batch and the growth streams are rebuilt and
    // uploaded once for the group, not once per plan. The group is taken when
    // none of the plans in flight is still being made, or when the oldest finished
    // plan has waited this many frames (a plant at rest keeps its old model, a
    // growing plant stands still meanwhile).
    static constexpr std::uint64_t kReadyWaitFrames = 12;
    // A plan that is still not finished this many frames after it was dispatched
    // (the pool is busy with other work) is dropped, and the plant takes its new
    // model at once.
    static constexpr std::uint64_t kPlanDeadlineFrames = 90;
    std::map<std::uint64_t, PlanTicket> planning;
    std::uint64_t planFrame = 0; // counts the frames that merge changes
    bool takePlans = false;      // this frame applies the plans that are finished
    // Where the plans run. Without it every stage change shows its new model at
    // once. The owner clears it before the job system stops.
    JobSystem* jobs = nullptr;
    // Whether the plan of this plant has been made (or was refused).
    bool plan_finished(std::uint64_t plantId) const;
    // Drops every plan that has not been applied: a plan that is queued will not
    // run, one that runs is discarded, and the plants keep the model on screen.
    // The world calls this before it closes.
    void drop_plans();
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
