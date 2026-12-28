#include "app/CaveContent.h"
#include "app/GameAssets.h"
#include "app/WorldKits.h"

#include "../fixtures/TerrainFixtureParams.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/BiomeTable.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/MarchingCubes.h"
#include "luminumbra_common/world/PropKinds.h"
#include "luminumbra_common/world/StructurePlacement.h"
#include "rendering/GroundCover.h"
#include "rendering/Landmarks.h"
#include "rendering/ModelDetail.h"
#include "rendering/passes/FoliagePass.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <set>

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra;
using namespace Luminumbra::Client::App;
using Json = nlohmann::json;

const fs::path kSource = LUMINUMBRA_SOURCE_ROOT;
const fs::path kFixture = WORLD_KIT_FIXTURE;
constexpr char kPins[] = "config/game-asset-packs.json";

Json ReadJson(const fs::path& path) {
    return Json::parse(std::ifstream(path));
}

void WriteJson(const fs::path& path, const Json& value) {
    std::ofstream(path, std::ios::binary) << value.dump();
}

WorldKitContent Load(const fs::path& root = kFixture) {
    return LoadWorldKits(InstalledKitPacks(root), kSource / "data/common");
}

// The loaded content is immutable, so every read-only test shares one load.
const WorldKitContent& Content() {
    static const auto content = Load();
    return content;
}

WorldKitContent::Model Rock(const std::string& part) {
    for (const auto& model : Content().rocks)
        if (model->part == part)
            return model;
    throw std::runtime_error("missing rock " + part);
}

bool AnyMaterial(const Rendering::KitModel& model,
                 const std::function<bool(const Rendering::StaticMaterial&)>& test) {
    // Every level must keep the finish, or it would change with the distance.
    for (const auto& level : model.levels) {
        bool found = false;
        for (const auto& draw : level.draws->draws)
            found = found || test(*draw.material);
        if (!found)
            return false;
    }
    return true;
}

std::string Refusal(const std::function<void()>& run) {
    try {
        run();
    } catch (const std::exception& error) {
        return error.what();
    }
    return {};
}

Rendering::KitSite Site(std::uint64_t id, WorldKitContent::Model model, glm::dvec3 ground) {
    Rendering::KitSite site;
    site.id = id;
    site.model = std::move(model);
    site.ground = ground;
    return site;
}

const auto kView = Rendering::LodView::FromProjection(1080, 1.7320508f);

TEST(WorldKits, AMissingPackIsNormalAndLeavesEverythingGenerated) {
    const auto root = TestSupport::CreateUniqueTempDirectory("luminumbra-world-kits-");
    EXPECT_TRUE(InstalledKitPacks(root).empty());
    WorldKits kits;
    EXPECT_EQ(kits.Load(root, &InstalledKitPacks), "");
    EXPECT_FALSE(kits.HasDraws());
    EXPECT_EQ(kits.Cover(), nullptr);
    EXPECT_FALSE(kits.Content().trees);
    EXPECT_FALSE(kits.PlaceRock({1, 2, 3}));
    EXPECT_EQ(kits.Draws(kView, {}), nullptr);
    fs::remove_all(root);
}

TEST(WorldKits, TheInstalledPackSuppliesCoverTreesAndRocks) {
    const auto packs = InstalledKitPacks(kFixture);
    ASSERT_EQ(packs.size(), 1u);
    EXPECT_EQ(packs[0].id, "kit-fixture");
    const auto& content = Content();
    if (!content.cover) {
        FAIL() << "content.cover is missing";
    }
    EXPECT_EQ(content.cover->kitId, "atlas");

    // Fern and tuft have a chain that reaches the budget, with and without wind data.
    for (const char* part : {"fern", "fern_b", "fern_c", "fern_d", "tuft", "tuft_b", "tuft_c"})
        EXPECT_TRUE(content.plants.contains(part)) << part;
    EXPECT_EQ(content.plants.at("fern")->levels.size(), 4u);
    EXPECT_GT(content.plants.at("fern")->levels.front().triangles, 10000u);
    // The one-LOD cactus stays over it, so its cards remain and a notice says why.
    EXPECT_FALSE(content.plants.contains("cactus"));
    const auto noticed = [&](const std::string& text) {
        return std::ranges::any_of(content.notices, [&](const auto& notice) {
            return notice.find(text) != std::string::npos;
        });
    };
    EXPECT_TRUE(noticed("part cactus shows only as ground cover cards"));
    EXPECT_TRUE(noticed("no part moss for moss"));

    if (!content.trees) {
        FAIL() << "content.trees is missing";
    }
    ASSERT_EQ(content.trees->variants.size(), 1u);
    EXPECT_EQ(content.trees->anchor, "fixture_oak");
    EXPECT_TRUE(content.trees->variants[0].sound.soundId.empty());
    ASSERT_EQ(content.trees->pages.size(), 3u);
    EXPECT_EQ(content.trees->pages[0].material, "bark_0");
    EXPECT_EQ(content.trees->pages[2].side, 16u);
    EXPECT_EQ(content.rocks.size(), 6u);
    for (const auto& rock : content.rocks) {
        EXPECT_LE(rock->levels.back().triangles, Rendering::kMaxTrianglesPerVisibleInstance);
        EXPECT_GT(rock->height, 0) << rock->part;
    }
}

