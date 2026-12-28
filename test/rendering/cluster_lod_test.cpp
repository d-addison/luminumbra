#include "ClusterLodFixture.h"
#include "app/KitGroundDraws.h"
#include "rendering/ClusterLod.h"
#include "rendering/ModelDetailJson.h"

#include <algorithm>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>
#include <luminumbra/rendering/StaticRenderer.h>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using namespace Luminumbra::TestSupport::Cluster;

std::optional<ClusterProxy> Bake(const StaticDrawSnapshot& scene) {
    std::vector<const StaticDraw*> parts;
    for (const auto& draw : scene.draws) {
        parts.push_back(&draw);
    }
    return BuildClusterProxy(parts, kBudget);
}

TEST(ClusterLod, ModelDetailGateUsesExactCountsPerPass) {
    ModelDetailFrame frame;
    auto& camera = frame.gbuffer;
    EXPECT_FALSE(camera.over_budget());
    EXPECT_DOUBLE_EQ(camera.triangles_per_visible_instance(), 0);
    camera.submit(3, 2400, 8192);
    EXPECT_TRUE(camera.over_budget());
    EXPECT_DOUBLE_EQ(camera.triangles_per_visible_instance(), 2400);
    EXPECT_EQ(camera.submitted_triangles, 19'660'800u);
    EXPECT_EQ(camera.visible_instances(), 8192u);

    // One expensive placement and nine far ones cost exactly 800 each on average.
    camera = {};
    camera.submit(3, 2400);
    camera.submit(4, 600, 7);
    camera.submit(2, 800);
    ModelDetailStats merged;
    merged.merged_proxies = 1;
    merged.submitted_triangles = 600;
    camera.merge(merged);
    EXPECT_DOUBLE_EQ(camera.triangles_per_visible_instance(), 800);
    EXPECT_FALSE(camera.over_budget());
    ++camera.submitted_triangles;
    EXPECT_TRUE(camera.over_budget());
    frame.glass.submit(0, 2);
    frame.shadow_cascades.front().submit(2, 1000, 3);
    const nlohmann::json report = frame;
    const auto& row = report.at("gbuffer");
    EXPECT_EQ(row.at("lod_histogram"), nlohmann::json::array({0, 0, 1, 1, 7}));
    EXPECT_EQ(row.at("merged_proxies"), 1);
    EXPECT_EQ(row.at("visible_instances"), 10);
    EXPECT_EQ(row.at("submitted_triangles"), 8001);
    EXPECT_EQ(row.at("triangles_per_visible_instance"), 800.1);
    EXPECT_EQ(row.at("over_budget"), true);
    EXPECT_EQ(report.at("glass").at("triangles_per_visible_instance"), 2);
    const auto& shadows = report.at("shadow_cascades");
    EXPECT_EQ(shadows.front().at("submitted_triangles"), 3000);
    EXPECT_EQ(shadows.back().at("visible_instances"), 0);
}

TEST(ClusterLod, CanonicalBytesIncludeGeometryPaletteAndMeasuredError) {
    auto scene = Reference();
    const auto first_opt = Bake(*scene);
    if (!first_opt.has_value()) {
        FAIL() << "first proxy bake failed";
        return;
    }
    const auto& first = *first_opt;
    EXPECT_GT(first.max_deviation_m, 0);
    EXPECT_LE(first.draw.mesh->indices.size(), 3 * kBudget);
    const auto& colors = first.draw.material->textures.front().texture;
    ASSERT_TRUE(colors);
    ASSERT_FALSE(colors->mips.empty());
    EXPECT_EQ(colors->mips.front().width, 2u);
    EXPECT_NE(colors->mips.front().rgba8.at(0), colors->mips.front().rgba8.at(4));
    scene = Reference();
    std::ranges::reverse(scene->draws);
    const auto second_opt = Bake(*scene);
    if (!second_opt.has_value()) {
        FAIL() << "second proxy bake failed";
        return;
    }
    const auto& second = *second_opt;
    EXPECT_EQ(first.Bytes(), second.Bytes());
    EXPECT_EQ(first.draw.mesh->identity, second.draw.mesh->identity);
    scene->draws.front().model[0] = -2;
    const auto scaled_opt = Bake(*scene);
    if (!scaled_opt.has_value()) {
        FAIL() << "scaled proxy bake failed";
        return;
    }
    const auto& scaled = *scaled_opt;
    EXPECT_NE(first.Bytes(), scaled.Bytes());
    EXPECT_DOUBLE_EQ(scaled.draw.world_bounds.maximum[0], 5);
}

