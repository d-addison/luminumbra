#include "../support/UniqueTempPath.h"
#include "world/EcotopePreview.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace {
using namespace Luminumbra::World;
using luminumbra::mods::ModTier;
using Kind = PreviewLayer::Kind;
using Json = nlohmann::json;
namespace fs = std::filesystem;
const auto fixtures = fs::path(LUMINUMBRA_SOURCE_ROOT) / "test/fixtures/world_content";
constexpr EcotopeWindow region{-2, -1, 4, 3};

std::string Read(const fs::path& path) {
    std::string bytes;
    if (!ReadWorldgenFile(path, bytes))
        throw std::runtime_error("missing fixture " + path.string());
    return bytes;
}

void Write(const fs::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary);
    file << bytes;
    file.close();
    ASSERT_TRUE(file);
}

EcotopePreviewInput Input() {
    EcotopePreviewInput input;
    input.files = {fixtures / "ecotope_cover.json", fixtures / "ecotope.json"};
    input.biomes = BiomeTable::Load(fixtures / "ecotope_biomes.json");
    input.pools = Luminumbra::Authoring::LoadVariationSets(
        Read(fixtures / "ecotope_pools.json"), "atlas", [](const std::string& part) {
            return part == "fern" || part == "moss" || part == "logs" || part == "mushrooms";
        });
    input.classify = [](const std::string& part) {
        return part == "fern" || part == "moss" ? ModTier::ClientCosmetic : ModTier::SimData;
    };
    input.sample = [](int, int) {
        EcotopeSample local;
        local.biome = 7;
        local.weights.at(3) = 255;
        local.culture = "forest";
        return local;
    };
    return input;
}

EcotopeResult Finish(EcotopePlacement run) {
    while (!run.done())
        run.step();
    return run.result();
}

void ExpectParity(const EcotopePreview& preview,
                  const EcotopePreviewInput& input,
                  EcotopeWindow window,
                  std::uint64_t seed) {
    const auto rules = EcotopeRules::Load(input.files, input.biomes, input.pools, input.classify);
    const auto server = Finish(rules.server(seed, window, input.sample));
    const auto sources = Finish(rules.server(seed, rules.clientSourceWindow(window), input.sample));
    const auto client = Finish(rules.client(seed, window, input.sample, sources.authority));
    ASSERT_EQ(preview.seed(), seed);
    ASSERT_EQ(preview.sites().size(), server.authority.size() + client.cosmetic.size());
    std::size_t index = 0;
    for (const auto& site : server.authority) {
        const auto& actual = preview.sites().at(index++);
        EXPECT_TRUE(actual.authority);
        EXPECT_EQ(actual.placement, site.placement);
    }
    for (const auto& site : client.cosmetic) {
        const auto& actual = preview.sites().at(index++);
        EXPECT_FALSE(actual.authority);
        EXPECT_EQ(actual.placement, site);
    }
}

TEST(EcotopePreviewTest, ScrubbingMatchesBothHeadlessTiersAcrossSignedCells) {
    auto preview = EcotopePreview::Open(fixtures / "ecotope_preview.json", region, 17);
    const auto input = Input();
    const auto first = preview.sites();
    ASSERT_GT(first.size(), 192u);
    constexpr auto seeds = std::to_array<std::uint64_t>(
        {0, 1, 17, 76543, std::numeric_limits<std::uint64_t>::max(), 17});
    for (const auto seed : seeds) {
        preview.scrub(seed);
        ExpectParity(preview, input, region, seed);
        if (seed == 17) {
            EXPECT_EQ(preview.sites(), first);
        } else {
            EXPECT_NE(preview.sites(), first);
        }
    }
    constexpr EcotopeWindow moved{4, -4, 2, 1};
    preview.setRegion(moved);
    ExpectParity(preview, input, moved, 17);
    EXPECT_THROW(preview.setRegion({0, 0, 65, 1}), std::invalid_argument);
    ExpectParity(preview, input, moved, 17);
}

