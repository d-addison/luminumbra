#include "../support/UniqueTempPath.h"
#include "props/PropCodec.h"
#include "world/Ecotope.h"
#include "world/EcotopePreview.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra::World;
using luminumbra::mods::ModTier;
using Json = nlohmann::json;

const std::filesystem::path kRoot = LUMINUMBRA_SOURCE_ROOT;

EcotopeSample Woodland(int, int) {
    EcotopeSample sample;
    sample.biome = 7;
    sample.culture = "forest";
    sample.weights[3] = 255;
    return sample;
}

EcotopeResult Finish(EcotopePlacement placement) {
    while (!placement.done()) {
        const auto attempted = placement.step();
        EXPECT_GT(attempted, 0);
        EXPECT_LE(attempted, EcotopePlacement::candidatesPerStep);
    }
    EXPECT_EQ(placement.step(), 0);
    return placement.result();
}

double DistanceToSpline(std::span<const std::array<double, 2>> spline, double px, double pz) {
    double bestSq = std::numeric_limits<double>::infinity();
    for (std::size_t i = 1; i < spline.size(); ++i) {
        const double ax = spline[i - 1][0];
        const double az = spline[i - 1][1];
        const double dx = spline[i][0] - ax;
        const double dz = spline[i][1] - az;
        const double lenSq = dx * dx + dz * dz;
        const double t = std::clamp(((px - ax) * dx + (pz - az) * dz) / lenSq, 0.0, 1.0);
        const double cx = ax + t * dx - px;
        const double cz = az + t * dz - pz;
        bestSq = std::min(bestSq, cx * cx + cz * cz);
    }
    return std::sqrt(bestSq);
}

bool InsideProtectCone(std::array<double, 2> eye,
                       std::array<double, 2> target,
                       double slope,
                       double px,
                       double pz) {
    const double ax = target[0] - eye[0];
    const double az = target[1] - eye[1];
    const double lenSq = ax * ax + az * az;
    const double ox = px - eye[0];
    const double oz = pz - eye[1];
    const double along = ox * ax + oz * az;
    if (along < 0.0 || along > lenSq) {
        return false;
    }
    const double side = std::abs(ox * (-az) + oz * ax);
    return side <= along * slope;
}

Json MakeVariationSet(const std::string& id, const std::vector<std::string>& parts) {
    Json pool = Json::array();
    for (const auto& part : parts) {
        pool.push_back({{"part", part}, {"weight", 1}});
    }
    return {
        {"id", id},
        {"pool", std::move(pool)},
        {"tint_ramp", {{1, 1, 1}, {1, 1, 1}}},
        {"wear_range", {0, 0}},
        {"scale_range", {1, 1}},
        {"season_ramp", {1, 1, 1, 1}},
    };
}

class EcotopeLandmarksTest : public ::testing::Test {
protected:
    BiomeTable biomes = BiomeTable::Load(kRoot / "data/common/atlas_biomes.json");
    Luminumbra::Authoring::VariationSets pools;

    static ModTier Classify(const std::string& part) {
        if (part == "fern" || part == "tall_reed" || part == "path_stone") {
            return ModTier::ClientCosmetic;
        }
        return ModTier::SimData;
    }

    static EcotopePartBounds DefaultMeasure(const std::string& part) {
        if (part == "lighthouse") {
            return {18.0, 2.0};
        }
        if (part == "pine") {
            return {8.0, 0.5};
        }
        if (part == "shrub") {
            return {1.5, 0.2};
        }
        if (part == "dropped_pack") {
            return {0.4, 0.2};
        }
        if (part == "debris") {
            return {0.2, 0.1};
        }
        if (part == "tall_reed") {
            return {2.5, 0.0};
        }
        if (part == "fern") {
            return {0.4, 0.0};
        }
        if (part == "path_stone") {
            return {0.1, 0.0};
        }
        return {1.0, 0.0};
    }

    void SetUp() override {
        ASSERT_TRUE(biomes.ok());
        const Json doc = {
            {"schema", "luminumbra.variation_set.v1"},
            {"kit_id", "atlas"},
            {"sets",
             Json::array({
                 MakeVariationSet("lighthouse", {"lighthouse"}),
                 MakeVariationSet("trees", {"pine"}),
                 MakeVariationSet("shrubs", {"shrub"}),
                 MakeVariationSet("packs", {"dropped_pack"}),
                 MakeVariationSet("debris", {"debris"}),
                 MakeVariationSet("cover_mixed", {"fern", "tall_reed"}),
                 MakeVariationSet("path_stones", {"path_stone"}),
             })},
            {"bindings", Json::object()},
        };
        const std::set<std::string> known{"lighthouse",
                                          "pine",
                                          "shrub",
                                          "dropped_pack",
                                          "debris",
                                          "fern",
                                          "tall_reed",
                                          "path_stone"};
        pools = Luminumbra::Authoring::LoadVariationSets(
            doc.dump(), "atlas", [&](const std::string& id) { return known.contains(id); });
    }