TEST(ClusterLod, GrowthStreamsKeepOriginalDraws) {
    auto scene = Reference();
    auto mesh = std::make_shared<StaticMesh>(*scene->draws.front().mesh);
    mesh->wind.resize(mesh->vertices.size());
    scene->draws.front().mesh = mesh;
    ASSERT_TRUE(Bake(*scene).has_value());
    mesh->growth_order.resize(mesh->vertices.size());
    EXPECT_FALSE(Bake(*scene).has_value());
    mesh->growth_order.front() = .75f;
    for (auto& draw : scene->draws) {
        draw.mesh = mesh;
    }
    EXPECT_FALSE(Bake(*scene).has_value());
    ClusterLod lod(kBudget);
    lod.Import(scene);
    EXPECT_EQ(lod.Select(LodView{800}, {0, 0, 10000}), scene);
}

TEST(ClusterLod, TwoPixelsAndBothSidesOfTheBand) {
    const auto scene = Reference();
    const auto proxy_opt = Bake(*scene);
    if (!proxy_opt.has_value()) {
        FAIL() << "proxy bake failed";
        return;
    }
    const auto& proxy = *proxy_opt;
    ClusterLod lod(kBudget);
    lod.Import(scene);
    const LodView view{800};
    const float distance = proxy.max_deviation_m * 400;
    // Distance is measured to the nearest point on the source box.
    const auto select = [&](float factor) {
        return lod.Select(view, {0, 0, -7 + distance * factor});
    };
    EXPECT_EQ(select(.99f), scene);
    EXPECT_EQ(select(1.09f), scene);
    const auto far = select(1.11f);
    ASSERT_EQ(far->draws.size(), 1u);
    EXPECT_EQ(far->draws.front().mesh->identity, proxy.draw.mesh->identity);
    std::size_t nearIndices = 0;
    for (const auto& part : scene->draws) {
        nearIndices += part.mesh->indices.size();
    }
    EXPECT_LT(far->draws.front().mesh->indices.size() * scene->draws.size(), nearIndices);
    EXPECT_EQ(select(.91f), far);
    EXPECT_EQ(select(.89f), scene);
    EXPECT_EQ(select(1.2f)->draws.size(), 1u);
    EXPECT_EQ(lod.Select(LodView{1600}, {0, 0, -7 + distance * 1.2f}), scene);
    EXPECT_EQ(lod.Select({}, {0, 0, 10000}), scene);
}

TEST(ClusterLod, PlacedBuildingBlocksRespectBudgetAndWorldScale) {
    auto block = std::make_shared<StaticMesh>();
    block->identity = "wall";
    block->bounds = {{-1, -1, -1}, {1, 1, 1}};
    for (float z : {-1.f, 1.f}) {
        for (float y : {-1.f, 1.f}) {
            for (float x : {-1.f, 1.f}) {
                block->vertices.push_back({{x, y, z}, {0, 0, z}, {}});
            }
        }
    }
    block->indices = {0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 4, 1, 5,
                      2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 5, 3, 7};
    auto scene = Reference();
    scene->draws.pop_back();
    for (auto& draw : scene->draws) {
        draw.mesh = block;
    }
    const auto parts =
        std::to_array<const StaticDraw*>({&scene->draws.front(), &scene->draws.back()});
    EXPECT_FALSE(BuildClusterProxy(parts, 1).has_value());
    const auto base = BuildClusterProxy(parts, 12);
    if (!base)
        FAIL() << "Missing base proxy";
    EXPECT_GT(base->max_deviation_m, 0);
    EXPECT_LE(base->draw.mesh->indices.size(), 36u);
    for (auto& draw : scene->draws) {
        draw.model[0] = draw.model[5] = draw.model[10] = 2;
        draw.model[12] *= 2;
    }
    const auto large = BuildClusterProxy(parts, 12);
    if (!large)
        FAIL() << "Missing scaled proxy";
    EXPECT_FLOAT_EQ(large->max_deviation_m, 2 * base->max_deviation_m);
}

TEST(ClusterLod, FailedRebuildRestoresOnlyTheAffectedParts) {
    auto scene = Reference();
    const auto east = Reference();
    for (auto draw : east->draws) {
        draw.key.instance_id += "_east";
        draw.model[12] += 64;
        scene->draws.push_back(std::move(draw));
    }
    ClusterLod lod(kBudget);
    lod.Import(scene);
    const LodView view{800};
    const glm::vec3 eye(0, 0, 10000);
    const auto both = lod.Select(view, eye);
    ASSERT_EQ(both->draws.size(), 2u);
    auto changed = std::make_shared<StaticDrawSnapshot>(*scene);
    auto glass = std::make_shared<StaticMaterial>();
    glass->alpha_mode = StaticAlphaMode::Blend;
    changed->draws.front().material = glass;
    lod.Import(changed);
    const auto mixed = lod.Select(view, eye);
    ASSERT_EQ(mixed->draws.size(), 4u);
    EXPECT_EQ(mixed->draws.front().material, glass);
    EXPECT_EQ(mixed->draws.back().mesh, both->draws.back().mesh);
    for (const auto& draw : mixed->draws) {
        EXPECT_NE(draw.mesh, both->draws.front().mesh);
    }
    lod.Import({});
    EXPECT_FALSE(lod.Select(view, eye));
}