TEST(WorldKits, RocksKeepTheirFinishesAtEveryLevel) {
    using Rendering::StaticMaterial;
    const StaticMaterial plain;
    const auto boulder = Rock("boulder");
    EXPECT_FALSE(AnyMaterial(*boulder, [](const auto& m) { return m.glass || m.library; }));
    EXPECT_TRUE(AnyMaterial(*Rock("wax_rock"),
                            [&](const auto& m) { return m.finish.kind != plain.finish.kind; }));
    EXPECT_TRUE(AnyMaterial(*Rock("glass_rock"), [](const auto& m) {
        return m.alpha_mode == Rendering::StaticAlphaMode::Blend;
    }));
    EXPECT_TRUE(AnyMaterial(*Rock("ember_rock"), [](const auto& m) {
        return m.emissive_strength == 4 && m.emissive[0] > 0;
    }));
    EXPECT_TRUE(AnyMaterial(*Rock("log"), [](const auto& m) { return m.library != nullptr; }));
    // The geode carries an authored light on its glowing material.
    EXPECT_TRUE(AnyMaterial(*Rock("geode"), [](const auto& m) { return m.landmark_radius > 0; }));
    EXPECT_FALSE(AnyMaterial(*boulder, [](const auto& m) { return m.landmark_radius > 0; }));
}

TEST(WorldKits, CoverUsesEveryKitVariantAndPlantsStandOnTheirCards) {
    const auto biomes = World::BiomeTable::Load(kSource / "data/common/atlas_biomes.json");
    ASSERT_TRUE(biomes.ok());
    const auto palette = ReadJson(kSource / "data/common/foliage/scatter_set.json");
    const auto cover =
        Rendering::GroundCover::Compile(palette, &biomes, 42, std::nullopt, &*Content().cover);
    std::set<std::string> parts;
    std::size_t fern = 0;
    for (std::size_t i = 0; i < cover.cards.size(); ++i) {
        parts.insert(cover.cards[i].part);
        if (cover.cards[i].part == "fern_d")
            fern = i;
    }
    for (const char* part : {"fern", "fern_b", "fern_c", "fern_d", "tuft_c", "cactus_c"})
        EXPECT_TRUE(parts.contains(part)) << part;

    Rendering::FoliageScatterInput column;
    column.density = 1;
    const Rendering::FoliagePlacement placement(column, &cover, 1);
    std::vector<glm::vec4> samples(Rendering::FoliagePlacement::kCandidates);
    // Every other plant slot is rejected, whatever phase this column starts at.
    for (std::size_t i = 0; i < samples.size(); ++i) {
        if (i / kPlantStride % 2 != 0)
            continue;
        samples[i] = {static_cast<float>(i), 7, 3, static_cast<float>(fern + 1)};
    }
    const auto sites = KitPlantSites(placement, samples, Content().plants);
    ASSERT_FALSE(sites.empty());
    EXPECT_LE(sites.size(), samples.size() / kPlantStride + 1);
    for (const auto& site : sites) {
        EXPECT_EQ(site.model->part, "fern_d");
        EXPECT_EQ(site.ground.y, 7);
        // Only an accepted candidate grows a plant.
        EXPECT_EQ(samples[static_cast<std::size_t>(site.ground.x)].w, static_cast<float>(fern + 1));
    }
    const auto again = KitPlantSites(placement, samples, Content().plants);
    ASSERT_EQ(again.size(), sites.size());
    for (std::size_t i = 0; i < sites.size(); ++i) {
        EXPECT_EQ(again[i].id, sites[i].id);
        EXPECT_EQ(again[i].yaw, sites[i].yaw);
    }
    EXPECT_TRUE(KitPlantSites(placement, samples, {}).empty());
}

