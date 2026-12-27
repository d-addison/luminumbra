#include "foliage_rebuild_fixture.h"
#include "pass_resource_probe.h"
#include "rhi_program_probe.h"

#include "../fixtures/TerrainFixtureParams.h"
#include "../support/UniqueTempPath.h"
#include "atlas_fixture.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/world/BiomeTable.h"
#include "luminumbra_common/world/Ecotope.h"
#include "luminumbra_common/world/MarchingCubes.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "rendering/Camera.h"
#include "rendering/FoliageGroundWork.h"
#include "rendering/FoliageSurface.h"
#include "rendering/LandmarkVolumes.h"
#include "rendering/LocalPrecipitation.h"
#include "rendering/RenderContext.h"
#include "rendering/Shader.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>

namespace FoliageTest {
namespace {
using Record = FoliagePass::InstanceRecord;
using Column = FoliagePass::ChunkScatter;
const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
const auto palette = root / "data/common/foliage/scatter_set.json";

TEST(GroundCoverTable, SeasonRampsPackOnlyOptedInCardsAndRejectInvalidKeys) {
    using namespace Luminumbra::Rendering;
    using Json = nlohmann::json;
    auto doc = Json::parse(std::ifstream(palette));
    auto& cards = doc.at("archetypes");
    cards.erase(cards.begin() + 2, cards.end());
    cards.front()["season_ramp"] = {{1, 1, 1}, {1, 1, 1}, {3, .75, .25}, {1, 1, 1}};
    const auto cover = GroundCover::Compile(doc, nullptr, 0, {});
    ASSERT_EQ(cover.cards.size(), 2u);
    EXPECT_EQ(cover.cards.front().rampIndex, 1.f);
    EXPECT_EQ(cover.cards.back().rampIndex, 0.f);
    EXPECT_FALSE(cover.cards.back().seasonRamp);
    EXPECT_EQ(cover.packedRamps,
              (std::vector<std::uint32_t>{0x40c04040u, 0x40304040u, 0x40104040u}));
    auto& keys = cards.front()["season_ramp"];
    for (const Json& bad :
         {Json{1, 1}, Json{1, 1, 1, 1}, Json{1, -1, 1}, Json{4, 0, 0}, Json{"1", 1, 1}}) {
        keys.front() = bad;
        EXPECT_THROW(GroundCover::Compile(doc, nullptr, 0, {}), std::invalid_argument);
    }
    keys.erase(keys.begin());
    EXPECT_THROW(GroundCover::Compile(doc, nullptr, 0, {}), std::invalid_argument);
}

TEST(LocalPrecipitationTest, SlopesStayNeutralAndOverlappingCrownsFollowWorldCoordinates) {
    using Luminumbra::Rendering::LocalPrecipitation;
    const auto slope = [](float x, float z) {
        return .25f * x - .5f * z;
    };
    LocalPrecipitation first;
    first.Terrain({0, 0}, slope);
    EXPECT_EQ(first.catchment, glm::mat4(0));
    first.Shelter({1.5f, -10, 1.5f}, 2);
    EXPECT_EQ(first.catchment, glm::mat4(0));
    first.Shelter({1.5f, 5, 1.5f}, 2);
    first.Shelter({1.5f, 5, 1.5f}, 1);
    EXPECT_FLOAT_EQ(first.catchment[2][2], -.85f);
    EXPECT_EQ(first.catchment[0][0], 0.f);

    LocalPrecipitation moved;
    moved.Terrain({3, -3}, slope);
    moved.Shelter({1.5f, 5, 1.5f}, 1);
    moved.Shelter({1.5f, 5, 1.5f}, 2);
    for (int row = 0; row < 3; ++row)
        for (int col = 1; col < 4; ++col)
            EXPECT_EQ(first.catchment[row][col], moved.catchment[row + 1][col - 1]);
}

TEST(SpeciesPlacement, FixedSeedsChooseEveryPartUniformlyAndRepeatByteForByte) {
    using namespace Luminumbra::Rendering;
    const auto atlas = Luminumbra::World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    ASSERT_TRUE(atlas.ok());
    auto doc = nlohmann::json::parse(std::ifstream(palette));
    auto& cards = doc["cover"]["profiles"]["fern"]["variants"];
    const auto prototype = cards.at(0);
    constexpr std::size_t samples = 60000;
    // Six percent of the expected count per bin, including the five-way split.
    constexpr std::size_t tolerancePercent = 6;
    for (const auto count : {3u, 4u, 5u}) {
        Luminumbra::Client::App::WorldContentKit kit;
        auto& ids = kit.speciesVariants["fern"];
        ids.push_back("fern");
        while (ids.size() < count)
            ids.push_back("fern_" + std::to_string(ids.size()));
        while (cards.size() < count)
            cards.push_back(prototype);
        const auto run = [&] {
            auto cover = GroundCover::Compile(doc, &atlas, 123, std::nullopt, &kit);
            // Isolate the fern group, keeping the compiled offsets and card weights.
            CoverRow fixture;
            for (const auto& row : cover.rows) {
                for (const auto& key : row.keys) {
                    if (cover.cards.at(key.first).part == "fern") {
                        fixture.keys = {key};
                        fixture.total = key.weight;
                    }
                }
            }
            if (fixture.keys.empty())
                throw std::runtime_error("missing fern placement group");
            cover.rows.back() = fixture;
            const FoliagePlacement placement(FoliageScatterInput{}, &cover, 1);
            std::string bytes;
            std::map<std::string, std::size_t> bins;
            for (std::uint64_t seed = 0; seed < samples; ++seed) {
                const auto& part = cover.cards.at(placement.select(seed)).part;
                EXPECT_EQ(part, kit.scatterPart("fern", seed));
                ++bins[part];
                bytes += part;
                bytes.push_back('\0');
            }
            EXPECT_EQ(bins.size(), ids.size());
            const auto mean = samples / count;
            for (const auto& id : ids) {
                EXPECT_GE(bins[id], mean - mean * tolerancePercent / 100);
                EXPECT_LE(bins[id], mean + mean * tolerancePercent / 100);
            }
            return bytes;
        };
        const auto first = run();
        EXPECT_EQ(first, run());
    }
}

// The kit and the profile are authored apart, so their variant counts may differ.
TEST(SpeciesPlacement, TheShorterVariantListRepeatsSoEveryPartAndShapeIsUsed) {
    using namespace Luminumbra::Rendering;
    const auto atlas = Luminumbra::World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    ASSERT_TRUE(atlas.ok());
    const auto doc = nlohmann::json::parse(std::ifstream(palette));
    const auto shapes = doc["cover"]["profiles"]["fern"]["variants"].size();
    for (const std::size_t parts : {std::size_t{1}, shapes, shapes + 2}) {
        Luminumbra::Client::App::WorldContentKit kit;
        auto& ids = kit.speciesVariants["fern"];
        ids.push_back("fern");
        while (ids.size() < parts)
            ids.push_back("fern_" + std::to_string(ids.size()));
        const auto cover = GroundCover::Compile(doc, &atlas, 123, std::nullopt, &kit);
        std::map<std::string, std::size_t> seen;
        for (const auto& card : cover.cards)
            if (card.part.starts_with("fern"))
                ++seen[card.part];
        EXPECT_EQ(seen.size(), parts);
        std::size_t cards = 0;
        for (const auto& [part, count] : seen)
            cards += count;
        EXPECT_EQ(cards % std::max(parts, shapes), 0u);
        EXPECT_GE(cards, std::max(parts, shapes));
    }
}

// A surface page rides above the seasonal ramp, so a kit without one keeps every old value.
TEST(SpeciesPlacement, ACoverSurfacePageRidesAboveTheRampAndNoPageChangesNothing) {
    using namespace Luminumbra::Rendering;
    const auto atlas = Luminumbra::World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    ASSERT_TRUE(atlas.ok());
    const auto doc = nlohmann::json::parse(std::ifstream(palette));
    Luminumbra::Client::App::WorldContentKit kit;
    auto& ids = kit.speciesVariants["fern"];
    ids = {"fern", "fern_1"};
    const auto plain = GroundCover::Compile(doc, &atlas, 123, std::nullopt, &kit);
    kit.coverSlots = {{"fern_1", 3}};
    const auto paged = GroundCover::Compile(doc, &atlas, 123, std::nullopt, &kit);
    ASSERT_EQ(plain.cards.size(), paged.cards.size());
    std::size_t withPage = 0;
    for (std::size_t i = 0; i < plain.cards.size(); ++i) {
        const auto expected =
            plain.cards[i].rampIndex + (plain.cards[i].part == "fern_1" ? 3072 : 0);
        EXPECT_EQ(paged.cards[i].rampIndex, expected) << i;
        withPage += paged.cards[i].rampIndex != plain.cards[i].rampIndex;
        EXPECT_LE(plain.cards[i].rampIndex, 256.0f); // Old values keep the old range.
    }
    EXPECT_GT(withPage, 0u);
}

class GroundCoverTest : public FoliageRebuildTest {
protected:
    Luminumbra::World::BiomeTable atlas =
        Luminumbra::World::BiomeTable::Load(root / "data/common/atlas_biomes.json");