std::size_t FindLayer(const EcotopePreview& preview, Kind kind, const std::string& name) {
    const auto& layers = preview.layers();
    const auto found = std::find_if(layers.begin(), layers.end(), [&](const auto& layer) {
        return layer.kind == kind && layer.name == name;
    });
    if (found == layers.end())
        throw std::runtime_error("missing layer " + name);
    return static_cast<std::size_t>(found - layers.begin());
}

TEST(EcotopePreviewTest, LayersFilterCompletedSitesWithoutRemovingDependencies) {
    EcotopePreview preview(Input(), region, 17);
    const auto all = preview.sites();
    const auto check = [&](Kind kind, const std::string& name, auto matches) {
        const auto layer = FindLayer(preview, kind, name);
        preview.isolate(layer);
        const auto markers = preview.project({}, 1);
        ASSERT_FALSE(markers.empty());
        ASSERT_LT(markers.size(), all.size());
        std::size_t count = 0;
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (matches(all.at(i))) {
                ASSERT_LT(count, markers.size());
                EXPECT_EQ(markers.at(count++).site, i);
            }
        }
        EXPECT_EQ(markers.size(), count);
        preview.showAll();
        preview.enable(layer, false);
        EXPECT_EQ(preview.project({}, 1).size(), all.size() - count);
        preview.showAll();
    };
    check(Kind::Rule, "deadwood/forest_floor/0 mushrooms", [](const auto& site) {
        return site.placement.part == "mushrooms";
    });
    check(Kind::Pass, "Trees", [](const auto& site) { return site.placement.part == "logs"; });
    check(Kind::Field, "near:log", [](const auto& site) { return site.authority; });
    check(Kind::Ecotope, "ground/understory", [](const auto& site) { return !site.authority; });
    preview.enable(FindLayer(preview, Kind::Field, "near:log"), false);
    preview.enable(FindLayer(preview, Kind::Pass, "Ground cover"), false);
    EXPECT_TRUE(preview.project({}, 1).empty());
    EXPECT_EQ(preview.sites(), all);
}

TEST(EcotopePreviewTest, ReloadDetectsSameSizeEditsAndRecoversAfterInvalidJson) {
    const Luminumbra::TestSupport::ScopedTempFile temp("ecotope", ".json");
    auto input = Input();
    auto file = Json::parse(Read(input.files.front()));
    Write(temp.Path(), file.dump());
    input.files.front() = temp.Path();
    EcotopePreview preview(input, region, 41);
    const auto before = preview.sites();
    const auto stamp = fs::last_write_time(temp.Path());
    const auto size = fs::file_size(temp.Path());
    preview.enable(FindLayer(preview, Kind::Pass, "Trees"), false);
    EXPECT_FALSE(preview.reload());
    Write(temp.Path(), "{");
    EXPECT_THROW(preview.reload(), std::invalid_argument);
    EXPECT_EQ(preview.sites(), before);
    file.at("ecotopes").front().at("rules").front().at("density") = 0;
    Write(temp.Path(), file.dump());
    ASSERT_EQ(fs::file_size(temp.Path()), size);
    fs::last_write_time(temp.Path(), stamp);
    ASSERT_TRUE(preview.reload());
    EXPECT_FALSE(preview.reload());
    ExpectParity(preview, input, region, 41);
    EXPECT_EQ(preview.sites().size() + 192, before.size());
    EXPECT_FALSE(preview.layers().at(FindLayer(preview, Kind::Pass, "Trees")).enabled);
    preview.scrub(42);
    ExpectParity(preview, input, region, 42);
}

Json Anchor(int x, int z) {
    auto rule =
        Json::parse(Read(fixtures / "ecotope.json")).at("ecotopes").front().at("rules").back();
    rule["pass"] = 0;
    rule["at"] = {x, z};
    rule["attempts"] = 1;
    rule["density"] = 1;
    return rule;
}

