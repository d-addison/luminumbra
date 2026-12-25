#include "app/FrameAudioState.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "rendering/FarWorldWaterMesh.h"
#include "rendering/LiquidReport.h"

#include <filesystem>
#include <gtest/gtest.h>
#include <limits>
#include <sstream>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering::Liquid;
using Luminumbra::Rendering::FarWorldConstantWaterObservation;

Systems::TerrainGenParams SeaParams() {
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
    return params;
}

TEST(AtlasLiquid, DrainingSuppressesGeneratedBankAndRefillUsesLiveBed) {
    WorldSampler world(nullptr, nullptr, SeaParams(), 1337);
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
    EXPECT_EQ(cache.update(1, sample), 2u);
    EXPECT_NE(cache.current({0, 0}), nullptr);
    EXPECT_EQ(cache.current({1, 0}), nullptr);
    EXPECT_THROW(cache.survey(), std::invalid_argument);
    EXPECT_EQ(cache.update(1, sample), 0u);
    EXPECT_EQ(cache.update(2, sample), 1u);
    EXPECT_DOUBLE_EQ(Validate(cache.survey(), all), 14.);
    cache.invalidate({0, 0}, 1, 42);
    EXPECT_EQ(cache.update(2, sample), 0u);
    cache.invalidate({0, 0}, 1, 43);
    const auto edit = [&](Cell tile) {
        auto image = sample(tile);
        image[{0, 0}] = {Source::Resident, 43, -2100, 0};
        return image;
    };
    EXPECT_EQ(cache.update(2, edit), 1u);
    EXPECT_THROW(cache.survey(), std::invalid_argument);
    cache.invalidate({-1, 0}, 2, 43);
    EXPECT_EQ(cache.update(2, edit), 0u);
    EXPECT_EQ(cache.update(3, edit), 1u);
    all[{0, 0}] = {Source::Resident, 43, -2100, 0};
    EXPECT_NEAR(Validate(cache.survey(), all), 14.1, 1e-6);
}

