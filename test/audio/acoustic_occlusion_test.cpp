#include "audio/AcousticOcclusion.h"
#include "audio/MiniaudioManager.h"
#include "luminumbra/core/Types.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/Chunk.h"

#include "../support/UniqueTempPath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Luminumbra::Chunk;
using Luminumbra::IVec3;
using Luminumbra::Client::MiniaudioManager;
using Luminumbra::Client::Audio::AcousticOcclusionConfig;
using Luminumbra::Client::Audio::AcousticOcclusionMaterial;
using Luminumbra::Client::Audio::AcousticOcclusionMaterialTable;
using Luminumbra::Client::Audio::AcousticOcclusionSolver;
using Luminumbra::Client::Audio::AcousticOcclusionState;
using Luminumbra::Client::Audio::AcousticRayHit;
using Luminumbra::Client::Audio::kMaxLowPassHz;
using Luminumbra::Client::Audio::MakePhysicsAcousticRaycast;
using Luminumbra::Common::AudioEventHandle;
using Luminumbra::Materials::PhysicalMaterialRegistry;
using Luminumbra::Systems::PhysicsSystem;

constexpr float kPi = 3.14159265358979323846f;
constexpr ma_uint32 kBlockFrames = 480;
constexpr ma_uint32 kSampleRate = 48000;

struct SyntheticWall {
    glm::vec3 box_lo;
    glm::vec3 box_hi;
    std::string material_id;
    std::uint64_t surface_id = 0;
};

// Analytic ray-vs-AABB intersection for deterministic synthetic acoustic scenes.
// Reports only positive entry hits along the segment so a solid wall of any
// thickness counts once when marched from source to listener.
bool IntersectSegmentBox(const glm::vec3& from,
                         const glm::vec3& to,
                         const SyntheticWall& wall,
                         float& out_t,
                         glm::vec3& out_normal) {
    const glm::vec3 delta = to - from;
    float t_enter = 0.0f;
    float t_exit = 1.0f;
    glm::vec3 hit_normal(0.0f, 1.0f, 0.0f);

    for (int axis = 0; axis < 3; ++axis) {
        const float origin = from[axis];
        const float d = delta[axis];
        const float lo = wall.box_lo[axis];
        const float hi = wall.box_hi[axis];

        if (std::abs(d) < 1.0e-7f) {
            if (origin < lo || origin > hi) {
                return false;
            }
            continue;
        }
        float inv_d = 1.0f / d;
        float t1 = (lo - origin) * inv_d;
        float t2 = (hi - origin) * inv_d;
        glm::vec3 axis_normal(0.0f);
        axis_normal[axis] = (t1 <= t2) ? -1.0f : 1.0f;
        if (t1 > t2) {
            std::swap(t1, t2);
        }
        if (t1 > t_enter) {
            t_enter = t1;
            hit_normal = axis_normal;
        }
        if (t2 < t_exit) {
            t_exit = t2;
        }
        if (t_enter > t_exit) {
            return false;
        }
    }

    if (t_enter <= 0.0f || t_enter >= 1.0f) {
        return false;
    }
    out_t = t_enter;
    out_normal = hit_normal;
    return true;
}

class SyntheticAcousticScene {
public:
    explicit SyntheticAcousticScene(AcousticOcclusionMaterialTable materials)
        : m_materials(std::move(materials)) {}

    void AddWall(const glm::vec3& box_lo, const glm::vec3& box_hi, const std::string& material_id) {
        const std::uint64_t id = static_cast<std::uint64_t>(m_walls.size()) + 1u;
        m_walls.push_back(SyntheticWall{box_lo, box_hi, material_id, id});
    }

    AcousticRayHit Cast(const glm::vec3& from, const glm::vec3& to) const {
        const float length = glm::distance(from, to);
        AcousticRayHit best;
        if (length < 1.0e-5f) {
            return best;
        }
        float best_t = 2.0f;
        const SyntheticWall* best_wall = nullptr;
        glm::vec3 best_normal(0.0f, 1.0f, 0.0f);
        for (const auto& wall : m_walls) {
            float t = 0.0f;
            glm::vec3 normal(0.0f, 1.0f, 0.0f);
            if (IntersectSegmentBox(from, to, wall, t, normal) && t < best_t) {
                best_t = t;
                best_wall = &wall;
                best_normal = normal;
            }
        }
        if (!best_wall) {
            return best;
        }
        best.hit = true;
        best.distance = best_t * length;
        best.point = from + (to - from) * best_t;
        best.normal = best_normal;
        best.material = m_materials.ResolveOrDefault(best_wall->material_id);
        best.surface_id = best_wall->surface_id;
        return best;
    }

private:
    AcousticOcclusionMaterialTable m_materials;
    std::vector<SyntheticWall> m_walls;
};

AcousticOcclusionMaterialTable LoadShippedMaterialTable() {
    const fs::path path = fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/physical_materials.json";
    const auto registry = PhysicalMaterialRegistry::LoadFile(path.string());
    return AcousticOcclusionMaterialTable::FromRegistry(registry);
}

