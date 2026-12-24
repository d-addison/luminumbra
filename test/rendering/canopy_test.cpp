#include "canopy_fixture.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <gtest/gtest.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <vector>

namespace CanopyTest {
namespace {
using namespace Luminumbra::Rendering;

template<class Check>
void Refuses(const char* invariant, Check check) {
    try {
        check();
        FAIL() << "accepted " << invariant;
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string_view(e.what()).find(invariant), std::string_view::npos) << e.what();
    }
}

TEST(Canopy, CompiledCountsAndBidirectionalSwitches) {
    const auto tree = Load();
    EXPECT_EQ(tree.digest, pin);
    EXPECT_EQ(tree.triangles, (std::array<std::size_t, 4>{768, 192, 48, 2}));
    constexpr std::array<float, 3> distances{28, 48, 80};
    for (const bool returning : {false, true}) {
        for (std::size_t step = 0; step < distances.size(); ++step) {
            const auto i = returning ? 2 - step : step;
            const float d = distances[i];
            for (int offset = -1; offset <= 1; ++offset) {
                const float delta = static_cast<float>(returning ? -offset : offset) * .01f;
                const auto level = delta < 0 ? i : i + 1;
                const auto source = tree.source(42, {}, d + delta, true);
                EXPECT_EQ(source.site, 42u);
                EXPECT_EQ(source.sound, &tree.sound);
                EXPECT_LT(source.level, source.sound->lodCount);
                EXPECT_EQ(source.level, level);
                EXPECT_LE(tree.deviation[level] * 540 * std::sqrt(3.) / d, 2);
                EXPECT_EQ(tree.source(42, {}, d + delta, false).level,
                          std::min(level, std::size_t{2}));
            }
        }
    }
}

TEST(Canopy, RefusesReversedErrorAndEarlySwitch) {
    auto tree = Load();
    tree.deviation[1] = .03f;
    Refuses("error order", [&] { tree.CheckLevels(); });
    tree.deviation[1] = .01f;
    tree.deviation[2] = .12f;
    tree.deviation[3] = .13f;
    Refuses("projected error", [&] { tree.CheckLevels(); });
}

TEST(Canopy, RefusesCompiledTriangleOverrunsAndPartialFaces) {
    constexpr std::array<std::size_t, 3> budgets{12000, 6000, 2000};
    for (std::size_t i = 0; i < budgets.size(); ++i) {
        auto tree = Load();
        auto& indices = tree.meshes[i][1].indices;
        indices.push_back(0);
        Refuses("partial triangle", [&] { tree.CheckLevels(); });
        indices.pop_back();
        indices.resize(indices.size() + 3 * (budgets[i] + 1 - tree.triangles[i]));
        Refuses("triangle budget", [&] { tree.CheckLevels(); });
    }
    auto tree = Load();
    tree.triangles[3] = 4;
    Refuses("impostor triangles", [&] { tree.CheckLevels(); });
}

// The kit joined its branches to the trunk, so it lists two meshes per level.
TEST(Canopy, BranchesMayBeJoinedToTheTrunk) {
    auto document = nlohmann::json::parse(Read(root / "test/fixtures/world_content/canopy.json"));
    document["roles"].erase("branches");
    for (int i = 0; i < 3; ++i) {
        std::string meshes;
        for (const char* stem : {"stem_", "crown_"})
            meshes += Read(directory / (stem + std::to_string(i) + ".lmesh")).substr(28);
        auto& level = document["levels"][static_cast<std::size_t>(i)];
        level["mesh_sha256"] = Luminumbra::Authoring::Detail::Sha256(
            {reinterpret_cast<const std::uint8_t*>(meshes.data()), meshes.size()});
        level["triangles"] = level["triangles"].get<int>() * 3 / 4; // One of the four boxes.
    }
    const auto text = document.dump();
    const auto tree = Load(text,
                           Luminumbra::Authoring::Detail::Sha256(
                               {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}));
    EXPECT_TRUE(tree.has(0));
    EXPECT_FALSE(tree.has(1));
    EXPECT_TRUE(tree.has(2));
    EXPECT_EQ(tree.draws(), 7u);
    EXPECT_EQ(Load().draws(), 10u);

    auto partial = tree;
    partial.meshes[1][1] = Load().meshes[1][1];
    Refuses("partial branches", [&] { partial.CheckLevels(); });
}

TEST(Canopy, TheWholeForestSharesOneDrawLimit) {
    auto joined = Load();
    for (auto& level : joined.meshes)
        level[1] = {};
    const auto one = std::make_shared<const Canopy>(joined);
    std::vector<std::shared_ptr<const Canopy>> forest(3, one);
    EXPECT_NO_THROW(Canopy::CheckForest(forest)); // 21
    forest.push_back(one);
    Refuses("forest needs 28 draws, more than the limit of 24",
            [&] { Canopy::CheckForest(forest); });

    // Levels that switch together never draw at the same time.
    auto shared = Load();
    shared.deviation[2] = shared.deviation[1];
    EXPECT_EQ(shared.draws(), 7u);
    forest.assign(3, std::make_shared<const Canopy>(shared));
    EXPECT_NO_THROW(Canopy::CheckForest(forest));
    forest.assign(3, std::make_shared<const Canopy>(Load()));
    Refuses("30 draws", [&] { Canopy::CheckForest(forest); });
}

TEST(Canopy, RejectsRootDriftAndExcessSway) {
    auto tree = Load();
    for (auto& v : tree.meshes[1][0].vertices)
        v.pos.y += .01f;
    Refuses("root", [&] { tree.CheckLevels(); });
    tree = Load();
    tree.windStrength = 1;
    Refuses("wind bound", [&] { tree.CheckLevels(); });
}

TEST(Canopy, PinsRolesSoundAndViews) {
    auto document = nlohmann::json::parse(Read(root / "test/fixtures/world_content/canopy.json"));
    Refuses("digest", [&] { Load(document.dump(), "bad"); });
    const auto mutate = [&](const char* path, const nlohmann::json& value, const char* invariant) {
        auto copy = document;
        copy.at(nlohmann::json::json_pointer(path)) = value;
        const auto text = copy.dump();
        const auto digest = Luminumbra::Authoring::Detail::Sha256(
            {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
        Refuses(invariant, [&] { Load(text, digest); });
    };
    mutate("/schema", "luminumbra.canopy.v2", "schema");
    mutate("/sound_id", "sound_moss", "sound");
    mutate("/atlas/views_sha256", "wrong", "views digest");
    mutate("/roles/branches", "crown", "duplicate");
    mutate("/levels/1/level", 2, "contiguous");
    mutate("/levels/1/triangles", 6, "compiled count");
    mutate("/wind/root_m", .1, "root");
    mutate("/atlas/grid", 17, "grid");
    mutate("/levels/1/mesh_sha256", "wrong", "mesh digest");
    document.at("atlas")["max_distance_m"] = 1200;
    const auto text = document.dump();
    const auto digest = Luminumbra::Authoring::Detail::Sha256(
        {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
    EXPECT_FLOAT_EQ(Load(text, digest).impostorRange, 1200.f);
    mutate("/atlas/max_distance_m", 0, "impostor range");
}

TEST(Canopy, AbsentSoundIsSilentAndHalfABindingIsRefused) {
    auto document = nlohmann::json::parse(Read(root / "test/fixtures/world_content/canopy.json"));
    const auto load = [](const nlohmann::json& value) {
        const auto text = value.dump();
        return Load(text,
                    Luminumbra::Authoring::Detail::Sha256(
                        {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}));
    };
    for (const auto* member : {"sound_part", "sound_id"}) {
        auto half = document;
        half.erase(member);
        Refuses("sound binding", [&] { load(half); });
        half[member] = nullptr;
        Refuses("canopy", [&] { load(half); });
    }
    auto unknown = document;
    unknown["sound_part"] = "not_in_kit";
    Refuses("missing sound", [&] { load(unknown); });

    document.erase("sound_part");
    document.erase("sound_id");
    const auto silent = load(document);
    const auto source = silent.source(42, {}, 30, true);
    EXPECT_EQ(source.sound, nullptr);
    EXPECT_EQ(source.level, 1u);
    EXPECT_EQ(silent.triangles, Load().triangles);
    // Every other check still applies to a silent tree.
    document["extra"] = 1;
    Refuses("schema", [&] { load(document); });
    document.erase("extra");
    document["wind"]["root_m"] = .1;
    Refuses("root", [&] { load(document); });
}

TEST(Canopy, ProjectedOutlierFailsEvenWithHighIoU) {
    const auto tree = Load();
    auto damaged = tree.reference;
    ASSERT_EQ(damaged.front(), 0);
    damaged.front() = 255;
    for (const auto level : {1u, 2u, 3u}) {
        EXPECT_LE(tree.CheckSwitch(tree.reference, tree.reference, level), 2.);
        Refuses("projected error", [&] { tree.CheckSwitch(tree.reference, damaged, level); });
        Refuses("projected error", [&] { tree.CheckSwitch(damaged, tree.reference, level); });
    }
}

TEST(Canopy, PerViewMasksRejectBlankFlippedAndDamagedLevels) {
    const auto tree = Load();
    const auto tile = static_cast<std::size_t>(tree.grid.tileResolution);
    const auto side = tile * static_cast<std::size_t>(tree.grid.gridResolution);
    std::vector<std::uint8_t> rgba(side * side * 4);
    for (std::size_t i = 0; i < tree.reference.size(); ++i)
        rgba[i * 4 + 3] = tree.reference[i];
    ASSERT_EQ(tree.CheckViews(rgba, 3), 1);
    for (const auto fault : {0, 1, 2}) {
        auto bad = rgba;
        for (auto y = tile; y < 2 * tile; ++y)
            for (std::size_t x = 0; x < tile; ++x) {
                auto& a = bad[(y * side + x) * 4 + 3];
                if (fault == 0)
                    a = 0;
                else if (fault == 1)
                    a = tree.reference[(tile * 3 - 1 - y) * side + x];
                else if (x < tile / 2)
                    a = 0;
            }
        Refuses(fault == 0 ? "empty" : "silhouette",
                [&] { tree.CheckViews(bad, fault == 2 ? 1 : 3); });
    }
}
} // namespace
} // namespace CanopyTest
