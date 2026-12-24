#include "EffectHost.h"

#include "core/Log.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>

namespace Luminumbra::Rendering {
namespace {

constexpr float kRiseSpeedMps = 0.8f;
// Phase advances by a quarter of the rise speed per second, so the pattern
// repeats after this time and the clock can be wrapped before losing precision.
constexpr double kPatternPeriodS = 4.0 / static_cast<double>(kRiseSpeedMps);
constexpr double kMaxHistoryStepS = 0.25;
constexpr double kMaxClockStepS = 5.0;
constexpr float kOpacity = 0.5f;
constexpr std::int8_t kLitDustRotation = -128;
constexpr std::uint8_t kRoundStreak = 16;

HeatShimmerConfig ShimmerConfig(std::uint64_t world_seed, int tile_x, int tile_z) {
    const std::uint64_t place =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(tile_x)) << 32) |
        static_cast<std::uint32_t>(tile_z);
    const std::uint64_t seed =
        ParticlePass::derive_emitter_seed(world_seed, place, EffectHost::kHeatShimmerEffectId);
    HeatShimmerConfig config;
    config.max_particles = EffectHost::kTileCells * EffectHost::kTileCells;
    config.max_cells_visited = config.max_particles;
    config.max_work_units = 2 * config.max_particles;
    config.threshold = std::numeric_limits<std::uint16_t>::max() / 4;
    config.max_particles_per_active_cell = 1.0f;
    config.rise_speed_mps = kRiseSpeedMps;
    config.base_size_m = 0.25f;
    config.max_size_m = 0.6f;
    config.seed = static_cast<std::uint32_t>(seed ^ (seed >> 32));
    return config;
}

float WrapTime(double time_s) {
    return static_cast<float>(std::fmod(time_s, kPatternPeriodS));
}

} // namespace

EffectHost::EffectHost(const EffectBudgetLimits& limits)
    : m_budget(limits) {}

void EffectHost::update(ParticlePass& particles,
                        const EffectHostFrame& frame,
                        const GroundSampler& ground) {
    particles.set_world_seed(frame.world_seed);
    particles.set_effect_instances(prepare(frame, ground));
}

std::span<const ParticlePass::EffectInstance> EffectHost::prepare(const EffectHostFrame& frame,
                                                                  const GroundSampler& ground) {
    m_budget.reset_frame();
    m_instances.clear();
    m_stats = {};
    if (frame.world_seed != m_world_seed) {
        m_world_seed = frame.world_seed;
        m_tiles.clear();
        m_was_active = false;
    }
    const glm::vec3& camera = frame.camera;
    if (!frame.heat_shimmer || !ground || !std::isfinite(frame.time_s) ||
        !(std::abs(camera.x) < 1.0e7f && std::abs(camera.z) < 1.0e7f)) {
        m_tiles.clear();
        m_was_active = false;
        return m_instances;
    }

    const double step_s = frame.time_s - m_previous_time_s;
    if (step_s < 0.0 || step_s > kMaxClockStepS) {
        m_tiles.clear(); // another save of the same seed may have different ground
    }
    refresh_tiles(camera, ground);
    const bool has_previous = m_was_active && step_s >= 0.0 && step_s <= kMaxHistoryStepS;
    for (const Tile& tile : m_tiles) {
        append_tile(tile, frame, has_previous);
    }
    m_previous_time_s = frame.time_s;
    m_was_active = true;
    m_stats.tiles = m_tiles.size();
    m_stats.instances = m_instances.size();

    if (m_budget.telemetry().has_refusals() && !m_refusal_reported) {
        m_refusal_reported = true;
        const EffectRefusalRecord& refusal = m_budget.telemetry().refusals.front();
        LUMINUMBRA_CORE_WARN("Effect {} refused {} of {} particles: {}",
                             refusal.effect_id,
                             refusal.refused_particles,
                             refusal.requested_particles,
                             refusal.reason_name());
    }
    return m_instances;
}

void EffectHost::sample_tile(Tile& tile, const GroundSampler& ground) {
    tile.sampled = ++m_samplings;
    for (std::size_t z = 0; z < kCorners; ++z) {
        for (std::size_t x = 0; x < kCorners; ++x) {
            tile.heights[z * kCorners + x] =
                ground(static_cast<float>(tile.x) * kTileSizeM + static_cast<float>(x) * kCellSizeM,
                       static_cast<float>(tile.z) * kTileSizeM + static_cast<float>(z) * kCellSizeM);
        }
    }
}