// Disjoint four-corridor scene: open air, 1 cloth wall, 1/2 wood walls, 1/2 stone walls.
SyntheticAcousticScene BuildComparisonScene(const AcousticOcclusionMaterialTable& materials) {
    SyntheticAcousticScene scene(materials);
    // Corridor -X: single cloth wall at x = -4.
    scene.AddWall({-4.1f, -10.0f, -10.0f}, {-3.9f, 10.0f, 10.0f}, "cloth");
    // Corridor +Z: two wood_dry walls at z = 4 and z = 8.
    scene.AddWall({-10.0f, -10.0f, 3.9f}, {10.0f, 10.0f, 4.1f}, "wood_dry");
    scene.AddWall({-10.0f, -10.0f, 7.9f}, {10.0f, 10.0f, 8.1f}, "wood_dry");
    // Corridor +X: two stone walls at x = 4 and x = 8.
    scene.AddWall({3.9f, -10.0f, -10.0f}, {4.1f, 10.0f, 10.0f}, "stone");
    scene.AddWall({7.9f, -10.0f, -10.0f}, {8.1f, 10.0f, 10.0f}, "stone");
    return scene;
}

struct ComparisonHandles {
    static constexpr AudioEventHandle kOpen = 1;
    static constexpr AudioEventHandle kOneCloth = 2;
    static constexpr AudioEventHandle kOneWood = 3;
    static constexpr AudioEventHandle kTwoWood = 4;
    static constexpr AudioEventHandle kOneStone = 5;
    static constexpr AudioEventHandle kTwoStone = 6;
};

void RegisterComparisonSources(AcousticOcclusionSolver& solver) {
    solver.UpsertSource(ComparisonHandles::kOpen, {0.0f, 1.5f, -6.0f});
    solver.UpsertSource(ComparisonHandles::kOneCloth, {-6.0f, 1.5f, 0.0f});
    solver.UpsertSource(ComparisonHandles::kOneWood, {0.0f, 1.5f, 6.0f});
    solver.UpsertSource(ComparisonHandles::kTwoWood, {0.0f, 1.5f, 12.0f});
    solver.UpsertSource(ComparisonHandles::kOneStone, {6.0f, 1.5f, 0.0f});
    solver.UpsertSource(ComparisonHandles::kTwoStone, {12.0f, 1.5f, 0.0f});
}

::testing::AssertionResult
SatisfiesMonotoneAndMaterialOrder(const AcousticOcclusionSolver& solver) {
    const auto open = solver.GetSourceState(ComparisonHandles::kOpen);
    const auto cloth = solver.GetSourceState(ComparisonHandles::kOneCloth);
    const auto wood1 = solver.GetSourceState(ComparisonHandles::kOneWood);
    const auto wood2 = solver.GetSourceState(ComparisonHandles::kTwoWood);
    const auto stone1 = solver.GetSourceState(ComparisonHandles::kOneStone);
    const auto stone2 = solver.GetSourceState(ComparisonHandles::kTwoStone);
    if (!open || !cloth || !wood1 || !wood2 || !stone1 || !stone2) {
        return ::testing::AssertionFailure() << "missing source state";
    }
    const bool level_ordered =
        open->level_gain > cloth->level_gain && cloth->level_gain > wood1->level_gain &&
        wood1->level_gain > stone1->level_gain && stone1->level_gain > stone2->level_gain &&
        wood1->level_gain > wood2->level_gain && stone2->level_gain > 0.0f;
    const bool lpf_ordered =
        open->low_pass_hz > cloth->low_pass_hz && cloth->low_pass_hz > wood1->low_pass_hz &&
        wood1->low_pass_hz > stone1->low_pass_hz && stone1->low_pass_hz > stone2->low_pass_hz &&
        wood1->low_pass_hz > wood2->low_pass_hz;
    const bool occ_ordered =
        open->occlusion < cloth->occlusion && cloth->occlusion < wood1->occlusion &&
        wood1->occlusion < stone1->occlusion && stone1->occlusion < stone2->occlusion &&
        wood1->occlusion < wood2->occlusion;
    if (level_ordered && lpf_ordered && occ_ordered) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << "level_ordered=" << level_ordered << " lpf_ordered=" << lpf_ordered
           << " occ_ordered=" << occ_ordered << " open=(" << open->level_gain << ","
           << open->low_pass_hz << "," << open->occlusion << ") cloth=(" << cloth->level_gain << ","
           << cloth->low_pass_hz << "," << cloth->occlusion << ") wood1=(" << wood1->level_gain
           << "," << wood1->low_pass_hz << "," << wood1->occlusion << ") wood2=("
           << wood2->level_gain << "," << wood2->low_pass_hz << "," << wood2->occlusion
           << ") stone1=(" << stone1->level_gain << "," << stone1->low_pass_hz << ","
           << stone1->occlusion << ") stone2=(" << stone2->level_gain << "," << stone2->low_pass_hz
           << "," << stone2->occlusion << ")";
}

std::shared_ptr<Chunk> MakeFlatFloorChunk(const IVec3& coords, float floor_y) {
    auto chunk = std::make_shared<Chunk>(coords);
    const int side = Luminumbra::CHUNK_SIZE_X + 1;
    chunk->heightmap_data.assign(static_cast<std::size_t>(side) * static_cast<std::size_t>(side),
                                 floor_y);
    return chunk;
}

