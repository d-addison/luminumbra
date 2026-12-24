// Deterministic unit tests for the bounded ray-probe acoustic environment
// estimator (room size, openness, material-table absorption, amortised ray
// budget, spatial/output hysteresis, and authored biome/zone overrides).

#include "audio/AcousticEnvironmentEstimator.h"
#include "luminumbra/core/Types.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/BiomeTable.h"
#include "luminumbra_common/world/Chunk.h"

#include <glm/glm.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

namespace {

namespace Audio = Luminumbra::Client::Audio;
namespace Materials = Luminumbra::Materials;
namespace World = Luminumbra::World;
namespace fs = std::filesystem;

constexpr float kFrameDt = 1.0f / 60.0f;

fs::path SourcePath(const char* relative) {
    return fs::path(LUMINUMBRA_SOURCE_ROOT) / relative;
}

Materials::PhysicalMaterialRegistry LoadShippedMaterials() {
    return Materials::PhysicalMaterialRegistry::LoadFile(
        SourcePath("data/common/physical_materials.json").string());
}

// Infinite flat ground plane at `ground_y` with open sky above.
Audio::AcousticProbeFn MakeOpenFieldProbe(float ground_y, std::string_view ground_material) {
    return [ground_y, ground_material](const glm::vec3& origin,
                                       const glm::vec3& dir,
                                       float max_distance) -> Audio::AcousticProbeHit {
        Audio::AcousticProbeHit result;
        if (origin.y > ground_y && dir.y < -1e-5f) {
            const float distance = (ground_y - origin.y) / dir.y;
            if (distance > 0.0f && distance <= max_distance) {
                result.hit = true;
                result.distance = distance;
                result.material_id = ground_material;
            }
        }
        return result;
    };
}

// Fully enclosed axis-aligned box [box_lo, box_hi] probed from inside.
Audio::AcousticProbeFn
MakeClosedBoxProbe(const glm::vec3& box_lo, const glm::vec3& box_hi, std::string_view material) {
    return [box_lo, box_hi, material](const glm::vec3& origin,
                                      const glm::vec3& dir,
                                      float max_distance) -> Audio::AcousticProbeHit {
        Audio::AcousticProbeHit result;
        float best_t = std::numeric_limits<float>::infinity();
        const auto check_plane = [&](float origin_coord, float dir_coord, float plane_coord) {
            if (std::fabs(dir_coord) < 1e-6f) {
                return;
            }
            const float t = (plane_coord - origin_coord) / dir_coord;
            if (t > 0.0f && t < best_t) {
                best_t = t;
            }
        };
        check_plane(origin.x, dir.x, box_lo.x);
        check_plane(origin.x, dir.x, box_hi.x);
        check_plane(origin.y, dir.y, box_lo.y);
        check_plane(origin.y, dir.y, box_hi.y);
        check_plane(origin.z, dir.z, box_lo.z);
        check_plane(origin.z, dir.z, box_hi.z);
        if (std::isfinite(best_t) && best_t <= max_distance) {
            result.hit = true;
            result.distance = best_t;
            result.material_id = material;
        }
        return result;
    };
}

// Axis-aligned stone cave [cave_lo, cave_hi] open on the +Z face (z = cave_hi.z),
// with an exterior ground plane at y = ground_y beyond the cave mouth.
Audio::AcousticProbeFn MakeCaveMouthProbe(const glm::vec3& cave_lo,
                                          const glm::vec3& cave_hi,
                                          float ground_y,
                                          std::string_view cave_material,
                                          std::string_view outside_ground_material) {
    return [cave_lo, cave_hi, ground_y, cave_material, outside_ground_material](
               const glm::vec3& origin,
               const glm::vec3& dir,
               float max_distance) -> Audio::AcousticProbeHit {
        Audio::AcousticProbeHit result;
        float best_t = std::numeric_limits<float>::infinity();
        std::string_view best_material;
        const auto inside_span = [](float value, float lo, float hi) {
            return value >= lo - 1e-4f && value <= hi + 1e-4f;
        };
        const auto test_x_wall = [&](float plane_x) {
            if (std::fabs(dir.x) < 1e-6f) {
                return;
            }
            const float t = (plane_x - origin.x) / dir.x;
            if (t <= 0.0f || t >= best_t) {
                return;
            }
            const glm::vec3 p = origin + dir * t;
            if (inside_span(p.y, cave_lo.y, cave_hi.y) && inside_span(p.z, cave_lo.z, cave_hi.z)) {
                best_t = t;
                best_material = cave_material;
            }
        };
        const auto test_y_plane = [&](float plane_y) {
            if (std::fabs(dir.y) < 1e-6f) {
                return;
            }
            const float t = (plane_y - origin.y) / dir.y;
            if (t <= 0.0f || t >= best_t) {
                return;
            }
            const glm::vec3 p = origin + dir * t;
            if (inside_span(p.x, cave_lo.x, cave_hi.x) && inside_span(p.z, cave_lo.z, cave_hi.z)) {
                best_t = t;
                best_material = cave_material;
            }
        };
        const auto test_back_wall = [&]() {
            if (std::fabs(dir.z) < 1e-6f) {
                return;
            }
            const float t = (cave_lo.z - origin.z) / dir.z;
            if (t <= 0.0f || t >= best_t) {
                return;
            }
            const glm::vec3 p = origin + dir * t;
            if (inside_span(p.x, cave_lo.x, cave_hi.x) && inside_span(p.y, cave_lo.y, cave_hi.y)) {
                best_t = t;
                best_material = cave_material;
            }
        };

        test_x_wall(cave_lo.x);
        test_x_wall(cave_hi.x);
        test_y_plane(cave_lo.y);
        test_y_plane(cave_hi.y);
        test_back_wall();

        // Exterior ground outside the open +Z portal.
        if (origin.y > ground_y && dir.y < -1e-5f) {
            const float t = (ground_y - origin.y) / dir.y;
            if (t > 0.0f && t < best_t) {
                const glm::vec3 p = origin + dir * t;
                if (p.z > cave_hi.z) {
                    best_t = t;
                    best_material = outside_ground_material;
                }
            }
        }

        if (std::isfinite(best_t) && best_t <= max_distance) {
            result.hit = true;
            result.distance = best_t;
            result.material_id = best_material;
        }
        return result;
    };
}

Audio::AcousticReverbParameters RunToSteadyState(Audio::AcousticEnvironmentEstimator& estimator,
                                                 const glm::vec3& listener,
                                                 const Audio::AcousticProbeFn& probe,
                                                 int frames = 240) {
    Audio::AcousticReverbParameters params;
    for (int frame = 0; frame < frames; ++frame) {
        params = estimator.Update(listener, kFrameDt, probe);
    }
    return params;
}

bool RoomOrderingHolds(const Audio::AcousticReverbParameters& open_field,
                       const Audio::AcousticReverbParameters& cave_mouth,
                       const Audio::AcousticReverbParameters& small_closed,
                       const Audio::AcousticReverbParameters& large_closed) {
    return open_field.decay < cave_mouth.decay && cave_mouth.decay < small_closed.decay &&
           small_closed.decay < large_closed.decay && open_field.wet < cave_mouth.wet &&
           cave_mouth.wet < small_closed.wet && small_closed.wet < large_closed.wet &&
           large_closed.dry < small_closed.dry && small_closed.dry < cave_mouth.dry &&
           cave_mouth.dry < open_field.dry;
}

std::shared_ptr<Luminumbra::Chunk> MakeFlatFloorChunk(const Luminumbra::IVec3& coords,
                                                      float floor_y) {
    auto chunk = std::make_shared<Luminumbra::Chunk>(coords);
    const int side = Luminumbra::CHUNK_SIZE_X + 1;
    chunk->heightmap_data.assign(static_cast<std::size_t>(side) * static_cast<std::size_t>(side),
                                 floor_y);
    return chunk;
}

std::shared_ptr<Luminumbra::Chunk>
MakeBowlChunk(const Luminumbra::IVec3& coords, float floor_y, float wall_y) {
    auto chunk = std::make_shared<Luminumbra::Chunk>(coords);
    const int side = Luminumbra::CHUNK_SIZE_X + 1;
    chunk->heightmap_data.assign(static_cast<std::size_t>(side) * static_cast<std::size_t>(side),
                                 floor_y);
    for (int z = 0; z < side; ++z) {
        for (int x = 0; x < side; ++x) {
            if (x <= 1 || x >= side - 2 || z <= 1 || z >= side - 2) {
                chunk->heightmap_data[static_cast<std::size_t>(z) * static_cast<std::size_t>(side) +
                                      static_cast<std::size_t>(x)] = wall_y;
            }
        }
    }
    return chunk;
}

} // namespace

