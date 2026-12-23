#include "luminumbra_client/app/RenderMeasurement.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/FarLodStore.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Luminumbra::Systems::SHIELD_WorldSystem;
using Json = nlohmann::json;

std::string ReadFixture(const std::string& reference, std::size_t bound) {
    std::ifstream input(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / reference,
                        std::ios::binary);
    if (!input) {
        throw std::runtime_error("cannot read fixture: " + reference);
    }
    // Matrix and traversal readers retain at most their documented byte bound.
    std::string result;
    char value = 0;
    while (input.get(value)) {
        if (result.size() == bound) {
            throw std::runtime_error("oversized fixture: " + reference);
        }
        result.push_back(value);
    }
    if (!input.eof()) {
        throw std::runtime_error("fixture read failed: " + reference);
    }
    return result;
}

Json Matrix() {
    return Json::parse(ReadFixture("tools/perf/qualification/far-budgets.json", 1024 * 1024));
}

void Fold(std::uint64_t& hash, float value) {
    if (!std::isfinite(value) || std::abs(value) > 1'000'000.0f) {
        throw std::runtime_error("terrain sample is unavailable or outside quantization bounds");
    }
    const auto quantized = static_cast<std::int64_t>(std::llround(value * 16.0f));
    const auto bits = static_cast<std::uint64_t>(quantized);
    for (unsigned int byte = 0; byte < 8; ++byte) {
        hash ^= (bits >> (byte * 8)) & 255u;
        hash *= 1099511628211ull;
    }
}

std::uint64_t GeneratedHash(const SHIELD_WorldSystem& world, bool sample_caves) {
    std::uint64_t hash = 14695981039346656037ull;
    // Fixed 9x9 columns and five subsurface samples per cave column. No world scan.
    for (int z = -4; z <= 4; ++z) {
        for (int x = -4; x <= 4; ++x) {
            const float px = static_cast<float>(x * 64 + 8);
            const float pz = static_cast<float>(z * 64 + 8);
            const float height = world.GetTerrainHeightAt(px, pz);
            Fold(hash, height);
            if (sample_caves) {
                for (int depth = 16; depth <= 80; depth += 16) {
                    Fold(hash, world.get_density_at({px, height - static_cast<float>(depth), pz}));
                }
            }
        }
    }
    return hash;
}

struct Region {
    std::uint64_t hash = 14695981039346656037ull;
    float pit = 0;
    float ridge = 0;
};

Region EditedRegion(const SHIELD_WorldSystem& world) {
    Region result;
    // Six fixed collision columns cover the pit and the whole ridge. This public
    // diagnostic projects edited SDF authority; analytic heights ignore edits.
    constexpr std::size_t kSide = Luminumbra::CHUNK_SIZE_X + 1;
    static_assert(Luminumbra::CHUNK_SIZE_X == 16 && Luminumbra::CHUNK_SIZE_Z == 16);
    for (int column = 0; column < 6; ++column) {
        std::array<float, kSide * kSide> heights{};
        if (!world.sample_simulation_collision(column, 0, heights)) {
            throw std::runtime_error("edited collision surface unavailable at column " +
                                     std::to_string(column));
        }
        for (const float height : heights) {
            Fold(result.hash, height);
        }
        if (column == 0) {
            result.pit = heights[8 * kSide + 8];
        }
        if (column == 3) {
            result.ridge = heights[8 * kSide + 12];
        }
    }
    return result;
}

using Point = std::array<float, 3>;

void CheckPoint(const SHIELD_WorldSystem& world, const Point& point, const std::string& label) {
    const float height = world.GetTerrainHeightAt(point[0], point[2]);
    if (!std::isfinite(height)) {
        FAIL() << label << " unavailable surface at " << point[0] << "," << point[2];
    }
    // A 12 m minimum separates surface cameras from the generated terrain.
    if (std::isfinite(height)) {
        EXPECT_GE(point[1], height + 12.0f)
            << label << " camera=" << point[0] << "," << point[1] << "," << point[2];
    }
}