    void Start(FoliagePass& pass, bool gpu) {
        ASSERT_TRUE(atlas.ok());
        Initialize(pass, gpu);
        ASSERT_TRUE(pass.load_scatter_set(palette, &atlas, 424242, glm::vec2(8, 8)));
        pass.use_rendered_ground();
        pass.set_wind({6.0f, -1.0f});
    }

    // The count readback completes asynchronously on the GPU path, so poll the
    // snapshot until it is published; never accept a stand-in value.
    static FoliagePass::CountObservation Observe(const FoliagePass& pass) {
        FoliagePass::CountReadback snapshot;
        pass.observe_counts(snapshot);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        auto counts = snapshot.consume();
        while (!counts && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
            counts = snapshot.consume();
        }
        EXPECT_TRUE(counts.has_value());
        return counts.value_or(FoliagePass::CountObservation{});
    }

    // Keep the framebuffer and rasterizer discard active for the optional wind probe.
    static void CheckSubmission(FoliagePass& pass, std::size_t count, GLuint& fbo) {
        pass.init_shader(root);
        ASSERT_TRUE(pass.shader()->IsValid());
        using namespace Luminumbra::Rendering;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_WIDTH, 32);
        glFramebufferParameteri(GL_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_HEIGHT, 32);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
        RenderContext ctx;
        Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
        ctx.registry = &fixture_resources;
        ctx.screen_width = ctx.screen_height = 32;
        ctx.fullscreen.scene.target = RenderProbe::Target(ctx, fbo);
        glEnable(GL_RASTERIZER_DISCARD);
        GLuint submitted = 0;
        glGenQueries(1, &submitted);
        glBeginQuery(GL_PRIMITIVES_GENERATED, submitted);
        pass.execute(ctx, Camera(kCamera));
        glEndQuery(GL_PRIMITIVES_GENERATED);
        GLuint triangles = 0;
        glGetQueryObjectuiv(submitted, GL_QUERY_RESULT, &triangles);
        glDeleteQueries(1, &submitted);
        EXPECT_EQ(triangles, 4 * count);
        EXPECT_EQ(pass.last_draw_calls(), 1u);
    }

    static Column Tile(int x, int z, std::uint8_t biome, float density) {
        return {{x, z},
                {static_cast<float>(x) * kColumnExtent, 0, static_cast<float>(z) * kColumnExtent},
                kColumnExtent,
                biome,
                density};
    }

    static void Flat(FoliagePass& pass, const Column& tile, float y = 8) {
        auto vertices = GroundVertices(y);
        for (auto& v : vertices)
            v.position.y = y;
        pass.update_ground_mesh(
            static_cast<Luminumbra::ChunkID>(1000 + tile.chunk_xz.x * 32 + tile.chunk_xz.y),
            {tile.chunk_xz.x, 0, tile.chunk_xz.y},
            vertices,
            {0, 2, 3, 0, 3, 1});
    }

    static std::set<std::string> Keys(const FoliagePass& pass, const std::vector<Record>& records) {
        // Jitter scales both dimensions equally. Recover the selected profile
        // independently from the actual emitted instance buffer.
        std::set<std::string> result;
        for (const auto& r : records) {
            std::string key;
            for (std::size_t i = 0; i < pass.archetype_count(); ++i) {
                const auto& a = pass.archetype(i);
                if (std::abs(r.size[0] / r.size[1] - a.half_width / a.height) < 1e-5f) {
                    EXPECT_TRUE(key.empty()) << "ambiguous fixture aspect";
                    key = a.name;
                    EXPECT_EQ(r.rampIndex, a.rampIndex);
                }
            }
            if (key.empty()) {
                ADD_FAILURE() << "unknown cover shape";
                break;
            }
            result.insert(key);
        }
        return result;
    }
};

TEST_F(GroundCoverTest, LandmarkEditsRetireCachedSlotsAndRestoreBothBuffers) {
    ScopedPass cpu, gpu;
    const auto tile = Tile(1, 1, 2, 0.6f);
    for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
        ASSERT_NO_FATAL_FAILURE(Start(*pass, pass == &gpu.pass()));
        Flat(*pass, tile);
        Rebuild(*pass, {tile}, 1);
    }
    const auto original = cpu.pass().instances();
    ASSERT_FALSE(original.empty());
    ExpectSame(original, GpuRecords());

    auto expected = original;
    std::erase_if(expected, [](const Record& r) {
        const float x = r.pos[0] - 24, z = r.pos[2] - 24;
        return x * x + z * z <= 36 && r.size[1] > 0.55f;
    });
    ASSERT_LT(expected.size(), original.size());
    ASSERT_FALSE(expected.empty());
    Luminumbra::Rendering::LandmarkVolumes rules;
    rules.protect_radius({24, 24}, 6, 0.55f);
    for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
        pass->set_landmark_volumes(rules);
        Rebuild(*pass, {tile}, 2);
    }
    ExpectSame(expected, cpu.pass().instances());
    ExpectSame(expected, GpuRecords());
    Luminumbra::Rendering::LandmarkVolumes frame;
    frame.frame({{-1000, 24}, {32, 24}, 0.008f});
    for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
        pass->set_landmark_volumes(frame);
        Rebuild(*pass, {tile}, 3);
    }
    ExpectSame(cpu.pass().instances(), GpuRecords());
    std::array<unsigned, 4> counts{};
    for (const auto& record : cpu.pass().instances()) {
        const auto band = static_cast<unsigned>(std::abs(record.pos[2] - 24) / 2);
        ++counts[std::min(band, 3u)];
    }
    for (std::size_t i = 1; i < counts.size(); ++i)
        EXPECT_GT(counts[i], counts[i - 1]);
    for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
        pass->set_landmark_volumes({});
        Rebuild(*pass, {tile}, 4);
    }
    ExpectSame(original, cpu.pass().instances());
    ExpectSame(original, GpuRecords());
}

TEST_F(GroundCoverTest, OnlyOrderedBiomeKeysReachBothBuffers) {
    ScopedPass cpu, gpu;
    ASSERT_NO_FATAL_FAILURE(Start(cpu.pass(), false));
    ASSERT_NO_FATAL_FAILURE(Start(gpu.pass(), true));
    const auto table = Luminumbra::Rendering::GroundCover::Compile(
        nlohmann::json::parse(std::ifstream(palette)), &atlas, 424242, glm::vec2(8, 8));
    std::set<std::string> observed;
    for (const auto& row : atlas.biomes()) {
        SCOPED_TRACE(row.name);
        const auto tile = Tile(-2, 1, row.id, row.vegetation.density);
        const std::set<std::string> expected(row.vegetation.scatter.begin(),
                                             row.vegetation.scatter.end());
        for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
            Flat(*pass, tile);
            Rebuild(*pass, {tile}, 1);
        }
        // Compare the input surface SSBO as well as the compacted records.
        // This includes rejected slots and choices beyond the local draw quota.
        using namespace Luminumbra::Rendering;
        std::uint32_t slot = 0;
        constexpr auto slotOffset = FoliageSurfaceSlots::kCapacity * 8 * sizeof(std::uint32_t);
        glGetNamedBufferSubData(Binding(7), slotOffset, sizeof(slot), &slot);
        ASSERT_LT(slot, FoliageSurfaceSlots::kCapacity);
        std::vector<glm::vec4> uploaded(8192);
        constexpr GLsizeiptr bytes = 8192 * sizeof(glm::vec4);
        glGetNamedBufferSubData(Binding(1), slot * bytes, bytes, uploaded.data());
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
        const FoliagePlacement candidates(tile, &table, 1.6f);
        std::uint32_t ordinal = 0;
        for (std::uint32_t i = 0; i < uploaded.size(); ++i) {
            auto expectedSample = candidates.sample(
                tile, i, [](float, float) { return FoliageGroundSample{8, 0, 1, true}; });
            if (expectedSample.w > 0)
                expectedSample.w += static_cast<float>(256 * ordinal++);
            ASSERT_EQ(uploaded[i], expectedSample) << i;
        }
        const auto records = GpuRecords();
        ASSERT_FALSE(records.empty());
        ExpectSame(cpu.pass().instances(), records);
        auto keys = Keys(gpu.pass(), records);
        EXPECT_EQ(keys, expected) << "wrong-biome plant";
        observed.insert(keys.begin(), keys.end());
    }
    EXPECT_EQ(observed.size(), 9u);
}
using AtlasTest::ReadAtlasFile;
using Luminumbra::Rendering::FoliagePlacement;
using Luminumbra::Rendering::GroundCover;
using Json = nlohmann::json;