TEST(AcousticEnvironmentEstimatorTest, SyntheticRoomsProduceExpectedReverbOrdering) {
    const auto registry = LoadShippedMaterials();

    const glm::vec3 listener(0.0f, 1.7f, 0.0f);
    const auto open_field_probe = MakeOpenFieldProbe(0.0f, "soil");
    const auto cave_mouth_probe =
        MakeCaveMouthProbe({-5.0f, 0.0f, -16.0f}, {5.0f, 6.0f, 1.5f}, 0.0f, "stone", "soil");
    const auto cave_closed_probe =
        MakeClosedBoxProbe({-5.0f, 0.0f, -16.0f}, {5.0f, 6.0f, 1.5f}, "stone");
    const auto small_closed_probe =
        MakeClosedBoxProbe({-2.0f, 0.0f, -2.0f}, {2.0f, 3.0f, 2.0f}, "stone");
    const auto large_closed_probe =
        MakeClosedBoxProbe({-15.0f, 0.0f, -15.0f}, {15.0f, 16.0f, 15.0f}, "stone");

    Audio::AcousticEnvironmentEstimator open_est({}, &registry);
    Audio::AcousticEnvironmentEstimator cave_mouth_est({}, &registry);
    Audio::AcousticEnvironmentEstimator cave_closed_est({}, &registry);
    Audio::AcousticEnvironmentEstimator small_est({}, &registry);
    Audio::AcousticEnvironmentEstimator large_est({}, &registry);

    const auto open_reverb = RunToSteadyState(open_est, listener, open_field_probe);
    const auto cave_mouth_reverb = RunToSteadyState(cave_mouth_est, listener, cave_mouth_probe);
    const auto cave_closed_reverb = RunToSteadyState(cave_closed_est, listener, cave_closed_probe);
    const auto small_reverb =
        RunToSteadyState(small_est, glm::vec3(0.0f, 1.5f, 0.0f), small_closed_probe);
    const auto large_reverb = RunToSteadyState(large_est, listener, large_closed_probe);

    // Openness ordering: closed rooms (~0) < cave mouth (intermediate) < open field (high).
    EXPECT_NEAR(small_est.SmoothedEstimate().openness, 0.0f, 1e-4f);
    EXPECT_NEAR(large_est.SmoothedEstimate().openness, 0.0f, 1e-4f);
    EXPECT_GT(cave_mouth_est.SmoothedEstimate().openness, 0.15f);
    EXPECT_LT(cave_mouth_est.SmoothedEstimate().openness, open_est.SmoothedEstimate().openness);
    EXPECT_GT(open_est.SmoothedEstimate().openness, 0.75f);

    // Room size ordering: small closed < large closed.
    EXPECT_LT(small_est.SmoothedEstimate().room_size_m, large_est.SmoothedEstimate().room_size_m);
    EXPECT_LT(small_reverb.pre_delay_ms, large_reverb.pre_delay_ms);

    // Reverb parameter ordering across all four canonical rooms.
    EXPECT_TRUE(RoomOrderingHolds(open_reverb, cave_mouth_reverb, small_reverb, large_reverb))
        << "open(wet=" << open_reverb.wet << ",decay=" << open_reverb.decay << ") "
        << "cave_mouth(wet=" << cave_mouth_reverb.wet << ",decay=" << cave_mouth_reverb.decay
        << ") " << "small(wet=" << small_reverb.wet << ",decay=" << small_reverb.decay << ") "
        << "large(wet=" << large_reverb.wet << ",decay=" << large_reverb.decay << ")";

    // Single-variable control: closing the cave mouth raises enclosure, decay, and wet.
    EXPECT_LT(cave_closed_est.SmoothedEstimate().openness,
              cave_mouth_est.SmoothedEstimate().openness);
    EXPECT_GT(cave_closed_reverb.decay, cave_mouth_reverb.decay);
    EXPECT_GT(cave_closed_reverb.wet, cave_mouth_reverb.wet);
    EXPECT_GT(cave_mouth_reverb.decay, open_reverb.decay);
    EXPECT_GT(cave_mouth_reverb.wet, open_reverb.wet);

    // Diffusion increases with enclosure and room scale.
    EXPECT_LT(open_reverb.diffusion, cave_mouth_reverb.diffusion);
    EXPECT_LT(cave_mouth_reverb.diffusion, small_reverb.diffusion);
    EXPECT_LT(small_reverb.diffusion, large_reverb.diffusion);
}