TEST(WorldKits, FloodedColumnDoesNotRepopulatePlantsWhenReenteredOutsideGrassRange) {
    const auto biomes = World::BiomeTable::Load(kSource / "data/common/atlas_biomes.json");
    ASSERT_TRUE(biomes.ok());
    WorldKits kits;
    kits.Adopt(Content());
    ASSERT_FALSE(Content().plants.empty());

    JobSystem jobs;
    jobs.startup(1);
    Rendering::FoliagePass pass;
    ASSERT_TRUE(pass.load_scatter_set(
        kSource / "data/common/foliage/scatter_set.json", &biomes, 42, std::nullopt, kits.Cover()));
    pass.set_density_scale(1.0f);
    // Low's effective grass radius (36.9 m) is smaller than the 40 m kit plant draw radius.
    pass.set_fade_distances(0.0f, 36.9f);
    pass.use_rendered_ground();
    pass.attach_job_system(&jobs);

    u8 plant_biome = 0;
    float best_share = 0.0f;
    for (std::size_t id = 0; id < biomes.biomes().size(); ++id) {
        const auto& row = pass.cover()->row(static_cast<u8>(id));
        if (row.total <= 0.0f)
            continue;
        const auto has_plant = [&](const Rendering::CoverVariants& variants) {
            for (std::size_t i = variants.first; i < variants.first + variants.count; ++i) {
                if (Content().plants.contains(pass.cover()->cards[i].part))
                    return true;
            }
            return false;
        };
        float plant_weight = 0.0f;
        for (const auto& key : row.keys) {
            if (has_plant(key) || std::any_of(key.members.begin(), key.members.end(), has_plant)) {
                plant_weight += key.weight;
            }
        }
        const float share = plant_weight / row.total;
        if (share > best_share) {
            best_share = share;
            plant_biome = static_cast<u8>(id);
        }
    }
    ASSERT_GT(best_share, 0.0f);

    constexpr float kExtent = static_cast<float>(CHUNK_SIZE_X);
    const std::vector<VoxelVertex> ground{{{0, 8, 0}, {0, 1, 0}, 3},
                                          {{kExtent, 8, 0}, {0, 1, 0}, 3},
                                          {{kExtent, 8, kExtent}, {0, 1, 0}, 3},
                                          {{0, 8, kExtent}, {0, 1, 0}, 3}};
    pass.update_ground_mesh(1, {0, 0, 0}, ground, {0, 2, 1, 0, 3, 2});

    Rendering::FoliageScatterInput column;
    column.chunk_xz = {0, 0};
    column.origin = {0, 0, 0};
    column.extent_m = kExtent;
    column.biome_id = plant_biome;
    column.density = 1.0f;
    std::vector<Rendering::FoliageScatterInput> columns{column};
    const auto query = +[](void*, float, float) {
        return Rendering::FoliagePass::SurfaceSample{8.0f, 0.0f, 1.0f, true};
    };

    // Build dry ground samples inside grass range and populate kit plants.
    const glm::vec3 near_eye{8.0f, 9.0f, 8.0f};
    pass.rebuild_instances(
        columns, query, nullptr, near_eye, Rendering::FoliagePass::Preparation::Deferred);
    jobs.shutdown();
    jobs.startup(1);
    pass.rebuild_instances(
        columns, query, nullptr, near_eye, Rendering::FoliagePass::Preparation::Deferred);
    ASSERT_TRUE(pass.has_finished_ground_samples(columns.front()));
    kits.UpdatePlants(pass, columns, near_eye);
    ASSERT_NE(kits.Draws(kView, near_eye), nullptr);
    const auto dry_sites = kits.Stats().sites;
    ASSERT_GT(dry_sites, 0u);

    // Leave both grass and plant ranges so WorldKits drops the column while FoliagePass caches it.
    const glm::vec3 away{100.0f, 9.0f, 8.0f};
    kits.UpdatePlants(pass, columns, away);
    EXPECT_EQ(kits.Draws(kView, near_eye), nullptr);

    // Flood the column while away, then return inside plant reach but outside Low's grass radius.
    Systems::SHIELD_WorldSystem world(
        nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 777);
    Chunk source(IVec3(0));
    source.has_water_sim.store(true);
    source.current_water_resolution.store(8);
    source.water_depth_mm.assign(64, 500);
    source.water_level_data.assign(64, 8.5f);
    const auto flooded = World::MarchingCubes::CaptureWaterSurface(world, source);
    columns.front().set_water(flooded);
    ASSERT_TRUE(columns.front().water);

    // Edge distance is 53.5 - 16 = 37.5 m (> 36.9 m grass); center distance is 45.5 m (<= 52 m).
    const glm::vec3 reentry{53.5f, 9.0f, 8.0f};
    ASSERT_FALSE(pass.contributes_to_scatter(columns.front(), reentry));
    ASSERT_TRUE(kits.NeedsPlants(pass, columns.front(), reentry));
    pass.rebuild_instances(
        columns, query, nullptr, reentry, Rendering::FoliagePass::Preparation::Deferred);
    kits.UpdatePlants(pass, columns, reentry);
    EXPECT_EQ(kits.Draws(kView, near_eye), nullptr);
    EXPECT_EQ(kits.Draws(kView, reentry), nullptr);

    // Draining while still outside grass range restores the dry plants without re-sampling terrain.
    columns.front().water.reset();
    pass.rebuild_instances(
        columns, query, nullptr, reentry, Rendering::FoliagePass::Preparation::Deferred);
    kits.UpdatePlants(pass, columns, reentry);
    ASSERT_NE(kits.Draws(kView, near_eye), nullptr);
    EXPECT_EQ(kits.Stats().sites, dry_sites);

    // Flooding again while already in plant reach (outside grass range) immediately clears them.
    columns.front().set_water(flooded);
    kits.UpdatePlants(pass, columns, reentry);
    EXPECT_EQ(kits.Draws(kView, near_eye), nullptr);

    jobs.shutdown();
}