Luminumbra::World::BiomeTable BorderBiomes() {
    return Luminumbra::World::BiomeTable::Load("border.json", [](const auto&, std::string& bytes) {
        bytes = R"({"blend_width_m":16,"biomes":[
            {"id":0,"name":"alpine","climate":{"temperature":[-1,0]},"surface":{},
             "vegetation":{"density":0.2,"scatter":["lichen"]}},
            {"id":5,"name":"badlands","surface":{},
             "vegetation":{"density":0.8,"scatter":["dry_shrub"]}}
        ]})";
        return true;
    });
}

void SampleBorder(Column& tile, const Luminumbra::World::BiomeTable& table, float edge) {
    tile.sample_climate(table, [edge](float x, float) {
        Luminumbra::World::BiomeClimateSample climate;
        climate.values[3] = (x - edge) / 64;
        climate.rates[3] = 1.0f / 64;
        return climate;
    });
}

TEST(GroundCoverTable, OneCandidateStreamMixesKitPartsWithoutAChunkDensityStep) {
    const auto biomes = BorderBiomes();
    ASSERT_TRUE(biomes.ok());
    auto doc = Json::parse(ReadAtlasFile(palette));
    // Only the binding can connect this profile to the authored scatter key.
    auto& profiles = doc["cover"]["profiles"];
    profiles["low_cover"] = profiles.at("dry_shrub");
    profiles.erase("dry_shrub");
    auto bindings = Luminumbra::Client::App::LoadBiomeScatterBindings(
        ReadAtlasFile(root / "data/common/atlas_content.json"));
    const auto table = GroundCover::Compile(doc, &biomes, 17, {}, nullptr, &bindings);
    bindings.parts.at("dry_shrub") = "fern";
    EXPECT_THROW(GroundCover::Compile(doc, &biomes, 17, {}, nullptr, &bindings),
                 std::invalid_argument);

    // Aggregate one-metre strips across signed columns on flat wet ground.
    // At the seam the mean density is 0.5. Two independent full scatters
    // would crowd the border even if their counts agreed across the seam.
    std::array<int, 32> counts{};
    std::array<int, 32> scrub{};
    for (int z = -4; z < 4; ++z) {
        for (int x = 0; x < 2; ++x) {
            Column tile;
            tile.chunk_xz = {x, z};
            tile.origin = {16.0f * static_cast<float>(x), 0, 16.0f * static_cast<float>(z)};
            tile.extent_m = 16;
            tile.biome_id = x == 0 ? 0 : 5;
            SampleBorder(tile, biomes, 16);
            const FoliagePlacement placement(tile, &table, 1);
            for (std::uint32_t i = 0; i < placement.count; ++i) {
                const auto hit = placement.sample(tile, i, [](float, float) {
                    return Luminumbra::Rendering::FoliageGroundSample{8, 0, 1, true};
                });
                if (hit.w == 0) {
                    continue;
                }
                const auto strip = static_cast<std::size_t>(hit.x);
                const auto& part = table.cards.at(FoliagePlacement::card_index(hit.w)).part;
                ASSERT_TRUE(part == "scrub" || part == "lichen");
                ++counts.at(strip);
                scrub.at(strip) += part == "scrub";
            }
        }
    }
    ASSERT_GT(counts.front(), 0);
    ASSERT_GT(counts.back(), 0);
    EXPECT_LT(counts.front(), counts.back() / 4);
    EXPECT_NEAR(counts[15], counts[16], 0.15 * counts[16]);
    EXPECT_NEAR(counts[15] + counts[16], 4096, 400);
    for (std::size_t i = 0; i < counts.size(); ++i) {
        SCOPED_TRACE(i);
        ASSERT_GT(counts[i], 0);
        if (i < 8) {
            EXPECT_EQ(scrub[i], 0);
        } else if (i >= 24) {
            EXPECT_EQ(scrub[i], counts[i]);
        } else {
            const double share = (static_cast<double>(i) - 7.5) / 16;
            EXPECT_NEAR(static_cast<double>(scrub[i]) / counts[i], share, 0.075);
            EXPECT_GT(scrub[i], 0);
            EXPECT_LT(scrub[i], counts[i]);
        }
    }
}

TEST(FoliageColumns, AnalyticQueryRejectsAShallowRiverAboveSeaLevel) {
    using namespace Luminumbra::Rendering;
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = params.peaks_amplitude = 0.0f;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.height_offset = 10.0f;
    params.river_pv_min = -2.0f;
    params.river_pv_max = 2.0f;
    params.river_max_carve = 1.0f;
    params.river_depth = 0.1f;
    for (const bool wet : {false, true}) {
        params.rivers_enabled = wet;
        Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
        FoliageScatterContext context{&world};
        const auto sample = FoliageSurfaceQuery(&context, 0.5f, 0.5f);
        ASSERT_GT(sample.height, Luminumbra::SEA_LEVEL);
        const auto column = FoliageScatterColumn(world, {0, 0, 0});
        ASSERT_TRUE(column);
        if (wet) {
            const float depth = world.WaterLevelAt(0.5f, 0.5f) - sample.height;
            ASSERT_GT(depth, 0.0f);
            ASSERT_LE(depth, 0.15f);
            ASSERT_TRUE(column->water);
            EXPECT_GE(column->water->at(0.5f / kColumnExtent, 0.5f / kColumnExtent),
                      world.WaterLevelAt(0.5f, 0.5f));
        } else {
            EXPECT_FALSE(column->water);
        }
        EXPECT_EQ(sample.valid, !wet);
        if (wet) {
            // Resident water takes precedence even if the grid is now dry and
            // the query lands in a different vertical slab from the owner.
            auto live = std::make_shared<Luminumbra::Chunk>(glm::ivec3(0, 1, 0));
            live->set_state(Luminumbra::ChunkState::Ready);
            live->current_water_resolution.store(16);
            live->water_level_data.assign(256, sample.height);
            live->water_depth_mm.assign(256, 0);
            live->has_water_sim.store(true);
            ASSERT_TRUE(world.adopt_streamed_chunk(live));
            EXPECT_TRUE(FoliageSurfaceQuery(&context, 0.5f, 0.5f).valid);
            live->water_depth_mm.front() = 300;
            live->water_level_data.front() += .3f;
            live->mark_water_state_dirty();
            EXPECT_FALSE(FoliageSurfaceQuery(&context, 0.5f, 0.5f).valid);
        }
    }
}

TEST(FoliageColumns, ChangingTheNeighbouringRiverRefreshesOnlyTheBank) {
    using namespace Luminumbra;
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.rivers_enabled = true;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    const auto make = [&](int x) {
        auto chunk = std::make_shared<Chunk>(IVec3(x, 0, 0));
        chunk->set_state(ChunkState::Ready);
        chunk->current_water_resolution.store(16);
        chunk->water_level_data.assign(256, 8.f);
        chunk->water_depth_mm.assign(256, 0);
        chunk->has_water_sim.store(true);
        EXPECT_TRUE(world.adopt_streamed_chunk(chunk));
        return chunk;
    };
    const auto bank = make(0);
    const auto river = make(1);
    const auto revision = bank->water_revision();
    Rendering::FoliageWaterStamp stamp;
    Column column;
    const auto refresh = [&] {
        stamp.refresh(world, bank.get(), column);
    };
    refresh();
    EXPECT_FALSE(column.water);
    const auto raise = [&](float level) {
        river->water_level_data.front() = level;
        river->water_depth_mm.front() = 500;
        river->mark_water_state_dirty();
        world.invalidate_column_water_mesh(*river);
        refresh();
    };
    raise(8.25f);
    ASSERT_TRUE(column.water);
    EXPECT_FLOAT_EQ(column.water->at(.99f, .01f), 8.25f);
    EXPECT_FLOAT_EQ(column.water->at(.90f, .01f), SEA_LEVEL);
    const auto mask = column.water;
    raise(8.25f);
    EXPECT_EQ(column.water, mask);
    raise(8.26f);
    EXPECT_FALSE(column.water);
    EXPECT_EQ(bank->water_revision(), revision);
}

TEST(FoliageColumns, ResidentLevelsWithoutDepthUseTheMeshTerrainFallback) {
    using namespace Luminumbra;
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.rivers_enabled = params.lakes_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    auto lake = std::make_shared<Chunk>(IVec3(0));
    lake->set_state(ChunkState::Ready);
    lake->current_water_resolution.store(8);
    lake->water_level_data.assign(64, 1000.f);
    lake->has_water_sim.store(true);
    ASSERT_TRUE(world.adopt_streamed_chunk(lake));
    Rendering::FoliageWaterStamp stamp;
    Column column;
    stamp.refresh(world, lake.get(), column);
    ASSERT_TRUE(column.water);
    EXPECT_FLOAT_EQ(column.water->at(.5f, .5f), 1000);
    // A completed dry depth grid now overrides the legacy estimate.
    lake->water_depth_mm.assign(64, 0);
    stamp.refresh(world, lake.get(), column);
    EXPECT_FALSE(column.water);
}