    EcotopeRules Compile(const std::vector<std::string>& files,
                         const EcotopeRules::Measure& measure = DefaultMeasure) const {
        return EcotopeRules::Compile(files, biomes, pools, Classify, measure);
    }

    void ExpectRefusal(const std::vector<std::string>& files,
                       const std::string& expectedDiagnostic) const {
        try {
            (void)Compile(files);
            FAIL() << "expected invalid_argument containing: " << expectedDiagnostic;
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string(error.what()).find(expectedDiagnostic), std::string::npos)
                << error.what();
        }
    }
};

TEST_F(EcotopeLandmarksTest, ProtectConeAndRadiusExcludeTallScatterAndRestoreOnRemoval) {
    const Json scatterSim = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "headland_sim"},
        {"kit_id", "atlas"},
        {"tier", "sim_data"},
        {"ecotopes",
         Json::array({{
             {"id", "headland"},
             {"biome", "woodland"},
             {"channel", 3},
             {"cultures", {"forest"}},
             {"rules",
              Json::array({
                  {{"pass", 0},
                   {"at", {97, 1}},
                   {"pool", "lighthouse"},
                   {"attempts", 1},
                   {"density", 1},
                   {"requires", Json::array()},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
                  {{"pass", 2},
                   {"pool", "trees"},
                   {"attempts", 28},
                   {"density", 1},
                   {"requires", Json::array()},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
                  {{"pass", 4},
                   {"pool", "shrubs"},
                   {"attempts", 16},
                   {"density", 1},
                   {"requires", Json::array()},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
              })},
         }})},
    };
    const Json scatterCover = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "headland_cover"},
        {"kit_id", "atlas"},
        {"tier", "client_cosmetic"},
        {"ecotopes",
         Json::array({{
             {"id", "understory"},
             {"biome", "woodland"},
             {"channel", 3},
             {"cultures", Json::array()},
             {"rules",
              Json::array({
                  {{"pass", 5},
                   {"pool", "cover_mixed"},
                   {"attempts", 16},
                   {"density", 1},
                   {"requires", Json::array()},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
              })},
         }})},
    };
    const std::array<double, 2> eye{1.0, 1.0};
    const std::array<double, 2> landmark{97.0, 1.0};
    constexpr double slope = 0.25;
    const Json volumes = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "lighthouse_volumes"},
        {"kit_id", "atlas"},
        {"tier", "sim_data"},
        {"ecotopes", Json::array()},
        {"landmarks",
         Json::array({{
             {"id", "lighthouse"},
             {"protect",
              Json::array({
                  {{"eye", {1, 1}}, {"landmark", {97, 1}}, {"slope", slope}, {"max_height_m", 1.5}},
                  {{"center", {97, 1}}, {"radius_m", 14}, {"max_height_m", 1.0}},
              })},
             {"frame", Json::array()},
             {"attract", Json::array()},
         }})},
    };

    constexpr EcotopeWindow window{0, -1, 4, 2};
    const auto baselineRules = Compile({scatterSim.dump(), scatterCover.dump()});
    const auto baselineSim = Finish(baselineRules.server(19, window, Woodland));
    const auto baselineCover =
        Finish(baselineRules.client(19, window, Woodland, baselineSim.authority));

    const auto guardedRules = Compile({scatterSim.dump(), scatterCover.dump(), volumes.dump()});
    EXPECT_NE(baselineRules.authorityIdentity(), guardedRules.authorityIdentity());
    const auto guardedSim = Finish(guardedRules.server(19, window, Woodland));
    const auto guardedCover =
        Finish(guardedRules.client(19, window, Woodland, guardedSim.authority));

    const auto inRadius = [&](int x, int z) {
        const double dx = static_cast<double>(x) - 97.0;
        const double dz = static_cast<double>(z) - 1.0;
        return dx * dx + dz * dz <= 14.0 * 14.0;
    };

    // Baseline had tall trees and tall reeds inside the protect cone before the volume was added.
    std::size_t baselineTallInCone = 0;
    for (const auto& entry : baselineSim.authority) {
        if (entry.placement.part == "pine" &&
            InsideProtectCone(eye, landmark, slope, entry.placement.x, entry.placement.z)) {
            ++baselineTallInCone;
        }
    }
    EXPECT_GT(baselineTallInCone, 10u);

    std::size_t baselineReedsInCone = 0;
    for (const auto& site : baselineCover.cosmetic) {
        if (site.part == "tall_reed" &&
            InsideProtectCone(eye, landmark, slope, site.x, site.z)) {
            ++baselineReedsInCone;
        }
    }
    EXPECT_GT(baselineReedsInCone, 3u);

    // With the protect cone + radius active:
    // - Pass 0 authored lighthouse stays placed (authored takes precedence).
    // - Zero tall trees (> 1.5 m) inside the cone or radius.
    // - Short shrubs (== 1.5 m) remain inside the cone (outside the stricter 1.0 m radius).
    bool sawLighthouse = false;
    std::size_t shrubsInCone = 0;
    std::size_t treesOutside = 0;
    for (const auto& entry : guardedSim.authority) {
        const auto& site = entry.placement;
        const bool inCone = InsideProtectCone(eye, landmark, slope, site.x, site.z);
        const bool inDisc = inRadius(site.x, site.z);
        if (site.part == "lighthouse") {
            sawLighthouse = true;
            EXPECT_EQ(site.pass, EcotopePass::Authored);
            EXPECT_EQ(site.x, 97);
            EXPECT_EQ(site.z, 1);
            continue;
        }
        if (site.part == "pine") {
            EXPECT_FALSE(inCone) << "tall pine inside protect cone at " << site.x << ", " << site.z;
            EXPECT_FALSE(inDisc) << "tall pine inside protect radius at " << site.x << ", "
                                 << site.z;
            ++treesOutside;
        } else if (site.part == "shrub") {
            EXPECT_FALSE(inDisc) << "1.5 m shrub inside 1.0 m protect radius at " << site.x << ", "
                                 << site.z;
            if (inCone) {
                ++shrubsInCone;
            }
        }
    }
    EXPECT_TRUE(sawLighthouse);
    EXPECT_GT(treesOutside, 20u);
    EXPECT_GT(shrubsInCone, 5u);

    // Client ground cover respects server protect volumes: tall_reed (> 1.5 m) removed, fern kept.
    std::size_t fernsInCone = 0;
    for (const auto& site : guardedCover.cosmetic) {
        const bool inCone = InsideProtectCone(eye, landmark, slope, site.x, site.z);
        const bool inDisc = inRadius(site.x, site.z);
        if (site.part == "tall_reed") {
            EXPECT_FALSE(inCone) << "tall_reed inside protect cone at " << site.x << ", " << site.z;
            EXPECT_FALSE(inDisc) << "tall_reed inside protect radius at " << site.x << ", "
                                 << site.z;
        } else if (site.part == "fern" && inCone) {
            ++fernsInCone;
        }
    }
    EXPECT_GT(fernsInCone, 3u);

    // Removing the landmark volume file restores the exact baseline scatter.
    const auto restoredRules = Compile({scatterSim.dump(), scatterCover.dump()});
    EXPECT_EQ(restoredRules.authorityIdentity(), baselineRules.authorityIdentity());
    const auto restoredSim = Finish(restoredRules.server(19, window, Woodland));
    const auto restoredCover =
        Finish(restoredRules.client(19, window, Woodland, restoredSim.authority));
    EXPECT_EQ(restoredSim, baselineSim);
    EXPECT_EQ(restoredCover, baselineCover);

    // Negative control: omitting part bounds conservatively treats unmeasured scatter as tall.
    const auto unmeasuredRules =
        EcotopeRules::Compile({scatterSim.dump(), volumes.dump()}, biomes, pools, Classify);
    const auto unmeasuredSim = Finish(unmeasuredRules.server(19, window, Woodland));
    for (const auto& entry : unmeasuredSim.authority) {
        if (entry.placement.pass == EcotopePass::Authored) {
            continue;
        }
        EXPECT_FALSE(InsideProtectCone(
            eye, landmark, slope, entry.placement.x, entry.placement.z));
    }
}

