#include "../support/UniqueTempPath.h"
#include "world/EcotopeGraph.h"
#include "world/EcotopePreview.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra::World;
using luminumbra::mods::ModTier;
using Json = nlohmann::json;
namespace fs = std::filesystem;

const fs::path kFixtures = fs::path(LUMINUMBRA_SOURCE_ROOT) / "test/fixtures/world_content";
constexpr EcotopeWindow kPreviewRegion{-2, -1, 4, 3};

std::string ReadFixture(const fs::path& path) {
    std::string bytes;
    if (!ReadWorldgenFile(path, bytes)) {
        throw std::runtime_error("missing fixture " + path.string());
    }
    return bytes;
}

void WriteText(const fs::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary);
    file << bytes;
    file.close();
    ASSERT_TRUE(file);
}

ModTier Classify(const std::string& part) {
    return part == "fern" || part == "moss" ? ModTier::ClientCosmetic : ModTier::SimData;
}

EcotopeSample Forest(int, int) {
    EcotopeSample sample;
    sample.biome = 7;
    sample.culture = "forest";
    sample.weights.at(3) = 255;
    return sample;
}

EcotopeResult Finish(EcotopePlacement placement) {
    while (!placement.done()) {
        placement.step();
    }
    return placement.result();
}

Json& RulesOf(Json& file) {
    return file.at("ecotopes").front().at("rules");
}

std::string CaptureInvalidArg(const auto& fn) {
    try {
        fn();
    } catch (const std::invalid_argument& error) {
        return error.what();
    }
    return {};
}

class EcotopeGraphTest : public ::testing::Test {
protected:
    BiomeTable biomes = BiomeTable::Load(kFixtures / "ecotope_biomes.json");
    Luminumbra::Authoring::VariationSets pools;
    std::string simText;
    std::string coverText;

    void SetUp() override {
        ASSERT_TRUE(biomes.ok());
        const std::string sets = ReadFixture(kFixtures / "ecotope_pools.json");
        pools = Luminumbra::Authoring::LoadVariationSets(sets, "atlas", [](const std::string& id) {
            return id == "logs" || id == "mushrooms" || id == "fern" || id == "moss";
        });
        simText = ReadFixture(kFixtures / "ecotope.json");
        coverText = ReadFixture(kFixtures / "ecotope_cover.json");
    }

    EcotopePreviewInput PreviewInput() const {
        EcotopePreviewInput input;
        input.files = {kFixtures / "ecotope.json", kFixtures / "ecotope_cover.json"};
        input.biomes = biomes;
        input.pools = pools;
        input.classify = Classify;
        input.sample = Forest;
        return input;
    }

    void ExpectSameIrRefusal(const EcotopeGraph& graph, const std::string& irJson) const {
        const std::string expected = CaptureInvalidArg([&] {
            const std::array<std::string, 1> files{irJson};
            (void)EcotopeRules::Compile(files, biomes, pools, Classify);
        });
        ASSERT_FALSE(expected.empty()) << "IR admission unexpectedly succeeded";
        const std::string actual =
            CaptureInvalidArg([&] { (void)graph.compile(biomes, pools, Classify); });
        EXPECT_EQ(actual, expected);
    }
};

TEST_F(EcotopeGraphTest, CompileIsDeterministicAndLayoutSidecarNeverAffectsIrHash) {
    auto graph = EcotopeGraph::FromEcotopeJson(simText);
    graph.layout.nodes.emplace("e0_r0_out", EcotopeNodeLayout{12.5, -40.0, false});
    graph.layout.nodes.emplace("e0_r1_pool", EcotopeNodeLayout{320.0, 18.25, true});
    graph.layout.comments.push_back({"note_one", "Deadwood cluster", 0.0, 0.0, 200.0, 100.0});

    const std::string irFirst = graph.compileToIr();
    const std::string irSecond = graph.compileToIr();
    EXPECT_EQ(irFirst, irSecond);
    const std::string hashFirst = graph.irHash();
    EXPECT_EQ(hashFirst, EcotopeGraph::HashIr(irFirst));
    const auto compiledFirst = graph.compile(biomes, pools, Classify);

    // Round-trip graph JSON including layout sidecar.
    const auto reloaded = EcotopeGraph::FromJson(graph.toJson(true));
    EXPECT_EQ(reloaded, graph);
    EXPECT_EQ(reloaded.compileToIr(), irFirst);
    EXPECT_EQ(reloaded.irHash(), hashFirst);

    // Mutate layout coordinates, collapsed state, and comments via standalone sidecar JSON.
    const std::string sidecarBefore = graph.layoutToJson();
    auto moved = graph;
    moved.applyLayoutJson(R"({
        "nodes": {
            "e0_r0_out": {"x": 999.5, "y": 512.0, "collapsed": true},
            "e0_r1_pool": {"x": -420.0, "y": 88.0, "collapsed": false}
        },
        "comments": [
            {"id": "note_two", "text": "Moved comment", "x": 50.0, "y": -25.0, "width": 400.0, "height": 220.0}
        ]
    })");
    EXPECT_NE(moved.layoutToJson(), sidecarBefore);
    EXPECT_EQ(moved.toJson(false), graph.toJson(false));
    EXPECT_EQ(moved.compileToIr(), irFirst);
    EXPECT_EQ(moved.irHash(), hashFirst);
    const auto compiledMoved = moved.compile(biomes, pools, Classify);
    EXPECT_TRUE(std::ranges::equal(compiledFirst.canonicalFiles(), compiledMoved.canonicalFiles()));
    EXPECT_EQ(compiledFirst.authorityIdentity(), compiledMoved.authorityIdentity());
}

