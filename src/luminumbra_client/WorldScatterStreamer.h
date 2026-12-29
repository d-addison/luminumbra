#pragma once

// Keeps the WorldScatter cells around the camera in the client registry.
//
// Jobs compute cells; update() turns finished cells into entities and removes
// far ones under one per-frame budget. The entities come from a pool that is
// created once and never destroyed while the world lives. Loading a cell adds
// Transform and StaticMesh components to parked entities, and unloading removes
// them again, so streaming never changes the ids that the simulation gets.

#include "WorldScatter.h"

#include "luminumbra_common/core/JobSystem.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include <entt/entity/registry.hpp>
#include <glm/glm.hpp>

namespace Luminumbra::Client {

// Lets other content draw some rocks in place of the generated ones. Leave both empty for none.
struct ScatterRockStandIns {
    // Gets the ground point under a rock when its cell loads. True takes the rock over, and
    // the streamer then draws nothing there. The same point must get the same answer.
    std::function<bool(const glm::vec3& surface)> place;
    // Gets the same point, bit for bit, when the cell of a taken rock unloads.
    std::function<void(const glm::vec3& surface)> remove;
};

class WorldScatterStreamer {
public:
    // A cell unloads this much further out than it loads, so walking to and fro
    // over a cell edge does no work.
    static constexpr float kUnloadMargin = 64.0f;
    // Entity changes per update. The larger one clears a teleport quickly.
    static constexpr std::size_t kEntityBudget = 512;
    static constexpr std::size_t kBacklogEntityBudget = 4096;
    static constexpr std::size_t kMaxJobs = 8;
    static constexpr std::size_t kBacklogMaxJobs = 32;
    // More cells than this waiting means the area is new, not that the player walks.
    static constexpr std::size_t kBacklogCells = 64;

    struct Stats {
        std::size_t resident_cells = 0;
        std::size_t pending_cells = 0; // in reach but not fully loaded
        std::size_t jobs = 0;
        std::size_t live_entities = 0;
        std::size_t pool_entities = 0;
        std::array<std::size_t, kScatterLayerCount> placements{}; // resident, by layer
    };

    // The world and registry behind `scatter` must outlive this object's jobs. The
    // destructor waits for them and touches neither the registry nor the stand-ins.
    WorldScatterStreamer(JobSystem& jobs,
                         entt::registry& registry,
                         std::shared_ptr<const WorldScatter> scatter,
                         ScatterRockStandIns rocks = {});
    ~WorldScatterStreamer();
    WorldScatterStreamer(const WorldScatterStreamer&) = delete;
    WorldScatterStreamer& operator=(const WorldScatterStreamer&) = delete;

    // Call once per frame. With `complete`, every cell in reach is loaded and every
    // far cell is gone on return, which captures need. Otherwise work is spread
    // over the following frames.
    void update(glm::vec2 focus, bool complete);

    // Swaps the content after the terrain generator changed. Everything loaded is
    // parked, and the next updates load the new cells. The parts must match.
    void replace(std::shared_ptr<const WorldScatter> scatter);

    // Waits for the jobs, so the world they read can go away.
    void wait_for_jobs();

    Stats stats() const;

private:
    struct Unit {
        enum class State : std::uint8_t {
            Computing,
            Loading,
            Resident,
            Unloading,
        };
        State state = State::Computing;
        float distance = 0;
        JobHandle job;
        std::shared_ptr<std::vector<ScatterPlacement>> placements;
        std::size_t next = 0; // first placement not loaded yet
        std::vector<entt::entity> entities;
        std::vector<glm::vec3> stand_ins; // ground points of the rocks other content draws

        bool empty() const {
            return entities.empty() && stand_ins.empty();
        }
    };

    void retire_far_cells(glm::vec2 focus);
    void request_cells(glm::vec2 focus, bool complete);
    void collect_jobs(bool complete);
    std::size_t unload(std::size_t budget);
    std::size_t load(std::size_t budget);

    JobSystem& m_jobs;
    entt::registry& m_registry;
    std::shared_ptr<const WorldScatter> m_scatter;
    ScatterRockStandIns m_rocks;
    std::map<ScatterCell, Unit> m_units;
    std::vector<JobHandle> m_abandoned; // jobs whose cell went out of reach
    std::vector<entt::entity> m_free;
    std::size_t m_pool_size = 0;
    std::size_t m_waiting = 0; // cells in reach that no job has started
};

} // namespace Luminumbra::Client