TEST_F(EcotopeLandmarksTest, FrameVolumeProducesMonotonicDensityGradientTowardVista) {
    const Json forest = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "framed_forest"},
        {"kit_id", "atlas"},
        {"tier", "sim_data"},
        {"ecotopes",
         Json::array({{
             {"id", "canopy"},
             {"biome", "woodland"},
             {"channel", 3},
             {"cultures", {"forest"}},
             {"rules",
              Json::array({
                  {{"pass", 0},
                   {"at", {191, 1}},
                   {"pool", "lighthouse"},
                   {"attempts", 1},
                   {"density", 1},
                   {"requires", Json::array()},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
                  {{"pass", 2},
                   {"pool", "trees"},
                   {"attempts", 48},
                   {"density", 1},
                   {"requires", Json::array()},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
              })},
         }})},
    };
    const Json frameFile = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "vista_frame"},
        {"kit_id", "atlas"},
        {"tier", "sim_data"},
        {"ecotopes", Json::array()},
        {"landmarks",
         Json::array({{
             {"id", "lighthouse"},
             {"protect", Json::array()},
             {"frame",
              Json::array({
                  {{"eye", {0, 0}}, {"landmark", {256, 0}}, {"slope", 0.5}},
              })},
             {"attract", Json::array()},
         }})},
    };

    // x in [128, 256), z in [-96, 96): cone half-width spans 64..128 m across this window.
    constexpr EcotopeWindow window{4, -3, 4, 6};
    const auto bandCounts = [&](const EcotopeResult& res) {
        std::array<unsigned, 5> counts{};
        for (const auto& entry : res.authority) {
            if (entry.placement.part != "pine") {
                continue;
            }
            const int absZ = std::abs(entry.placement.z);
            if (absZ >= 80) {
                continue;
            }
            const auto band = static_cast<std::size_t>(absZ / 16);
            ++counts[band];
        }
        return counts;
    };

    const auto framedRules = Compile({forest.dump(), frameFile.dump()});
    const auto framedResult = Finish(framedRules.server(31, window, Woodland));
    const auto framedBands = bandCounts(framedResult);

    // Authored lighthouse right on the vista centreline (z = 1) still takes precedence.
    const bool hasLighthouse = std::any_of(
        framedResult.authority.begin(),
        framedResult.authority.end(),
        [](const auto& entry) { return entry.placement.part == "lighthouse"; });
    EXPECT_TRUE(hasLighthouse);

    // Strictly monotonic density gradient: count falls monotonically toward the vista (band 0).
    for (std::size_t i = 1; i < framedBands.size(); ++i) {
        EXPECT_GT(framedBands[i], framedBands[i - 1])
            << "band " << i << " (" << framedBands[i] << ") vs band " << (i - 1) << " ("
            << framedBands[i - 1] << ")";
    }
    EXPECT_LT(framedBands.front(), 40u);
    EXPECT_GT(framedBands.back(), 100u);

    // Negative control: removing the frame volume restores dense, unthinned scatter at band 0.
    const auto unframedRules = Compile({forest.dump()});
    const auto unframedResult = Finish(unframedRules.server(31, window, Woodland));
    const auto unframedBands = bandCounts(unframedResult);
    EXPECT_GT(unframedBands.front(), framedBands.front() * 3u);
    EXPECT_GT(unframedBands.front(), 150u);
}

