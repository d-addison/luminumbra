// Two opt-in height abilities: natural crowns on the highest ground, and river beds that step down
// in terraces. Both leave a preset that does not ask for them exactly as it was, and both are
// checked against the same world generated with the ability off.

#include "diagnostics/TerrainAnalysis.h"
#include "luminumbra_common/world/Chunk.h"
#include "world/FarLodStore.h"
#include "world/TerrainPresetLoader.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <gtest/gtest.h>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::world;
using namespace Luminumbra::World::Analysis;
using Json = nlohmann::json;
const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;

constexpr int kSeed = 1337;

Json Base() {
    std::ifstream in(root / "worlds/atlas/presets/default.json");
    Json preset = Json::parse(in);
    auto& g = preset["generation_params"];
    g["terrain"]["hydro"]["enabled"] = false;
    g["terrain"]["island_mask_enabled"] = false;
    g["features"]["lakes_enabled"] = false;
    return preset;
}

TerrainPresetLoadResult Load(const Json& preset) {
    auto loaded = LoadTerrainPresetFromJson(preset, root / "data");
    if (!loaded.ok)
        throw std::runtime_error(loaded.errors.at(0));
    return loaded;
}

Json WithCrown(Json preset, double height, double start) {
    preset["schema_rev"] = 10;
    auto& shaping = preset["generation_params"]["terrain"]["shaping"];
    shaping["crown_height_m"] = height;
    shaping["crown_start"] = start;
    return preset;
}

Json WithTerraces(Json preset, double step) {
    preset["schema_rev"] = 10;
    auto& f = preset["generation_params"]["features"];
    f["river_pv_max"] = -0.6;
    f["river_terrace_step_m"] = step;
    return preset;
}

struct Column {
    float x, z;
};
std::vector<Column> Grid(int count, float pitch) {
    std::vector<Column> out;
    for (int i = 0; i < count; ++i)
        for (int j = 0; j < count; ++j)
            out.push_back({(i - count / 2) * pitch + 3.0f, (j - count / 2) * pitch + 5.0f});
    return out;
}

TEST(TerrainLandforms, CrownsOnlyLiftTheHighestGround) {
    const auto off = Load(Base());
    const auto on = Load(WithCrown(Base(), 70, 0.8));
    Generator plain(nullptr, nullptr, off.params, kSeed);
    Generator crowned(nullptr, nullptr, on.params, kSeed);
    int equal = 0, lifted = 0, lowered = 0, total = 0;
    float most = 0;
    for (const auto& c : Grid(160, 25.0f)) {
        const float a = plain.GetTerrainHeightAt(c.x, c.z);
        const float b = crowned.GetTerrainHeightAt(c.x, c.z);
        ++total;
        equal += a == b;
        lifted += b > a + 2.0f;
        lowered += b < a;
        most = std::max(most, b - a);
    }
    EXPECT_EQ(lowered, 0);
    EXPECT_GT(lifted, 20) << "a crown that lifts no ground is not on";
    EXPECT_GT(equal, total * 3 / 5) << "crowns must leave the low and middle ground untouched";
    EXPECT_LE(most, 70.0f * 1.5f)
        << "a crown may not exceed its height by more than the relief scale";
}

TEST(TerrainLandforms, CrownOffByDefaultIsBitIdentical) {
    const auto base = Load(Base());
    auto zero = Base();
    zero["schema_rev"] = 10;
    zero["generation_params"]["terrain"]["shaping"]["crown_height_m"] = 0;
    zero["generation_params"]["terrain"]["shaping"]["crown_start"] = 0.1;
    const auto off = Load(zero);
    Generator a(nullptr, nullptr, base.params, kSeed);
    Generator b(nullptr, nullptr, off.params, kSeed);
    for (const auto& c : Grid(48, 40.0f))
        ASSERT_EQ(a.GetTerrainHeightAt(c.x, c.z), b.GetTerrainHeightAt(c.x, c.z));
}

TEST(TerrainLandforms, TerracesOnlyLowerRiverBedsAndKeepTheWaterDepth) {
    constexpr float step = 6.0f;
    const auto off = Load(WithTerraces(Base(), 0));
    const auto on = Load(WithTerraces(Base(), step));
    Generator plain(nullptr, nullptr, off.params, kSeed);
    Generator stepped(nullptr, nullptr, on.params, kSeed);
    int river = 0, lowered = 0, raised = 0, on_tread = 0, off_tread = 0, depth_changed = 0;
    for (const auto& c : Grid(200, 12.0f)) {
        const float a = plain.GetTerrainHeightAt(c.x, c.z);
        const float b = stepped.GetTerrainHeightAt(c.x, c.z);
        raised += b > a;
        lowered += b < a - 0.05f;
        const auto wa = plain.GeneratedWaterAt(c.x, c.z);
        const auto wb = stepped.GeneratedWaterAt(c.x, c.z);
        using Source = Generator::WaterSource;
        if (wa.source != Source::River || wb.source != Source::River)
            continue;
        ++river;
        depth_changed += std::abs((wb.level - b) - (wa.level - a)) > 0.01f;
        const float ta = a / step, tb = b / step;
        off_tread += std::abs(ta - std::round(ta)) * step < 0.01f;
        on_tread += std::abs(tb - std::round(tb)) * step < 0.01f;
    }
    ASSERT_GT(river, 200) << "the fixture must contain river columns";
    EXPECT_EQ(raised, 0);
    EXPECT_GT(lowered, 20) << "terraces that lower no bed are not on";
    EXPECT_EQ(depth_changed, 0) << "the water must stay as deep above a lowered bed";
    EXPECT_GT(on_tread, river / 5) << "stepped beds must sit on the tread grid";
    EXPECT_LT(off_tread, river / 50) << "the same grid without terraces is not on the tread grid";
}