float ComputeToneMagnitude(const std::vector<float>& mono_samples, float frequency_hz) {
    double cos_sum = 0.0;
    double sin_sum = 0.0;
    const double omega = 2.0 * static_cast<double>(kPi) * static_cast<double>(frequency_hz) /
                         static_cast<double>(kSampleRate);
    for (std::size_t i = 0; i < mono_samples.size(); ++i) {
        const double angle = omega * static_cast<double>(i);
        const double sample = static_cast<double>(mono_samples[i]);
        cos_sum += sample * std::cos(angle);
        sin_sum += sample * std::sin(angle);
    }
    const double n = static_cast<double>(std::max<std::size_t>(1u, mono_samples.size()));
    return static_cast<float>(2.0 * std::hypot(cos_sum, sin_sum) / n);
}

float ComputeRms(const std::vector<float>& mono_samples) {
    double sum_sq = 0.0;
    for (float sample : mono_samples) {
        sum_sq += static_cast<double>(sample) * static_cast<double>(sample);
    }
    return static_cast<float>(
        std::sqrt(sum_sq / static_cast<double>(std::max<std::size_t>(1u, mono_samples.size()))));
}

} // namespace

TEST(AcousticOcclusion, BuiltInDefaultsMatchShippedPhysicalMaterialsJson) {
    const auto shipped = LoadShippedMaterialTable();
    const auto defaults = AcousticOcclusionMaterialTable::WithDefaults();
    for (const char* id :
         {"cloth", "glass", "sand", "soil", "steel", "stone", "thatch", "wood_dry"}) {
        SCOPED_TRACE(id);
        const auto* from_json = shipped.Find(id);
        const auto* built_in = defaults.Find(id);
        ASSERT_NE(from_json, nullptr);
        ASSERT_NE(built_in, nullptr);
        if (!from_json || !built_in) {
            return;
        }
        for (std::size_t band = 0; band < 3; ++band) {
            EXPECT_FLOAT_EQ(built_in->absorption[band], from_json->absorption[band]);
            EXPECT_FLOAT_EQ(built_in->scattering[band], from_json->scattering[band]);
            EXPECT_FLOAT_EQ(built_in->transmission[band], from_json->transmission[band]);
        }
    }
}

TEST(AcousticOcclusion, SyntheticSceneIsMonotoneInOcclusionAndOrderedByMaterial) {
    const auto materials = LoadShippedMaterialTable();
    const auto scene = BuildComparisonScene(materials);

    AcousticOcclusionConfig config;
    config.enabled = true;
    config.ray_budget_per_frame = 24;
    config.seed = 0x12345678ULL;
    config.smoothing_tau_seconds = 0.04f;

    AcousticOcclusionSolver solver(config);
    RegisterComparisonSources(solver);

    const glm::vec3 listener(0.0f, 1.5f, 0.0f);
    std::uint32_t max_observed_rays = 0;
    for (int frame = 0; frame < 60; ++frame) {
        std::uint32_t callback_rays = 0;
        solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3& from, const glm::vec3& to) {
            ++callback_rays;
            return scene.Cast(from, to);
        });
        EXPECT_LE(callback_rays, config.ray_budget_per_frame);
        EXPECT_EQ(solver.LastFrameRayCount(), callback_rays);
        max_observed_rays = std::max(max_observed_rays, callback_rays);
    }
    EXPECT_GT(max_observed_rays, 0u);
    EXPECT_TRUE(SatisfiesMonotoneAndMaterialOrder(solver));

    const auto open = solver.GetSourceState(ComparisonHandles::kOpen);
    const auto cloth = solver.GetSourceState(ComparisonHandles::kOneCloth);
    const auto wood1 = solver.GetSourceState(ComparisonHandles::kOneWood);
    const auto wood2 = solver.GetSourceState(ComparisonHandles::kTwoWood);
    const auto stone1 = solver.GetSourceState(ComparisonHandles::kOneStone);
    const auto stone2 = solver.GetSourceState(ComparisonHandles::kTwoStone);
    if (!open || !cloth || !wood1 || !wood2 || !stone1 || !stone2) {
        FAIL() << "missing source state";
        return;
    }
    EXPECT_FALSE(open->occluded);
    EXPECT_EQ(open->wall_count, 0u);
    EXPECT_FLOAT_EQ(open->level_gain, 1.0f);
    EXPECT_FLOAT_EQ(open->low_pass_hz, kMaxLowPassHz);

    EXPECT_TRUE(cloth->occluded);
    EXPECT_EQ(cloth->wall_count, 1u);
    EXPECT_TRUE(wood1->occluded);
    EXPECT_EQ(wood1->wall_count, 1u);
    EXPECT_TRUE(wood2->occluded);
    EXPECT_EQ(wood2->wall_count, 2u);
    EXPECT_TRUE(stone1->occluded);
    EXPECT_EQ(stone1->wall_count, 1u);
    EXPECT_TRUE(stone2->occluded);
    EXPECT_EQ(stone2->wall_count, 2u);
}