TEST_F(EcotopeGraphTest, RoundTripsEveryExistingF1FixtureWithExactIrHash) {
    const std::array<std::string, 2> fixtureTexts{simText, coverText};
    for (const auto& text : fixtureTexts) {
        const std::array<std::string, 1> rawFiles{text};
        const auto direct = EcotopeRules::Compile(rawFiles, biomes, pools, Classify);
        ASSERT_EQ(direct.canonicalFiles().size(), 1u);
        const std::string directIr = direct.canonicalFiles().front();
        const std::string directHash = EcotopeGraph::HashIr(directIr);

        const auto lifted = EcotopeGraph::FromEcotopeJson(text);
        const auto reparsed = EcotopeGraph::FromJson(lifted.toJson(true));
        const std::string roundTripIr = reparsed.compileToIr();
        EXPECT_EQ(roundTripIr, directIr);
        EXPECT_EQ(EcotopeGraph::HashIr(roundTripIr), directHash);

        const auto admitted = reparsed.compile(biomes, pools, Classify);
        ASSERT_EQ(admitted.canonicalFiles().size(), 1u);
        EXPECT_EQ(admitted.canonicalFiles().front(), directIr);
        EXPECT_EQ(admitted.authorityIdentity(), direct.authorityIdentity());

        // Lift a second time from the compiled IR and prove stability.
        const auto relifted = EcotopeGraph::FromEcotopeJson(roundTripIr);
        EXPECT_EQ(relifted.compileToIr(), directIr);
        EXPECT_EQ(relifted.irHash(), directHash);
    }

    // Combined multi-file admission from graphs matches loading the fixture files directly.
    const std::array<fs::path, 2> paths{kFixtures / "ecotope.json",
                                        kFixtures / "ecotope_cover.json"};
    const auto directCombined = EcotopeRules::Load(paths, biomes, pools, Classify);
    const std::array<EcotopeGraph, 2> graphs{EcotopeGraph::FromEcotopeJson(simText),
                                             EcotopeGraph::FromEcotopeJson(coverText)};
    const auto graphCombined = EcotopeGraph::Compile(graphs, biomes, pools, Classify);
    EXPECT_TRUE(
        std::ranges::equal(directCombined.canonicalFiles(), graphCombined.canonicalFiles()));
    EXPECT_EQ(directCombined.authorityIdentity(), graphCombined.authorityIdentity());

    constexpr EcotopeWindow window{-1, 0, 2, 1};
    const auto directServer = Finish(directCombined.server(17, window, Forest));
    const auto graphServer = Finish(graphCombined.server(17, window, Forest));
    EXPECT_EQ(directServer, graphServer);
    const auto directClient =
        Finish(directCombined.client(17, window, Forest, directServer.authority));
    const auto graphClient =
        Finish(graphCombined.client(17, window, Forest, graphServer.authority));
    EXPECT_EQ(directClient, graphClient);

    // Lowered Luau fixture canonical IR also round-trips byte-identically.
    const std::array<fs::path, 1> luauPath{kFixtures / "ecotope.luau"};
    const auto fromLuau = EcotopeRules::Load(luauPath, biomes, pools, Classify);
    ASSERT_EQ(fromLuau.canonicalFiles().size(), 1u);
    const auto luauGraph = EcotopeGraph::FromEcotopeJson(fromLuau.canonicalFiles().front());
    EXPECT_EQ(luauGraph.compileToIr(), fromLuau.canonicalFiles().front());
    EXPECT_EQ(luauGraph.irHash(), EcotopeGraph::HashIr(fromLuau.canonicalFiles().front()));
}