void EffectHost::refresh_tiles(const glm::vec3& camera, const GroundSampler& ground) {
    const int center_x = static_cast<int>(std::floor(camera.x / kTileSizeM));
    const int center_z = static_cast<int>(std::floor(camera.z / kTileSizeM));
    std::erase_if(m_tiles, [&](const Tile& tile) {
        return std::abs(tile.x - center_x) > kTileRadius ||
               std::abs(tile.z - center_z) > kTileRadius;
    });

    // Distance decides both the build order and who keeps a place when the
    // budget runs out; coordinates break ties.
    const auto rank = [&](int x, int z) {
        const float dx = (static_cast<float>(x) + 0.5f) * kTileSizeM - camera.x;
        const float dz = (static_cast<float>(z) + 0.5f) * kTileSizeM - camera.z;
        return std::tuple(dx * dx + dz * dz, x, z);
    };
    while (m_stats.tiles_built < kMaxTilesBuiltPerUpdate) {
        bool missing = false;
        Tile next;
        for (int z = center_z - kTileRadius; z <= center_z + kTileRadius; ++z) {
            for (int x = center_x - kTileRadius; x <= center_x + kTileRadius; ++x) {
                const bool held = std::any_of(m_tiles.begin(), m_tiles.end(), [&](const Tile& t) {
                    return t.x == x && t.z == z;
                });
                if (!held && (!missing || rank(x, z) < rank(next.x, next.z))) {
                    missing = true;
                    next.x = x;
                    next.z = z;
                }
            }
        }
        if (!missing) {
            break;
        }
        sample_tile(next, ground);
        m_tiles.push_back(next);
        ++m_stats.tiles_built;
    }
    // With every tile in place, read the oldest one again: digging, filling and
    // rising water move or remove its samples within one round of the tiles.
    if (m_stats.tiles_built == 0 && !m_tiles.empty()) {
        sample_tile(*std::ranges::min_element(m_tiles, {}, &Tile::sampled), ground);
    }
    std::sort(m_tiles.begin(), m_tiles.end(), [&](const Tile& a, const Tile& b) {
        return rank(a.x, a.z) < rank(b.x, b.z);
    });
}

void EffectHost::append_tile(const Tile& tile, const EffectHostFrame& frame, bool has_previous) {
    const auto corner = [&](std::size_t x, std::size_t z) {
        return tile.heights[z * kCorners + x];
    };

    // Warm ground: how squarely each dry cell faces the sun.
    std::array<std::uint16_t, kTileCells * kTileCells> cells{};
    for (std::size_t z = 0; z < kTileCells; ++z) {
        for (std::size_t x = 0; x < kTileCells; ++x) {
            const float a = corner(x, z);
            const float b = corner(x + 1, z);
            const float c = corner(x, z + 1);
            const float d = corner(x + 1, z + 1);
            const glm::vec3 normal = glm::normalize(
                glm::vec3((a + c - b - d) * 0.5f, kCellSizeM, (a + b - c - d) * 0.5f));
            const float warmth = frame.ground_warmth * glm::dot(normal, frame.to_sun);
            // False for NaN: a missing corner leaves the cell cold.
            if (warmth > 0.0f) {
                cells[z * kTileCells + x] =
                    static_cast<std::uint16_t>(std::min(warmth, 1.0f) * 65535.0f);
            }
        }
    }

    const GenericScalarFieldView field{
        .cells = cells,
        .width = kTileCells,
        .height = kTileCells,
        .cell_size_m = kCellSizeM,
        .origin_x = static_cast<float>(tile.x) * kTileSizeM,
        .origin_z = static_cast<float>(tile.z) * kTileSizeM,
    };
    const HeatShimmerConfig config = ShimmerConfig(frame.world_seed, tile.x, tile.z);
    const HeatShimmerOutput now =
        HeatShimmerEffect::evaluate(field, WrapTime(frame.time_s), config);
    m_stats.work_units += now.stats.work_units;
    if (now.samples.empty()) {
        return;
    }
    const EffectAdmission admission = m_budget.submit(EffectSubmission{
        .effect_id = kHeatShimmerEffectId,
        .requested_emitters = 1u,
        .requested_particles = static_cast<std::uint32_t>(now.samples.size()),
        // Every tile joins the pass's single instanced draw.
        .requested_draws = m_instances.empty() ? 1u : 0u,
    });
    if (!admission.accepted) {
        return;
    }

    // The same cells at the previous time give the same samples in the same order.
    HeatShimmerOutput before;
    if (has_previous) {
        before = HeatShimmerEffect::evaluate(field, WrapTime(m_previous_time_s), config);
    }
    for (std::size_t i = 0; i < admission.accepted_particles; ++i) {
        const HeatShimmerSample& sample = now.samples[i];
        const float u =
            std::clamp((sample.x - field.origin_x) / kCellSizeM - static_cast<float>(sample.cell_x),
                       0.0f,
                       1.0f);
        const float v =
            std::clamp((sample.z - field.origin_z) / kCellSizeM - static_cast<float>(sample.cell_z),
                       0.0f,
                       1.0f);
        const float height = glm::mix(glm::mix(corner(sample.cell_x, sample.cell_z),
                                               corner(sample.cell_x + 1, sample.cell_z),
                                               u),
                                      glm::mix(corner(sample.cell_x, sample.cell_z + 1),
                                               corner(sample.cell_x + 1, sample.cell_z + 1),
                                               u),
                                      v);

        ParticlePass::EffectInstance instance;
        instance.record.pos[0] = sample.x;
        instance.record.pos[1] = height + sample.y;
        instance.record.pos[2] = sample.z;
        instance.record.size = sample.size_m;
        instance.record.color[0] = 255;
        instance.record.color[1] = 230;
        instance.record.color[2] = 184;
        instance.record.color[3] = Detail::effect_to_unorm8(sample.opacity * kOpacity);
        instance.record.rotation = kLitDustRotation;
        instance.record.streak = kRoundStreak;
        // A sample that wrapped back to the ground is a new wisp without history.
        if (has_previous && before.samples[i].y <= sample.y) {
            instance.history.prev_pos[0] = sample.x;
            instance.history.prev_pos[1] = height + before.samples[i].y;
            instance.history.prev_pos[2] = sample.z;
            instance.history.has_history = 1.0f;
        }
        m_instances.push_back(instance);
    }
}

} // namespace Luminumbra::Rendering