TEST(WorldKits, LivingTipsAreRareStableAndShareThePlantMeshAtEveryLevel) {
    const auto& content = Content();
    ASSERT_EQ(content.glowingPlants.size(), 1u);
    const auto& lit = content.glowingPlants.at("fern_d");
    const auto& dark = content.plants.at("fern_d");
    ASSERT_EQ(lit->levels.size(), dark->levels.size());
    ASSERT_GT(lit->levels.size(), 1u);
    constexpr auto mask = static_cast<std::size_t>(Rendering::StaticTextureRole::Emissive);
    for (std::size_t i = 0; i < lit->levels.size(); ++i) {
        const auto& glow = lit->levels[i].draws->draws.front();
        const auto& plain = dark->levels[i].draws->draws.front();
        EXPECT_EQ(glow.mesh, plain.mesh);
        ASSERT_TRUE(glow.material->textures[mask].texture);
        EXPECT_EQ(glow.material->textures[mask].texture, plain.material->textures[mask].texture);
        EXPECT_EQ(plain.material->emissive, (std::array<double, 3>{}));
        EXPECT_EQ(plain.material->landmark_radius, 0);
        const auto& material = *glow.material;
        EXPECT_TRUE(material.living_glow);
        EXPECT_EQ(material.emissive, (std::array<double, 3>{.2, .85, .8}));
        EXPECT_GT(material.emissive[1] * material.emissive_strength * material.glow_intensity, 1);
    }

    const auto biomes = World::BiomeTable::Load(kSource / "data/common/atlas_biomes.json");
    ASSERT_TRUE(biomes.ok());
    const auto palette = ReadJson(kSource / "data/common/foliage/scatter_set.json");
    if (!content.cover)
        FAIL() << "content.cover is missing";
    const auto cover =
        Rendering::GroundCover::Compile(palette, &biomes, 42, std::nullopt, &*content.cover);
    std::size_t fern = 0;
    while (fern < cover.cards.size() && cover.cards[fern].part != "fern_d")
        ++fern;
    ASSERT_LT(fern, cover.cards.size());
    const std::vector<glm::vec4> samples(Rendering::FoliagePlacement::kCandidates,
                                         {1, 2, 3, static_cast<float>(fern + 1)});
    Rendering::FoliageScatterInput column;
    column.density = 1;
    std::size_t bright = 0, total = 0;
    for (int x = -64; x < 64; ++x) {
        column.chunk_xz.x = x;
        const Rendering::FoliagePlacement placement(column, &cover, 1);
        const auto baseline = KitPlantSites(placement, samples, content.plants);
        const auto select = [&] {
            return KitPlantSites(placement, samples, content.plants, content.glowingPlants);
        };
        const auto sites = select();
        const auto again = select();
        ASSERT_EQ(sites.size(), baseline.size());
        ASSERT_EQ(again.size(), sites.size());
        for (std::size_t i = 0; i < sites.size(); ++i) {
            EXPECT_EQ(sites[i].id, baseline[i].id);
            EXPECT_EQ(sites[i].yaw, baseline[i].yaw);
            EXPECT_EQ(sites[i].scale, baseline[i].scale);
            EXPECT_EQ(sites[i].model, again[i].model);
            EXPECT_TRUE(sites[i].model == lit || sites[i].model == dark);
            if (sites[i].model == lit)
                ++bright;
            ++total;
        }
    }
    EXPECT_GT(bright, 0u);
    EXPECT_LT(bright * 4, total);
}

TEST(WorldKits, OnlyTheNearestLivingMaskSpillsLightWithinTheLandmarkBudget) {
    const auto& model = Content().glowingPlants.at("fern_d");
    Rendering::WorldKitDraws draws;
    draws.SetSites(Rendering::KitChannel::Plant,
                   {40, 256},
                   {Site(1, model, {2, 0, 0}), Site(2, model, {6, 0, 0})});
    const auto snapshot = draws.Select(kView, {});
    ASSERT_TRUE(snapshot);
    std::vector<Rendering::Landmark> lights;
    Rendering::OfferAuthoredLights(lights, *snapshot, {}, 0);
    EXPECT_TRUE(lights.empty());
    Rendering::OfferAuthoredLights(lights, *snapshot, {20, 0, 0}, 1);
    EXPECT_TRUE(lights.empty());
    // Either side of the midpoint the spill fades to avoid a sudden jump
    // between two patches of ground. The masks stay lit at both sites.
    Rendering::OfferAuthoredLights(lights, *snapshot, {4, 0, 0}, 1);
    EXPECT_TRUE(lights.empty() || lights.front().light.intensity < .05f);
    lights.clear();
    Rendering::OfferAuthoredLights(lights, *snapshot, {}, .5f);
    ASSERT_EQ(lights.size(), 1u);
    EXPECT_FLOAT_EQ(lights.front().light.intensity, .45f);
    lights.clear();
    Rendering::OfferAuthoredLights(lights, *snapshot, {}, 1);
    ASSERT_EQ(lights.size(), 1u);
    const auto& light = lights.front().light;
    EXPECT_NEAR(light.position.x, 2, .05f);
    EXPECT_GT(light.position.y, 0);
    EXPECT_EQ(light.radius, 4);
    EXPECT_FLOAT_EQ(light.intensity, .9f);
    EXPECT_EQ(light.color, glm::vec3(.2f, .85f, .8f));
    EXPECT_FALSE(light.casts_shadow);
    EXPECT_TRUE(lights.front().hum.empty());
}

TEST(WorldKits, PlantsSwayWithAuthoredWeightsOrByHeight) {
    const auto weights = [](const std::string& part) {
        const auto& model = *Content().plants.at(part);
        std::array<int, 2> range{255, 0}; // The trunk weight at the root and at the tip.
        for (const auto& level : model.levels)
            for (const auto& draw : level.draws->draws) {
                EXPECT_EQ(draw.mesh->wind.size(), draw.mesh->vertices.size()) << part;
                for (const auto& wind : draw.mesh->wind) {
                    range[0] = std::min<int>(range[0], wind[0]);
                    range[1] = std::max<int>(range[1], wind[0]);
                }
            }
        return range;
    };
    // The fixture authors a full trunk weight at the tip of fern, and none for fern_c.
    EXPECT_EQ(weights("fern"), (std::array{0, 255}));
    const auto derived = weights("fern_c");
    EXPECT_EQ(derived[0], 0);
    EXPECT_NEAR(derived[1], 255 * 0.6 * 0.04 / 0.06, 3); // 4% of 0.6 m.
    // Rocks never get weights of their own.
    for (const auto& rock : Content().rocks)
        for (const auto& draw : rock->levels.front().draws->draws)
            EXPECT_TRUE(draw.mesh->wind.empty());
}