// Weather outside a cave is heard from its mouth.
TEST(AcousticEnvironmentEstimatorTest, OpenDirectionPointsOutOfTheOpening) {
    const auto registry = LoadShippedMaterials();
    const glm::vec3 listener(0.0f, 1.7f, 0.0f);
    const auto direction = [&](const Audio::AcousticProbeFn& probe) {
        Audio::AcousticEnvironmentEstimator estimator({}, &registry);
        (void)RunToSteadyState(estimator, listener, probe);
        return estimator.SmoothedEstimate().open_direction;
    };
    const auto mouth = direction(
        MakeCaveMouthProbe({-5.0f, 0.0f, -16.0f}, {5.0f, 6.0f, 1.5f}, 0.0f, "stone", "soil"));
    EXPECT_GT(mouth.z, 0.3f);
    EXPECT_GT(mouth.z, 2.0f * std::fabs(mouth.x));
    const auto closed =
        direction(MakeClosedBoxProbe({-5.0f, 0.0f, -16.0f}, {5.0f, 6.0f, 1.5f}, "stone"));
    EXPECT_NEAR(glm::length(closed), 0.0f, 1e-3f);
}

TEST(AcousticEnvironmentEstimatorTest, OldFixedBiomePathCannotDistinguishRooms) {
    // Negative control: the legacy fixed per-biome reverb path emits identical
    // parameters for every room geometry within the same biome, failing the
    // four-room ordering contract that the estimator satisfies.
    const auto table = World::BiomeTable::Load(SourcePath("data/common/biomes.json"));
    ASSERT_TRUE(table.ok());
    const World::BiomeReverb& plains = table.reverb_for(4);

    const Audio::AcousticReverbOverride fixed_biome{
        .label = plains.preset,
        .wet = plains.wet,
        .dry = plains.dry,
        .decay = plains.decay,
    };
    const Audio::AcousticReverbParameters fixed_open =
        Audio::ReverbParametersFromOverride(fixed_biome);
    const Audio::AcousticReverbParameters fixed_cave_mouth =
        Audio::ReverbParametersFromOverride(fixed_biome);
    const Audio::AcousticReverbParameters fixed_small =
        Audio::ReverbParametersFromOverride(fixed_biome);
    const Audio::AcousticReverbParameters fixed_large =
        Audio::ReverbParametersFromOverride(fixed_biome);

    EXPECT_FALSE(RoomOrderingHolds(fixed_open, fixed_cave_mouth, fixed_small, fixed_large));

    // Green path: estimator differentiates the exact same four spaces.
    const auto registry = LoadShippedMaterials();
    Audio::AcousticEnvironmentEstimator open_est({}, &registry);
    Audio::AcousticEnvironmentEstimator cave_est({}, &registry);
    Audio::AcousticEnvironmentEstimator small_est({}, &registry);
    Audio::AcousticEnvironmentEstimator large_est({}, &registry);

    const glm::vec3 listener(0.0f, 1.7f, 0.0f);
    const auto est_open = RunToSteadyState(open_est, listener, MakeOpenFieldProbe(0.0f, "soil"));
    const auto est_cave = RunToSteadyState(
        cave_est,
        listener,
        MakeCaveMouthProbe({-5.0f, 0.0f, -16.0f}, {5.0f, 6.0f, 1.5f}, 0.0f, "stone", "soil"));
    const auto est_small =
        RunToSteadyState(small_est,
                         glm::vec3(0.0f, 1.5f, 0.0f),
                         MakeClosedBoxProbe({-2.0f, 0.0f, -2.0f}, {2.0f, 3.0f, 2.0f}, "stone"));
    const auto est_large = RunToSteadyState(
        large_est,
        listener,
        MakeClosedBoxProbe({-15.0f, 0.0f, -15.0f}, {15.0f, 16.0f, 15.0f}, "stone"));

    EXPECT_TRUE(RoomOrderingHolds(est_open, est_cave, est_small, est_large));
}

