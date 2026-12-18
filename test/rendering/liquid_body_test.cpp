#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "rendering/FarWorldWaterMesh.h"
#include "rendering/LiquidBody.h"
#include <filesystem>
#include <gtest/gtest.h>
namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering::Liquid;
TEST(AtlasLiquid, DrainingSuppressesGeneratedBankAndRefillUsesLiveBed) {
    Systems::TerrainGenParams params;
    params.hydro_enabled = false;
    params.biomes_enabled = false;
    params.height_offset = -10;
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.island_mask_enabled = false;
    params.cliffs_enabled = false;
    params.rivers_enabled = false;
    params.lakes_enabled = false;
    params.surface_breaks_enabled = false;
    WorldSampler world(nullptr, nullptr, params, 1337);
    const auto initial = Observe(world, -.5f, 1, 1);
    ASSERT_GT(initial.depth(), 400);
    EXPECT_FALSE(initial.immersed(initial.bed - 1000));
    auto owner = std::make_shared<Chunk>(IVec3(-1, 0, 0));
    owner->has_water_sim.store(true);
    owner->current_water_resolution.store(4);
    owner->water_depth_mm.assign(16, 0);
    owner->water_bed_mm.assign(16, -5000);
    ASSERT_TRUE(world.adopt_streamed_chunk(owner));
    const auto drained = Observe(world, -.5f, 1, 1);
    EXPECT_EQ(drained.depth(), 0) << "drained cell still drives ambient_stream";
    owner->water_depth_mm[3] = 2300;
    const auto refill = Observe(world, -.5f, 1, 1);
    EXPECT_EQ(refill.level, -2700);
    EXPECT_EQ(refill.bed, -5000);
    EXPECT_TRUE(refill.immersed(-4000));
    EXPECT_FALSE(refill.immersed(-6000));
    EXPECT_FALSE(refill.immersed(-2699));
    EXPECT_EQ(refill.immersed(-6000), world.IsUnderwater({-.5f, -6, 1}));
    std::shared_ptr<const Body> tile;
    const glm::vec3 ear{-8, 1, 0};
    EXPECT_TRUE(Listen(world, ear, tile).has_value());
    const auto cached = tile;
    EXPECT_TRUE(Listen(world, ear, tile).has_value());
    EXPECT_EQ(tile, cached);
    owner->water_depth_mm.assign(16, 2300);
    EXPECT_FALSE(Listen(world, ear, tile).has_value());
    EXPECT_NE(tile, cached);
    owner->water_depth_mm.assign(16, 0);
    EXPECT_TRUE(Listen(world, ear, tile).has_value());
}
using namespace Luminumbra::Rendering;
TEST(AtlasLiquid, SignedSeamCapsOppositeEdgesAndSourceErrors) {
    const Column sea{Source::Sea, 1, -2500, 0};
    const Column lake{Source::Lake, 2, -900, 400};
    const Column river{Source::River, 3, -1500, 100, {1, 0}};
    const Column pool{Source::Resident, 4, -1000, 50};
    const Column dry{Source::Resident, 5, 1500, 1500};
    const Grid reference{
        {{-1, 0}, sea}, {{0, 0}, lake}, {{0, 1}, river}, {{1, 1}, pool}, {{1, 0}, dry}};
    const auto body = Build(reference, 1);
    EXPECT_NEAR(Validate(body, reference), 6.45, 1e-6);
    EXPECT_EQ(body.component.at({1, 1}), (Cell{-1, 0}));
    EXPECT_EQ(body.banks.size(), 2u);
    std::size_t tops = 0;
    body.exposed([&](const Face& face, const Column& col) {
        EXPECT_TRUE(face.role == Role::Surface || face.role == Role::Step);
        if (face.role == Role::Surface)
            ++tops;
        EXPECT_GT(col.depth(), 0);
    });
    EXPECT_EQ(tops, 4u);
    auto missing = body;
    missing.faces.pop_back();
    EXPECT_THROW(Validate(missing, reference), std::invalid_argument);
    auto reverse = body;
    reverse.columns.at({0, 1}).flow.x = -1;
    EXPECT_THROW(Validate(reverse, reference), std::invalid_argument);
    auto offset = reference;
    ++offset.at({0, 1}).level;
    EXPECT_GT(Validate(body, offset), 0);
    ++offset.at({0, 1}).level;
    EXPECT_THROW(Validate(body, offset), std::invalid_argument);
    auto flipped = body;
    std::ranges::reverse(flipped.faces.front().loop);
    EXPECT_THROW(Validate(flipped, reference), std::invalid_argument);
}
TEST(AtlasLiquid, TwoTilesPerFrameAcrossFarAndEditedBoundary) {
    TileCache cache(1);
    FarWorldConstantWaterObservation far(42, true, 0);
    Grid all;
    const auto sample = [&](Cell tile) {
        Grid image;
        for (int x = tile.x * 2; x <= tile.x * 2 + 2; ++x) {
            const auto frozen = far.WaterSample(x, 0);
            if (!frozen.has_value())
                throw std::logic_error("missing far sample");
            const Column near{Source::Sea, 42, -2000, 0};
            const Column remote{
                Source::Sea, far.content_identity(), -2000, Millimetres(frozen->surface_height)};
            image[{x, 0}] = tile.x < 0 ? near : remote;
            all[{x, 0}] = image.at({x, 0});
        }
        return image;
    };
    for (int i : {1, -1, 0})
        cache.invalidate({i, 0}, 1, 42);
    EXPECT_EQ(cache.update(sample), 2u);
    EXPECT_NE(cache.current({0, 0}), nullptr);
    EXPECT_EQ(cache.current({1, 0}), nullptr);
    EXPECT_THROW(cache.survey(), std::invalid_argument);
    EXPECT_EQ(cache.update(sample), 1u);
    EXPECT_DOUBLE_EQ(Validate(cache.survey(), all), 14.);
    cache.invalidate({0, 0}, 1, 42);
    EXPECT_EQ(cache.update(sample), 0u);
    cache.invalidate({0, 0}, 1, 43);
    const auto edit = [&](Cell tile) {
        auto image = sample(tile);
        image[{0, 0}] = {Source::Resident, 43, -2100, 0};
        return image;
    };
    EXPECT_EQ(cache.update(edit), 1u);
    EXPECT_THROW(cache.survey(), std::invalid_argument);
    cache.invalidate({-1, 0}, 2, 43);
    EXPECT_EQ(cache.update(edit), 1u);
    all[{0, 0}] = {Source::Resident, 43, -2100, 0};
    EXPECT_NEAR(Validate(cache.survey(), all), 14.1, 1e-6);
}
TEST(AtlasLiquid, DeeperLakeTakesPrecedenceOnRiverCourse) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto preset =
        world::LoadTerrainPreset(root / "worlds/atlas/presets/mountains.json", root / "data");
    ASSERT_TRUE(preset.ok);
    WorldSampler mountains(nullptr, nullptr, preset.params, 1337);
    const auto lake = Observe(mountains, 328, 128, 1);
    ASSERT_GT(mountains.RiverInfluenceAt(328, 128), 0);
    ASSERT_GT(lake.depth(), Millimetres(preset.params.river_depth));
    EXPECT_EQ(lake.source, Source::Lake);
    EXPECT_EQ(lake.flow, glm::vec2(0));
    EXPECT_EQ(lake.level, Millimetres(mountains.WaterLevelAt(328, 128)));
}
TEST(AtlasLiquid, GeneratedLakeAndChannelMatchSource) {
    for (const bool river : {false, true}) {
        Systems::TerrainGenParams p;
        p.hydro_enabled = false;
        p.biomes_enabled = false;
        p.height_offset = 40;
        p.continental_spline = {{-1, 0}, {1, 0}};
        p.base_amplitude = 0;
        p.peaks_amplitude = 0;
        p.island_mask_enabled = false;
        p.surface_breaks_enabled = false;
        p.cliffs_enabled = false;
        p.lakes_enabled = !river;
        p.lake_threshold = -1;
        p.lake_max_carve = 12;
        p.rivers_enabled = river;
        p.river_max_carve = 12;
        p.river_pv_min = -1;
        p.river_pv_max = 1;
        WorldSampler generator(nullptr, nullptr, p, 424242);
        Grid samples;
        unsigned flowing = 0;
        for (int x = -6; x < 6; ++x)
            for (int z = -4; z < 4; ++z) {
                const float wx = static_cast<float>(x) * 4, wz = static_cast<float>(z) * 4;
                const auto col = Observe(generator, wx, wz, 1);
                if (col.depth() == 0)
                    continue;
                EXPECT_EQ(col.source, river ? Source::River : Source::Lake);
                EXPECT_NEAR(
                    static_cast<double>(col.level) * .001, generator.WaterLevelAt(wx, wz), .001);
                if (glm::length(col.flow) > 0) {
                    const auto downhill = glm::vec2(generator.GetTerrainHeightAt(wx - 1, wz) -
                                                        generator.GetTerrainHeightAt(wx + 1, wz),
                                                    generator.GetTerrainHeightAt(wx, wz - 1) -
                                                        generator.GetTerrainHeightAt(wx, wz + 1));
                    EXPECT_GT(glm::dot(col.flow, downhill), 0);
                    ++flowing;
                }
                samples[{x, z}] = col;
            }
        ASSERT_FALSE(samples.empty());
        if (river) {
            EXPECT_GT(flowing, 0u);
        }
        EXPECT_GT(Validate(Build(samples, 4), samples), 0);
    }
}
TEST(AtlasLiquid, BankHalfwayBetweenCellCentresAndExposedDrain) {
    const Column wet{Source::Resident, 1, -1500, 0};
    const Column dry{Source::Resident, 1, -500, -500};
    const Grid grid{{{-1, 0}, wet}, {{0, 0}, dry}};
    const auto body = Build(grid, 4);
    ASSERT_EQ(body.banks.size(), 1u);
    EXPECT_EQ(body.banks.front(), glm::vec3(-2, 0, 0));
    EXPECT_FALSE(body.nearest_bank({-2, -30, 0}, 14).has_value());
    EXPECT_EQ(body.nearest_bank({-2, 1, 0}, 14), body.banks.front());
    unsigned steps = 0;
    body.exposed([&](const Face& face, const Column&) {
        if (face.role == Role::Step) {
            ++steps;
            for (const auto& vertex : face.loop)
                EXPECT_GE(vertex.y, -500);
        }
    });
    EXPECT_EQ(steps, 1u);
    EXPECT_DOUBLE_EQ(Validate(body, grid), 24);
}
TEST(AtlasLiquid, LevelTouchAlongOneEdgeInsideConnectedLoop) {
    const Column upper{Source::Resident, 1, 0, 1000}, lower{Source::Resident, 1, -1000, 0},
        full{Source::Resident, 1, -1000, 1000};
    const Grid grid{{{0, 0}, upper}, {{1, 0}, lower}, {{0, 1}, full}, {{1, 1}, full}};
    EXPECT_DOUBLE_EQ(Validate(Build(grid, 1), grid), 6);
}
} // namespace