TEST(FoliageColumns, CacheYieldsUnderAdmissionRetainsEntriesAndPublishesOnlyCompleteSets) {
    using namespace Luminumbra;
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = params.rivers_enabled = params.lakes_enabled = false;
    params.base_amplitude = params.peaks_amplitude = 0;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.height_offset = 8;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    std::vector<std::shared_ptr<Chunk>> owned;
    std::vector<Chunk*> chunks;
    for (int x = 0; x < 5; ++x) {
        auto chunk = std::make_shared<Chunk>(IVec3(x, 0, 0));
        chunk->set_state(ChunkState::Ready);
        chunk->current_water_resolution.store(8);
        chunk->water_level_data.assign(64, 8.f);
        chunk->water_depth_mm.assign(64, 0);
        chunk->has_water_sim.store(true);
        ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
        owned.push_back(chunk);
        chunks.push_back(chunk.get());
    }

    Rendering::FoliageColumnCache cache;
    std::span<Chunk* const> first_four(chunks.data(), 4);
    int charges = 0;
    const auto limited = [&](int budget) {
        return [&, budget, used = 0]() mutable {
            ++charges;
            if (used >= budget)
                return false;
            ++used;
            return true;
        };
    };

    const auto& partial = cache.update(world, first_four, limited(2));
    EXPECT_FALSE(cache.complete());
    EXPECT_TRUE(partial.empty());
    EXPECT_EQ(charges, 3); // Two accepted misses, then the third denied before sampling.

    const auto& published = cache.update(world, first_four, limited(2));
    EXPECT_TRUE(cache.complete());
    EXPECT_EQ(charges, 5); // Previously completed columns were retained without re-charging.
    ASSERT_EQ(published.size(), 4u);
    for (int x = 0; x < 4; ++x)
        EXPECT_EQ(published[static_cast<std::size_t>(x)].chunk_xz, glm::ivec2(x, 0));

    // With all four cached and water stamps current, zero budget still completes immediately.
    const auto& cached = cache.update(world, first_four, limited(0));
    EXPECT_TRUE(cache.complete());
    EXPECT_EQ(charges, 5);
    EXPECT_EQ(cached.size(), 4u);

    // Yielding on a new fifth column keeps the previous complete four-column snapshot intact.
    const auto& retained = cache.update(world, chunks, limited(0));
    EXPECT_FALSE(cache.complete());
    EXPECT_EQ(charges, 6);
    EXPECT_EQ(retained.size(), 4u);

    const auto& finished = cache.update(world, chunks, limited(1));
    EXPECT_TRUE(cache.complete());
    EXPECT_EQ(charges, 7);
    EXPECT_EQ(finished.size(), 5u);
}

TEST(FoliageColumns, BookkeepingAndFluxOnlyWaterMutationsDoNotRebuildWaterSheet) {
    using namespace Luminumbra;
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = params.rivers_enabled = params.lakes_enabled = false;
    params.base_amplitude = params.peaks_amplitude = 0;
    params.continental_spline = {{-1, 0}, {1, 0}};
    params.height_offset = 8;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
    const auto make_wet = [&](int x) {
        auto chunk = std::make_shared<Chunk>(IVec3(x, 0, 0));
        chunk->set_state(ChunkState::Ready);
        chunk->current_water_resolution.store(8);
        chunk->water_bed_mm.assign(64, 8000);
        chunk->water_depth_mm.assign(64, 500);
        chunk->water_level_data.assign(64, 8.5f);
        chunk->water_flow_data.assign(64, Vec2(0.f));
        chunk->water_sim_terrain_height.assign(64, 8.f);
        chunk->water_edge_flux.assign(128, 0);
        chunk->has_water_sim.store(true);
        chunk->set_water_authority();
        EXPECT_TRUE(world.adopt_streamed_chunk(chunk));
        return chunk;
    };
    const auto left = make_wet(0);
    const auto right = make_wet(1);
    std::array<Chunk*, 2> owners{left.get(), right.get()};

    // Deferring water sheets outside consumer range incurs zero captures until needed.
    Rendering::FoliageColumnCache cache;
    const auto& deferred = cache.update(world, owners, {}, [](const auto&) { return false; });
    ASSERT_EQ(deferred.size(), 2u);
    EXPECT_EQ(cache.water_rebuilds(), 0u);
    EXPECT_FALSE(deferred.front().water);
    EXPECT_FALSE(deferred.back().water);

    // Enabling only column 0 builds solely column 0's water sheet.
    const auto& near_only =
        cache.update(world, owners, {}, [](const auto& col) { return col.chunk_xz.x == 0; });
    EXPECT_EQ(cache.water_rebuilds(), 1u);
    ASSERT_TRUE(near_only.front().water);
    EXPECT_FALSE(near_only.back().water);
    const auto sheet = near_only.front().water;

    // Sleep/calm bookkeeping bumps durable water_revision without bumping geometry revision.
    const auto rev_before = left->water_revision();
    const auto geom_before = left->water_geometry_revision();
    left->mark_water_state_dirty(false);
    EXPECT_GT(left->water_revision(), rev_before);
    EXPECT_EQ(left->water_geometry_revision(), geom_before);

    // Flux-only seam decay (equal surface levels, q == 0) likewise preserves geometry revision.
    left->water_edge_flux[2 * 7] = 12;
    const auto rev_before_flux = left->water_revision();
    const auto face = Systems::WaterKernels::StepSharedFace(
        *left, *right, true, Systems::WaterKernels::OverflowPolicy::Refuse);
    ASSERT_TRUE(face.applied);
    EXPECT_EQ(left->water_edge_flux[2 * 7], 0);
    EXPECT_GT(left->water_revision(), rev_before_flux);
    EXPECT_EQ(left->water_geometry_revision(), geom_before);

    // Neither durable-only mutation triggers a water sheet rebuild.
    cache.update(world, owners, {}, [](const auto& col) { return col.chunk_xz.x == 0; });
    EXPECT_EQ(cache.water_rebuilds(), 1u);
    EXPECT_EQ(near_only.front().water, sheet);

    // Direct WaterSystem calm sleep tick bumps water_revision on authoritative chunks only.
    Systems::WaterSystem water(nullptr, &world);
    water.SetSimResolution(8);
    water.SetHydrology(true, 0, 0);
    std::unordered_map<ChunkID, std::shared_ptr<Chunk>> active{{left->get_id(), left},
                                                               {right->get_id(), right}};
    entt::registry registry;
    const auto rev_before_tick = left->water_revision();
    water.update(registry, active);
    EXPECT_GT(left->water_revision(), rev_before_tick);
    EXPECT_EQ(left->water_geometry_revision(), geom_before);
    cache.update(world, owners, {}, [](const auto& col) { return col.chunk_xz.x == 0; });
    EXPECT_EQ(cache.water_rebuilds(), 1u);

    // An actual geometry change bumps geometry revision and refreshes the sheet once.
    left->water_depth_mm.assign(64, 800);
    left->water_level_data.assign(64, 8.8f);
    left->mark_water_state_dirty();
    EXPECT_GT(left->water_geometry_revision(), geom_before);
    cache.update(world, owners, {}, [](const auto& col) { return col.chunk_xz.x == 0; });
    EXPECT_EQ(cache.water_rebuilds(), 2u);
    ASSERT_TRUE(near_only.front().water);
    EXPECT_FLOAT_EQ(near_only.front().water->at(.5f, .5f), 8.8f);
}

// A plain at exactly 32 m lost its grass in whole chunks because its columns
// were given to the empty chunk above the border.
TEST(FoliageColumns, GroundOnAChunkBorderBelongsToTheChunkThatHoldsItsMesh) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = false;
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.height_offset = static_cast<float>(Luminumbra::CHUNK_SIZE_Y);
    Luminumbra::JobSystem jobs;
    jobs.startup();
    {
        Luminumbra::Systems::SHIELD_WorldSystem world(&jobs, nullptr, params, 17);
        ASSERT_EQ(world.GetTerrainHeightAt(8, 8), static_cast<float>(Luminumbra::CHUNK_SIZE_Y));
        world.debug_set_streaming_radius_cap(1);
        entt::registry registry;
        for (int frame = 0; frame < 48; ++frame) {
            world.update(registry, Luminumbra::Vec3(8, 34, 8), nullptr);
            world.wait_for_streaming_jobs();
        }
        std::set<int> meshed, planted;
        for (const auto* chunk : world.get_renderable_chunks()) {
            const auto coords = chunk->get_coords();
            if (coords.x == 0 && coords.z == 0 && !chunk->mesh_indices.empty())
                meshed.insert(coords.y);
        }
        for (int y = -1; y <= 2; ++y)
            if (Luminumbra::Rendering::FoliageScatterColumn(world, {0, y, 0}))
                planted.insert(y);
        EXPECT_EQ(planted.size(), 1u) << "one chunk plants a column";
        EXPECT_EQ(planted, meshed);
    }
    jobs.shutdown();
}