TEST(AcousticEnvironmentEstimatorTest, MaterialTableAbsorptionDrivesReverbDecayAndDamping) {
    const auto registry = LoadShippedMaterials();
    const glm::vec3 lo(-10.0f, 0.0f, -10.0f);
    const glm::vec3 hi(10.0f, 12.0f, 10.0f);
    const glm::vec3 listener(0.0f, 1.7f, 0.0f);

    Audio::AcousticEnvironmentEstimator steel_est({}, &registry);
    Audio::AcousticEnvironmentEstimator stone_est({}, &registry);
    Audio::AcousticEnvironmentEstimator thatch_est({}, &registry);

    const auto steel_reverb =
        RunToSteadyState(steel_est, listener, MakeClosedBoxProbe(lo, hi, "steel"));
    const auto stone_reverb =
        RunToSteadyState(stone_est, listener, MakeClosedBoxProbe(lo, hi, "stone"));
    const auto thatch_reverb =
        RunToSteadyState(thatch_est, listener, MakeClosedBoxProbe(lo, hi, "thatch"));

    // Average absorption strictly follows physical_materials.json: steel < stone < thatch.
    EXPECT_LT(steel_est.SmoothedEstimate().avg_absorption,
              stone_est.SmoothedEstimate().avg_absorption);
    EXPECT_LT(stone_est.SmoothedEstimate().avg_absorption,
              thatch_est.SmoothedEstimate().avg_absorption);

    // More reflective surfaces yield longer decay and wetter reverb.
    EXPECT_GT(steel_reverb.decay, stone_reverb.decay);
    EXPECT_GT(stone_reverb.decay, thatch_reverb.decay);
    EXPECT_GT(steel_reverb.wet, stone_reverb.wet);
    EXPECT_GT(stone_reverb.wet, thatch_reverb.wet);

    // High-frequency absorption of thatch damps the high band much faster than the low band.
    EXPECT_GT(thatch_reverb.rt60_bands[0], thatch_reverb.rt60_bands[2]);
    EXPECT_GT(thatch_reverb.hf_damping, stone_reverb.hf_damping);
    EXPECT_GT(stone_reverb.hf_damping, steel_reverb.hf_damping);

    // Unknown material ID falls back safely to caller-supplied band absorption.
    const Materials::BandValues fallback{0.33f, 0.44f, 0.55f};
    const auto resolved_unknown =
        Audio::ResolveMaterialAbsorption("nonexistent", &registry, fallback);
    EXPECT_FLOAT_EQ(resolved_unknown[0], 0.33f);
    EXPECT_FLOAT_EQ(resolved_unknown[1], 0.44f);
    EXPECT_FLOAT_EQ(resolved_unknown[2], 0.55f);
}