TEST_F(EcotopeGraphTest, RoundTripsAuthoredAnchorsFalloffHaloAndMultiEcotopeFiles) {
    Json doc = Json::parse(simText);
    auto& firstEcoRules = doc.at("ecotopes").front().at("rules");
    firstEcoRules.back()["pass"] = 0;
    firstEcoRules.back()["at"] = Json::array({-1, 1});
    firstEcoRules.back()["attempts"] = 1;
    firstEcoRules.back()["density"] = 1.0;
    firstEcoRules.back()["writes"] = Json::array({"near:log", "trodden"});
    firstEcoRules.front()["density"] = -0.0;
    firstEcoRules.front()["excludes"] = Json::array({{{"pool", "logs"}, {"radius_m", 12}}});
    firstEcoRules.front()["falloff"] = Json::array({{{"field", "trodden"}, {"radius_m", 80}}});

    Json secondEco = doc.at("ecotopes").front();
    secondEco["id"] = "edge_thicket";
    secondEco["cultures"] = Json::array();
    secondEco["rules"] = Json::array({firstEcoRules.back()});
    doc.at("ecotopes").push_back(secondEco);

    const std::array<std::string, 1> raw{doc.dump()};
    const auto direct = EcotopeRules::Compile(raw, biomes, pools, Classify);
    const auto lifted = EcotopeGraph::FromEcotopeJson(doc.dump(2));
    const auto reloaded = EcotopeGraph::FromJson(lifted.toJson(false));
    EXPECT_EQ(reloaded.compileToIr(), direct.canonicalFiles().front());
    EXPECT_EQ(reloaded.irHash(), EcotopeGraph::HashIr(direct.canonicalFiles().front()));
    EXPECT_EQ(reloaded.compile(biomes, pools, Classify).authorityIdentity(),
              direct.authorityIdentity());
}

TEST_F(EcotopeGraphTest, RefusesCyclesWithClearDiagnostics) {
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        graph.edges.push_back({"e0_r0_out", "order", "e0_r0_out", "after"});
        const std::string err = CaptureInvalidArg([&] { (void)graph.compileToIr(); });
        EXPECT_NE(err.find("cycle"), std::string::npos) << err;
        EXPECT_NE(err.find("e0_r0_out -> e0_r0_out"), std::string::npos) << err;
    }
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        graph.edges.push_back({"e0_r0_out", "order", "e0_r1_out", "after"});
        graph.edges.push_back({"e0_r1_out", "order", "e0_r0_out", "after"});
        const std::string err = CaptureInvalidArg([&] { (void)graph.compileToIr(); });
        EXPECT_NE(err.find("cycle"), std::string::npos) << err;
        EXPECT_NE(err.find("e0_r0_out"), std::string::npos) << err;
        EXPECT_NE(err.find("e0_r1_out"), std::string::npos) << err;
    }
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        graph.edges.push_back({"e0_r0_pass", "order", "e0_r1_pass", "after"});
        graph.edges.push_back({"e0_r1_pass", "order", "e0_r0_out", "after"});
        graph.edges.push_back({"e0_r0_out", "order", "e0_r0_pass", "after"});
        const std::string err = CaptureInvalidArg([&] { (void)graph.compileToIr(); });
        EXPECT_NE(err.find("cycle"), std::string::npos) << err;
    }
    {
        // Even a cycle formed over mismatched data ports reports the cycle cleanly.
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        graph.edges.push_back({"e0_r0_pool", "pool", "e0_r1_pool", "pool"});
        graph.edges.push_back({"e0_r1_pool", "pool", "e0_r0_pool", "pool"});
        const std::string err = CaptureInvalidArg([&] { (void)graph.compileToIr(); });
        EXPECT_NE(err.find("cycle"), std::string::npos) << err;
    }
}