TEST(AtlasLiquid, DeeperLakeTakesPrecedenceOnRiverCourse) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto preset =
        world::LoadTerrainPreset(root / "worlds/atlas/presets/mountains.json", root / "data");
    ASSERT_TRUE(preset.ok);
    WorldSampler mountains(nullptr, nullptr, preset.params, 1337);
    // A river course under a lake deeper than the river, one 8 m column west of a chunk corner.
    IVec3 corner(0);
    Column lake;
    const auto column_x = [&] {
        return static_cast<float>(corner.x * CHUNK_SIZE_X - 8);
    };
    const auto column_z = [&] {
        return static_cast<float>(corner.z * CHUNK_SIZE_Z);
    };
    for (int i = 0; i < 128 * 128; ++i) {
        corner = {i % 128 - 64, 0, i / 128 - 64};
        if (mountains.RiverInfluenceAt(column_x(), column_z()) <= 0)
            continue;
        lake = Observe(mountains, column_x(), column_z(), 1);
        if (lake.source == Source::Lake && lake.depth() > Millimetres(preset.params.river_depth))
            break;
    }
    const float x = column_x(), z = column_z();
    const glm::ivec2 at(static_cast<int>(x) / 8, static_cast<int>(z) / 8);
    const Cell here{at.x, at.y}, east{at.x + 1, at.y};
    ASSERT_GT(mountains.RiverInfluenceAt(x, z), 0);
    ASSERT_GT(lake.depth(), Millimetres(preset.params.river_depth));
    EXPECT_EQ(lake.source, Source::Lake);
    EXPECT_EQ(lake.flow, glm::vec2(0));
    EXPECT_EQ(lake.level, Millimetres(mountains.WaterLevelAt(x, z)));

    const auto crossing = std::make_shared<Chunk>(corner);
    crossing->current_water_resolution.store(2);
    crossing->water_bed_mm.assign(4, static_cast<std::int32_t>(lake.level + 100));
    crossing->water_depth_mm.assign(4, 0);
    crossing->has_water_sim.store(true);
    ASSERT_TRUE(mountains.adopt_streamed_chunk(crossing));
    const Grid grid{{here, lake}, {east, Observe(mountains, x + 8, z, 1)}};
    const auto body = Build(grid, 8);
    EXPECT_GT(Validate(body, grid), 0);
    const float y = static_cast<float>(lake.level) / 1000.f;
    EXPECT_TRUE(mountains.IsUnderwater({x, y - .2f, z}));
    EXPECT_FALSE(mountains.IsUnderwater({x + 8, y - .2f, z}));
    EXPECT_TRUE(body.immersed(here, lake.level - 200));
    EXPECT_FALSE(body.immersed(east, lake.level - 200));
    const auto bank = body.nearest_bank({x + 8, y + 1, z}, 14);
    ASSERT_TRUE(bank.has_value());
    if (!bank) {
        return;
    }
    EXPECT_EQ(bank->x, x + 4);
    EXPECT_EQ(bank->z, z);
    EXPECT_NEAR(bank->y, y, .001);
    unsigned visible = 0;
    body.exposed([&](const Face& face, const Column&) {
        ++visible;
        EXPECT_EQ(face.role, Role::Surface);
        for (const auto vertex : face.loop)
            EXPECT_LE(body.position(vertex).x, bank->x);
    });
    EXPECT_EQ(visible, 1u);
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
        // Lakes stand apart, so sample around a column inside one.
        glm::ivec2 centre(0);
        if (!river) {
            for (int i = 0; i < 64 * 64; ++i) {
                centre = {i % 64 * 12, i / 64 * 12};
                if (Observe(generator,
                            static_cast<float>(centre.x * 4),
                            static_cast<float>(centre.y * 4),
                            1)
                        .depth() > 0)
                    break;
            }
        }
        Grid samples;
        unsigned flowing = 0;
        for (int x = centre.x - 6; x < centre.x + 6; ++x)
            for (int z = centre.y - 4; z < centre.y + 4; ++z) {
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

TEST(AtlasLiquid, EachSourceClosesWithTwoOppositeUsesAndPositiveSignedVolume) {
    const auto sources = std::to_array<Column>({
        {Source::Sea, 10, -3000, 0},
        {Source::Lake, 11, 1200, 1800},
        {Source::River, 12, 200, 700, {0, -1}},
        {Source::Resident, 13, -2100, -1500, {.1f, 0}},
    });
    for (const auto& column : sources) {
        SCOPED_TRACE(static_cast<int>(column.source));
        const Grid grid{{{-1, 0}, column}, {{0, 0}, column}};
        const auto body = Build(grid, 2);
        ASSERT_EQ(body.faces.size(), 10u);
        EXPECT_NEAR(Validate(body, grid), static_cast<double>(column.depth()) * .008, 1e-9);
        std::map<std::pair<Vertex, Vertex>, int> directed;
        for (const auto& face : body.faces) {
            ASSERT_EQ(face.loop.size(), 4u);
            auto last = face.loop.back();
            for (const auto& vertex : face.loop) {
                ++directed[{last, vertex}];
                last = vertex;
            }
        }
        ASSERT_EQ(directed.size(), 40u);
        for (const auto& [edge, count] : directed) {
            EXPECT_EQ(count, 1);
            EXPECT_EQ(directed.at({edge.second, edge.first}), 1);
        }
        auto inverted = body;
        for (auto& face : inverted.faces)
            std::ranges::reverse(face.loop);
        EXPECT_THROW(Validate(inverted, grid), std::invalid_argument);
    }
}

TEST(AtlasLiquid, RejectsLostCapAndOpposingLevelErrorsEvenWhenTotalVolumeMatches) {
    const Column lake{Source::Lake, 7, 1000, 2000};
    const Grid grid{{{-2, 0}, lake}, {{2, 0}, lake}};
    const auto body = Build(grid, 2);
    const auto volumes = Audit(body, grid);
    ASSERT_EQ(volumes.cubic_metres.size(), 2u);
    EXPECT_DOUBLE_EQ(volumes.cubic_metres.at({-2, 0}), 4.);
    EXPECT_DOUBLE_EQ(volumes.cubic_metres.at({2, 0}), 4.);
    auto missing = body;
    ASSERT_EQ(missing.faces.back().role, Role::Cap);
    missing.faces.pop_back();
    try {
        Validate(missing, grid);
        FAIL() << "accepted an open cap";
    } catch (const std::invalid_argument& error) {
        EXPECT_TRUE(std::string(error.what()).starts_with("open liquid edge at"));
    }

    for (const int sign : {-1, 1}) {
        auto shifted = grid;
        shifted.at({-2, 0}).level += sign;
        EXPECT_GT(Validate(Build(shifted, 2), grid), 0);
        shifted.at({-2, 0}).level += sign;
        EXPECT_THROW(Validate(Build(shifted, 2), grid), std::invalid_argument);
    }
    auto warped = body;
    for (auto& face : warped.faces)
        for (auto& vertex : face.loop)
            if (vertex.y == lake.level)
                vertex.y += face.owner.x;
    EXPECT_THROW(Validate(warped, grid), std::invalid_argument);
}

TEST(AtlasLiquid, SlowReversedCurrentAndInvalidReferenceAreRejected) {
    const Grid grid{{{1, -1}, {Source::River, 1, 0, 1000, {0, 1e-7f}}}};
    auto body = Build(grid, 1);
    EXPECT_DOUBLE_EQ(Validate(body, grid), 1.);
    auto invalid = grid;
    invalid.begin()->second.flow.y = std::numeric_limits<float>::quiet_NaN();
    EXPECT_THROW(Validate(body, invalid), std::invalid_argument);
    EXPECT_THROW(Build(invalid, 1), std::invalid_argument);
    body.columns.begin()->second.flow.y *= -1;
    try {
        Validate(body, grid);
        FAIL() << "accepted a reversed slow current";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "liquid flow at 1,-1");
    }
}