TEST(AcousticEnvironmentEstimatorTest, RayBudgetIsStrictlyBoundedAndAmortisedAcrossFrames) {
    Audio::EstimatorConfig config;
    config.probe_count = 24u;
    config.rays_per_frame = 4u;

    Audio::AcousticEnvironmentEstimator estimator(config);
    const auto probe_geometry =
        MakeClosedBoxProbe({-8.0f, 0.0f, -8.0f}, {8.0f, 8.0f, 8.0f}, "stone");

    std::uint32_t frame_rays = 0u;
    std::vector<glm::vec3> seen_directions;
    const Audio::AcousticProbeFn counting_probe =
        [&](const glm::vec3& origin, const glm::vec3& dir, float max_distance) {
            ++frame_rays;
            seen_directions.push_back(dir);
            return probe_geometry(origin, dir, max_distance);
        };

    const glm::vec3 listener(0.0f, 1.7f, 0.0f);
    constexpr int kSweepFrames = 6; // 24 / 4 = 6 frames per full spherical sweep.
    for (int frame = 0; frame < kSweepFrames * 3; ++frame) {
        frame_rays = 0u;
        estimator.Update(listener, kFrameDt, counting_probe);

        // Hard per-frame budget invariant on every single frame.
        EXPECT_LE(frame_rays, config.rays_per_frame);
        EXPECT_EQ(frame_rays, config.rays_per_frame);
        EXPECT_EQ(estimator.Telemetry().last_frame_rays_cast, config.rays_per_frame);
        EXPECT_EQ(estimator.Telemetry().max_rays_in_single_frame, config.rays_per_frame);

        if (frame == 0) {
            // Negative control: frame 1 only populates one budget slice, not the full ring.
            EXPECT_EQ(estimator.RawEstimate().valid_samples, config.rays_per_frame);
            EXPECT_LT(estimator.RawEstimate().valid_samples, config.probe_count);
        }
        if (frame == kSweepFrames - 1) {
            // One complete amortised cycle populates every probe direction once.
            EXPECT_EQ(estimator.RawEstimate().valid_samples, config.probe_count);
            ASSERT_EQ(seen_directions.size(), config.probe_count);
            for (std::size_t i = 0; i < seen_directions.size(); ++i) {
                for (std::size_t j = i + 1; j < seen_directions.size(); ++j) {
                    EXPECT_GT(glm::distance(seen_directions[i], seen_directions[j]), 1e-3f)
                        << "duplicate direction within a single amortised sweep";
                }
            }
        }
    }

    EXPECT_EQ(estimator.Telemetry().total_rays_cast,
              static_cast<std::uint64_t>(kSweepFrames * 3) * config.rays_per_frame);
}