TEST_F(EcotopeGraphTest, RefusesInvalidGraphsWithExactIrAdmissionMessages) {
    // Unknown variation pool.
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).front()["pool"] = "missing";
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Unknown halo pool predicate.
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).front()["requires"] = Json::array({{{"pool", "missing"}, {"radius_m", 4}}});
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Halo-exceeding rule without an influence field (requires).
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).front()["requires"] = Json::array({{{"pool", "logs"}, {"radius_m", 33}}});
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        const std::string err =
            CaptureInvalidArg([&] { (void)graph.compile(biomes, pools, Classify); });
        EXPECT_NE(err.find("32 m"), std::string::npos) << err;
        EXPECT_NE(err.find("influence field"), std::string::npos) << err;
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Halo-exceeding rule without an influence field (excludes).
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).front()["excludes"] = Json::array({{{"pool", "logs"}, {"radius_m", 33}}});
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Falloff targeting a pool instead of an influence field.
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).front()["falloff"] = Json::array({{{"pool", "logs"}, {"radius_m", 12}}});
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Influence read in pass 2, written in pass 4.
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).back()["pass"] = 4;
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Tier mismatch.
    {
        Json ir = Json::parse(simText);
        ir["tier"] = "client_cosmetic";
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Out-of-range density.
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).front()["density"] = 2.0;
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Missing authored position on pass 0.
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).back()["pass"] = 0;
        RulesOf(ir).back()["attempts"] = 1;
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Even authored coordinate.
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).back()["pass"] = 0;
        RulesOf(ir).back()["attempts"] = 1;
        RulesOf(ir).back()["at"] = Json::array({2, 1});
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Unknown influence field.
    {
        Json ir = Json::parse(simText);
        RulesOf(ir).back()["writes"] = Json::array({"bogus"});
        const auto graph = EcotopeGraph::FromEcotopeJson(ir.dump());
        ExpectSameIrRefusal(graph, ir.dump());
    }
    // Combined candidate budget > 64 across two graphs.
    {
        Json coverOver = Json::parse(coverText);
        RulesOf(coverOver).front()["attempts"] = 17;
        const std::array<std::string, 2> rawFiles{simText, coverOver.dump()};
        const std::string expected = CaptureInvalidArg(
            [&] { (void)EcotopeRules::Compile(rawFiles, biomes, pools, Classify); });
        ASSERT_FALSE(expected.empty());
        const std::array<EcotopeGraph, 2> graphs{EcotopeGraph::FromEcotopeJson(simText),
                                                 EcotopeGraph::FromEcotopeJson(coverOver.dump())};
        const std::string actual = CaptureInvalidArg(
            [&] { (void)EcotopeGraph::Compile(graphs, biomes, pools, Classify); });
        EXPECT_EQ(actual, expected);
    }
}

TEST_F(EcotopeGraphTest, RefusesMalformedWiringMissingInputsAndBadLayout) {
    const auto dropEdge = [](EcotopeGraph& graph, const std::string& to, const std::string& port) {
        std::erase_if(graph.edges, [&](const EcotopeGraphEdge& edge) {
            return edge.to == to && edge.toPort == port;
        });
    };

    // Missing required pool input.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        dropEdge(graph, "e0_r0_out", "pool");
        EXPECT_NE(CaptureInvalidArg([&] {
                      (void)graph.compileToIr();
                  }).find("missing required input pool"),
                  std::string::npos);
    }
    // Missing required density input.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        dropEdge(graph, "e0_r0_out", "density");
        EXPECT_NE(CaptureInvalidArg([&] {
                      (void)graph.compileToIr();
                  }).find("missing required input density"),
                  std::string::npos);
    }
    // Missing required pass input.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        dropEdge(graph, "e0_r0_out", "pass");
        EXPECT_NE(CaptureInvalidArg([&] {
                      (void)graph.compileToIr();
                  }).find("missing required input pass"),
                  std::string::npos);
    }
    // Edge referencing unknown source node.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        graph.edges.push_back({"ghost", "pool", "e0_r0_out", "pool"});
        EXPECT_NE(CaptureInvalidArg([&] { (void)graph.compileToIr(); }).find("unknown source node"),
                  std::string::npos);
    }
    // Mismatched port types.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        dropEdge(graph, "e0_r0_out", "pool");
        graph.edges.push_back({"e0_r0_density", "density", "e0_r0_out", "pool"});
        EXPECT_NE(CaptureInvalidArg([&] { (void)graph.compileToIr(); }).find("pool node output"),
                  std::string::npos);
    }
    // Duplicate node id.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        graph.nodes.push_back(graph.nodes.front());
        EXPECT_NE(CaptureInvalidArg([&] {
                      (void)graph.compileToIr();
                  }).find("duplicate ecotope graph node"),
                  std::string::npos);
    }
    // Duplicate edge.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        graph.edges.push_back(graph.edges.front());
        EXPECT_NE(CaptureInvalidArg([&] {
                      (void)graph.compileToIr();
                  }).find("duplicate ecotope graph edge"),
                  std::string::npos);
    }
    // Conflicting culture_filter inputs within one ecotope.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        dropEdge(graph, "e0_r1_out", "cultures");
        EXPECT_NE(CaptureInvalidArg([&] {
                      (void)graph.compileToIr();
                  }).find("conflicting culture_filter"),
                  std::string::npos);
    }
    // Non-contiguous rule indices.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        for (auto& node : graph.nodes) {
            if (node.id == "e0_r1_out") {
                node.index = 3;
            }
        }
        EXPECT_NE(CaptureInvalidArg([&] { (void)graph.compileToIr(); }).find("contiguous"),
                  std::string::npos);
    }
    // Negative comment dimensions rejected in layout sidecar.
    {
        auto graph = EcotopeGraph::FromEcotopeJson(simText);
        EXPECT_THROW(
            graph.applyLayoutJson(
                R"({"comments":[{"id":"c1","text":"bad","x":0,"y":0,"width":-1,"height":10}]})"),
            std::invalid_argument);
    }
}