TEST(TerrainLandforms, TerracesFollowToTheCoarseHeightToo) {
    const auto off = Load(WithTerraces(Base(), 0));
    const auto on = Load(WithTerraces(Base(), 6));
    Generator plain(nullptr, nullptr, off.params, kSeed);
    Generator stepped(nullptr, nullptr, on.params, kSeed);
    int lowered = 0, raised = 0;
    for (const auto& c : Grid(160, 16.0f)) {
        const float a = plain.GetTerrainHeightAtCoarse(c.x, c.z, 4);
        const float b = stepped.GetTerrainHeightAtCoarse(c.x, c.z, 4);
        raised += b > a;
        lowered += b < a - 0.05f;
    }
    EXPECT_EQ(raised, 0);
    EXPECT_GT(lowered, 10);
}

TEST(TerrainLandforms, FarKeyChangesOnlyWhenAnAbilityIsOn) {
    const auto base = Load(Base());
    const std::uint64_t key = World::ComputeTerrainParamsHash(base.params, kSeed);

    auto params = base.params;
    params.crown_start = 0.3f; // inert while no crown height
    params.crown_frequency = 0.01f;
    params.river_terrace_riser = 0.2f;
    params.river_terrace_min_influence = 0.3f;
    EXPECT_EQ(World::ComputeTerrainParamsHash(params, kSeed), key);

    auto crown = params;
    crown.crown_height_m = 40.0f;
    const std::uint64_t crown_key = World::ComputeTerrainParamsHash(crown, kSeed);
    EXPECT_NE(crown_key, key);
    crown.crown_start = 0.7f;
    EXPECT_NE(World::ComputeTerrainParamsHash(crown, kSeed), crown_key);

    auto terraced = params;
    terraced.river_terrace_step_m = 6.0f;
    ASSERT_TRUE(terraced.rivers_enabled);
    const std::uint64_t terrace_key = World::ComputeTerrainParamsHash(terraced, kSeed);
    EXPECT_NE(terrace_key, key);
    terraced.river_terrace_riser = 0.5f;
    EXPECT_NE(World::ComputeTerrainParamsHash(terraced, kSeed), terrace_key);
    auto dry = terraced;
    dry.rivers_enabled = false; // no rivers, so nothing to step
    auto dry_off = params;
    dry_off.rivers_enabled = false;
    EXPECT_EQ(World::ComputeTerrainParamsHash(dry, kSeed),
              World::ComputeTerrainParamsHash(dry_off, kSeed));
}

TEST(TerrainLandforms, CrownsAndTerracesMatchAcrossScalarGridAndPositionBatch) {
    const auto loaded = Load(WithTerraces(WithCrown(Base(), 70, 0.5), 6));
    Generator world(nullptr, nullptr, loaded.params, kSeed);
    auto off_params = loaded.params;
    off_params.crown_height_m = 0.0f;
    off_params.river_terrace_step_m = 0.0f;
    Generator off(nullptr, nullptr, off_params, kSeed);
    const IVec3 coords(-1, 0, 2);
    Chunk chunk(coords);
    world.GenerateChunkData(chunk, 1);
    const auto base = coords * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
    const std::size_t count = chunk.heightmap_data.size();
    ASSERT_EQ(count, static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1));
    std::vector<float> xs(count), zs(count), batched(count);
    std::size_t idx = 0;
    for (int z = 0; z <= CHUNK_SIZE_Z; ++z) {
        for (int x = 0; x <= CHUNK_SIZE_X; ++x) {
            xs[idx] = static_cast<float>(base.x + x);
            zs[idx] = static_cast<float>(base.z + z);
            ++idx;
        }
    }
    world.ComputeShapedHeightsAtPositions(xs.data(), zs.data(), count, batched.data());
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t scalar =
            std::bit_cast<std::uint32_t>(world.GetTerrainHeightAt(xs[i], zs[i]));
        ASSERT_EQ(std::bit_cast<std::uint32_t>(chunk.heightmap_data[i]), scalar);
        ASSERT_EQ(std::bit_cast<std::uint32_t>(batched[i]), scalar);
    }

    // The single chunk above may not contain a crown or a river bed, so the bit
    // equivalence could be trivially satisfied with the abilities missing. Prove the
    // abilities actually execute in the scalar and batched paths (and stay bit-identical
    // there) over grids the crown and terrace tests already assert move ground: those
    // tests lift more than 20 columns and lower more than 20 columns respectively, so
    // an abilities-off generator must differ on at least 40 columns all together.
    std::size_t differing = 0;
    for (const auto& grid : {Grid(160, 25.0f), Grid(200, 12.0f)}) {
        std::vector<float> gx(grid.size()), gz(grid.size()), gb(grid.size());
        for (std::size_t i = 0; i < grid.size(); ++i) {
            gx[i] = grid[i].x;
            gz[i] = grid[i].z;
        }
        world.ComputeShapedHeightsAtPositions(gx.data(), gz.data(), grid.size(), gb.data());
        for (std::size_t i = 0; i < grid.size(); ++i) {
            const float scalar = world.GetTerrainHeightAt(gx[i], gz[i]);
            ASSERT_EQ(std::bit_cast<std::uint32_t>(gb[i]), std::bit_cast<std::uint32_t>(scalar));
            differing += off.GetTerrainHeightAt(gx[i], gz[i]) != scalar;
        }
    }
    EXPECT_GE(differing, 40u) << "crowns and terraces must change sampled columns";
}

} // namespace