// Negative control: disabled occlusion casts zero rays and fails the scene ordering
// predicate (red); enabling occlusion on the identical scene turns it green.
TEST(AcousticOcclusion, DisabledOcclusionIsRedAndEnabledIsGreen) {
    const auto materials = LoadShippedMaterialTable();
    const auto scene = BuildComparisonScene(materials);
    const glm::vec3 listener(0.0f, 1.5f, 0.0f);

    AcousticOcclusionConfig config;
    config.enabled = false;
    config.ray_budget_per_frame = 24;
    config.seed = 0x2436ULL;
    config.smoothing_tau_seconds = 0.04f;

    AcousticOcclusionSolver solver(config);
    RegisterComparisonSources(solver);

    std::uint64_t disabled_rays = 0;
    for (int frame = 0; frame < 30; ++frame) {
        solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3& from, const glm::vec3& to) {
            ++disabled_rays;
            return scene.Cast(from, to);
        });
    }
    EXPECT_EQ(disabled_rays, 0u);
    EXPECT_EQ(solver.TotalRayCount(), 0u);
    EXPECT_FALSE(SatisfiesMonotoneAndMaterialOrder(solver));
    for (AudioEventHandle handle = ComparisonHandles::kOpen; handle <= ComparisonHandles::kTwoStone;
         ++handle) {
        const auto state = solver.GetSourceState(handle);
        if (!state) {
            FAIL() << "missing source " << handle;
            return;
        }
        EXPECT_FLOAT_EQ(state->level_gain, 1.0f);
        EXPECT_FLOAT_EQ(state->low_pass_hz, kMaxLowPassHz);
        EXPECT_FLOAT_EQ(state->occlusion, 0.0f);
        EXPECT_FALSE(state->occluded);
    }

    solver.SetEnabled(true);
    for (int frame = 0; frame < 60; ++frame) {
        solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3& from, const glm::vec3& to) {
            return scene.Cast(from, to);
        });
    }
    EXPECT_GT(solver.TotalRayCount(), 0u);
    EXPECT_TRUE(SatisfiesMonotoneAndMaterialOrder(solver));
}

TEST(AcousticOcclusion, DoorwaySourceGetsDiffractedPathAndClosedWallDoesNot) {
    const auto materials = LoadShippedMaterialTable();
    const glm::vec3 listener(0.0f, 1.5f, 0.0f);
    const glm::vec3 source_pos(0.0f, 1.5f, 8.0f);

    SyntheticAcousticScene open_scene(materials);

    SyntheticAcousticScene doorway_scene(materials);
    // Stone wall at z = 5 with a 2.4 m doorway opening at x in [0.8, 3.2].
    doorway_scene.AddWall({-15.0f, -10.0f, 4.9f}, {0.8f, 10.0f, 5.1f}, "stone");
    doorway_scene.AddWall({3.2f, -10.0f, 4.9f}, {15.0f, 10.0f, 5.1f}, "stone");

    SyntheticAcousticScene closed_scene(materials);
    closed_scene.AddWall({-15.0f, -10.0f, 4.9f}, {15.0f, 10.0f, 5.1f}, "stone");

    auto evaluate_scene = [&](const SyntheticAcousticScene& scene) {
        AcousticOcclusionConfig config;
        config.enabled = true;
        config.ray_budget_per_frame = 24;
        config.seed = 0xD00AULL;
        config.smoothing_tau_seconds = 0.04f;
        AcousticOcclusionSolver solver(config);
        solver.UpsertSource(1, source_pos);
        for (int frame = 0; frame < 50; ++frame) {
            solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3& from, const glm::vec3& to) {
                return scene.Cast(from, to);
            });
        }
        return solver.GetSourceState(1);
    };

    const auto open_state = evaluate_scene(open_scene);
    const auto doorway_state = evaluate_scene(doorway_scene);
    const auto closed_state = evaluate_scene(closed_scene);
    if (!open_state || !doorway_state || !closed_state) {
        FAIL() << "missing doorway evaluation state";
        return;
    }

    EXPECT_FALSE(open_state->occluded);
    EXPECT_FALSE(open_state->diffracted);

    EXPECT_TRUE(doorway_state->occluded);
    EXPECT_TRUE(doorway_state->diffracted);

    EXPECT_TRUE(closed_state->occluded);
    EXPECT_FALSE(closed_state->diffracted);

    EXPECT_GT(open_state->level_gain, doorway_state->level_gain);
    EXPECT_GT(doorway_state->level_gain, closed_state->level_gain);
    EXPECT_GT(open_state->low_pass_hz, doorway_state->low_pass_hz);
    EXPECT_GT(doorway_state->low_pass_hz, closed_state->low_pass_hz);
    EXPECT_LT(open_state->occlusion, doorway_state->occlusion);
    EXPECT_LT(doorway_state->occlusion, closed_state->occlusion);
}