TEST(AtlasLiquid, RoofedAirBelowGeneratedSeaStaysDry) {
    auto params = SeaParams();
    params.caves_enabled = true;
    params.cave_threshold = -1;
    WorldSampler world(nullptr, nullptr, params, 1337);
    const float bed = world.GetTerrainHeightAt(-8, 0);
    ASSERT_LT(bed, -1);
    const Vec3 cave{-8, bed - 32, 0};
    ASSERT_GT(world.get_density_at_from_precalculated(cave, bed), 0);
    ASSERT_LT(world.get_density_at_from_precalculated({-8, bed - 5, 0}, bed), 0);
    const auto sea = Observe(world, -8, 0, 1);
    ASSERT_EQ(sea.source, Source::Sea);
    const Grid grid{{{-1, 0}, sea}, {{0, 0}, {Source::Resident, 1, 500, 500}}};
    const auto body = Build(grid, 8);
    ASSERT_GT(Validate(body, grid), 0);
    EXPECT_FALSE(world.IsUnderwater(cave));
    EXPECT_FALSE(body.immersed({-1, 0}, Millimetres(cave.y)));
    EXPECT_TRUE(world.IsUnderwater({-8, -1, 0}));
    const float invalid = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(world.IsUnderwater({invalid, -1, 0}));
    EXPECT_THROW(Observe(world, invalid, 0, 1), std::invalid_argument);
    EXPECT_TRUE(body.immersed({-1, 0}, -1000));
    EXPECT_FALSE(body.immersed({-1, 0}, sea.level));
    EXPECT_FALSE(body.nearest_bank(cave, 14).has_value());
    EXPECT_EQ(body.nearest_bank({-8, 1, 0}, 14), glm::vec3(-4, 0, 0));
}