TEST(WorldKits, RocksReplaceAStableShareOfTheScatter) {
    const auto run = [] {
        WorldKits kits;
        kits.Adopt(Content());
        std::vector<int> replaced;
        for (int i = 0; i < 4000; ++i) {
            const auto step = static_cast<float>(i);
            if (kits.PlaceRock({step * 1.5f, 10, step * -0.75f}))
                replaced.push_back(i);
        }
        return replaced;
    };
    const auto first = run();
    EXPECT_EQ(first, run());
    // One in four, within a tenth.
    EXPECT_GT(first.size(), 900u);
    EXPECT_LT(first.size(), 1100u);

    WorldKits kits;
    kits.Adopt(Content());
    ASSERT_TRUE(kits.HasDraws());
    int placed = 0;
    for (int i = 0; i < 40; ++i)
        placed += kits.PlaceRock({static_cast<float>(i), 10, 0});
    ASSERT_GT(placed, 0);
    const auto draws = kits.Draws(kView, {0, 12, 0});
    ASSERT_TRUE(draws);
    EXPECT_EQ(kits.Stats().sites, static_cast<std::size_t>(placed));
    std::set<std::string> ids;
    for (const auto& draw : draws->draws)
        ids.insert(draw.key.instance_id);
    EXPECT_EQ(ids.size(), static_cast<std::size_t>(placed));
    // Streaming the same cell out and in again gives the same rocks, once each.
    for (int i = 0; i < 40; ++i)
        kits.PlaceRock({static_cast<float>(i), 10, 0});
    EXPECT_EQ(kits.Draws(kView, {0, 12, 0}), draws);
    for (int i = 0; i < 40; ++i)
        kits.RemoveRock({static_cast<float>(i), 10, 0});
    EXPECT_EQ(kits.Draws(kView, {0, 12, 0}), nullptr);
    for (int i = 0; i < 40; ++i)
        kits.PlaceRock({static_cast<float>(i), 10, 0});
    ASSERT_NE(kits.Draws(kView, {0, 12, 0}), nullptr);
    EXPECT_EQ(kits.Stats().sites, static_cast<std::size_t>(placed));
    EXPECT_EQ(kits.Draws(kView, {5000, 12, 0}), nullptr);
    EXPECT_NE(kits.Draws(kView, {0, 12, 0}), nullptr);
    kits.ResetWorld();
    EXPECT_EQ(kits.Draws(kView, {0, 12, 0}), nullptr);
}

TEST(WorldKits, RocksBlockWhereTheyAreDrawn) {
    const auto& shapes = Content().rockShapes;
    ASSERT_TRUE(shapes);
    ASSERT_EQ(shapes->size(), Content().rocks.size());
    // The proxy that the fixture writes for every rock.
    const auto& solid = shapes->front().solids.at(0);
    EXPECT_EQ(solid.center, glm::vec3(0, .5f, 0));
    EXPECT_EQ(solid.half_extents, glm::vec3(.4f, .5f, .4f));

    std::vector<glm::vec3> points;
    for (int i = 0; i < 16; ++i)
        points.push_back({static_cast<float>(i), 10, 3});
    const World::RockField field(shapes, [&](int, int) { return points; });
    const auto column = field.column(0, 0);
    ASSERT_TRUE(column);
    WorldKits kits;
    kits.Adopt(Content());
    for (const auto& point : points)
        kits.PlaceRock(point);
    const auto draws = kits.Draws(kView, {0, 12, 0});
    ASSERT_TRUE(draws);
    std::map<std::string, Rendering::StaticMatrix4> drawn;
    for (const auto& draw : draws->draws)
        drawn.emplace(draw.key.instance_id, draw.model);
    ASSERT_EQ(drawn.size(), column->poses.size());
    for (const auto& pose : column->poses) {
        EXPECT_EQ(pose.id.source, luminumbra::body::RockPoseId::Source::Scenery);
        const auto& world = drawn.at("world:rock:" + std::to_string(pose.id.value));
        EXPECT_NEAR(world[0], std::cos(pose.yaw) * pose.scale, 1e-5);
        EXPECT_NEAR(world[8], std::sin(pose.yaw) * pose.scale, 1e-5);
        EXPECT_NEAR(world[12], pose.origin.x, 1e-5);
        EXPECT_NEAR(world[13], pose.origin.y, 1e-5);
        EXPECT_NEAR(world[14], pose.origin.z, 1e-5);
    }
}