TEST(AcousticEnvironmentEstimatorTest, HysteresisPreventsOscillationUnderSmallListenerMotion) {
    const auto registry = LoadShippedMaterials();

    // Seam probe: crossing x = 0 flips a few rays on the +Z side between a
    // close stone wall and an open doorway, creating realistic boundary flicker.
    const Audio::AcousticProbeFn seam_probe =
        [](const glm::vec3& origin, const glm::vec3& dir, float max_distance) {
            Audio::AcousticProbeHit hit;
            if (origin.x >= 0.0f && dir.z > 0.72f && dir.y > 0.0f) {
                return hit; // Escapes through the doorway seam.
            }
            if (dir.z > 0.85f && dir.y > 0.10f) {
                return hit; // Narrow opening always present.
            }
            hit.hit = true;
            hit.distance = std::min(max_distance, 3.0f);
            hit.material_id = "stone";
            return hit;
        };

    // Part 1: sub-deadband listener jitter (< position_deadband_m = 0.35 m)
    // must produce zero parameter transitions after steady state.
    {
        Audio::AcousticEnvironmentEstimator estimator({}, &registry);
        const glm::vec3 base_pos(0.0f, 1.7f, 0.0f);
        const auto settled = RunToSteadyState(estimator, base_pos, seam_probe, 240);
        const std::uint64_t commits_before = estimator.Telemetry().commit_count;

        for (int frame = 0; frame < 120; ++frame) {
            const float jitter = 0.20f * std::sin(static_cast<float>(frame) * 0.5f);
            const auto params =
                estimator.Update(base_pos + glm::vec3(jitter, 0.0f, 0.0f), kFrameDt, seam_probe);
            EXPECT_FLOAT_EQ(params.wet, settled.wet);
            EXPECT_FLOAT_EQ(params.decay, settled.decay);
            EXPECT_FLOAT_EQ(params.pre_delay_ms, settled.pre_delay_ms);
        }
        EXPECT_EQ(estimator.Telemetry().commit_count, commits_before);
    }

    // Part 2: boundary-crossing small oscillation (+/- 0.45 m across x = 0,
    // exceeding position_deadband_m) with a zero-hysteresis negative control.
    Audio::EstimatorConfig no_hysteresis_cfg;
    no_hysteresis_cfg.position_deadband_m = 0.0f;
    no_hysteresis_cfg.smoothing_tau_seconds = 0.0f;
    no_hysteresis_cfg.wet_hysteresis = 0.0f;
    no_hysteresis_cfg.decay_hysteresis = 0.0f;
    no_hysteresis_cfg.pre_delay_hysteresis_ms = 0.0f;

    Audio::AcousticEnvironmentEstimator raw_estimator(no_hysteresis_cfg, &registry);
    Audio::AcousticEnvironmentEstimator hyst_estimator({}, &registry);

    // Prime both estimators near the seam.
    RunToSteadyState(raw_estimator, glm::vec3(-0.45f, 1.7f, 0.0f), seam_probe, 120);
    RunToSteadyState(hyst_estimator, glm::vec3(-0.45f, 1.7f, 0.0f), seam_probe, 240);

    const std::uint64_t raw_commits_start = raw_estimator.Telemetry().commit_count;
    const std::uint64_t hyst_commits_start = hyst_estimator.Telemetry().commit_count;

    int raw_reversals = 0;
    int hyst_reversals = 0;
    int raw_last_dir = 0;
    int hyst_last_dir = 0;
    float raw_prev_decay = raw_estimator.EffectiveReverb().decay;
    float hyst_prev_decay = hyst_estimator.EffectiveReverb().decay;

    for (int cycle = 0; cycle < 10; ++cycle) {
        const float x = (cycle % 2 == 0) ? 0.45f : -0.45f;
        const glm::vec3 pos(x, 1.7f, 0.0f);
        for (int sub = 0; sub < 6; ++sub) {
            const auto raw_p = raw_estimator.Update(pos, kFrameDt, seam_probe);
            const auto hyst_p = hyst_estimator.Update(pos, kFrameDt, seam_probe);

            const float raw_delta = raw_p.decay - raw_prev_decay;
            if (std::fabs(raw_delta) > 1e-4f) {
                const int dir = raw_delta > 0.0f ? 1 : -1;
                if (raw_last_dir != 0 && dir != raw_last_dir) {
                    ++raw_reversals;
                }
                raw_last_dir = dir;
                raw_prev_decay = raw_p.decay;
            }

            const float hyst_delta = hyst_p.decay - hyst_prev_decay;
            if (std::fabs(hyst_delta) > 1e-4f) {
                const int dir = hyst_delta > 0.0f ? 1 : -1;
                if (hyst_last_dir != 0 && dir != hyst_last_dir) {
                    ++hyst_reversals;
                }
                hyst_last_dir = dir;
                hyst_prev_decay = hyst_p.decay;
            }
        }
    }

    // Negative control proves the seam motion genuinely oscillates without hysteresis.
    EXPECT_GE(raw_reversals, 4);
    EXPECT_GT(raw_estimator.Telemetry().commit_count - raw_commits_start, 6u);

    // Hysteresis eliminates oscillation completely under the same motion.
    EXPECT_EQ(hyst_reversals, 0);
    EXPECT_LE(hyst_estimator.Telemetry().commit_count - hyst_commits_start, 1u);

    // Genuine environment change still converges cleanly (hysteresis never locks up).
    const auto hall_probe =
        MakeClosedBoxProbe({85.0f, 0.0f, -15.0f}, {115.0f, 16.0f, 15.0f}, "stone");
    const auto hall_reverb =
        RunToSteadyState(hyst_estimator, glm::vec3(100.0f, 1.7f, 0.0f), hall_probe, 240);
    EXPECT_GT(hall_reverb.decay, 1.8f);
    EXPECT_GT(hall_reverb.wet, 0.35f);
}