TEST(AcousticOcclusion, RayBudgetNeverExceededAndAmortisedAcrossFrames) {
    const auto materials = LoadShippedMaterialTable();
    const auto scene = BuildComparisonScene(materials);
    const glm::vec3 listener(0.0f, 1.5f, 0.0f);

    for (const std::uint32_t budget : {1u, 3u, 7u}) {
        SCOPED_TRACE(budget);
        AcousticOcclusionConfig config;
        config.enabled = true;
        config.ray_budget_per_frame = budget;
        config.seed = 0xB0D6E7ULL;
        config.smoothing_tau_seconds = 0.02f;

        AcousticOcclusionSolver solver(config);
        for (AudioEventHandle i = 1; i <= 12; ++i) {
            const bool behind_stone = (i % 2 == 0);
            const glm::vec3 pos = behind_stone
                                      ? glm::vec3(6.0f, 1.5f, static_cast<float>(i) * 0.2f)
                                      : glm::vec3(0.0f, 1.5f, -5.0f - static_cast<float>(i));
            solver.UpsertSource(i, pos);
        }

        // At budget = 1, 6 occluded sources (~8 rays each) + 6 open sources (1 ray each)
        // need ~54 rays per pass; 4 passes (~240 frames) guarantee full convergence.
        const int total_frames = (budget == 1u) ? 260 : 120;
        for (int frame = 0; frame < total_frames; ++frame) {
            std::uint32_t rays_this_frame = 0;
            solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3& from, const glm::vec3& to) {
                ++rays_this_frame;
                return scene.Cast(from, to);
            });
            EXPECT_LE(rays_this_frame, budget);
            EXPECT_EQ(solver.LastFrameRayCount(), rays_this_frame);
        }

        for (AudioEventHandle i = 1; i <= 12; ++i) {
            const auto state = solver.GetSourceState(i);
            if (!state) {
                FAIL() << "missing amortised source " << i;
                return;
            }
            EXPECT_TRUE(state->evaluated);
            const bool expected_occluded = (i % 2 == 0);
            EXPECT_EQ(state->occluded, expected_occluded) << "source " << i;
            if (expected_occluded) {
                EXPECT_LT(state->level_gain, 0.5f);
                EXPECT_LT(state->low_pass_hz, 2000.0f);
            } else {
                EXPECT_FLOAT_EQ(state->level_gain, 1.0f);
                EXPECT_FLOAT_EQ(state->low_pass_hz, kMaxLowPassHz);
            }
        }
    }
}

TEST(AcousticOcclusion, FixedSeedProducesBitIdenticalResults) {
    const auto materials = LoadShippedMaterialTable();
    SyntheticAcousticScene scene = BuildComparisonScene(materials);
    // Add a doorway corridor along -Z offset in X so seeded diffraction probes also run.
    scene.AddWall({-15.0f, -10.0f, -15.1f}, {-2.0f, 10.0f, -14.9f}, "stone");
    scene.AddWall({0.5f, -10.0f, -15.1f}, {15.0f, 10.0f, -14.9f}, "stone");

    auto run_once = [&](std::uint64_t seed) {
        AcousticOcclusionConfig config;
        config.enabled = true;
        config.ray_budget_per_frame = 5;
        config.seed = seed;
        config.smoothing_tau_seconds = 0.05f;
        AcousticOcclusionSolver solver(config);
        RegisterComparisonSources(solver);
        solver.UpsertSource(7, {-3.0f, 1.5f, -18.0f});

        struct Snapshot {
            std::uint32_t rays = 0;
            std::vector<AcousticOcclusionState> states;
        };
        std::vector<Snapshot> trace;
        const glm::vec3 listener(0.0f, 1.5f, 0.0f);
        for (int frame = 0; frame < 45; ++frame) {
            solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3& from, const glm::vec3& to) {
                return scene.Cast(from, to);
            });
            Snapshot snap;
            snap.rays = solver.LastFrameRayCount();
            for (AudioEventHandle h = 1; h <= 7; ++h) {
                const auto state = solver.GetSourceState(h);
                if (state) {
                    snap.states.push_back(*state);
                }
            }
            trace.push_back(std::move(snap));
        }
        return trace;
    };

    const auto run_a = run_once(0xC0FFEE1234ULL);
    const auto run_b = run_once(0xC0FFEE1234ULL);
    ASSERT_EQ(run_a.size(), run_b.size());
    for (std::size_t frame = 0; frame < run_a.size(); ++frame) {
        EXPECT_EQ(run_a[frame].rays, run_b[frame].rays);
        ASSERT_EQ(run_a[frame].states.size(), run_b[frame].states.size());
        for (std::size_t s = 0; s < run_a[frame].states.size(); ++s) {
            const auto& a = run_a[frame].states[s];
            const auto& b = run_b[frame].states[s];
            EXPECT_EQ(a.occlusion, b.occlusion);
            EXPECT_EQ(a.level_gain, b.level_gain);
            EXPECT_EQ(a.low_pass_hz, b.low_pass_hz);
            EXPECT_EQ(a.transmission, b.transmission);
            EXPECT_EQ(a.wall_count, b.wall_count);
            EXPECT_EQ(a.occluded, b.occluded);
            EXPECT_EQ(a.diffracted, b.diffracted);
            EXPECT_EQ(a.state_transitions, b.state_transitions);
        }
    }
}