TEST(WorldKits, StructurePartsStandAroundTheirStoneUntilItIsDug) {
    ASSERT_EQ(Content().structures.size(), 4u);
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_frequency = .01f;
    params.base_amplitude = 4;
    params.height_offset = 40;
    params.caves_enabled = false;
    params.surface_breaks_enabled = false;
    params.island_mask_enabled = false;
    params.biomes_enabled = false;
    params.hydro_enabled = false;
    params.structures_enabled = true;
    params.structures_data_dir = (kSource / "data/common/structures").generic_string();
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 4242);
    const auto pieces = world.StructurePieces(-400, -400, 400, 400);
    const auto cairn = std::ranges::find_if(
        pieces, [](const auto& placed) { return placed.piece->name == "cairn"; });
    ASSERT_NE(cairn, pieces.end());
    const glm::vec3 eye(cairn->origin);

    WorldKits kits;
    kits.Adopt(Content());
    EXPECT_TRUE(kits.HasDraws());
    kits.UpdateStructures(world, eye);
    const auto supports = [&] {
        return std::ranges::count_if(kits.Surfaces(), [&](const auto& surface) {
            return surface.key == cairn->id &&
                   surface.material == Content().structures.at({"cairn", "cairn"}).material;
        });
    };
    EXPECT_EQ(supports(), 3);
    const auto id = "world:structure:" + std::to_string(cairn->id);
    const auto shown = [&] {
        std::size_t count = 0;
        if (const auto snapshot = kits.Draws(kView, eye))
            for (const auto& draw : snapshot->draws)
                if (draw.key.instance_id == id) {
                    ++count;
                    // No turn and no scale, so the part covers the stamped voxels.
                    EXPECT_NEAR(draw.model[0], 1, 1e-9);
                    for (int axis = 0; axis < 3; ++axis)
                        EXPECT_NEAR(draw.model[static_cast<std::size_t>(12 + axis)],
                                    cairn->origin[axis],
                                    1e-5);
                }
        return count;
    };
    EXPECT_EQ(shown(), 3u); // One draw for each box material.

    const auto coords = Systems::SHIELD_WorldSystem::world_to_chunk_coords(eye);
    const auto chunk = std::make_shared<Chunk>(coords);
    world.GenerateChunkData(*chunk, 1);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    ASSERT_GT(world.EditTerrainVoxel(eye, 1.2f, false, nullptr), 0);
    kits.UpdateStructures(world, eye);
    EXPECT_EQ(supports(), 0);
    EXPECT_EQ(shown(), 0u);

    kits.ResetWorld();
    EXPECT_EQ(kits.Draws(kView, eye), nullptr);
}

TEST(WorldKitDraws, SitesRestOnTheGroundAndLoseDetailWithDistance) {
    using namespace Rendering;
    const auto boulder = Rock("boulder");
    WorldKitDraws draws;
    auto site = Site(1, boulder, {4, 20, 6});
    site.sink = .25;
    site.scale = 2;
    draws.SetSites(KitChannel::Rock, {200, 8}, {site});
    std::size_t before = std::numeric_limits<std::size_t>::max();
    for (const double distance : {2., 30., 150.}) {
        const auto snapshot = draws.Select(kView, {4 + distance, 20, 6});
        ASSERT_TRUE(snapshot);
        EXPECT_LE(draws.Stats().triangles, before);
        before = draws.Stats().triangles;
        double low = 1e9;
        for (const auto& draw : snapshot->draws)
            low = std::min(low, draw.world_bounds.minimum[1]);
        EXPECT_NEAR(low, 19.75, .1);
    }
    EXPECT_EQ(before, boulder->levels.back().triangles);
    EXPECT_EQ(draws.Select(kView, {4 + 201, 20, 6}), nullptr);
}

TEST(WorldKitDraws, ACrowdStaysWithinTheAverageTriangleBudgetNearestFirst) {
    using namespace Rendering;
    const auto fern = Content().plants.at("fern");
    std::vector<KitSite> sites;
    for (std::uint64_t i = 0; i < 100; ++i)
        sites.push_back(Site(i, fern, {static_cast<double>(i) * .1, 0, 0}));
    WorldKitDraws draws;
    draws.SetSites(KitChannel::Plant, {40, 60}, sites);
    const auto first = draws.Select(kView, {0, 1, 0});
    ASSERT_TRUE(first);
    EXPECT_EQ(draws.Stats().sites, 60u); // The count limit keeps the nearest sixty.
    EXPECT_GT(draws.Stats().demoted, 0u);
    EXPECT_LE(draws.Stats().triangles, kMaxTrianglesPerVisibleInstance * 60);
    // The nearest plant keeps more detail than the farthest one.
    EXPECT_GT(first->draws.front().mesh->indices.size(), first->draws.back().mesh->indices.size());
    // A still camera reuses the snapshot, and so does the same set again.
    EXPECT_EQ(draws.Select(kView, {.2, 1, 0}), first);
    draws.SetSites(KitChannel::Plant, {40, 60}, sites);
    EXPECT_EQ(draws.Select(kView, {0, 1, 0}), first);

    sites.push_back(sites.front());
    EXPECT_THROW(draws.SetSites(KitChannel::Plant, {40, 60}, sites), std::invalid_argument);
}

// Each case gets its own copy of the staged pack, changed and pinned again.
class WorldKitRefusal : public ::testing::Test {
protected:
    fs::path root = TestSupport::CreateUniqueTempDirectory("luminumbra-world-kits-");
    fs::path pack = root / "game-assets/kits/fixture/1.0.0";

    void SetUp() override {
        fs::copy(kFixture, root, fs::copy_options::recursive);
    }
    void TearDown() override {
        std::error_code error;
        fs::remove_all(root, error);
    }
    void Repin(const std::string& relative) {
        auto pins = ReadJson(root / kPins);
        for (auto& file : pins["packs"]["kit-fixture"]["files"]) {
            if (file["path"] != relative)
                continue;
            file["size"] = fs::file_size(pack / relative);
            file["sha256"] = AssetFileSha256(pack / relative);
            WriteJson(root / kPins, pins);
            return;
        }
        FAIL() << relative;
    }
    std::string RefuseKit(const std::function<void(Json&)>& change) {
        auto kit = ReadJson(pack / "kit.json");
        change(kit);
        WriteJson(pack / "kit.json", kit);
        Repin("kit.json");
        return Refusal([&] { Load(root); });
    }
    static void Has(const std::string& message, const std::string& text) {
        EXPECT_NE(message.find(text), std::string::npos) << message;
    }
};