TEST_F(EcotopeLandmarksTest, AttractBreadcrumbsFollowSplineDeterministicallyWithinDeclaredDistance) {
    const std::array<std::array<double, 2>, 3> spline{{{1.0, 1.0}, {65.0, 25.0}, {129.0, 1.0}}};
    const Json simRules = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "lighthouse_trail_sim"},
        {"kit_id", "atlas"},
        {"tier", "sim_data"},
        {"landmarks",
         Json::array({
             {{"id", "lighthouse"},
              {"protect",
               Json::array({
                   {{"eye", {1, 1}}, {"landmark", {129, 1}}, {"slope", 0.25}, {"max_height_m", 1.5}},
               })},
              {"frame",
               Json::array({
                   {{"eye", {1, 1}}, {"landmark", {129, 1}}, {"slope", 0.5}},
               })},
              {"attract",
               Json::array({
                   {{"spline", {{1, 1}, {65, 25}, {129, 1}}}, {"distance_m", 6}},
               })}},
             {{"id", "distant_ruin"},
              {"protect", Json::array()},
              {"frame", Json::array()},
              {"attract",
               Json::array({
                   {{"spline", {{1, -80}, {129, -80}}}, {"distance_m", 4}},
               })}},
         })},
        {"ecotopes",
         Json::array({{
             {"id", "trail"},
             {"biome", "woodland"},
             {"channel", 3},
             {"cultures", {"forest"}},
             {"rules",
              Json::array({
                  {{"pass", 4},
                   {"pool", "packs"},
                   {"attempts", 24},
                   {"density", 1},
                   {"requires",
                    Json::array({{{"field", "attract:landmark"},
                                  {"radius_m", 6},
                                  {"landmark", "lighthouse"}}})},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
                  {{"pass", 4},
                   {"pool", "debris"},
                   {"attempts", 24},
                   {"density", 1},
                   {"requires",
                    Json::array({{{"field", "attract:landmark"},
                                  {"radius_m", 3},
                                  {"landmark", "lighthouse"}}})},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
              })},
         }})},
    };
    const Json coverRules = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "lighthouse_trail_cover"},
        {"kit_id", "atlas"},
        {"tier", "client_cosmetic"},
        {"ecotopes",
         Json::array({{
             {"id", "stones"},
             {"biome", "woodland"},
             {"channel", 3},
             {"cultures", Json::array()},
             {"rules",
              Json::array({
                  {{"pass", 5},
                   {"pool", "path_stones"},
                   {"attempts", 16},
                   {"density", 1},
                   {"requires",
                    Json::array({{{"field", "attract:landmark"},
                                  {"radius_m", 6},
                                  {"landmark", "lighthouse"}}})},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
              })},
         }})},
    };

    constexpr EcotopeWindow window{0, -1, 4, 3};
    const auto compiled = Compile({simRules.dump(), coverRules.dump()});
    const auto run1 = Finish(compiled.server(73, window, Woodland));
    const auto run2 = Finish(compiled.server(73, window, Woodland));
    const auto otherSeed = Finish(compiled.server(74, window, Woodland));
    EXPECT_EQ(run1, run2);
    EXPECT_NE(run1, otherSeed);

    const auto cover1 = Finish(compiled.client(73, window, Woodland, run1.authority));
    const auto cover2 = Finish(compiled.client(73, window, Woodland, run2.authority));
    EXPECT_EQ(cover1, cover2);

    std::size_t packLeg1 = 0;
    std::size_t packLeg2 = 0;
    std::size_t debrisCount = 0;
    for (const auto& entry : run1.authority) {
        const auto& site = entry.placement;
        const double dist = DistanceToSpline(spline, site.x, site.z);
        if (site.part == "dropped_pack") {
            EXPECT_LE(dist, 6.0 + 1e-9) << "pack outside 6 m corridor at " << site.x << ", "
                                        << site.z;
            if (site.x < 65) {
                ++packLeg1;
            } else {
                ++packLeg2;
            }
        } else if (site.part == "debris") {
            EXPECT_LE(dist, 3.0 + 1e-9) << "debris outside 3 m corridor at " << site.x << ", "
                                        << site.z;
            ++debrisCount;
        }
    }
    EXPECT_GT(packLeg1, 3u);
    EXPECT_GT(packLeg2, 3u);
    EXPECT_GT(debrisCount, 3u);

    EXPECT_GT(cover1.cosmetic.size(), 5u);
    for (const auto& site : cover1.cosmetic) {
        EXPECT_EQ(site.part, "path_stone");
        EXPECT_LE(DistanceToSpline(spline, site.x, site.z), 6.0 + 1e-9);
    }

    // Negative control: without any attract spline, attract-requiring rules emit zero breadcrumbs.
    Json noAttract = simRules;
    noAttract.at("landmarks").clear();
    noAttract.at("ecotopes").front().at("rules").front().at("requires").front().erase("landmark");
    noAttract.at("ecotopes").front().at("rules").back().at("requires").front().erase("landmark");
    const auto bare = Compile({noAttract.dump()});
    EXPECT_TRUE(Finish(bare.server(73, window, Woodland)).authority.empty());

    // Negative control: tall scatter in an attract rule is still blocked by the protect cone.
    Json tallAttract = simRules;
    tallAttract.at("ecotopes").front().at("rules") = Json::array({{
        {"pass", 2},
        {"pool", "trees"},
        {"attempts", 48},
        {"density", 1},
        {"requires",
         Json::array({{{"field", "attract:landmark"}, {"radius_m", 6}, {"landmark", "lighthouse"}}})},
        {"excludes", Json::array()},
        {"falloff", Json::array()},
        {"writes", Json::array()},
    }});
    const auto tallRun = Finish(Compile({tallAttract.dump()}).server(73, window, Woodland));
    for (const auto& entry : tallRun.authority) {
        EXPECT_FALSE(InsideProtectCone(
            {1.0, 1.0}, {129.0, 1.0}, 0.25, entry.placement.x, entry.placement.z));
    }
}