TEST_F(GroundCoverTest, BlendedBuffersRespectSpawnClearanceAndInvalidateOnClimateChanges) {
    auto dependencies = std::make_shared<Luminumbra::World::WorldgenDependencySnapshot>();
    dependencies->biome_table = BorderBiomes();
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.biomes_enabled = true;
    params.worldgen_dependencies = dependencies;
    params.caves_enabled = false;
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.height_offset = 8;
    Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 17);
    ASSERT_TRUE(world.biomes_enabled());
    const auto& biomes = world.biome_table();
    std::vector<Column> tiles{Tile(0, 0, 0, 0.2f), Tile(1, 0, 5, 0.8f)};
    for (const auto& tile : tiles) {
        const auto column =
            Luminumbra::Rendering::FoliageScatterColumn(world, {tile.chunk_xz.x, 0, 0});
        ASSERT_TRUE(column);
        if (!column) {
            return;
        }
        ASSERT_TRUE(column->climate);
        const auto seam = column->climate->at(tile.chunk_xz.x == 0 ? 1.0f : 0.0f, 0.5f);
        EXPECT_FLOAT_EQ(biomes.blend(seam).density, world.BiomeBlendAt(16, 8).density);
    }
    ScopedPass cpu, gpu;
    for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
        ASSERT_NO_FATAL_FAILURE(Initialize(*pass, pass == &gpu.pass()));
        ASSERT_TRUE(
            Luminumbra::Rendering::LoadWorldFoliage(*pass, root / "data", world, glm::vec2(16, 8)));
        pass->use_rendered_ground();
        pass->set_density_scale(1);
        for (const auto& tile : tiles) {
            Flat(*pass, tile);
        }
    }
    const auto rebuild = [&](float edge, std::uint64_t frame) {
        for (auto& tile : tiles) {
            SampleBorder(tile, biomes, edge);
        }
        for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
            Rebuild(*pass, tiles, frame);
        }
        ExpectSame(cpu.pass().instances(), GpuRecords());
    };
    ASSERT_NO_FATAL_FAILURE(rebuild(16, 1));
    const auto original = cpu.pass().instances();
    std::array<std::vector<Record>, 2> halves;
    for (const auto& blade : original) {
        const float dx = blade.pos[0] - 16;
        const float dz = blade.pos[2] - 8;
        ASSERT_FALSE(std::abs(dx) <= 2.5f && std::abs(dz) <= 2.5f);
        ASSERT_FALSE(std::abs(dx) <= 1 && dz <= 0);
        if (std::abs(dx) < 8) {
            halves[dx < 0 ? 0 : 1].push_back(blade);
        }
    }
    const std::set<std::string> both{"lichen", "dry_shrub"};
    for (const auto& half : halves) {
        EXPECT_EQ(Keys(cpu.pass(), half), both);
    }
    ASSERT_NO_FATAL_FAILURE(rebuild(20, 2));
    EXPECT_LT(cpu.pass().instances().size(), original.size());
    ASSERT_NO_FATAL_FAILURE(rebuild(16, 3));
    ExpectSame(original, cpu.pass().instances());
}

TEST_F(GroundCoverTest, EcotopeCandidatesMatchCpuAndComputeReadback) {
    using namespace Luminumbra::World;
    const auto fixtures = root / "test/fixtures/world_content";
    auto kit = AtlasTest::Kit();
    kit.loadVariationSets(ReadAtlasFile(fixtures / "variation_sets.json"));
    const std::array paths{fixtures / "ecotope_cover.json"};
    const auto rules = EcotopeRules::Load(paths, atlas, kit.variations, [](const std::string&) {
        return luminumbra::mods::ModTier::ClientCosmetic;
    });
    const auto generate = [&] {
        auto work = rules.client(42, {0, 0, 1, 1}, [](int, int) {
            EcotopeSample sample;
            sample.biome = 7;
            sample.weights[3] = 255;
            return sample;
        });
        EXPECT_EQ(work.step(), 16);
        EXPECT_TRUE(work.done());
        return work.result();
    };
    const auto result = generate();
    EXPECT_EQ(result, generate());
    ASSERT_EQ(result.cosmetic.size(), 16u);
    std::vector<Column> tiles;
    for (int x = 0; x < 2; ++x) {
        for (int z = 0; z < 2; ++z) {
            tiles.push_back(Tile(x, z, 7, 0.84f));
        }
    }
    ScopedPass cpu, gpu;
    for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
        ASSERT_NO_FATAL_FAILURE(Initialize(*pass, pass == &gpu.pass()));
        ASSERT_TRUE(pass->load_scatter_set(palette, &atlas, 42, {}, nullptr, &result));
        pass->use_rendered_ground();
        for (const auto& tile : tiles) {
            Flat(*pass, tile);
        }
        Rebuild(*pass, tiles, 1);
    }
    const auto records = GpuRecords();
    ASSERT_TRUE(gpu.pass().gpu_scatter_active());
    ASSERT_EQ(records.size(), result.cosmetic.size());
    ExpectSame(cpu.pass().instances(), records);
    std::multiset<std::pair<int, int>> expected, actual;
    for (const auto& site : result.cosmetic) {
        expected.emplace(site.x, site.z);
    }
    for (const auto& record : records) {
        actual.emplace(static_cast<int>(record.pos[0]), static_cast<int>(record.pos[2]));
    }
    EXPECT_EQ(actual, expected);
}

TEST_F(GroundCoverTest, EcotopeOptOutPreservesLegacyInstances) {
    using namespace Luminumbra::World;
    const auto rules = EcotopeRules::Load({}, atlas, {}, {});
    const auto empty = rules.client(42, {0, 0, 1, 1}, {});
    EXPECT_TRUE(empty.done());
    EXPECT_FALSE(empty.result().replacesCover);
    const auto tile = Tile(0, 0, 7, 0.84f);
    ScopedPass legacy, current;
    for (auto* pass : {&legacy.pass(), &current.pass()}) {
        ASSERT_NO_FATAL_FAILURE(Initialize(*pass, false));
        const auto* overlay = pass == &legacy.pass() ? nullptr : &empty.result();
        ASSERT_TRUE(pass->load_scatter_set(palette, &atlas, 42, {}, nullptr, overlay));
        pass->use_rendered_ground();
        Flat(*pass, tile);
        Rebuild(*pass, {tile}, 1);
    }
    ASSERT_FALSE(legacy.pass().instances().empty());
    ExpectSame(legacy.pass().instances(), current.pass().instances());
}

TEST(GroundCoverTable, MatchesAdmittedPartLodsAndRustleBindingsInAtlasOrder) {
    const auto atlasFile = root / "data/common/atlas_biomes.json";
    const auto atlas = Luminumbra::World::BiomeTable::Load(atlasFile);
    const auto table = GroundCover::Compile(Json::parse(ReadAtlasFile(palette)), &atlas, 1, {});
    const auto kit = AtlasTest::Kit();
    const auto sounds = AtlasTest::Sounds(kit);
    std::set<std::string> seen;
    for (const auto& biome : kit.biomes) {
        const auto& row = table.row(biome.id);
        ASSERT_EQ(row.keys.size(), biome.scatterParts.size());
        for (std::size_t i = 0; i < row.keys.size(); ++i) {
            const auto& group = row.keys[i];
            ASSERT_GE(group.count, 2u);
            for (std::size_t j = 0; j < group.count; ++j) {
                const auto& card = table.cards.at(group.first + j);
                seen.insert(card.name);
                EXPECT_EQ(card.part, biome.scatterParts[i]);
                const auto& sound = sounds.at(card.part);
                EXPECT_EQ(sound.acousticClass, card.sound.acousticClass);
                EXPECT_EQ(sound.event, card.sound.event);
                EXPECT_EQ(sound.soundId, card.sound.soundId);
                EXPECT_EQ(sound.lodCount, card.sound.lodCount);
                if (card.name == "grass_tuft") {
                    EXPECT_GE(card.height, 0.12f);
                    EXPECT_LE(card.height, 0.20f);
                }
            }
        }
    }
    EXPECT_EQ(seen.size(), 9u);
    EXPECT_TRUE(table.row(255).keys.empty());
}

TEST(GroundCoverTable, RejectsForeignPlantMissingWindAndMovingRoot) {
    const auto atlas = Luminumbra::World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    auto doc = Json::parse(ReadAtlasFile(palette));
    auto& biomes = doc["cover"]["biomes"];
    std::swap(biomes["desert"], biomes["tundra"]);
    EXPECT_THROW(GroundCover::Compile(doc, &atlas, 0, {}), std::invalid_argument);
    std::swap(biomes["desert"], biomes["tundra"]);
    auto& card = doc["cover"]["profiles"]["grass_tuft"]["variants"][0];
    card.erase("wind");
    EXPECT_THROW(GroundCover::Compile(doc, &atlas, 0, {}), std::invalid_argument);
    card["wind"] = {0};
    EXPECT_THROW(GroundCover::Compile(doc, &atlas, 0, {}), std::invalid_argument);
    card["wind"] = {0.1, 1};
    EXPECT_THROW(GroundCover::Compile(doc, &atlas, 0, {}), std::invalid_argument);
    card["wind"] = {0, 1};
    EXPECT_NO_THROW(GroundCover::Compile(doc, &atlas, 0, {}));
}