TEST_F(WorldKitRefusal, ADamagedMissingOrUnlistedFileNamesTheRepair) {
    std::ofstream(pack / "kit.json", std::ios::app) << ' ';
    const auto damaged = Refusal([&] { InstalledKitPacks(root); });
    Has(damaged, "Invalid kit pack kit-fixture");
    Has(damaged, "acquire.py --pack kit-fixture --repair");
    // World entry reports the same text and keeps the generated content.
    WorldKits kits;
    EXPECT_EQ(kits.Load(root, &InstalledKitPacks), damaged);
    EXPECT_FALSE(kits.HasDraws());
    EXPECT_EQ(kits.Cover(), nullptr);

    fs::copy_file(kFixture / fs::relative(pack, root) / "kit.json",
                  pack / "kit.json",
                  fs::copy_options::overwrite_existing);
    EXPECT_EQ(InstalledKitPacks(root).size(), 1u);
    std::ofstream(pack / "library/extra.glb") << "x";
    Has(Refusal([&] { InstalledKitPacks(root); }),
        "Unexpected file in the pack: library/extra.glb");
    fs::remove(pack / "library/extra.glb");
    fs::remove(pack / "trees/oak/canopy.json");
    Has(Refusal([&] { InstalledKitPacks(root); }), "Invalid kit pack kit-fixture");

    fs::remove_all(pack);
    EXPECT_TRUE(InstalledKitPacks(root).empty());
}

TEST_F(WorldKitRefusal, AKitCaveSetIsLoadedCompleteOrRefused) {
    const auto original = ReadJson(pack / "kit.json");
    const auto caves = [&](Json part) {
        return RefuseKit([&](Json& kit) {
            kit = original;
            kit["caves"] = {{"bundle", "rocks-v1"}, {"parts", Json::array({std::move(part)})}};
        });
    };
    const Json boulder = {{"part", "boulder"}, {"role", "floor"}, {"attachment", "root"}};
    EXPECT_EQ(caves(boulder), "");
    const auto content = Load(root);
    ASSERT_NE(content.caves, nullptr);
    ASSERT_EQ(content.caves->parts.size(), 1u);
    EXPECT_EQ(content.caves->assets.models.size(),
              content.caves->kit.parts.at("boulder").lodGlbs.size());

    auto wrong = boulder;
    wrong["attachment"] = "hook";
    Has(caves(wrong), "has no socket hook");
    Json geode = {{"part", "geode"}, {"role", "wall"}, {"attachment", "root"}};
    Has(caves(geode), "emits light without a glow profile");
    geode["glow"] = original.at("rocks").at("glow").at(0);
    EXPECT_EQ(caves(geode), "");
    EXPECT_NE(Load(root).caves->parts.front().light, nullptr);
}

TEST_F(WorldKitRefusal, ACoverSurfaceIsReadFromItsPinnedDirectoryOrRefused) {
    const auto original = ReadJson(pack / "kit.json");
    const auto surface = [&](Json value) {
        return RefuseKit([&](Json& kit) {
            kit = original;
            kit["cover"]["surface"] = std::move(value);
        });
    };
    const std::string digest(64, '0');
    Has(surface({{"directory", "cover_surface"}}), "unexpected kit fields");
    Has(surface({{"directory", "../cover_surface"}, {"sha256", digest}}), "invalid directory");
    Has(surface({{"directory", "cover_surface"}, {"sha256", digest}}), "surface.json");
    // The kit without a surface keeps the engine's cards.
    EXPECT_EQ(RefuseKit([&](Json& kit) { kit = original; }), "");
    const auto plain = Load(root);
    EXPECT_FALSE(plain.coverSurface);
    if (!plain.cover)
        FAIL() << "the kit has no cover";
    EXPECT_TRUE(plain.cover->coverSlots.empty());
}

class WorldKitProps : public WorldKitRefusal {
protected:
    // Gives the pack this "props" role. Returns the refusal, if any.
    std::string Name(const std::string& bundle, const Json& parts) {
        return RefuseKit([&](Json& kit) { kit["props"] = {{"bundle", bundle}, {"parts", parts}}; });
    }
    // The simulation reads the same role for the bodies.
    World::PropKinds Bodies() {
        fs::create_directories(root / "data/common");
        fs::copy_file(kSource / "data/common/physical_materials.json",
                      root / "data/common/physical_materials.json",
                      fs::copy_options::overwrite_existing);
        return World::InstalledPropKinds(root);
    }
};

TEST_F(WorldKitProps, AKitNamesItsLooseProps) {
    EXPECT_EQ(Name("rocks-v1", Json::array({"boulder"})), "");
    EXPECT_TRUE(Load(root).props.contains("boulder")) << "its model";
    const auto kinds = Bodies();
    ASSERT_TRUE(kinds);
    ASSERT_EQ(kinds->kinds.size(), 1u) << "instead of the engine's own";
    EXPECT_EQ(kinds->kinds[0].part, "boulder");
    EXPECT_EQ(kinds->kinds[0].whole.mass_g, 900u);
    EXPECT_NE(kinds->digest, 0u);
}

TEST_F(WorldKitProps, AWrongPropListIsRefused) {
    Has(Name("rocks-v1", Json::array({"boulder", "boulder"})), "named twice");
    Has(Name("rocks-v1", Json::array()), "invalid loose prop list");
    EXPECT_NE(Name("rocks-v1", Json::array({"cliff"})), "");
    EXPECT_NE(Name("other-v1", Json::array({"boulder"})), "");
}