TEST_F(EcotopeLandmarksTest, AuthorityPropsUsePropKitV2FootprintExclusionsAndStageIntoDelta) {
    // Asymmetric prop-kit v2 footprint around contact_centroid (3, 0): radius = 2*sqrt(2) ~= 2.828 m.
    const std::array<std::array<double, 2>, 4> footprint{{{1.0, -2.0},
                                                          {5.0, -2.0},
                                                          {5.0, 2.0},
                                                          {1.0, 2.0}}};
    const auto propBounds = EcotopePartBounds::FromPropFootprint(footprint, {3.0, 0.0}, 2.0);
    EXPECT_DOUBLE_EQ(propBounds.heightM, 2.0);
    EXPECT_NEAR(propBounds.footprintRadiusM, std::sqrt(8.0), 1e-12);

    const Json doc = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "prop_exclusion"},
        {"kit_id", "atlas"},
        {"tier", "sim_data"},
        {"landmarks",
         Json::array({{
             {"id", "shrine"},
             {"protect",
              Json::array({
                  {{"center", {1, 1}}, {"radius_m", 10}, {"max_height_m", 1}},
                  {{"eye", {33, 1}}, {"landmark", {97, 1}}, {"slope", 0.25}, {"max_height_m", 1}},
              })},
             {"frame", Json::array()},
             {"attract", Json::array()},
         }})},
        {"ecotopes",
         Json::array({{
             {"id", "clearing"},
             {"biome", "woodland"},
             {"channel", 3},
             {"cultures", {"forest"}},
             {"rules",
              Json::array({{
                  {"pass", 2},
                  {"pool", "trees"},
                  {"attempts", 64},
                  {"density", 1},
                  {"requires", Json::array()},
                  {"excludes", Json::array()},
                  {"falloff", Json::array()},
                  {"writes", Json::array()},
              }})},
         }})},
    };

    const auto withFootprint = Compile(
        {doc.dump()}, [&](const std::string&) { return propBounds; });
    const auto pointOnly = Compile(
        {doc.dump()}, [](const std::string&) { return EcotopePartBounds{2.0, 0.0}; });
    const auto belowCeiling = Compile(
        {doc.dump()}, [&](const std::string&) {
            return EcotopePartBounds::FromPropFootprint(footprint, {3.0, 0.0}, 1.0);
        });

    EXPECT_NE(withFootprint.authorityIdentity(), pointOnly.authorityIdentity());

    constexpr EcotopeWindow window{-1, -1, 4, 2};
    const auto fpResult = Finish(withFootprint.server(11, window, Woodland));
    const auto ptResult = Finish(pointOnly.server(11, window, Woodland));
    const auto lowResult = Finish(belowCeiling.server(11, window, Woodland));

    const auto inDiscBand = [](const EcotopeAuthoritySite& entry, double lo, double hi) {
        const double dx = static_cast<double>(entry.placement.x) - 1.0;
        const double dz = static_cast<double>(entry.placement.z) - 1.0;
        const double d = std::sqrt(dx * dx + dz * dz);
        return d > lo && d <= hi;
    };
    const auto inConeIntrusion = [&](const EcotopeAuthoritySite& entry) {
        const double px = static_cast<double>(entry.placement.x);
        const double pz = static_cast<double>(entry.placement.z);
        if (InsideProtectCone({33.0, 1.0}, {97.0, 1.0}, 0.25, px, pz)) {
            return false;
        }
        const double ox = px - 33.0;
        const double oz = pz - 1.0;
        if (ox < 0.0 || ox > 64.0) {
            return false;
        }
        const double perpDist = (std::abs(oz) - ox * 0.25) / std::sqrt(1.0 + 0.25 * 0.25);
        return perpDist > 0.0 && perpDist <= propBounds.footprintRadiusM;
    };

    // With prop-kit v2 footprint exclusion, zero authority props intrude into either protect volume.
    for (const auto& entry : fpResult.authority) {
        const double dx = static_cast<double>(entry.placement.x) - 1.0;
        const double dz = static_cast<double>(entry.placement.z) - 1.0;
        EXPECT_GT(std::sqrt(dx * dx + dz * dz), 10.0 + propBounds.footprintRadiusM - 1e-9);
        EXPECT_FALSE(inConeIntrusion(entry))
            << "footprint intruded into protect cone at " << entry.placement.x << ", "
            << entry.placement.z;
    }

    // Negative control: point-only (no footprint exclusion) places props in both intrusion bands.
    const bool pointInDiscBand = std::any_of(
        ptResult.authority.begin(),
        ptResult.authority.end(),
        [&](const auto& entry) {
            return inDiscBand(entry, 10.0, 10.0 + propBounds.footprintRadiusM);
        });
    const bool pointInConeBand =
        std::any_of(ptResult.authority.begin(), ptResult.authority.end(), inConeIntrusion);
    EXPECT_TRUE(pointInDiscBand);
    EXPECT_TRUE(pointInConeBand);

    // Negative control: height <= max_height_m keeps all 512 sites even with footprint exclusion.
    EXPECT_EQ(lowResult.authority.size(), 512u);

    // Accepted authority props stage cleanly into prop-kit v2 Props::Delta and Props::Apply.
    ASSERT_FALSE(fpResult.authority.empty());
    namespace Props = Luminumbra::Props;
    Props::State state;
    state.allocator = 100;
    state.identity.authority = Props::Digest(std::to_string(withFootprint.authorityIdentity()));
    state.identity.baseline = Props::Digest("baseline");
    state.identity.simulation = Props::Digest("simulation");
    state.identity.scripts = Props::Digest("");
    Props::Defaults defaults;
    defaults.baseline = state.identity.baseline;
    defaults.parts[{"atlas", "pine"}][Props::Tag::Body][0] = {50000, 0, 0, 0, 0};
    Props::Delta delta;
    delta.identity = state.identity;
    delta.base = state.sequence;
    delta.sequence = state.sequence + 1;
    delta.tick = state.tick + 1;
    delta.allocator = state.allocator;
    ASSERT_TRUE(fpResult.authority.front().stage(delta, defaults, 0, 1));
    EXPECT_TRUE(Props::Apply(state, Props::EncodeDelta(delta), defaults));
    ASSERT_EQ(state.roots.size(), 1u);
    EXPECT_EQ(state.roots.front().creation.part, "pine");
}