TEST(AcousticOcclusion, HysteresisPreventsFlickerOnOscillatingBoundary) {
    const auto materials = LoadShippedMaterialTable();
    const AcousticOcclusionMaterial stone = materials.ResolveOrDefault("stone");
    const glm::vec3 listener(0.0f, 1.5f, 0.0f);
    const glm::vec3 source(0.0f, 1.5f, 6.0f);

    auto make_hit = [&](bool blocked) -> AcousticRayHit {
        if (!blocked) {
            return {};
        }
        return AcousticRayHit{
            .hit = true,
            .distance = 3.0f,
            .point = {0.0f, 1.5f, 3.0f},
            .normal = {0.0f, 0.0f, 1.0f},
            .material = stone,
            .surface_id = 1,
        };
    };

    AcousticOcclusionConfig config;
    config.enabled = true;
    config.ray_budget_per_frame = 16;
    config.max_wall_crossings = 1;
    config.max_diffraction_probes = 0;
    config.hysteresis_confirm_frames = 2;
    config.smoothing_tau_seconds = 0.0f;

    AcousticOcclusionSolver solver(config);
    solver.UpsertSource(1, source);

    // Alternating blocked/open every evaluation must never flip from open.
    for (int frame = 0; frame < 20; ++frame) {
        const bool blocked = (frame % 2 == 0);
        solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3&, const glm::vec3&) {
            return make_hit(blocked);
        });
    }
    {
        const auto state = solver.GetSourceState(1);
        if (!state) {
            FAIL() << "missing state";
            return;
        }
        EXPECT_FALSE(state->occluded);
        EXPECT_EQ(state->state_transitions, 0u);
        EXPECT_FLOAT_EQ(state->level_gain, 1.0f);
        EXPECT_FLOAT_EQ(state->low_pass_hz, kMaxLowPassHz);
    }

    // Two consecutive blocked evaluations cleanly transition to occluded once.
    for (int frame = 0; frame < 2; ++frame) {
        solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3&, const glm::vec3&) {
            return make_hit(true);
        });
    }
    {
        const auto state = solver.GetSourceState(1);
        if (!state) {
            FAIL() << "missing state";
            return;
        }
        EXPECT_TRUE(state->occluded);
        EXPECT_EQ(state->state_transitions, 1u);
        EXPECT_LT(state->level_gain, 0.4f);
        EXPECT_LT(state->low_pass_hz, 1000.0f);
    }

    // Alternating open/blocked while occluded must not flicker back to open.
    for (int frame = 0; frame < 20; ++frame) {
        const bool blocked = (frame % 2 == 1);
        solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3&, const glm::vec3&) {
            return make_hit(blocked);
        });
    }
    {
        const auto state = solver.GetSourceState(1);
        if (!state) {
            FAIL() << "missing state";
            return;
        }
        EXPECT_TRUE(state->occluded);
        EXPECT_EQ(state->state_transitions, 1u);
    }

    // Two consecutive open evaluations cleanly return to open.
    for (int frame = 0; frame < 2; ++frame) {
        solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3&, const glm::vec3&) {
            return make_hit(false);
        });
    }
    {
        const auto state = solver.GetSourceState(1);
        if (!state) {
            FAIL() << "missing state";
            return;
        }
        EXPECT_FALSE(state->occluded);
        EXPECT_EQ(state->state_transitions, 2u);
        EXPECT_FLOAT_EQ(state->level_gain, 1.0f);
        EXPECT_FLOAT_EQ(state->low_pass_hz, kMaxLowPassHz);
    }

    // Negative control: disabling multi-frame hysteresis causes flicker on every alternation.
    AcousticOcclusionConfig no_hysteresis = config;
    no_hysteresis.hysteresis_confirm_frames = 1;
    AcousticOcclusionSolver flickering_solver(no_hysteresis);
    flickering_solver.UpsertSource(1, source);
    for (int frame = 0; frame < 10; ++frame) {
        const bool blocked = (frame % 2 == 0);
        flickering_solver.Update(listener, 1.0f / 60.0f, [&](const glm::vec3&, const glm::vec3&) {
            return make_hit(blocked);
        });
    }
    const auto flicker_state = flickering_solver.GetSourceState(1);
    if (!flicker_state) {
        FAIL() << "missing flicker control state";
        return;
    }
    EXPECT_GE(flicker_state->state_transitions, 9u);
}