TEST(GroundCoverTable, SyntheticVariationsDoNotChangeKeySharesOrDensity) {
    const auto atlas = Luminumbra::World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    auto doc = Json::parse(ReadAtlasFile(palette));
    const auto multi = GroundCover::Compile(doc, &atlas, 17, {});
    for (auto& profile : doc["cover"]["profiles"]) {
        auto& cards = profile.at("variants");
        cards.erase(cards.begin() + 1, cards.end());
    }
    const auto single = GroundCover::Compile(doc, &atlas, 17, {});
    std::set<std::size_t> choices;
    for (const auto& biome : atlas.biomes()) {
        const Column tile{{-2, 3}, {-32, 0, 48}, 16, biome.id, 1};
        const FoliagePlacement before(tile, &single, 1), after(tile, &multi, 1);
        ASSERT_EQ(before.count, after.count);
        for (std::uint32_t i = 0; i < before.count; ++i) {
            const auto hash = Luminumbra::Rendering::foliage_candidate_hash(before.basis, i);
            const auto choice = after.select(hash);
            choices.insert(choice);
            ASSERT_EQ(single.cards.at(before.select(hash)).name, multi.cards.at(choice).name);
        }
    }
    EXPECT_EQ(choices.size(), 18u);
}

TEST(GroundCoverTable, SharedBiomeEdgesBlendDensityAcrossAdjacentColumns) {
    const auto atlas = Luminumbra::World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    const auto table = GroundCover::Compile(Json::parse(ReadAtlasFile(palette)), &atlas, 17, {});
    const auto biome = atlas.biomes().front().id;
    static constexpr float extent = 16;
    // One sparse and one dense side of a biome edge, sampled by both columns.
    const auto column = [&](int x) {
        Column tile{{x, 0}, {static_cast<float>(x) * extent, 0, 0}, extent, biome, 0};
        tile.sample_density([](float wx, float) { return wx < extent ? 0.05f : 0.6f; });
        return tile;
    };
    const auto left = column(0), right = column(1);
    ASSERT_TRUE(left.density_corners.has_value());
    EXPECT_FALSE(right.density_corners.has_value()); // uniformly dense
    const auto count = [&](const Column& tile, float lo, float hi) {
        const FoliagePlacement placement(tile, &table, 1);
        int accepted = 0;
        for (std::uint32_t i = 0; i < placement.count; ++i) {
            const auto sample = placement.sample(tile, i, [](float, float) {
                return Luminumbra::Rendering::FoliageGroundSample{8, 0, 1, true};
            });
            if (sample.w > 0)
                accepted += sample.x >= lo && sample.x < hi;
        }
        return accepted;
    };
    // The nearest metre on each side of the shared edge is nearly continuous.
    const auto near_left = count(left, extent - 1, extent);
    const auto near_right = count(right, extent, extent + 1);
    ASSERT_GT(near_right, 100);
    EXPECT_NEAR(near_left, near_right, 0.25 * near_right);
    // The remote edge of the sparse column stays sparse, bounded by the same
    // maximum that enumerates its candidate slots.
    EXPECT_LT(count(left, 0, 1), 0.1 * near_right);
    EXPECT_EQ(FoliagePlacement(left, &table, 1).count, FoliagePlacement(right, &table, 1).count);
}

TEST_F(GroundCoverTest, StaleWorkerCannotPublishTranslatedTriangles) {
    const auto tile = Tile(0, 0, 2, 0.60f);
    for (const bool gpu : {false, true}) {
        Luminumbra::JobSystem jobs;
        jobs.startup(1);
        ScopedPass scope;
        auto& pass = scope.pass();
        ASSERT_NO_FATAL_FAILURE(Start(pass, gpu));
        pass.attach_job_system(&jobs);
        UploadGround(pass, 1, {0, 0, 0}, 4);
        EXPECT_EQ(RebuildAttributed(pass, {tile}, 1).worker_dispatched, 1u);
        jobs.shutdown();
        UploadGround(pass, 1, {0, 0, 0}, 9);
        jobs.startup(1);
        const auto stale = RebuildAttributed(pass, {tile}, 2);
        EXPECT_EQ(stale.worker_stale_rejected, 1u);
        EXPECT_EQ(stale.admitted_columns, 0u);
        EXPECT_FALSE(pass.rustle_source().sound);
        jobs.shutdown();
        EXPECT_EQ(RebuildAttributed(pass, {tile}, 3).worker_completed, 1u);
        const auto placed = Records(pass, gpu);
        ASSERT_FALSE(placed.empty());
        bool tall = false;
        for (const auto& r : placed) {
            const float x = r.pos[0], z = r.pos[2];
            // Independent analytic height on the two inclined triangles.
            ASSERT_NEAR(r.pos[1], 9 + 1.6f * std::abs(x - z) / kColumnExtent, 0.001f);
            tall |= r.size[1] > 0.4f;
            ASSERT_FALSE(std::abs(x - 8) <= 2.5f && std::abs(z - 8) <= 2.5f);
            ASSERT_FALSE(std::abs(x - 8) <= 1 && z <= 8);
        }
        EXPECT_TRUE(tall);
        ASSERT_NE(pass.rustle_source().sound, nullptr);
        pass.remove_ground_mesh(1);
        EXPECT_FALSE(pass.rustle_source().sound);
    }
}

TEST_F(GroundCoverTest, CompletionOrderAndEvictionPreserveOtherSignedColumnsAndRustleSite) {
    std::vector<Column> tiles{Tile(-1, 0, 2, 0.6f), Tile(1, 0, 7, 0.84f), Tile(0, 1, 4, 0.3f)};
    std::vector<Record> reference;
    std::optional<std::uint64_t> site;
    for (const bool gpu : {false, true}) {
        for (const bool reverse : {false, true}) {
            Luminumbra::JobSystem jobs;
            ScopedPass scope;
            auto& pass = scope.pass();
            ASSERT_NO_FATAL_FAILURE(Start(pass, gpu));
            pass.attach_job_system(&jobs);
            if (reverse)
                std::reverse(tiles.begin(), tiles.end());
            // Publish one column at a time, forcing opposite completion orders
            // without any dependency on scheduler timing.
            std::vector<Column> resident;
            std::uint64_t frame = 0;
            for (const auto& tile : tiles) {
                Flat(pass, tile);
                resident.push_back(tile);
                jobs.startup(1);
                ASSERT_EQ(RebuildAttributed(pass, resident, ++frame).worker_dispatched, 1u);
                jobs.shutdown();
                ASSERT_EQ(RebuildAttributed(pass, resident, ++frame).worker_completed, 1u);
            }
            const auto before = Records(pass, gpu);
            ASSERT_GT(before.size(), 8192u);
            if (reference.empty())
                reference = before;
            ExpectSame(reference, before);
            ASSERT_NE(pass.rustle_source().sound, nullptr);
            if (!site)
                site = pass.rustle_source().site;
            EXPECT_EQ(*site, pass.rustle_source().site);
            pass.attach_job_system(nullptr);
            auto unchanged = before;
            std::erase_if(unchanged, [](const Record& r) { return r.pos[0] < 0; });
            ASSERT_LT(unchanged.size(), before.size());
            pass.remove_ground_mesh(968);
            Rebuild(pass, tiles, ++frame);
            ExpectSame(unchanged, Records(pass, gpu));
            Flat(pass, Tile(-1, 0, 2, 0.6f), 12);
            Rebuild(pass, tiles, ++frame);
            auto edited = Records(pass, gpu);
            ASSERT_EQ(edited.size(), before.size());
            for (const auto& r : edited)
                if (r.pos[0] < 0) {
                    ASSERT_FLOAT_EQ(r.pos[1], 12);
                }
            std::erase_if(edited, [](const Record& r) { return r.pos[0] < 0; });
            ExpectSame(unchanged, edited);
            pass.clear_ground_meshes();
            for (const auto& tile : tiles)
                Flat(pass, tile);
            Rebuild(pass, tiles, ++frame);
            ExpectSame(reference, Records(pass, gpu));
        }
    }
}