// A kit whose only loose prop breaks into four pieces.
class WorldKitPieces : public WorldKitProps {
protected:
    World::PropKinds kinds;

    void SetUp() override {
        WorldKitProps::SetUp();
        ASSERT_EQ(Name("props-v1", Json::array({"slab"})), "");
        kinds = Bodies();
        ASSERT_TRUE(kinds);
        ASSERT_EQ(kinds->kinds.at(0).pieces.size(), 4u);
    }
};

TEST_F(WorldKitPieces, EveryPieceHasAModelThatFitsItsBody) {
    const auto models = Load(root).props;
    ASSERT_EQ(models.size(), 5u) << "the slab and its pieces";
    std::uint64_t number = 0;
    for (const auto& piece : kinds->kinds[0].pieces) {
        // Around the centre of the body that carries it, and as tall.
        const auto& model = *models.at(PropPieceModel("slab", ++number));
        EXPECT_NEAR(model.bottom, piece.shape.low.y, 0.01) << number;
        EXPECT_NEAR(model.height, 2 * piece.shape.solids.at(0).half_extent[1], 0.01) << number;
    }
}

TEST_F(WorldKitPieces, APackFromBeforePiecesWereCompiledStillLoads) {
    const auto index = pack / "cache/index.json";
    auto compiled = ReadJson(index);
    for (auto entry = compiled.begin(); entry != compiled.end();)
        entry = entry.key().ends_with("/fragments") ? compiled.erase(entry) : std::next(entry);
    WriteJson(index, compiled);
    Repin("cache/index.json");
    const auto older = Load(root).props;
    EXPECT_EQ(older.size(), 1u);
    EXPECT_TRUE(older.contains("slab"));
}

TEST_F(WorldKitRefusal, AMismatchedKitSaysWhatIsWrong) {
    const auto original = ReadJson(pack / "kit.json");
    const auto refuse = [&](const std::function<void(Json&)>& change) {
        return RefuseKit([&](Json& kit) {
            kit = original;
            change(kit);
        });
    };
    EXPECT_EQ(refuse([](Json&) {}), "");
    const auto wrong = refuse([](Json& kit) { kit["cover"]["bundle"] = "rocks-v1"; });
    Has(wrong, "Kit pack kit-fixture was refused");
    Has(wrong, "the ground cover kit is fixture_rocks, but the biomes use atlas");
    Has(refuse([](Json& kit) { kit["cover"]["bundle"] = "other-v1"; }), "other-v1 is not in this");
    Has(refuse([](Json& kit) { kit["schema"] = "luminumbra.world_kit.v2"; }), "unknown kit.json");
    const auto pieces = [&](const std::function<void(Json&)>& change) {
        return refuse([&](Json& kit) { change(kit["structures"]["pieces"]); });
    };
    Has(pieces([](Json& all) { all["tower"] = all["ruin"]; }), "unknown structure tower");
    Has(pieces([](Json& all) { all["../structures/ruin"] = all["ruin"]; }), "unknown structure");
    Has(pieces([](Json& all) { all["ruin"]["roof"] = "ruin_floor"; }), "ruin has no piece roof");
    Has(pieces([](Json& all) { all["ruin"]["ruin_base"] = "ruin_column"; }),
        "ruin_column does not cover the stone of ruin_base");
    Has(refuse([](Json& kit) { kit["structures"]["bundle"] = "plants-v1"; }), "is not a prop part");
    // Later placement kinds are refused until the engine can place them.
    EXPECT_NE(refuse([](Json& kit) { kit["caves"] = {{"bundle", "rocks-v1"}}; }), "");
    EXPECT_NE(refuse([](Json& kit) {
                  kit.erase("cover"), kit.erase("canopy"), kit.erase("rocks"),
                      kit.erase("structures");
              }),
              "");
    EXPECT_NE(refuse([](Json& kit) { kit["canopy"]["trees"][0]["sha256"] = std::string(64, '0'); }),
              "");
    EXPECT_NE(refuse([](Json& kit) { kit["canopy"]["trees"][0]["directory"] = "../oak"; }), "");
    Has(refuse([](Json& kit) { kit["canopy"]["anchor"] = "elm"; }), "is not in elm");
    Has(refuse([](Json& kit) { kit["rocks"]["parts"][0] = "cliff"; }), "rock cliff is not a prop");
    Has(refuse([](Json& kit) { kit["rocks"]["glow"][0]["hum"] = "x"; }), "hum");
    Has(refuse([](Json& kit) { kit["rocks"]["glow"][0]["masks"] = Json::array(); }), "masks");
    Has(refuse([](Json& kit) { kit["rocks"]["glow"][0]["part"] = "boulder"; }), "emissive texture");
    const auto plant = [&](const char* key, const Json& value) {
        return refuse([&](Json& kit) { kit["cover"]["glow"][0][key] = value; });
    };
    Has(plant("part", "geode"), "invalid glow part");
    Has(plant("part", "fern"), "emissive texture");
    Has(plant("material", "LuminCrystal"), "non-luminous plant");
    Has(plant("linear_rgb", {1., .65, .2}), "blue-green");
    Has(plant("intensity", 1.), "intensity or radius");
    Has(plant("radius_m", 5.1), "intensity or radius");
    Has(plant("pulse_amplitude", .05), "steady and silent");
    Has(refuse([](Json& kit) {
            auto& list = kit["cover"]["glow"];
            list.push_back(Json(list.at(0)));
        }),
        "invalid glow part");
}

} // namespace