TEST_F(EcotopeLandmarksTest, LuauParityTierIsolationPreviewAndRefusals) {
    const Json jsonDoc = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "beacon"},
        {"kit_id", "atlas"},
        {"tier", "sim_data"},
        {"landmarks",
         Json::array({{
             {"id", "lighthouse"},
             {"protect",
              Json::array({
                  {{"eye", {1, 1}}, {"landmark", {65, 1}}, {"slope", 0.25}, {"max_height_m", 1.5}},
              })},
             {"frame",
              Json::array({
                  {{"eye", {1, 1}}, {"landmark", {65, 1}}, {"slope", 0.5}},
              })},
             {"attract",
              Json::array({
                  {{"spline", {{1, 1}, {33, 9}, {65, 1}}}, {"distance_m", 6}},
              })},
         }})},
        {"ecotopes",
         Json::array({{
             {"id", "coast"},
             {"biome", "woodland"},
             {"channel", 3},
             {"cultures", {"forest"}},
             {"rules",
              Json::array({
                  {{"pass", 4},
                   {"pool", "packs"},
                   {"attempts", 16},
                   {"density", 1},
                   {"requires",
                    Json::array({{{"field", "attract:landmark"},
                                  {"radius_m", 6},
                                  {"landmark", "lighthouse"}}})},
                   {"excludes", Json::array()},
                   {"falloff", Json::array()},
                   {"writes", Json::array()}},
              })},
         }})},
    };
    const std::string luauSource = R"(
        local beacon = ecotope.landmark {
            id = "lighthouse",
            protect = {
                { eye = {1, 1}, landmark = {65, 1}, slope = 0.25, max_height_m = 1.5 },
            },
            frame = {
                { eye = {1, 1}, landmark = {65, 1}, slope = 0.5 },
            },
            attract = {
                { spline = { {1, 1}, {33, 9}, {65, 1} }, distance_m = 6 },
            },
        }
        local crumbs = ecotope.rule {
            pass = 4, pool = "packs", attempts = 16, density = 1,
            requires = {
                { field = "attract:landmark", radius_m = 6, landmark = "lighthouse" },
            },
        }
        return ecotope.file {
            id = "beacon", kit_id = "atlas", tier = "sim_data",
            landmarks = { beacon },
            ecotopes = {
                { id = "coast", biome = "woodland", channel = 3,
                  cultures = { "forest" }, rules = { crumbs } },
            },
        }
    )";

    const std::array<std::filesystem::path, 1> luauPaths{std::filesystem::path("beacon.luau")};
    const auto fromLuau = EcotopeRules::Load(
        luauPaths,
        biomes,
        pools,
        Classify,
        [&](const std::filesystem::path&, std::string& bytes) {
            bytes = luauSource;
            return true;
        },
        DefaultMeasure);
    const auto fromJson = Compile({jsonDoc.dump()});
    ASSERT_EQ(fromLuau.canonicalFiles().size(), 1u);
    ASSERT_EQ(fromJson.canonicalFiles().size(), 1u);
    EXPECT_EQ(fromLuau.canonicalFiles().front(), fromJson.canonicalFiles().front());
    EXPECT_EQ(fromLuau.authorityIdentity(), fromJson.authorityIdentity());
    constexpr EcotopeWindow window{0, -1, 3, 2};
    EXPECT_EQ(Finish(fromLuau.server(9, window, Woodland)),
              Finish(fromJson.server(9, window, Woodland)));

    // Client-tier landmark volumes never perturb server placement or authority identity.
    const Json clientLandmark = {
        {"schema", "luminumbra.ecotope.v1"},
        {"id", "client_vista"},
        {"kit_id", "atlas"},
        {"tier", "client_cosmetic"},
        {"ecotopes", Json::array()},
        {"landmarks",
         Json::array({{
             {"id", "client_only_beacon"},
             {"protect",
              Json::array({
                  {{"center", {17, 1}}, {"radius_m", 100}, {"max_height_m", 0}},
              })},
             {"frame", Json::array()},
             {"attract", Json::array()},
         }})},
    };
    const auto withClientLandmark = Compile({jsonDoc.dump(), clientLandmark.dump()});
    EXPECT_EQ(withClientLandmark.authorityIdentity(), fromJson.authorityIdentity());
    EXPECT_EQ(Finish(withClientLandmark.server(9, window, Woodland)),
              Finish(fromJson.server(9, window, Woodland)));

    // Descriptions expose attract:landmark so preview layer filtering picks it up automatically.
    ASSERT_EQ(fromJson.descriptions().size(), 1u);
    const auto& fields = fromJson.descriptions().front().fields;
    EXPECT_NE(std::find(fields.begin(), fields.end(), "attract:landmark"), fields.end());

    // EcotopePreview integrates landmark volumes and part bounds with headless parity.
    const Luminumbra::TestSupport::ScopedTempFile tempRule("landmark_rule", ".json");
    {
        std::ofstream out(tempRule.Path(), std::ios::binary);
        out << jsonDoc.dump();
        out.close();
        ASSERT_TRUE(out);
    }
    EcotopePreviewInput previewInput;
    previewInput.files = {tempRule.Path()};
    previewInput.biomes = biomes;
    previewInput.pools = pools;
    previewInput.classify = Classify;
    previewInput.sample = Woodland;
    previewInput.measure = DefaultMeasure;
    EcotopePreview preview(std::move(previewInput), window, 9);
    const auto headless = Finish(fromJson.server(9, window, Woodland));
    ASSERT_EQ(preview.sites().size(), headless.authority.size());
    for (std::size_t i = 0; i < headless.authority.size(); ++i) {
        EXPECT_EQ(preview.sites().at(i).placement, headless.authority.at(i).placement);
    }
    const bool hasAttractLayer = std::any_of(
        preview.layers().begin(), preview.layers().end(), [](const PreviewLayer& layer) {
            return layer.kind == PreviewLayer::Kind::Field && layer.name == "attract:landmark";
        });
    EXPECT_TRUE(hasAttractLayer);

    // Malformed landmark volumes and cross-tier references are refused with diagnostics.
    Json bad = jsonDoc;
    bad.at("landmarks").front().at("protect").front()["slope"] = 0;
    ExpectRefusal({bad.dump()}, "slope must be positive");

    bad = jsonDoc;
    bad.at("landmarks").front().at("protect").front()["landmark"] = {1, 1};
    ExpectRefusal({bad.dump()}, "eye and target must differ");

    bad = jsonDoc;
    bad.at("landmarks").front().at("attract").front()["spline"] = {{1, 1}, {1, 1}};
    ExpectRefusal({bad.dump()}, "degenerate attract spline segment");

    bad = jsonDoc;
    bad.at("landmarks").front().at("attract").front()["distance_m"] = 0;
    ExpectRefusal({bad.dump()}, "distance_m must be positive");

    bad = jsonDoc;
    bad.at("ecotopes").front().at("rules").front()["writes"] = {"attract:landmark"};
    ExpectRefusal({bad.dump()}, "cannot write attract:landmark");

    bad = jsonDoc;
    bad.at("ecotopes").front().at("rules").front()["requires"] =
        Json::array({{{"field", "near:log"}, {"radius_m", 6}, {"landmark", "lighthouse"}}});
    ExpectRefusal({bad.dump()}, "landmark filter requires attract:landmark");

    bad = jsonDoc;
    bad.at("ecotopes").front().at("rules").front()["requires"] =
        Json::array({{{"field", "attract:landmark"}, {"radius_m", 6}, {"landmark", "missing"}}});
    ExpectRefusal({bad.dump()}, "unknown attract landmark");

    // A sim_data rule cannot reference a client_cosmetic landmark.
    Json crossTierClient = clientLandmark;
    crossTierClient.at("landmarks").front()["attract"] =
        Json::array({{{"spline", {{1, 1}, {33, 1}}}, {"distance_m", 4}}});
    bad = jsonDoc;
    bad.at("ecotopes").front().at("rules").front()["requires"] = Json::array(
        {{{"field", "attract:landmark"}, {"radius_m", 4}, {"landmark", "client_only_beacon"}}});
    ExpectRefusal({bad.dump(), crossTierClient.dump()}, "cannot reference client_cosmetic landmark");

    // Duplicate landmark ID across files is refused.
    Json dup = clientLandmark;
    dup.at("landmarks").front()["id"] = "lighthouse";
    ExpectRefusal({jsonDoc.dump(), dup.dump()}, "duplicate landmark");

    // Malformed prop-kit v2 footprint is refused.
    const std::array<std::array<double, 2>, 2> tooFew{{{0.0, 0.0}, {1.0, 0.0}}};
    EXPECT_THROW((void)EcotopePartBounds::FromPropFootprint(tooFew, {0.0, 0.0}, 1.0),
                 std::invalid_argument);
    const std::array<std::array<double, 2>, 3> validTri{{{0.0, 0.0}, {1.0, 0.0}, {0.0, 1.0}}};
    EXPECT_THROW((void)EcotopePartBounds::FromPropFootprint(validTri, {0.0, 0.0}, -0.1),
                 std::invalid_argument);
    EXPECT_THROW(
        (void)EcotopePartBounds::FromPropFootprint(
            validTri, {std::numeric_limits<double>::quiet_NaN(), 0.0}, 1.0),
        std::invalid_argument);
}
} // namespace