void CheckClearance(SHIELD_WorldSystem& world, const Json& spec) {
    const auto& pose = spec.at("pose");
    CheckPoint(world,
               {pose.at("x").get<float>(), pose.at("y").get<float>(), pose.at("z").get<float>()},
               spec.at("id").get<std::string>() + " settled");
    const auto text = ReadFixture(spec.at("script").get<std::string>(), 64 * 1024);
    std::istringstream lines(text);
    const auto traversal = Luminumbra::Client::Measurement::Traversal::read(lines);
    EXPECT_EQ(traversal.contentIdentity, spec.at("content_identity").get<std::string>());
    std::vector<Point> points;
    for (const auto& key : traversal.path) {
        points.push_back({static_cast<float>(key.position[0]),
                          static_cast<float>(key.position[1]),
                          static_cast<float>(key.position[2])});
    }
    CheckPoint(world, points.front(), "traversal first point");
    if (spec.at("id") == "cave-dense") {
        ASSERT_EQ(traversal.kind, "cave");
        for (const auto& action : traversal.actions) {
            const Luminumbra::Vec3 position(
                action.position[0], action.position[1], action.position[2]);
            const auto radius = static_cast<float>(action.radius);
            ASSERT_TRUE(world.PrepareTerrainVoxelEdit(position, radius));
            world.EditTerrainVoxel(position, radius, false, nullptr);
        }
        // Match the benchmark's nearest edited SDF node at each underground tick.
        constexpr std::size_t side = Luminumbra::CHUNK_SIZE_X + 1;
        static_assert(Luminumbra::CHUNK_SIZE_X == Luminumbra::CHUNK_SIZE_Y &&
                      Luminumbra::CHUNK_SIZE_X == Luminumbra::CHUNK_SIZE_Z);
        std::size_t underground = 0;
        for (const auto& step : traversal.steps) {
            const Luminumbra::Vec3 position(step.position[0], step.position[1], step.position[2]);
            if (position.y >= world.GetTerrainHeightAt(position.x, position.z))
                continue;
            ++underground;
            const auto coords = world.world_to_chunk_coords(position);
            const auto chunk = world.find_streamed_chunk(coords);
            ASSERT_TRUE(chunk);
            ASSERT_EQ(chunk->sdf_data.size(), side * side * side);
            const auto local = position - Luminumbra::Vec3(coords * Luminumbra::CHUNK_SIZE_X);
            const auto node = [](float value) {
                return static_cast<std::size_t>(std::lround(value));
            };
            const auto index = node(local.x) + side * (node(local.y) + side * node(local.z));
            ASSERT_GT(chunk->sdf_data.at(index), 0.0f);
        }
        EXPECT_GT(underground, 0u);
        return;
    }
    // At most 1023 segments; sample at <=2 m spacing, including both endpoints.
    for (std::size_t segment = 1; segment < points.size(); ++segment) {
        const auto& start = points[segment - 1];
        const auto& end = points[segment];
        const float distance = std::hypot(end[0] - start[0], end[1] - start[1], end[2] - start[2]);
        if (!std::isfinite(distance) || distance > 120000) {
            throw std::runtime_error("camera segment outside fixture bounds");
        }
        const int steps = std::max(1, static_cast<int>(std::ceil(distance / 2.0f)));
        for (int step = 0; step <= steps; ++step) {
            const float fraction = static_cast<float>(step) / static_cast<float>(steps);
            Point point{};
            for (std::size_t axis = 0; axis < 3; ++axis) {
                point[axis] = start[axis] + fraction * (end[axis] - start[axis]);
            }
            CheckPoint(world, point, "traversal segment " + std::to_string(segment));
        }
    }
}

// Identity of the preset as the benchmark client binds it to a traversal: the
// checksum of the resolved preset a new world saves. This is not
// GameSession::PresetContentHash(), which also folds in the dependency manifest.
std::string BenchmarkPresetIdentity(const Json& spec) {
    const auto name = spec.at("preset").get<std::string>();
    const auto preset =
        Json::parse(ReadFixture("worlds/atlas/presets/" + name + ".json", 1024 * 1024));
    const auto resolved = Luminumbra::world::ResolveEffectivePreset(
        preset, Luminumbra::world::TerrainPresetUse::NewWorld);
    return Luminumbra::Persistence::StableChecksum(resolved.dump());
}

