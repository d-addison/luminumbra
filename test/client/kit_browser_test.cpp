#include "app/KitBrowser.h"
#include "luminumbra_common/game/KitItemPlacement.h"
#include "persistence/WorldPersistenceRoundtrip.h"
#include "world/GroundObjectStore.h"

#include <algorithm>
#include <fstream>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>
#include <luminumbra/rendering/StaticRenderer.h>
#include <nlohmann/json.hpp>

namespace {
using namespace Luminumbra;
using Client::App::KitBrowser;
namespace fs = std::filesystem;
const fs::path fixture = KIT_BROWSER_FIXTURE;

// The host adapter from the engine request to the game's join.
luminumbra::game::KitPartRequest Part(const Client::App::KitPlacement& request) {
    return {request.bundle, request.part, request.pin, request.position};
}

void Load(KitBrowser& browser) {
    browser.Load(fixture / "library",
                 fixture / "installed",
                 fixture / "cache",
                 fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common");
}

TEST(KitBrowser, ListsPinnedManifestsAndPerLodFinishes) {
    KitBrowser browser;
    Load(browser);
    ASSERT_EQ(browser.Kits().size(), 2u);
    const auto& atlas = browser.Kits().at("atlas-fixture-v1");
    EXPECT_EQ(atlas.manifest.kitId, "atlas");
    EXPECT_EQ(atlas.manifest.parts.size(), 14u);
    EXPECT_EQ(atlas.manifest.parts.at("fern").lodGlbs,
              (std::vector<std::string>{"near.glb", "far.glb"}));
    const auto& props = browser.Kits().at("salvage-v1");
    EXPECT_EQ(props.manifest.parts.at("tin_cup").kind, "prop");
    EXPECT_EQ(props.lods.at("near.glb").finishes.at("material_0"), "painted_worn_metal");
    EXPECT_EQ(props.lods.at("far.glb").finishes.at("default"), "matte_dielectric");
    EXPECT_EQ(props.lods.at("glass.glb").finishes.at("material_0"), "glass");
    EXPECT_THROW(browser.Select("salvage-v1", "glass_cup"), std::invalid_argument);
    EXPECT_THROW(browser.Select("atlas-fixture-v1", "tin_cup"), std::out_of_range);
    EXPECT_FALSE(browser.Active());
}

TEST(KitBrowser, RejectsAlteredPinsAndMismatchedGenerations) {
    KitBrowser browser;
    const auto invalid = fixture / "invalid";
    fs::create_directories(invalid);
    auto pins = nlohmann::json::parse(std::ifstream(fixture / "library/pins.json"));
    pins.at("salvage-v1").at("members").at("near.glb").at("size") = 1;
    std::ofstream(invalid / "pins.json") << pins;
    fs::copy_file(fixture / "library/bundles.json",
                  invalid / "bundles.json",
                  fs::copy_options::overwrite_existing);
    const auto data = fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common";
    EXPECT_THROW(browser.Load(invalid, fixture / "installed", fixture / "cache", data),
                 std::invalid_argument);
    EXPECT_TRUE(browser.Kits().empty());
    auto index = nlohmann::json::parse(std::ifstream(fixture / "cache/index.json"));
    const auto& members = pins.at("salvage-v1").at("members");
    auto& nearEntry = index.at(members.at("near.glb").at("sha256").get<std::string>());
    nearEntry.at("finishes").at("material_0") = "glass";
    std::ofstream(invalid / "index.json") << index;
    // Use a separate index with intact generation bytes.
    fs::copy(fixture / "cache/.luminumbra-author",
             invalid / ".luminumbra-author",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    browser.Load(fixture / "library", fixture / "installed", invalid, data);
    EXPECT_THROW(browser.Select("salvage-v1", "tin_cup"), std::invalid_argument);
    EXPECT_FALSE(browser.Active());
    nearEntry = index.at(members.at("far.glb").at("sha256").get<std::string>());
    std::ofstream(invalid / "index.json") << index;
    browser.Load(fixture / "library", fixture / "installed", invalid, data);
    EXPECT_THROW(browser.Select("salvage-v1", "tin_cup"), std::invalid_argument);
    EXPECT_FALSE(browser.Active());
}

TEST(KitBrowser, PropVariationFollowsTheSeedAcrossLods) {
    KitBrowser browser;
    Load(browser);
    const Rendering::PropVariationRanges ranges{.125f, .5f, .25f};
    const auto row = [&](bool debug) {
        return browser.Frame(glm::dmat4(1), 0, debug).draws->draws.at(0).variation;
    };
    browser.SelectCapture(R"({"bundle":"salvage-v1","part":"tin_cup","seed":3})");
    EXPECT_EQ(row(false), ranges.Sample(3));
    EXPECT_EQ(row(true), Rendering::PropVariation{});
    browser.ForceLod(1);
    EXPECT_EQ(row(false), ranges.Sample(3));
    browser.Select("salvage-v1", "tin_cup", 0, 14);
    EXPECT_EQ(row(false), ranges.Sample(14));
    EXPECT_THROW(browser.SelectCapture(R"({"bundle":"salvage-v1","part":"tin_cup","seed":-1})"),
                 std::invalid_argument);
}

TEST(KitBrowser, ForcedLodChangesGeometryWithoutStaleSelection) {
    KitBrowser browser;
    Load(browser);
    browser.Select("salvage-v1", "tin_cup");
    const auto near = browser.Frame(glm::dmat4(1), 0, false);
    ASSERT_EQ(near.draws->draws.size(), 1u);
    EXPECT_EQ(near.draws->draws.front().mesh->indices.size(), 6u);
    EXPECT_EQ(near.draws, browser.Frame(glm::dmat4(1), 0, false).draws);
    const auto debug = browser.Frame(glm::dmat4(1), 0, true);
    EXPECT_NE(debug.draws->draws.front().material->base_color,
              near.draws->draws.front().material->base_color);
    browser.ForceLod(1);
    const auto far = browser.Frame(glm::dmat4(1), 90, false);
    ASSERT_EQ(far.draws->draws.size(), 1u);
    EXPECT_EQ(far.draws->draws.front().mesh->indices.size(), 3u);
    EXPECT_NEAR(far.bounds.maximum[0] - far.bounds.minimum[0], 0, 1e-6);
    EXPECT_THROW(browser.ForceLod(2), std::out_of_range);
    EXPECT_EQ(browser.Frame(glm::dmat4(1), 0, false).draws->draws.front().mesh,
              far.draws->draws.front().mesh);
}

TEST(KitBrowser, RejectedPlacementPreservesPreviewAndUsesTheDisplayedPivot) {
    glm::dvec3 requested{};
    KitBrowser browser([&](const Client::App::KitPlacement& request) {
        requested = request.position;
        return false;
    });
    Load(browser);
    EXPECT_THROW(browser.SelectCapture(R"({"bundle":"salvage-v1","part":"tin_cup","lod":0.5})"),
                 std::invalid_argument);
    const auto controls =
        browser.SelectCapture(R"({"bundle":"salvage-v1","part":"tin_cup","yaw":45,"finish":true})");
    EXPECT_EQ(controls.yaw, 45);
    EXPECT_TRUE(controls.finish);
    glm::dmat4 camera(1);
    camera[3] = {100, 30, 80, 1};
    const auto frame = browser.Frame(camera, controls.yaw, controls.finish);
    EXPECT_LT(frame.pivot.z, 80);
    EXPECT_FALSE(browser.Place());
    EXPECT_EQ(requested, frame.pivot);
    EXPECT_TRUE(browser.Active());
    browser.ForceLod(1);
    EXPECT_FALSE(browser.Place());
}

TEST(KitBrowser, PreviewCleanupPreservesWorldHashAndSaveUntilExplicitPlacement) {
    world::GroundObjectStore ground;
    ASSERT_TRUE(ground.insert({.id = 1, .type = 7}));
    const auto hash = [&] {
        return Persistence::ComposeWorldHash(
            "chunks", "", "", "", "", ground.canonical_bytes(), "");
    };
    const auto before = hash();
    const auto saved = ground.serialize();
    unsigned requests = 0;
    KitBrowser browser([&](const Client::App::KitPlacement& request) {
        ++requests;
        // The engine forwards the pinned identities only; it never derives game item names.
        EXPECT_EQ(request.bundle, "salvage-v1");
        EXPECT_EQ(request.kit, "salvage_props");
        EXPECT_EQ(request.part, "tin_cup");
        EXPECT_LT(request.position.z, -1);
        return ground.insert({.id = 2, .type = 8, .z_mm = std::llround(request.position.z * 1000)});
    });
    Load(browser);
    browser.Select("atlas-fixture-v1", "fern");
    browser.Frame(glm::dmat4(1), 0, false);
    EXPECT_FALSE(browser.Placeable());
    EXPECT_FALSE(browser.Place());
    browser.Select("salvage-v1", "tin_cup");
    EXPECT_FALSE(browser.Frame(glm::dmat4(1), 30, true).draws->draws.empty());
    EXPECT_EQ(hash(), before);
    browser.Clear();
    EXPECT_FALSE(browser.Active());
    EXPECT_TRUE(browser.Frame(glm::dmat4(1), 0, false).draws->draws.empty());
    EXPECT_FALSE(browser.Place());
    EXPECT_EQ(requests, 0u);
    EXPECT_EQ(hash(), before);
    EXPECT_EQ(ground.serialize(), saved);
    browser.Select("salvage-v1", "tin_cup");
    EXPECT_FALSE(browser.Place());
    browser.Frame(glm::dmat4(1), 0, false);
    EXPECT_TRUE(browser.Place());
    EXPECT_FALSE(browser.Place());
    EXPECT_EQ(requests, 1u);
    EXPECT_NE(hash(), before);
}

TEST(KitBrowser, PropsWithoutAHostHandlerPreviewButNeverPlace) {
    KitBrowser browser;
    Load(browser);
    browser.Select("salvage-v1", "tin_cup");
    EXPECT_FALSE(browser.Frame(glm::dmat4(1), 0, false).draws->draws.empty());
    EXPECT_TRUE(browser.Placeable());
    EXPECT_FALSE(browser.CanPlace());
    EXPECT_FALSE(browser.Place());
    EXPECT_TRUE(browser.Active());
}

luminumbra::game::ItemCatalogue
Items(const std::vector<std::pair<std::string, std::string>>& rendered) {
    std::vector<nlohmann::json> entries;
    entries.push_back({{"id", "farming-seed"},
                       {"despawn_after", 900},
                       {"payload", 0},
                       {"mass_g", 7},
                       {"volume_ml", 11}});
    for (const auto& [id, model] : rendered)
        entries.push_back({{"id", id},
                           {"despawn_after", 60},
                           {"payload", 5},
                           {"mass_g", 180},
                           {"volume_ml", 250},
                           {"render", {{"model_id", model}, {"material_id", 1}}}});
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.at("id").template get<std::string>() < b.at("id").template get<std::string>();
    });
    const nlohmann::json document{{"schema", luminumbra::game::ItemCatalogue::kSchema},
                                  {"items", entries}};
    luminumbra::game::ItemCatalogue items;
    std::string error;
    EXPECT_TRUE(luminumbra::game::ItemCatalogue::parse(document.dump() + "\n", items, error))
        << error;
    return items;
}

luminumbra::game::PinnedKitParts Pins() {
    luminumbra::game::PinnedKitParts pins;
    std::string error;
    EXPECT_TRUE(
        luminumbra::game::PinnedKitParts::LoadPartsLibrary(fixture / "library", pins, error))
        << error;
    return pins;
}

TEST(KitBrowser, PlaceSpawnsTheItemThatRendersTheSelectedPinnedPart) {
    using luminumbra::game::KitItemJoin;
    const auto pinned = nlohmann::json::parse(std::ifstream(fixture / "library/pins.json"))
                            .at("salvage-v1")
                            .at("members")
                            .at("manifest.json")
                            .at("sha256")
                            .get<std::string>();
    std::vector<Client::App::KitPlacement> requests;
    std::vector<std::pair<std::uint32_t, glm::dvec3>> spawned;
    std::vector<std::string> refusals;
    auto items = Items({{"tin-cup", "salvage-v1:tin_cup"}});
    const auto place = luminumbra::game::PlaceKitItems(
        [&] { return KitItemJoin(items, Pins()); },
        [&](const luminumbra::game::ItemDefinition& item, const glm::dvec3& position) {
            spawned.emplace_back(item.type, position);
            return item.despawn_after == 60 && item.payload == 5;
        },
        [&](const std::string& reason) { refusals.push_back(reason); });
    KitBrowser browser([&](const Client::App::KitPlacement& request) {
        requests.push_back(request);
        return place(Part(request));
    });
    Load(browser);
    browser.Select("salvage-v1", "tin_cup");
    const auto frame = browser.Frame(glm::dmat4(1), 30, false);
    ASSERT_TRUE(browser.CanPlace());
    EXPECT_TRUE(browser.Place()) << (refusals.empty() ? "" : refusals.back());
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].bundle, "salvage-v1");
    EXPECT_EQ(requests[0].part, "tin_cup");
    EXPECT_EQ(requests[0].pin, pinned);
    ASSERT_EQ(spawned.size(), 1u);
    EXPECT_EQ(spawned[0].first, luminumbra::game::ItemTypeId("tin-cup"));
    EXPECT_EQ(spawned[0].second, frame.pivot);
    EXPECT_TRUE(refusals.empty());
    EXPECT_FALSE(browser.Active());

    // Each refusal keeps the preview and names its reason.
    const auto refused = [&](std::string_view reason) {
        browser.Select("salvage-v1", "tin_cup");
        browser.Frame(glm::dmat4(1), 0, false);
        const auto before = spawned.size();
        EXPECT_FALSE(browser.Place());
        EXPECT_EQ(spawned.size(), before);
        EXPECT_TRUE(browser.Active());
        ASSERT_FALSE(refusals.empty());
        EXPECT_NE(refusals.back().find(reason), std::string::npos) << refusals.back();
    };
    items = Items({});
    refused("No game item renders salvage-v1:tin_cup.");
    items = Items({{"tin-cup", "salvage-v1:tin_cup"}, {"tin-mug", "salvage-v1:tin_cup"}});
    refused("Several game items render salvage-v1:tin_cup");
    items = Items({{"tin-cup", "salvage-v1:glass_pot"}});
    refused("unknown part of a pinned kit: tin-cup names salvage-v1:glass_pot");
    items = Items({{"tin-cup", "salvage-v2:tin_cup"}});
    refused("unpinned kit: tin-cup names salvage-v2:tin_cup");
    // The world spawn path may refuse too.
    items = Items({{"tin-cup", "salvage-v1:tin_cup"}});
    const auto reject = luminumbra::game::PlaceKitItems(
        [&] { return KitItemJoin(items, Pins()); },
        [](const luminumbra::game::ItemDefinition&, const glm::dvec3&) { return false; },
        [&](const std::string& reason) { refusals.push_back(reason); });
    Client::App::KitPlacement request = requests[0];
    EXPECT_FALSE(reject(Part(request)));
    EXPECT_EQ(refusals.back(), "The world refused to place tin-cup.");
    // A request whose pin differs from the reviewed library is not joined.
    request.pin = std::string(64, '0');
    EXPECT_FALSE(place(Part(request)));
    EXPECT_EQ(refusals.back(), "Kit salvage-v1 differs from the reviewed parts library pin.");
    request = requests[0];
    request.bundle = "pantry-v1";
    EXPECT_FALSE(place(Part(request)));
    EXPECT_EQ(refusals.back(), "Kit pantry-v1 is not pinned in the parts library.");
    request = requests[0];
    request.part = "glass_pot";
    EXPECT_FALSE(place(Part(request)));
    EXPECT_EQ(refusals.back(), "Pinned kit has no part salvage-v1:glass_pot.");
}