TEST(EcotopePreviewTest, ImportedHaloFeedsCoverButStaysOutsideTheFootprint) {
    const Luminumbra::TestSupport::ScopedTempFile sim("sim", ".json");
    const Luminumbra::TestSupport::ScopedTempFile cover("cover", ".json");
    auto input = Input();
    auto logs = Json::parse(Read(input.files.back()));
    logs.at("ecotopes").front().at("rules") = Json::array({Anchor(-1, 1)});
    Write(sim.Path(), logs.dump());
    auto ground = Json::parse(Read(input.files.front()));
    ground.at("ecotopes").front().at("rules").front()["requires"] =
        Json::array({{{"field", "near:log"}, {"radius_m", 64}}});
    Write(cover.Path(), ground.dump());
    input.files = {sim.Path(), cover.Path()};
    constexpr EcotopeWindow one{0, 0, 1, 1};
    EcotopePreview preview(input, one, 7);
    ExpectParity(preview, input, one, 7);
    ASSERT_EQ(preview.sites().size(), 16u);
    for (const auto& site : preview.sites())
        EXPECT_FALSE(site.authority);
    Write(sim.Path(), "{");
    EXPECT_THROW(preview.reload(), std::invalid_argument);
    EXPECT_EQ(preview.sites().size(), 16u);
}

TEST(EcotopePreviewTest, OverlappingFieldsKeepDistinctMembershipWithinOnePass) {
    const Luminumbra::TestSupport::ScopedTempFile sim("fields", ".json");
    auto input = Input();
    auto logs = Json::parse(Read(input.files.back()));
    auto both = Anchor(1, 1);
    both.at("writes") = {"near:log", "near:water"};
    auto water = Anchor(3, 1);
    water.at("writes") = {"near:water"};
    logs.at("ecotopes").front().at("rules") = Json::array({both, water, Anchor(5, 1)});
    Write(sim.Path(), logs.dump());
    input.files = {sim.Path()};
    EcotopePreview preview(input, {0, 0, 1, 1}, 17);
    const auto wet = FindLayer(preview, Kind::Field, "near:water");
    const auto wood = FindLayer(preview, Kind::Field, "near:log");
    preview.isolate(wet);
    const auto nearWater = preview.project({}, 1);
    ASSERT_EQ(nearWater.size(), 2u);
    EXPECT_EQ(nearWater.front().site, 0u);
    EXPECT_EQ(nearWater.back().site, 1u);
    preview.isolate(wood);
    preview.enable(wet, false);
    const auto dry = preview.project({}, 1);
    ASSERT_EQ(dry.size(), 1u);
    EXPECT_EQ(dry.front().site, 2u);
}

TEST(EcotopePreviewTest, CamerasFrameKnownAnchorsAndDistinguishRulesSharingAPool) {
    const Luminumbra::TestSupport::ScopedTempFile sim("camera", ".json");
    auto input = Input();
    auto logs = Json::parse(Read(input.files.back()));
    logs.at("ecotopes").front().at("rules") =
        Json::array({Anchor(15, 23), Anchor(15, 3), Anchor(15, 31)});
    Write(sim.Path(), logs.dump());
    input.files = {sim.Path()};
    EcotopePreview preview(input, {0, 0, 1, 1}, 0);
    const auto map = preview.project({}, 2);
    ASSERT_EQ(map.size(), 3u);
    EXPECT_NEAR(map.front().x, 0.485, 1e-12);
    EXPECT_NEAR(map.front().y, 0.71, 1e-12);
    PreviewCamera camera{true, 15.0f / 32, 27.0f / 32, 0};
    const auto walk = preview.project(camera, 2);
    ASSERT_EQ(walk.size(), 2u);
    EXPECT_EQ(walk.front().site, 1u);
    EXPECT_DOUBLE_EQ(walk.front().depth, 24);
    EXPECT_DOUBLE_EQ(walk.front().x, 0.5);
    EXPECT_GT(walk.back().y, walk.front().y);
    EXPECT_EQ(preview.project(camera, 2), walk);
    camera.yawDegrees = 180;
    const auto reversed = preview.project(camera, 2);
    ASSERT_EQ(reversed.size(), 1u);
    EXPECT_EQ(reversed.front().site, 2u);
    EXPECT_EQ(preview.project({}, 2), map);
    preview.isolate(FindLayer(preview, Kind::Rule, "deadwood/forest_floor/1 logs"));
    const auto isolated = preview.project({}, 2);
    ASSERT_EQ(isolated.size(), 1u);
    EXPECT_EQ(isolated.front(), map.at(1));
}
} // namespace
