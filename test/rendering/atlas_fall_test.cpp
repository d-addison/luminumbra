#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "rendering/FallProfile.h"
#include "rendering/WaterfallDetect.h"
#include <algorithm>
#include <filesystem>
#include <gtest/gtest.h>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
TEST(AtlasFall, MountainsDefaultLattice) {
    const auto preset = world::LoadTerrainPreset(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                                 "worlds/atlas/presets/mountains.json");
    ASSERT_TRUE(preset.ok);
    constexpr int seed = 424242;
    const Systems::SHIELD_WorldSystem mountains(nullptr, nullptr, preset.params, seed);
    World::WaterfallSurveyStats stats;
    auto sites = DetectWaterfalls(mountains, {}, &stats);
    ASSERT_FALSE(sites.empty());
    EXPECT_EQ(stats.lattice.side, 385);
    EXPECT_EQ(stats.lattice.half, 768);
    EXPECT_EQ(stats.lattice.step, 4);
    EXPECT_EQ(stats.river_samples, 385 * 385);
    EXPECT_EQ(stats.lake_samples, 385 * 385);
    const auto tallest = std::ranges::max_element(sites, {}, &WaterfallSite::drop_height);
    // Before lakes kept below their banks (#2959): 5188758670992938943, 32 outlets, 99 sites and
    // 10.77 m for the tallest.
    constexpr auto digest = 9656340967789602840ULL;
    EXPECT_EQ(HashWaterfallSites(sites), digest);
    auto removed = sites;
    removed.pop_back();
    EXPECT_NE(HashWaterfallSites(removed), digest);
    EXPECT_EQ(std::ranges::count(sites, true, &WaterfallSite::lake_outlet), 21);
    EXPECT_EQ(sites.size(), 91u);
    EXPECT_EQ(std::lround(tallest->drop_height * 100), 831);
    EXPECT_TRUE(std::ranges::any_of(sites, &WaterfallSite::lake_outlet));
    EXPECT_FALSE(std::ranges::all_of(sites, &WaterfallSite::lake_outlet));
    std::vector<float> factors;
    for (const auto& site : sites)
        factors.push_back(LiveWaterFactorAt(mountains, site));
    const auto frame = Falls::Select(sites, factors, tallest->crest);
    EXPECT_EQ(frame.count, 32u);
    EXPECT_TRUE(Falls::Synchronized(
        frame, sites, factors, tallest->crest, Falls::Nearest(sites, factors, tallest->crest)));
    EXPECT_LE(std::ranges::count_if(factors, [](float f) { return f >= .02f; }), 32);
    auto dry = preset.params;
    dry.rivers_enabled = dry.lakes_enabled = false;
    const Systems::SHIELD_WorldSystem desert(nullptr, nullptr, dry, seed);
    EXPECT_TRUE(DetectWaterfalls(desert).empty());
}
TEST(AtlasFall, OneLiveFactorAcrossDamReopenAndExcavation) {
    Systems::TerrainGenParams params;
    params.biomes_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 424242);
    const float h = world.GetTerrainHeightAt(.5f, .5f);
    WaterfallSite site;
    site.crest = {.5f, h + .5f, .5f};
    site.foot = {.5f, h - 4.5f, 3.5f};
    site.drop_height = 5;
    site.run_length = 3;
    site.flow_dir = {0, 1};
    site.width = 4;
    site.terrain_anchors = {{glm::vec3(.5f, 1, .5f), glm::vec3(.5f, 1, 3.5f)}};
    site.terrain_anchors_known = 1;
    const std::vector<WaterfallSite> sites{site};
    const auto digest = HashWaterfallSites(sites);
    auto owner = std::make_shared<Chunk>(IVec3(0));
    owner->current_water_resolution.store(4);
    owner->has_water_sim.store(true);
    owner->water_bed_mm.assign(16, static_cast<int>(std::lround(h * 1000)));
    owner->water_sim_terrain_height.assign(16, h);
    owner->water_flow_data.assign(16, glm::vec2(0));
    owner->water_depth_mm.assign(16, 500);
    owner->water_level_data.assign(16, h + .5f);
    ASSERT_TRUE(world.adopt_streamed_chunk(owner));
    ASSERT_TRUE(world.debug_water_grid_at(site.crest.x, site.crest.z));
    const auto check = [&](float expected) {
        std::array live{LiveWaterFactorAt(world, site)};
        const auto frame = Falls::Select(sites, live, site.crest);
        const auto roar = Falls::Nearest(sites, live, site.crest);
        EXPECT_EQ(frame.count, expected > 0 ? 1u : 0u);
        EXPECT_EQ(live.front(), expected);
        EXPECT_EQ(roar.live_factor, expected);
        EXPECT_TRUE(Falls::Synchronized(frame, sites, live, site.crest, roar));
        EXPECT_FALSE(
            Falls::Synchronized(frame, sites, live, site.crest, {&sites[0], 1 - expected}));
        EXPECT_EQ(HashWaterfallSites(sites), digest);
    };
    check(1);
    owner->water_depth_mm[0] = 0;
    owner->water_level_data[0] = h;
    check(0);
    owner->water_depth_mm[0] = 500;
    owner->water_level_data[0] = h + .5f;
    check(1);
    constexpr std::size_t side = CHUNK_SIZE_X + 1;
    owner->sdf_data.assign(side * side * side, 1.f);
    owner->mark_sdf_loaded_or_edited();
    check(0);
}
TEST(AtlasFall, CanonicalTiesAndResolvedTranslucentProfiles) {
    std::vector<WaterfallSite> sites(34);
    for (std::size_t i = 0; i < sites.size(); ++i)
        sites[i].crest.x = static_cast<float>(i) - 16.5f;
    for (int order = 0; order < 2; ++order) {
        std::vector<float> live(sites.size(), 1.f);
        auto frame = Falls::Select(sites, live, {});
        EXPECT_EQ(frame.count, 32u);
        EXPECT_EQ(sites[frame.selected[0].index].crest.x, -.5f);
        std::ranges::reverse(sites);
    }
    using nlohmann::json;
    json row = {{"schema", "luminumbra.fall.v1"},
                {"sheet", "veil"},
                {"foam", "fizz"},
                {"splash", "mist"},
                {"roar", "falls"},
                {"max_pool_opacity", .8}};
    const json spray = {{"schema", "luminumbra.particle_emitter.v1"},
                        {"name", "mist"},
                        {"blend", "alpha"},
                        {"impact_splash", false}};
    const json bank = {{"bank_id", "sfx_main"},
                       {"events", {{"falls", {{"is_3d", true}, {"files", {"fixture.wav"}}}}}}};
    const auto admit = [&] {
        return Falls::Admit(row, {"veil", "fizz"}, spray, bank);
    };
    EXPECT_EQ(admit().foam, "fizz");
    row["max_pool_opacity"] = 1;
    EXPECT_THROW(admit(), std::invalid_argument);
    row["max_pool_opacity"] = .8;
    row.erase("foam");
    EXPECT_THROW(admit(), std::invalid_argument);
}
} // namespace