TEST_F(GroundCoverTest, DenseHighRingFallsOffByRootDistanceWithoutClippingTheLastColumns) {
    const glm::vec3 eye{8, 12, 8};
    std::vector<Column> tiles;
    for (int z = -7; z <= 7; ++z)
        for (int x = -7; x <= 7; ++x)
            tiles.push_back(Tile(x, z, 7, 0.84f));

    std::vector<Record> reference;
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scope;
        auto& pass = scope.pass();
        ASSERT_NO_FATAL_FAILURE(Start(pass, gpu));
        pass.set_density_scale(1.2f);
        pass.set_fade_distances(55, 115);
        for (const auto& tile : tiles)
            Flat(pass, tile);
        Rebuild(pass, tiles, 1, eye, FoliagePass::Preparation::Complete);
        const auto counts = Observe(pass);
        ASSERT_EQ(counts.gpu, gpu);
        const auto records = Records(pass, gpu);
        ASSERT_GT(records.size(), 100000u);
        ASSERT_LE(records.size(), FoliagePass::kMaxInstances);
        if (gpu) {
            // Inspect every uploaded maximum, including partly visible columns.
            const auto n = counts.candidate_slots / FoliagePass::kMaxCandidatesPerChunk;
            ASSERT_GT(n, 0u);
            ASSERT_LE(n, tiles.size());
            std::vector<std::array<std::uint32_t, 8>> params(static_cast<std::size_t>(n));
            glGetNamedBufferSubData(Binding(0),
                                    0,
                                    static_cast<GLsizeiptr>(params.size() * sizeof(params.front())),
                                    params.data());
            std::size_t reserved = 0;
            for (const auto& words : params) {
                const auto limit = words[3] & 0xffffu;
                EXPECT_GE(limit, 320u);
                EXPECT_LE(limit, FoliagePass::kMaxCandidatesPerChunk);
                reserved += limit;
            }
            EXPECT_LE(reserved, FoliagePass::kMaxInstances);
            // The prefix writes the uncapped sum before the indirect draw command.
            std::uint32_t accepted = 0;
            glGetNamedBufferSubData(Binding(3), 0, sizeof(accepted), &accepted);
            EXPECT_EQ(accepted, records.size());
            ExpectSame(reference, records);
        } else {
            reference = records;
        }

        const auto count = [&](int x, int z) {
            const auto inside = [x, z](const Record& r) {
                return std::floor(r.pos[0] / kColumnExtent) == static_cast<float>(x) &&
                       std::floor(r.pos[2] / kColumnExtent) == static_cast<float>(z);
            };
            return static_cast<double>(std::count_if(records.begin(), records.end(), inside));
        };
        // Equal radii on an axis and a 3-4-5 diagonal used to differ twofold.
        const double axial = count(5, 0);
        ASSERT_GT(axial, 400);
        EXPECT_NEAR(count(3, 4), axial, 0.1 * axial);
        EXPECT_NEAR(count(-5, 0), axial, 0.1 * axial);
        EXPECT_LT(count(4, 4), 0.7 * count(4, 0));
        EXPECT_GT(count(-7, 0), 0);
        EXPECT_GT(count(7, 0), 0);

        // Pool four short strips either side of the same 16 m column edge.
        // A uniform quota per column would still leave a visible jump here.
        int inner = 0, outer = 0;
        for (const auto& r : records) {
            const float dx = std::abs(r.pos[0] - eye.x);
            const float dz = std::abs(r.pos[2] - eye.z);
            const float d = std::max(dx, dz);
            if (std::min(dx, dz) < 8 && d >= 52 && d < 60)
                ++(d < 56 ? inner : outer);
        }
        ASSERT_GT(outer, 500);
        EXPECT_NEAR(static_cast<double>(inner) / outer, 1.09, 0.16);
    }
}

TEST_F(GroundCoverTest, ClearingOneBankDoesNotReseedTheDryHalfOfAThinnedColumn) {
    const glm::vec3 eye{8, 12, 8};
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scope;
        auto& pass = scope.pass();
        ASSERT_NO_FATAL_FAILURE(Start(pass, gpu));
        pass.set_fade_distances(55, 115);
        auto tile = Tile(5, 0, 7, 0.84f);
        Flat(pass, tile);
        Rebuild(pass, {tile}, 1, eye);
        auto expected = Records(pass, gpu);
        ASSERT_GT(expected.size(), 400u);
        ASSERT_LT(expected.size(), FoliagePass::kMaxCandidatesPerChunk / 2);

        // Ground is at 8 m. A sheet over the first eight metres extends
        // through the ninth metre, leaving the other seven untouched.
        using namespace Luminumbra;
        Systems::SHIELD_WorldSystem world(
            nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 777);
        Chunk source(IVec3(5, 0, 0));
        source.has_water_sim.store(true);
        source.current_water_resolution.store(16);
        source.water_level_data.assign(256, 8.05f);
        source.water_depth_mm.resize(256);
        for (std::size_t i = 0; i < source.water_depth_mm.size(); ++i)
            source.water_depth_mm[i] = i % 16 < 9 ? 100 : 0;
        tile.set_water(World::MarchingCubes::CaptureWaterSurface(world, source));
        const auto removed = std::erase_if(expected, [](const Record& r) { return r.pos[0] < 89; });
        ASSERT_GT(removed, 0u);
        ASSERT_FALSE(expected.empty());
        Rebuild(pass, {tile}, 2, eye);
        ExpectSame(expected, Records(pass, gpu));
    }
}

TEST_F(GroundCoverTest, SaturatedRingRespectsHardBudgetsAndDoesNotBackfillEvictions) {
    EXPECT_EQ(FoliagePass::kMaxInstances, 262144u);
    EXPECT_EQ(FoliagePass::kMaxCandidatesPerChunk, 8192u);
    std::vector<Column> tiles;
    for (int z = -2; z <= 4; ++z)
        for (int x = -2; x <= 4; ++x)
            tiles.push_back(Tile(x, z, 7, 0.84f));
    std::vector<Record> reference;
    for (const bool gpu : {false, true}) {
        ScopedPass scope;
        auto& pass = scope.pass();
        ASSERT_NO_FATAL_FAILURE(Start(pass, gpu));
        for (const auto& tile : tiles)
            Flat(pass, tile);
        auto full = tiles;
        full.push_back(tiles.front());
        Rebuild(pass, full, 1, kCamera, FoliagePass::Preparation::Complete);
        const auto counts = Observe(pass);
        EXPECT_EQ(counts.gpu, gpu);
        EXPECT_EQ(counts.candidate_slots, tiles.size() * 8192u);
        EXPECT_LE(counts.candidates, tiles.size() * 8192u);
        EXPECT_LE(counts.instances, 262144u);
        auto records = Records(pass, gpu);
        EXPECT_EQ(counts.instances, records.size());
        RecordProperty(gpu ? "gpu_in_ring" : "cpu_in_ring", std::to_string(records.size()));
        ASSERT_GE(records.size(), 100000u);
        GLuint fbo = 0;
        ASSERT_NO_FATAL_FAILURE(CheckSubmission(pass, records.size(), fbo));
        glDisable(GL_RASTERIZER_DISCARD);
        glDeleteFramebuffers(1, &fbo);
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
        EXPECT_EQ(sizeof(Record), 40u);
        if (reference.empty())
            reference = records;
        ExpectSame(reference, records);
        // Evict an inner column. No previously truncated outer column
        // may gain plants because a neighbor released pool capacity.
        std::erase_if(records, [](const Record& r) {
            return r.pos[0] >= 16 && r.pos[0] < 32 && r.pos[2] >= 16 && r.pos[2] < 32;
        });
        ASSERT_LT(records.size(), counts.instances);
        std::erase_if(full, [](const Column& c) { return c.chunk_xz == glm::ivec2(1, 1); });
        pass.remove_ground_mesh(1033);
        Rebuild(pass, full, 2, kCamera, FoliagePass::Preparation::Complete);
        ExpectSame(records, Records(pass, gpu));

        // Also exercise the reference density on the same live footprint.
        auto plains = tiles;
        for (auto& tile : plains) {
            tile.biome_id = 4;
            tile.density = atlas.vegetation_for(tile.biome_id).density;
        }
        Flat(pass, Tile(1, 1, 4, 0.3f));
        Rebuild(pass, plains, 3, kCamera, FoliagePass::Preparation::Complete);
        const auto count = Observe(pass).instances;
        RecordProperty(gpu ? "gpu_plains" : "cpu_plains", std::to_string(count));
        EXPECT_GE(count, 100000u);
        EXPECT_LE(count, 262144u);
    }
}