TEST(KitBrowser, RuntimeRootJoinLoadsTheReviewedLibraryAndShippedItems) {
    // The client handler loads the runtime root. Shipped engine items render no kit part.
    const auto join = luminumbra::game::KitItemJoin::Load(LUMINUMBRA_SOURCE_ROOT);
    Client::App::KitPlacement request{
        "atlas-fixture-v1",
        "atlas",
        "fern",
        "d306d53e2d83aec67d964603f7171be6784bb1dbe5e1390c5480e6b3514358df",
        {}};
    try {
        (void)join.Resolve(Part(request));
        ADD_FAILURE() << "Expected a refusal";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "No game item renders atlas-fixture-v1:fern.");
    }
}

TEST(KitBrowserCapture, PinnedCardIsVisibleAndCleanupRestoresBackground) {
    using namespace Rendering;
    KitBrowser browser;
    Load(browser);
    StaticRenderer renderer(LUMINUMBRA_SOURCE_ROOT, true);
    RenderViewDescription camera;
    camera.width = camera.height = 128;
    camera.revision = 1;
    const auto projection =
        glm::perspectiveRH_ZO(glm::radians(60.0), 1.0, camera.far_plane, camera.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, camera.projection.begin());
    const auto view = RenderView::Validate(camera);
    Client::App::KitViewControls controls;
    const auto render = [&] {
        return renderer.Render(view,
                               browser.Frame(glm::dmat4(1), controls.yaw, controls.finish).draws);
    };
    const auto empty = render();
    controls = browser.SelectCapture(R"({"bundle":"atlas-fixture-v1","part":"fern","lod":0})");
    const auto card = render();
    const auto coverage = std::ranges::count(card.coverage8, 1);
    EXPECT_GT(coverage, 2000);
    EXPECT_LT(coverage, 6000);
    EXPECT_EQ(card.coverage8[64 * 128 + 64], 1);
    EXPECT_EQ(card.rgba8, render().rgba8);
    std::size_t lit = 0;
    for (std::size_t i = 0; i < card.coverage8.size(); ++i)
        if (card.coverage8[i] && card.rgba8[4 * i] > 20)
            ++lit;
    EXPECT_GT(lit, 2000u);
    controls = browser.SelectCapture(R"({"bundle":"atlas-fixture-v1","part":"fern","lod":1})");
    const auto proxy = render();
    const auto proxyPixels = std::ranges::count(proxy.coverage8, 1);
    EXPECT_LE(std::abs(proxyPixels * 2 - coverage), 100);
    RecordProperty("card_pixels", std::to_string(coverage));
    RecordProperty("lit_pixels", std::to_string(lit));
    RecordProperty("proxy_pixels", std::to_string(proxyPixels));
    browser.Clear();
    EXPECT_EQ(render().rgba8, empty.rgba8);
}
} // namespace