TEST(AcousticEnvironmentEstimatorTest, AuthoredBiomeAndZoneOverridesReplaceEstimate) {
    const auto registry = LoadShippedMaterials();
    Audio::AcousticEnvironmentEstimator estimator({}, &registry);

    const glm::vec3 listener(0.0f, 1.7f, 0.0f);
    const auto hall_probe =
        MakeClosedBoxProbe({-15.0f, 0.0f, -15.0f}, {15.0f, 16.0f, 15.0f}, "stone");

    // 1. Without overrides, the estimator drives reverb from the large stone hall.
    const auto estimated = RunToSteadyState(estimator, listener, hall_probe);
    EXPECT_FALSE(estimated.from_override);
    EXPECT_GT(estimated.decay, 1.8f);
    EXPECT_GT(estimated.wet, 0.35f);

    // 2. An authored biome override wins over the estimate (stylised sound).
    const Audio::AcousticReverbOverride biome_override{
        .label = "stylised_sanctuary",
        .wet = 0.68f,
        .dry = 0.32f,
        .decay = 3.8f,
        .rt60_bands = Materials::BandValues{4.0f, 3.8f, 2.9f},
        .pre_delay_ms = 24.0f,
        .hf_damping = 0.45f,
        .diffusion = 0.85f,
    };
    estimator.SetBiomeOverride(biome_override);
    const auto biome_active = estimator.Update(listener, kFrameDt, hall_probe);
    EXPECT_TRUE(biome_active.from_override);
    EXPECT_EQ(biome_active.override_label, "stylised_sanctuary");
    EXPECT_FLOAT_EQ(biome_active.wet, 0.68f);
    EXPECT_FLOAT_EQ(biome_active.dry, 0.32f);
    EXPECT_FLOAT_EQ(biome_active.decay, 3.8f);
    EXPECT_FLOAT_EQ(biome_active.rt60_bands[2], 2.9f);
    EXPECT_FLOAT_EQ(biome_active.pre_delay_ms, 24.0f);

    // 3. An authored zone override wins over both the estimate and biome override.
    estimator.RegisterOverrideZone(Audio::AcousticOverrideZone{
        .id = "whisper_alcove",
        .center = {0.0f, 1.7f, 0.0f},
        .radius = 6.0f,
        .priority = 1,
        .reverb =
            {
                .label = "whisper_dry",
                .wet = 0.08f,
                .dry = 0.92f,
                .decay = 0.25f,
            },
    });
    const auto zone_active = estimator.Update(listener, kFrameDt, hall_probe);
    EXPECT_TRUE(zone_active.from_override);
    EXPECT_EQ(zone_active.override_label, "whisper_dry");
    EXPECT_FLOAT_EQ(zone_active.wet, 0.08f);
    EXPECT_FLOAT_EQ(zone_active.dry, 0.92f);
    EXPECT_FLOAT_EQ(zone_active.decay, 0.25f);

    // 4. Higher-priority overlapping zone wins deterministically.
    estimator.RegisterOverrideZone(Audio::AcousticOverrideZone{
        .id = "cathedral_altar",
        .center = {1.0f, 1.7f, 0.0f},
        .radius = 4.0f,
        .priority = 5,
        .reverb =
            {
                .label = "altar_bloom",
                .wet = 0.72f,
                .dry = 0.28f,
                .decay = 4.2f,
            },
    });
    const auto high_priority = estimator.Update(listener, kFrameDt, hall_probe);
    EXPECT_TRUE(high_priority.from_override);
    EXPECT_EQ(high_priority.override_label, "altar_bloom");
    EXPECT_FLOAT_EQ(high_priority.decay, 4.2f);

    // 5. Leaving the zones restores the biome override; clearing it restores the estimate.
    const auto outside_zones = estimator.EffectiveReverbParameters(glm::vec3(30.0f, 1.7f, 0.0f));
    EXPECT_TRUE(outside_zones.from_override);
    EXPECT_EQ(outside_zones.override_label, "stylised_sanctuary");

    estimator.SetBiomeOverride(std::nullopt);
    estimator.UnregisterOverrideZone("cathedral_altar");
    estimator.UnregisterOverrideZone("whisper_alcove");
    const auto restored = estimator.Update(listener, kFrameDt, hall_probe);
    EXPECT_FALSE(restored.from_override);
    EXPECT_NEAR(restored.decay, estimated.decay, 0.10f);
    EXPECT_NEAR(restored.wet, estimated.wet, 0.04f);
}