TEST_F(GroundCoverTest, OneInstancedDrawHoldsRootsWithinOneMillimeterUnderWind) {
    using namespace Luminumbra::Rendering;
    for (const bool gpu : {false, true}) {
        ScopedPass scope;
        auto& pass = scope.pass();
        ASSERT_NO_FATAL_FAILURE(Start(pass, gpu));
        const std::vector<Column> tiles{Tile(0, 0, 2, 0.6f), Tile(1, 0, 4, 0.3f)};
        for (const auto& tile : tiles)
            Flat(pass, tile);
        Rebuild(pass, tiles, 1);
        const auto records = Records(pass, gpu);
        constexpr int blades = 128;
        ASSERT_GE(records.size(), blades);
        GLuint fbo = 0;
        ASSERT_NO_FATAL_FAILURE(CheckSubmission(pass, records.size(), fbo));

        // Probe the draw's actual VAO and vertex program independently of
        // qualification timers. Interleaved outputs are XYZ, heightT and clip.
        using Vertex = std::array<float, 8>;
        using Feedback = std::array<Vertex, blades * 12>;
        GLuint buffer = 0;
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, buffer);
        glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, sizeof(Feedback), nullptr, GL_STREAM_READ);
        glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffer);
        glBindVertexArray(pass.vao());
        pass.shader()->use();
        const auto amplitude =
            glGetUniformLocation(RenderProbe::Program(pass.shader()->handle()), "u_swayAmplitude");
        const auto feedback = [&](float wind) {
            Feedback data{};
            glUniform1f(amplitude, wind);
            glBeginTransformFeedback(GL_TRIANGLES);
            glDrawArraysInstanced(GL_TRIANGLES, 0, 12, blades);
            glEndTransformFeedback();
            glGetNamedBufferSubData(buffer, 0, sizeof(data), data.data());
            return data;
        };
        const auto calm = feedback(0);
        const auto windy = feedback(1);
        glDisable(GL_RASTERIZER_DISCARD);
        glBindVertexArray(0);
        glDeleteBuffers(1, &buffer);
        glDeleteFramebuffers(1, &fbo);
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
        const auto xyz = [](const Vertex& v) {
            return glm::vec3{v[0], v[1], v[2]};
        };
        bool moved = false;
        for (std::size_t i = 0; i < calm.size(); i += 6) {
            const auto& r = records[i / 12];
            const glm::vec3 anchor{r.pos[0], r.pos[1], r.pos[2]};
            const auto midpoint = 0.5f * (xyz(calm[i]) + xyz(calm[i + 1]));
            ASSERT_LE(glm::distance(midpoint, anchor), 0.001f);
            for (auto j : {i, i + 1})
                ASSERT_LE(glm::distance(xyz(calm[j]), xyz(windy[j])), 0.001f);
            const float bend = glm::distance(xyz(calm[i + 2]), xyz(windy[i + 2]));
            ASSERT_LE(bend, r.size[1]);
            if (r.color[3] == 0) {
                EXPECT_EQ(bend, 0);
            }
            moved |= bend > 0.001f;
        }
        EXPECT_TRUE(moved);
    }
}
TEST_F(GroundCoverTest, ReloadAppliesBothVariantWeightsAndSeedToCachedSurfaces) {
    Luminumbra::TestSupport::ScopedTempFile file("cover", "scatter.json");
    auto doc = Json::parse(ReadAtlasFile(palette));
    auto& variants = doc["cover"]["profiles"]["reed"]["variants"];
    auto second = variants.at(0);
    second["weight"] = 3;
    second["color"] = {0.29, 0.51, 0.2};
    // This value rounds to zero in the 8-bit wind attribute. Both backends
    // must also zero the wind words in the instance.
    second["wind"] = {0, 0.0001};
    variants.at(1) = second;
    std::ofstream(file.Path()) << doc;
    ScopedPass cpu, gpu;
    const auto tile = Tile(0, -1, 2, 0.6f);
    for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
        ASSERT_NO_FATAL_FAILURE(Start(*pass, pass == &gpu.pass()));
        Flat(*pass, tile);
    }
    const auto rebuild = [&](const std::filesystem::path& path, int seed, std::uint64_t frame) {
        for (auto* pass : {&cpu.pass(), &gpu.pass()}) {
            ASSERT_TRUE(pass->load_scatter_set(path, &atlas, seed, glm::vec2{8, 8}));
            Rebuild(*pass, {tile}, frame);
        }
        ExpectSame(cpu.pass().instances(), GpuRecords());
    };
    ASSERT_NO_FATAL_FAILURE(rebuild(palette, 424242, 1));
    const auto original = cpu.pass().instances();
    ASSERT_NO_FATAL_FAILURE(rebuild(file.Path(), 424242, 2));
    const auto reweighted = cpu.pass().instances();
    ASSERT_EQ(original.size(), reweighted.size());
    std::size_t firstCount = 0, secondCount = 0;
    for (std::size_t i = 0; i < reweighted.size(); ++i) {
        const auto& r = reweighted[i];
        ASSERT_EQ(original[i].pos[0], r.pos[0]);
        ASSERT_EQ(original[i].pos[2], r.pos[2]);
        ASSERT_FALSE(std::abs(r.pos[0] - 8) <= 1 && r.pos[2] >= -8);
        if (r.size[1] > 0.4f) {
            if (r.color[3])
                ++firstCount;
            else
                ++secondCount;
        }
    }
    EXPECT_GT(firstCount, 0u);
    EXPECT_GT(secondCount, 2 * firstCount);
    EXPECT_LT(secondCount, 4 * firstCount);
    ASSERT_NO_FATAL_FAILURE(rebuild(file.Path(), 0, 3));
    ASSERT_FALSE(cpu.pass().instances().empty());
    EXPECT_NE(reweighted.front().pos[0], cpu.pass().instances().front().pos[0]);
    ASSERT_NO_FATAL_FAILURE(rebuild(palette, 424242, 4));
    ExpectSame(original, cpu.pass().instances());
}

// #2960: a column's plant kinds came from the biome at its centre, so they switched along straight
// chunk borders. With the shipped table the last two metres of one column and the first two of the
// next grow nearly the same mix, wherever two biomes meet.
TEST(GroundCoverTable, ShippedBiomesMixPlantKindsAcrossChunkBorders) {
    const auto preset = Luminumbra::world::LoadTerrainPreset(
        root / "worlds/atlas/presets/temperate_forest.json", root / "data");
    ASSERT_TRUE(preset.ok);
    const Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, preset.params, 424242);
    const auto table =
        GroundCover::Compile(Json::parse(ReadAtlasFile(palette)), &world.biome_table(), 424242, {});
    constexpr int kExtent = Luminumbra::CHUNK_SIZE_X;
    constexpr float kStrip = 2.0f;
    using Mix = std::map<std::string, int>;
    std::map<std::pair<int, int>, std::array<Mix, 2>> borders;
    const auto grow = [&](int cx, int cz, float lo, Mix& mix) {
        const auto at = [&](int c) {
            return (static_cast<float>(c) + 0.5f) * kExtent;
        };
        const float height = world.GetTerrainHeightAt(at(cx), at(cz));
        const int cy = static_cast<int>(std::ceil(height / Luminumbra::CHUNK_SIZE_Y)) - 1;
        const auto tile = Luminumbra::Rendering::FoliageScatterColumn(world, {cx, cy, cz});
        ASSERT_TRUE(tile);
        if (!tile)
            return;
        const FoliagePlacement placement(*tile, &table, 1);
        for (std::uint32_t i = 0; i < placement.count; ++i) {
            const auto hit = placement.sample(*tile, i, [](float, float) {
                return Luminumbra::Rendering::FoliageGroundSample{8, 0, 1, true};
            });
            if (hit.w > 0 && hit.x >= lo && hit.x < lo + kStrip)
                ++mix[table.cards.at(FoliagePlacement::card_index(hit.w)).part];
        }
    };
    for (int cz = -32; cz < 32; ++cz)
        for (int cx = -32; cx < 32; ++cx) {
            const auto biome = [&](int c) {
                return static_cast<int>(world.BiomeIdAt((static_cast<float>(c) + 0.5f) * kExtent,
                                                        (static_cast<float>(cz) + 0.5f) * kExtent));
            };
            const int left = biome(cx), right = biome(cx + 1);
            if (left == right)
                continue;
            const auto border = static_cast<float>((cx + 1) * kExtent);
            auto& mixes = borders[{left, right}];
            ASSERT_NO_FATAL_FAILURE(grow(cx, cz, border - kStrip, mixes[0]));
            ASSERT_NO_FATAL_FAILURE(grow(cx + 1, cz, border, mixes[1]));
        }
    int compared = 0;
    for (const auto& [biomes, mixes] : borders) {
        std::array<int, 2> totals{};
        std::set<std::string> kinds;
        for (std::size_t side = 0; side < 2; ++side)
            for (const auto& [kind, count] : mixes[side])
                totals[side] += count, kinds.insert(kind);
        if (std::min(totals[0], totals[1]) < 400)
            continue;
        ++compared;
        double moved = 0;
        for (const auto& kind : kinds) {
            const auto share = [&](std::size_t side) {
                const auto found = mixes[side].find(kind);
                return found == mixes[side].end()
                           ? 0.0
                           : static_cast<double>(found->second) / totals[side];
            };
            moved += 0.5 * std::abs(share(0) - share(1));
        }
        std::cout << "biomes " << biomes.first << " | " << biomes.second << ": " << totals[0]
                  << " and " << totals[1] << " plants, " << moved << " of the mix changes\n";
        EXPECT_LT(moved, 0.2) << "biomes " << biomes.first << " and " << biomes.second;
    }
    EXPECT_GT(compared, 2);
}

} // namespace
} // namespace FoliageTest