TEST_F(EcotopeGraphTest, PreviewEvaluatesGraphsDeterministicallyAndIgnoresLayoutEdits) {
    const auto input = PreviewInput();
    auto simGraph = EcotopeGraph::FromEcotopeJson(simText);
    const auto coverGraph = EcotopeGraph::FromEcotopeJson(coverText);
    const std::array<EcotopeGraph, 2> graphs{simGraph, coverGraph};

    EcotopePreview fromFiles(input, kPreviewRegion, 17);
    auto fromGraphs = EcotopePreview::FromGraphs(graphs, input, kPreviewRegion, 17);

    EXPECT_TRUE(std::ranges::equal(fromGraphs.canonicalFiles(), fromFiles.canonicalFiles()));
    EXPECT_EQ(fromGraphs.sites(), fromFiles.sites());

    fromGraphs.scrub(42);
    fromFiles.scrub(42);
    EXPECT_EQ(fromGraphs.sites(), fromFiles.sites());

    // Layout-only graph edits return false without altering sites.
    simGraph.layout.nodes.emplace("e0_r0_out", EcotopeNodeLayout{250.0, 125.0, true});
    const auto sitesBefore = fromGraphs.sites();
    EXPECT_FALSE(fromGraphs.applyGraphs(std::array<EcotopeGraph, 2>{simGraph, coverGraph}));
    EXPECT_EQ(fromGraphs.sites(), sitesBefore);

    // Invalid graph update throws without corrupting the last good preview.
    auto badGraph = simGraph;
    badGraph.edges.push_back({"e0_r0_out", "order", "e0_r0_out", "after"});
    EXPECT_NE(CaptureInvalidArg([&] {
                  (void)fromGraphs.applyGraphs(std::array<EcotopeGraph, 2>{badGraph, coverGraph});
              }).find("cycle"),
              std::string::npos);
    EXPECT_EQ(fromGraphs.sites(), sitesBefore);

    // Rule parameter edit updates sites deterministically and returns true.
    for (auto& node : simGraph.nodes) {
        if (node.id == "e0_r1_density") {
            node.density = 0.25;
        }
    }
    EXPECT_TRUE(fromGraphs.applyGraphs(std::array<EcotopeGraph, 2>{simGraph, coverGraph}));
    EXPECT_NE(fromGraphs.sites(), sitesBefore);

    // File-backed preview transparently loads graph JSON files and ignores layout-only saves.
    const Luminumbra::TestSupport::ScopedTempFile simFile("ecotope_graph", ".json");
    auto diskGraph = EcotopeGraph::FromEcotopeJson(simText);
    WriteText(simFile.Path(), diskGraph.toJson(true));
    auto fileInput = input;
    fileInput.files = {simFile.Path(), kFixtures / "ecotope_cover.json"};
    EcotopePreview diskPreview(fileInput, kPreviewRegion, 17);
    const auto diskSites = diskPreview.sites();
    EXPECT_EQ(diskSites, EcotopePreview(input, kPreviewRegion, 17).sites());

    diskGraph.layout.nodes.emplace("e0_r1_pool", EcotopeNodeLayout{500.0, 300.0, false});
    WriteText(simFile.Path(), diskGraph.toJson(true));
    EXPECT_FALSE(diskPreview.reload());
    EXPECT_EQ(diskPreview.sites(), diskSites);

    for (auto& node : diskGraph.nodes) {
        if (node.id == "e0_r1_density") {
            node.density = 0.5;
        }
    }
    WriteText(simFile.Path(), diskGraph.toJson(true));
    EXPECT_TRUE(diskPreview.reload());
    EXPECT_NE(diskPreview.sites(), diskSites);
}

} // namespace