TEST(AcousticOcclusion, RealPhysicsAudioRaycastFeedsOcclusionAndMaterialTable) {
    PhysicsSystem physics;
    physics.startup();
    ASSERT_TRUE(physics.is_started());

    auto floor = MakeFlatFloorChunk(IVec3(0, 0, 0), 8.0f);
    ASSERT_TRUE(physics.add_chunk_collision(*floor));

    const auto materials = LoadShippedMaterialTable();
    const auto raycast = MakePhysicsAcousticRaycast(physics, materials);

    AcousticOcclusionConfig config;
    config.enabled = true;
    config.ray_budget_per_frame = 12;
    config.smoothing_tau_seconds = 0.03f;

    AcousticOcclusionSolver solver(config);
    const glm::vec3 listener(8.0f, 14.0f, 8.0f);
    solver.UpsertSource(1, {8.0f, 12.0f, 8.0f}); // Above floor: clear line of sight.
    solver.UpsertSource(2, {8.0f, 2.0f, 8.0f});  // Below floor: occluded by stone terrain.

    for (int frame = 0; frame < 40; ++frame) {
        solver.Update(listener, 1.0f / 60.0f, raycast);
        EXPECT_LE(solver.LastFrameRayCount(), config.ray_budget_per_frame);
    }

    const auto above = solver.GetSourceState(1);
    const auto below = solver.GetSourceState(2);
    if (!above || !below) {
        physics.shutdown();
        FAIL() << "missing physics occlusion state";
        return;
    }

    EXPECT_FALSE(above->occluded);
    EXPECT_FLOAT_EQ(above->level_gain, 1.0f);
    EXPECT_FLOAT_EQ(above->low_pass_hz, kMaxLowPassHz);

    EXPECT_TRUE(below->occluded);
    EXPECT_LT(below->level_gain, above->level_gain);
    EXPECT_LT(below->low_pass_hz, above->low_pass_hz);
    EXPECT_GT(below->occlusion, 0.5f);

    physics.shutdown();
}

namespace {

class DeviceFreeOcclusionMix : public testing::Test {
protected:
    Luminumbra::TestSupport::ScopedTempFile bank{"acoustic-occ-", ".json"};
    MiniaudioManager manager{bank.Path().parent_path().generic_string() + "/"};
    inline static ma_context context{};
    inline static ma_device* device = nullptr;
    inline static std::atomic<std::size_t> callback_allocations{0};
    inline static bool track_allocations = false;
    bool context_ready = false;

    static ma_result InitializeNullDevice(const ma_engine_config* incoming, ma_engine* engine) {
        if (!incoming || incoming->channels != 2 || incoming->sampleRate != kSampleRate ||
            incoming->periodSizeInFrames != kBlockFrames) {
            return MA_INVALID_ARGS;
        }
        auto config = *incoming;
        config.pContext = &context;
        config.noAutoStart = MA_TRUE;
        config.allocationCallbacks = {nullptr,
                                      [](std::size_t size, void*) {
                                          if (track_allocations) {
                                              ++callback_allocations;
                                          }
                                          return std::malloc(size);
                                      },
                                      [](void* p, std::size_t size, void*) {
                                          if (track_allocations) {
                                              ++callback_allocations;
                                          }
                                          return std::realloc(p, size);
                                      },
                                      [](void* p, void*) {
                                          std::free(p);
                                      }};
        const auto result = ma_engine_init(&config, engine);
        if (result == MA_SUCCESS) {
            device = ma_engine_get_device(engine);
        }
        return result;
    }

    void SetUp() override {
        const ma_backend backend = ma_backend_null;
        ASSERT_EQ(ma_context_init(&backend, 1, nullptr, &context), MA_SUCCESS);
        context_ready = true;

        // Write a deterministic dual-tone WAV (300 Hz bass + 6000 Hz treble) so both
        // level attenuation and low-pass high-frequency roll-off are directly measurable.
        const auto wav_path = (bank.Path().parent_path() / "dualtone.wav").string();
        auto format = ma_encoder_config_init(ma_encoding_format_wav, ma_format_s16, 1, kSampleRate);
        ma_encoder encoder{};
        ASSERT_EQ(ma_encoder_init_file(wav_path.c_str(), &format, &encoder), MA_SUCCESS);
        std::vector<ma_int16> pcm(kSampleRate, 0);
        for (std::size_t i = 0; i < pcm.size(); ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kSampleRate);
            const float signal = 0.35f * std::sin(2.0f * kPi * 300.0f * t) +
                                 0.35f * std::sin(2.0f * kPi * 6000.0f * t);
            pcm[i] = static_cast<ma_int16>(std::lround(signal * 32000.0f));
        }
        const auto wrote = ma_encoder_write_pcm_frames(&encoder, pcm.data(), pcm.size(), nullptr);
        ma_encoder_uninit(&encoder);
        ASSERT_EQ(wrote, MA_SUCCESS);

        std::ofstream out(bank.Path());
        out << R"({"events":{"tone3d":{"files":["dualtone.wav"],"looping":true,"volume":1.0,"min_distance":1.0,"max_distance":100.0}}})";
        ASSERT_TRUE(out.good());
    }

    void TearDown() override {
        manager.Shutdown();
        if (context_ready) {
            ma_context_uninit(&context);
        }
    }

    struct MeasuredMix {
        float rms = 0.0f;
        float low_mag = 0.0f;
        float high_mag = 0.0f;
        float hf_to_lf_ratio = 0.0f;
        AcousticOcclusionState state{};
    };