struct SampledWorld {
    std::string preset;
    std::string benchmark_preset;
    std::uint64_t content = 0;
    std::uint64_t generated = 0;
    Region pristine;
    Region edited;
};

SampledWorld Sample(const Json& spec, std::uint32_t seed, bool apply_edits, bool clearance) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    SampledWorld result;
    {
        Luminumbra::world::GameSession session;
        session.SetJobSystem(&jobs);
        session.SetRootPath(LUMINUMBRA_SOURCE_ROOT);
        if (!session.CreateTransientWorld(
                "FarBudgetSpec", std::to_string(seed), spec.at("preset").get<std::string>())) {
            throw std::runtime_error("transient world creation failed: " +
                                     spec.at("id").get<std::string>());
        }
        auto* world = session.GetWorldSystem();
        if (world == nullptr) {
            throw std::runtime_error("transient world system unavailable");
        }
        result.preset = session.PresetContentHash();
        result.benchmark_preset = BenchmarkPresetIdentity(spec);
        result.content =
            Luminumbra::World::ComputeTerrainParamsHash(world->get_params(), world->get_seed());
        result.generated = GeneratedHash(*world, spec.at("id") == "cave-dense");
        if (clearance) {
            CheckClearance(*world, spec);
        }
        if (apply_edits) {
            result.pristine = EditedRegion(*world);
            const auto& edits = spec.at("recipe").at("edits");
            if (edits.empty() || edits.size() > 64) {
                throw std::runtime_error("recipe edit bound exceeded");
            }
            for (const auto& edit : edits) {
                const Luminumbra::Vec3 position(edit.at("x").get<float>(),
                                                edit.at("y").get<float>(),
                                                edit.at("z").get<float>());
                const float radius = edit.at("radius").get<float>();
                if (!world->PrepareTerrainVoxelEdit(position, radius)) {
                    throw std::runtime_error("recipe preparation failed: " + edit.dump());
                }
                // The benchmark refuses a no-op at any positive edit tick.
                EXPECT_GT(
                    world->EditTerrainVoxel(position, radius, edit.at("op") == "fill", nullptr), 0)
                    << edit.dump();
            }
            result.edited = EditedRegion(*world);
        }
    }
    jobs.shutdown();
    return result;
}
} // namespace

TEST(FarBudgetWorldSpec, IdentitiesDeterminismEditsAndCameraClearance) {
    const auto matrix = Matrix();
    if (matrix.at("worlds").size() != 4) {
        FAIL() << "all four world specs are required";
    }
    for (const auto& spec : matrix.at("worlds")) {
        SCOPED_TRACE(spec.at("id").get<std::string>());
        const auto seed = spec.at("seed").get<std::uint32_t>();
        const bool edited = spec.at("id") == "edited";
        const auto first = Sample(spec, seed, edited, true);
        const auto second = Sample(spec, seed, edited, false);
        const auto changed_seed = Sample(spec, seed + 1, false, false);
        {
            EXPECT_EQ(first.benchmark_preset, spec.at("preset_identity").get<std::string>())
                << "actual preset_identity=" << first.benchmark_preset;
            EXPECT_FALSE(first.preset.empty());
            EXPECT_EQ(first.preset, second.preset);
            EXPECT_FALSE(spec.at("content_identity_placeholder").get<bool>());
            EXPECT_EQ(std::to_string(first.content), spec.at("content_identity").get<std::string>())
                << "actual ComputeTerrainParamsHash=" << first.content;
            EXPECT_EQ(first.content, second.content);
            EXPECT_EQ(first.generated, second.generated);
            EXPECT_NE(first.generated, changed_seed.generated);
        }
        if (edited) {
            EXPECT_EQ(first.edited.hash, second.edited.hash);
            EXPECT_NE(first.edited.hash, first.pristine.hash);
            EXPECT_LT(first.edited.pit, first.pristine.pit);
            EXPECT_GT(first.edited.ridge, first.pristine.ridge);
        }
    }
}