TEST(AcousticEnvironmentEstimatorTest, PhysicsSystemProbeIntegrationAndReset) {
    const auto registry = LoadShippedMaterials();

    // Open field in Jolt: single flat floor chunk at y = 2 m, open sky above.
    Luminumbra::Systems::PhysicsSystem open_physics;
    open_physics.startup();
    ASSERT_TRUE(open_physics.is_started());
    auto flat_floor = MakeFlatFloorChunk(Luminumbra::IVec3(0, 0, 0), 2.0f);
    ASSERT_TRUE(open_physics.add_chunk_collision(*flat_floor));

    // Enclosed chamber in Jolt: deep stone bowl chunk + ceiling chunk above.
    Luminumbra::Systems::PhysicsSystem enclosed_physics;
    enclosed_physics.startup();
    ASSERT_TRUE(enclosed_physics.is_started());
    auto bowl = MakeBowlChunk(Luminumbra::IVec3(0, 0, 0), 2.0f, 15.5f);
    auto ceiling = MakeFlatFloorChunk(Luminumbra::IVec3(0, 1, 0), 17.0f);
    ASSERT_TRUE(enclosed_physics.add_chunk_collision(*bowl));
    ASSERT_TRUE(enclosed_physics.add_chunk_collision(*ceiling));

    const glm::vec3 listener(8.0f, 4.0f, 8.0f);
    Audio::AcousticEnvironmentEstimator open_est({}, &registry);
    Audio::AcousticEnvironmentEstimator enclosed_est({}, &registry);

    const auto open_probe = Audio::MakePhysicsProbe(open_physics, &registry);
    const auto enclosed_probe = Audio::MakePhysicsProbe(enclosed_physics, &registry);

    const auto open_reverb = RunToSteadyState(open_est, listener, open_probe, 180);
    const auto enclosed_reverb = RunToSteadyState(enclosed_est, listener, enclosed_probe, 180);

    EXPECT_LE(open_est.Telemetry().max_rays_in_single_frame, open_est.Config().rays_per_frame);
    EXPECT_LE(enclosed_est.Telemetry().max_rays_in_single_frame,
              enclosed_est.Config().rays_per_frame);
    EXPECT_LT(enclosed_est.SmoothedEstimate().openness, open_est.SmoothedEstimate().openness);
    EXPECT_GT(enclosed_reverb.wet, open_reverb.wet);
    EXPECT_GT(enclosed_reverb.decay, open_reverb.decay);

    // Reset clears cached samples and telemetry so a world reload starts clean.
    enclosed_est.Reset();
    EXPECT_EQ(enclosed_est.RawEstimate().valid_samples, 0u);
    EXPECT_EQ(enclosed_est.Telemetry().total_rays_cast, 0u);
    EXPECT_EQ(enclosed_est.Telemetry().frames_updated, 0u);

    open_physics.shutdown();
    enclosed_physics.shutdown();
}