TEST(AtlasLiquid, DeepResidentGridAndDrainedOwnerAgreeForImmersionAndWetFootsteps) {
    using Client::App::FrameAudioState;
    WorldSampler world(nullptr, nullptr, SeaParams(), 1337);
    const auto makeGrid = [](int y, int depth) {
        auto chunk = std::make_shared<Chunk>(IVec3(-1, y, -1));
        chunk->current_water_resolution.store(2);
        chunk->water_bed_mm.assign(4, -40000);
        chunk->water_depth_mm.assign(4, depth);
        chunk->water_flow_data.assign(4, Vec2(.25f, -.5f));
        chunk->has_water_sim.store(true);
        return chunk;
    };
    const auto lower = makeGrid(-3, 2000);
    ASSERT_TRUE(world.adopt_streamed_chunk(lower));
    const Vec3 point{-1, -39, -1};
    const auto pool = Observe(world, point.x, point.z, 7);
    ASSERT_EQ(pool.source, Source::Resident);
    EXPECT_EQ(pool.level, -38000);
    EXPECT_EQ(pool.flow, Vec2(.25f, -.5f));
    EXPECT_TRUE(world.IsUnderwater(point));
    EXPECT_TRUE(pool.immersed(-39000));

    const auto owner = makeGrid(0, 0);
    ASSERT_TRUE(world.adopt_streamed_chunk(owner));
    EXPECT_FALSE(world.IsUnderwater(point));
    EXPECT_EQ(Observe(world, -1, -1, 7).depth(), 0);
    const auto dry = world.ResidentWaterAt(-1, -1);
    ASSERT_TRUE(dry.has_value());
    if (!dry) {
        return;
    }
    EXPECT_STREQ(FrameAudioState::FootstepEvent(MaterialType::Soil, dry->wet()), "footstep_soil");
    owner->water_depth_mm.back() = 25;
    const auto film = world.ResidentWaterAt(-1, -1);
    ASSERT_TRUE(film.has_value());
    if (!film) {
        return;
    }
    EXPECT_STREQ(FrameAudioState::FootstepEvent(MaterialType::Soil, film->wet()), "footstep_water");
    EXPECT_FALSE(world.IsUnderwater({-1, -40, -1}));
    EXPECT_FALSE(Observe(world, -1, -1, 7).immersed(-40000));
    EXPECT_EQ(owner->water_revision(), 0u);
    EXPECT_FALSE(owner->is_water_state_dirty());
    EXPECT_EQ(lower->water_depth_mm.back(), 2000);
}

TEST(AtlasLiquid, SignedReportUsesLiveDepthAndAssignsEachBoundaryOnce) {
    WorldSampler world(nullptr, nullptr, SeaParams(), 1337);
    const auto owner = std::make_shared<Chunk>(IVec3(-1, 0, 0));
    owner->current_water_resolution.store(4);
    owner->water_bed_mm.assign(16, -2000);
    owner->water_depth_mm.assign(16, 0);
    owner->water_depth_mm.at(1) = 1000;
    owner->water_depth_mm.at(2) = 500;
    owner->water_flow_data.assign(16, Vec2(0));
    owner->water_flow_data.at(1) = Vec2(.25f, 0);
    owner->has_water_sim.store(true);
    owner->mark_water_state_dirty();
    ASSERT_TRUE(world.adopt_streamed_chunk(owner));
    const Grid expected{{{-3, 0}, {Source::Resident, 5, -2000, -1000, {.25f, 0}, 1}},
                        {{-2, 0}, {Source::Resident, 5, -2000, -1500, {}, 1}},
                        {{-1, 0}, {Source::Resident, 5, -2000, -2000, {}, 1}}};
    Grid samples;
    for (int x : {-1, -2, -3})
        samples.emplace(Cell{x, 0}, Observe(world, static_cast<float>(x * 4), 0, 5));
    const auto body = Build(samples, 4);
    std::ostringstream output;
    WriteReport(output, "pool", 1337, body, expected);
    std::istringstream rows(output.str());
    std::string line;
    std::size_t count = 0, steps = 0, caps = 0;
    while (std::getline(rows, line)) {
        const auto row = nlohmann::json::parse(line);
        EXPECT_EQ(row.at("schema"), "luminumbra.liquid_body.v1");
        EXPECT_EQ(row.at("source"), "resident");
        EXPECT_EQ(row.at("water_revision"), 1);
        EXPECT_EQ(row.at("sound_id"), "ambient_stream");
        EXPECT_EQ(row.at("level_error_mm"), 0);
        const int x = static_cast<int>(count) - 3;
        EXPECT_EQ(row.at("x_m"), x * 4);
        EXPECT_EQ(row.at("z_m"), 0);
        EXPECT_EQ(row.at("level_mm"), expected.at({x, 0}).level);
        if (x == -1) {
            EXPECT_TRUE(row.at("component").is_null());
            EXPECT_TRUE(row.at("owned_boundaries").empty());
            EXPECT_EQ(row.at("component_volume_m3"), 0);
        } else {
            EXPECT_EQ(row.at("component"), nlohmann::json::array({-3, 0}));
            EXPECT_EQ(row.at("component_volume_m3"), 24);
        }
        for (const auto& edge : row.at("owned_boundaries")) {
            if (edge.at("role") == "step") {
                EXPECT_EQ(edge.at("side"), "+x");
                EXPECT_EQ(edge.at("high_mm"), expected.at({x, 0}).level);
                EXPECT_EQ(edge.at("low_mm"), expected.at({x + 1, 0}).level);
                ++steps;
            } else if (edge.at("role") == "cap") {
                ++caps;
            }
        }
        ++count;
    }
    EXPECT_EQ(count, 3u);
    EXPECT_EQ(steps, 2u);
    EXPECT_EQ(caps, 5u);
    auto stale = expected;
    ++stale.at({-2, 0}).water_revision;
    EXPECT_THROW(WriteReport(output, "pool", 1337, body, stale), std::invalid_argument);
}