TEST(ClusterLod, GroundEditsReplaceTheVeryNextDistantDraw) {
    world::GroundObjectStore ground;
    Client::App::KitGroundDraws placed;
    const auto scene = Reference();
    const auto track = [&](std::uint64_t id, const StaticDraw& draw) {
        Client::App::KitPlacement request;
        auto part = std::make_shared<StaticDrawSnapshot>();
        part->draws.push_back(draw);
        request.draws = part;
        request.position = {draw.model[12], 0, -8};
        placed.Track(id, request);
    };
    for (std::size_t i = 0; i < scene->draws.size(); ++i) {
        const auto& draw = scene->draws[i];
        ASSERT_TRUE(ground.insert({.id = i + 1,
                                   .type = 1,
                                   .x_mm = static_cast<std::int64_t>(draw.model[12] * 1000),
                                   .z_mm = -8000}));
        track(i + 1, draw);
    }
    ClusterLod lod(kBudget);
    std::string previous;
    const auto check = [&] {
        const auto authority = ground.serialize();
        const auto parts = placed.Snapshot(&ground);
        const auto expected = Bake(*parts);
        if (!expected)
            FAIL() << "Missing expected proxy";
        lod.Import(parts);
        const auto far = lod.Select(LodView{800}, {0, 0, 10000});
        ASSERT_EQ(far->draws.size(), 1u);
        const auto& mesh = far->draws.front().mesh;
        EXPECT_NE(mesh->identity, previous);
        EXPECT_EQ(mesh->identity, expected->draw.mesh->identity);
        previous = mesh->identity;
        EXPECT_EQ(ground.serialize(), authority);
    };
    check();
    auto broken = scene->draws.front();
    broken.mesh = Stone(true);
    track(1, broken);
    check();
    ground.age_region(world::GroundObjectStore::region_of(*ground.find(2)), [](auto& item) {
        if (item.id == 2) {
            item.y_mm = 3000;
            item.flags = world::GroundObject::kSettled;
            return true;
        }
        return false;
    });
    check();
    ASSERT_TRUE(ground.erase(3));
    check();
    ASSERT_TRUE(ground.erase(2));
    const auto single = placed.Snapshot(&ground);
    lod.Import(single);
    EXPECT_EQ(lod.Select(LodView{800}, {0, 0, 10000}), single);
}

TEST(KitBrowserCapture, ClusterSubmitsOneDrawAndFewerTrianglesPerVisibleInstance) {
    StaticRenderer renderer(LUMINUMBRA_SOURCE_ROOT, true);
    RenderViewDescription camera;
    camera.width = camera.height = 256;
    camera.revision = 1;
    camera.near_plane = .1;
    camera.far_plane = 1000;
    const auto projection =
        glm::perspectiveRH_ZO(glm::radians(60.), 1., camera.far_plane, camera.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, camera.projection.begin());
    const auto view = LodView::FromProjection(static_cast<float>(camera.height),
                                              static_cast<float>(projection[1][1]));
    const auto scene = Reference();
    const auto baked_opt = Bake(*scene);
    if (!baked_opt.has_value()) {
        FAIL() << "baked proxy failed";
        return;
    }
    const auto& baked = *baked_opt;
    ClusterLod lod(kBudget);
    lod.Import(scene);
    const auto parts = renderer.Render(RenderView::Validate(camera), lod.Select(view, {0, 0, 0}));
    const float z = 1.2f * view.switch_distance(baked.max_deviation_m, 2) - 7;
    camera.view[14] = -z;
    ++camera.revision;
    const auto proxy = renderer.Render(RenderView::Validate(camera), lod.Select(view, {0, 0, z}));
    EXPECT_EQ(parts.draw_count, scene->draws.size());
    EXPECT_EQ(proxy.draw_count, 1u);
    EXPECT_EQ(parts.index_count, 3u * 32u * scene->draws.size());
    EXPECT_GT(proxy.index_count, 0u);
    EXPECT_LE(proxy.index_count, 3 * kBudget);
    EXPECT_LT(proxy.index_count * parts.draw_count, parts.index_count);
    EXPECT_GT(std::ranges::count(proxy.coverage8, 1), 0);
}
} // namespace
