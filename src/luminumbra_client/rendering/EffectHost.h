#pragma once

// Runs generic field-driven effects in the frame. The host builds a scalar
// field around the camera, evaluates each effect on it, admits the result
// through EffectBudget and hands the accepted instances to ParticlePass.
//
// ONE-WAY RULE: inputs are const values and a height query. Nothing here feeds
// simulation, replay or lockstep state. Output is a pure function of the
// world seed, the simulation time and the camera path; no clock is read.

#include "EffectBudget.h"
#include "SampleFieldEffect.h"
#include "passes/ParticlePass.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/glm.hpp>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {

struct EffectHostFrame {
    bool heat_shimmer = false; // off until the owner approves the look
    std::uint64_t world_seed = 0;
    double time_s = 0.0; // simulation time, not wall-clock time
    glm::vec3 camera{0.0f};
    glm::vec3 to_sun{0.0f, 1.0f, 0.0f};
    float ground_warmth = 0.0f; // [0, 1] sunlight reaching dry, level ground
};

struct EffectHostStats {
    std::size_t tiles = 0;       // field tiles held
    std::size_t tiles_built = 0; // new tiles sampled by this update
    std::size_t work_units = 0;  // cells and particles evaluated for the current time
    std::size_t instances = 0;   // instances handed to the particle pass
};

class EffectHost {
public:
    static constexpr std::uint32_t kHeatShimmerEffectId = 1;
    static constexpr int kTileCells = 6;
    static constexpr float kCellSizeM = 2.0f;
    static constexpr float kTileSizeM = kTileCells * kCellSizeM;
    // Two rings reach at least 24 m, where the dust shading has faded out.
    static constexpr int kTileRadius = 2;
    static constexpr std::size_t kMaxTiles = (2 * kTileRadius + 1) * (2 * kTileRadius + 1);
    static constexpr std::size_t kMaxTilesBuiltPerUpdate = 2;
    static constexpr std::size_t kMaxInstances = kMaxTiles * kTileCells * kTileCells;
    static constexpr std::size_t kMaxWorkUnits = 2 * kMaxInstances;

    // Height of dry ground at world x/z, or NaN where the effect must not appear.
    using GroundSampler = std::function<float(float, float)>;

    explicit EffectHost(const EffectBudgetLimits& limits = {});

    // Seeds the pass and gives it this frame's instances. Call once per frame
    // before ParticlePass::update, also while every effect is off.
    void update(ParticlePass& particles, const EffectHostFrame& frame, const GroundSampler& ground);

    // The same work without a particle pass. Valid until the next call.
    std::span<const ParticlePass::EffectInstance> prepare(const EffectHostFrame& frame,
                                                          const GroundSampler& ground);

    const EffectQuotaTelemetry& telemetry() const {
        return m_budget.telemetry();
    }
    const EffectHostStats& stats() const {
        return m_stats;
    }

private:
    static constexpr std::size_t kCorners = kTileCells + 1;
    struct Tile {
        int x = 0;
        int z = 0;
        std::uint64_t sampled = 0; // order of the latest sampling
        std::array<float, kCorners * kCorners> heights{};
    };

    void sample_tile(Tile& tile, const GroundSampler& ground);
    void refresh_tiles(const glm::vec3& camera, const GroundSampler& ground);
    void append_tile(const Tile& tile, const EffectHostFrame& frame, bool has_previous);

    EffectBudget m_budget;
    EffectHostStats m_stats;
    std::vector<Tile> m_tiles; // nearest first
    std::vector<ParticlePass::EffectInstance> m_instances;
    std::uint64_t m_world_seed = 0;
    std::uint64_t m_samplings = 0;
    double m_previous_time_s = 0.0;
    bool m_was_active = false;
    bool m_refusal_reported = false;
};

} // namespace Luminumbra::Rendering