TEST(AtlasLiquid, RepeatedInvalidationCannotSpendTheNextFramesBudget) {
    TileCache cache(1);
    std::vector<Cell> sampled;
    const auto sample = [&](Cell tile) {
        sampled.push_back(tile);
        return Grid{{tile, {Source::Sea, 1, -1000, 0}}};
    };
    for (int x : {1, -1, 0, 2, -2}) {
        cache.invalidate({x, 0}, 1, 1);
        cache.invalidate({x, 0}, 1, 2);
    }
    EXPECT_EQ(cache.update(0, sample), 2u);
    EXPECT_EQ(cache.update(0, sample), 0u);
    EXPECT_EQ(sampled.size(), 2u);
    EXPECT_EQ(cache.update(1, sample), 2u);
    EXPECT_THROW(cache.update(0, sample), std::invalid_argument);
    EXPECT_EQ(cache.update(1, sample), 0u);
    EXPECT_EQ(cache.update(2, sample), 1u);
    EXPECT_EQ(sampled, (std::vector<Cell>{{-2, 0}, {-1, 0}, {0, 0}, {1, 0}, {2, 0}}));
    const auto body = cache.survey();
    EXPECT_EQ(body.faces.size(), 22u);
    EXPECT_DOUBLE_EQ(Validate(body, body.columns), 5);
    cache.invalidate({0, 0}, 2, 2);
    EXPECT_EQ(cache.current({0, 0}), nullptr);
    cache.invalidate({0, 0}, 1, 2);
    EXPECT_NE(cache.current({0, 0}), nullptr);
    EXPECT_EQ(cache.update(3, sample), 0u);
}

TEST(AtlasLiquid, DiscardsSupersededEditsAndRejectsStaleSeamIdentity) {
    TileCache cache(2);
    const Cell left{-1, 0}, right{0, 0};
    cache.invalidate(left, 1, 1);
    cache.invalidate(right, 1, 1);
    const auto sample = [](Cell tile, std::uint32_t revision) {
        const Column water{Source::Resident, 1, -500, 0, Vec2(0), revision};
        return Grid{{tile, water}, {Add(tile, {1, 0}), water}};
    };
    const auto changing = [&](Cell tile) {
        if (tile == right)
            cache.invalidate(right, 1, 2);
        return sample(tile, 1);
    };
    EXPECT_EQ(cache.update(5, changing), 2u);
    EXPECT_NE(cache.current(left), nullptr);
    EXPECT_EQ(cache.current(right), nullptr);
    const auto latest = [&](Cell tile) {
        return sample(tile, 2);
    };
    EXPECT_EQ(cache.update(5, latest), 0u);
    EXPECT_EQ(cache.update(6, latest), 1u);
    EXPECT_THROW(cache.survey(), std::invalid_argument);
    cache.invalidate(left, 1, 2);
    EXPECT_EQ(cache.update(6, latest), 1u);
    const auto body = cache.survey();
    EXPECT_EQ(body.columns.size(), 3u);
    EXPECT_DOUBLE_EQ(Validate(body, body.columns), 6);
}
} // namespace