    MeasuredMix RenderScenario(const SyntheticAcousticScene& scene,
                               const glm::vec3& source_pos,
                               bool occlusion_enabled) {
        manager.Shutdown();
        device = nullptr;
        EXPECT_TRUE(manager.Init(InitializeNullDevice));
        EXPECT_NE(device, nullptr);
        if (!device) {
            return {};
        }
        EXPECT_TRUE(manager.LoadBank(bank.Path().filename().string()));
        manager.SetListenerTransform({0.0f, 1.5f, 0.0f}, {0.0f, 0.0f, -1.0f}, {0.0f, 1.0f, 0.0f});

        AcousticOcclusionConfig config;
        config.enabled = occlusion_enabled;
        config.ray_budget_per_frame = 16;
        config.seed = 0x9999ULL;
        config.smoothing_tau_seconds = 0.02f;
        manager.SetAcousticOcclusionConfig(config);
        manager.SetAcousticRaycastOverride(
            [&](const glm::vec3& from, const glm::vec3& to) { return scene.Cast(from, to); });

        AudioEventHandle handle = 0;
        EXPECT_TRUE(manager.PlayEvent("tone3d", handle));
        EXPECT_TRUE(manager.SetEventPosition(handle, source_pos));

        for (int frame = 0; frame < 40; ++frame) {
            manager.Update();
            EXPECT_LE(manager.LastOcclusionRayCount(),
                      occlusion_enabled ? config.ray_budget_per_frame : 0u);
        }

        // Mix 4 warm-up blocks, then capture 4 steady-state blocks (1920 frames = 40 ms).
        std::array<float, 2 * kBlockFrames> stereo{};
        std::vector<float> captured;
        captured.reserve(4u * kBlockFrames);
        for (int block = 0; block < 8; ++block) {
            callback_allocations.store(0);
            track_allocations = true;
            device->onData(device, stereo.data(), nullptr, kBlockFrames);
            track_allocations = false;
            EXPECT_EQ(callback_allocations.load(), 0u);
            if (block >= 4) {
                for (std::size_t i = 0; i < kBlockFrames; ++i) {
                    captured.push_back(0.5f * (stereo[2 * i] + stereo[2 * i + 1]));
                }
            }
        }

        MeasuredMix result;
        result.rms = ComputeRms(captured);
        result.low_mag = ComputeToneMagnitude(captured, 300.0f);
        result.high_mag = ComputeToneMagnitude(captured, 6000.0f);
        result.hf_to_lf_ratio =
            result.low_mag > 1.0e-6f ? (result.high_mag / result.low_mag) : 0.0f;
        const auto state = manager.GetVoiceOcclusionState(handle);
        if (state) {
            result.state = *state;
        }
        return result;
    }
};

} // namespace

TEST_F(DeviceFreeOcclusionMix, PositionalVoiceAppliesMonotoneLevelAndLowPassDsp) {
    const auto materials = LoadShippedMaterialTable();
    const glm::vec3 source_pos(0.0f, 1.5f, 6.0f);

    SyntheticAcousticScene open_scene(materials);

    SyntheticAcousticScene cloth_scene(materials);
    cloth_scene.AddWall({-10.0f, -10.0f, 2.9f}, {10.0f, 10.0f, 3.1f}, "cloth");

    SyntheticAcousticScene stone_scene(materials);
    stone_scene.AddWall({-10.0f, -10.0f, 2.9f}, {10.0f, 10.0f, 3.1f}, "stone");

    SyntheticAcousticScene two_stone_scene(materials);
    two_stone_scene.AddWall({-10.0f, -10.0f, 1.9f}, {10.0f, 10.0f, 2.1f}, "stone");
    two_stone_scene.AddWall({-10.0f, -10.0f, 3.9f}, {10.0f, 10.0f, 4.1f}, "stone");

    const auto open_mix = RenderScenario(open_scene, source_pos, true);
    const auto cloth_mix = RenderScenario(cloth_scene, source_pos, true);
    const auto stone_mix = RenderScenario(stone_scene, source_pos, true);
    const auto two_stone_mix = RenderScenario(two_stone_scene, source_pos, true);
    const auto disabled_stone_mix = RenderScenario(stone_scene, source_pos, false);

    // Audible level decreases monotonically from open -> cloth -> 1 stone -> 2 stone.
    EXPECT_GT(open_mix.rms, cloth_mix.rms);
    EXPECT_GT(cloth_mix.rms, stone_mix.rms);
    EXPECT_GT(stone_mix.rms, two_stone_mix.rms);
    EXPECT_GT(two_stone_mix.rms, 0.0f);

    // High-to-low frequency ratio drops monotonically (proving real DSP low-pass filtering).
    EXPECT_GT(open_mix.hf_to_lf_ratio, cloth_mix.hf_to_lf_ratio);
    EXPECT_GT(cloth_mix.hf_to_lf_ratio, stone_mix.hf_to_lf_ratio);
    EXPECT_GT(stone_mix.hf_to_lf_ratio, two_stone_mix.hf_to_lf_ratio);

    // Negative control: with occlusion disabled, a source behind a stone wall renders
    // identically to open air (no attenuation, no low-pass roll-off).
    EXPECT_NEAR(disabled_stone_mix.rms, open_mix.rms, 1.0e-4f);
    EXPECT_NEAR(disabled_stone_mix.hf_to_lf_ratio, open_mix.hf_to_lf_ratio, 1.0e-3f);
    EXPECT_FALSE(disabled_stone_mix.state.occluded);
}
